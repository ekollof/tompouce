/* Standalone collab director: single binary, no engine linkage.
   Speaks tompouce.collab.v1 over WebSocket; see docs/multiplayer.md. */
#include "collab_lan.h"
#include "collab_proto.h"
#include "admin.h"
#include "blob_http.h"
#include "config.h"
#include "creation_token.h"
#include "blob_store.h"
#include "client_limit.h"
#include "codes.h"
#include "load.h"
#include "log.h"
#include "node.h"
#include "web_api.h"
#include "web_http.h"
#include "session.h"
#include "store.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <libwebsockets.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#define DIRECTOR_DEFAULT_PORT 7420
#define DIRECTOR_SOURCE "https://github.com/ekollof/tompouce"
static volatile int stop_service=0;
static DirectorConfig config;
static struct lws_context *service_context=NULL;
static lws_sorted_usec_list_t sweep_sul;
static lws_sorted_usec_list_t lan_sul;
static unsigned lan_watches;
static unsigned lan_sockets;
static const char *node_name_arg=NULL;
static const char *tls_cert_file=NULL;
static const char *tls_key_file=NULL;
static const char *tls_client_ca_file=NULL;
static int insecure_lan=0;
static uint64_t insecure_warn_at=0;
/* SIGHUP reload state: the config path and explicit CLI overrides stay
   authoritative across reloads. */
static const char *reload_config_path=NULL;
static int reload_room_creation_cli=-1;
static int reload_store_cli_set=0;
static uint64_t reload_store_cli=0;
static int reload_max_conn_cli_set=0;
static uint64_t reload_max_conn_cli=0;
static int reload_max_queue_cli_set=0;
static uint64_t reload_max_queue_cli=0;
static const char *reload_tokens_cli=NULL;
#if defined(__OpenBSD__)
static const char *sandbox_tokens_path=NULL;

static int director_sandbox(const char *state_dir, const char *admin_path,
    const char *tokens_path) {
    const struct { const char *path, *permissions; } paths[]={
        {admin_path,"rc"}, /* stat and unlink on shutdown */
        {state_dir,"rwc"},
        {reload_config_path,"r"},
        {tokens_path,"r"},
        {tls_cert_file,"r"},
        {tls_key_file,"r"},
        /* libwebsockets calls getprotobyname() on accepted connections. */
        {"/etc/protocols","r"}
    };
    char promises[64];
    for (size_t i=0;i<sizeof(paths)/sizeof(paths[0]);i++) {
        if (paths[i].path && unveil(paths[i].path,paths[i].permissions)==-1) {
            fprintf(stderr,"tompouce-director: unveil %s: %s\n",
                paths[i].path,strerror(errno));
            return 0;
        }
    }
    if (unveil(NULL,NULL)==-1) {
        perror("tompouce-director: lock unveil");
        return 0;
    }
    snprintf(promises,sizeof(promises),"stdio inet rpath%s%s%s",
        admin_path?" unix":"",state_dir || admin_path?" cpath":"",
        state_dir?" wpath fattr":"");
    if (pledge(promises,NULL)==-1) {
        perror("tompouce-director: pledge");
        return 0;
    }
    sandbox_tokens_path=tokens_path;
    return 1;
}
#endif
static volatile sig_atomic_t reload_requested=0;
static void reload_tls_certs(void) {
#if defined(LWS_WITH_TLS)
    if (!service_context || !tls_cert_file) return;
    /* lws updates the vhost SSL_CTX; live TLS objects keep their old
       certificate while new handshakes use the replacement. */
    if (lws_tls_cert_updated(service_context,tls_cert_file,tls_key_file,
            NULL,0,NULL,0))
        fprintf(stderr,"tompouce-director: TLS certificate reload failed; "
            "keeping the current certificate\n");
    else
        fprintf(stderr,"tompouce-director: TLS certificate reloaded\n");
#else
    (void)tls_cert_file;
#endif
}
static void reload_config(void) {
    DirectorSettings next;
    char err[256];
    int mode;
    uint64_t limit;
    uint64_t max_conn;
    uint64_t max_queue;
    const char *tokens;
    if (!reload_config_path) return;
    if (!director_settings_parse(reload_config_path,&next,err,sizeof(err))) {
        fprintf(stderr,"tompouce-director: config reload rejected: %s\n",
            err[0]?err:"invalid configuration");
        return;
    }
    mode=reload_room_creation_cli>=0?reload_room_creation_cli:
        next.room_creation;
    limit=reload_store_cli_set?reload_store_cli:next.store_total_bytes;
    max_conn=reload_max_conn_cli_set?reload_max_conn_cli:
        next.max_connections;
    max_queue=reload_max_queue_cli_set?reload_max_queue_cli:
        next.max_queued_bytes;
    tokens=reload_tokens_cli;
    if (!tokens && next.creation_tokens_file[0])
        tokens=next.creation_tokens_file;
#if defined(__OpenBSD__)
    if (tokens && (!sandbox_tokens_path || strcmp(tokens,sandbox_tokens_path))) {
        fprintf(stderr,"tompouce-director: config reload rejected: "
            "changing creation_tokens_file requires a restart on OpenBSD\n");
        return;
    }
#endif
    if (mode==DIRECTOR_ROOM_CREATION_INVITE) {
        if (!tokens) {
            fprintf(stderr,"tompouce-director: config reload rejected: "
                "room_creation=invite-only needs creation_tokens_file\n");
            return;
        }
        if (!director_creation_tokens_reload(tokens,err,sizeof(err))) {
            fprintf(stderr,"tompouce-director: config reload rejected: "
                "%s\n",err[0]?err:"cannot load creation tokens");
            return;
        }
    }
    director_web_api_set_room_creation(mode);
    director_store_set_total_limit(limit);
    director_session_set_limits((unsigned)max_conn,(size_t)max_queue);
    director_room_set_max_rooms((unsigned)next.max_rooms);
    director_room_set_idle_us(next.room_idle_days*86400ULL*1000000ULL);
    director_room_set_default_members((unsigned)next.max_members_per_room);
    director_room_set_invite_limit((unsigned)next.invites_per_room);
    fprintf(stderr,"tompouce-director: config reloaded "
        "room_creation=%s store_total_bytes=%llu tokens=%u "
        "max_connections=%llu max_queued_bytes=%llu "
        "max_rooms=%llu room_idle_days=%llu "
        "max_members_per_room=%llu invites_per_room=%llu\n",
        director_room_creation_name(mode),(unsigned long long)limit,
        director_creation_tokens_remaining(),(unsigned long long)max_conn,
        (unsigned long long)max_queue,
        (unsigned long long)director_room_max_rooms(),
        (unsigned long long)(director_room_idle_us()/86400000000ULL),
        (unsigned long long)director_room_default_members(),
        (unsigned long long)director_room_invite_limit());
}
/* Periodic housekeeping (section 18.5 sweeps, hello timeouts, scheduled
   tempo activation, state-dir flush). Runs on the event-loop thread via
   an lws timer: lws_service() sleeps until an event is queued and does
   not honor its timeout parameter, so a wall-clock check in main() would
   stall whenever the room goes quiet. */
static void sweep_cb(lws_sorted_usec_list_t *sul) {
    uint64_t now;
    (void)sul;
    if (stop_service || !service_context) return;
    now=director_now_us();
    {
        int was=director_load_shedding();
        uint64_t lag=director_load_tick(now);
        if (director_load_shedding()!=was)
            director_log("overload shed=%d lag_us=%llu",
                director_load_shedding()?1:0,(unsigned long long)lag);
    }
    if (reload_requested) {
        reload_requested=0;
        if (!reload_config_path && !tls_cert_file)
            fprintf(stderr,"tompouce-director: SIGHUP ignored: no --config "
                "or --cert\n");
        else {
            reload_tls_certs();
            reload_config();
        }
    }
    director_session_sweep(now,&config);
    director_store_sweep();
    if (insecure_lan && now>=insecure_warn_at) {
        fprintf(stderr,"tompouce-director: warning: plaintext non-loopback "
            "listener enabled by --insecure-lan\n");
        insecure_warn_at=now+60u*1000000u;
    }
    /* Re-arm with a relative delay (this lws treats the sul time as
       relative to now). */
    lws_sul_schedule(service_context,0,&sweep_sul,sweep_cb,1000000u);
}
static void lan_cb(lws_sorted_usec_list_t *sul) {
    (void)sul;
    if (stop_service || !service_context) return;
    director_lan_poll();
    lws_sul_schedule(service_context,0,&lan_sul,lan_cb,
        lan_watches==lan_sockets?1000000u:200000u);
}
static void lan_watch(struct lws_context *context, int source) {
    int fd=collab_lan_announce_fd(source);
    struct lws_vhost *vh=lws_get_vhost_by_name(context,"default");
    if (fd<0) return;
    lan_sockets++;
    if (!vh) return;
    /* LWS owns the duplicate, while LAN discovery owns the socket used
       for recvfrom/sendto and the shutdown announcement. */
    lws_sock_file_fd_type watch;
    watch.filefd=fcntl(fd,F_DUPFD_CLOEXEC,3);
    if (watch.filefd<0) return;
    if (lws_adopt_descriptor_vhost(vh,LWS_ADOPT_RAW_FILE_DESC,watch,
            CP_SUBPROTOCOL,NULL)) lan_watches++;
}
static void on_signal(int signum) {
    if (signum==SIGHUP) {
        reload_requested=1;
        return;
    }
    stop_service=1;
}
/* OpenBSD rc.d runs the daemon with stderr on /dev/null; it does not
   forward it to syslog. Connect fd 2 to the local syslog socket instead
   so the existing event lines (join/leave/kick/create/errors) become
   real syslog entries. Interactive runs keep the terminal unless
   --syslog is explicit. */
static int syslog_stderr(void) {
    static const char *const paths[]={"/dev/log","/var/run/log",NULL};
    struct sockaddr_un addr;
    unsigned i;
    for (i=0;paths[i];i++) {
        int fd=socket(AF_UNIX,SOCK_DGRAM,0);
        if (fd<0) continue;
        memset(&addr,0,sizeof(addr));
        addr.sun_family=AF_UNIX;
        if (strlen(paths[i])>=sizeof(addr.sun_path)) {
            close(fd);
            continue;
        }
        snprintf(addr.sun_path,sizeof(addr.sun_path),"%s",paths[i]);
#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__APPLE__)
        addr.sun_len=(unsigned char)sizeof(addr);
#endif
        if (connect(fd,(struct sockaddr *)&addr,sizeof(addr))==0) {
            if (dup2(fd,STDERR_FILENO)>=0) {
                if (fd!=STDERR_FILENO) close(fd);
                return 1;
            }
        }
        close(fd);
    }
    return 0;
}
static int read_admission_key(const char *path, uint8_t *key) {
    FILE *file=fopen(path,"rb");
    size_t got;
    if (!file) {
        fprintf(stderr,"tompouce-director: cannot open %s\n",path);
        return 0;
    }
    got=fread(key,1,32,file);
    fclose(file);
    if (got!=32) {
        fprintf(stderr,"tompouce-director: admission key must be 32 bytes\n");
        return 0;
    }
    return 1;
}
static int parse_u64_arg(const char *text, uint64_t *out) {
    char *end=NULL;
    unsigned long long value;
    if (!text || !*text || text[0]<'0' || text[0]>'9') return 0;
    errno=0;
    value=strtoull(text,&end,10);
    if (errno || !end || end==text || *end) return 0;
    *out=(uint64_t)value;
    return 1;
}
static int parse_port(const char *text, int *port) {
    unsigned value=0;
    if (!text || !*text) return 0;
    while (*text) {
        if (*text<'0' || *text>'9') return 0;
        value=value*10+(unsigned)(*text-'0');
        if (value>65535) return 0;
        text++;
    }
    if (!value) return 0;
    *port=(int)value;
    return 1;
}
/* [HOST:]PORT, :PORT (wildcard), or PORT (default loopback). IPv6 literals
   must be bracketed so the final colon is unambiguously the port separator. */
static int parse_listen(const char *value, char *host, size_t host_cap,
    int *port) {
    const char *colon=strrchr(value,':');
    size_t host_len;
    if (!colon) {
        if (!parse_port(value,port)) return 0;
        if (host_cap<sizeof("127.0.0.1")) return 0;
        memcpy(host,"127.0.0.1",sizeof("127.0.0.1"));
        return 1;
    }
    if (!parse_port(colon+1,port)) return 0;
    if (colon==value) {
        host[0]=0;
        return 1;
    }
    host_len=(size_t)(colon-value);
    if (host_len>=2 && value[0]=='[') {
        if (value[host_len-1]!=']') return 0;
        value++;
        host_len-=2;
    } else if (memchr(value,':',host_len)) {
        return 0;
    }
    if (!host_len || host_len>=host_cap) return 0;
    memcpy(host,value,host_len);
    host[host_len]=0;
    return 1;
}
/* Fail closed: only numeric loopback or the exact localhost name may bind
   plaintext. Wildcards, hostnames and private LAN addresses need TLS or the
   explicit --insecure-lan opt-out. */
static int listen_is_loopback(const char *host) {
    struct in_addr v4;
    struct in6_addr v6;
    if (!host || !*host) return 0;
    if (!strcmp(host,"localhost")) return 1;
    if (inet_pton(AF_INET,host,&v4)==1)
        return (ntohl(v4.s_addr)>>24)==127;
    if (inet_pton(AF_INET6,host,&v6)==1)
        return IN6_IS_ADDR_LOOPBACK(&v6);
    return 0;
}

/* LWS's numeric iface parser does not preserve IPv6 scope IDs. Pass an
   already-bound socket so a scoped request keeps the exact bind address. */
static int listen_scoped(const char *host, int port) {
    struct addrinfo hints={.ai_family=AF_INET6,.ai_socktype=SOCK_STREAM,
        .ai_flags=AI_NUMERICHOST|AI_NUMERICSERV};
    struct addrinfo *res=NULL;
    char service[8];
    int fd=-1, one=1;
    snprintf(service,sizeof(service),"%d",port);
    if (getaddrinfo(host,service,&hints,&res)!=0) return -1;
    const struct sockaddr_in6 *addr=(const struct sockaddr_in6 *)res->ai_addr;
    if (IN6_IS_ADDR_LINKLOCAL(&addr->sin6_addr) && addr->sin6_scope_id) {
        fd=socket(AF_INET6,SOCK_STREAM|SOCK_CLOEXEC,0);
        if (fd==0) {
            fd=fcntl(0,F_DUPFD_CLOEXEC,3);
            close(0);
        }
        if (fd>=0 &&
            (setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one))!=0 ||
             bind(fd,res->ai_addr,res->ai_addrlen)!=0 ||
             listen(fd,SOMAXCONN)!=0)) {
            close(fd);
            fd=-1;
        }
    }
    freeaddrinfo(res);
    return fd;
}
static void usage(const char *program) {
    fprintf(stderr,
        "usage: %s [--listen [HOST:]PORT] [--admission-key-file PATH]\n"
        "       [--state-dir DIR] [--cert PATH --key PATH]\n"
        "       [--client-ca PATH] [--insecure-lan] [--node-name NAME]\n"
        "       [--lobby ROOMID] [--lobby-idle SECONDS] [--version]\n"
        "\n"
        "  --listen            bind address, default 127.0.0.1:7420\n"
        "  --admission-key-file  32-byte admission key for LAN bootstrap\n"
        "                      (crypto_kdf of the room key, context \"tpcadm01\";\n"
        "                      the director never sees the room key itself)\n"
        "  --state-dir DIR     persist rooms (opaque sealed blobs only)\n"
        "                      to DIR/<room>.json, mode 0600, flushed every\n"
        "                      second and on clean shutdown\n"
        "  --config PATH       strict key=value settings file:\n"
        "                      room_creation=open-pow|invite-only|closed,\n"
        "                      store_total_bytes=BYTES,\n"
        "                      max_connections=1..4096,\n"
        "                      max_queued_bytes=4096..67108864,\n"
        "                      max_rooms=16..512,\n"
        "                      room_idle_days=1..365,\n"
        "                      max_members_per_room=1..16,\n"
        "                      invites_per_room=1..64,\n"
        "                      creation_tokens_file=PATH\n"
        "                      SIGHUP re-reads it; an invalid reload is\n"
        "                      rejected and the current settings stay\n"
        "  --max-connections N\n"
        "                      maximum simultaneous transports (1..4096)\n"
        "  --max-queued-bytes N\n"
        "                      per-connection TX queue cap (4096..64 MiB)\n"
        "  --room-creation MODE\n"
        "                      override room_creation (open-pow default;\n"
        "                      invite-only needs --creation-tokens-file;\n"
        "                      closed refuses /v1/pow and /v1/rooms)\n"
        "  --store-total-bytes BYTES\n"
        "                      total room-file backstop; 0 disables\n"
        "  --creation-tokens-file PATH\n"
        "                      one 64-hex single-use token per line\n"
        "  --blob-store        enable the opt-in user-sound ciphertext\n"
        "                      store (2 MiB/file, 16 MiB/room; self-hosted\n"
        "                      only, never on the public instance)\n"
        "  --cert PATH         TLS certificate chain (PEM); requires --key.\n"
        "                      SIGHUP reloads the cert/key without dropping\n"
        "                      live TLS connections\n"
        "  --key PATH          TLS private key (PEM); requires --cert\n"
        "  --client-ca PATH    require client certificates signed by this CA\n"
        "                      (optional mTLS; ordinary rooms need no client cert)\n"
        "  --insecure-lan      allow plaintext on a non-loopback bind (warns\n"
        "                      every minute; intended for explicit LAN mode)\n"
        "  --node-name NAME    public LAN discovery label (1-48 printable\n"
        "                      bytes, no dot/backslash; default hostname)\n"
        "  --lobby [NAME=]ROOMID  public lobby room: open auth, plaintext,\n"
        "                      always live, reset when empty and idle\n"
        "                      (repeatable, max 8; NAME defaults to\n"
        "                      lobby-N, 1-32 lowercase [a-z0-9-]; ROOMID\n"
        "                      is a 26-char base32 id with zero pad bits)\n"
        "  --lobby-idle SECONDS\n"
        "                      wipe an empty lobby after this long idle\n"
        "                      (default 300, min 60, max 86400)\n"
        "  --admin-socket PATH\n"
        "                      operator Unix socket for tompouce-directorctl\n"
        "                      (default: <state-dir>/admin.sock when a state\n"
        "                      directory is set; created mode 0600, never TCP)\n"
        "  --no-admin-socket   disable the operator socket\n"
        "  --trust-proxy       honor X-ClientIP/X-Forwarded-For from a\n"
        "                      loopback reverse proxy for per-prefix PoW\n"
        "                      and room-creation quotas (requires a\n"
        "                      loopback --listen address)\n"
        "  --syslog            connect stderr to the local syslog socket\n"
        "                      (automatic on OpenBSD when stderr is not a tty)\n"
        "  --no-syslog         keep stderr separate from syslog\n"
        "  --version           print the version and exit\n",
        program);
}
typedef struct {
    uint8_t prefix[16];
    int has_prefix;
} DirectorPeerCapture;
static int callback(struct lws *wsi, enum lws_callback_reasons reason,
    void *user, void *in, size_t len) {
    DirectorSession *session;
    DirectorPeerCapture *capture=(DirectorPeerCapture *)user;
    switch (reason) {
    case LWS_CALLBACK_RAW_RX_FILE:
        director_lan_poll();
        break;
    case LWS_CALLBACK_RAW_CLOSE_FILE:
        if (lan_watches) lan_watches--;
        break;
    case LWS_CALLBACK_HTTP:
    case LWS_CALLBACK_HTTP_BODY:
    case LWS_CALLBACK_HTTP_BODY_COMPLETION:
    case LWS_CALLBACK_HTTP_DROP_PROTOCOL:
    case LWS_CALLBACK_CLOSED_HTTP:
        {
            const char *api_uri=reason==LWS_CALLBACK_HTTP?in:NULL;
            int api_rc=director_web_api(wsi,reason,api_uri,in,len);
            if (api_rc) return api_rc<0?-1:0;
        }
        if (reason==LWS_CALLBACK_HTTP) {
            char uri[1024];
            if (lws_hdr_copy(wsi,uri,sizeof(uri),WSI_TOKEN_GET_URI)>0) {
                /* The old debug HTTP surface is retired; keep the paths
                   closed on the public listener. */
                if (!strncmp(uri,"/debug/",7)) {
                    lws_return_http_status(wsi,HTTP_STATUS_NOT_FOUND,NULL);
                    return -1;
                }
                if (director_codes_http(wsi,reason,uri)) return -1;
            }
            if (director_web_http(wsi,reason,in,len))
                return -1;
        }
        return director_blob_http(wsi,reason,in,len);
    case LWS_CALLBACK_OPENSSL_PERFORM_CLIENT_CERT_VERIFICATION:
        /* lws documents that its default callback return value would allow
           the certificate even when OpenSSL preverify failed. Enforce the
           CA result explicitly for --client-ca. */
        return len?0:1;
    case LWS_CALLBACK_HTTP_CONFIRM_UPGRADE:
        if (insecure_lan && !director_lan_request_ok(wsi)) {
            lws_return_http_status(wsi,HTTP_STATUS_FORBIDDEN,NULL);
            return 1;
        }
        break;
    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION:
        /* Headers are guaranteed present here. Capture the normalized
           client prefix before the HTTP upgrade state is released; the
           ESTABLISHED fallback keeps direct connections working if the
           per-session capture is unavailable. */
        if (capture) {
            DirectorClientAddr client_addr;
            if (director_client_addr_wsi(wsi,config.trust_proxy,
                    &client_addr)) {
                director_client_prefix(&client_addr,capture->prefix);
                capture->has_prefix=1;
            }
        }
        break;
    case LWS_CALLBACK_ESTABLISHED:
        session=director_session_create(wsi);
        if (!session) {
            unsigned char busy[]="busy";
            lws_close_reason(wsi,(enum lws_close_status)1013,busy,
                sizeof(busy)-1);
            return -1;
        }
        if (capture && capture->has_prefix) {
            memcpy(session->peer_prefix,capture->prefix,
                sizeof(session->peer_prefix));
            session->has_peer_prefix=1;
        } else {
            DirectorClientAddr client_addr;
            if (director_client_addr_wsi(wsi,config.trust_proxy,
                    &client_addr)) {
                director_client_prefix(&client_addr,session->peer_prefix);
                session->has_peer_prefix=1;
            }
        }
        director_log("connect connections=%u",director_session_count());
        break;
    case LWS_CALLBACK_RECEIVE:
        session=director_session_lookup(wsi);
        if (!session) return -1;
        director_session_receive(session,(const uint8_t *)in,len,
            lws_frame_is_binary(wsi),lws_is_first_fragment(wsi),
            lws_is_final_fragment(wsi),&config);
        break;
    case LWS_CALLBACK_SERVER_WRITEABLE:
        session=director_session_lookup(wsi);
        if (!session) return -1;
        if (session->tx_failed) return -1;
        director_session_flush(session);
        if (session->tx_failed) return -1;
        /* A staged close (close_with) fires only here, after queued
           frames flush, so the peer sees errors before the close. */
        if (session->close_requested && !session->tx_head) return -1;
        break;
    case LWS_CALLBACK_CLOSED:
        /* Pending blob uploads die with the connection. */
        director_blob_http(wsi,reason,in,len);
        session=director_session_lookup(wsi);
        if (session) {
            director_session_closed(session,1);
            director_session_free(session);
            director_log("disconnect connections=%u",
                director_session_count());
        }
        break;
    default:
        break;
    }
    return 0;
}
static struct lws_protocols protocols[2];
static void protocols_init(void) {
    /* Field assignment (not an initializer list): struct lws_protocols
       grows across libwebsockets versions and static storage zeroes the
       rest, which keeps -Werror=missing-field-initializers useful. */
    protocols[0].name=CP_SUBPROTOCOL;
    protocols[0].callback=callback;
    protocols[0].rx_buffer_size=16384;
    protocols[0].per_session_data_size=sizeof(DirectorPeerCapture);
}
static void director_transport_log(int level, const char *line) {
    /* Library diagnostics can include peer addresses and HTTP metadata. */
    (void)line;
    fputs(level&LLL_ERR?"tompouce-director: WebSocket error\n":
        "tompouce-director: WebSocket warning\n",stderr);
}
int main(int argc, char **argv) {
    struct lws_context_creation_info info;
    struct lws_context *context;
    const char *listen_host="127.0.0.1";
    static char host[256];
    int listen_port=DIRECTOR_DEFAULT_PORT;
    const char *state_dir_arg=NULL;
    const char *admin_socket_arg=NULL;
    int no_admin_socket=0;
    int trust_proxy=0;
    int want_syslog=0;
    int no_syslog=0;
    static char admin_socket_path[1024];
    const char *admin_path=NULL;
    const char *config_path=NULL;
    DirectorSettings settings;
    int room_creation;
    uint64_t store_total_bytes;
    uint64_t max_connections;
    uint64_t max_queued_bytes;
    const char *creation_tokens_file=NULL;
    char settings_error[256]="";
    char token_error[256]="";
    int i;
    memset(&config,0,sizeof(config));
    config.server_name="tompouce-director";
    config.server_version=DIRECTOR_VERSION;
    config.server_source=DIRECTOR_SOURCE;
    director_settings_default(&settings);
    for (i=1;i<argc;i++) {
        if (!strcmp(argv[i],"--config")) {
            if (i+1>=argc || config_path) {
                fprintf(stderr,"tompouce-director: --config needs one "
                    "path\n");
                return 1;
            }
            config_path=argv[++i];
        }
    }
    if (config_path && !director_settings_parse(config_path,&settings,
            settings_error,sizeof(settings_error))) {
        fprintf(stderr,"tompouce-director: %s\n",
            settings_error[0]?settings_error:"bad configuration");
        return 1;
    }
    reload_config_path=config_path;
    room_creation=settings.room_creation;
    store_total_bytes=settings.store_total_bytes;
    max_connections=settings.max_connections;
    max_queued_bytes=settings.max_queued_bytes;
    director_room_set_max_rooms((unsigned)settings.max_rooms);
    director_room_set_idle_us(settings.room_idle_days*86400ULL*1000000ULL);
    director_room_set_default_members((unsigned)settings.max_members_per_room);
    director_room_set_invite_limit((unsigned)settings.invites_per_room);
    if (settings.creation_tokens_file[0])
        creation_tokens_file=settings.creation_tokens_file;
    for (i=1;i<argc;i++) {
        if (!strcmp(argv[i],"--help") || !strcmp(argv[i],"-h")) {
            usage(argv[0]);
            return 0;
        }
        if (!strcmp(argv[i],"--version")) {
            printf("tompouce-director %s\n",DIRECTOR_VERSION);
            return 0;
        }
        if (!strcmp(argv[i],"--allow-plaintext")) {
            fprintf(stderr,"tompouce-director: --allow-plaintext is obsolete; "
                "plaintext frames require a public lobby\n");
            continue;
        }
        if (!strcmp(argv[i],"--lobby") && i+1<argc) {
            const char *arg=argv[++i], *eq=strchr(arg,'=');
            char name[DIRECTOR_LOBBY_NAME_MAX+1];
            const char *id=arg;
            if (eq) {
                size_t nlen=(size_t)(eq-arg);
                if (!nlen || nlen>DIRECTOR_LOBBY_NAME_MAX) {
                    fprintf(stderr,"tompouce-director: bad --lobby name\n");
                    return 1;
                }
                memcpy(name,arg,nlen);
                name[nlen]=0;
                id=eq+1;
            } else {
                snprintf(name,sizeof(name),"lobby-%u",
                    director_lobby_count()+1);
            }
            if (!director_lobby_add(name,id)) {
                fprintf(stderr,"tompouce-director: bad --lobby "
                    "[NAME=]id (name 1-32 [a-z0-9-], id 26-char base32, "
                    "max %d)\n",DIRECTOR_LOBBIES_MAX);
                return 1;
            }
            continue;
        }
        if (!strcmp(argv[i],"--lobby-idle") && i+1<argc) {
            char *end=NULL;
            unsigned long idle=strtoul(argv[++i],&end,10);
            if (!end || *end || idle<60 || idle>86400) {
                fprintf(stderr,"tompouce-director: --lobby-idle takes "
                    "60..86400 seconds\n");
                return 1;
            }
            director_lobby_set_idle((uint64_t)idle*1000000u);
            continue;
        }
        if (!strcmp(argv[i],"--blob-store")) {
            config.blob_store=1;
            continue;
        }
        if (!strcmp(argv[i],"--admission-key-file") && i+1<argc) {
            if (!read_admission_key(argv[++i],config.admission_key)) return 1;
            config.has_admission_key=1;
            continue;
        }
        if (!strcmp(argv[i],"--cert") && i+1<argc) {
            tls_cert_file=argv[++i];
            continue;
        }
        if (!strcmp(argv[i],"--key") && i+1<argc) {
            tls_key_file=argv[++i];
            continue;
        }
        if (!strcmp(argv[i],"--client-ca") && i+1<argc) {
            tls_client_ca_file=argv[++i];
            continue;
        }
        if (!strcmp(argv[i],"--insecure-lan")) {
            insecure_lan=1;
            continue;
        }
        if (!strcmp(argv[i],"--node-name") && i+1<argc) {
            node_name_arg=argv[++i];
            if (!collab_lan_name_ok(node_name_arg)) {
                fprintf(stderr,"tompouce-director: bad --node-name "
                    "(1-48 printable bytes, no dot or backslash)\n");
                return 1;
            }
            continue;
        }
        if (!strcmp(argv[i],"--state-dir") && i+1<argc) {
            state_dir_arg=argv[++i];
            if (!director_store_set_dir(state_dir_arg)) return 1;
            continue;
        }
        if (!strcmp(argv[i],"--listen") && i+1<argc) {
            if (!parse_listen(argv[++i],host,sizeof(host),&listen_port)) {
                fprintf(stderr,"tompouce-director: bad listen address\n");
                return 1;
            }
            listen_host=host[0]?host:NULL;
            continue;
        }
        if (!strcmp(argv[i],"--admin-socket") && i+1<argc) {
            admin_socket_arg=argv[++i];
            continue;
        }
        if (!strcmp(argv[i],"--no-admin-socket")) {
            no_admin_socket=1;
            continue;
        }
        if (!strcmp(argv[i],"--trust-proxy")) {
            trust_proxy=1;
            continue;
        }
        if (!strcmp(argv[i],"--config") && i+1<argc) {
            i++;
            continue;
        }
        if (!strcmp(argv[i],"--room-creation") && i+1<argc) {
            if (!director_room_creation_parse(argv[++i],&room_creation)) {
                fprintf(stderr,"tompouce-director: room_creation must be "
                    "open-pow, invite-only or closed\n");
                return 1;
            }
            reload_room_creation_cli=room_creation;
            continue;
        }
        if (!strcmp(argv[i],"--creation-tokens-file") && i+1<argc) {
            creation_tokens_file=argv[++i];
            reload_tokens_cli=creation_tokens_file;
            continue;
        }
        if (!strcmp(argv[i],"--store-total-bytes") && i+1<argc) {
            const char *text=argv[++i];
            char *end=NULL;
            unsigned long long value;
            if (text[0]<'0' || text[0]>'9') {
                fprintf(stderr,"tompouce-director: --store-total-bytes "
                    "needs a decimal byte count\n");
                return 1;
            }
            errno=0;
            value=strtoull(text,&end,10);
            if (errno || !end || end==text || *end) {
                fprintf(stderr,"tompouce-director: --store-total-bytes "
                    "needs a decimal byte count\n");
                return 1;
            }
            store_total_bytes=(uint64_t)value;
            reload_store_cli=store_total_bytes;
            reload_store_cli_set=1;
            continue;
        }
        if (!strcmp(argv[i],"--max-connections") && i+1<argc) {
            if (!parse_u64_arg(argv[++i],&max_connections) ||
                max_connections<1 ||
                max_connections>DIRECTOR_SESSIONS_MAX) {
                fprintf(stderr,"tompouce-director: --max-connections "
                    "must be 1..%u\n",DIRECTOR_SESSIONS_MAX);
                return 1;
            }
            reload_max_conn_cli=max_connections;
            reload_max_conn_cli_set=1;
            continue;
        }
        if (!strcmp(argv[i],"--max-queued-bytes") && i+1<argc) {
            if (!parse_u64_arg(argv[++i],&max_queued_bytes) ||
                max_queued_bytes<4096 ||
                max_queued_bytes>DIRECTOR_SESSION_TX_MAX) {
                fprintf(stderr,"tompouce-director: --max-queued-bytes "
                    "must be 4096..%u\n",(unsigned)DIRECTOR_SESSION_TX_MAX);
                return 1;
            }
            reload_max_queue_cli=max_queued_bytes;
            reload_max_queue_cli_set=1;
            continue;
        }
        if (!strcmp(argv[i],"--syslog")) {
            want_syslog=1;
            continue;
        }
        if (!strcmp(argv[i],"--no-syslog")) {
            no_syslog=1;
            continue;
        }
        fprintf(stderr,"tompouce-director: unknown argument %s\n",argv[i]);
        usage(argv[0]);
        return 1;
    }
    {
        int use_syslog=want_syslog;
#if defined(__OpenBSD__)
        if (!isatty(STDERR_FILENO)) use_syslog=1;
#endif
        if (no_syslog) use_syslog=0;
        if (use_syslog && !syslog_stderr())
            fprintf(stderr,"tompouce-director: cannot connect stderr "
                "to syslog\n");
    }
    if (!!tls_cert_file!=!!tls_key_file ||
        (tls_cert_file && !*tls_cert_file) ||
        (tls_key_file && !*tls_key_file) ||
        (tls_client_ca_file && !*tls_client_ca_file) ||
        (tls_client_ca_file && !tls_cert_file) ||
        (insecure_lan && tls_cert_file)) {
        fprintf(stderr,"tompouce-director: TLS needs --cert and --key; "
            "--client-ca needs TLS; --insecure-lan is plaintext-only\n");
        return 1;
    }
#if !defined(LWS_WITH_TLS)
    if (tls_cert_file || tls_client_ca_file) {
        fprintf(stderr,"tompouce-director: libwebsockets was built without TLS\n");
        return 1;
    }
#endif
    if (!tls_cert_file && !insecure_lan && !listen_is_loopback(listen_host)) {
        fprintf(stderr,"tompouce-director: refusing plaintext non-loopback bind "
            "on %s:%d (use --cert/--key, or --insecure-lan for explicit LAN "
            "mode)\n",listen_host?listen_host:"*",listen_port);
        return 1;
    }
    if (trust_proxy && !listen_is_loopback(listen_host)) {
        fprintf(stderr,"tompouce-director: --trust-proxy requires a "
            "loopback --listen address\n");
        return 1;
    }
    if (room_creation==DIRECTOR_ROOM_CREATION_INVITE) {
        if (!creation_tokens_file) {
            fprintf(stderr,"tompouce-director: room_creation=invite-only "
                "needs --creation-tokens-file\n");
            return 1;
        }
        if (!director_creation_tokens_load(creation_tokens_file,
                token_error,sizeof(token_error))) {
            fprintf(stderr,"tompouce-director: %s\n",
                token_error[0]?token_error:"cannot load creation tokens");
            return 1;
        }
    }
    director_web_api_set_trust_proxy(trust_proxy);
    director_web_api_set_lan(insecure_lan);
    director_codes_set_trust_proxy(trust_proxy);
    config.trust_proxy=trust_proxy;
    director_web_api_set_room_creation(room_creation);
    director_store_set_total_limit(store_total_bytes);
    if (no_admin_socket && admin_socket_arg) {
        fprintf(stderr,"tompouce-director: --admin-socket and "
            "--no-admin-socket are exclusive\n");
        return 1;
    }
    if (!no_admin_socket) {
        if (admin_socket_arg) {
            admin_path=admin_socket_arg;
        } else if (state_dir_arg) {
            int n=snprintf(admin_socket_path,sizeof(admin_socket_path),
                "%s/admin.sock",state_dir_arg);
            if (n<0 || (size_t)n>=sizeof(admin_socket_path)) {
                fprintf(stderr,"tompouce-director: admin socket path too "
                    "long\n");
                return 1;
            }
            admin_path=admin_socket_path;
        }
    }
    if (insecure_lan) insecure_warn_at=director_now_us();
    director_blob_store_enable(config.blob_store);
    signal(SIGINT,on_signal);
    signal(SIGTERM,on_signal);
    signal(SIGHUP,on_signal);
    memset(&info,0,sizeof(info));
    info.port=listen_port;
    if (!listen_host || !*listen_host || !strcmp(listen_host,"*") ||
        !strcmp(listen_host,"0.0.0.0") || !strcmp(listen_host,"::")) {
        /* LWS creates an IPv4 listener and a separate IPv6-only listener. */
        info.iface=NULL;
    } else {
        info.iface=listen_host;
    }
    info.protocols=protocols;
#if defined(LWS_WITH_TLS)
    if (tls_cert_file) {
        info.ssl_cert_filepath=tls_cert_file;
        info.ssl_private_key_filepath=tls_key_file;
        info.ssl_ca_filepath=tls_client_ca_file;
        /* TLS 1.2 AEAD suites only; TLS 1.3 keeps its separate default list.
           TLS 1.0/1.1 have no GCM/ChaCha20-Poly1305 suites. */
        info.ssl_cipher_list="ECDHE+AESGCM:ECDHE+CHACHA20";
        info.options|=LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
        if (tls_client_ca_file) {
            info.options|=
                LWS_SERVER_OPTION_REQUIRE_VALID_OPENSSL_CLIENT_CERT;
            info.options|=LWS_SERVER_OPTION_DISABLE_OS_CA_CERTS;
        }
    }
#endif
    protocols_init();
    director_sessions_init();
    director_session_set_limits((unsigned)max_connections,
        (size_t)max_queued_bytes);
    lws_set_log_level(LLL_ERR|LLL_WARN,director_transport_log);
    if (info.iface && strchr(info.iface,'%')) {
        int fd=listen_scoped(info.iface,listen_port);
        if (fd<0) {
            fprintf(stderr,"tompouce-director: cannot bind scoped IPv6 address [%s]:%d\n",
                info.iface,listen_port);
            return 1;
        }
        info.vh_listen_sockfd=fd;
    } else if (info.iface) {
        struct in6_addr addr;
        if (inet_pton(AF_INET6,info.iface,&addr)==1 && IN6_IS_ADDR_LINKLOCAL(&addr)) {
            fprintf(stderr,"tompouce-director: link-local IPv6 listen address needs an interface zone\n");
            return 1;
        }
    }
    context=lws_create_context(&info);
    if (info.vh_listen_sockfd) close(info.vh_listen_sockfd);
    if (!context) {
        fprintf(stderr,"tompouce-director: cannot listen on %s:%d\n",
            listen_host?listen_host:"*",listen_port);
        return 1;
    }
    {
        char display[300];
        if (info.iface && strchr(info.iface,':'))
            snprintf(display,sizeof(display),"[%s]",info.iface);
        else
            snprintf(display,sizeof(display),"%s",info.iface?info.iface:"*");
        fprintf(stderr,"tompouce-director: listening on %s://%s:%d%s\n",
            tls_cert_file?"wss":"ws",display,listen_port,
            tls_client_ca_file?" (client certificates required)":"");
    }
    if (insecure_lan)
        fprintf(stderr,"tompouce-director: warning: plaintext non-loopback "
            "listener enabled by --insecure-lan\n");
    director_node_init(node_name_arg);
    if (admin_path && !director_admin_open(admin_path)) {
        lws_context_destroy(context);
        return 1;
    }
    if (insecure_lan && director_lan_start(info.iface,(unsigned)listen_port)) {
        lan_watch(context,COLLAB_LAN_SOURCE_MDNS);
        lan_watch(context,COLLAB_LAN_SOURCE_UDP);
    }
#if defined(__OpenBSD__)
    if (!director_sandbox(state_dir_arg,admin_path,
            reload_config_path?creation_tokens_file:NULL)) {
        director_admin_close();
        director_lan_stop();
        lws_context_destroy(context);
        return 1;
    }
#endif
    director_store_load_all();
    director_lobbies_reconcile(director_now_us());
    service_context=context;
    director_load_reset(director_now_us());
    lws_sul_schedule(context,0,&sweep_sul,sweep_cb,1000000u);
    if (lan_sockets) lws_sul_schedule(context,0,&lan_sul,lan_cb,200000u);
    while (!stop_service) {
        lws_service(context,50);
        director_admin_poll();
    }
    director_admin_close();
    director_lan_stop();
    director_store_flush_all();
    service_context=NULL;
    lws_context_destroy(context);
    return 0;
}
