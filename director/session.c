#include "session.h"
#include "codes.h"
#include "collab_proto.h"
#include "collab_crypto.h"
#include "load.h"
#include "log.h"
#include "store.h"
#include <cjson/cJSON.h>
#include <libwebsockets.h>
#include <math.h>
#include <sodium.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define DIRECTOR_HELLO_TIMEOUT_US 5000000u
#define DIRECTOR_PROFILE_MAX 4096
#define DIRECTOR_NAME_MAX 128
static DirectorSession *sessions[DIRECTOR_SESSIONS_MAX];
static unsigned session_count=0;
static unsigned session_cap=DIRECTOR_SESSIONS_MAX;
static size_t session_tx_max=DIRECTOR_SESSION_TX_MAX;
/* Monotonic start time for the uptime gauge, captured at init. */
static uint64_t start_us=0;
/* Recent evals for ack relay: eval_seq -> author member id. */
#define DIRECTOR_RECENT_EVALS 64
static struct {
    DirectorRoom *room;
    uint64_t seq;
    uint32_t member;
} recent_evals[DIRECTOR_RECENT_EVALS];
static unsigned recent_pos=0;
void director_sessions_init(void) {
    memset(sessions,0,sizeof(sessions));
    memset(recent_evals,0,sizeof(recent_evals));
    session_count=0;
    session_cap=DIRECTOR_SESSIONS_MAX;
    session_tx_max=DIRECTOR_SESSION_TX_MAX;
    start_us=director_now_us();
    recent_pos=0;
}
/* Monotonic start time for the uptime gauge. */
uint64_t director_uptime_s(void) {
    uint64_t now=director_now_us();
    return start_us && now>=start_us ? (now-start_us)/1000000u : 0;
}
/* Open transports (pre- and post-auth). Aggregate count only; the
   health endpoint reports it without exposing who is connected. */
unsigned director_session_count(void) {
    return session_count;
}
unsigned director_session_capacity(void) {
    return session_cap;
}
void director_session_set_limits(unsigned max_connections,
    size_t max_queued_bytes) {
    if (max_connections>=1 && max_connections<=DIRECTOR_SESSIONS_MAX)
        session_cap=max_connections;
    if (max_queued_bytes>=4096 && max_queued_bytes<=DIRECTOR_SESSION_TX_MAX)
        session_tx_max=max_queued_bytes;
}
size_t director_session_tx_max(void) {
    return session_tx_max;
}
DirectorSession *director_session_create(struct lws *wsi) {
    DirectorSession *session;
    unsigned i;
    if (session_count>=session_cap) return NULL;
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++)
        if (!sessions[i]) break;
    if (i>=DIRECTOR_SESSIONS_MAX) return NULL;
    session=calloc(1,sizeof(*session));
    if (!session) return NULL;
    session->wsi=wsi;
    session->connected_us=director_now_us();
    session->last_rx_us=session->connected_us;
    director_bucket_init(&session->bucket,session->connected_us);
    sessions[i]=session;
    session_count++;
    return session;
}
static void tx_free_list(CpTx *head) {
    while (head) {
        CpTx *next=head->next;
        free(head->data);
        free(head);
        head=next;
    }
}
void director_session_free(DirectorSession *session) {
    unsigned i;
    if (!session) return;
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++)
        if (sessions[i]==session) {
            sessions[i]=NULL;
            session_count--;
            break;
        }
    if (session->member) {
        /* Presence ends with the connection, but the member record and
           its resume token survive for reconnect (see the sweep). */
        session->member=NULL;
        session->joined=0;
    }
    tx_free_list(session->tx_head);
    free(session->rx);
    free(session);
}
DirectorSession *director_session_lookup(struct lws *wsi) {
    unsigned i;
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++)
        if (sessions[i] && sessions[i]->wsi==wsi) return sessions[i];
    return NULL;
}
static int session_enqueue(DirectorSession *session, const uint8_t *data,
    size_t len, int binary) {
    const size_t limit=session_tx_max;
    CpTx *node;
    if (!session || session->tx_failed || !data || !len) return 0;
    if (len>limit-sizeof(*node)-LWS_PRE ||
        session->tx_bytes>limit-len-sizeof(*node)-LWS_PRE) goto fail;
    node=malloc(sizeof(*node));
    if (!node) goto fail;
    node->data=malloc((size_t)LWS_PRE+len);
    if (!node->data) {
        free(node);
        goto fail;
    }
    memcpy(node->data+LWS_PRE,data,len);
    node->len=len;
    node->sent=0;
    node->binary=binary;
    node->next=NULL;
    if (session->tx_tail) session->tx_tail->next=node;
    else session->tx_head=node;
    session->tx_tail=node;
    session->tx_bytes+=len+sizeof(*node)+LWS_PRE;
    lws_callback_on_writable(session->wsi);
    return 1;
fail:
    session->tx_failed=1;
    lws_callback_on_writable(session->wsi);
    return 0;
}
int director_session_send(DirectorSession *session, const char *text,
    size_t len) {
    return session_enqueue(session,(const uint8_t *)text,len,0);
}
int director_session_send_binary(DirectorSession *session, const uint8_t *data,
    size_t len) {
    return session_enqueue(session,data,len,1);
}
int director_session_flush(DirectorSession *session) {
    /* One message per WRITABLE turn: back-to-back lws_write calls after
       a large fragmented send have been observed going out without WS
       framing (the peer then sees a phantom continuation and stalls),
       so each node gets its own turn and re-arms if more remain. */
    CpTx *node=session->tx_head;
    int protocol, written;
    if (!node) return 0;
    protocol=node->binary?LWS_WRITE_BINARY:LWS_WRITE_TEXT;
    written=lws_write(session->wsi,node->data+LWS_PRE+node->sent,
        node->len-node->sent,(enum lws_write_protocol)protocol);
    if (written<0) {
        session->tx_failed=1;
        return 0;
    }
    if (written>(int)(node->len-node->sent))
        written=(int)(node->len-node->sent);
    node->sent+=(size_t)written;
    if (node->sent<node->len) {
        lws_callback_on_writable(session->wsi);
        return 1;
    }
    session->tx_head=node->next;
    session->tx_bytes-=node->len+sizeof(*node)+LWS_PRE;
    if (!session->tx_head) session->tx_tail=NULL;
    free(node->data);
    free(node);
    if (session->tx_head) lws_callback_on_writable(session->wsi);
    return 0;
}
void director_broadcast_text(DirectorRoom *room, DirectorSession *except,
    const char *text, size_t len) {
    unsigned i;
    if (!room || !text) return;
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        DirectorSession *peer=sessions[i];
        if (peer && peer!=except && peer->room==room && peer->member)
            session_enqueue(peer,(const uint8_t *)text,len,0);
    }
}
void director_broadcast_binary(DirectorRoom *room, DirectorSession *except,
    const uint8_t *frame, size_t len) {
    unsigned i;
    if (!room || !frame) return;
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        DirectorSession *peer=sessions[i];
        if (peer && peer!=except && peer->room==room && peer->member)
            session_enqueue(peer,frame,len,1);
    }
}
/* --- JSON builders (caller frees the printed string) --- */
static char *json_print(cJSON *obj) {
    char *text;
    if (!obj) return NULL;
    text=cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    return text;
}
static void json_add_cycle(cJSON *obj, const char *key, uint64_t num,
    unsigned den) {
    cJSON *pair=cJSON_CreateArray();
    if (!pair) return;
    cJSON_AddItemToArray(pair,cJSON_CreateNumber((double)num));
    cJSON_AddItemToArray(pair,cJSON_CreateNumber((double)den));
    cJSON_AddItemToObject(obj,key,pair);
}
static char *build_error(CpError code, const char *msg, int has_id,
    uint32_t id) {
    cJSON *obj=cJSON_CreateObject();
    if (!obj) return NULL;
    cJSON_AddStringToObject(obj,"t","error");
    if (has_id) cJSON_AddNumberToObject(obj,"ref",(double)id);
    cJSON_AddStringToObject(obj,"code",cp_error_string(code));
    if (msg) cJSON_AddStringToObject(obj,"msg",msg);
    return json_print(obj);
}
/* Operator visibility for sync debugging (hosting.md §10): room and
   member ids only, never keys, tokens, blobs, profiles or addresses. */
static const char *debug_lobby_name(const char *room_id) {
    unsigned i, n=director_lobby_count();
    if (!room_id) return NULL;
    for (i=0;i<n;i++)
        if (!strcmp(director_lobby_room(i),room_id))
            return director_lobby_name(i);
    return NULL;
}
static unsigned room_member_count(const DirectorRoom *room) {
    unsigned i, n=0;
    if (!room) return 0;
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
        n+=(unsigned)(room->members[i].used?1:0);
    return n;
}
static unsigned room_members_after(const DirectorRoom *room, int leaving) {
    unsigned n=room_member_count(room);
    return leaving && n?n-1:n;
}
static void send_error(DirectorSession *s, CpError code, const char *msg,
    int has_id, uint32_t id) {
    char *text=build_error(code,msg,has_id,id);
    if (!text) return;
    director_session_send(s,text,strlen(text));
    free(text);
    /* Operator visibility for sync debugging (hosting.md §10): every
       refused admission, schema, permission and rate-limit failure in
       one place, with room and member when known. Client-controlled
       text is flattened to one line so logs stay greppable. */
    {
        char clean[128], membuf[16];
        size_t i, n=0;
        const char *room="-", *member="-";
        if (s && s->room && s->room->used) room=s->room->id;
        if (s && s->member) {
            snprintf(membuf,sizeof(membuf),"%u",s->member->id);
            member=membuf;
        }
        if (msg) {
            for (i=0;msg[i] && n+1<sizeof(clean);i++) {
                unsigned char c=(unsigned char)msg[i];
                clean[n++]=c<0x20 || c==0x7f?' ':(char)c;
            }
        }
        clean[n]=0;
        director_log("error room=%s member=%s code=%s msg=%s",
            room,member,cp_error_string(code),clean);
    }
}
static void send_ack(DirectorSession *s, uint32_t id) {
    cJSON *obj=cJSON_CreateObject();
    char *text;
    if (!obj) return;
    cJSON_AddStringToObject(obj,"t","ack");
    cJSON_AddNumberToObject(obj,"ref",(double)id);
    text=json_print(obj);
    if (!text) return;
    director_session_send(s,text,strlen(text));
    free(text);
}
static void close_with(DirectorSession *s, int status, const char *reason) {
    unsigned char buffer[128];
    size_t len=reason?strlen(reason):0;
    if (!s || !s->wsi) return;
    if (len>sizeof(buffer)) len=sizeof(buffer);
    if (reason) memcpy(buffer,reason,len);
    lws_close_reason(s->wsi,(enum lws_close_status)status,buffer,len);
    /* lws_close_reason() only stages the reason: the connection ends
       when the protocol callback returns -1 (see the WRITABLE case in
       main.c), after queued frames flush so the peer sees errors first.
       The nudge covers sweep-context closes; RECEIVE-context closes get
       their writable the same way. */
    s->close_requested=1;
    lws_callback_on_writable(s->wsi);
}
/* --- hello --- */
static int has_cap(const void *obj, const char *want) {
    const cJSON *caps=cJSON_GetObjectItemCaseSensitive(
        (const cJSON *)obj,"caps");
    const cJSON *item;
    if (!cJSON_IsArray(caps)) return 0;
    for (item=caps->child;item;item=item->next)
        if (cJSON_IsString(item) && item->valuestring &&
            !strcmp(item->valuestring,want)) return 1;
    return 0;
}
static void handle_hello(DirectorSession *s, const CpMsg *msg,
    const DirectorConfig *config) {
    cJSON *obj, *server, *limits;
    char *text, challenge[64];
    char client_version[128];
    const char *version=NULL;
    (void)config;
    obj=(cJSON *)msg->owned;
    {
        const cJSON *protos=cJSON_GetObjectItemCaseSensitive(obj,"proto");
        const cJSON *item;
        int ok=0;
        if (!cJSON_IsArray(protos)) {
            send_error(s,CP_E_SCHEMA,"proto must be an array",msg->has_id,
                msg->id);
            return;
        }
        for (item=protos->child;item;item=item->next)
            if (cJSON_IsNumber(item) && item->valuedouble==1) ok=1;
        if (!ok) {
            send_error(s,CP_E_PROTO,"no common protocol major",msg->has_id,
                msg->id);
            close_with(s,1002,"no common protocol");
            return;
        }
    }
    if (!has_cap(obj,"e2e")) {
        send_error(s,CP_E_PERM,"e2e capability required",msg->has_id,msg->id);
        return;
    }
    int slider_echo=has_cap(obj,"slider-echo");
    int doc_resync=has_cap(obj,CP_CAP_RESYNC);
    {
        const cJSON *client=cJSON_GetObjectItemCaseSensitive(obj,"client");
        if (client && cJSON_IsObject(client)) {
            const cJSON *v=cJSON_GetObjectItemCaseSensitive(client,"version");
            if (cJSON_IsString(v) && v->valuestring) version=v->valuestring;
        }
    }
    if (version) {
        size_t n=strlen(version);
        if (n>=sizeof(client_version)) n=sizeof(client_version)-1;
        memcpy(client_version,version,n);
        client_version[n]=0;
    } else {
        memcpy(client_version,"unknown",8);
    }
    randombytes_buf(s->challenge,sizeof(s->challenge));
    cp_b64_encode(s->challenge,sizeof(s->challenge),challenge,
        sizeof(challenge));
    obj=cJSON_CreateObject();
    if (!obj) return;
    server=cJSON_CreateObject();
    limits=cJSON_CreateObject();
    if (!server || !limits) {
        cJSON_Delete(obj);
        if (server) cJSON_Delete(server);
        if (limits) cJSON_Delete(limits);
        return;
    }
    cJSON_AddStringToObject(obj,"t","welcome");
    cJSON_AddNumberToObject(obj,"proto",1);
    {
        cJSON *caps=cJSON_CreateArray();
        if (caps) {
            cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
            cJSON_AddItemToArray(caps,cJSON_CreateString("slider-echo"));
            cJSON_AddItemToArray(caps,cJSON_CreateString(CP_CAP_RESYNC));
            cJSON_AddItemToObject(obj,"caps",caps);
        }
    }
    cJSON_AddStringToObject(obj,"challenge",challenge);
    cJSON_AddStringToObject(server,"name",config->server_name);
    cJSON_AddStringToObject(server,"version",config->server_version);
    cJSON_AddStringToObject(server,"source",config->server_source);
    cJSON_AddItemToObject(obj,"server",server);
    cJSON_AddNumberToObject(limits,"ctrl",CP_CONTROL_MAX);
    cJSON_AddNumberToObject(limits,"update",CP_BIN_PAYLOAD_MAX);
    cJSON_AddNumberToObject(limits,"eval_body",CP_EVAL_BODY_MAX);
    cJSON_AddItemToObject(obj,"limits",limits);
    cJSON_AddNumberToObject(obj,"now_us",(double)director_now_us());
    text=json_print(obj);
    if (!text) return;
    director_session_send(s,text,strlen(text));
    free(text);
    s->slider_echo=slider_echo;
    s->doc_resync=doc_resync;
    s->phase=1;
}
/* --- auth --- */
static int verify_sig(const uint8_t *pk, const uint8_t *sig,
    const uint8_t *challenge, const char *room) {
    static const char context[]="tompouce-collab-v1";
    uint8_t msg[sizeof(context)-1+32+26+32];
    memcpy(msg,context,sizeof(context)-1);
    memcpy(msg+sizeof(context)-1,challenge,32);
    memcpy(msg+sizeof(context)-1+32,room,26);
    memcpy(msg+sizeof(context)-1+32+26,pk,32);
    return crypto_sign_verify_detached(sig,msg,sizeof(msg),pk)==0;
}
/* Verifies the Phase-1 bootstrap proof without touching shared state, so
   a bad proof never consumes a room slot (reviewer note). Returns 1 with
   nothing sent on success; otherwise sends the error and returns 0. */
static int check_bootstrap_proof(DirectorSession *s, const void *obj,
    const char *room_id, const uint8_t *pk, const DirectorConfig *config,
    const CpMsg *msg) {
    uint8_t mac[32], material[32+26+32], proof[32];
    size_t proof_len=0;
    if (!config->has_admission_key ||
        !cp_get_b64(obj,"proof",proof,sizeof(proof),
        &proof_len) || proof_len!=sizeof(proof)) {
        send_error(s,CP_E_AUTH,"proof required to claim",
            msg->has_id,msg->id);
        return 0;
    }
    memcpy(material,s->challenge,32);
    memcpy(material+32,room_id,26);
    memcpy(material+32+26,pk,32);
    crypto_generichash(mac,sizeof(mac),material,sizeof(material),
        config->admission_key,sizeof(config->admission_key));
    if (sodium_memcmp(mac,proof,32)!=0) {
        send_error(s,CP_E_AUTH,"bad proof",msg->has_id,msg->id);
        return 0;
    }
    return 1;
}
static void auth_success(DirectorSession *s, DirectorRoom *room,
    DirectorMember *member, const CpMsg *msg) {
    cJSON *obj;
    char *text, pk[64], resume[64];
    unsigned i;
    s->room=room;
    /* One live session per member: a re-auth replaces the old one. */
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        DirectorSession *peer=sessions[i];
        if (peer && peer!=s && peer->member==member) {
            director_log("leave room=%s member=%u replaced members=%u",
                room->id,member->id,room_member_count(room));
            peer->member=NULL;
            peer->room=NULL;
            peer->joined=0;
            close_with(peer,1000,"replaced");
        }
    }
    s->member=member;
    s->joined=0;
    if (s->has_peer_prefix) {
        memcpy(member->peer_prefix,s->peer_prefix,
            sizeof(member->peer_prefix));
        member->has_peer_prefix=1;
    }
    if (member->is_owner && s->has_peer_prefix)
        director_room_note_owner_prefix(room,s->peer_prefix);
    member->last_seen_us=director_now_us();
    randombytes_buf(member->resume.key,sizeof(member->resume.key));
    member->resume.present=1;
    member->resume.issued_us=director_now_us();
    cp_b64_encode(member->pk,sizeof(member->pk),pk,sizeof(pk));
    cp_b64_encode(member->resume.key,sizeof(member->resume.key),resume,
        sizeof(resume));
    obj=cJSON_CreateObject();
    if (!obj) return;
    cJSON_AddStringToObject(obj,"t","auth_ok");
    cJSON_AddStringToObject(obj,"member_pk",pk);
    cJSON_AddStringToObject(obj,"resume",resume);
    if (msg->has_id) cJSON_AddNumberToObject(obj,"ref",(double)msg->id);
    text=json_print(obj);
    if (!text) return;
    director_session_send(s,text,strlen(text));
    free(text);
    s->phase=2;
    {
        const char *lobby=debug_lobby_name(room->id);
        if (lobby)
            director_log("join room=%s lobby=%s member=%u role=%s members=%u",
                room->id,lobby,member->id,
                director_member_role_name(member),
                room_member_count(room));
        else
            director_log("join room=%s member=%u role=%s members=%u",
                room->id,member->id,director_member_role_name(member),
                room_member_count(room));
    }
}
static int room_epoch_allowed(const DirectorRoom *room, uint16_t epoch) {
    return director_room_epoch_allowed(room,epoch,director_now_us());
}
static void handle_auth(DirectorSession *s, const CpMsg *msg,
    const DirectorConfig *config) {
    const void *obj=msg->owned;
    const char *room_id=NULL, *b64;
    uint8_t pk[32], sig[64], token[32];
    size_t outlen=0;
    DirectorRoom *room;
    if (director_load_shedding()) {
        director_load_refuse_join();
        send_error(s,CP_E_BUSY,"director overloaded; retry later",
            msg->has_id,msg->id);
        return;
    }
    if (!cp_get_room_id(obj,"room",&room_id)) {
        send_error(s,CP_E_SCHEMA,"room required",msg->has_id,msg->id);
        return;
    }
    if (!cp_get_b64(obj,"pk",pk,sizeof(pk),&outlen) || outlen!=sizeof(pk)) {
        send_error(s,CP_E_SCHEMA,"pk must be 32 bytes",msg->has_id,msg->id);
        return;
    }
    if (!cp_get_b64(obj,"sig",sig,sizeof(sig),&outlen) || outlen!=sizeof(sig)) {
        send_error(s,CP_E_SCHEMA,"sig must be 64 bytes",msg->has_id,msg->id);
        return;
    }
    if (!verify_sig(pk,sig,s->challenge,room_id)) {
        send_error(s,CP_E_AUTH,"bad signature",msg->has_id,msg->id);
        return;
    }
    room=director_room_find(room_id);
    if (!director_room_admit(room,pk,
            s->has_peer_prefix?s->peer_prefix:NULL)) {
        send_error(s,CP_E_BANNED,"member is banned",msg->has_id,msg->id);
        return;
    }
    if (room ? room->is_lobby : director_room_is_lobby_id(room_id)) {
        /* Public lobby (§18.4): no owner, no invite, no proof. Anyone
           with a valid signature joins as a plain editor. Lobbies are
           plaintext by design, reset when empty and idle, and advertise
           both facts in `joined` so clients warn. */
        const cJSON *owner_node=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"owner");
        DirectorMember *member;
        unsigned count=0, i;
        if (owner_node || cJSON_GetObjectItemCaseSensitive(obj,"invite") ||
            cJSON_GetObjectItemCaseSensitive(obj,"resume") ||
            cJSON_GetObjectItemCaseSensitive(obj,"proof")) {
            send_error(s,CP_E_AUTH,"invalid lobby admission",msg->has_id,
                msg->id);
            return;
        }
        if (!room) {
            room=director_room_create(room_id,NULL,director_now_us());
            if (!room) {
                send_error(s,CP_E_ROOM_FULL,"no room slots",
                    msg->has_id,msg->id);
                return;
            }
            room->is_lobby=1;
        }
        member=director_member_by_pk(room,pk);
        if (!member) {
            for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
                if (room->members[i].used) count++;
            if (count>=director_room_member_limit(room)) {
                send_error(s,CP_E_ROOM_FULL,"room is full",
                    msg->has_id,msg->id);
                return;
            }
            member=director_member_add(room,pk,0,director_now_us());
            if (!member) {
                send_error(s,CP_E_ROOM_FULL,"room is full",
                    msg->has_id,msg->id);
                return;
            }
        }
        auth_success(s,room,member,msg);
        return;
    }
    if (room && room->locked &&
        (!room->has_opk || sodium_memcmp(room->opk,pk,sizeof(pk))!=0)) {
        send_error(s,CP_E_LOCKED,"room is locked",msg->has_id,msg->id);
        return;
    }
    {
        const cJSON *node=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"owner");
        if (node) {
            DirectorMember *member;
            if (!cJSON_IsTrue(node)) {
                send_error(s,CP_E_SCHEMA,"owner must be true",msg->has_id,
                    msg->id);
                return;
            }
            if (!room) {
                if (!check_bootstrap_proof(s,obj,room_id,pk,config,msg))
                    return;
                room=director_room_create(room_id,pk,director_now_us());
                if (!room) {
                    send_error(s,CP_E_ROOM_FULL,"no room slots",
                        msg->has_id,msg->id);
                    return;
                }
                memcpy(room->opk,pk,32);
                room->has_opk=1;
            } else if (!room->has_opk) {
                if (!check_bootstrap_proof(s,obj,room_id,pk,config,msg))
                    return;
                memcpy(room->opk,pk,32);
                room->has_opk=1;
            }
            if (sodium_memcmp(room->opk,pk,32)!=0) {
                send_error(s,CP_E_AUTH,"not the owner",msg->has_id,msg->id);
                return;
            }
            member=director_member_by_pk(room,pk);
            if (!member) {
                member=director_member_add(room,pk,1,director_now_us());
                if (!member) {
                    send_error(s,CP_E_ROOM_FULL,"room is full",msg->has_id,
                        msg->id);
                    return;
                }
            }
            auth_success(s,room,member,msg);
            return;
        }
    }
    {
        const cJSON *node=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"resume");
        if (node) {
            DirectorMember *member=room?director_member_by_pk(room,pk):NULL;
            if (!cJSON_IsString(node) || !node->valuestring ||
                !cp_b64_decode(node->valuestring,token,sizeof(token),
                &outlen) || outlen!=sizeof(token)) {
                send_error(s,CP_E_SCHEMA,"resume must be 32 bytes",
                    msg->has_id,msg->id);
                return;
            }
            int matches=member && member->resume.present &&
                sodium_memcmp(member->resume.key,token,sizeof(token))==0 &&
                director_now_us()-member->resume.issued_us<=
                (uint64_t)DIRECTOR_RESUME_SECS*1000000u;
            sodium_memzero(token,sizeof(token));
            if (matches) {
                auth_success(s,room,member,msg);
                return;
            }
            send_error(s,CP_E_AUTH,"bad resume",msg->has_id,msg->id);
            return;
        }
    }
    {
        const cJSON *node=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"invite");
        if (node) {
            /* Invite redemption (§14.2): verify the stored certificate and
               the member proof, bind the invite key, consume one use. */
            const cJSON *id_item=cJSON_GetObjectItemCaseSensitive(node,
                "id");
            const cJSON *ipk_item=cJSON_GetObjectItemCaseSensitive(node,
                "ipk");
            const cJSON *msig_item=cJSON_GetObjectItemCaseSensitive(node,
                "msig");
            uint8_t invite_id[16], ipk[32], msig[64], room_bytes[16];
            uint8_t icert[90], mad[13+16+16+32];
            size_t outlen=0;
            DirectorInvite *inv=NULL;
            DirectorMember *member=NULL;
            unsigned i;
            static const char icert_context[]="tpc-invite-v1";
            static const char member_context[]="tpc-member-v1";
            if (!room) {
                send_error(s,CP_E_NOT_FOUND,"no such room",
                    msg->has_id,msg->id);
                return;
            }
            if (!cJSON_IsString(id_item) || !id_item->valuestring ||
                !cJSON_IsString(ipk_item) || !cJSON_IsString(msig_item)) {
                send_error(s,CP_E_SCHEMA,"invite needs id, ipk, msig",
                    msg->has_id,msg->id);
                return;
            }
            if (!cp_b32_decode(id_item->valuestring,invite_id,
                    sizeof(invite_id),&outlen) ||
                outlen!=sizeof(invite_id) ||
                !cp_b64_decode(ipk_item->valuestring,ipk,sizeof(ipk),
                    &outlen) ||
                outlen!=sizeof(ipk) ||
                !cp_b64_decode(msig_item->valuestring,msig,sizeof(msig),
                    &outlen) ||
                outlen!=sizeof(msig) ||
                !cp_b32_decode(room_id,room_bytes,sizeof(room_bytes),
                    &outlen) ||
                outlen!=sizeof(room_bytes)) {
                send_error(s,CP_E_SCHEMA,"bad invite encoding",
                    msg->has_id,msg->id);
                return;
            }
            for (i=0;i<DIRECTOR_INVITES_MAX;i++) {
                if (room->invites[i].used &&
                    !strcmp(room->invites[i].id,id_item->valuestring)) {
                    inv=&room->invites[i];
                    break;
                }
            }
            if (!inv) {
                send_error(s,CP_E_INVITE_INVALID,"unknown invite",
                    msg->has_id,msg->id);
                return;
            }
            if (inv->revoked) {
                send_error(s,CP_E_INVITE_INVALID,"invite revoked",
                    msg->has_id,msg->id);
                return;
            }
            {
                /* Unix seconds per §14.2 (director_now_us is monotonic). */
                uint64_t now_s=(uint64_t)time(NULL);
                if (now_s>=inv->expires) {
                    send_error(s,CP_E_INVITE_INVALID,"invite expired",
                        msg->has_id,msg->id);
                    return;
                }
            }
            if (inv->uses>=inv->max_uses) {
                send_error(s,CP_E_INVITE_INVALID,"invite exhausted",
                    msg->has_id,msg->id);
                return;
            }
            if (inv->epoch!=(uint16_t)room->key_epoch) {
                send_error(s,CP_E_EPOCH,"stale invite epoch",
                    msg->has_id,msg->id);
                return;
            }
            if (!room->has_opk) {
                send_error(s,CP_E_AUTH,"no owner key",msg->has_id,msg->id);
                return;
            }
            if (sodium_memcmp(inv->ipk,ipk,sizeof(ipk))!=0) {
                send_error(s,CP_E_AUTH,"invite key mismatch",
                    msg->has_id,msg->id);
                return;
            }
            memcpy(icert,icert_context,sizeof(icert_context)-1);
            memcpy(icert+sizeof(icert_context)-1,room_bytes,
                sizeof(room_bytes));
            memcpy(icert+sizeof(icert_context)-1+sizeof(room_bytes),
                invite_id,sizeof(invite_id));
            memcpy(icert+sizeof(icert_context)-1+sizeof(room_bytes)+
                sizeof(invite_id),inv->ipk,sizeof(inv->ipk));
            icert[sizeof(icert_context)-1+16+16+32]=(uint8_t)inv->role;
            icert[sizeof(icert_context)-1+16+16+32+1]=
                (uint8_t)(inv->epoch>>8);
            icert[sizeof(icert_context)-1+16+16+32+2]=(uint8_t)inv->epoch;
            for (i=0;i<8;i++)
                icert[sizeof(icert_context)-1+16+16+32+3+i]=
                    (uint8_t)(inv->expires>>(56-8*i));
            icert[sizeof(icert_context)-1+16+16+32+3+8]=
                (uint8_t)(inv->max_uses>>8);
            icert[sizeof(icert_context)-1+16+16+32+3+8+1]=
                (uint8_t)inv->max_uses;
            if (crypto_sign_verify_detached(inv->osig,icert,sizeof(icert),
                    room->opk)!=0) {
                send_error(s,CP_E_AUTH,"bad invite certificate",
                    msg->has_id,msg->id);
                return;
            }
            memcpy(mad,member_context,sizeof(member_context)-1);
            memcpy(mad+sizeof(member_context)-1,room_bytes,
                sizeof(room_bytes));
            memcpy(mad+sizeof(member_context)-1+sizeof(room_bytes),
                invite_id,sizeof(invite_id));
            memcpy(mad+sizeof(member_context)-1+sizeof(room_bytes)+
                sizeof(invite_id),pk,sizeof(pk));
            if (crypto_sign_verify_detached(msig,mad,sizeof(mad),
                    inv->ipk)!=0) {
                send_error(s,CP_E_AUTH,"bad member proof",
                    msg->has_id,msg->id);
                return;
            }
            if (inv->role!=1 && inv->role!=2) {
                send_error(s,CP_E_AUTH,"bad invite role",msg->has_id,
                    msg->id);
                return;
            }
            member=director_member_by_pk(room,pk);
            if (!member) {
                unsigned count=0;
                for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
                    if (room->members[i].used) count++;
                if (count>=director_room_member_limit(room)) {
                    send_error(s,CP_E_ROOM_FULL,"room is full",
                        msg->has_id,msg->id);
                    return;
                }
                member=director_member_add(room,pk,0,
                    director_now_us());
                if (!member) {
                    send_error(s,CP_E_ROOM_FULL,"room is full",
                        msg->has_id,msg->id);
                    return;
                }
            }
            member->is_listener=inv->role==2;
            memcpy(member->cert_id,inv->id,sizeof(member->cert_id));
            memcpy(member->cert_ipk,inv->ipk,sizeof(member->cert_ipk));
            member->cert_role=inv->role;
            member->cert_epoch=inv->epoch;
            member->cert_expires=inv->expires;
            member->cert_max_uses=inv->max_uses;
            memcpy(member->cert_osig,inv->osig,sizeof(member->cert_osig));
            memcpy(member->cert_msig,msig,sizeof(member->cert_msig));
            member->has_cert=1;
            inv->uses++;
            room->dirty=1;
            auth_success(s,room,member,msg);
            return;
        }
    }
    if (cp_get_b64(obj,"proof",token,sizeof(token),&outlen) &&
        outlen==sizeof(token)) {
        uint8_t mac[32], material[32+26+32];
        DirectorMember *member;
        if (!config->has_admission_key) {
            send_error(s,CP_E_AUTH,"no admission key configured",
                msg->has_id,msg->id);
            return;
        }
        memcpy(material,s->challenge,32);
        memcpy(material+32,room_id,26);
        memcpy(material+32+26,pk,32);
        crypto_generichash(mac,sizeof(mac),material,sizeof(material),
            config->admission_key,sizeof(config->admission_key));
        if (sodium_memcmp(mac,token,32)!=0) {
            send_error(s,CP_E_AUTH,"bad proof",msg->has_id,msg->id);
            return;
        }
        if (!room) {
            room=director_room_create(room_id,NULL,director_now_us());
            if (!room) {
                send_error(s,CP_E_ROOM_FULL,"no room slots",msg->has_id,
                    msg->id);
                return;
            }
        }
        member=director_member_by_pk(room,pk);
        if (!member) {
            unsigned count=0, i;
            for (i=0;i<DIRECTOR_MEMBERS_MAX;i++)
                if (room->members[i].used) count++;
            if (count>=director_room_member_limit(room)) {
                send_error(s,CP_E_ROOM_FULL,"room is full",msg->has_id,
                    msg->id);
                return;
            }
            member=director_member_add(room,pk,0,director_now_us());
            if (!member) {
                send_error(s,CP_E_ROOM_FULL,"room is full",msg->has_id,
                    msg->id);
                return;
            }
        }
        auth_success(s,room,member,msg);
        return;
    }
    if (cp_get_string(obj,"proof",&b64,65536)) {
        send_error(s,CP_E_SCHEMA,"proof must be 32 bytes",msg->has_id,
            msg->id);
        return;
    }
    send_error(s,CP_E_AUTH,"auth needs owner, resume or proof",msg->has_id,
        msg->id);
}
/* --- join --- */
static void add_member_cert(cJSON *entry, const DirectorMember *m);
static int slot_writable(const DirectorRoom *room, const DirectorMember *m,
    unsigned slot);
static int slot_may_edit(DirectorSession *s, unsigned slot);
static int parse_write_acl(const cJSON *acl, uint32_t *out, unsigned *n);
static void emit_write_acl(cJSON *obj, const uint32_t *acl, unsigned n);
static void send_member_event(DirectorRoom *room, const char *type,
    DirectorMember *member, DirectorSession *except) {
    cJSON *obj, *entry;
    char *text, pk[64];
    obj=cJSON_CreateObject();
    entry=cJSON_CreateObject();
    if (!obj || !entry) {
        if (obj) cJSON_Delete(obj);
        if (entry) cJSON_Delete(entry);
        return;
    }
    cp_b64_encode(member->pk,sizeof(member->pk),pk,sizeof(pk));
    cJSON_AddStringToObject(obj,"t",type);
    cJSON_AddNumberToObject(entry,"member",(double)member->id);
    cJSON_AddStringToObject(entry,"pk",pk);
    cJSON_AddStringToObject(entry,"role",director_member_role_name(member));
    cJSON_AddNumberToObject(entry,"color_idx",(double)(member->id%8));
    if (member->profile)
        cJSON_AddStringToObject(entry,"profile",member->profile);
    add_member_cert(entry,member);
    cJSON_AddItemToObject(obj,"member",entry);
    text=json_print(obj);
    if (!text) return;
    director_broadcast_text(room,except,text,strlen(text));
    free(text);
}
/* Verified invite certificate for peer checks (§14.2, §14.7).
   Owners and preshared members have none. */
static void add_member_cert(cJSON *entry, const DirectorMember *m) {
    cJSON *cert;
    char b64[128];
    if (!m->has_cert) return;
    cert=cJSON_CreateObject();
    if (!cert) return;
    cJSON_AddStringToObject(cert,"id",m->cert_id);
    if (!cp_b64_encode(m->cert_ipk,sizeof(m->cert_ipk),b64,sizeof(b64)) ||
        !cJSON_AddStringToObject(cert,"ipk",b64)) {
        cJSON_Delete(cert);
        return;
    }
    cJSON_AddNumberToObject(cert,"role",(double)m->cert_role);
    cJSON_AddNumberToObject(cert,"epoch",(double)m->cert_epoch);
    cJSON_AddNumberToObject(cert,"expires",(double)m->cert_expires);
    cJSON_AddNumberToObject(cert,"max_uses",(double)m->cert_max_uses);
    if (!cp_b64_encode(m->cert_osig,sizeof(m->cert_osig),b64,
            sizeof(b64)) ||
        !cJSON_AddStringToObject(cert,"osig",b64)) {
        cJSON_Delete(cert);
        return;
    }
    if (!cp_b64_encode(m->cert_msig,sizeof(m->cert_msig),b64,
            sizeof(b64)) ||
        !cJSON_AddStringToObject(cert,"msig",b64)) {
        cJSON_Delete(cert);
        return;
    }
    cJSON_AddItemToObject(entry,"cert",cert);
}
static cJSON *rekey_object(const CcrRekeyEntry *entries, size_t n,
    uint16_t epoch, const uint8_t osig[64]);
static void build_clock(cJSON *obj, const DirectorRoom *room) {
    cJSON *epoch=cJSON_CreateObject();
    cJSON *clock=cJSON_CreateObject();
    if (!epoch || !clock) {
        if (epoch) cJSON_Delete(epoch);
        if (clock) cJSON_Delete(clock);
        return;
    }
    json_add_cycle(epoch,"c",room->epoch_num,room->epoch_den);
    cJSON_AddNumberToObject(epoch,"t_us",(double)room->epoch_us);
    cJSON_AddNumberToObject(epoch,"cps",room->epoch_cps);
    cJSON_AddItemToObject(clock,"epoch",epoch);
    if (room->has_next) {
        cJSON *next=cJSON_CreateObject();
        if (next) {
            json_add_cycle(next,"c",room->next_num,room->next_den);
            cJSON_AddNumberToObject(next,"t_us",(double)room->next_us);
            cJSON_AddNumberToObject(next,"cps",room->next_cps);
            cJSON_AddItemToObject(clock,"next",next);
        }
    }
    cJSON_AddBoolToObject(clock,"running",room->running);
    cJSON_AddNumberToObject(clock,"seq",(double)room->clock_seq);
    {
        /* Director-measured maximum one-way delay (§8.7): ceiling
           milliseconds, so every client computes the same lead without
           a per-member channel. Absent until the first pong_req lands,
           present (possibly 0) once any member is measured. */
        uint64_t max_us=director_room_max_delay_us(room);
        if (director_room_has_delay(room))
            cJSON_AddNumberToObject(clock,"max_delay_ms",
                (double)((max_us+999u)/1000u));
    }
    cJSON_AddItemToObject(obj,"clock",clock);
}
static void handle_join(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    const char *room_id=NULL, *profile=NULL;
    DirectorRoom *room;
    cJSON *out, *robj, *you, *members, *slots, *clock_holder;
    char *text, opk[64], pk[64];
    unsigned i;
    if (director_load_shedding()) {
        director_load_refuse_join();
        send_error(s,CP_E_BUSY,"director overloaded; retry later",
            msg->has_id,msg->id);
        return;
    }
    if (!cp_get_room_id(obj,"room",&room_id)) {
        send_error(s,CP_E_SCHEMA,"room required",msg->has_id,msg->id);
        return;
    }
    if (!s->room || strcmp(s->room->id,room_id)) {
        send_error(s,CP_E_NOT_FOUND,"join the authed room",msg->has_id,
            msg->id);
        return;
    }
    room=s->room;
    /* A locked room admits no new joins except the owner's (§7). */
    if (room->locked && !s->member->is_owner &&
        (!room->has_opk ||
            sodium_memcmp(s->member->pk,room->opk,sizeof(room->opk))!=0)) {
        send_error(s,CP_E_LOCKED,"room is locked",msg->has_id,msg->id);
        return;
    }
    if (cp_get_string(obj,"profile",&profile,DIRECTOR_PROFILE_MAX) &&
        profile) {
        char *copy=strdup(profile);
        if (copy) {
            free(s->member->profile);
            s->member->profile=copy;
        }
    }
    out=cJSON_CreateObject();
    robj=cJSON_CreateObject();
    you=cJSON_CreateObject();
    members=cJSON_CreateArray();
    slots=cJSON_CreateArray();
    if (!out || !robj || !you || !members || !slots) {
        if (out) cJSON_Delete(out);
        if (robj) cJSON_Delete(robj);
        if (you) cJSON_Delete(you);
        if (members) cJSON_Delete(members);
        if (slots) cJSON_Delete(slots);
        return;
    }
    cJSON_AddStringToObject(out,"t","joined");
    json_add_cycle(robj,"quantum",room->quantum_num,room->quantum_den);
    cJSON_AddBoolToObject(robj,"locked",room->locked);
    cJSON_AddBoolToObject(robj,"solos_off",room->solos_off);
    cJSON_AddBoolToObject(robj,"e2e",room->is_lobby?0:1);
    if (room->is_lobby) {
        cJSON_AddBoolToObject(robj,"lobby",1);
        cJSON_AddNumberToObject(robj,"lobby_idle_s",
            (double)(director_lobby_idle_us()/1000000u));
        for (i=0;i<director_lobby_count();i++) {
            if (!strcmp(director_lobby_room(i),room->id)) {
                cJSON_AddStringToObject(robj,"lobby_name",
                    director_lobby_name(i));
                break;
            }
        }
    }
    cJSON_AddNumberToObject(robj,"epoch",(double)room->key_epoch);
    if (room->has_opk) {
        cp_b64_encode(room->opk,sizeof(room->opk),opk,sizeof(opk));
        cJSON_AddStringToObject(robj,"opk",opk);
    }
    cJSON_AddItemToObject(out,"room",robj);
    cJSON_AddNumberToObject(you,"member",(double)s->member->id);
    cJSON_AddStringToObject(you,"role",director_member_role_name(s->member));
    cJSON_AddNumberToObject(you,"color_idx",
        (double)(s->member->id%8));
    cJSON_AddItemToObject(out,"you",you);
    cJSON_AddNumberToObject(robj,"max_members",
        (double)director_room_member_limit(room));
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++) {
        DirectorMember *m=&room->members[i];
        cJSON *entry;
        if (!m->used) continue;
        entry=cJSON_CreateObject();
        if (!entry) continue;
        cp_b64_encode(m->pk,sizeof(m->pk),pk,sizeof(pk));
        cJSON_AddNumberToObject(entry,"member",(double)m->id);
        cJSON_AddStringToObject(entry,"pk",pk);
        cJSON_AddStringToObject(entry,"role",director_member_role_name(m));
        cJSON_AddNumberToObject(entry,"color_idx",(double)(m->id%8));
        if (m->profile) cJSON_AddStringToObject(entry,"profile",m->profile);
        add_member_cert(entry,m);
        cJSON_AddItemToArray(members,entry);
    }
    cJSON_AddItemToObject(out,"members",members);
    for (i=0;i<DIRECTOR_SLOTS_MAX;i++) {
        DirectorSlot *slot=&room->slots[i];
        cJSON *entry;
        if (i!=0 && !slot->used) continue;
        entry=cJSON_CreateObject();
        if (!entry) continue;
        cJSON_AddNumberToObject(entry,"slot",(double)i);
        if (slot->name_enc)
            cJSON_AddStringToObject(entry,"slot_name",slot->name_enc);
        cJSON_AddNumberToObject(entry,"owner",(double)slot->owner);
        cJSON_AddBoolToObject(entry,"muted",slot->muted);
        emit_write_acl(entry,slot->acl,slot->acl_n);
        if (slot->has_last) {
            cJSON *last=cJSON_CreateObject();
            if (last) {
                cJSON_AddStringToObject(last,"enc",slot->last_enc);
                cJSON_AddNumberToObject(last,"seq",(double)slot->last_seq);
                cJSON_AddNumberToObject(last,"author",
                    (double)slot->last_author);
                json_add_cycle(last,"at_cycle",slot->last_num,
                    slot->last_den);
                cJSON_AddItemToObject(entry,"last_eval",last);
            }
        }
        cJSON_AddItemToArray(slots,entry);
    }
    cJSON_AddItemToObject(out,"slots",slots);
    if (msg->has_id) cJSON_AddNumberToObject(out,"ref",(double)msg->id);
    clock_holder=cJSON_CreateObject();
    if (clock_holder) {
        build_clock(clock_holder,room);
        {
            const cJSON *clock=cJSON_GetObjectItemCaseSensitive(clock_holder,
                "clock");
            cJSON_DetachItemFromObject(clock_holder,"clock");
            if (clock) cJSON_AddItemToObject(out,"clock",(cJSON *)clock);
        }
        cJSON_Delete(clock_holder);
    }
    if (!room->is_lobby && room->pending_rekey.used &&
        room->pending_rekey.epoch==room->key_epoch) {
        cJSON *pr=rekey_object(room->pending_rekey.entries,
            room->pending_rekey.n,room->pending_rekey.epoch,
            room->pending_rekey.osig);
        if (!pr || !cJSON_AddItemToObject(out,"pending_rekey",pr)) {
            cJSON_Delete(pr);
            cJSON_Delete(out);
            return;
        }
    }
    text=json_print(out);
    if (!text) return;
    director_session_send(s,text,strlen(text));
    free(text);
    /* Replay the opaque store, oldest first, then mark synced. */
    for (i=0;i<DIRECTOR_SLOTS_MAX;i++) {
        DirectorSlot *slot=&room->slots[i];
        unsigned k;
        if (!slot->used) continue;
        if (slot->has_snapshot) {
            uint8_t header[20];
            uint8_t *frame;
            header[0]=1;
            header[1]=3;
            header[2]=(uint8_t)(i>>8);
            header[3]=(uint8_t)i;
            header[4]=(uint8_t)(slot->snapshot.member>>24);
            header[5]=(uint8_t)(slot->snapshot.member>>16);
            header[6]=(uint8_t)(slot->snapshot.member>>8);
            header[7]=(uint8_t)slot->snapshot.member;
            header[8]=(uint8_t)(slot->snapshot.seq>>24);
            header[9]=(uint8_t)(slot->snapshot.seq>>16);
            header[10]=(uint8_t)(slot->snapshot.seq>>8);
            header[11]=(uint8_t)slot->snapshot.seq;
            header[12]=(uint8_t)(slot->snapshot.epoch>>8);
            header[13]=(uint8_t)slot->snapshot.epoch;
            header[14]=slot->snapshot.flags;
            header[15]=0;
            header[16]=(uint8_t)(slot->snapshot.len>>24);
            header[17]=(uint8_t)(slot->snapshot.len>>16);
            header[18]=(uint8_t)(slot->snapshot.len>>8);
            header[19]=(uint8_t)slot->snapshot.len;
            frame=malloc(20+slot->snapshot.len);
            if (!frame) continue;
            memcpy(frame,header,20);
            if (slot->snapshot.len)
                memcpy(frame+20,slot->snapshot.data,slot->snapshot.len);
            director_session_send_binary(s,frame,20+slot->snapshot.len);
            free(frame);
        }
        for (k=0;k<slot->log_count;k++) {
            const DirectorStored *entry=&slot->log[(slot->log_start+k)%
                DIRECTOR_LOG_CAP];
            uint8_t header[20];
            uint8_t *frame;
            header[0]=1;
            header[1]=entry->kind?entry->kind:1;
            header[2]=(uint8_t)(i>>8);
            header[3]=(uint8_t)i;
            header[4]=(uint8_t)(entry->member>>24);
            header[5]=(uint8_t)(entry->member>>16);
            header[6]=(uint8_t)(entry->member>>8);
            header[7]=(uint8_t)entry->member;
            header[8]=(uint8_t)(entry->seq>>24);
            header[9]=(uint8_t)(entry->seq>>16);
            header[10]=(uint8_t)(entry->seq>>8);
            header[11]=(uint8_t)entry->seq;
            header[12]=(uint8_t)(entry->epoch>>8);
            header[13]=(uint8_t)entry->epoch;
            header[14]=entry->flags;
            header[15]=0;
            header[16]=(uint8_t)(entry->len>>24);
            header[17]=(uint8_t)(entry->len>>16);
            header[18]=(uint8_t)(entry->len>>8);
            header[19]=(uint8_t)entry->len;
            frame=malloc(20+entry->len);
            if (!frame) continue;
            memcpy(frame,header,20);
            if (entry->len) memcpy(frame+20,entry->data,entry->len);
            director_session_send_binary(s,frame,20+entry->len);
            free(frame);
        }
    }
    {
        cJSON *sync=cJSON_CreateObject();
        char *stext;
        if (!sync) return;
        cJSON_AddStringToObject(sync,"t","synced");
        {
            cJSON *ids=cJSON_CreateArray();
            if (ids) {
                for (i=0;i<DIRECTOR_SLOTS_MAX;i++)
                    if (room->slots[i].used || i==0)
                        cJSON_AddItemToArray(ids,
                            cJSON_CreateNumber((double)i));
                cJSON_AddItemToObject(sync,"slots",ids);
            }
        }
        stext=json_print(sync);
        if (!stext) return;
        director_session_send(s,stext,strlen(stext));
        free(stext);
    }
    s->joined=1;
    send_member_event(room,"member_joined",s->member,s);
}
/* --- ping --- */
static void handle_ping(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    uint64_t now, t0=0;
    cJSON *out;
    char *text;
    {
        const cJSON *item=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"t0");
        double v;
        if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
            item->valuedouble<0) {
            send_error(s,CP_E_SCHEMA,"t0 required",msg->has_id,msg->id);
            return;
        }
        v=item->valuedouble;
        if (v>9007199254740992.0 || floor(v)!=v) {
            send_error(s,CP_E_SCHEMA,"t0 must be an integer",msg->has_id,
                msg->id);
            return;
        }
        t0=(uint64_t)v;
    }
    now=director_now_us();
    if (s->member) {
        /* The client's t0 is unreadable here: it runs on the member's
           monotonic clock, which is meaningless on the director (same
           host excepted). Delay comes from director-sent ping_req
           instead (Phase 3, §8.2); a client t0 of 0 would otherwise
           push the whole room's lead to our uptime. */
        s->member->last_seen_us=now;
    }
    out=cJSON_CreateObject();
    if (!out) return;
    cJSON_AddStringToObject(out,"t","pong");
    cJSON_AddNumberToObject(out,"t0",(double)t0);
    cJSON_AddNumberToObject(out,"t1",(double)now);
    cJSON_AddNumberToObject(out,"t2",(double)director_now_us());
    if (msg->has_id) cJSON_AddNumberToObject(out,"ref",(double)msg->id);
    text=json_print(out);
    if (!text) return;
    director_session_send(s,text,strlen(text));
    free(text);
}
/* --- pong_req (director-measured round trip, §8.2 Phase 3) --- */
static void handle_pong_req(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    uint64_t now, d0=0;
    {
        const cJSON *item=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"d0");
        double v;
        if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
            item->valuedouble<0) {
            send_error(s,CP_E_SCHEMA,"d0 required",msg->has_id,msg->id);
            return;
        }
        v=item->valuedouble;
        if (v>9007199254740992.0 || floor(v)!=v) {
            send_error(s,CP_E_SCHEMA,"d0 must be an integer",msg->has_id,
                msg->id);
            return;
        }
        d0=(uint64_t)v;
    }
    now=director_now_us();
    if (s->member) {
        if (d0<=now)
            director_member_note_rtt(s->member,now-d0);
        s->member->last_seen_us=now;
    }
}
/* --- eval_req --- */
static int check_slot(const void *obj, unsigned *slot) {
    uint32_t id;
    if (!cp_get_u32(obj,"slot",&id) || id>=DIRECTOR_SLOTS_MAX) return 0;
    *slot=(unsigned)id;
    return 1;
}
static void handle_eval_req(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    const char *enc=NULL;
    unsigned slot=0;
    uint64_t num=0, seq;
    unsigned den=64;
    uint64_t act_us;
    cJSON *out, *at;
    char *text;
    if (!check_slot(obj,&slot)) {
        send_error(s,CP_E_SCHEMA,"slot 0-15 required",msg->has_id,msg->id);
        return;
    }
    if (cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"body")) {
        send_error(s,CP_E_E2E_REQUIRED,"body must travel sealed in enc",
            msg->has_id,msg->id);
        return;
    }
    /* Listeners may read but never write (roles, Phase 2). */
    if (s->member->is_listener) {
        send_error(s,CP_E_PERM,"listeners cannot eval",msg->has_id,msg->id);
        return;
    }
    {
        /* Per-slot write ACLs (§13.5): own slots, slot 0, and shared
           slots. A first eval on an unused slot claims it, as before. */
        DirectorSlot *state=&s->room->slots[slot];
        if (state->used && !slot_writable(s->room,s->member,slot)) {
            send_error(s,CP_E_PERM,"slot owner or room owner",msg->has_id,
                msg->id);
            return;
        }
    }
    if (!cp_get_string(obj,"enc",&enc,CP_COMPOSITE_MAX) || !enc) {
        send_error(s,CP_E_SCHEMA,"enc required",msg->has_id,msg->id);
        return;
    }
    {
        uint64_t qn=0;
        unsigned qd=1;
        if (cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"q")) {
            double room_q, req_q;
            if (!cp_get_cycle(obj,"q",&qn,&qd)) {
                send_error(s,CP_E_SCHEMA,"bad quantum",msg->has_id,msg->id);
                return;
            }
            room_q=(double)s->room->quantum_num;
            if (s->room->quantum_den>1)
                room_q/=(double)s->room->quantum_den;
            req_q=(double)qn/(double)qd;
            if (req_q<room_q) {
                send_error(s,CP_E_PERM,"quantum finer than room",
                    msg->has_id,msg->id);
                return;
            }
        }
    }
    director_activation_at(s->room,director_now_us(),&num,&den,&act_us);
    seq=++s->room->eval_seq;
    {
        DirectorSlot *state=&s->room->slots[slot];
        char *copy=malloc(strlen(enc)+1);
        if (copy) {
            memcpy(copy,enc,strlen(enc)+1);
            free(state->last_enc);
            state->last_enc=copy;
            state->last_seq=seq;
            state->last_author=s->member->id;
            state->last_num=num;
            state->last_den=den;
            state->has_last=1;
            state->used=1;
            if (!state->owner) state->owner=s->member->id;
            s->room->dirty=1;
        }
    }
    recent_evals[recent_pos%DIRECTOR_RECENT_EVALS].room=s->room;
    recent_evals[recent_pos%DIRECTOR_RECENT_EVALS].seq=seq;
    recent_evals[recent_pos%DIRECTOR_RECENT_EVALS].member=s->member->id;
    recent_pos++;
    out=cJSON_CreateObject();
    at=cJSON_CreateArray();
    if (!out || !at) {
        if (out) cJSON_Delete(out);
        if (at) cJSON_Delete(at);
        return;
    }
    cJSON_AddStringToObject(out,"t","eval");
    cJSON_AddNumberToObject(out,"slot",(double)slot);
    cJSON_AddNumberToObject(out,"author",(double)s->member->id);
    cJSON_AddNumberToObject(out,"eval_seq",(double)seq);
    cJSON_AddItemToArray(at,cJSON_CreateNumber((double)num));
    cJSON_AddItemToArray(at,cJSON_CreateNumber((double)den));
    cJSON_AddItemToObject(out,"at_cycle",at);
    {
        const cJSON *q=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,
            "q");
        if (q) cJSON_AddItemToObject(out,"q",cJSON_Duplicate(q,1));
    }
    cJSON_AddStringToObject(out,"enc",enc);
    text=json_print(out);
    if (!text) return;
    director_broadcast_text(s->room,NULL,text,strlen(text));
    free(text);
    director_log("eval room=%s member=%u slot=%u seq=%llu",
        s->room->id,s->member->id,slot,(unsigned long long)seq);
    if (msg->has_id) send_ack(s,msg->id);
}
/* --- tempo grants (owner-managed holder list, Q2) --- */
static void handle_tempo_grant(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    const cJSON *members, *entry, *osig_item;
    uint8_t pks[16][32];
    uint8_t sig[64], room_bytes[16];
    uint8_t *ad=NULL;
    size_t adlen=0, n=0, outlen=0;
    int i;
    static const char context[]="tpc-tempo-v1";
    if (!s->member->is_owner) {
        send_error(s,CP_E_PERM,"grants are owner-only",msg->has_id,msg->id);
        return;
    }
    if (!s->room->has_opk) {
        send_error(s,CP_E_AUTH,"no owner key",msg->has_id,msg->id);
        return;
    }
    members=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"members");
    osig_item=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"osig");
    if (!cJSON_IsArray(members) ||
        !cJSON_IsString(osig_item) || !osig_item->valuestring) {
        send_error(s,CP_E_SCHEMA,"members array and osig required",
            msg->has_id,msg->id);
        return;
    }
    cJSON_ArrayForEach(entry,members) {
        if (n>=16) break;
        if (!cJSON_IsString(entry) || !entry->valuestring) continue;
        outlen=0;
        if (!cp_b64_decode(entry->valuestring,pks[n],sizeof(pks[n]),
                &outlen) ||
            outlen!=sizeof(pks[n])) {
            send_error(s,CP_E_SCHEMA,"member pk must be 32 bytes",
                msg->has_id,msg->id);
            return;
        }
        n++;
    }
    if (!cp_b64_decode(osig_item->valuestring,sig,sizeof(sig),&outlen) ||
        outlen!=sizeof(sig)) {
        send_error(s,CP_E_SCHEMA,"osig must be 64 bytes",msg->has_id,
            msg->id);
        return;
    }
    if (!cp_b32_decode(s->room->id,room_bytes,sizeof(room_bytes),&outlen) ||
        outlen!=sizeof(room_bytes)) {
        send_error(s,CP_E_INTERNAL,"bad room id",msg->has_id,msg->id);
        return;
    }
    adlen=sizeof(context)-1+sizeof(room_bytes)+2+n*32;
    ad=malloc(adlen);
    if (!ad) return;
    memcpy(ad,context,sizeof(context)-1);
    memcpy(ad+sizeof(context)-1,room_bytes,sizeof(room_bytes));
    ad[sizeof(context)-1+sizeof(room_bytes)]=(uint8_t)(n>>8);
    ad[sizeof(context)-1+sizeof(room_bytes)+1]=(uint8_t)n;
    for (i=0;i<(int)n;i++)
        memcpy(ad+sizeof(context)-1+sizeof(room_bytes)+2+32*i,pks[i],32);
    if (crypto_sign_verify_detached(sig,ad,adlen,s->room->opk)!=0) {
        sodium_memzero(ad,adlen);
        free(ad);
        send_error(s,CP_E_AUTH,"bad grant signature",msg->has_id,msg->id);
        return;
    }
    sodium_memzero(ad,adlen);
    free(ad);
    s->room->tempo_grant_n=(int)n;
    for (i=0;i<(int)n;i++)
        memcpy(s->room->tempo_grant_pks[i],pks[i],32);
    s->room->dirty=1;
    if (msg->has_id) send_ack(s,msg->id);
}
/* --- tempo_req / transport_req (owner or grantee) --- */
static void broadcast_clock(DirectorRoom *room) {
    cJSON *out=cJSON_CreateObject();
    char *text;
    if (!out) return;
    cJSON_AddStringToObject(out,"t","clock");
    build_clock(out,room);
    text=json_print(out);
    if (!text) return;
    director_broadcast_text(room,NULL,text,strlen(text));
    free(text);
}
static int tempo_granted(const DirectorRoom *room, const uint8_t *pk) {
    int i;
    if (!room || !pk) return 0;
    for (i=0;i<room->tempo_grant_n;i++) {
        if (sodium_memcmp(room->tempo_grant_pks[i],pk,32)==0) return 1;
    }
    return 0;
}
static void handle_tempo_req(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    double cps=0;
    uint64_t num=0, act_us;
    unsigned den=64;
    if (!s->member->is_owner && !tempo_granted(s->room,s->member->pk)) {
        send_error(s,CP_E_PERM,"tempo needs the owner or a grant",
            msg->has_id,msg->id);
        return;
    }
    if (!cp_get_double(obj,"cps",&cps) || !(cps>0) || cps>4) {
        send_error(s,CP_E_SCHEMA,"cps in (0,4] required",msg->has_id,msg->id);
        return;
    }
    director_activation_at(s->room,director_now_us(),&num,&den,&act_us);
    s->room->has_next=1;
    s->room->next_num=num;
    s->room->next_den=den;
    s->room->next_us=act_us;
    s->room->next_cps=cps;
    s->room->dirty=1;
    broadcast_clock(s->room);
    if (msg->has_id) send_ack(s,msg->id);
}
static void handle_transport_req(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    const char *action=NULL;
    if (!s->member->is_owner) {
        send_error(s,CP_E_PERM,"transport is owner-only",msg->has_id,msg->id);
        return;
    }
    if (!cp_get_string(obj,"action",&action,16) || !action) {
        send_error(s,CP_E_SCHEMA,"action required",msg->has_id,msg->id);
        return;
    }
    if (!strcmp(action,"start")) {
        s->room->running=1;
        s->room->epoch_num=0;
        s->room->epoch_den=1;
        s->room->epoch_us=director_now_us();
        s->room->clock_seq++;
        s->room->has_next=0;
    } else if (!strcmp(action,"stop")) {
        s->room->running=0;
        s->room->clock_seq++;
    } else {
        send_error(s,CP_E_SCHEMA,"action must be start|stop",msg->has_id,
            msg->id);
        return;
    }
    s->room->dirty=1;
    broadcast_clock(s->room);
    if (msg->has_id) send_ack(s,msg->id);
}
/* --- sealed_msg / slider relay --- */
static void handle_sealed_relay(DirectorSession *s, const CpMsg *msg,
    const char *type) {
    const void *obj=msg->owned;
    const char *enc=NULL;
    unsigned slot=0;
    int slider=msg->type==CP_T_SLIDER;
    cJSON *out;
    char *text;
    if (slider && !s->joined) {
        send_error(s,CP_E_PERM,"join first",msg->has_id,msg->id);
        return;
    }
    if (slider && !check_slot(obj,&slot)) {
        send_error(s,CP_E_SCHEMA,"slot 0-15 required",msg->has_id,msg->id);
        return;
    }
    /* Listeners hear and see only (§13.5); sliders target slots, so the
       same write rule applies as for evals and binary frames. */
    if (s->member->is_listener) {
        send_error(s,CP_E_PERM,"listeners cannot write",msg->has_id,
            msg->id);
        return;
    }
    if (slider && !slot_writable(s->room,s->member,slot)) {
        send_error(s,CP_E_PERM,"slot is not writable",msg->has_id,msg->id);
        return;
    }
    if (!cp_get_string(obj,"enc",&enc,
            slider?CCR_SLIDER_B64_MAX:CP_BIN_PAYLOAD_MAX) || !enc) {
        send_error(s,CP_E_SCHEMA,"enc required",msg->has_id,msg->id);
        return;
    }
    if (slider) {
        uint8_t raw[CCR_SLIDER_WIRE_MAX];
        size_t len=0;
        int site;
        double value;
        uint64_t num;
        unsigned den;
        if (!cp_b64_decode(enc,raw,sizeof(raw),&len) ||
            (s->room->is_lobby ?
                !ccr_slider_parse((const char *)raw,len,&site,&value,&num,&den) :
                len<=CCR_SLIDER_SEAL_BYTES)) {
            send_error(s,CP_E_SCHEMA,"invalid slider record",msg->has_id,
                msg->id);
            return;
        }
        if (!s->room->is_lobby &&
            ((unsigned)raw[0]*256+raw[1])!=(unsigned)s->room->key_epoch) {
            send_error(s,CP_E_EPOCH,"stale slider epoch",msg->has_id,msg->id);
            return;
        }
    }
    out=cJSON_CreateObject();
    if (!out) return;
    if (!cJSON_AddStringToObject(out,"t",type) ||
        (slider && !cJSON_AddNumberToObject(out,"slot",slot)) ||
        !cJSON_AddNumberToObject(out,slider?"author":"from",s->member->id) ||
        !cJSON_AddStringToObject(out,"enc",enc)) {
        cJSON_Delete(out);
        return;
    }
    text=json_print(out);
    if (!text) return;
    director_broadcast_text(s->room,slider && s->slider_echo?NULL:s,
        text,strlen(text));
    free(text);
}
/* --- slot ops --- */
/* Write permission (§13.5): the room owner writes everywhere; listeners
   never write; slot 0 is shared with every editor; other slots need
   ownership or a share entry. Callers validate slot < 16 first. */
static int slot_writable(const DirectorRoom *room, const DirectorMember *m,
    unsigned slot) {
    const DirectorSlot *state=&room->slots[slot];
    unsigned i;
    if (m->is_owner) return 1;
    if (m->is_listener) return 0;
    if (slot==0) return 1;
    if (state->used && state->owner==m->id) return 1;
    for (i=0;i<state->acl_n;i++)
        if (state->acl[i]==m->id) return 1;
    return 0;
}
/* Parses acl:{write:[member ids]} (≤16 numeric ids). Unknown members are
   kept; anything else is a schema error. */
static int parse_write_acl(const cJSON *acl, uint32_t *out, unsigned *n) {
    const cJSON *write, *entry=NULL;
    unsigned count=0;
    if (!cJSON_IsObject(acl)) return 0;
    write=cJSON_GetObjectItemCaseSensitive(acl,"write");
    if (!cJSON_IsArray(write)) return 0;
    cJSON_ArrayForEach(entry,write) {
        double v;
        if (!cJSON_IsNumber(entry)) return 0;
        v=entry->valuedouble;
        if (!(v>=1) || v>4294967295.0 || v!=(double)(uint64_t)v) return 0;
        if (count>=16) return 0;
        out[count++]=(uint32_t)v;
    }
    *n=count;
    return 1;
}
/* Emits acl:{"write":[...]} into obj. */
static void emit_write_acl(cJSON *obj, const uint32_t *acl, unsigned n) {
    cJSON *wrap=cJSON_CreateObject(), *list=cJSON_CreateArray();
    unsigned i;
    if (!wrap || !list) {
        cJSON_Delete(wrap);
        cJSON_Delete(list);
        return;
    }
    for (i=0;i<n;i++)
        cJSON_AddItemToArray(list,cJSON_CreateNumber((double)acl[i]));
    cJSON_AddItemToObject(wrap,"write",list);
    cJSON_AddItemToObject(obj,"acl",wrap);
}
static void handle_slot_create(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    const char *name=NULL;
    unsigned slot=0;
    DirectorSlot *state;
    uint32_t owner_id=0, acl[16];
    unsigned acl_n=0;
    int have_owner=0, have_acl=0;
    if (!check_slot(obj,&slot)) {
        send_error(s,CP_E_SCHEMA,"slot 0-15 required",msg->has_id,msg->id);
        return;
    }
    /* Roles (§13.5): listeners hear and see only. */
    if (s->member->is_listener) {
        send_error(s,CP_E_PERM,"listeners cannot create slots",msg->has_id,
            msg->id);
        return;
    }
    {
        const cJSON *owner_item=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"owner");
        const cJSON *acl_item=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"acl");
        if (owner_item) {
            /* Assigning a slot to someone else is owner-only; anyone may
               claim an unused slot for themselves (owner defaults to self). */
            if (!cp_get_u32(obj,"owner",&owner_id) || owner_id==0 ||
                !director_member_by_id(s->room,owner_id)) {
                send_error(s,CP_E_NOT_FOUND,"no such member",msg->has_id,
                    msg->id);
                return;
            }
            if (owner_id!=s->member->id && !s->member->is_owner) {
                send_error(s,CP_E_PERM,"only the room owner assigns slots",
                    msg->has_id,msg->id);
                return;
            }
            have_owner=1;
        }
        if (acl_item) {
            if (!parse_write_acl(acl_item,acl,&acl_n)) {
                send_error(s,CP_E_SCHEMA,"bad acl",msg->has_id,msg->id);
                return;
            }
            have_acl=1;
        }
    }
    state=&s->room->slots[slot];
    if (state->used && !slot_may_edit(s,slot)) {
        send_error(s,CP_E_PERM,"slot owner or room owner",msg->has_id,
            msg->id);
        return;
    }
    if (cp_get_string(obj,"slot_name",&name,1024) && name) {
        size_t n=strlen(name);
        char *copy=malloc(n+1);
        if (copy) {
            memcpy(copy,name,n+1);
            free(state->name_enc);
            state->name_enc=copy;
        }
    }
    {
        int is_new=!state->used;
        if (is_new) {
            state->owner=have_owner?owner_id:s->member->id;
            state->used=1;
        } else if (have_owner) {
            state->owner=owner_id;
        }
        if (have_acl) {
            /* Pre-checks above already gate this: a fresh slot takes its
               initial list from the (editor-or-owner) creator, and an
               existing slot needs slot_may_edit. */
            memcpy(state->acl,acl,acl_n*sizeof(acl[0]));
            state->acl_n=acl_n;
        } else if (is_new) {
            /* Default share: the owner alone, as in §7.5. */
            state->acl[0]=state->owner;
            state->acl_n=1;
        }
        s->room->dirty=1;
    }
    {
        cJSON *out=cJSON_CreateObject();
        char *text;
        if (!out) return;
        cJSON_AddStringToObject(out,"t","slot_created");
        cJSON_AddNumberToObject(out,"slot",(double)slot);
        if (state->name_enc)
            cJSON_AddStringToObject(out,"slot_name",state->name_enc);
        cJSON_AddNumberToObject(out,"owner",(double)state->owner);
        emit_write_acl(out,state->acl,state->acl_n);
        text=json_print(out);
        if (!text) return;
        director_broadcast_text(s->room,NULL,text,strlen(text));
        free(text);
    }
    if (msg->has_id) send_ack(s,msg->id);
}
static int slot_may_edit(DirectorSession *s, unsigned slot) {
    DirectorSlot *state=&s->room->slots[slot];
    if (s->member->is_owner) return 1;
    if (s->member->is_listener) return 0;
    return state->owner==s->member->id;
}
static void handle_slot_update(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    const char *name=NULL;
    unsigned slot=0;
    DirectorSlot *state;
    if (!check_slot(obj,&slot)) {
        send_error(s,CP_E_SCHEMA,"slot 0-15 required",msg->has_id,msg->id);
        return;
    }
    if (!slot_may_edit(s,slot)) {
        send_error(s,CP_E_PERM,"slot owner or room owner",msg->has_id,
            msg->id);
        return;
    }
    state=&s->room->slots[slot];
    if (cp_get_string(obj,"slot_name",&name,1024) && name) {
        size_t n=strlen(name);
        char *copy=malloc(n+1);
        if (copy) {
            memcpy(copy,name,n+1);
            free(state->name_enc);
            state->name_enc=copy;
        }
    }
    {
        const cJSON *acl_item=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"acl");
        if (acl_item) {
            uint32_t acl[16];
            unsigned acl_n=0;
            if (!parse_write_acl(acl_item,acl,&acl_n)) {
                send_error(s,CP_E_SCHEMA,"bad acl",msg->has_id,msg->id);
                return;
            }
            memcpy(state->acl,acl,acl_n*sizeof(acl[0]));
            state->acl_n=acl_n;
        }
    }
    {
        const cJSON *muted=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"muted");
        if (muted) {
            if (!cJSON_IsBool(muted)) {
                send_error(s,CP_E_SCHEMA,"muted must be bool",msg->has_id,
                    msg->id);
                return;
            }
            state->muted=cJSON_IsTrue(muted);
        }
    }
    s->room->dirty=1;
    {
        cJSON *out=cJSON_CreateObject();
        char *text;
        if (!out) return;
        cJSON_AddStringToObject(out,"t","slot_updated");
        cJSON_AddNumberToObject(out,"slot",(double)slot);
        if (state->name_enc)
            cJSON_AddStringToObject(out,"slot_name",state->name_enc);
        cJSON_AddBoolToObject(out,"muted",state->muted);
        emit_write_acl(out,state->acl,state->acl_n);
        text=json_print(out);
        if (!text) return;
        director_broadcast_text(s->room,NULL,text,strlen(text));
        free(text);
    }
    if (msg->has_id) send_ack(s,msg->id);
}
static void handle_slot_delete(DirectorSession *s, const CpMsg *msg) {
    unsigned slot=0;
    if (!check_slot(msg->owned,&slot)) {
        send_error(s,CP_E_SCHEMA,"slot 0-15 required",msg->has_id,msg->id);
        return;
    }
    if (!slot_may_edit(s,slot)) {
        send_error(s,CP_E_PERM,"slot owner or room owner",msg->has_id,
            msg->id);
        return;
    }
    {
        DirectorSlot *state=&s->room->slots[slot];
        unsigned k;
        free(state->snapshot.data);
        free(state->name_enc);
        free(state->last_enc);
        if (state->log) {
            for (k=0;k<state->log_count;k++)
                free(state->log[(state->log_start+k)%DIRECTOR_LOG_CAP].data);
            free(state->log);
        }
        memset(state,0,sizeof(*state));
    }
    s->room->dirty=1;
    {
        cJSON *out=cJSON_CreateObject();
        char *text;
        if (!out) return;
        cJSON_AddStringToObject(out,"t","slot_deleted");
        cJSON_AddNumberToObject(out,"slot",(double)slot);
        text=json_print(out);
        if (!text) return;
        director_broadcast_text(s->room,NULL,text,strlen(text));
        free(text);
    }
    if (msg->has_id) send_ack(s,msg->id);
}
/* --- profile_update: sealed cosmetic rename; the director stores the
   blob and relays it as member_updated without ever seeing the nick. */
static void handle_profile_update(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    const char *enc=NULL;
    char *copy;
    size_t n;
    if (!s->member) {
        send_error(s,CP_E_PERM,"auth required",msg->has_id,msg->id);
        return;
    }
    if (!cp_get_string(obj,"enc",&enc,DIRECTOR_PROFILE_MAX) || !enc) {
        send_error(s,CP_E_SCHEMA,"enc required",msg->has_id,msg->id);
        return;
    }
    n=strlen(enc);
    copy=malloc(n+1);
    if (!copy) return;
    memcpy(copy,enc,n+1);
    free(s->member->profile);
    s->member->profile=copy;
    send_member_event(s->room,"member_updated",s->member,s);
    if (msg->has_id) send_ack(s,msg->id);
}
/* --- room_update / room_delete (owner only) --- */
static void handle_room_update(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    if (!s->member->is_owner) {
        send_error(s,CP_E_PERM,"room config is owner-only",msg->has_id,
            msg->id);
        return;
    }
    {
        const cJSON *locked=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"locked");
        if (locked) {
            if (!cJSON_IsBool(locked)) {
                send_error(s,CP_E_SCHEMA,"locked must be bool",msg->has_id,
                    msg->id);
                return;
            }
            s->room->locked=cJSON_IsTrue(locked);
        }
    }
    {
        const cJSON *q=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,
            "quantum");
        if (q) {
            uint64_t num=0;
            unsigned den=1;
            if (!cp_get_cycle(obj,"quantum",&num,&den)) {
                send_error(s,CP_E_SCHEMA,"bad quantum",msg->has_id,msg->id);
                return;
            }
            s->room->quantum_num=num;
            s->room->quantum_den=den;
        }
    }
    {
        uint32_t max_members=0;
        if (cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,
            "max_members")) {
            if (!cp_get_u32(obj,"max_members",&max_members) ||
                max_members==0 ||
                max_members>director_room_default_members()) {
                send_error(s,CP_E_SCHEMA,"max_members out of range",
                    msg->has_id,msg->id);
                return;
            }
            s->room->max_members=max_members;
        }
    }
    {
        const cJSON *off=cJSON_GetObjectItemCaseSensitive(
            (const cJSON *)obj,"solos_off");
        if (off) {
            if (!cJSON_IsBool(off)) {
                send_error(s,CP_E_SCHEMA,"solos_off must be bool",
                    msg->has_id,msg->id);
                return;
            }
            s->room->solos_off=cJSON_IsTrue(off);
        }
    }
    s->room->dirty=1;
    director_log("roomcfg room=%s member=%u locked=%d quantum=%llu/%u "
        "solos_off=%d max_members=%u",
        s->room->id,s->member->id,s->room->locked,
        (unsigned long long)s->room->quantum_num,s->room->quantum_den,
        s->room->solos_off,s->room->max_members);
    {
        cJSON *out=cJSON_CreateObject(), *robj=cJSON_CreateObject();
        char *text;
        if (!out || !robj) {
            cJSON_Delete(out);
            cJSON_Delete(robj);
            return;
        }
        cJSON_AddStringToObject(out,"t","room_updated");
        json_add_cycle(robj,"quantum",s->room->quantum_num,
            s->room->quantum_den);
        cJSON_AddBoolToObject(robj,"locked",s->room->locked);
        cJSON_AddBoolToObject(robj,"solos_off",s->room->solos_off);
        cJSON_AddNumberToObject(robj,"max_members",
            (double)s->room->max_members);
        cJSON_AddItemToObject(out,"room",robj);
        text=json_print(out);
        if (text) {
            director_broadcast_text(s->room,NULL,text,strlen(text));
            free(text);
        }
    }
    if (msg->has_id) send_ack(s,msg->id);
}
static void handle_room_delete(DirectorSession *s, const CpMsg *msg) {
    DirectorRoom *room;
    unsigned i, owner;
    if (!s->member->is_owner || s->room->is_lobby) {
        send_error(s,CP_E_PERM,"room delete is owner-only",msg->has_id,
            msg->id);
        return;
    }
    room=s->room;
    owner=s->member->id;
    if (!director_store_delete(room->id)) {
        send_error(s,CP_E_INTERNAL,"room deletion failed",msg->has_id,
            msg->id);
        return;
    }
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        DirectorSession *peer=sessions[i];
        if (peer && peer->room==room) {
            peer->room=NULL;
            peer->member=NULL;
            peer->joined=0;
            close_with(peer,1000,"room deleted");
        }
    }
    director_log("delete room=%s by=%u",room->id,owner);
    director_room_destroy(room);
}
/* --- invites (owner managed, section 14.2) --- */
static int invite_room_bytes(const char *room_id, uint8_t out[16]) {
    size_t outlen=0;
    if (!cp_b32_decode(room_id,out,16,&outlen) || outlen!=16) return 0;
    return 1;
}
/* Optional join-code wrapper (§14.4): the owner client wraps the invite
   locally and sends ciphertext plus its own salt. The director stores it
   only after the invite signature and slot checks pass. A missing code
   object is fine; a malformed one fails the whole invite. */
static int invite_code_add(const cJSON *item, const char *room,
    const char *invite_id, char *err, size_t errlen) {
    const cJSON *code, *w, *kdf, *alg, *salt, *mem, *ops;
    uint8_t raw[DIRECTOR_CODE_W_MAX], salt_raw[16];
    size_t rawlen=0, saltlen=0;
    double memlimit, opcount;
    if (!item) return 1;
    if (!cJSON_IsObject(item)) goto bad;
    code=cJSON_GetObjectItemCaseSensitive(item,"code");
    w=cJSON_GetObjectItemCaseSensitive(item,"w");
    kdf=cJSON_GetObjectItemCaseSensitive(item,"kdf");
    if (!cJSON_IsString(code) || !code->valuestring ||
        !director_code_valid(code->valuestring) ||
        !cJSON_IsString(w) || !w->valuestring ||
        !cJSON_IsObject(kdf))
        goto bad;
    if (!cp_b64_decode(w->valuestring,raw,sizeof(raw),&rawlen) ||
        !rawlen || rawlen>DIRECTOR_CODE_W_MAX)
        goto bad;
    alg=cJSON_GetObjectItemCaseSensitive(kdf,"alg");
    salt=cJSON_GetObjectItemCaseSensitive(kdf,"salt");
    mem=cJSON_GetObjectItemCaseSensitive(kdf,"memlimit");
    ops=cJSON_GetObjectItemCaseSensitive(kdf,"ops");
    if (!cJSON_IsString(alg) || !alg->valuestring ||
        strcmp(alg->valuestring,"argon2id13") ||
        !cJSON_IsString(salt) || !salt->valuestring ||
        !cp_b64_decode(salt->valuestring,salt_raw,sizeof(salt_raw),
            &saltlen) || saltlen!=sizeof(salt_raw) ||
        !cJSON_IsNumber(mem) || !cJSON_IsNumber(ops) ||
        !isfinite(mem->valuedouble) || !isfinite(ops->valuedouble))
        goto bad;
    memlimit=mem->valuedouble;
    opcount=ops->valuedouble;
    if (!(memlimit>=16.0*1024*1024 && memlimit<=512.0*1024*1024) ||
        memlimit!=(double)(uint32_t)memlimit ||
        opcount<1 || opcount>10 || opcount!=(double)(unsigned)opcount)
        goto bad;
    if (!director_code_add(room,invite_id,code->valuestring,raw,rawlen,
            salt_raw,(uint32_t)memlimit,(unsigned)opcount)) {
        if (err && errlen) {
            snprintf(err,errlen,"join-code store is full");
            err[errlen-1]=0;
        }
        return 0;
    }
    return 1;
bad:
    if (err && errlen) {
        snprintf(err,errlen,"bad join-code fields");
        err[errlen-1]=0;
    }
    return 0;
}
static void handle_invite_create(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    const cJSON *id_item, *ipk_item, *role_item, *epoch_item, *exp_item,
        *uses_item, *osig_item, *code_item;
    uint8_t ipk[32], osig[64], room_bytes[16], icert[90];
    uint8_t invite_id[16];
    size_t outlen=0;
    unsigned i, slot=DIRECTOR_INVITES_MAX;
    uint64_t expires=0;
    static const char context[]="tpc-invite-v1";
    if (!s->member->is_owner) {
        send_error(s,CP_E_PERM,"invites are owner-only",msg->has_id,
            msg->id);
        return;
    }
    if (!s->room->has_opk) {
        send_error(s,CP_E_AUTH,"no owner key",msg->has_id,msg->id);
        return;
    }
    id_item=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"invite_id");
    ipk_item=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"ipk");
    role_item=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"role");
    epoch_item=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"epoch");
    exp_item=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"expires");
    uses_item=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,
        "max_uses");
    osig_item=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"osig");
    code_item=cJSON_GetObjectItemCaseSensitive((const cJSON *)obj,"code");
    if (!cJSON_IsString(id_item) || !id_item->valuestring ||
        !cJSON_IsString(ipk_item) || !cJSON_IsNumber(role_item) ||
        !cJSON_IsNumber(epoch_item) || !cJSON_IsNumber(exp_item) ||
        !cJSON_IsNumber(uses_item) || !cJSON_IsString(osig_item)) {
        send_error(s,CP_E_SCHEMA,
            "invite needs invite_id, ipk, role, epoch, expires, max_uses, osig",
            msg->has_id,msg->id);
        return;
    }
    if (!cp_b32_decode(id_item->valuestring,invite_id,sizeof(invite_id),
            &outlen) ||
        outlen!=sizeof(invite_id) ||
        !cp_b64_decode(ipk_item->valuestring,ipk,sizeof(ipk),&outlen) ||
        outlen!=sizeof(ipk) ||
        !cp_b64_decode(osig_item->valuestring,osig,sizeof(osig),&outlen) ||
        outlen!=sizeof(osig)) {
        send_error(s,CP_E_SCHEMA,"bad invite encoding",msg->has_id,
            msg->id);
        return;
    }
    {
        double role_value=role_item->valuedouble;
        double epoch=epoch_item->valuedouble, max_uses=uses_item->valuedouble;
        double expires_value=exp_item->valuedouble;
        if ((role_value!=1 && role_value!=2) ||
            !(epoch>=0) || epoch!=s->room->key_epoch ||
            epoch!=(double)(int)epoch || max_uses<1 ||
            !(max_uses<=65535) || max_uses!=(double)(int)max_uses ||
            !(expires_value>0) || expires_value>=9007199254740992.0 ||
            expires_value!=(double)(uint64_t)expires_value) {
            send_error(s,CP_E_SCHEMA,"bad invite fields",msg->has_id,
                msg->id);
            return;
        }
        int role=(int)role_value;
        if (!invite_room_bytes(s->room->id,room_bytes)) {
            send_error(s,CP_E_INTERNAL,"bad room id",msg->has_id,msg->id);
            return;
        }
        memcpy(icert,context,sizeof(context)-1);
        memcpy(icert+sizeof(context)-1,room_bytes,sizeof(room_bytes));
        memcpy(icert+sizeof(context)-1+sizeof(room_bytes),invite_id,
            sizeof(invite_id));
        memcpy(icert+sizeof(context)-1+sizeof(room_bytes)+
            sizeof(invite_id),ipk,sizeof(ipk));
        icert[sizeof(context)-1+16+16+32]=(uint8_t)role;
        icert[sizeof(context)-1+16+16+32+1]=
            (uint8_t)((unsigned)epoch>>8);
        icert[sizeof(context)-1+16+16+32+2]=(uint8_t)epoch;
        expires=(uint64_t)expires_value;
        for (i=0;i<8;i++)
            icert[sizeof(context)-1+16+16+32+3+i]=
                (uint8_t)(expires>>(56-8*i));
        icert[sizeof(context)-1+16+16+32+3+8]=
            (uint8_t)((unsigned)max_uses>>8);
        icert[sizeof(context)-1+16+16+32+3+8+1]=(uint8_t)max_uses;
        if (crypto_sign_verify_detached(osig,icert,sizeof(icert),
                s->room->opk)!=0) {
            send_error(s,CP_E_AUTH,"bad invite signature",msg->has_id,
                msg->id);
            return;
        }
        for (i=0;i<DIRECTOR_INVITES_MAX;i++) {
            if (s->room->invites[i].used &&
                !strcmp(s->room->invites[i].id,id_item->valuestring)) {
                send_error(s,CP_E_INVITE_INVALID,"invite id already used",
                    msg->has_id,msg->id);
                return;
            }
            if (slot>=DIRECTOR_INVITES_MAX && !s->room->invites[i].used)
                slot=i;
        }
        if (slot>=DIRECTOR_INVITES_MAX ||
            !director_room_invite_available(s->room)) {
            send_error(s,CP_E_QUOTA,"too many invites",msg->has_id,msg->id);
            return;
        }
        {
            char code_err[96]="";
            int code_ok=invite_code_add(code_item,s->room->id,
                    id_item->valuestring,code_err,sizeof(code_err));
            if (!code_ok) {
                send_error(s,CP_E_SCHEMA,
                    code_err[0]?code_err:"bad invite code",msg->has_id,
                    msg->id);
                return;
            }
        }
        {
            DirectorInvite *entry=&s->room->invites[slot];
            entry->used=1;
            snprintf(entry->id,sizeof(entry->id),"%s",id_item->valuestring);
            memcpy(entry->ipk,ipk,sizeof(entry->ipk));
            entry->role=role;
            entry->epoch=(uint16_t)epoch;
            entry->expires=expires;
            entry->max_uses=(uint32_t)max_uses;
            entry->uses=0;
            entry->revoked=0;
            memcpy(entry->osig,osig,sizeof(entry->osig));
            s->room->dirty=1;
        }
    }
    if (msg->has_id) send_ack(s,msg->id);
}
static void handle_invite_list(DirectorSession *s, const CpMsg *msg) {
    cJSON *out, *list;
    unsigned i;
    if (!s->member->is_owner) {
        send_error(s,CP_E_PERM,"invites are owner-only",msg->has_id,
            msg->id);
        return;
    }
    out=cJSON_CreateObject();
    list=cJSON_CreateArray();
    if (!out || !list) {
        cJSON_Delete(out);
        cJSON_Delete(list);
        return;
    }
    cJSON_AddStringToObject(out,"t","invites");
    for (i=0;i<DIRECTOR_INVITES_MAX;i++) {
        const DirectorInvite *entry=&s->room->invites[i];
        cJSON *item;
        if (!entry->used) continue;
        item=cJSON_CreateObject();
        if (!item) continue;
        cJSON_AddStringToObject(item,"id",entry->id);
        cJSON_AddNumberToObject(item,"role",(double)entry->role);
        cJSON_AddNumberToObject(item,"epoch",(double)entry->epoch);
        cJSON_AddNumberToObject(item,"expires",(double)entry->expires);
        cJSON_AddNumberToObject(item,"uses",(double)entry->uses);
        cJSON_AddNumberToObject(item,"max_uses",(double)entry->max_uses);
        cJSON_AddBoolToObject(item,"revoked",entry->revoked);
        if (!cJSON_AddItemToArray(list,item)) cJSON_Delete(item);
    }
    cJSON_AddItemToObject(out,"invites",list);
    if (msg->has_id) cJSON_AddNumberToObject(out,"ref",(double)msg->id);
    {
        /* json_print takes ownership of out. */
        char *text=json_print(out);
        if (text) {
            director_session_send(s,text,strlen(text));
            free(text);
        }
    }
}
static void handle_invite_revoke(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    const cJSON *id_item=cJSON_GetObjectItemCaseSensitive(
        (const cJSON *)obj,"invite_id");
    unsigned i;
    if (!s->member->is_owner) {
        send_error(s,CP_E_PERM,"invites are owner-only",msg->has_id,
            msg->id);
        return;
    }
    if (!cJSON_IsString(id_item) || !id_item->valuestring) {
        send_error(s,CP_E_SCHEMA,"invite id required",msg->has_id,
            msg->id);
        return;
    }
    for (i=0;i<DIRECTOR_INVITES_MAX;i++) {
        if (s->room->invites[i].used &&
            !strcmp(s->room->invites[i].id,id_item->valuestring)) {
            s->room->invites[i].revoked=1;
            s->room->dirty=1;
            if (msg->has_id) send_ack(s,msg->id);
            return;
        }
    }
    send_error(s,CP_E_NOT_FOUND,"unknown invite",msg->has_id,msg->id);
}
/* --- ack (late-activation relay to the eval author) --- */
static void handle_ack(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    uint32_t ref=0;
    unsigned i;
    if (!cp_get_u32(obj,"ref",&ref)) return;
    for (i=0;i<DIRECTOR_RECENT_EVALS;i++) {
        unsigned j;
        if (recent_evals[i].room!=s->room ||
            recent_evals[i].seq!=ref)
            continue;
        for (j=0;j<DIRECTOR_SESSIONS_MAX;j++) {
            DirectorSession *peer=sessions[j];
            cJSON *out;
            char *text;
            if (!peer || peer==s || peer->room!=s->room || !peer->member)
                continue;
            if (peer->member->id!=recent_evals[i].member) continue;
            out=cJSON_CreateObject();
            if (!out) return;
            cJSON_AddStringToObject(out,"t","ack");
            cJSON_AddNumberToObject(out,"ref",(double)ref);
            {
                const cJSON *late=cJSON_GetObjectItemCaseSensitive(
                    (const cJSON *)obj,"late_by");
                if (cJSON_IsNumber(late))
                    cJSON_AddNumberToObject(out,"late_by",late->valuedouble);
            }
            text=json_print(out);
            if (!text) return;
            director_session_send(peer,text,strlen(text));
            free(text);
            return;
        }
        return;
    }
    if (msg->has_id) send_ack(s,msg->id);
}
/* --- leave --- */
static void handle_leave(DirectorSession *s, const CpMsg *msg) {
    if (msg->has_id) send_ack(s,msg->id);
    /* Explicit leave drops the member record; a bare disconnect keeps it
       for resume (see director_session_closed). */
    if (s->room) s->room->dirty=1;
    director_session_closed(s,0);
    close_with(s,1000,"bye");
}
/* --- key rotation (§14.6) --- */
static void clear_old_ciphertext(DirectorRoom *room) {
    unsigned slot, k;
    for (slot=0;slot<DIRECTOR_SLOTS_MAX;slot++) {
        DirectorSlot *state=&room->slots[slot];
        if (state->has_snapshot) {
            free(state->snapshot.data);
            memset(&state->snapshot,0,sizeof(state->snapshot));
            state->has_snapshot=0;
        }
        if (state->log) {
            for (k=0;k<state->log_count;k++)
                free(state->log[(state->log_start+k)%DIRECTOR_LOG_CAP].data);
            free(state->log);
            state->log=NULL;
        }
        state->log_start=0;
        state->log_count=0;
        state->snapshot_req_pending=0;
        state->snapshot_req_fresh=0;
        state->snapshot_req_tried=0;
        state->snapshot_rekey=(slot==0 || state->used);
        state->resync_req_us=0;
        state->resync_req_member=0;
        state->resync_req_recipient=0;
        state->resync_req_tried=0;
        state->resync_req_pending=0;
    }
}
static void snapshot_maybe_request(DirectorRoom *room, unsigned slot,
    uint64_t now_us);
static char *rekey_text(uint16_t epoch,
    const CcrRekeyEntry *entries, size_t n, const uint8_t osig[64]);
static void handle_rekey(DirectorSession *s, const CpMsg *msg) {
    const cJSON *epoch_item, *entries_item, *osig_item, *entry;
    const void *obj=msg->owned;
    uint8_t digest[32], osig[64], sealed[CCR_REKEY_SEALED_BYTES];
    CcrRekeyEntry parsed[DIRECTOR_MEMBERS_MAX];
    size_t outlen=0, n=0, i;
    int epoch;
    if (s->room->is_lobby || !s->room->has_opk || !s->member->is_owner ||
        sodium_memcmp(s->member->pk,s->room->opk,CCR_PK_BYTES)!=0) {
        send_error(s,CP_E_PERM,"owner only",msg->has_id,msg->id);
        return;
    }
    epoch_item=cJSON_GetObjectItemCaseSensitive(obj,"epoch");
    entries_item=cJSON_GetObjectItemCaseSensitive(obj,"entries");
    osig_item=cJSON_GetObjectItemCaseSensitive(obj,"osig");
    if (!cJSON_IsNumber(epoch_item) || !(epoch_item->valuedouble>=1) ||
        epoch_item->valuedouble>65535 ||
        floor(epoch_item->valuedouble)!=epoch_item->valuedouble ||
        !cJSON_IsArray(entries_item) ||
        !cJSON_IsString(osig_item) ||
        !cp_b64_decode(osig_item->valuestring,osig,sizeof(osig),
            &outlen) || outlen!=sizeof(osig)) {
        send_error(s,CP_E_SCHEMA,"bad rekey",msg->has_id,msg->id);
        return;
    }
    epoch=(int)epoch_item->valuedouble;
    if (epoch<0 || epoch>65535 ||
        (uint64_t)epoch!=s->room->key_epoch+1) {
        send_error(s,CP_E_EPOCH,"stale or future epoch",msg->has_id,msg->id);
        return;
    }
    cJSON_ArrayForEach(entry,entries_item) {
        uint32_t member;
        const cJSON *sealed_item=cJSON_GetObjectItemCaseSensitive(entry,
            "sealed");
        if (n>=DIRECTOR_MEMBERS_MAX || !cp_get_u32(entry,"member",&member) ||
            !member ||
            !cJSON_IsString(sealed_item) ||
            !cp_b64_decode(sealed_item->valuestring,sealed,sizeof(sealed),
                &outlen) || outlen!=sizeof(sealed)) {
            send_error(s,CP_E_SCHEMA,"bad rekey entry",msg->has_id,msg->id);
            return;
        }
        memset(&parsed[n],0,sizeof(parsed[n]));
        parsed[n].member=member;
        memcpy(parsed[n].sealed,sealed,sizeof(sealed));
        parsed[n].len=sizeof(sealed);
        n++;
    }
    if (!n || !ccr_rekey_digest(parsed,n,digest) ||
        !ccr_rekey_verify(s->room->opk,s->room->id,(uint16_t)epoch,digest,
            osig)) {
        send_error(s,CP_E_AUTH,"bad rekey signature",msg->has_id,msg->id);
        return;
    }
    /* Enforce one envelope per current member, no duplicates. */
    for (i=0;i<n;i++) {
        unsigned k;
        if (!director_member_by_id(s->room,parsed[i].member)) {
            send_error(s,CP_E_SCHEMA,"unknown rekey member",msg->has_id,
                msg->id);
            return;
        }
        for (k=0;k<i;k++)
            if (parsed[k].member==parsed[i].member) {
                send_error(s,CP_E_SCHEMA,"duplicate rekey member",
                    msg->has_id,msg->id);
                return;
            }
    }
    for (i=0;i<n && parsed[i].member!=s->member->id;i++) {}
    if (i==n) {
        send_error(s,CP_E_SCHEMA,"owner rekey envelope required",msg->has_id,msg->id);
        return;
    }
    char *text=rekey_text((uint16_t)epoch,parsed,n,osig);
    if (!text) return;
    s->room->grace_epoch=(uint16_t)s->room->key_epoch;
    s->room->grace_valid=1;
    s->room->grace_until_us=director_now_us()+30u*1000000u;
    s->room->key_epoch=(uint16_t)epoch;
    s->room->dirty=1;
    memset(&s->room->pending_rekey,0,sizeof(s->room->pending_rekey));
    s->room->pending_rekey.used=1;
    s->room->pending_rekey.epoch=(uint16_t)epoch;
    s->room->pending_rekey.n=n;
    memcpy(s->room->pending_rekey.entries,parsed,
        n*sizeof(parsed[0]));
    memcpy(s->room->pending_rekey.osig,osig,sizeof(osig));
    clear_old_ciphertext(s->room);
    director_broadcast_text(s->room,NULL,text,strlen(text));
    free(text);
    /* Old ciphertext is gone: request fresh snapshots for every slot so
       the room can rebuild under the new epoch (§14.6). */
    for (i=0;i<DIRECTOR_SLOTS_MAX;i++)
        snapshot_maybe_request(s->room,i,director_now_us());
    send_ack(s,msg->has_id?msg->id:0);
}
static cJSON *rekey_object(const CcrRekeyEntry *entries, size_t n,
    uint16_t epoch, const uint8_t osig[64]) {
    cJSON *out=cJSON_CreateObject(), *array=cJSON_CreateArray();
    char b64[CCR_REKEY_SEALED_BYTES*2], sig[128];
    size_t i;
    if (!out || !array || !entries || !n || n>DIRECTOR_MEMBERS_MAX ||
        !epoch || !osig) goto fail;
    if (!cJSON_AddNumberToObject(out,"epoch",(double)epoch)) goto fail;
    for (i=0;i<n;i++) {
        cJSON *item=cJSON_CreateObject();
        if (!item || cp_b64_encode(entries[i].sealed,entries[i].len,
                b64,sizeof(b64))==0) {
            cJSON_Delete(item);
            goto fail;
        }
        if (!cJSON_AddNumberToObject(item,"member",
                (double)entries[i].member) ||
            !cJSON_AddStringToObject(item,"sealed",b64) ||
            !cJSON_AddItemToArray(array,item)) {
            cJSON_Delete(item);
            goto fail;
        }
    }
    if (!cJSON_AddItemToObject(out,"entries",array)) goto fail;
    array=NULL;
    if (cp_b64_encode(osig,64,sig,sizeof(sig))==0 ||
        !cJSON_AddStringToObject(out,"osig",sig)) goto fail;
    return out;
fail:
    cJSON_Delete(array);
    cJSON_Delete(out);
    return NULL;
}
static char *rekey_text(uint16_t epoch,
    const CcrRekeyEntry *entries, size_t n, const uint8_t osig[64]) {
    cJSON *out=rekey_object(entries,n,epoch,osig);
    if (!out) return NULL;
    if (!cJSON_AddStringToObject(out,"t","rekey")) {
        cJSON_Delete(out);
        return NULL;
    }
    return json_print(out);
}
static void handle_member_kick(DirectorSession *s, const CpMsg *msg,
    int ban) {
    const void *obj=msg->owned;
    uint32_t id=0;
    uint8_t sig[CCR_SIG_BYTES];
    char pk_b64[64], sig_b64[128];
    size_t outlen=0;
    DirectorMember *target;
    cJSON *out;
    char *text, *notice;
    uint16_t epoch_next;
    unsigned i, record=s->room->banned_n;
    int permanent=0;
    if (s->room->is_lobby || !s->room->has_opk || !s->member->is_owner ||
        sodium_memcmp(s->member->pk,s->room->opk,CCR_PK_BYTES)!=0) {
        send_error(s,CP_E_PERM,"owner only",msg->has_id,msg->id);
        return;
    }
    if (!cp_get_u32(obj,"member",&id) || !id ||
        !cp_get_b64(obj,"kcert",sig,sizeof(sig),&outlen) ||
        outlen!=sizeof(sig)) {
        send_error(s,CP_E_SCHEMA,"member and kcert required",msg->has_id,
            msg->id);
        return;
    }
    target=director_member_by_id(s->room,id);
    if (!target || target==s->member || target->is_owner ||
        sodium_memcmp(target->pk,s->room->opk,CCR_PK_BYTES)==0) {
        send_error(s,CP_E_NOT_FOUND,"member not found",msg->has_id,msg->id);
        return;
    }
    if (s->room->key_epoch>=65535) {
        send_error(s,CP_E_EPOCH,"epoch exhausted",msg->has_id,msg->id);
        return;
    }
    epoch_next=(uint16_t)(s->room->key_epoch+1);
    if (!ccr_kick_verify(s->room->opk,s->room->id,target->pk,epoch_next,ban,sig)) {
        send_error(s,CP_E_AUTH,"bad kick certificate",msg->has_id,msg->id);
        return;
    }
    for (i=0;i<s->room->banned_n;i++) {
        if (memcmp(s->room->banned_pk[i],target->pk,CCR_PK_BYTES)) continue;
        record=i;
        permanent=s->room->banned_until[i]==0;
        break;
    }
    if (record==s->room->banned_n) {
        for (i=0;i<s->room->banned_n;i++)
            if (s->room->banned_until[i] &&
                s->room->banned_until[i]<=s->room->key_epoch)
                record=i;
    }
    if (record>=DIRECTOR_MEMBERS_MAX) {
        send_error(s,CP_E_ROOM_FULL,"removal list full",msg->has_id,msg->id);
        return;
    }
    out=cJSON_CreateObject();
    if (!out) return;
    if (!cp_b64_encode(target->pk,sizeof(target->pk),pk_b64,sizeof(pk_b64)) ||
        !cp_b64_encode(sig,sizeof(sig),sig_b64,sizeof(sig_b64)) ||
        !cJSON_AddStringToObject(out,"t","member_kicked") ||
        !cJSON_AddBoolToObject(out,"ban",ban) ||
        !cJSON_AddNumberToObject(out,"member",(double)id) ||
        !cJSON_AddStringToObject(out,"pk",pk_b64) ||
        !cJSON_AddStringToObject(out,"kcert",sig_b64) ||
        !cJSON_AddNumberToObject(out,"epoch_next",(double)epoch_next)) {
        cJSON_Delete(out);
        return;
    }
    text=cJSON_PrintUnformatted(out);
    cJSON *type=cJSON_GetObjectItemCaseSensitive(out,"t");
    if (!text || !cJSON_SetValuestring(type,"kicked")) {
        cJSON_Delete(out);
        free(text);
        return;
    }
    notice=json_print(out);
    if (!notice) {
        free(text);
        return;
    }
    if (!text) { free(notice); return; }
    memcpy(s->room->banned_pk[record],target->pk,CCR_PK_BYTES);
    s->room->banned_until[record]=(ban||permanent)?0:epoch_next;
    if (ban||permanent) {
        if (target->has_peer_prefix) {
            memcpy(s->room->banned_prefix[record],target->peer_prefix,16);
            s->room->has_banned_prefix[record]=1;
        }
    } else {
        s->room->has_banned_prefix[record]=0;
    }
    if (record==s->room->banned_n) s->room->banned_n++;
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        DirectorSession *peer=sessions[i];
        if (!peer || peer->member!=target || peer->room!=s->room) continue;
        peer->member=NULL;
        peer->room=NULL;
        peer->joined=0;
        director_session_send(peer,notice,strlen(notice));
        close_with(peer,ban?4003:4001,"kicked");
    }
    free(notice);
    director_broadcast_text(s->room,NULL,text,strlen(text));
    free(text);
    for (i=0;i<DIRECTOR_SLOTS_MAX;i++) {
        DirectorSlot *slot=&s->room->slots[i];
        unsigned kept=0;
        if (slot->owner==id) slot->owner=0;
        for (unsigned j=0;j<slot->acl_n;j++)
            if (slot->acl[j]!=id) slot->acl[kept++]=slot->acl[j];
        slot->acl_n=kept;
        if (slot->resync_req_member==id || slot->resync_req_recipient==id)
            slot->resync_req_pending=0;
        if (slot->snapshot_req_pending && slot->snapshot_req_member==id) {
            slot->snapshot_req_pending=0;
            slot->snapshot_req_fresh=0;
            slot->snapshot_req_member=0;
        }
    }
    director_member_remove(s->room,target);
    s->room->dirty=1;
    director_log("kick room=%s by=%u target=%u ban=%d members=%u",
        s->room->id,s->member->id,id,ban?1:0,
        room_member_count(s->room));
    send_ack(s,msg->has_id?msg->id:0);
}
/* --- dispatcher --- */
static void handle_resync_req(DirectorSession *s, const CpMsg *msg);
static int is_client_type(CpType type) {
    switch (type) {
    case CP_T_HELLO: case CP_T_AUTH: case CP_T_JOIN: case CP_T_PING:
    case CP_T_PONG_REQ:
    case CP_T_EVAL_REQ: case CP_T_TEMPO_REQ: case CP_T_TRANSPORT_REQ:
    case CP_T_SLOT_CREATE: case CP_T_SLOT_UPDATE: case CP_T_SLOT_DELETE:
    case CP_T_ACK: case CP_T_SLIDER: case CP_T_INVITE_CREATE:
    case CP_T_INVITE_REVOKE: case CP_T_INVITE_LIST: case CP_T_MEMBER_KICK:
    case CP_T_MEMBER_BAN: case CP_T_REKEY: case CP_T_REKEY_ACK:
    case CP_T_ROOM_UPDATE: case CP_T_ROOM_DELETE: case CP_T_SEALED_MSG:
    case CP_T_LEAVE: case CP_T_PROFILE_UPDATE: case CP_T_TEMPO_GRANT:
    case CP_T_RESYNC_REQ:
        return 1;
    default:
        break;
    }
    return 0;
}
static void dispatch_control(DirectorSession *s, const CpMsg *msg,
    const DirectorConfig *config) {
    if (!is_client_type(msg->type)) {
        send_error(s,CP_E_TYPE,"unknown or server-side type",
            msg->has_id,msg->id);
        return;
    }
    if ((msg->type==CP_T_HELLO && s->phase!=0) ||
        (msg->type==CP_T_AUTH && s->phase!=1)) {
        send_error(s,CP_E_PERM,"invalid handshake phase",msg->has_id,msg->id);
        return;
    }
    if (msg->type!=CP_T_HELLO && s->phase==0) {
        send_error(s,CP_E_PERM,"hello first",msg->has_id,msg->id);
        return;
    }
    if (msg->type!=CP_T_HELLO && msg->type!=CP_T_AUTH && s->phase<2) {
        send_error(s,CP_E_PERM,"auth required",msg->has_id,msg->id);
        return;
    }
    if (s->phase>=2 && (!s->member || !s->room ||
        (!s->joined && msg->type!=CP_T_JOIN && msg->type!=CP_T_PING &&
            msg->type!=CP_T_PONG_REQ && msg->type!=CP_T_LEAVE))) {
        send_error(s,CP_E_PERM,"join required",msg->has_id,msg->id);
        return;
    }
    /* Per-kind rate limits (§13.6, authed members only): rejects drop the
       frame with a throttled "rate" error; abuse sustained past 30 s
       closes the connection. JOIN/LEAVE/ACKs stay on the coarse bucket
       checked in director_session_receive. */
    {
        RateKind kind=RL_NKINDS;
        switch (msg->type) {
        case CP_T_EVAL_REQ:
            kind=RL_EVAL;
            break;
        case CP_T_TEMPO_REQ: case CP_T_TEMPO_GRANT:
        case CP_T_TRANSPORT_REQ: case CP_T_SLOT_CREATE:
        case CP_T_SLOT_UPDATE: case CP_T_SLOT_DELETE:
        case CP_T_ROOM_UPDATE: case CP_T_ROOM_DELETE:
        case CP_T_MEMBER_KICK: case CP_T_MEMBER_BAN: case CP_T_REKEY:
            kind=RL_TEMPO;
            break;
        case CP_T_PING:
        case CP_T_PONG_REQ:
            kind=RL_PING;
            break;
        case CP_T_PROFILE_UPDATE:
            kind=RL_PROFILE;
            break;
        case CP_T_SEALED_MSG: case CP_T_SLIDER: case CP_T_RESYNC_REQ:
            kind=RL_MSG;
            break;
        case CP_T_INVITE_CREATE: case CP_T_INVITE_REVOKE:
        case CP_T_INVITE_LIST:
            kind=RL_INVITE;
            break;
        default:
            break;
        }
        if (kind!=RL_NKINDS && s->member) {
            int close_conn=0;
            uint64_t now=director_now_us();
            if (!rl_check(&s->member->rl,kind,now,&close_conn)) {
                if (rl_error_ok(&s->last_rate_err_us,now))
                    send_error(s,CP_E_RATE,"too fast",msg->has_id,msg->id);
                if (close_conn) {
                    director_log("rate abuse from member %u",
                        s->member->id);
                    close_with(s,1008,"rate limit exceeded");
                }
                return;
            }
        }
    }
    switch (msg->type) {
    case CP_T_HELLO:
        handle_hello(s,msg,config);
        break;
    case CP_T_AUTH:
        handle_auth(s,msg,config);
        break;
    case CP_T_JOIN:
        handle_join(s,msg);
        break;
    case CP_T_PING:
        handle_ping(s,msg);
        break;
    case CP_T_PONG_REQ:
        handle_pong_req(s,msg);
        break;
    case CP_T_EVAL_REQ:
        handle_eval_req(s,msg);
        break;
    case CP_T_TEMPO_REQ:
        handle_tempo_req(s,msg);
        break;
    case CP_T_TRANSPORT_REQ:
        handle_transport_req(s,msg);
        break;
    case CP_T_SEALED_MSG:
        handle_sealed_relay(s,msg,"sealed_msg");
        break;
    case CP_T_RESYNC_REQ:
        handle_resync_req(s,msg);
        break;
    case CP_T_SLIDER:
        handle_sealed_relay(s,msg,"slider");
        break;
    case CP_T_SLOT_CREATE:
        handle_slot_create(s,msg);
        break;
    case CP_T_SLOT_UPDATE:
        handle_slot_update(s,msg);
        break;
    case CP_T_SLOT_DELETE:
        handle_slot_delete(s,msg);
        break;
    case CP_T_ROOM_UPDATE:
        handle_room_update(s,msg);
        break;
    case CP_T_ROOM_DELETE:
        handle_room_delete(s,msg);
        break;
    case CP_T_ACK:
        handle_ack(s,msg);
        break;
    case CP_T_LEAVE:
        handle_leave(s,msg);
        break;
    case CP_T_TEMPO_GRANT:
        handle_tempo_grant(s,msg);
        break;
    case CP_T_PROFILE_UPDATE:
        handle_profile_update(s,msg);
        break;
    case CP_T_INVITE_CREATE:
        handle_invite_create(s,msg);
        break;
    case CP_T_INVITE_LIST:
        handle_invite_list(s,msg);
        break;
    case CP_T_INVITE_REVOKE:
        handle_invite_revoke(s,msg);
        break;
    case CP_T_MEMBER_KICK: case CP_T_MEMBER_BAN:
        handle_member_kick(s,msg,msg->type==CP_T_MEMBER_BAN);
        break;
    case CP_T_REKEY:
        handle_rekey(s,msg);
        break;
    case CP_T_REKEY_ACK:
        if (msg->has_id) send_ack(s,msg->id);
        break;
    default:
        send_error(s,CP_E_TYPE,"unknown type",msg->has_id,msg->id);
        break;
    }
}
/* --- binary frames --- */
static void relay_binary(DirectorRoom *room, DirectorSession *except,
    DirectorSession *recipient, uint8_t kind, unsigned slot, uint32_t member,
    uint32_t seq,
    uint16_t epoch, uint8_t flags, const uint8_t *payload, size_t len) {
    uint8_t *frame=malloc(20+len);
    if (!frame) return;
    frame[0]=CP_BIN_VER;
    frame[1]=kind;
    frame[2]=(uint8_t)(slot>>8);
    frame[3]=(uint8_t)slot;
    frame[4]=(uint8_t)(member>>24);
    frame[5]=(uint8_t)(member>>16);
    frame[6]=(uint8_t)(member>>8);
    frame[7]=(uint8_t)member;
    frame[8]=(uint8_t)(seq>>24);
    frame[9]=(uint8_t)(seq>>16);
    frame[10]=(uint8_t)(seq>>8);
    frame[11]=(uint8_t)seq;
    frame[12]=(uint8_t)(epoch>>8);
    frame[13]=(uint8_t)epoch;
    /* Preserve the frame flags verbatim: sealed rooms send 0, lobbies
       send PLAINTEXT, and receivers choose decrypt vs verbatim copy on
       this bit. Zeroing it here silently drops every lobby frame. */
    frame[14]=flags;
    frame[15]=0;
    frame[16]=(uint8_t)(len>>24);
    frame[17]=(uint8_t)(len>>16);
    frame[18]=(uint8_t)(len>>8);
    frame[19]=(uint8_t)len;
    if (len) memcpy(frame+20,payload,len);
    if (recipient) director_session_send_binary(recipient,frame,20+len);
    else director_broadcast_binary(room,except,frame,20+len);
    free(frame);
}
#define DIRECTOR_SNAPSHOT_TIMEOUT_US 30000000u
#define DIRECTOR_RESYNC_INTERVAL_US 5000000u
static int snapshot_target(DirectorRoom *room, unsigned slot, int fallback,
    DirectorSession **target) {
    DirectorSession *best=NULL;
    unsigned i;
    if (!room || !target || slot>=DIRECTOR_SLOTS_MAX) return 0;
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        DirectorSession *s=sessions[i];
        DirectorSlot *state=&room->slots[slot];
        if (!s || s->room!=room || !s->member || s->phase<2 || !s->joined)
            continue;
        if (!slot_writable(room,s->member,slot)) continue;
        if (state->snapshot_req_tried &
            (1u<<(s->member->id>0?s->member->id-1:0))) continue;
        if (!fallback) {
            if (slot==0) {
                if (!best || s->connected_us<best->connected_us) best=s;
            } else if (state->owner==s->member->id) {
                best=s;
                break;
            }
        } else if (!best || s->connected_us<best->connected_us) {
            best=s;
        }
    }
    if (target) *target=best;
    return best!=NULL;
}
static void send_snapshot_request(DirectorSession *s, unsigned slot) {
    DirectorSlot *state=&s->room->slots[slot];
    cJSON *obj=NULL, *upto=NULL;
    char *text=NULL;
    unsigned i;
    int has_marks=0;
    if (!director_store_begin_snapshot(s->room,slot,s->member->id,s->member->pk,
            (uint16_t)s->room->key_epoch,director_now_us())) return;
    obj=cJSON_CreateObject();
    upto=cJSON_CreateObject();
    if (!obj || !upto) goto fail;
    cJSON_AddStringToObject(obj,"t","snapshot_req");
    cJSON_AddNumberToObject(obj,"slot",(double)slot);
    for (i=1;i<=DIRECTOR_MEMBERS_MAX;i++) {
        char key[16];
        if (!state->snapshot_req_upto[i]) continue;
        snprintf(key,sizeof(key),"%u",i);
        cJSON_AddNumberToObject(upto,key,
            (double)state->snapshot_req_upto[i]);
        has_marks=1;
    }
    if (!has_marks && state->snapshot_rekey)
        cJSON_AddBoolToObject(obj,"refresh",1);
    cJSON_AddItemToObject(obj,"upto",upto);
    upto=NULL;
    text=json_print(obj);
    obj=NULL;
    if (!text || !director_session_send(s,text,strlen(text))) goto fail;
    free(text);
    return;
fail:
    free(text);
    cJSON_Delete(obj);
    cJSON_Delete(upto);
    state->snapshot_req_pending=0;
    state->snapshot_req_member=0;
    state->snapshot_req_fresh=0;
}
static void snapshot_maybe_request(DirectorRoom *room, unsigned slot,
    uint64_t now_us) {
    DirectorSlot *state;
    DirectorSession *target=NULL;
    int fallback;
    if (!room || slot>=DIRECTOR_SLOTS_MAX ||
        !director_store_needs_snapshot(room,slot)) return;
    state=&room->slots[slot];
    fallback=state->snapshot_req_tried!=0;
    if (state->snapshot_req_pending) {
        if (now_us-state->snapshot_req_us<=DIRECTOR_SNAPSHOT_TIMEOUT_US)
            return;
        if (state->snapshot_req_member>0 &&
            state->snapshot_req_member<=DIRECTOR_MEMBERS_MAX)
            state->snapshot_req_tried|=
                1u<<(state->snapshot_req_member-1);
        state->snapshot_req_pending=0;
        state->snapshot_req_member=0;
        state->snapshot_req_fresh=0;
        fallback=1;
    }
    if (!snapshot_target(room,slot,fallback,&target)) {
        if (!fallback) {
            /* The preferred slot owner is offline: there is no request to
               time out, so ask another writer immediately. */
            fallback=1;
            (void)snapshot_target(room,slot,fallback,&target);
        } else {
            state->snapshot_req_tried=0;
            (void)snapshot_target(room,slot,0,&target);
        }
        if (!target) return;
    }
    send_snapshot_request(target,slot);
}
/* Recovery selects a different writer and uses a live-only reply.
   The store's compaction cutoff applies only to kind 3. */
static DirectorSession *resync_target(DirectorRoom *room, unsigned slot,
    DirectorSession *except, uint32_t tried) {
    DirectorSession *best=NULL;
    unsigned i;
    if (!room || slot>=DIRECTOR_SLOTS_MAX) return NULL;
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        DirectorSession *s=sessions[i];
        if (!s || s==except || !s->doc_resync || s->room!=room || !s->member ||
            s->phase<2 || !s->joined) continue;
        if (!slot_writable(room,s->member,slot)) continue;
        if (tried & (1u<<(s->member->id-1))) continue;
        if (slot!=0 && room->slots[slot].owner==s->member->id) return s;
        if (!best || s->connected_us<best->connected_us) best=s;
    }
    return best;
}
static void handle_resync_req(DirectorSession *s, const CpMsg *msg) {
    const void *obj=msg->owned;
    unsigned slot=0;
    uint64_t now=director_now_us();
    DirectorSession *target=NULL;
    DirectorSlot *state;
    cJSON *out;
    char *text=NULL;
    if (!s->doc_resync) return;
    if (!check_slot(obj,&slot)) {
        send_error(s,CP_E_SCHEMA,"slot 0-15 required",msg->has_id,msg->id);
        return;
    }
    state=&s->room->slots[slot];
    if (slot && !state->used) return;
    if (state->resync_req_us &&
        now-state->resync_req_us<DIRECTOR_RESYNC_INTERVAL_US)
        return;
    state->resync_req_us=now;
    state->resync_req_pending=0;
    target=resync_target(s->room,slot,s,state->resync_req_tried);
    if (!target && state->resync_req_tried) {
        state->resync_req_tried=0;
        target=resync_target(s->room,slot,s,0);
    }
    if (!target) {
        send_error(s,CP_E_NOT_FOUND,"no snapshot source",msg->has_id,msg->id);
        return;
    }
    out=cJSON_CreateObject();
    if (!out) return;
    cJSON_AddStringToObject(out,"t","snapshot_req");
    cJSON_AddNumberToObject(out,"slot",(double)slot);
    cJSON_AddBoolToObject(out,"resync",1);
    text=json_print(out);
    state->resync_req_tried|=1u<<(target->member->id-1);
    if (!text || !director_session_send(target,text,strlen(text)))
        director_log("resync request room=%s slot=%u failed",s->room->id,
            slot);
    else {
        state->resync_req_member=target->member->id;
        state->resync_req_recipient=s->member->id;
        state->resync_req_pending=1;
    }
    free(text);
}
static void handle_binary(DirectorSession *s, const uint8_t *frame,
    size_t len) {
    CpBinHeader hdr;
    const uint8_t *payload=NULL;
    size_t payload_len=0;
    CpError error;
    if (s->phase<2 || !s->room || !s->member || !s->joined) {
        send_error(s,CP_E_PERM,s->phase<2?"auth required":"join required",
            0,0);
        return;
    }
    error=cp_parse_binary(frame,len,&hdr,&payload,&payload_len);
    if (error!=CP_E_NONE) {
        if (director_strike(s->room,s->member,director_now_us())>=3)
            close_with(s,1008,"bad frame");
        else
            send_error(s,error,"binary rejected",0,0);
        return;
    }
    if (hdr.kind==2) {
        if (hdr.slot!=CP_AWARENESS_SLOT) {
            send_error(s,CP_E_SCHEMA,"awareness slot required",0,0);
            return;
        }
    } else if (hdr.slot>=DIRECTOR_SLOTS_MAX) {
        send_error(s,CP_E_SCHEMA,"slot out of range",0,0);
        return;
    }
    if (!room_epoch_allowed(s->room,hdr.epoch)) {
        send_error(s,CP_E_EPOCH,hdr.epoch<s->room->key_epoch?
            "stale epoch":"future epoch",0,0);
        return;
    }
    /* Presence is ephemeral and may be published by any joined member,
       including listeners. Document writes retain the slot ACL. */
    if (hdr.kind!=2 && !slot_writable(s->room,s->member,hdr.slot)) {
        send_error(s,CP_E_PERM,"slot owner or room owner",0,0);
        return;
    }
    if (hdr.kind==CP_BIN_RESYNC_SNAPSHOT) {
        const DirectorSlot *state=&s->room->slots[hdr.slot];
        if (!state->resync_req_pending || !hdr.seq ||
            state->resync_req_member!=s->member->id ||
            hdr.epoch!=s->room->key_epoch ||
            director_now_us()-state->resync_req_us>=
                DIRECTOR_RESYNC_INTERVAL_US) return;
    }
    if (s->room->is_lobby && !(hdr.flags&CP_BIN_FLAG_PLAINTEXT)) {
        send_error(s,CP_E_PERM,"lobby frames must be plaintext",0,0);
        return;
    }
    if (hdr.flags&CP_BIN_FLAG_PLAINTEXT) {
        if (!s->room->is_lobby) {
            if (director_strike(s->room,s->member,director_now_us())>=3)
                close_with(s,1008,"plaintext not allowed");
            else
                send_error(s,CP_E_PERM,"plaintext not allowed",0,0);
            return;
        }
    } else {
        uint8_t ad[79];
        uint8_t *msg;
        size_t body_len;
        if (payload_len<24+16+64) {
            if (director_strike(s->room,s->member,director_now_us())>=3)
                close_with(s,1008,"bad frame");
            else
                send_error(s,CP_E_SCHEMA,"frame too short to sign",0,0);
            return;
        }
        body_len=payload_len-64;
        memcpy(ad,"tpc-frame-v1",12);
        memcpy(ad+12,s->room->id,26);
        ad[38]=(uint8_t)((hdr.epoch>>8)&0xff);
        ad[39]=(uint8_t)(hdr.epoch&0xff);
        ad[40]=(uint8_t)((hdr.slot>>8)&0xff);
        ad[41]=(uint8_t)(hdr.slot&0xff);
        ad[42]=hdr.kind;
        ad[43]=(uint8_t)((hdr.seq>>24)&0xff);
        ad[44]=(uint8_t)((hdr.seq>>16)&0xff);
        ad[45]=(uint8_t)((hdr.seq>>8)&0xff);
        ad[46]=(uint8_t)(hdr.seq&0xff);
        memcpy(ad+47,s->member->pk,32);
        msg=malloc(sizeof(ad)+body_len);
        if (!msg) {
            send_error(s,CP_E_INTERNAL,"out of memory",0,0);
            return;
        }
        memcpy(msg,ad,sizeof(ad));
        memcpy(msg+sizeof(ad),payload,body_len);
        if (crypto_sign_verify_detached(payload+body_len,msg,
                sizeof(ad)+body_len,s->member->pk)!=0) {
            free(msg);
            if (director_strike(s->room,s->member,director_now_us())>=3)
                close_with(s,1008,"bad signature");
            else
                send_error(s,CP_E_PERM,"bad signature",0,0);
            return;
        }
        free(msg);
    }
    if (hdr.kind==2) {
        relay_binary(s->room,s,NULL,hdr.kind,hdr.slot,s->member->id,hdr.seq,
            hdr.epoch,hdr.flags,payload,payload_len);
        return;
    }
    if (hdr.kind==CP_BIN_RESYNC_SNAPSHOT) {
        DirectorSlot *state=&s->room->slots[hdr.slot];
        unsigned i;
        state->resync_req_pending=0;
        for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
            DirectorSession *peer=sessions[i];
            if (!peer || peer->room!=s->room || !peer->joined ||
                !peer->member ||
                peer->member->id!=state->resync_req_recipient) continue;
            relay_binary(s->room,s,peer,hdr.kind,hdr.slot,s->member->id,
                hdr.seq,hdr.epoch,hdr.flags,payload,payload_len);
            break;
        }
        return;
    }
    {
        int stored=1;
        int grace=hdr.epoch!=(uint16_t)s->room->key_epoch;
        if (!grace)
            stored=director_store_frame(s->room,hdr.slot,s->member->id,
                hdr.seq,hdr.epoch,hdr.kind,hdr.flags,payload,payload_len,
                hdr.kind==3);
        if (stored<0) {
            send_error(s,CP_E_SIZE,"slot log full",0,0);
            return;
        }
        if (!stored) {
            send_error(s,CP_E_INTERNAL,"store failed",0,0);
            return;
        }
        if (!grace) s->room->dirty=1;
        if (hdr.kind==3 && !grace)
            (void)director_store_finish_snapshot(s->room,hdr.slot,
                s->member->id,s->member->pk,hdr.epoch);
    }
    relay_binary(s->room,s,NULL,hdr.kind,hdr.slot,s->member->id,hdr.seq,
        hdr.epoch,hdr.flags,payload,payload_len);
    snapshot_maybe_request(s->room,hdr.slot,director_now_us());
}
/* --- RX entry --- */
#define DIRECTOR_RX_MAX (1024u*1024u)
#define DIRECTOR_RX_BIN_HEAD 20u
static void rx_discard(DirectorSession *s) {
    free(s->rx);
    s->rx=NULL;
    s->rx_len=0;
    s->rx_cap=0;
    s->rx_oversize=0;
}
void director_session_receive(DirectorSession *s, const uint8_t *data,
    size_t len, int binary, int first, int final,
    const DirectorConfig *config) {
    size_t cap;
    uint64_t now;
    (void)config;
    if (!s || !data || s->close_requested || s->tx_failed) return;
    now=director_now_us();
    s->last_rx_us=now;
    {
        DirectorBucket *bucket=s->member?&s->member->bucket:&s->bucket;
        if (!director_bucket_consume(bucket,binary,now)) {
            send_error(s,CP_E_RATE,"too fast",0,0);
            return;
        }
    }
    if (first) {
        rx_discard(s);
        s->rx_binary=binary;
    } else if (binary!=s->rx_binary) {
        rx_discard(s);
        return;
    }
    if (s->rx_oversize) {
        if (final) rx_discard(s);
        return;
    }
    if (binary && s->rx_len<DIRECTOR_RX_BIN_HEAD) {
        size_t have=s->rx_len+len;
        if (have>DIRECTOR_RX_BIN_HEAD+CP_SNAPSHOT_MAX) {
            s->rx_oversize=1;
            if (final) rx_discard(s);
            else close_with(s,1009,"binary frame too large");
            return;
        }
    }
    cap=s->rx_cap?s->rx_cap:4096;
    while (cap<s->rx_len+len) {
        size_t hard=s->rx_binary?DIRECTOR_RX_BIN_HEAD+CP_SNAPSHOT_MAX:
            DIRECTOR_RX_MAX;
        if (cap>=hard) {
            s->rx_oversize=1;
            close_with(s,1009,"frame too large");
            return;
        }
        cap*=2;
        if (cap>hard) cap=hard;
    }
    if (cap!=s->rx_cap) {
        uint8_t *grown=realloc(s->rx,cap);
        if (!grown) {
            rx_discard(s);
            return;
        }
        s->rx=grown;
        s->rx_cap=cap;
    }
    memcpy(s->rx+s->rx_len,data,len);
    s->rx_len+=len;
    if (!final) return;
    /* Kind 3 and kind 5 snapshots use the 1 MiB snapshot cap; every other
       binary frame stays at the 64 KiB update cap. */
    if (s->rx_binary &&
        s->rx_len>DIRECTOR_RX_BIN_HEAD+CP_BIN_PAYLOAD_MAX) {
        if (s->rx_len<DIRECTOR_RX_BIN_HEAD || (s->rx[1]!=3 &&
                s->rx[1]!=CP_BIN_RESYNC_SNAPSHOT)) {
            rx_discard(s);
            close_with(s,1009,"binary frame too large");
            return;
        }
    }
    if (s->rx_binary) {
        handle_binary(s,s->rx,s->rx_len);
    } else {
        CpMsg msg={0};
        CpError error=cp_parse_control((const char *)s->rx,s->rx_len,&msg);
        if (error!=CP_E_NONE) {
            if (error==CP_E_SIZE) {
                rx_discard(s);
                close_with(s,1009,"control frame too large");
                return;
            }
            if (director_strike(s->room,s->member,
                director_now_us())>=3) {
                rx_discard(s);
                close_with(s,1008,"bad control frame");
                return;
            }
            rx_discard(s);
            send_error(s,error,"control rejected",0,0);
            return;
        }
        dispatch_control(s,&msg,config);
        cp_msg_free(&msg);
        rx_discard(s);
    }
}
/* --- sweep --- */
void director_sweep_rooms(uint64_t now_us);
static int member_has_session(DirectorMember *member) {
    unsigned i;
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++)
        if (sessions[i] && sessions[i]->member==member) return 1;
    return 0;
}
/* Director-sent delay sampling (§8.2 Phase 3): one ping_req per joined
   member every 2 s, measured entirely on the director clock. The pong_req
   handler turns the echo into a min-filtered one-way delay. */
#define DIRECTOR_PING_REQ_INTERVAL_US 2000000u
static void sweep_ping_reqs(uint64_t now_us) {
    unsigned i;
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        DirectorSession *s=sessions[i];
        cJSON *out;
        char *text;
        if (!s || !s->joined || !s->member || !s->room) continue;
        if (now_us<s->member->ping_req_next_us) continue;
        s->member->ping_req_next_us=now_us+DIRECTOR_PING_REQ_INTERVAL_US;
        out=cJSON_CreateObject();
        if (!out) continue;
        cJSON_AddStringToObject(out,"t","ping_req");
        cJSON_AddNumberToObject(out,"d0",(double)now_us);
        text=json_print(out);
        if (!text) continue;
        director_session_send(s,text,strlen(text));
        free(text);
    }
}
void director_session_closed(DirectorSession *session, int keep_member) {
    if (!session) return;
    if (session->room && session->member) {
        DirectorRoom *room=session->room;
        DirectorMember *member=session->member;
        unsigned slot;
        /* Lobby membership is ephemeral by design: re-auth is free
           (open auth, no proof), so a disconnect is a leave. Without
           this the 10-minute resume window would hold the room
           non-empty long past the lobby idle timeout. */
        if (room->is_lobby) keep_member=0;
        for (slot=0;slot<DIRECTOR_SLOTS_MAX;slot++) {
            DirectorSlot *state=&room->slots[slot];
            if (state->resync_req_member==member->id ||
                state->resync_req_recipient==member->id)
                state->resync_req_pending=0;
            if (state->snapshot_req_pending &&
                state->snapshot_req_member==member->id &&
                !memcmp(state->snapshot_req_pk,member->pk,32)) {
                if (member->id>0 && member->id<=DIRECTOR_MEMBERS_MAX)
                    state->snapshot_req_tried|=
                        1u<<(member->id-1);
                state->snapshot_req_pending=0;
                state->snapshot_req_member=0;
                state->snapshot_req_fresh=0;
            }
        }
        session->member=NULL;
        session->room=NULL;
        session->joined=0;
        director_log("leave room=%s member=%u %s members=%u",room->id,
            member->id,keep_member?"retained":"explicit",
            room_members_after(room,!keep_member));
        if (keep_member) {
            send_member_event(room,"member_left",member,NULL);
        } else {
            send_member_event(room,"member_left",member,NULL);
            director_member_remove(room,member);
        }
    }
}
void director_session_sweep(uint64_t now_us, const DirectorConfig *config) {
    unsigned i, slot;
    (void)config;
    for (i=0;i<DIRECTOR_ROOMS_MAX;i++) {
        DirectorRoom *room=director_room_at(i);
        if (!room || !room->used) continue;
        for (slot=0;slot<DIRECTOR_SLOTS_MAX;slot++)
            snapshot_maybe_request(room,slot,now_us);
    }
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        DirectorSession *s=sessions[i];
        if (!s) continue;
        if (s->phase==0 &&
            now_us-s->connected_us>DIRECTOR_HELLO_TIMEOUT_US)
            close_with(s,1008,"hello timeout");
        if (s->room && s->room->has_next && now_us>=s->room->next_us) {
            s->room->epoch_num=s->room->next_num;
            s->room->epoch_den=s->room->next_den;
            s->room->epoch_us=s->room->next_us;
            s->room->epoch_cps=s->room->next_cps;
            s->room->clock_seq++;
            s->room->has_next=0;
            s->room->dirty=1;
            director_log("tempo room=%s cps=%.6f clock_seq=%llu",
                s->room->id,s->room->epoch_cps,
                (unsigned long long)s->room->clock_seq);
            broadcast_clock(s->room);
        }
    }
    sweep_ping_reqs(now_us);
    director_sweep_rooms(now_us);
}
void director_sweep_rooms(uint64_t now_us) {
    unsigned r, i;
    for (r=0;r<DIRECTOR_ROOMS_MAX;r++) {
        DirectorRoom *room=director_room_at(r);
        if (!room || !room->used) continue;
        for (i=0;i<DIRECTOR_MEMBERS_MAX;i++) {
            DirectorMember *member=&room->members[i];
            if (!member->used) continue;
            if (member->resume.present &&
                now_us-member->resume.issued_us>
                (uint64_t)DIRECTOR_RESUME_SECS*1000000u)
                member->resume.present=0;
            if (!member_has_session(member) &&
                now_us-member->last_seen_us>
                (uint64_t)DIRECTOR_RESUME_SECS*1000000u) {
                director_log("leave room=%s member=%u timeout members=%u",
                    room->id,member->id,room_members_after(room,1));
                send_member_event(room,"member_left",member,NULL);
                director_member_remove(room,member);
                room->dirty=1;
            }
        }
        if (room->is_lobby) {
            /* Public lobbies are never reclaimed: once the last member
               has left and the room idles past the lobby timeout, the
               room resets to a fresh empty lobby under the same id, so
               it stays joinable at all times. */
            if (director_lobby_idle_due(room,now_us,
                director_lobby_idle_us())) {
                unsigned s;
                for (s=0;s<DIRECTOR_SESSIONS_MAX;s++) {
                    DirectorSession *st=sessions[s];
                    if (st && st->room==room) {
                        st->room=NULL;
                        st->member=NULL;
                        close_with(st,1000,"lobby reset");
                    }
                }
                director_room_reset_lobby(room,now_us);
            }
            continue;
        }
        /* Reclaim memberless rooms (anonymous squats):
           section 18.4 deletes unused rooms, so the table cannot fill. */
        if (director_room_expired(room,now_us)) {
            unsigned s;
            char id[27];
            memcpy(id,room->id,sizeof(id));
            for (s=0;s<DIRECTOR_SESSIONS_MAX;s++) {
                DirectorSession *st=sessions[s];
                if (st && st->room==room) {
                    st->room=NULL;
                    st->member=NULL;
                    close_with(st,1000,"room expired");
                }
            }
            director_room_destroy(room);
            director_store_drop(id);
        }
    }
}
