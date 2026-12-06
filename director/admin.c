/* Operator control over a permission-gated Unix socket. There is no TCP
   listener and no token: the socket lives in the director's 0700 state
   directory, is created 0600, and is polled from the existing event-loop
   thread. One newline-delimited JSON request per connection. */
#include "admin.h"
#include "census.h"
#include "collab_lan.h"
#include "collab_proto.h"
#include "log.h"
#include "node.h"
#include "room.h"
#include "store.h"
#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#define ADMIN_PATH_MAX (sizeof(((struct sockaddr_un *)0)->sun_path))
#define ADMIN_CLIENTS_MAX 8
#define ADMIN_REQUEST_MAX 4096
#define ADMIN_IDLE_US 2000000u
typedef struct {
    int fd;
    char buf[ADMIN_REQUEST_MAX+1];
    size_t len;
    char *out;
    size_t out_len;
    size_t out_sent;
    uint64_t deadline_us;
} AdminClient;
static int admin_fd=-1;
static char admin_path[ADMIN_PATH_MAX];
static AdminClient admin_clients[ADMIN_CLIENTS_MAX];
static struct stat admin_identity;
static int set_nonblock(int fd) {
    int flags=fcntl(fd,F_GETFL,0);
    return flags>=0 && fcntl(fd,F_SETFL,flags|O_NONBLOCK)==0;
}
static void set_cloexec(int fd) {
    int flags=fcntl(fd,F_GETFD,0);
    if (flags>=0) (void)fcntl(fd,F_SETFD,flags|FD_CLOEXEC);
}
static void no_sigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one=1;
    (void)setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&one,sizeof(one));
#else
    (void)fd;
#endif
}
static ssize_t send_bytes(int fd, const void *buf, size_t len) {
#ifdef MSG_NOSIGNAL
    return send(fd,buf,len,MSG_NOSIGNAL);
#else
    return send(fd,buf,len,0);
#endif
}
static void admin_client_close(AdminClient *c) {
    if (!c || c->fd<0) return;
    close(c->fd);
    c->fd=-1;
    c->len=0;
    free(c->out);
    c->out=NULL;
    c->out_len=0;
    c->out_sent=0;
    c->deadline_us=0;
}
static void admin_clients_close_all(void) {
    unsigned i;
    for (i=0;i<ADMIN_CLIENTS_MAX;i++) admin_client_close(&admin_clients[i]);
}
static cJSON *admin_error(const char *code) {
    cJSON *obj=cJSON_CreateObject();
    if (!obj) return NULL;
    if (!cJSON_AddBoolToObject(obj,"ok",0) ||
        !cJSON_AddStringToObject(obj,"error",code)) {
        cJSON_Delete(obj);
        return NULL;
    }
    return obj;
}
static char *admin_print(cJSON *obj) {
    char *text;
    if (!obj) return NULL;
    text=cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    return text;
}
static int admin_room_id_ok(const char *id) {
    uint8_t raw[16];
    size_t outlen=0;
    if (!id || strlen(id)!=26) return 0;
    return cp_b32_decode(id,raw,sizeof(raw),&outlen) &&
        outlen==sizeof(raw);
}
static cJSON *admin_bans(const DirectorRoom *room) {
    cJSON *resp=cJSON_CreateObject();
    cJSON *bans=cJSON_CreateArray();
    unsigned i;
    if (!resp || !bans) {
        cJSON_Delete(resp);
        cJSON_Delete(bans);
        return admin_error("out_of_memory");
    }
    if (!cJSON_AddBoolToObject(resp,"ok",1) ||
        !cJSON_AddStringToObject(resp,"room",room->id) ||
        !cJSON_AddItemToObject(resp,"bans",bans)) {
        cJSON_Delete(resp);
        cJSON_Delete(bans);
        return admin_error("out_of_memory");
    }
    for (i=0;i<room->banned_n;i++) {
        char b64[64];
        cJSON *entry=cJSON_CreateObject();
        if (!entry || cp_b64_encode(room->banned_pk[i],CCR_PK_BYTES,
                b64,sizeof(b64))==0 ||
            !cJSON_AddStringToObject(entry,"pk",b64) ||
            !cJSON_AddNumberToObject(entry,"until",
                (double)room->banned_until[i]) ||
            !cJSON_AddItemToArray(bans,entry)) {
            cJSON_Delete(entry);
            cJSON_Delete(resp);
            return admin_error("out_of_memory");
        }
        if (room->has_banned_prefix[i]) {
            char prefix_b64[32];
            if (cp_b64_encode(room->banned_prefix[i],16,prefix_b64,
                    sizeof(prefix_b64))==0 ||
                !cJSON_AddStringToObject(entry,"prefix",prefix_b64)) {
                cJSON_Delete(resp);
                return admin_error("out_of_memory");
            }
        }
    }
    return resp;
}
/* Remove one ban. A durable save failure reverts the in-memory change so
   the operator never sees a success that the next restart would undo. */
static cJSON *admin_unban(DirectorRoom *room, const uint8_t pk[CCR_PK_BYTES]) {
    unsigned i, at=room->banned_n;
    uint8_t saved_pk[CCR_PK_BYTES];
    uint8_t saved_prefix[16];
    uint16_t saved_until;
    int saved_has_prefix=0;
    int persisted=0;
    cJSON *resp;
    for (i=0;i<room->banned_n;i++)
        if (!memcmp(room->banned_pk[i],pk,CCR_PK_BYTES)) {
            at=i;
            break;
        }
    if (at==room->banned_n) return admin_error("not_banned");
    memcpy(saved_pk,room->banned_pk[at],sizeof(saved_pk));
    saved_until=room->banned_until[at];
    saved_has_prefix=room->has_banned_prefix[at];
    memcpy(saved_prefix,room->banned_prefix[at],sizeof(saved_prefix));
    for (i=at;i+1<room->banned_n;i++) {
        memcpy(room->banned_pk[i],room->banned_pk[i+1],CCR_PK_BYTES);
        room->banned_until[i]=room->banned_until[i+1];
        room->has_banned_prefix[i]=room->has_banned_prefix[i+1];
        memcpy(room->banned_prefix[i],room->banned_prefix[i+1],16);
    }
    room->banned_n--;
    room->dirty=1;
    if (director_store_active()) {
        if (!director_store_save(room)) {
            for (i=room->banned_n;i>at;i--) {
                memcpy(room->banned_pk[i],room->banned_pk[i-1],
                    CCR_PK_BYTES);
                room->banned_until[i]=room->banned_until[i-1];
                room->has_banned_prefix[i]=room->has_banned_prefix[i-1];
                memcpy(room->banned_prefix[i],room->banned_prefix[i-1],16);
            }
            memcpy(room->banned_pk[at],saved_pk,sizeof(saved_pk));
            room->banned_until[at]=saved_until;
            room->has_banned_prefix[at]=saved_has_prefix;
            memcpy(room->banned_prefix[at],saved_prefix,
                sizeof(saved_prefix));
            room->banned_n++;
            room->dirty=1;
            return admin_error("save_failed");
        }
        room->dirty=0;
        room->save_err=0;
        persisted=1;
    }
    resp=cJSON_CreateObject();
    if (!resp) return admin_error("out_of_memory");
    {
        char b64[64];
        if (cp_b64_encode(pk,CCR_PK_BYTES,b64,sizeof(b64))==0 ||
            !cJSON_AddBoolToObject(resp,"ok",1) ||
            !cJSON_AddStringToObject(resp,"room",room->id) ||
            !cJSON_AddStringToObject(resp,"pk",b64) ||
            !cJSON_AddBoolToObject(resp,"persisted",persisted?1:0)) {
            cJSON_Delete(resp);
            return admin_error("out_of_memory");
        }
    }
    return resp;
}
/* Explicit cleanup for an empty, non-lobby room. Refuse live rooms so a
   session can never outlive the DirectorRoom it points at. */
static cJSON *admin_room_delete(DirectorRoom *room) {
    char id[27];
    unsigned i;
    cJSON *resp;
    if (room->is_lobby) return admin_error("lobby_room");
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        if (room->members[i].used) return admin_error("room_not_empty");
    memcpy(id,room->id,sizeof(id));
    if (!director_store_delete(id)) return admin_error("delete_failed");
    director_room_destroy(room);
    director_log("delete room=%s operator",id);
    resp=cJSON_CreateObject();
    if (!resp) return admin_error("out_of_memory");
    if (!cJSON_AddBoolToObject(resp,"ok",1) ||
        !cJSON_AddStringToObject(resp,"room",id) ||
        !cJSON_AddBoolToObject(resp,"deleted",1)) {
        cJSON_Delete(resp);
        return admin_error("out_of_memory");
    }
    return resp;
}
char *director_admin_handle(const char *request) {
    cJSON *req=NULL, *resp=NULL;
    const cJSON *op, *room_arg, *pk_arg, *name_arg;
    if (!request) return admin_print(admin_error("bad_request"));
    req=cp_parse_object(request,strlen(request));
    if (!req) return admin_print(admin_error("bad_json"));
    op=cJSON_GetObjectItemCaseSensitive(req,"op");
    if (!cJSON_IsString(op) || !op->valuestring[0]) {
        resp=admin_error("bad_op");
    } else if (!strcmp(op->valuestring,"health")) {
        resp=cJSON_CreateObject();
        if (resp && (!cJSON_AddBoolToObject(resp,"ok",1) ||
                !cJSON_AddStringToObject(resp,"status","ok") ||
                !cJSON_AddStringToObject(resp,"node",
                    director_node_name()))) {
            cJSON_Delete(resp);
            resp=NULL;
        }
    } else if (!strcmp(op->valuestring,"node_name")) {
        char err[128]="";
        name_arg=cJSON_GetObjectItemCaseSensitive(req,"name");
        if (!cJSON_IsString(name_arg) || !name_arg->valuestring ||
            !collab_lan_name_ok(name_arg->valuestring)) {
            resp=admin_error("bad_name");
        } else if (!director_node_rename(name_arg->valuestring,err,
                sizeof(err))) {
            resp=admin_error("rename_failed");
        } else {
            resp=cJSON_CreateObject();
            if (resp && (!cJSON_AddBoolToObject(resp,"ok",1) ||
                    !cJSON_AddStringToObject(resp,"node",
                        director_node_name()))) {
                cJSON_Delete(resp);
                resp=NULL;
            }
        }
    } else if (!strcmp(op->valuestring,"rooms")) {
        char *census=director_census_json(director_now_us());
        if (census) {
            resp=cJSON_Parse(census);
            free(census);
            if (resp && !cJSON_AddBoolToObject(resp,"ok",1)) {
                cJSON_Delete(resp);
                resp=NULL;
            }
        }
    } else if (!strcmp(op->valuestring,"bans") ||
        !strcmp(op->valuestring,"unban") ||
        !strcmp(op->valuestring,"room_delete")) {
        room_arg=cJSON_GetObjectItemCaseSensitive(req,"room");
        if (!cJSON_IsString(room_arg) ||
            !admin_room_id_ok(room_arg->valuestring)) {
            resp=admin_error("bad_room");
        } else {
            DirectorRoom *room=director_room_find(room_arg->valuestring);
            if (!room || !room->used) {
                resp=admin_error("no_room");
            } else if (!strcmp(op->valuestring,"bans")) {
                resp=admin_bans(room);
            } else if (!strcmp(op->valuestring,"room_delete")) {
                resp=admin_room_delete(room);
            } else {
                uint8_t pk[CCR_PK_BYTES];
                size_t outlen=0;
                pk_arg=cJSON_GetObjectItemCaseSensitive(req,"pk");
                if (!cJSON_IsString(pk_arg) ||
                    !cp_b64_decode(pk_arg->valuestring,pk,sizeof(pk),
                        &outlen) || outlen!=sizeof(pk)) {
                    resp=admin_error("bad_pk");
                } else {
                    resp=admin_unban(room,pk);
                }
            }
        }
    } else {
        resp=admin_error("unknown_op");
    }
    cJSON_Delete(req);
    if (!resp) resp=admin_error("out_of_memory");
    return admin_print(resp);
}
int director_admin_open(const char *path) {
    struct sockaddr_un addr;
    struct stat st;
    char parent[ADMIN_PATH_MAX], *slash;
    mode_t old_umask;
    int fd;
    unsigned i;
    if (!path || path[0]!='/' || admin_fd>=0) return 0;
    if (strlen(path)>=sizeof(addr.sun_path)) {
        fprintf(stderr,"tompouce-director: admin socket path too long\n");
        return 0;
    }
    snprintf(parent,sizeof(parent),"%s",path);
    slash=strrchr(parent,'/');
    slash[slash==parent?1:0]=0;
    if (lstat(parent,&st)!=0 || !S_ISDIR(st.st_mode) ||
        st.st_uid!=geteuid() || (st.st_mode&0022)) {
        fprintf(stderr,"tompouce-director: unsafe admin socket directory\n");
        return 0;
    }
    memset(&addr,0,sizeof(addr));
    addr.sun_family=AF_UNIX;
    snprintf(addr.sun_path,sizeof(addr.sun_path),"%s",path);
#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__APPLE__)
    addr.sun_len=(unsigned char)sizeof(addr);
#endif
    if (lstat(path,&st)==0) {
        int stale=0;
        if (!S_ISSOCK(st.st_mode) || st.st_uid!=geteuid()) {
            fprintf(stderr,"tompouce-director: refusing to replace admin path\n");
            return 0;
        }
        fd=socket(AF_UNIX,SOCK_STREAM,0);
        if (fd<0) return 0;
        if (set_nonblock(fd) &&
            connect(fd,(struct sockaddr *)&addr,sizeof(addr))<0 &&
            errno==ECONNREFUSED) stale=1;
        close(fd);
        if (!stale) return 0;
        if (unlink(path)!=0) {
            fprintf(stderr,"tompouce-director: cannot remove stale admin "
                "socket %s: %s\n",path,strerror(errno));
            return 0;
        }
    } else if (errno!=ENOENT) {
        fprintf(stderr,"tompouce-director: cannot inspect admin socket "
            "%s: %s\n",path,strerror(errno));
        return 0;
    }
    fd=socket(AF_UNIX,SOCK_STREAM,0);
    if (fd<0) {
        fprintf(stderr,"tompouce-director: cannot create admin socket: %s\n",
            strerror(errno));
        return 0;
    }
    old_umask=umask(0077);
    if (bind(fd,(struct sockaddr *)&addr,sizeof(addr))!=0) {
        umask(old_umask);
        fprintf(stderr,"tompouce-director: cannot bind admin socket %s: "
            "%s\n",path,strerror(errno));
        close(fd);
        return 0;
    }
    umask(old_umask);
    if (chmod(path,0600)!=0 || lstat(path,&admin_identity)!=0 ||
        listen(fd,8)!=0 || !set_nonblock(fd)) {
        fprintf(stderr,"tompouce-director: cannot prepare admin socket %s: "
            "%s\n",path,strerror(errno));
        close(fd);
        (void)unlink(path);
        return 0;
    }
    set_cloexec(fd);
    for (i=0;i<ADMIN_CLIENTS_MAX;i++) admin_clients[i].fd=-1;
    admin_fd=fd;
    snprintf(admin_path,sizeof(admin_path),"%s",path);
    fprintf(stderr,"tompouce-director: admin socket %s (mode 0600)\n",path);
    return 1;
}
static int admin_flush(AdminClient *c) {
    while (c->out_sent<c->out_len) {
        ssize_t n=send_bytes(c->fd,c->out+c->out_sent,
            c->out_len-c->out_sent);
        if (n<0) {
            if (errno==EINTR) continue;
            if (errno==EAGAIN || errno==EWOULDBLOCK) return 0;
            return -1;
        }
        if (n==0) return -1;
        c->out_sent+=(size_t)n;
    }
    return 1;
}
static void admin_queue_response(AdminClient *c, uint64_t now) {
    char *text=director_admin_handle(c->buf);
    size_t n=text?strlen(text):0;
    char *line=malloc(n+2);
    if (line) {
        if (n) memcpy(line,text,n);
        line[n]='\n';
        line[n+1]=0;
        c->out=line;
        c->out_len=n+1;
        c->out_sent=0;
        c->deadline_us=now+ADMIN_IDLE_US;
    }
    free(text);
}
void director_admin_poll(void) {
    uint64_t now;
    unsigned i;
    if (admin_fd<0) return;
    now=director_now_us();
    for (i=0;i<ADMIN_CLIENTS_MAX;i++) {
        int fd=accept(admin_fd,NULL,NULL);
        unsigned slot;
        if (fd<0) {
            if (errno==EINTR) continue;
            break;
        }
        no_sigpipe(fd);
        set_cloexec(fd);
        if (!set_nonblock(fd)) {
            close(fd);
            continue;
        }
        for (slot=0;slot<ADMIN_CLIENTS_MAX;slot++)
            if (admin_clients[slot].fd<0) break;
        if (slot==ADMIN_CLIENTS_MAX) {
            close(fd);
            continue;
        }
        admin_clients[slot].fd=fd;
        admin_clients[slot].len=0;
        admin_clients[slot].out=NULL;
        admin_clients[slot].out_len=0;
        admin_clients[slot].out_sent=0;
        admin_clients[slot].deadline_us=now+ADMIN_IDLE_US;
    }
    for (i=0;i<ADMIN_CLIENTS_MAX;i++) {
        AdminClient *c=&admin_clients[i];
        if (c->fd<0) continue;
        if (now>=c->deadline_us) {
            admin_client_close(c);
            continue;
        }
        if (c->out) {
            int rc=admin_flush(c);
            if (rc!=0) admin_client_close(c);
            continue;
        }
        for (;;) {
            ssize_t n;
            char *nl;
            if (c->len>=ADMIN_REQUEST_MAX) {
                admin_client_close(c);
                break;
            }
            n=recv(c->fd,c->buf+c->len,ADMIN_REQUEST_MAX-c->len,0);
            if (n<0) {
                if (errno==EINTR) continue;
                if (errno==EAGAIN || errno==EWOULDBLOCK) break;
                admin_client_close(c);
                break;
            }
            if (n==0) {
                admin_client_close(c);
                break;
            }
            c->len+=(size_t)n;
            c->buf[c->len]=0;
            nl=memchr(c->buf,'\n',c->len);
            if (nl) {
                size_t line_len=(size_t)(nl-c->buf);
                if (memchr(c->buf,0,line_len)) {
                    admin_client_close(c);
                    break;
                }
                if (line_len && c->buf[line_len-1]=='\r')
                    c->buf[line_len-1]=0;
                else
                    *nl=0;
                admin_queue_response(c,now);
                if (!c->out) admin_client_close(c);
                else {
                    int rc=admin_flush(c);
                    if (rc!=0) admin_client_close(c);
                }
                break;
            }
        }
    }
}
void director_admin_close(void) {
    struct stat st;
    if (admin_fd<0) return;
    admin_clients_close_all();
    close(admin_fd);
    admin_fd=-1;
    if (lstat(admin_path,&st)==0 && st.st_dev==admin_identity.st_dev &&
        st.st_ino==admin_identity.st_ino && S_ISSOCK(st.st_mode))
        (void)unlink(admin_path);
    admin_path[0]=0;
}
