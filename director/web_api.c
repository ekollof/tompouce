/* Owner-authenticated web console API (§6.4). Bounded challenge table;
   Ed25519 signatures over fixed domain-separated messages prove owner
   key possession without ever exposing the owner seed to the director. */
#include "web_api.h"
#include "collab_proto.h"
#include "room.h"
#include <cjson/cJSON.h>
#include <libwebsockets.h>
#include <math.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define API_CHALLENGES 16
#define API_CHALLENGE_TTL_US (120u*1000000u)
#define API_BODY_MAX 8192
typedef struct {
    int used;
    char room[27];
    uint8_t challenge[DIRECTOR_API_CHALLENGE_BYTES];
    uint64_t issued;
} ApiChallenge;
static ApiChallenge challenges[API_CHALLENGES];
void director_web_api_reset(void) {
    memset(challenges,0,sizeof(challenges));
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
    unsigned char *p=buf+LWS_PRE, *end=buf+sizeof(buf);
    char *text=cJSON_PrintUnformatted(obj);
    static const unsigned char type_header[]="content-type:";
    static const unsigned char json_type[]="application/json";
    static const unsigned char no_store[]="no-store";
    int n;
    if (!text) return -1;
    if (lws_add_http_header_status(wsi,(unsigned int)code,&p,end) ||
        lws_add_http_header_content_length(wsi,(lws_filepos_t)strlen(text),
            &p,end) ||
        lws_add_http_header_by_name(wsi,type_header,json_type,
            (int)(sizeof(json_type)-1),&p,end) ||
        lws_add_http_header_by_name(wsi,
            (const unsigned char *)"cache-control:",no_store,
            (int)(sizeof(no_store)-1),&p,end) ||
        lws_finalize_http_header(wsi,&p,end)) {
        free(text);
        return -1;
    }
    n=(int)(p-(buf+LWS_PRE));
    if (lws_write(wsi,buf+LWS_PRE,(size_t)n,LWS_WRITE_HTTP_HEADERS)!=n) {
        free(text);
        return -1;
    }
    n=(int)lws_write(wsi,(unsigned char *)text,strlen(text),
        LWS_WRITE_HTTP_FINAL);
    free(text);
    return n>0?lws_http_transaction_completed(wsi):-1;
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
static struct {
    struct lws *wsi;
    unsigned char data[API_BODY_MAX+1];
    size_t len;
} pending;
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
/* Returns 0 for unhandled, 1 for handled-keep-open, -1 for answered. */
int director_web_api(struct lws *wsi, enum lws_callback_reasons reason,
    const char *uri, const void *in, size_t len) {
    char path[256];
    const char *query;
    size_t path_len;
    if (!uri) return 0;
    query=strchr(uri,'?');
    path_len=query?(size_t)(query-uri):strlen(uri);
    if (!path_len || path_len>=sizeof(path)) return 0;
    memcpy(path,uri,path_len);
    path[path_len]=0;
    if (reason==LWS_CALLBACK_HTTP) {
        if (!strncmp(path,"/v1/owner-challenge",19) && !query)
            return refuse(wsi);
        if (!strncmp(path,"/v1/owner-challenge",19))
            return handle_challenge(wsi);
        if (!strcmp(path,"/v1/invites") ||
            !strcmp(path,"/v1/rooms/lock")) {
            if (pending.wsi) return refuse(wsi);
            memset(&pending,0,sizeof(pending));
            pending.wsi=wsi;
            return 1;
        }
        if (!strncmp(path,"/v1/invites/",12) &&
            strlen(path)==12+26+8 &&
            !strcmp(path+12+26,"/revoke")) {
            if (pending.wsi) return refuse(wsi);
            memset(&pending,0,sizeof(pending));
            pending.wsi=wsi;
            return 1;
        }
        return 0;
    }
    if (reason==LWS_CALLBACK_HTTP_BODY) {
        if (pending.wsi!=wsi) return 0;
        if (!in || !len || pending.len+(size_t)len>API_BODY_MAX) {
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
        if (pending.wsi!=wsi) return 0;
        pending.data[pending.len]=0;
        body=cp_parse_object((const char *)pending.data,pending.len);
        if (!body) {
            memset(&pending,0,sizeof(pending));
            return refuse(wsi);
        }
        if (!strncmp(path,"/v1/invites",11) && !uri[11])
            rc=handle_invite_create(wsi,body);
        else if (!strncmp(uri,"/v1/invites/",12) &&
            strlen(uri)==12+26+8)
            rc=handle_invite_revoke(wsi,body,uri+12);
        else if (!strcmp(uri,"/v1/rooms/lock"))
            rc=handle_lock(wsi,body);
        else rc=refuse(wsi);
        cJSON_Delete(body);
        memset(&pending,0,sizeof(pending));
        return rc;
    }
    if (reason==LWS_CALLBACK_CLOSED ||
        reason==LWS_CALLBACK_HTTP_DROP_PROTOCOL) {
        if (pending.wsi==wsi) memset(&pending,0,sizeof(pending));
        return 0;
    }
    return 0;
}
