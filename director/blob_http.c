/* HTTP blob endpoint (§11.2, D6): PUT/GET /v1/blob/<id>?room=<room>.
   Bearer auth is the member resume token, checked read-only so WS resume
   keeps working. Disabled store, unknown rooms and missing blobs all read
   as 404; bad credentials read 401; over-cap uploads read 413. Nothing
   about ids, rooms or bytes is ever logged. Single-threaded: the lws
   loop owns the pending-upload table. */
#include "blob_http.h"
#include "blob_store.h"
#include "collab_proto.h"
#include "room.h"
#include <cjson/cJSON.h>
#include <sodium.h>
#include <stdlib.h>
#include <string.h>
/* PUT bodies stream in; 2 MiB plus one probe byte detects overflow. */
#define BLOB_HTTP_PUT_MAX (DIRECTOR_BLOB_FILE_MAX+1u)
#define BLOB_HTTP_PENDING_MAX 8
#define BLOB_HTTP_BUF (4u*1024u)
typedef struct {
    int used;
    struct lws *wsi;
    char room[27];
    char id[DIRECTOR_BLOB_ID_MAX];
    /* Uploader identity, re-verified at completion: a kick or room
       teardown mid-upload must not store. */
    uint8_t pk[32];
    uint8_t *data;
    size_t len;
    int overflow;
} BlobPut;
static BlobPut blob_puts[BLOB_HTTP_PENDING_MAX];
static void put_drop(BlobPut *p) {
    free(p->data);
    memset(p,0,sizeof(*p));
}
static void put_drop_wsi(struct lws *wsi) {
    int i;
    for (i=0;i<BLOB_HTTP_PENDING_MAX;i++)
        if (blob_puts[i].used && blob_puts[i].wsi==wsi)
            put_drop(&blob_puts[i]);
}
static int send_status(struct lws *wsi, int code) {
    /* Error responses close: curl reopens per request, and nothing here
       benefits from keep-alive. */
    lws_return_http_status(wsi,(unsigned int)code,NULL);
    return -1;
}
/* Bearer member for this request: room from ?room=, token from the
   Authorization header. Returns the member (read-only) or NULL. */
static DirectorMember *blob_auth(struct lws *wsi, const char *room_id) {
    DirectorRoom *room;
    char auth[128];
    uint8_t token[32];
    size_t outlen=0;
    unsigned i;
    uint64_t now;
    if (!room_id || lws_hdr_copy(wsi,auth,sizeof(auth),
            WSI_TOKEN_HTTP_AUTHORIZATION)<=0)
        return NULL;
    if (strncmp(auth,"Bearer ",7)!=0) return NULL;
    if (!cp_b64_decode(auth+7,token,sizeof(token),&outlen) ||
        outlen!=sizeof(token))
        return NULL;
    room=director_room_find(room_id);
    if (!room) return NULL;
    now=director_now_us();
    for (i=0;i<DIRECTOR_MEMBERS_MAX;i++) {
        DirectorMember *m=&room->members[i];
        if (director_member_check_resume(m,token,now)) return m;
    }
    sodium_memzero(token,sizeof(token));
    return NULL;
}
/* Path id out of "/v1/blob/<id>[?...]". Returns 1 with the id. */
static int blob_path_id(const char *uri, char *id, size_t cap) {
    static const char prefix[]="/v1/blob/";
    const char *p, *end;
    size_t n;
    if (!uri || strncmp(uri,prefix,sizeof(prefix)-1)!=0) return 0;
    p=uri+sizeof(prefix)-1;
    if (!*p) return 0;
    end=strchr(p,'?');
    n=end?(size_t)(end-p):strlen(p);
    if (!n || n>=cap || n>=DIRECTOR_BLOB_ID_MAX) return 0;
    memcpy(id,p,n);
    id[n]=0;
    return director_blob_id_ok(id);
}
static int is_blob_path(struct lws *wsi, int *put) {
    /* Method from which URI token is populated. */
    if (lws_hdr_total_length(wsi,WSI_TOKEN_GET_URI)>0) {
        *put=0;
        return 1;
    }
    if (lws_hdr_total_length(wsi,WSI_TOKEN_PUT_URI)>0) {
        *put=1;
        return 1;
    }
    return 0;
}
static int blob_uri(struct lws *wsi, int put, char *out, size_t cap) {
    char buf[1024];
    const char *prefix="/v1/blob/";
    size_t n=strlen(prefix);
    if (lws_hdr_copy(wsi,buf,sizeof(buf),put?WSI_TOKEN_PUT_URI:
            WSI_TOKEN_GET_URI)<=0)
        return 0;
    if (strncmp(buf,prefix,n)!=0) return 0;
    if (strlen(buf)+1>cap) return 0;
    memcpy(out,buf,strlen(buf)+1);
    return 1;
}
static int send_bytes(struct lws *wsi, const uint8_t *data, size_t len) {
    uint8_t buf[LWS_PRE+BLOB_HTTP_BUF];
    uint8_t *p=buf+LWS_PRE, *end=buf+sizeof(buf);
    size_t sent=0;
    if (lws_add_http_header_status(wsi,HTTP_STATUS_OK,&p,end) ||
        lws_add_http_header_content_length(wsi,(lws_filepos_t)len,&p,
            end) ||
        lws_add_http_header_by_name(wsi,
            (const unsigned char *)"content-type:",
            (const unsigned char *)"application/octet-stream",24,&p,
            end) ||
        lws_finalize_http_header(wsi,&p,end))
        return -1;
    if (lws_write(wsi,buf+LWS_PRE,(size_t)(p-(buf+LWS_PRE)),
            LWS_WRITE_HTTP_HEADERS)!=(int)(p-(buf+LWS_PRE)))
        return -1;
    while (sent<len) {
        size_t chunk=len-sent, w;
        int flags;
        if (chunk>BLOB_HTTP_BUF) chunk=BLOB_HTTP_BUF;
        flags=(sent+chunk==len)?LWS_WRITE_HTTP_FINAL:LWS_WRITE_HTTP;
        w=(size_t)lws_write(wsi,(unsigned char *)data+sent,chunk,flags);
        if (!w) return -1;
        sent+=w;
    }
    return lws_http_transaction_completed(wsi);
}
static int handle_get(struct lws *wsi) {
    char uri[1024], id[DIRECTOR_BLOB_ID_MAX], room[64];
    DirectorMember *m;
    uint8_t *data=NULL;
    size_t len=0;
    int ok;
    if (!director_blob_store_enabled())
        return send_status(wsi,HTTP_STATUS_NOT_FOUND);
    if (!blob_uri(wsi,0,uri,sizeof(uri)) ||
        !blob_path_id(uri,id,sizeof(id)))
        return send_status(wsi,HTTP_STATUS_BAD_REQUEST);
    if (lws_get_urlarg_by_name_safe(wsi,"room",room,sizeof(room))<=0)
        return send_status(wsi,HTTP_STATUS_BAD_REQUEST);
    m=blob_auth(wsi,room);
    if (!m) return send_status(wsi,HTTP_STATUS_UNAUTHORIZED);
    ok=director_blob_get(room,id,&data,&len);
    if (!ok) {
        free(data);
        return send_status(wsi,HTTP_STATUS_NOT_FOUND);
    }
    ok=send_bytes(wsi,data,len);
    free(data);
    return ok?-1:0;
}
static int handle_put(struct lws *wsi) {
    char uri[1024], id[DIRECTOR_BLOB_ID_MAX], room[64];
    DirectorMember *m;
    int i, at=-1;
    if (!director_blob_store_enabled())
        return send_status(wsi,HTTP_STATUS_NOT_FOUND);
    if (!blob_uri(wsi,1,uri,sizeof(uri)) ||
        !blob_path_id(uri,id,sizeof(id)))
        return send_status(wsi,HTTP_STATUS_BAD_REQUEST);
    if (lws_get_urlarg_by_name_safe(wsi,"room",room,sizeof(room))<=0)
        return send_status(wsi,HTTP_STATUS_BAD_REQUEST);
    m=blob_auth(wsi,room);
    if (!m) return send_status(wsi,HTTP_STATUS_UNAUTHORIZED);
    if (m->is_listener) return send_status(wsi,HTTP_STATUS_FORBIDDEN);
    {
        /* hdr_total_length reports the value's string length ("64"→2),
           not the number: copy the value and parse it. */
        char clen[32], *end=NULL;
        unsigned long long want=0;
        if (lws_hdr_copy(wsi,clen,sizeof(clen),
                WSI_TOKEN_HTTP_CONTENT_LENGTH)<=0)
            return send_status(wsi,HTTP_STATUS_LENGTH_REQUIRED);
        want=strtoull(clen,&end,10);
        if (!clen[0] || (end && *end))
            return send_status(wsi,HTTP_STATUS_BAD_REQUEST);
        if (!want) return send_status(wsi,HTTP_STATUS_LENGTH_REQUIRED);
        if (want>DIRECTOR_BLOB_FILE_MAX)
            return send_status(wsi,HTTP_STATUS_REQ_ENTITY_TOO_LARGE);
    }
    for (i=0;i<BLOB_HTTP_PENDING_MAX;i++)
        if (!blob_puts[i].used && at<0) at=i;
    if (at<0) return send_status(wsi,HTTP_STATUS_SERVICE_UNAVAILABLE);
    memset(&blob_puts[at],0,sizeof(blob_puts[at]));
    blob_puts[at].used=1;
    blob_puts[at].wsi=wsi;
    memcpy(blob_puts[at].room,room,strlen(room)+1);
    memcpy(blob_puts[at].id,id,strlen(id)+1);
    memcpy(blob_puts[at].pk,m->pk,sizeof(blob_puts[at].pk));
    /* Headers accepted; the body streams through HTTP_BODY. */
    return 0;
}
int director_blob_http(struct lws *wsi, enum lws_callback_reasons reason,
    void *in, size_t len) {
    int i;
    (void)len;
    switch (reason) {
    case LWS_CALLBACK_HTTP: {
        int put=0;
        char uri[1024];
        /* Plain HTTP only; the WS upgrade never arrives here. Unknown
           paths get an explicit 404 (lws has no mount and its default
           is an empty reply). A future static-asset mount (§6.4)
           intercepts before this. */
        if (!is_blob_path(wsi,&put)) return 0;
        if (!blob_uri(wsi,put,uri,sizeof(uri)))
            return send_status(wsi,HTTP_STATUS_REQ_URI_TOO_LONG);
        if (strncmp(uri,"/v1/blob/",strlen("/v1/blob/"))!=0)
            return send_status(wsi,HTTP_STATUS_NOT_FOUND);
        if (put) {
            return handle_put(wsi);
        }
        return handle_get(wsi);
    }
    case LWS_CALLBACK_HTTP_BODY: {
        BlobPut *p=NULL;
        for (i=0;i<BLOB_HTTP_PENDING_MAX;i++)
            if (blob_puts[i].used && blob_puts[i].wsi==wsi) {
                p=&blob_puts[i];
                break;
            }
        if (!p) return -1;
        if (!in || !len) return 0;
        if (p->overflow || p->len+(size_t)len>BLOB_HTTP_PUT_MAX) {
            put_drop(p);
            return send_status(wsi,HTTP_STATUS_REQ_ENTITY_TOO_LARGE);
        }
        {
            uint8_t *grown=realloc(p->data,p->len+(size_t)len);
            if (!grown) {
                put_drop(p);
                return send_status(wsi,HTTP_STATUS_INTERNAL_SERVER_ERROR);
            }
            p->data=grown;
            memcpy(p->data+p->len,in,(size_t)len);
            p->len+=(size_t)len;
        }
        return 0;
    }
    case LWS_CALLBACK_HTTP_BODY_COMPLETION: {
        BlobPut *p=NULL;
        DirectorRoom *room;
        DirectorMember *m;
        int stored;
        for (i=0;i<BLOB_HTTP_PENDING_MAX;i++)
            if (blob_puts[i].used && blob_puts[i].wsi==wsi) {
                p=&blob_puts[i];
                break;
            }
        if (!p) return -1;
        if (p->len>DIRECTOR_BLOB_FILE_MAX) {
            put_drop(p);
            return send_status(wsi,HTTP_STATUS_REQ_ENTITY_TOO_LARGE);
        }
        /* Re-verify: a kick or room teardown mid-upload must not store. */
        room=director_room_find(p->room);
        m=room?director_member_by_pk(room,p->pk):NULL;
        if (!m || m->is_listener) {
            put_drop(p);
            return send_status(wsi,HTTP_STATUS_FORBIDDEN);
        }
        stored=director_blob_put(p->room,p->id,p->data,p->len);
        put_drop(p);
        if (!stored)
            return send_status(wsi,HTTP_STATUS_REQ_ENTITY_TOO_LARGE);
        lws_return_http_status(wsi,HTTP_STATUS_OK,NULL);
        return -1;
    }
    case LWS_CALLBACK_HTTP_DROP_PROTOCOL:
    case LWS_CALLBACK_CLOSED:
        put_drop_wsi(wsi);
        return 0;
    default:
        break;
    }
    return 0;
}
