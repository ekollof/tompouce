/* Loopback-only operator introspection (see web_debug.h). The main
   listener fronts public traffic through relayd/proxies, so peer-IP
   gating there would be unsound (proxies can present any source). This
   module only ever runs on the dedicated loopback-bound debug listener
   (--debug-listen refuses non-loopback binds), and still re-checks the
   peer per request: belt and suspenders, fail closed either way. */
#include "web_debug.h"
#include "room.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int director_web_rip_loopback(const char *rip) {
    struct in_addr v4;
    struct in6_addr v6;
    if (!rip || !*rip) return 0;
    if (inet_pton(AF_INET,rip,&v4)==1)
        return (ntohl(v4.s_addr)>>24)==127;
    if (inet_pton(AF_INET6,rip,&v6)==1) {
        static const uint8_t mapped[12]={0,0,0,0,0,0,0,0,0,0,0xff,0xff};
        if (IN6_IS_ADDR_LOOPBACK(&v6)) return 1;
        if (!memcmp(v6.s6_addr,mapped,sizeof(mapped))) {
            uint32_t w;
            memcpy(&w,v6.s6_addr+12,sizeof(w));
            return (ntohl(w)>>24)==127;
        }
    }
    return 0;
}
int director_web_peer_loopback(struct lws *wsi) {
    char name[64], rip[64];
    lws_sockfd_type fd;
    if (!wsi) return 0;
    fd=lws_get_socket_fd(wsi);
    name[0]=0;
    rip[0]=0;
    lws_get_peer_addresses(wsi,fd,name,sizeof(name),rip,sizeof(rip));
    /* Undeterminable addresses come back empty and refuse below. */
    return director_web_rip_loopback(rip);
}
size_t director_web_debug_health(char *out, size_t cap) {
    static const char body[]="{\"status\":\"ok\",\"debug\":1}";
    if (!out || cap<sizeof(body)) return 0;
    memcpy(out,body,sizeof(body));
    return sizeof(body)-1;
}
/* Growable snprintf buffer: bounded by room/member table sizes, exact. */
typedef struct {
    char *p;
    size_t n;
    size_t cap;
    int failed;
} DebugBuf;
static void debug_put(DebugBuf *b, const char *fmt, ...) {
    va_list ap;
    int need, have;
    va_start(ap,fmt);
    need=vsnprintf(NULL,0,fmt,ap);
    va_end(ap);
    if (need<0) {
        b->failed=1;
        return;
    }
    have=(int)(b->cap-b->n);
    if (need+1>have) {
        size_t want=b->n+(size_t)need+1, grow=b->cap?b->cap:256;
        char *np;
        while (grow<want) grow*=2;
        np=realloc(b->p,grow);
        if (!np) {
            b->failed=1;
            return;
        }
        b->p=np;
        b->cap=grow;
    }
    va_start(ap,fmt);
    need=vsnprintf(b->p+b->n,b->cap-b->n,fmt,ap);
    va_end(ap);
    if (need<0 || (size_t)need+1>b->cap-b->n) {
        b->failed=1;
        return;
    }
    b->n+=(size_t)need;
}
static const char *debug_lobby_name(const char *room_id) {
    unsigned i, n=director_lobby_count();
    for (i=0;i<n;i++)
        if (!strcmp(director_lobby_room(i),room_id))
            return director_lobby_name(i);
    return NULL;
}
char *director_web_debug_rooms(uint64_t now_us) {
    DebugBuf b={0,0,0,0};
    unsigned i, j, k;
    int first_room=1;
    debug_put(&b,"{\"rooms\":[");
    for (i=0;i<DIRECTOR_ROOMS_MAX;i++) {
        DirectorRoom *room=director_room_at(i);
        const char *lobby;
        unsigned slots_used=0, invites=0;
        int first_member=1;
        if (!room || !room->used) continue;
        for (j=0;j<DIRECTOR_SLOTS_MAX;j++)
            slots_used+=(unsigned)room->slots[j].used;
        for (k=0;k<DIRECTOR_INVITES_MAX;k++)
            invites+=(unsigned)room->invites[k].used;
        lobby=debug_lobby_name(room->id);
        debug_put(&b,"%s{\"id\":\"%s\",",first_room?"":",",room->id);
        first_room=0;
        if (lobby) debug_put(&b,"\"lobby\":\"%s\",",lobby);
        else debug_put(&b,"\"lobby\":false,");
        debug_put(&b,"\"members\":[");
        for (j=0;j<DIRECTOR_MEMBERS_MAX;j++) {
            DirectorMember *m=&room->members[j];
            uint64_t age_us;
            unsigned long long age_s;
            if (!m->used) continue;
            age_us=now_us>m->last_seen_us?now_us-m->last_seen_us:0;
            age_s=age_us/1000000u;
            if (age_s>999999u) age_s=999999u;
            debug_put(&b,"%s{\"id\":%u,\"role\":\"%s\",\"listener\":%s,"
                "\"last_seen_s\":%llu}",
                first_member?"":",",m->id,
                director_member_role_name(m),
                m->is_listener?"true":"false",age_s);
            first_member=0;
        }
        debug_put(&b,"],\"slots_used\":%u,\"invites\":%u,"
            "\"epoch\":{\"c_num\":%llu,\"c_den\":%u,\"t_us\":%llu,"
            "\"cps\":%.6f},\"clock_seq\":%llu,\"key_epoch\":%llu,"
            "\"quantum\":[%llu,%u],\"locked\":%s}",
            slots_used,invites,
            (unsigned long long)room->epoch_num,room->epoch_den,
            (unsigned long long)room->epoch_us,room->epoch_cps,
            (unsigned long long)room->clock_seq,
            (unsigned long long)room->key_epoch,
            (unsigned long long)room->quantum_num,room->quantum_den,
            room->locked?"true":"false");
        if (b.failed) break;
    }
    debug_put(&b,"]}");
    if (b.failed) {
        free(b.p);
        return NULL;
    }
    return b.p;
}
static int debug_send(struct lws *wsi, const char *body, size_t len) {
    unsigned char buf[LWS_PRE+4096];
    unsigned char *p=buf+LWS_PRE, *end=buf+sizeof(buf);
    static const unsigned char no_store[]="no-store";
    static const unsigned char nosniff[]="nosniff";
    static const unsigned char type[]="application/json";
    size_t sent=0;
    if (lws_add_http_header_status(wsi,HTTP_STATUS_OK,&p,end))
        return -1;
    /* No CORS here, ever: unlike /healthz and /metrics this endpoint
       carries per-room data, so a public page must not read it even
       from loopback (DNS-rebinding shield). */
    if (lws_add_http_header_content_length(wsi,(lws_filepos_t)len,
            &p,end) ||
        lws_add_http_header_by_name(wsi,
            (const unsigned char *)"cache-control:",no_store,
            (int)(sizeof(no_store)-1),&p,end) ||
        lws_add_http_header_by_name(wsi,
            (const unsigned char *)"x-content-type-options:",nosniff,
            (int)(sizeof(nosniff)-1),&p,end) ||
        lws_add_http_header_by_name(wsi,
            (const unsigned char *)"content-type:",type,
            (int)(sizeof(type)-1),&p,end) ||
        lws_finalize_http_header(wsi,&p,end))
        return -1;
    if (lws_write(wsi,buf+LWS_PRE,(size_t)(p-(buf+LWS_PRE)),
            LWS_WRITE_HTTP_HEADERS)!=(int)(p-(buf+LWS_PRE)))
        return -1;
    while (sent<len) {
        size_t chunk=len-sent, do_write;
        int flags;
        if (chunk>sizeof(buf)-LWS_PRE) chunk=sizeof(buf)-LWS_PRE;
        flags=(sent+chunk==len)?LWS_WRITE_HTTP_FINAL:LWS_WRITE_HTTP;
        do_write=chunk;
        if (lws_write(wsi,(unsigned char *)body+sent,do_write,flags)<=0)
            return -1;
        sent+=chunk;
    }
    return lws_http_transaction_completed(wsi);
}
int director_web_debug(struct lws *wsi, const char *path) {
    if (!wsi || !path) return 0;
    if (strcmp(path,"/debug/health")!=0 &&
        strcmp(path,"/debug/rooms")!=0)
        return 0;
    /* Bind scoping is the primary gate (loopback-only listener); the
       peer re-check keeps a mis-forwarded debug port fail-closed. */
    if (!director_web_peer_loopback(wsi)) {
        lws_return_http_status(wsi,HTTP_STATUS_NOT_FOUND,NULL);
        return -1;
    }
    if (!strcmp(path,"/debug/health")) {
        char body[64];
        size_t n=director_web_debug_health(body,sizeof(body));
        if (!n) {
            lws_return_http_status(wsi,
                HTTP_STATUS_INTERNAL_SERVER_ERROR,NULL);
            return -1;
        }
        (void)debug_send(wsi,body,n);
        return -1;
    }
    {
        char *body=director_web_debug_rooms(director_now_us());
        if (!body) {
            lws_return_http_status(wsi,
                HTTP_STATUS_INTERNAL_SERVER_ERROR,NULL);
            return -1;
        }
        (void)debug_send(wsi,body,strlen(body));
        free(body);
        return -1;
    }
}
