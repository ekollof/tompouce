/* Client-side Flok bridge (docs/multiplayer.md §16.2). The protocol core
   (Yjs doc, sync framing, pubsub JSON) lives in the embedded Collab realm;
   this module owns the two WebSocket transports, the slot assignment and
   the host callbacks. No director and no Tompouce room key are involved:
   Flok has no auth or E2E, so every bridged document is untrusted. */
#include "collab_flok.h"
#include "collab.h"
#include "collab_doc.h"
#include "collab_transport.h"
#include "common.h"
#include <cjson/cJSON.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CF_URL_MAX 512
#define CF_SESSION_MAX 128
#define CF_TOPIC_MAX 256
#define CF_TEXT_MAX (256u*1024u)
#define CF_JSON_MAX (300u*1024u)
#define CF_PUMP_MAX 64

typedef struct {
    int used;
    int slot;
    char doc_id[COLLAB_FLOK_DOC_MAX+1];
    uint64_t hash;
    size_t len;
} CFDoc;

static CollabTransport *cf_doc;
static CollabTransport *cf_pub;
static char cf_session[CF_SESSION_MAX+1];
static char cf_topic[CF_TOPIC_MAX+1];
static char cf_user[65]="tompouce";
static int cf_connected;
static CFDoc cf_docs[COLLAB_FLOK_SLOTS];
static CollabFlokSlotFn cf_slot_fn;
static CollabFlokEvalFn cf_eval_fn;
static void *cf_cb_user;

static void cf_fail(char *err, size_t errlen, const char *what) {
    if (err && errlen) snprintf(err,errlen,"%s",what);
}
static int cf_session_ok(const char *name) {
    size_t n, i;
    if (!name || !name[0]) return 0;
    n=strnlen(name,CF_SESSION_MAX+1);
    if (n>CF_SESSION_MAX || !isalnum((unsigned char)name[0])) return 0;
    for (i=1;i<n;i++) {
        unsigned char c=(unsigned char)name[i];
        if (!(isalnum(c) || c=='.' || c=='_' || c=='-')) return 0;
    }
    return 1;
}
static int cf_doc_ok(const char *name) {
    size_t n, i;
    if (!name || !name[0]) return 0;
    n=strnlen(name,COLLAB_FLOK_DOC_MAX+1);
    if (n>COLLAB_FLOK_DOC_MAX || !isalnum((unsigned char)name[0])) return 0;
    for (i=1;i<n;i++) {
        unsigned char c=(unsigned char)name[i];
        if (!(isalnum(c) || c=='.' || c=='_' || c=='-' || c==':'))
            return 0;
    }
    return 1;
}
static int cf_user_ok(const char *user) {
    size_t i, n;
    if (!user) return 0;
    n=strlen(user);
    if (!n || n>64) return 0;
    for (i=0;i<n;i++) {
        unsigned char c=(unsigned char)user[i];
        if (c<0x20 || c==0x7f) return 0;
    }
    return 1;
}
static uint64_t cf_hash(const char *text, size_t len) {
    uint64_t h=1469598103934665603ull;
    size_t i;
    for (i=0;i<len;i++) {
        h^=(unsigned char)text[i];
        h*=1099511628211ull;
    }
    return h;
}
/* Flok's base URL is a plain origin; the bridge appends /doc/<session> and
   /pubsub. http(s) is accepted for convenience and mapped to ws(s). */
static int cf_base_url(const char *in, char *out, size_t cap, char *err,
    size_t errlen) {
    const char *rest;
    const char *prefix;
    size_t n;
    if (!in || !in[0]) {
        cf_fail(err,errlen,"flok: empty server url");
        return 0;
    }
    if (!strncmp(in,"https://",8)) {
        rest=in+8;
        prefix="wss://";
    } else if (!strncmp(in,"http://",7)) {
        rest=in+7;
        prefix="ws://";
    } else if (!strncmp(in,"wss://",6)) {
        rest=in+6;
        prefix="wss://";
    } else if (!strncmp(in,"ws://",5)) {
        rest=in+5;
        prefix="ws://";
    } else {
        cf_fail(err,errlen,"flok: server url needs ws(s):// or http(s)://");
        return 0;
    }
    n=strlen(rest);
    if (strchr(rest,'@')) {
        cf_fail(err,errlen,"flok: server url cannot contain credentials");
        return 0;
    }
    if (!n || strchr(rest,'/') || strchr(rest,'?') || strchr(rest,'#')) {
        cf_fail(err,errlen,"flok: server url must not contain a path");
        return 0;
    }
    if (strlen(prefix)+n>=cap) {
        cf_fail(err,errlen,"flok: server url too long");
        return 0;
    }
    snprintf(out,cap,"%s%s",prefix,rest);
    return 1;
}
static CFDoc *cf_find_doc(const char *doc_id) {
    int i;
    if (!doc_id) return NULL;
    for (i=0;i<COLLAB_FLOK_SLOTS;i++)
        if (cf_docs[i].used && !strcmp(cf_docs[i].doc_id,doc_id))
            return &cf_docs[i];
    return NULL;
}
static CFDoc *cf_doc_for_slot(int slot) {
    if (slot<1 || slot>COLLAB_FLOK_SLOTS) return NULL;
    return cf_docs[slot-1].used ? &cf_docs[slot-1] : NULL;
}
static void cf_notify_slot(CFDoc *doc, const char *text, size_t len) {
    if (cf_slot_fn)
        cf_slot_fn(doc ? doc->slot : 0,doc ? doc->doc_id : NULL,text,len,
            cf_cb_user);
}
static void cf_remove_doc(CFDoc *doc) {
    if (!doc || !doc->used) return;
    cf_notify_slot(doc,NULL,0);
    memset(doc,0,sizeof(*doc));
}
/* Reconcile the Flok targets map with the local slot table. Only docs whose
   target is "strudel" are mapped; new docs take the lowest free slot. The
   callback fires only when the text changes (or a doc appears/goes away). */
static int cf_refresh_docs(char *err, size_t errlen) {
    char *json=NULL;
    cJSON *root, *item;
    int seen[COLLAB_FLOK_SLOTS]={0};
    int i;
    if (!cd_flok_targets_json(cf_session,&json,err,errlen)) return 0;
    root=cJSON_Parse(json);
    free(json);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        cf_fail(err,errlen,"flok: bad targets object");
        return 0;
    }
    cJSON_ArrayForEach(item,root) {
        const char *doc_id=item->string;
        int slot=-1;
        CFDoc *doc=NULL;
        char *text=NULL;
        size_t len=0;
        if (!cJSON_IsString(item) || !doc_id ||
            strcmp(item->valuestring,"strudel") || !cf_doc_ok(doc_id))
            continue;
        doc=cf_find_doc(doc_id);
        if (!doc) {
            for (i=0;i<COLLAB_FLOK_SLOTS;i++)
                if (!cf_docs[i].used) {
                    slot=i+1;
                    break;
                }
            if (slot<0) continue; /* bridge slot limit */
            doc=&cf_docs[slot-1];
            memset(doc,0,sizeof(*doc));
            doc->used=1;
            doc->slot=slot;
            snprintf(doc->doc_id,sizeof(doc->doc_id),"%s",doc_id);
            doc->hash=0;
            doc->len=0;
        }
        seen[doc->slot-1]=1;
        if (!cd_flok_text(cf_session,doc_id,&text,err,errlen)) {
            len=0;
            text=NULL;
        } else {
            len=strlen(text);
            if (len>CF_TEXT_MAX) {
                free(text);
                text=NULL;
                len=0;
                log_console("Jam: flok: %s exceeds the text limit",doc_id);
            }
        }
        if (text) {
            uint64_t hash=cf_hash(text,len);
            if (!doc->len || doc->hash!=hash || doc->len!=len) {
                doc->hash=hash;
                doc->len=len;
                cf_notify_slot(doc,text,len);
            }
            free(text);
        }
    }
    cJSON_Delete(root);
    for (i=0;i<COLLAB_FLOK_SLOTS;i++)
        if (cf_docs[i].used && !seen[i]) cf_remove_doc(&cf_docs[i]);
    return 1;
}
static int cf_send_subscribe(char *err, size_t errlen) {
    cJSON *root=cJSON_CreateObject();
    cJSON *payload=NULL;
    char *text=NULL;
    int ok=0;
    if (!root) goto done;
    payload=cJSON_CreateObject();
    if (!payload || !cJSON_AddStringToObject(root,"type","subscribe") ||
        !cJSON_AddItemToObject(root,"payload",payload))
        goto done;
    payload=NULL;
    if (!cJSON_AddStringToObject(
            cJSON_GetObjectItemCaseSensitive(root,"payload"),
            "topic",cf_topic)) goto done;
    text=cJSON_PrintUnformatted(root);
    if (text) ok=ctr_send_text(cf_pub,text,strlen(text));
done:
    if (payload) cJSON_Delete(payload);
    cJSON_Delete(root);
    cJSON_free(text);
    if (!ok) cf_fail(err,errlen,"flok: subscribe send failed");
    return ok;
}
/* Validate one server publish and dispatch a mapped strudel eval. */
static int cf_handle_pubsub(const uint8_t *data, size_t len, char *err,
    size_t errlen) {
    cJSON *root=NULL, *payload, *message;
    const char *type, *topic, *doc_id, *body, *user, *mode;
    const cJSON *from, *to;
    int slot, from_i=0, to_i=0;
    if (!data || !len || len>CF_JSON_MAX) return 1;
    root=cJSON_ParseWithLength((const char *)data,len);
    if (!root) return 1;
    type=cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root,"type"));
    if (!type || strcmp(type,"publish")) goto done;
    payload=cJSON_GetObjectItemCaseSensitive(root,"payload");
    if (!cJSON_IsObject(payload)) goto done;
    topic=cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(payload,"topic"));
    if (!topic || strcmp(topic,cf_topic)) goto done;
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(payload,"fromMe")))
        goto done;
    message=cJSON_GetObjectItemCaseSensitive(payload,"message");
    if (!cJSON_IsObject(message)) goto done;
    doc_id=cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(message,"docId"));
    body=cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(message,"body"));
    user=cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(message,"user"));
    mode=cJSON_GetStringValue(
        cJSON_GetObjectItemCaseSensitive(message,"mode"));
    from=cJSON_GetObjectItemCaseSensitive(message,"from");
    to=cJSON_GetObjectItemCaseSensitive(message,"to");
    slot=doc_id?collab_flok_slot_for_doc(doc_id):0;
    if (slot<1 || !body || strlen(body)>CF_TEXT_MAX ||
        !cf_user_ok(user) || !mode ||
        (strcmp(mode,"default") && strcmp(mode,"web") &&
            strcmp(mode,"webLocal")))
        goto done;
    if (!cJSON_IsNull(from) && (!cJSON_IsNumber(from) ||
            from->valuedouble<0 || from->valuedouble>2147483647.0 ||
            from->valuedouble!=(double)(int)from->valuedouble))
        goto done;
    if (!cJSON_IsNull(to) && (!cJSON_IsNumber(to) ||
            to->valuedouble<0 || to->valuedouble>2147483647.0 ||
            to->valuedouble!=(double)(int)to->valuedouble))
        goto done;
    if (cJSON_IsNumber(from)) from_i=from->valueint;
    if (cJSON_IsNumber(to)) to_i=to->valueint;
    if (cf_eval_fn)
        cf_eval_fn(slot,doc_id,body,strlen(body),from_i,to_i,cf_cb_user);
done:
    cJSON_Delete(root);
    (void)err; (void)errlen;
    return 1;
}
int collab_flok_connect(const char *server_url, const char *session,
    char *err, size_t errlen) {
    char base[CF_URL_MAX], doc_url[CF_URL_MAX+CF_SESSION_MAX+32];
    char pub_url[CF_URL_MAX+32];
    uint8_t *step=NULL;
    size_t step_len=0;
    if (err && errlen) err[0]=0;
    if (!cf_session_ok(session)) {
        cf_fail(err,errlen,"flok: invalid session name");
        return 0;
    }
    if (!cf_base_url(server_url,base,sizeof(base),err,errlen)) return 0;
    if (snprintf(doc_url,sizeof(doc_url),"%s/doc/%s",base,session)>=
            (int)sizeof(doc_url) ||
        snprintf(pub_url,sizeof(pub_url),"%s/pubsub",base)>=
            (int)sizeof(pub_url)) {
        cf_fail(err,errlen,"flok: server url too long");
        return 0;
    }
    collab_flok_disconnect();
    if (!cd_open(err,errlen)) return 0;
    if (!cd_flok_open(session,err,errlen)) return 0;
    snprintf(cf_session,sizeof(cf_session),"%s",session);
    if (snprintf(cf_topic,sizeof(cf_topic),
            "session:%s:target:strudel:eval",session)>=
            (int)sizeof(cf_topic)) {
        cf_fail(err,errlen,"flok: topic too long");
        collab_flok_disconnect();
        return 0;
    }
    cf_doc=ctr_open(doc_url,NULL,err,errlen);
    if (!cf_doc) {
        collab_flok_disconnect();
        return 0;
    }
    cf_pub=ctr_open(pub_url,NULL,err,errlen);
    if (!cf_pub) {
        collab_flok_disconnect();
        return 0;
    }
    if (!cd_flok_sync_step1(session,&step,&step_len,err,errlen) ||
        !step || !step_len) {
        free(step);
        collab_flok_disconnect();
        return 0;
    }
    if (!ctr_send_binary(cf_doc,step,step_len)) {
        free(step);
        cf_fail(err,errlen,"flok: sync step send failed");
        collab_flok_disconnect();
        return 0;
    }
    free(step);
    if (!cf_send_subscribe(err,errlen)) {
        collab_flok_disconnect();
        return 0;
    }
    cf_connected=1;
    return 1;
}
void collab_flok_disconnect(void) {
    if (cf_doc) ctr_close(cf_doc);
    if (cf_pub) ctr_close(cf_pub);
    cf_doc=NULL;
    cf_pub=NULL;
    if (cf_session[0]) cd_flok_drop(cf_session);
    cf_session[0]=0;
    cf_topic[0]=0;
    cf_connected=0;
    memset(cf_docs,0,sizeof(cf_docs));
}
int collab_flok_connected(void) {
    return cf_connected && cf_doc && cf_pub;
}
int collab_flok_poll(int timeout_ms, char *err, size_t errlen) {
    int count=0, i;
    if (err && errlen) err[0]=0;
    if (!collab_flok_connected()) return 0;
    for (i=0;i<CF_PUMP_MAX;i++) {
        int binary=0;
        uint8_t *data=NULL;
        size_t len=0;
        int rc=ctr_recv(cf_doc,&binary,&data,&len,
            i==0 && timeout_ms>0 ? timeout_ms : 0);
        if (rc<0) {
            free(data);
            cf_fail(err,errlen,"flok: /doc disconnected");
            return -1;
        }
        if (rc==0) break;
        count++;
        if (binary && data && len) {
            uint8_t *reply=NULL;
            size_t reply_len=0;
            if (!cd_flok_read_sync(cf_session,data,len,&reply,&reply_len,
                    err,errlen)) {
                free(data);
                free(reply);
                return -1;
            }
            free(data);
            if (reply && reply_len &&
                !ctr_send_binary(cf_doc,reply,reply_len)) {
                free(reply);
                cf_fail(err,errlen,"flok: sync reply send failed");
                return -1;
            }
            free(reply);
            if (!cf_refresh_docs(err,errlen)) return -1;
        } else free(data);
    }
    for (i=0;i<CF_PUMP_MAX;i++) {
        int binary=0;
        uint8_t *data=NULL;
        size_t len=0;
        int rc=ctr_recv(cf_pub,&binary,&data,&len,0);
        if (rc<0) {
            free(data);
            cf_fail(err,errlen,"flok: /pubsub disconnected");
            return -1;
        }
        if (rc==0) break;
        count++;
        if (!binary) (void)cf_handle_pubsub(data,len,err,errlen);
        free(data);
    }
    return count;
}
void collab_flok_set_callbacks(CollabFlokSlotFn slot_fn,
    CollabFlokEvalFn eval_fn, void *user) {
    cf_slot_fn=slot_fn;
    cf_eval_fn=eval_fn;
    cf_cb_user=user;
}
int collab_flok_set_user(const char *user) {
    if (!cf_user_ok(user)) return 0;
    snprintf(cf_user,sizeof(cf_user),"%s",user);
    return 1;
}
int collab_flok_docs(CollabFlokDoc *out, int cap) {
    int i, n=0;
    if (!out || cap<=0) return 0;
    for (i=0;i<COLLAB_FLOK_SLOTS && n<cap;i++) {
        if (!cf_docs[i].used) continue;
        out[n].slot=cf_docs[i].slot;
        snprintf(out[n].doc_id,sizeof(out[n].doc_id),"%s",
            cf_docs[i].doc_id);
        snprintf(out[n].target,sizeof(out[n].target),"%s","strudel");
        n++;
    }
    return n;
}
int collab_flok_slot_for_doc(const char *doc_id) {
    CFDoc *doc=cf_find_doc(doc_id);
    return doc ? doc->slot : 0;
}
int collab_flok_doc_for_slot(int slot, char *out, size_t cap) {
    CFDoc *doc=cf_doc_for_slot(slot);
    if (!doc || !out || !cap) return 0;
    snprintf(out,cap,"%s",doc->doc_id);
    return 1;
}
int collab_flok_text_for_slot(int slot, char **out, size_t *len_out,
    char *err, size_t errlen) {
    CFDoc *doc=cf_doc_for_slot(slot);
    if (out) *out=NULL;
    if (len_out) *len_out=0;
    if (!doc) {
        cf_fail(err,errlen,"flok: slot is not mapped");
        return 0;
    }
    if (!cd_flok_text(cf_session,doc->doc_id,out,err,errlen)) return 0;
    if (len_out && *out) *len_out=strlen(*out);
    return 1;
}
static int cf_send_update(const uint8_t *update, size_t len, char *err,
    size_t errlen) {
    uint8_t *frame=NULL;
    size_t n=0, need=len+16;
    if (!update || !len) return 0;
    frame=malloc(need);
    if (!frame) {
        cf_fail(err,errlen,"flok: oom");
        return 0;
    }
    frame[n++]=0; /* messageSync */
    frame[n++]=2; /* sync update */
    {
        size_t v=len;
        do {
            uint8_t byte=(uint8_t)(v&0x7f);
            v>>=7;
            if (v) byte|=0x80;
            frame[n++]=byte;
        } while (v);
    }
    memcpy(frame+n,update,len);
    n+=len;
    if (!ctr_send_binary(cf_doc,frame,n)) {
        free(frame);
        cf_fail(err,errlen,"flok: update send failed");
        return 0;
    }
    free(frame);
    return 1;
}
int collab_flok_apply_local(int slot, size_t a_byte, size_t b_byte,
    const char *text_utf8, char *err, size_t errlen) {
    CFDoc *doc=cf_doc_for_slot(slot);
    uint8_t *update=NULL;
    size_t len=0;
    int ok;
    if (!doc) {
        cf_fail(err,errlen,"flok: slot is not mapped");
        return 0;
    }
    if (!cd_flok_apply_local(cf_session,doc->doc_id,a_byte,b_byte,
            text_utf8,&update,&len,err,errlen))
        return 0;
    ok=cf_send_update(update,len,err,errlen);
    free(update);
    return ok;
}
static unsigned cf_engine_seq;
int collab_flok_engine_apply(char *err, size_t errlen) {
    CollabFlokDoc docs[COLLAB_FLOK_SLOTS];
    int n, i;
    if (collab_joined()) {
        cf_fail(err,errlen,"flok: leave the Tompouce room first");
        return 0;
    }
    n=collab_flok_docs(docs,COLLAB_FLOK_SLOTS);
    collab_room_reset();
    if (n<=0) {
        if (!collab_room_set_slot(1,"silence",7,1)) {
            cf_fail(err,errlen,"flok: cannot stage silence");
            return 0;
        }
    } else {
        for (i=0;i<n;i++) {
            char *text=NULL;
            size_t len=0;
            if (!collab_flok_text_for_slot(docs[i].slot,&text,&len,err,
                    errlen))
                return 0;
            if (!collab_room_set_slot(docs[i].slot,text,len,1)) {
                free(text);
                cf_fail(err,errlen,"flok: cannot set slot");
                return 0;
            }
            free(text);
        }
    }
    if (!collab_room_apply(0,++cf_engine_seq,err,errlen)) return 0;
    return 1;
}
int collab_flok_publish_eval(int slot, const char *body, int from, int to,
    char *err, size_t errlen) {
    CFDoc *doc=cf_doc_for_slot(slot);
    cJSON *root=NULL, *payload=NULL, *msg=NULL;
    char *text=NULL;
    int ok=0;
    if (!doc) {
        cf_fail(err,errlen,"flok: slot is not mapped");
        return 0;
    }
    if (!body || strlen(body)>CF_TEXT_MAX || from<0 || to<0) {
        cf_fail(err,errlen,"flok: invalid eval");
        return 0;
    }
    root=cJSON_CreateObject();
    if (!root) goto done;
    payload=cJSON_CreateObject();
    msg=cJSON_CreateObject();
    if (!payload || !msg || !cJSON_AddStringToObject(root,"type","publish") ||
        !cJSON_AddItemToObject(root,"payload",payload))
        goto done;
    if (!cJSON_AddStringToObject(payload,"topic",cf_topic) ||
        !cJSON_AddItemToObject(payload,"msg",msg))
        goto done;
    if (!cJSON_AddStringToObject(msg,"docId",doc->doc_id) ||
        !cJSON_AddStringToObject(msg,"body",body) ||
        !cJSON_AddStringToObject(msg,"user",cf_user) ||
        !cJSON_AddStringToObject(msg,"mode","web") ||
        !cJSON_AddNumberToObject(msg,"from",from) ||
        !cJSON_AddNumberToObject(msg,"to",to))
        goto done;
    text=cJSON_PrintUnformatted(root);
    if (text) ok=ctr_send_text(cf_pub,text,strlen(text));
done:
    cJSON_free(text);
    cJSON_Delete(root);
    if (!ok) cf_fail(err,errlen,"flok: eval publish failed");
    return ok;
}
