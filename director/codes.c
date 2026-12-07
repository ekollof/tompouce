/* Join-code store and HTTP lookup (§14.4, §6.3). Ciphertext only: the
   director keeps the wrapped invite and its public KDF parameters, and
   answers unknown codes with a decoy of the same shape so lookups are
   indistinguishable. Memory-only and bounded. */
#include "codes.h"
#include <cjson/cJSON.h>
#include <libwebsockets.h>
#include "client_limit.h"
#include "collab_link.h"
#include "collab_proto.h"
#ifndef DIRECTOR_CODES_STANDALONE
#include "room.h"
#endif
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static DirectorCode codes[DIRECTOR_CODE_MAX];
static int codes_trust_proxy=0;
static uint8_t decoy_key[crypto_generichash_KEYBYTES];
static int decoy_key_ready;
static const char alphabet[]="ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
void director_codes_set_trust_proxy(int on) {
    codes_trust_proxy=on?1:0;
}
static uint64_t codes_now_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (uint64_t)now.tv_sec*1000000u+(uint64_t)now.tv_nsec/1000u;
}
static int code_live(const DirectorCode *c);
int director_code_valid(const char *code) {
    size_t i;
    if (!code || strlen(code)!=DIRECTOR_CODE_LEN) return 0;
    for (i=0;i<DIRECTOR_CODE_LEN;i++) {
        if (i==4 || i==9) {
            if (code[i]!='-') return 0;
            continue;
        }
        if (!strchr(alphabet,code[i])) return 0;
    }
    return 1;
}
int director_code_add(const char *room, const char *invite_id,
    const char *code, const uint8_t *w, size_t wlen,
    const uint8_t salt[16], uint32_t memlimit, unsigned ops) {
    DirectorCode *slot=NULL;
    uint8_t idraw[16];
    size_t outlen=0;
    unsigned i;
    if (!room || strlen(room)!=26 || !invite_id ||
        strlen(invite_id)!=26 ||
        !cp_b32_decode(invite_id,idraw,sizeof(idraw),&outlen) ||
        outlen!=sizeof(idraw) || !director_code_valid(code) ||
        !w || !wlen || wlen>DIRECTOR_CODE_W_MAX || !salt ||
        memlimit<(16u*1024u*1024u) || memlimit>(512u*1024u*1024u) ||
        ops<1 || ops>10 ||
        (wlen==CL_CODE_W_V2 &&
         (memlimit!=CL_CODE_MEMLIMIT || ops!=CL_CODE_OPS)))
        return 0;
    for (i=0;i<DIRECTOR_CODE_MAX;i++)
        if (codes[i].used && !strcmp(codes[i].code,code)) {
            if (code_live(&codes[i]) && (strcmp(codes[i].room,room) ||
                strcmp(codes[i].invite_id,invite_id)))
                return 0;
            slot=&codes[i];
            break;
        }
    if (!slot) {
        for (i=0;i<DIRECTOR_CODE_MAX;i++)
            if (!codes[i].used) {
                slot=&codes[i];
                break;
            }
    }
    /* Reuse a code whose invite has expired, been revoked, exhausted,
       rotated or deleted instead of refusing new invites forever. */
    if (!slot) {
        for (i=0;i<DIRECTOR_CODE_MAX;i++)
            if (codes[i].used && !code_live(&codes[i])) {
                slot=&codes[i];
                break;
            }
    }
    if (!slot) return 0;
    memset(slot,0,sizeof(*slot));
    memcpy(slot->code,code,DIRECTOR_CODE_LEN+1);
    memcpy(slot->room,room,27);
    memcpy(slot->invite_id,invite_id,27);
    memcpy(slot->w,w,wlen);
    slot->wlen=wlen;
    memcpy(slot->salt,salt,sizeof(slot->salt));
    slot->memlimit=memlimit;
    slot->ops=ops;
    slot->used=1;
    return 1;
}
const DirectorCode *director_code_find(const char *code) {
    unsigned i;
    if (!director_code_valid(code)) return NULL;
    for (i=0;i<DIRECTOR_CODE_MAX;i++)
        if (codes[i].used && !strcmp(codes[i].code,code))
            return &codes[i];
    return NULL;
}
void director_codes_reset(void) {
    memset(codes,0,sizeof(codes));
    sodium_memzero(decoy_key,sizeof(decoy_key));
    decoy_key_ready=0;
}
static int send_json(struct lws *wsi, const char *text, size_t len) {
    unsigned char buf[LWS_PRE+4096];
    unsigned char *p=buf+LWS_PRE, *end=buf+sizeof(buf);
    static const unsigned char type_header[]="content-type:";
    static const unsigned char json_type[]="application/json";
    static const unsigned char no_store[]="no-store";
    static const unsigned char nosniff[]="nosniff";
    int n;
    if (lws_add_http_header_status(wsi,HTTP_STATUS_OK,&p,end) ||
        lws_add_http_header_content_length(wsi,(lws_filepos_t)len,&p,end) ||
        lws_add_http_header_by_name(wsi,type_header,json_type,
            (int)(sizeof(json_type)-1),&p,end) ||
        lws_add_http_header_by_name(wsi,
            (const unsigned char *)"cache-control:",no_store,
            (int)(sizeof(no_store)-1),&p,end) ||
        lws_add_http_header_by_name(wsi,
            (const unsigned char *)"x-content-type-options:",nosniff,
            (int)(sizeof(nosniff)-1),&p,end) ||
        lws_finalize_http_header(wsi,&p,end))
        return -1;
    n=(int)(p-(buf+LWS_PRE));
    if (lws_write(wsi,buf+LWS_PRE,(size_t)n,LWS_WRITE_HTTP_HEADERS)!=n)
        return -1;
    if (len>sizeof(buf)-LWS_PRE) return -1;
    memcpy(buf+LWS_PRE,text,len);
    n=lws_write(wsi,buf+LWS_PRE,len,LWS_WRITE_HTTP_FINAL);
    return n==(int)len?lws_http_transaction_completed(wsi):-1;
}
/* A code is live only while its invite is still usable: same room and
   epoch, not revoked, unexpired and not exhausted. Room deletion makes
   the lookup fail too, so the HTTP path answers with a decoy. */
#ifdef DIRECTOR_CODES_STANDALONE
static int code_live(const DirectorCode *c) {
    (void)c;
    return 1;
}
#else
static int code_live(const DirectorCode *c) {
    DirectorRoom *room;
    time_t now=time(NULL);
    unsigned i;
    if (!c) return 0;
    room=director_room_find(c->room);
    if (!room) return 0;
    for (i=0;i<DIRECTOR_INVITES_MAX;i++) {
        const DirectorInvite *inv=&room->invites[i];
        if (inv->used && !strcmp(inv->id,c->invite_id))
            return !inv->revoked && inv->epoch==room->key_epoch &&
                (uint64_t)now<inv->expires && inv->uses<inv->max_uses;
    }
    return 0;
}
#endif
int director_codes_http(struct lws *wsi, enum lws_callback_reasons reason,
    const char *uri) {
    static const char prefix[]="/v1/codes/";
    const char *code;
    const DirectorCode *found;
    DirectorClientAddr addr;
    uint8_t decoy[CL_CODE_W_V2+16];
    const uint8_t *salt;
    cJSON *obj=NULL;
    char w_b64[DIRECTOR_CODE_W_MAX*2], salt_b64[32], *text=NULL;
    size_t len;
    const uint8_t *blob;
    uint32_t memlimit;
    unsigned ops;
    int result=0;
    if (reason!=LWS_CALLBACK_HTTP || !uri ||
        strncmp(uri,prefix,sizeof(prefix)-1)!=0)
        return 0;
    if (!director_client_addr_wsi(wsi,codes_trust_proxy,&addr)) return -1;
    if (!director_quota_take(&addr,DIRECTOR_QUOTA_CODE_LOOKUP,codes_now_us())) {
        lws_return_http_status(wsi,429u,NULL);
        return -1;
    }
    code=uri+sizeof(prefix)-1;
    found=director_code_find(code);
    if (found && !code_live(found)) found=NULL;
    if (found) {
        blob=found->w;
        len=found->wlen;
        salt=found->salt;
        memlimit=found->memlimit;
        ops=found->ops;
    } else {
        uint8_t seed[randombytes_SEEDBYTES];
        if (!decoy_key_ready) {
            randombytes_buf(decoy_key,sizeof(decoy_key));
            decoy_key_ready=1;
        }
        if (crypto_generichash(seed,sizeof(seed),(const uint8_t *)code,
                strlen(code),decoy_key,sizeof(decoy_key))!=0) return -1;
        randombytes_buf_deterministic(decoy,sizeof(decoy),seed);
        sodium_memzero(seed,sizeof(seed));
        len=CL_CODE_W_V2;
        memlimit=CL_CODE_MEMLIMIT;
        ops=CL_CODE_OPS;
        blob=decoy;
        salt=decoy+len;
    }
    if (cp_b64_encode(blob,len,w_b64,sizeof(w_b64))==0 ||
        cp_b64_encode(salt,16,salt_b64,
            sizeof(salt_b64))==0) {
        sodium_memzero(w_b64,sizeof(w_b64));
        return -1;
    }
    obj=cJSON_CreateObject();
    if (!obj) {
        sodium_memzero(w_b64,sizeof(w_b64));
        return -1;
    }
    {
        cJSON *kdf=cJSON_CreateObject();
        if (!kdf) {
            cJSON_Delete(obj);
            sodium_memzero(w_b64,sizeof(w_b64));
            return -1;
        }
        cJSON_AddStringToObject(kdf,"alg","argon2id13");
        cJSON_AddStringToObject(kdf,"salt",salt_b64);
        cJSON_AddNumberToObject(kdf,"memlimit",(double)memlimit);
        cJSON_AddNumberToObject(kdf,"ops",(double)ops);
        cJSON_AddItemToObject(obj,"kdf",kdf);
    }
    cJSON_AddStringToObject(obj,"w",w_b64);
    if (found && len!=CL_CODE_W_V2)
        cJSON_AddStringToObject(obj,"room",found->room);
    text=cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    sodium_memzero(w_b64,sizeof(w_b64));
    if (!text) return -1;
    result=send_json(wsi,text,strlen(text));
    free(text);
    return result;
}
