/* Opt-in ciphertext blob store (§11.2, D6). Memory-only per-room map of
   (blob id → sealed bytes); no persistence, no logging of ids or bytes.
   Single-threaded: the lws loop owns it; tests drive it directly. */
#include "blob_store.h"
#include "collab_proto.h"
#include <stdlib.h>
#include <string.h>
typedef struct Blob {
    char id[DIRECTOR_BLOB_ID_MAX];
    uint8_t *data;
    size_t len;
    struct Blob *next;
} Blob;
typedef struct BlobRoom {
    char room[27];
    Blob *blobs;
    size_t total;
    struct BlobRoom *next;
} BlobRoom;
static int blob_enabled=0;
static BlobRoom *blob_rooms=NULL;
void director_blob_store_enable(int on) {
    blob_enabled=on?1:0;
}
int director_blob_store_enabled(void) {
    return blob_enabled;
}
/* Room ids are 26 lowercase base32 chars (same gate as the opaque
   store); blob ids are director-minted URL-safe tokens. */
int director_blob_room_ok(const char *id) {
    size_t i;
    uint8_t raw[16];
    size_t outlen=0;
    if (!id) return 0;
    for (i=0;i<26;i++) {
        char c=id[i];
        if (!((c>='a' && c<='z') || (c>='2' && c<='7'))) return 0;
    }
    if (id[26]!=0) return 0;
    return cp_b32_decode(id,raw,sizeof(raw),&outlen) &&
        outlen==sizeof(raw);
}
int director_blob_id_ok(const char *id) {
    size_t i, n;
    if (!id || !(n=strlen(id)) || n>=DIRECTOR_BLOB_ID_MAX) return 0;
    for (i=0;i<n;i++) {
        unsigned char c=(unsigned char)id[i];
        if (!(c>='0' && c<='9') && !(c>='a' && c<='z') &&
            !(c>='A' && c<='Z') && c!='_' && c!='-')
            return 0;
    }
    return 1;
}
static BlobRoom *find_room(const char *room_id, int create) {
    BlobRoom *r;
    for (r=blob_rooms;r;r=r->next)
        if (!strcmp(r->room,room_id)) return r;
    if (!create) return NULL;
    r=calloc(1,sizeof(*r));
    if (!r) return NULL;
    memcpy(r->room,room_id,27);
    r->next=blob_rooms;
    blob_rooms=r;
    return r;
}
int director_blob_put(const char *room_id, const char *blob_id,
    const uint8_t *data, size_t len) {
    BlobRoom *r;
    Blob *b;
    uint8_t *copy=NULL;
    if (!blob_enabled) return 0;
    if (!director_blob_room_ok(room_id) ||
        !director_blob_id_ok(blob_id))
        return 0;
    if (!data || !len || len>DIRECTOR_BLOB_FILE_MAX) return 0;
    r=find_room(room_id,1);
    if (!r) return 0;
    for (b=r->blobs;b;b=b->next)
        if (!strcmp(b->id,blob_id)) break;
    if (b) {
        /* Replacement: total first drops the old bytes so the cap
           check sees the post-write size. */
        size_t old=b->len;
        if (r->total-old+len>DIRECTOR_BLOB_ROOM_MAX) return 0;
        copy=malloc(len);
        if (!copy) return 0;
        memcpy(copy,data,len);
        free(b->data);
        b->data=copy;
        b->len=len;
        r->total=r->total-old+len;
        return 1;
    }
    if (r->total+len>DIRECTOR_BLOB_ROOM_MAX) return 0;
    copy=malloc(len);
    if (!copy) return 0;
    b=calloc(1,sizeof(*b));
    if (!b) {
        free(copy);
        return 0;
    }
    memcpy(copy,data,len);
    memcpy(b->id,blob_id,strlen(blob_id)+1);
    b->data=copy;
    b->len=len;
    b->next=r->blobs;
    r->blobs=b;
    r->total+=len;
    return 1;
}
int director_blob_get(const char *room_id, const char *blob_id,
    uint8_t **data_out, size_t *len_out) {
    BlobRoom *r;
    Blob *b;
    uint8_t *copy;
    if (data_out) *data_out=NULL;
    if (len_out) *len_out=0;
    if (!blob_enabled) return 0;
    if (!director_blob_room_ok(room_id) ||
        !director_blob_id_ok(blob_id))
        return 0;
    r=find_room(room_id,0);
    if (!r) return 0;
    for (b=r->blobs;b;b=b->next)
        if (!strcmp(b->id,blob_id)) break;
    if (!b) return 0;
    copy=malloc(b->len);
    if (!copy) return 0;
    memcpy(copy,b->data,b->len);
    if (data_out) *data_out=copy;
    else free(copy);
    if (len_out) *len_out=b->len;
    return 1;
}
size_t director_blob_room_bytes(const char *room_id) {
    BlobRoom *r;
    if (!blob_enabled || !director_blob_room_ok(room_id)) return 0;
    r=find_room(room_id,0);
    return r?r->total:0;
}
void director_blob_drop_room(const char *room_id) {
    BlobRoom **link, *r;
    if (!director_blob_room_ok(room_id)) return;
    for (link=&blob_rooms;(r=*link);link=&r->next) {
        Blob *b, *next;
        if (strcmp(r->room,room_id)) continue;
        for (b=r->blobs;b;b=next) {
            next=b->next;
            free(b->data);
            free(b);
        }
        *link=r->next;
        free(r);
        return;
    }
}
void director_blob_reset(void) {
    BlobRoom *r, *next;
    for (r=blob_rooms;r;r=next) {
        Blob *b, *bnext;
        next=r->next;
        for (b=r->blobs;b;b=bnext) {
            bnext=b->next;
            free(b->data);
            free(b);
        }
        free(r);
    }
    blob_rooms=NULL;
}
