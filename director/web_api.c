/* Owner-authenticated web console API (§6.4). Bounded challenge table;
   Ed25519 signatures over fixed domain-separated messages prove owner
   key possession without ever exposing the owner seed to the director. */
#include "web_api.h"
#include "client_limit.h"
#include "collab_proto.h"
#include "config.h"
#include "creation_token.h"
#include "load.h"
#include "log.h"
#include "node.h"
#include "room.h"
#include <arpa/inet.h>
#include <cjson/cJSON.h>
#include <libwebsockets.h>
#include <math.h>
#include <netinet/in.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#define API_CHALLENGES 16
#define API_CHALLENGE_TTL_US (120u*1000000u)
#define API_BODY_MAX 8192
#define API_POW_CHALLENGES 64
#define API_POW_SALT_BYTES 16
#define API_POW_BITS_MIN 16
#define API_POW_BITS_MAX 20
#define API_POW_WINDOW_US (60ULL*1000000ULL)
#define API_POW_CREATIONS 64
typedef struct {
    int used;
    uint8_t salt[API_POW_SALT_BYTES];
    uint64_t issued;
    unsigned bits;
} ApiPow;
static ApiPow pow_challenges[API_POW_CHALLENGES];
static uint64_t pow_creations[API_POW_CREATIONS];
static unsigned pow_creation_at;
typedef struct {
    int used;
    char room[27];
    uint8_t challenge[DIRECTOR_API_CHALLENGE_BYTES];
    uint64_t issued;
} ApiChallenge;
static ApiChallenge challenges[API_CHALLENGES];
static int trust_proxy=0;
static int room_creation_mode=0;
static int lan_enabled=0;

void director_web_api_set_lan(int on) {
    lan_enabled=on;
}

int director_lan_request_ok(struct lws *wsi) {
    char host[320], origin[328];
    char *end, *port=NULL;
    struct in_addr v4;
    struct in6_addr v6;
    if (lws_hdr_copy(wsi,host,sizeof(host),WSI_TOKEN_HOST)<=0 ||
        strpbrk(host," /?#@\\\t\r\n")) return 0;
    if (lws_hdr_total_length(wsi,WSI_TOKEN_ORIGIN) &&
        (lws_hdr_copy(wsi,origin,sizeof(origin),WSI_TOKEN_ORIGIN)<=0 ||
         strncasecmp(origin,"http://",7) || strcasecmp(origin+7,host)))
        return 0;
    /* A browser-supplied DNS name can rebind to the LAN listener. */
    if (host[0]=='[') {
        char *pct;
        end=strchr(host,']');
        if (!end || (end[1] && end[1]!=':')) return 0;
        if (end[1]) port=end+2;
        *end=0;
        pct=strchr(host+1,'%');
        if (pct) {
            if (strncmp(pct,"%25",3) || !pct[3] ||
                strlen(pct+3)>32 ||
                pct[3+strspn(pct+3,"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                    "abcdefghijklmnopqrstuvwxyz._-")]) return 0;
            *pct=0;
        }
        if (inet_pton(AF_INET6,host+1,&v6)!=1 ||
            (pct && !IN6_IS_ADDR_LINKLOCAL(&v6))) return 0;
    } else {
        end=strchr(host,':');
        if (end) {
            *end=0;
            port=end+1;
        }
        if (inet_pton(AF_INET,host,&v4)!=1 && strcasecmp(host,"localhost"))
            return 0;
    }
    if (port) {
        size_t digits=strspn(port,"0123456789");
        if (!digits || digits>5 || port[digits] ||
            !atoi(port) || atoi(port)>65535) return 0;
    }
    return 1;
}
void director_web_api_set_trust_proxy(int on) {
    trust_proxy=on?1:0;
    director_quota_reset();
}
void director_web_api_set_room_creation(int mode) {
    room_creation_mode=(mode==DIRECTOR_ROOM_CREATION_CLOSED ||
        mode==DIRECTOR_ROOM_CREATION_INVITE)?mode:DIRECTOR_ROOM_CREATION_OPEN;
}
void director_web_api_reset(void) {
    memset(challenges,0,sizeof(challenges));
    memset(pow_challenges,0,sizeof(pow_challenges));
    memset(pow_creations,0,sizeof(pow_creations));
    pow_creation_at=0;
    director_quota_reset();
}
static ApiChallenge *challenge_find(const char *room) {
    unsigned i;
    if (!room || strlen(room)!=26) return NULL;
    for (i=0;i<API_CHALLENGES;i++)
        if (challenges[i].used && !strcmp(challenges[i].room,room))
            return &challenges[i];
    return NULL;
}
static ApiChallenge *challenge_new(const char *room) {
    ApiChallenge *c=challenge_find(room);
    unsigned i;
    if (!c) {
        for (i=0;i<API_CHALLENGES;i++)
            if (!challenges[i].used ||
                director_now_us()-challenges[i].issued>API_CHALLENGE_TTL_US) {
                c=&challenges[i];
                break;
            }
        if (!c) return NULL;
    }
    memset(c,0,sizeof(*c));
    memcpy(c->room,room,27);
    randombytes_buf(c->challenge,sizeof(c->challenge));
    c->issued=director_now_us();
    c->used=1;
    return c;
}
static int challenge_live(const ApiChallenge *c) {
    return c && c->used &&
        director_now_us()-c->issued<=API_CHALLENGE_TTL_US;
}
static void msg_invite(uint8_t out[static 147], const uint8_t challenge[32],
    const char *room, const char *id, const uint8_t ipk[32],
    int role, uint64_t ttl, uint32_t uses, uint16_t epoch) {
    static const char domain[]="tpc-web-invite-v1";
    memcpy(out,domain,16);
    memcpy(out+16,challenge,32);
    memcpy(out+48,room,26);
    memcpy(out+74,id,26);
    memcpy(out+100,ipk,32);
    out[132]=(uint8_t)role;
    for (int k=7;k>=0;k--) out[133+(7-k)]=(uint8_t)(ttl>>(8*k));
    for (int k=3;k>=0;k--) out[141+(3-k)]=(uint8_t)(uses>>(8*k));
    out[145]=(uint8_t)(epoch>>8);
    out[146]=(uint8_t)epoch;
}
static void msg_revoke(uint8_t out[static 100], const uint8_t challenge[32],
    const char *room, const char *id) {
    static const char domain[]="tpc-web-revoke-v1";
    memcpy(out,domain,16);
    memcpy(out+16,challenge,32);
    memcpy(out+48,room,26);
    memcpy(out+74,id,26);
}
static void msg_lock(uint8_t out[static 75], const uint8_t challenge[32],
    const char *room, int locked) {
    static const char domain[]="tpc-web-lock-v1";
    memcpy(out,domain,16);
    memcpy(out+16,challenge,32);
    memcpy(out+48,room,26);
    out[74]=(uint8_t)locked;
}
int director_web_api_verify_invite(const uint8_t opk[32],
    const uint8_t challenge[32], const char *room, const char *id,
    const uint8_t ipk[32], int role, uint64_t ttl, uint32_t uses,
    uint16_t epoch, const uint8_t sig[64]) {
    uint8_t msg[16+32+26+26+32+1+8+4+2];
    if (!opk || !challenge || !room || !id || !ipk || !sig ||
        strlen(room)!=26 || strlen(id)!=26 ||
        (role!=1 && role!=2) || !ttl || ttl>7u*24u*3600u || !uses)
        return 0;
    msg_invite(msg,challenge,room,id,ipk,role,ttl,uses,epoch);
    return crypto_sign_verify_detached(sig,msg,sizeof(msg),opk)==0;
}
int director_web_api_verify_revoke(const uint8_t opk[32],
    const uint8_t challenge[32], const char *room, const char *id,
    const uint8_t sig[64]) {
    uint8_t msg[16+32+26+26];
    if (!opk || !challenge || !room || !id || !sig ||
        strlen(room)!=26 || strlen(id)!=26)
        return 0;
    msg_revoke(msg,challenge,room,id);
    return crypto_sign_verify_detached(sig,msg,sizeof(msg),opk)==0;
}
int director_web_api_verify_lock(const uint8_t opk[32],
    const uint8_t challenge[32], const char *room, int locked,
    const uint8_t sig[64]) {
    uint8_t msg[16+32+26+1];
    if (!opk || !challenge || !room || !sig || strlen(room)!=26)
        return 0;
    msg_lock(msg,challenge,room,locked?1:0);
    return crypto_sign_verify_detached(sig,msg,sizeof(msg),opk)==0;
}
static int send_json(struct lws *wsi, int code, cJSON *obj) {
    unsigned char buf[LWS_PRE+4096];
    unsigned char *body=buf;
    unsigned char *p=buf+LWS_PRE, *end=buf+sizeof(buf);
    char *text=cJSON_PrintUnformatted(obj);
    size_t text_len;
    static const unsigned char type_header[]="content-type:";
    static const unsigned char json_type[]="application/json";
    static const unsigned char no_store[]="no-store";
    int n;
    if (!text) return -1;
    text_len=strlen(text);
    if (text_len>65536) {
        free(text);
        return -1;
    }
    if (text_len>sizeof(buf)-LWS_PRE) {
        body=malloc(LWS_PRE+text_len);
        if (!body) {
            free(text);
            return -1;
        }
    }
    if (lws_add_http_header_status(wsi,(unsigned int)code,&p,end) ||
        lws_add_http_header_content_length(wsi,(lws_filepos_t)text_len,
            &p,end) ||
        lws_add_http_header_by_name(wsi,type_header,json_type,
            (int)(sizeof(json_type)-1),&p,end) ||
        lws_add_http_header_by_name(wsi,
            (const unsigned char *)"cache-control:",no_store,
            (int)(sizeof(no_store)-1),&p,end) ||
        lws_finalize_http_header(wsi,&p,end)) {
        free(text);
        if (body!=buf) free(body);
        return -1;
    }
    n=(int)(p-(buf+LWS_PRE));
    if (lws_write(wsi,buf+LWS_PRE,(size_t)n,LWS_WRITE_HTTP_HEADERS)!=n) {
        free(text);
        if (body!=buf) free(body);
        return -1;
    }
    memcpy(body+LWS_PRE,text,text_len);
    free(text);
    n=lws_write(wsi,body+LWS_PRE,text_len,LWS_WRITE_HTTP_FINAL);
    if (body!=buf) free(body);
    return n==(int)text_len && !lws_http_transaction_completed(wsi)?1:-1;
}
static int refuse(struct lws *wsi) {
    cJSON *obj=cJSON_CreateObject();
    int rc;
    if (!obj) return -1;
    cJSON_AddStringToObject(obj,"error","refused");
    rc=send_json(wsi,HTTP_STATUS_FORBIDDEN,obj);
    cJSON_Delete(obj);
    return rc;
}
static int refuse_rate(struct lws *wsi) {
    cJSON *obj=cJSON_CreateObject();
    int rc;
    if (!obj) return -1;
    cJSON_AddStringToObject(obj,"error","rate_limited");
    rc=send_json(wsi,429,obj);
    cJSON_Delete(obj);
    return rc;
}
static int refuse_quota(struct lws *wsi) {
    cJSON *obj=cJSON_CreateObject();
    int rc;
    if (!obj) return -1;
    cJSON_AddStringToObject(obj,"error","quota");
    rc=send_json(wsi,429,obj);
    cJSON_Delete(obj);
    return rc;
}
static int refuse_closed(struct lws *wsi) {
    cJSON *obj=cJSON_CreateObject();
    int rc;
    if (!obj) return -1;
    cJSON_AddStringToObject(obj,"error","closed");
    rc=send_json(wsi,HTTP_STATUS_FORBIDDEN,obj);
    cJSON_Delete(obj);
    return rc;
}
static int refuse_invite(struct lws *wsi) {
    cJSON *obj=cJSON_CreateObject();
    int rc;
    if (!obj) return -1;
    cJSON_AddStringToObject(obj,"error","invite_required");
    rc=send_json(wsi,HTTP_STATUS_FORBIDDEN,obj);
    cJSON_Delete(obj);
    return rc;
}
static int refuse_busy(struct lws *wsi) {
    cJSON *obj=cJSON_CreateObject();
    int rc;
    if (!obj) return -1;
    cJSON_AddStringToObject(obj,"error","busy");
    rc=send_json(wsi,HTTP_STATUS_SERVICE_UNAVAILABLE,obj);
    cJSON_Delete(obj);
    return rc;
}
static int quota_allows(struct lws *wsi, int kind) {
    DirectorClientAddr addr;
    if (!trust_proxy) return 1;
    if (!director_client_addr_wsi(wsi,trust_proxy,&addr)) return 0;
    return director_quota_take(&addr,kind,director_now_us());
}
static struct {
    struct lws *wsi;
    char path[256];
    unsigned char data[API_BODY_MAX+1];
    size_t len;
} pending;
static struct {
    struct lws *wsi;
    char path[256];
    unsigned char data[API_BODY_MAX+1];
    size_t len;
} create_pending;
/* Owner proof from a POST body: room, live challenge and signature. */
static int owner_proof(const cJSON *body, DirectorRoom **room_out,
    const uint8_t **challenge_out) {
    const cJSON *room_item, *challenge_item;
    ApiChallenge *c;
    DirectorRoom *room;
    uint8_t token[DIRECTOR_API_CHALLENGE_BYTES];
    size_t outlen=0;
    if (!body || !cJSON_IsObject(body)) return 0;
    room_item=cJSON_GetObjectItemCaseSensitive(body,"room");
    challenge_item=cJSON_GetObjectItemCaseSensitive(body,"challenge");
    if (!cJSON_IsString(room_item) || !room_item->valuestring ||
        !cJSON_IsString(challenge_item) ||
        !challenge_item->valuestring ||
        !cp_b64_decode(challenge_item->valuestring,token,sizeof(token),
            &outlen) || outlen!=sizeof(token))
        return 0;
    c=challenge_find(room_item->valuestring);
    if (!challenge_live(c) ||
        sodium_memcmp(c->challenge,token,sizeof(token))!=0)
        return 0;
    room=director_room_find(room_item->valuestring);
    if (!room || !room->has_opk) return 0;
    sodium_memzero(token,sizeof(token));
    *challenge_out=c->challenge;
    *room_out=room;
    return 1;
}
static int get_sig(const cJSON *body, uint8_t sig[64]) {
    const cJSON *item=cJSON_GetObjectItemCaseSensitive(body,"sig");
    size_t outlen=0;
    return cJSON_IsString(item) && item->valuestring &&
        cp_b64_decode(item->valuestring,sig,64,&outlen) && outlen==64;
}
static int handle_invite_create(struct lws *wsi, const cJSON *body) {
    const cJSON *id_item, *ipk_item, *role_item, *ttl_item, *uses_item,
        *epoch_item;
    DirectorRoom *room=NULL;
    const uint8_t *challenge=NULL;
    uint8_t ipk[32], sig[64], idraw[16];
    size_t outlen=0;
    uint64_t ttl;
    unsigned uses, role, epoch, i, at=-1;
    cJSON *reply;
    int rc;
    if (!get_sig(body,sig) || !owner_proof(body,&room,&challenge) ||
        !(id_item=cJSON_GetObjectItemCaseSensitive(body,"id")) ||
        !cJSON_IsString(id_item) ||
        !(ipk_item=cJSON_GetObjectItemCaseSensitive(body,"ipk")) ||
        !cJSON_IsString(ipk_item) ||
        !cp_b64_decode(ipk_item->valuestring,ipk,sizeof(ipk),&outlen) ||
        outlen!=sizeof(ipk) ||
        !(role_item=cJSON_GetObjectItemCaseSensitive(body,"role")) ||
        !cJSON_IsNumber(role_item) ||
        !(ttl_item=cJSON_GetObjectItemCaseSensitive(body,"ttl_s")) ||
        !cJSON_IsNumber(ttl_item) ||
        !(uses_item=cJSON_GetObjectItemCaseSensitive(body,"max_uses")) ||
        !cJSON_IsNumber(uses_item) ||
        !(epoch_item=cJSON_GetObjectItemCaseSensitive(body,"epoch")) ||
        !cJSON_IsNumber(epoch_item))
        return refuse(wsi);
    double r=role_item->valuedouble, t=ttl_item->valuedouble;
    double u=uses_item->valuedouble, e=epoch_item->valuedouble;
    if ((r!=1 && r!=2) || !(t>=1 && t<=7u*24u*3600u) ||
        floor(t)!=t || !(u>=1 && u<=65535) || floor(u)!=u ||
        !(e>=0 && e<=65535) || e!=room->key_epoch || floor(e)!=e ||
        !cp_b32_decode(id_item->valuestring,idraw,sizeof(idraw),&outlen) ||
        outlen!=sizeof(idraw) || strlen(id_item->valuestring)!=26)
        return refuse(wsi);
    role=(unsigned)r;
    ttl=(uint64_t)t;
    uses=(unsigned)u;
    epoch=(unsigned)e;
    if (!director_web_api_verify_invite(room->opk,challenge,
            room->id,id_item->valuestring,ipk,(int)role,ttl,uses,
            (uint16_t)epoch,sig))
        return refuse(wsi);
    for (i=0;i<DIRECTOR_INVITES_MAX;i++)
        if (room->invites[i].used &&
            !strcmp(room->invites[i].id,id_item->valuestring))
            return refuse(wsi);
    if (!director_room_invite_available(room)) return refuse(wsi);
    for (i=0;i<DIRECTOR_INVITES_MAX;i++)
        if (!room->invites[i].used) {
            at=i;
            break;
        }
    if (at==DIRECTOR_INVITES_MAX) return refuse(wsi);
    {
        DirectorInvite *inv=&room->invites[at];
        memset(inv,0,sizeof(*inv));
        inv->used=1;
        memcpy(inv->id,id_item->valuestring,27);
        memcpy(inv->ipk,ipk,32);
        inv->role=(int)role;
        inv->epoch=(uint16_t)epoch;
        inv->expires=(uint64_t)time(NULL)+ttl;
        inv->max_uses=uses;
        memcpy(inv->osig,sig,64);
    }
    challenge_find(room->id)->used=0;
    room->dirty=1;
    reply=cJSON_CreateObject();
    if (!reply) return -1;
    cJSON_AddStringToObject(reply,"id",id_item->valuestring);
    cJSON_AddTrueToObject(reply,"ok");
    rc=send_json(wsi,HTTP_STATUS_OK,reply);
    cJSON_Delete(reply);
    return rc;
}
static int handle_invite_revoke(struct lws *wsi, const cJSON *body,
    const char *id) {
    DirectorRoom *room=NULL;
    const uint8_t *challenge=NULL;
    uint8_t sig[64];
    unsigned i;
    cJSON *reply;
    int rc;
    if (!get_sig(body,sig) || !owner_proof(body,&room,&challenge) ||
        strlen(id)!=26 ||
        !director_web_api_verify_revoke(room->opk,challenge,room->id,id,sig))
        return refuse(wsi);
    challenge_find(room->id)->used=0;
    for (i=0;i<DIRECTOR_INVITES_MAX;i++)
        if (room->invites[i].used && !strcmp(room->invites[i].id,id)) {
            room->invites[i].revoked=1;
            room->dirty=1;
            break;
        }
    reply=cJSON_CreateObject();
    if (!reply) return -1;
    cJSON_AddTrueToObject(reply,"ok");
    rc=send_json(wsi,HTTP_STATUS_OK,reply);
    cJSON_Delete(reply);
    return rc;
}
static int handle_lock(struct lws *wsi, const cJSON *body) {
    DirectorRoom *room=NULL;
    const uint8_t *challenge=NULL;
    uint8_t sig[64];
    const cJSON *lock_item;
    int locked;
    cJSON *reply;
    int rc;
    if (!get_sig(body,sig) || !owner_proof(body,&room,&challenge) ||
        !(lock_item=cJSON_GetObjectItemCaseSensitive(body,"locked")) ||
        !cJSON_IsBool(lock_item))
        return refuse(wsi);
    locked=cJSON_IsTrue(lock_item)?1:0;
    if (!director_web_api_verify_lock(room->opk,challenge,room->id,
            locked,sig))
        return refuse(wsi);
    challenge_find(room->id)->used=0;
    room->locked=locked;
    room->dirty=1;
    reply=cJSON_CreateObject();
    if (!reply) return -1;
    cJSON_AddTrueToObject(reply,"ok");
    rc=send_json(wsi,HTTP_STATUS_OK,reply);
    cJSON_Delete(reply);
    return rc;
}
static int handle_challenge(struct lws *wsi) {
    char room[64]={0};
    ApiChallenge *c;
    char b64[64];
    cJSON *reply;
    int rc;
    if (lws_get_urlarg_by_name_safe(wsi,"room",room,sizeof(room))<=0 ||
        strlen(room)!=26)
        return refuse(wsi);
    DirectorRoom *state=director_room_find(room);
    if (!state || state->is_lobby || !state->has_opk) return refuse(wsi);
    c=challenge_new(room);
    if (!c) return refuse(wsi);
    if (!cp_b64_encode(c->challenge,sizeof(c->challenge),b64,sizeof(b64)))
        return refuse(wsi);
    reply=cJSON_CreateObject();
    if (!reply) return -1;
    cJSON_AddStringToObject(reply,"challenge",b64);
    rc=send_json(wsi,HTTP_STATUS_OK,reply);
    cJSON_Delete(reply);
    return rc;
}
static void pow_record_creation_at(uint64_t now_us) {
    pow_creations[pow_creation_at % API_POW_CREATIONS]=now_us;
    pow_creation_at++;
}
static unsigned pow_recent_creations(uint64_t now_us) {
    unsigned i, recent=0;
    for (i=0;i<API_POW_CREATIONS;i++) {
        uint64_t at=pow_creations[i];
        if (at && now_us>=at && now_us-at<=API_POW_WINDOW_US) recent++;
    }
    return recent;
}
/* Idle 16 bits; 18 after four creations in the last minute, 20 after
   eight. The client caps acceptance at 20, so keep the ceiling there. */
static unsigned pow_bits_at(uint64_t now_us) {
    unsigned recent=pow_recent_creations(now_us);
    if (recent>=8) return API_POW_BITS_MAX;
    if (recent>=4) return API_POW_BITS_MIN+2;
    return API_POW_BITS_MIN;
}
static int pow_leading_zero(const uint8_t hash[32], unsigned bits) {
    unsigned zero=0, i;
    for (i=0;i<32;i++) {
        uint8_t v=hash[i];
        if (!v) { zero+=8; if (zero>=bits) return 1; continue; }
        while (!(v&0x80)) { zero++; v<<=1; if (zero>=bits) return 1; }
        break;
    }
    return zero>=bits;
}
static ApiPow *pow_verify(const uint8_t opk[32], const char *salt_b64,
    uint64_t nonce) {
    uint8_t salt[API_POW_SALT_BYTES], msg[API_POW_SALT_BYTES+8+32];
    uint8_t hash[32];
    size_t outlen=0;
    unsigned i;
    if (!opk || !salt_b64 ||
        !cp_b64_decode(salt_b64,salt,sizeof(salt),&outlen) ||
        outlen!=sizeof(salt)) return NULL;
    for (i=0;i<API_POW_CHALLENGES;i++) {
        ApiPow *p=&pow_challenges[i];
        if (!p->used ||
            director_now_us()-p->issued>API_CHALLENGE_TTL_US ||
            memcmp(p->salt,salt,sizeof(salt))) continue;
        memcpy(msg,salt,sizeof(salt));
        msg[16]=(uint8_t)(nonce>>56);
        msg[17]=(uint8_t)(nonce>>48);
        msg[18]=(uint8_t)(nonce>>40);
        msg[19]=(uint8_t)(nonce>>32);
        msg[20]=(uint8_t)(nonce>>24);
        msg[21]=(uint8_t)(nonce>>16);
        msg[22]=(uint8_t)(nonce>>8);
        msg[23]=(uint8_t)nonce;
        memcpy(msg+24,opk,32);
        if (p->bits<API_POW_BITS_MIN || p->bits>API_POW_BITS_MAX) return NULL;
        crypto_hash_sha256(hash,msg,sizeof(msg));
        return pow_leading_zero(hash,p->bits)?p:NULL;
    }
    return NULL;
}
static int handle_pow(struct lws *wsi) {
    ApiPow *p=NULL;
    char salt_b64[64];
    cJSON *reply;
    unsigned i;
    if (!quota_allows(wsi,DIRECTOR_QUOTA_POW)) return refuse_rate(wsi);
    for (i=0;i<API_POW_CHALLENGES;i++) {
        if (!pow_challenges[i].used ||
            director_now_us()-pow_challenges[i].issued>API_CHALLENGE_TTL_US) {
            p=&pow_challenges[i];
            break;
        }
    }
    if (!p) return refuse(wsi);
    memset(p,0,sizeof(*p));
    randombytes_buf(p->salt,sizeof(p->salt));
    p->issued=director_now_us();
    p->used=1;
    p->bits=pow_bits_at(p->issued);
    if (cp_b64_encode(p->salt,sizeof(p->salt),salt_b64,
            sizeof(salt_b64))==0) return refuse(wsi);
    reply=cJSON_CreateObject();
    if (!reply) return -1;
    cJSON_AddStringToObject(reply,"salt",salt_b64);
    cJSON_AddNumberToObject(reply,"bits",(double)p->bits);
    cJSON_AddNumberToObject(reply,"expires_s",120);
    {
        int rc=send_json(wsi,HTTP_STATUS_OK,reply);
        cJSON_Delete(reply);
        return rc<0?-1:1;
    }
}
static unsigned room_list_members(const DirectorRoom *room) {
    unsigned i, n=0;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        n+=(unsigned)(room->members[i].used?1:0);
    return n;
}

static const char *room_list_label(const DirectorRoom *room) {
    unsigned i, n=director_lobby_count();
    if (!room || !room->is_lobby) return "private room";
    for (i=0;i<n;i++)
        if (!strcmp(director_lobby_room(i),room->id))
            return director_lobby_name(i);
    return "lobby";
}

/* Public LAN room list (§6.6). Lobbies are joinable by id; private rooms
   are label + invite flag only, so scanning does not leak their ids. */
static int handle_room_list(struct lws *wsi) {
    cJSON *reply=cJSON_CreateObject(), *rooms=cJSON_CreateArray();
    unsigned i, count=0;
    int rc;
    if (!reply || !rooms) goto fail;
    cJSON_AddNumberToObject(reply,"v",1);
    cJSON_AddStringToObject(reply,"node",director_node_name());
    cJSON_AddStringToObject(reply,"fp",director_node_fp());
    for (i=0;i<DIRECTOR_ROOMS_MAX;i++) {
        DirectorRoom *room=director_room_at(i);
        cJSON *entry;
        if (!room || !room->used) continue;
        entry=cJSON_CreateObject();
        if (!entry) goto fail;
        cJSON_AddStringToObject(entry,"label",room_list_label(room));
        cJSON_AddBoolToObject(entry,"public",room->is_lobby);
        if (room->is_lobby)
            cJSON_AddStringToObject(entry,"room",room->id);
        else
            cJSON_AddBoolToObject(entry,"invite",1);
        cJSON_AddNumberToObject(entry,"members",
            (double)room_list_members(room));
        cJSON_AddNumberToObject(entry,"max",
            (double)director_room_member_limit(room));
        if (room->is_lobby)
            cJSON_InsertItemInArray(rooms,0,entry);
        else
            cJSON_AddItemToArray(rooms,entry);
        count++;
    }
    cJSON_AddNumberToObject(reply,"count",(double)count);
    cJSON_AddItemToObject(reply,"rooms",rooms);
    rc=send_json(wsi,HTTP_STATUS_OK,reply);
    cJSON_Delete(reply);
    return rc;
fail:
    cJSON_Delete(reply);
    cJSON_Delete(rooms);
    return -1;
}

static int handle_room_create(struct lws *wsi, const cJSON *body) {
    const cJSON *opk_item, *pow, *salt, *nonce, *token_item;
    uint8_t opk[32], raw[16];
    char id[27];
    size_t outlen=0;
    double nv;
    DirectorRoom *room=NULL;
    DirectorClientAddr client_addr;
    uint8_t creator_prefix[16];
    int enforce_prefix=0;
    ApiPow *proof;
    unsigned tries;
    cJSON *reply;
    if (!cJSON_IsObject(body) ||
        !(opk_item=cJSON_GetObjectItemCaseSensitive(body,"opk")) ||
        !cJSON_IsString(opk_item) ||
        !cp_b64_decode(opk_item->valuestring,opk,sizeof(opk),&outlen) ||
        outlen!=sizeof(opk) ||
        crypto_core_ed25519_is_valid_point(opk)!=1 ||
        !(pow=cJSON_GetObjectItemCaseSensitive(body,"pow")) ||
        !cJSON_IsObject(pow) ||
        !(salt=cJSON_GetObjectItemCaseSensitive(pow,"salt")) ||
        !cJSON_IsString(salt) ||
        !(nonce=cJSON_GetObjectItemCaseSensitive(pow,"nonce")) ||
        !cJSON_IsNumber(nonce) || !isfinite(nonce->valuedouble) ||
        nonce->valuedouble<0 || nonce->valuedouble>=9007199254740992.0 ||
        floor(nonce->valuedouble)!=nonce->valuedouble)
        return refuse(wsi);
    nv=nonce->valuedouble;
    proof=pow_verify(opk,salt->valuestring,(uint64_t)nv);
    if (!proof) return refuse(wsi);
    if (!quota_allows(wsi,DIRECTOR_QUOTA_ROOM_CREATE))
        return refuse_rate(wsi);
    if (trust_proxy) {
        if (!director_client_addr_wsi(wsi,trust_proxy,&client_addr))
            return refuse(wsi);
        director_client_prefix(&client_addr,creator_prefix);
        if (director_room_count_prefix(creator_prefix)>=
                DIRECTOR_ROOMS_PER_PREFIX_MAX)
            return refuse_quota(wsi);
        enforce_prefix=1;
    }
    if (room_creation_mode==DIRECTOR_ROOM_CREATION_INVITE) {
        token_item=cJSON_GetObjectItemCaseSensitive(body,"token");
        if (!cJSON_IsString(token_item) ||
            !director_creation_token_consume(token_item->valuestring))
            return refuse_invite(wsi);
    }
    proof->used=0;
    for (tries=0;tries<32;tries++) {
        randombytes_buf(raw,sizeof(raw));
        if (cp_b32_encode(raw,sizeof(raw),id,sizeof(id))!=26) continue;
        if (director_room_find(id)) continue;
        room=director_room_create(id,opk,director_now_us());
        if (room) {
            director_log("create room=%s",id);
            break;
        }
    }
    if (!room) return refuse(wsi);
    if (enforce_prefix) {
        memcpy(room->creator_prefix,creator_prefix,
            sizeof(room->creator_prefix));
        room->has_creator=1;
        room->dirty=1;
    }
    pow_record_creation_at(director_now_us());
    reply=cJSON_CreateObject();
    if (!reply) return -1;
    cJSON_AddStringToObject(reply,"room",id);
    {
        int rc=send_json(wsi,HTTP_STATUS_OK,reply);
        cJSON_Delete(reply);
        return rc<0?-1:1;
    }
}
/* Returns 0 for unhandled, 1 for handled-keep-open, -1 for answered. */
int director_web_api(struct lws *wsi, enum lws_callback_reasons reason,
    const char *uri, const void *in, size_t len) {
    char path[256];
    const char *query;
    size_t path_len;
    if (reason==LWS_CALLBACK_HTTP) {
        char *method_uri;
        int method_len;
        int method=lws_http_get_uri_and_method(wsi,&method_uri,&method_len);
        if (!uri) return 0;
        query=memchr(uri,'?',len);
        path_len=query?(size_t)(query-uri):len;
        if (!path_len || path_len>=sizeof(path)) return 0;
        memcpy(path,uri,path_len);
        path[path_len]=0;
        if (!strcmp(path,"/v1/pow") && !query) {
            if (room_creation_mode==DIRECTOR_ROOM_CREATION_CLOSED)
                return refuse_closed(wsi);
            return method==LWSHUMETH_GET?handle_pow(wsi):refuse(wsi);
        }
        if (!strcmp(path,"/v1/rooms") && method==LWSHUMETH_GET)
            return lan_enabled && director_lan_request_ok(wsi)?
                handle_room_list(wsi):refuse(wsi);
        if (!strcmp(path,"/v1/rooms")) {
            if (method!=LWSHUMETH_POST) return refuse(wsi);
            if (room_creation_mode==DIRECTOR_ROOM_CREATION_CLOSED)
                return refuse_closed(wsi);
            if (director_load_shedding())
                return refuse_busy(wsi);
            if (create_pending.wsi) return refuse(wsi);
            memset(&create_pending,0,sizeof(create_pending));
            create_pending.wsi=wsi;
            snprintf(create_pending.path,sizeof(create_pending.path),
                "%s",path);
            return 1;
        }
        if (!strcmp(path,"/v1/owner-challenge"))
            return method==LWSHUMETH_GET?handle_challenge(wsi):refuse(wsi);
        if (!strcmp(path,"/v1/invites") ||
            !strcmp(path,"/v1/rooms/lock")) {
            if (method!=LWSHUMETH_POST) return refuse(wsi);
            if (pending.wsi) return refuse(wsi);
            memset(&pending,0,sizeof(pending));
            pending.wsi=wsi;
            snprintf(pending.path,sizeof(pending.path),"%s",path);
            return 1;
        }
        if (!strncmp(path,"/v1/invites/",12) &&
            strlen(path)==12+26+8 &&
            !strcmp(path+12+26,"/revoke")) {
            if (method!=LWSHUMETH_POST) return refuse(wsi);
            if (pending.wsi) return refuse(wsi);
            memset(&pending,0,sizeof(pending));
            pending.wsi=wsi;
            snprintf(pending.path,sizeof(pending.path),"%s",path);
            return 1;
        }
        return 0;
    }
    if (reason==LWS_CALLBACK_HTTP_BODY) {
        if (create_pending.wsi==wsi) {
            if (!in || !len || len>API_BODY_MAX-create_pending.len) {
                memset(&create_pending,0,sizeof(create_pending));
                return refuse(wsi);
            }
            memcpy(create_pending.data+create_pending.len,in,(size_t)len);
            create_pending.len+=(size_t)len;
            return 1;
        }
        if (pending.wsi!=wsi) return 0;
        if (!in || !len || len>API_BODY_MAX-pending.len) {
            memset(&pending,0,sizeof(pending));
            return refuse(wsi);
        }
        memcpy(pending.data+pending.len,in,(size_t)len);
        pending.len+=(size_t)len;
        return 1;
    }
    if (reason==LWS_CALLBACK_HTTP_BODY_COMPLETION) {
        cJSON *body;
        int rc;
        if (create_pending.wsi==wsi) {
            create_pending.data[create_pending.len]=0;
            body=cp_parse_object((const char *)create_pending.data,
                create_pending.len);
            if (!body) {
                memset(&create_pending,0,sizeof(create_pending));
                return refuse(wsi);
            }
            rc=handle_room_create(wsi,body);
            cJSON_Delete(body);
            memset(&create_pending,0,sizeof(create_pending));
            return rc;
        }
        if (pending.wsi!=wsi) return 0;
        pending.data[pending.len]=0;
        body=cp_parse_object((const char *)pending.data,pending.len);
        if (!body) {
            memset(&pending,0,sizeof(pending));
            return refuse(wsi);
        }
        if (!strncmp(pending.path,"/v1/invites",11) && !pending.path[11])
            rc=handle_invite_create(wsi,body);
        else if (!strncmp(pending.path,"/v1/invites/",12) &&
            strlen(pending.path)==12+26+8)
            rc=handle_invite_revoke(wsi,body,pending.path+12);
        else if (!strcmp(pending.path,"/v1/rooms/lock"))
            rc=handle_lock(wsi,body);
        else rc=refuse(wsi);
        cJSON_Delete(body);
        memset(&pending,0,sizeof(pending));
        return rc;
    }
    if (reason==LWS_CALLBACK_CLOSED_HTTP ||
        reason==LWS_CALLBACK_HTTP_DROP_PROTOCOL) {
        if (pending.wsi==wsi) memset(&pending,0,sizeof(pending));
        if (create_pending.wsi==wsi)
            memset(&create_pending,0,sizeof(create_pending));
        return 0;
    }
    return 0;
}
