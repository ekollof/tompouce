/* Opaque per-room store (§10, --state-dir). One JSON file per room,
   mode 0600, write-to-temp plus rename; always ciphertext, never
   decrypted here. Members and resume tokens are session state and are
   never persisted. Single-threaded: called from the lws loop/sweep. */
#include "store.h"
#include "collab_proto.h"
#include "room.h"
#include <cjson/cJSON.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define STORE_VERSION 1
/* Worst case per room: 16 slots x (1 MB snapshot + 256 x 64 KB log)
   plus slack. Real rooms are orders of magnitude smaller; the cap only
   bounds corrupt-file damage. */
#define STORE_FILE_MAX (300u*1024u*1024u)
#define STORE_BLOB_MAX (1024u*1024u)
static char store_dir[1024]="";
static uint64_t store_total=0;
static uint64_t store_total_limit=0;
uint64_t director_store_total_bytes(void) {
    return store_total;
}
void director_store_set_total_limit(uint64_t limit) {
    store_total_limit=limit;
}
uint64_t director_store_total_limit(void) {
    return store_total_limit;
}
/* mkdir -p with 0700 leaves; succeeds when the path already exists. */
static int store_mkdir_p(const char *dir) {
    size_t i, length;
    char prefix[1024];
    struct stat st;
    if (!dir || (length=strlen(dir))==0 || length>=sizeof(prefix))
        return 0;
    for (i=1;i<=length;i++) {
        if (dir[i]!='/' && dir[i]!=0) continue;
        if (i>=sizeof(prefix)) return 0;
        memcpy(prefix,dir,i);
        prefix[i]=0;
        if (mkdir(prefix,0700)!=0 && errno!=EEXIST) return 0;
        /* A pre-existing path component must be a directory. */
        if (stat(prefix,&st)!=0 || !S_ISDIR(st.st_mode)) return 0;
    }
    return 1;
}
int director_store_set_dir(const char *path) {
    struct stat st;
    if (!path || !*path || strlen(path)>=sizeof(store_dir)) {
        fprintf(stderr,"tompouce-director: bad --state-dir\n");
        return 0;
    }
    if (!store_mkdir_p(path)) {
        fprintf(stderr,"tompouce-director: cannot create --state-dir %s\n",
            path);
        return 0;
    }
    if (stat(path,&st)!=0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr,"tompouce-director: --state-dir is not a directory\n");
        return 0;
    }
    snprintf(store_dir,sizeof(store_dir),"%s",path);
    store_total=0;
    return 1;
}
int director_store_active(void) {
    return store_dir[0]!=0;
}
/* Room ids are 26 lowercase base32 chars: safe as file names. */
static int store_room_ok(const char *id) {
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
static void store_path(char *out, size_t cap, const char *room_id) {
    snprintf(out,cap,"%s/%s.json",store_dir,room_id);
}
/* base64url (no padding) helpers over cp_b64. */
static cJSON *store_b64(const uint8_t *in, size_t len) {
    char *text;
    cJSON *out;
    if (len>STORE_BLOB_MAX) return NULL;
    text=malloc(4*((len+2)/3)+1);
    if (!text) return NULL;
    text[cp_b64_encode(in,len,text,4*((len+2)/3)+1)]=0;
    out=cJSON_CreateString(text);
    free(text);
    return out;
}
static int store_unb64(const cJSON *item, uint8_t **out, size_t *outlen,
    size_t maxlen) {
    size_t need, inlen;
    uint8_t *raw;
    if (!cJSON_IsString(item) || !item->valuestring) return 0;
    /* Bound the input first (decoded output is ~3/4 of input): the
       malloc below sizes up for padding slack, while the exact output
       length is checked after decoding. Empty blobs are valid. */
    inlen=strlen(item->valuestring);
    if (inlen==0) {
        *out=NULL;
        *outlen=0;
        return 1;
    }
    if (inlen>2*maxlen+8) return 0;
    need=inlen*3/4+4;
    raw=malloc(need);
    if (!raw) return 0;
    if (!cp_b64_decode(item->valuestring,raw,need,outlen) ||
        *outlen>maxlen) {
        free(raw);
        return 0;
    }
    *out=raw;
    return 1;
}
static cJSON *store_frame(const DirectorStored *frame) {
    cJSON *obj=cJSON_CreateObject(), *data;
    if (!obj) return NULL;
    data=frame->len?store_b64(frame->data,frame->len):cJSON_CreateString("");
    if (!data) {
        cJSON_Delete(obj);
        return NULL;
    }
    cJSON_AddNumberToObject(obj,"member",(double)frame->member);
    cJSON_AddNumberToObject(obj,"seq",(double)frame->seq);
    cJSON_AddNumberToObject(obj,"epoch",(double)frame->epoch);
    cJSON_AddNumberToObject(obj,"kind",(double)frame->kind);
    cJSON_AddNumberToObject(obj,"flags",(double)frame->flags);
    cJSON_AddItemToObject(obj,"data",data);
    return obj;
}
static int store_load_frame(const cJSON *obj, uint32_t *member,
    uint32_t *seq, uint16_t *epoch, uint8_t *kind, uint8_t *flags,
    uint8_t **raw_out, size_t *len_out) {
    const cJSON *item;
    size_t outlen=0;
    double v;
    uint8_t *raw=NULL;
    if (!cJSON_IsObject(obj)) return 0;
    item=cJSON_GetObjectItemCaseSensitive(obj,"member");
    if (!cJSON_IsNumber(item) || item->valuedouble<0 ||
        item->valuedouble>4294967295.0 ||
        item->valuedouble!=(double)(uint32_t)item->valuedouble)
        return 0;
    *member=(uint32_t)item->valuedouble;
    item=cJSON_GetObjectItemCaseSensitive(obj,"seq");
    if (!cJSON_IsNumber(item) || item->valuedouble<0 ||
        item->valuedouble>4294967295.0 ||
        item->valuedouble!=(double)(uint32_t)item->valuedouble)
        return 0;
    *seq=(uint32_t)item->valuedouble;
    item=cJSON_GetObjectItemCaseSensitive(obj,"epoch");
    if (!cJSON_IsNumber(item)) return 0;
    v=item->valuedouble;
    if (!(v>=0) || v>65535 || v!=(double)(uint16_t)v) return 0;
    *epoch=(uint16_t)v;
    item=cJSON_GetObjectItemCaseSensitive(obj,"kind");
    if (!cJSON_IsNumber(item)) return 0;
    v=item->valuedouble;
    if (!(v>=0) || v>255 || v!=(double)(uint8_t)v) return 0;
    *kind=(uint8_t)v;
    /* Older stores predate the flags byte: absent means sealed (0),
       which is exactly what those stores only ever held. */
    *flags=0;
    item=cJSON_GetObjectItemCaseSensitive(obj,"flags");
    if (item) {
        if (!cJSON_IsNumber(item)) return 0;
        v=item->valuedouble;
        if (v!=0 && v!=CP_BIN_FLAG_PLAINTEXT) return 0;
        *flags=(uint8_t)v;
    }
    item=cJSON_GetObjectItemCaseSensitive(obj,"data");
    if (!store_unb64(item,&raw,&outlen,STORE_BLOB_MAX)) {
        free(raw);
        return 0;
    }
    *raw_out=raw;
    *len_out=outlen;
    return 1;
}
int director_store_save(const DirectorRoom *room) {
    cJSON *root=NULL, *clock=NULL, *next=NULL, *policy=NULL, *grants=NULL,
        *slots=NULL, *invites=NULL, *bans=NULL;
    char path[2048], tmp[2064], *text=NULL;
    int fd=-1, ok=0, have_tmp=0;
    FILE *file=NULL;
    struct stat oldst;
    uint64_t new_size, old_size=0, base;
    unsigned i;
    if (!store_dir[0] || !room || !room->used || !store_room_ok(room->id))
        return 0;
    root=cJSON_CreateObject();
    clock=cJSON_CreateObject();
    policy=cJSON_CreateObject();
    grants=cJSON_CreateArray();
    slots=cJSON_CreateArray();
    invites=cJSON_CreateArray();
    if (!root || !clock || !policy || !grants || !slots || !invites) {
        cJSON_Delete(root);
        cJSON_Delete(clock);
        cJSON_Delete(policy);
        cJSON_Delete(grants);
        cJSON_Delete(slots);
        cJSON_Delete(invites);
        return 0;
    }
    cJSON_AddNumberToObject(root,"v",STORE_VERSION);
    cJSON_AddStringToObject(root,"room",room->id);
    if (room->has_opk) {
        cJSON *opk=store_b64(room->opk,sizeof(room->opk));
        if (!opk) goto done;
        cJSON_AddItemToObject(root,"opk",opk);
    }
    if (room->has_creator) {
        cJSON *creator=store_b64(room->creator_prefix,
            sizeof(room->creator_prefix));
        if (!creator) goto done;
        if (!cJSON_AddItemToObject(root,"creator",creator)) {
            cJSON_Delete(creator);
            goto done;
        }
    }
    cJSON_AddNumberToObject(root,"key_epoch",(double)room->key_epoch);
    cJSON_AddNumberToObject(root,"eval_seq",(double)room->eval_seq);
    cJSON_AddBoolToObject(root,"lobby",room->is_lobby?1:0);
    bans=cJSON_CreateArray();
    if (!bans) goto done;
    for (i=0;i<room->banned_n && i<DIRECTOR_MEMBERS_MAX;i++) {
        cJSON *entry=cJSON_CreateObject();
        cJSON *pk=store_b64(room->banned_pk[i],CCR_PK_BYTES);
        if (!entry || !pk) {
            cJSON_Delete(entry);
            cJSON_Delete(pk);
            goto done;
        }
        if (!cJSON_AddStringToObject(entry,"pk",pk->valuestring) ||
            !cJSON_AddNumberToObject(entry,"until",
                (double)room->banned_until[i])) {
            cJSON_Delete(entry);
            cJSON_Delete(pk);
            goto done;
        }
        cJSON_Delete(pk);
        if (room->has_banned_prefix[i]) {
            cJSON *prefix=store_b64(room->banned_prefix[i],16);
            if (!prefix) {
                cJSON_Delete(entry);
                goto done;
            }
            if (!cJSON_AddStringToObject(entry,"prefix",
                    prefix->valuestring)) {
                cJSON_Delete(prefix);
                cJSON_Delete(entry);
                goto done;
            }
            cJSON_Delete(prefix);
        }
        if (!cJSON_AddItemToArray(bans,entry)) {
            cJSON_Delete(entry);
            goto done;
        }
    }
    cJSON_AddItemToObject(root,"bans",bans);
    bans=NULL;
    if (room->owner_prefix_n>0) {
        cJSON *owner=cJSON_CreateArray();
        if (!owner) goto done;
        for (i=0;i<room->owner_prefix_n &&
                i<DIRECTOR_OWNER_PREFIXES_MAX;i++) {
            cJSON *prefix=store_b64(room->owner_prefixes[i],16);
            if (!prefix || !cJSON_AddItemToArray(owner,prefix)) {
                cJSON_Delete(prefix);
                cJSON_Delete(owner);
                goto done;
            }
        }
        cJSON_AddItemToObject(root,"owner_prefixes",owner);
    }
    {
        cJSON *epoch=cJSON_CreateArray();
        if (!epoch) goto done;
        cJSON_AddItemToArray(epoch,
            cJSON_CreateNumber((double)room->epoch_num));
        cJSON_AddItemToArray(epoch,
            cJSON_CreateNumber((double)room->epoch_den));
        cJSON_AddItemToObject(clock,"c",epoch);
        cJSON_AddNumberToObject(clock,"t_us",(double)room->epoch_us);
        cJSON_AddNumberToObject(clock,"cps",room->epoch_cps);
        cJSON_AddBoolToObject(clock,"running",room->running);
        cJSON_AddNumberToObject(clock,"seq",(double)room->clock_seq);
    }
    cJSON_AddItemToObject(root,"clock",clock);
    clock=NULL;
    if (room->has_next) {
        next=cJSON_CreateObject();
        if (!next) goto done;
        cJSON_AddNumberToObject(next,"num",(double)room->next_num);
        cJSON_AddNumberToObject(next,"den",(double)room->next_den);
        cJSON_AddNumberToObject(next,"us",(double)room->next_us);
        cJSON_AddNumberToObject(next,"cps",room->next_cps);
        cJSON_AddItemToObject(root,"next",next);
        next=NULL;
    }
    {
        cJSON *quantum=cJSON_CreateArray();
        if (!quantum) goto done;
        cJSON_AddItemToArray(quantum,
            cJSON_CreateNumber((double)room->quantum_num));
        cJSON_AddItemToArray(quantum,
            cJSON_CreateNumber((double)room->quantum_den));
        cJSON_AddItemToObject(policy,"quantum",quantum);
        cJSON_AddBoolToObject(policy,"locked",room->locked);
        cJSON_AddNumberToObject(policy,"max_members",
            (double)room->max_members);
        cJSON_AddBoolToObject(policy,"solos_off",room->solos_off);
    }
    cJSON_AddItemToObject(root,"policy",policy);
    policy=NULL;
    for (i=0;i<16 && i<(unsigned)room->tempo_grant_n;i++) {
        cJSON *pk=store_b64(room->tempo_grant_pks[i],32);
        if (!pk || !cJSON_AddItemToArray(grants,pk)) {
            cJSON_Delete(pk);
            goto done;
        }
    }
    cJSON_AddItemToObject(root,"grants",grants);
    grants=NULL;
    for (i=0;i<DIRECTOR_SLOTS_MAX;i++) {
        const DirectorSlot *slot=&room->slots[i];
        cJSON *entry, *list, *last;
        unsigned k;
        if (!slot->used) continue;
        entry=cJSON_CreateObject();
        if (!entry) goto done;
        cJSON_AddNumberToObject(entry,"slot",(double)i);
        if (slot->name_enc)
            cJSON_AddStringToObject(entry,"slot_name",slot->name_enc);
        cJSON_AddNumberToObject(entry,"owner",(double)slot->owner);
        cJSON_AddBoolToObject(entry,"muted",slot->muted);
        {
            cJSON *wrap=cJSON_CreateObject();
            if (!wrap) {
                cJSON_Delete(entry);
                goto done;
            }
            list=cJSON_CreateArray();
            if (!list) {
                cJSON_Delete(wrap);
                cJSON_Delete(entry);
                goto done;
            }
            for (k=0;k<slot->acl_n && k<16;k++)
                cJSON_AddItemToArray(list,
                    cJSON_CreateNumber((double)slot->acl[k]));
            cJSON_AddItemToObject(wrap,"write",list);
            cJSON_AddItemToObject(entry,"acl",wrap);
        }
        if (slot->has_snapshot) {
            cJSON *snap=store_frame(&slot->snapshot);
            if (!snap) {
                cJSON_Delete(entry);
                goto done;
            }
            cJSON_AddItemToObject(entry,"snapshot",snap);
        }
        if (slot->log && slot->log_count) {
            cJSON *log=cJSON_CreateArray();
            unsigned n;
            if (!log) {
                cJSON_Delete(entry);
                goto done;
            }
            for (n=0;n<slot->log_count && n<DIRECTOR_LOG_CAP;n++) {
                const DirectorStored *f=
                    &slot->log[(slot->log_start+n)%DIRECTOR_LOG_CAP];
                cJSON *frame=store_frame(f);
                if (!frame || !cJSON_AddItemToArray(log,frame)) {
                    cJSON_Delete(frame);
                    cJSON_Delete(log);
                    cJSON_Delete(entry);
                    goto done;
                }
            }
            cJSON_AddItemToObject(entry,"log",log);
        }
        if (slot->has_last) {
            last=cJSON_CreateObject();
            if (!last) {
                cJSON_Delete(entry);
                goto done;
            }
            cJSON_AddStringToObject(last,"enc",
                slot->last_enc?slot->last_enc:"");
            cJSON_AddNumberToObject(last,"seq",(double)slot->last_seq);
            cJSON_AddNumberToObject(last,"author",
                (double)slot->last_author);
            {
                cJSON *at=cJSON_CreateArray();
                if (!at) {
                    cJSON_Delete(last);
                    cJSON_Delete(entry);
                    goto done;
                }
                cJSON_AddItemToArray(at,
                    cJSON_CreateNumber((double)slot->last_num));
                cJSON_AddItemToArray(at,
                    cJSON_CreateNumber((double)slot->last_den));
                cJSON_AddItemToObject(last,"at_cycle",at);
            }
            cJSON_AddItemToObject(entry,"last_eval",last);
        }
        if (!cJSON_AddItemToArray(slots,entry)) {
            cJSON_Delete(entry);
            goto done;
        }
    }
    cJSON_AddItemToObject(root,"slots",slots);
    slots=NULL;
    for (i=0;i<DIRECTOR_INVITES_MAX;i++) {
        const DirectorInvite *inv=&room->invites[i];
        cJSON *entry, *ipk, *osig;
        if (!inv->used) continue;
        entry=cJSON_CreateObject();
        ipk=store_b64(inv->ipk,sizeof(inv->ipk));
        osig=store_b64(inv->osig,sizeof(inv->osig));
        if (!entry || !ipk || !osig) {
            cJSON_Delete(entry);
            cJSON_Delete(ipk);
            cJSON_Delete(osig);
            goto done;
        }
        cJSON_AddStringToObject(entry,"id",inv->id);
        cJSON_AddItemToObject(entry,"ipk",ipk);
        cJSON_AddNumberToObject(entry,"role",(double)inv->role);
        cJSON_AddNumberToObject(entry,"epoch",(double)inv->epoch);
        cJSON_AddNumberToObject(entry,"expires",(double)inv->expires);
        cJSON_AddNumberToObject(entry,"max_uses",(double)inv->max_uses);
        cJSON_AddNumberToObject(entry,"uses",(double)inv->uses);
        cJSON_AddBoolToObject(entry,"revoked",inv->revoked);
        cJSON_AddItemToObject(entry,"osig",osig);
        if (!cJSON_AddItemToArray(invites,entry)) {
            cJSON_Delete(entry);
            goto done;
        }
    }
    cJSON_AddItemToObject(root,"invites",invites);
    invites=NULL;
    cJSON_AddNumberToObject(root,"created_us",(double)room->created_us);
    cJSON_AddNumberToObject(root,"active_us",(double)room->active_us);
    text=cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    root=NULL;
    if (!text) goto done;
    new_size=(uint64_t)strlen(text);
    store_path(path,sizeof(path),room->id);
    if (stat(path,&oldst)==0) {
        if (!S_ISREG(oldst.st_mode) || oldst.st_size<0) goto done;
        old_size=(uint64_t)oldst.st_size;
    } else if (errno!=ENOENT) goto done;
    base=store_total>=old_size?store_total-old_size:0;
    if (store_total_limit &&
        (new_size>store_total_limit || base>store_total_limit-new_size))
        goto done;
    snprintf(tmp,sizeof(tmp),"%s/.%s.XXXXXX",store_dir,room->id);
    fd=mkstemp(tmp);
    if (fd<0) goto done;
    have_tmp=1;
    if (fcntl(fd,F_SETFD,FD_CLOEXEC)!=0 || fchmod(fd,0600)!=0) goto done;
    file=fdopen(fd,"w");
    if (!file) goto done;
    fd=-1;
    if (fputs(text,file)==EOF) goto done;
    if (fflush(file)!=0) goto done;
    if (fsync(fileno(file))!=0) goto done;
    if (fclose(file)!=0) {
        file=NULL;
        goto done;
    }
    file=NULL;
    if (rename(tmp,path)!=0) goto done;
    store_total=base+new_size;
    ok=1;
done:
    if (fd>=0) close(fd);
    if (file) fclose(file);
    if (have_tmp && !ok) (void)unlink(tmp);
    free(text);
    cJSON_Delete(root);
    cJSON_Delete(clock);
    cJSON_Delete(next);
    cJSON_Delete(policy);
    cJSON_Delete(grants);
    cJSON_Delete(slots);
    cJSON_Delete(invites);
    cJSON_Delete(bans);
    return ok;
}
int director_store_delete(const char *room_id) {
    char path[2048];
    struct stat st;
    uint64_t size=0;
    if (!store_room_ok(room_id)) return 0;
    if (!store_dir[0]) return 1;
    store_path(path,sizeof(path),room_id);
    if (stat(path,&st)==0 && S_ISREG(st.st_mode) && st.st_size>0)
        size=(uint64_t)st.st_size;
    if (unlink(path)!=0 && errno!=ENOENT) return 0;
    if (size<=store_total) store_total-=size;
    else store_total=0;
    return 1;
}
void director_store_drop(const char *room_id) {
    (void)director_store_delete(room_id);
}
/* Load helpers: strict validation, skip-and-warn on any error. All
   integer fields are range-checked before conversion (never cast an
   out-of-range double). */
static int store_get_u64(const cJSON *obj, const char *key, uint64_t *out,
    uint64_t max) {
    const cJSON *item=cJSON_GetObjectItemCaseSensitive(obj,key);
    if (!cJSON_IsNumber(item) || !(item->valuedouble>=0) ||
        item->valuedouble>=(double)max ||
        item->valuedouble!=(double)(uint64_t)item->valuedouble)
        return 0;
    *out=(uint64_t)item->valuedouble;
    return 1;
}
static int store_get_u32(const cJSON *obj, const char *key, uint32_t *out,
    double max) {
    const cJSON *item=cJSON_GetObjectItemCaseSensitive(obj,key);
    if (!cJSON_IsNumber(item) || !(item->valuedouble>=0) ||
        item->valuedouble>max ||
        item->valuedouble!=(double)(uint32_t)item->valuedouble)
        return 0;
    *out=(uint32_t)item->valuedouble;
    return 1;
}
static int store_get_arr_u64(const cJSON *pair, uint64_t *out) {
    if (!cJSON_IsNumber(pair) || !(pair->valuedouble>=0) ||
        pair->valuedouble>=9007199254740992.0 ||
        pair->valuedouble!=(double)(uint64_t)pair->valuedouble)
        return 0;
    *out=(uint64_t)pair->valuedouble;
    return 1;
}
static int store_load_room(const char *room_id, const char *path,
    uint64_t now_us) {
    FILE *file=NULL;
    long length=0;
    char *text=NULL;
    cJSON *root=NULL;
    DirectorRoom *room=NULL;
    const cJSON *item;
    uint64_t v;
    int ok=0;
    file=fopen(path,"rb");
    if (!file) return 0;
    if (fseek(file,0,SEEK_END)!=0) goto done;
    length=ftell(file);
    if (length<=0 || (uint64_t)length>STORE_FILE_MAX) goto done;
    if (fseek(file,0,SEEK_SET)!=0) goto done;
    text=malloc((size_t)length+1);
    if (!text) goto done;
    if (fread(text,1,(size_t)length,file)!=(size_t)length) goto done;
    text[length]=0;
    root=cJSON_ParseWithLength(text,(size_t)length);
    if (!root) goto done;
    item=cJSON_GetObjectItemCaseSensitive(root,"v");
    if (!cJSON_IsNumber(item) || item->valuedouble!=STORE_VERSION)
        goto done;
    item=cJSON_GetObjectItemCaseSensitive(root,"room");
    if (!cJSON_IsString(item) || !item->valuestring ||
        strcmp(item->valuestring,room_id)!=0)
        goto done;
    if (director_room_find(room_id)) goto done;
    room=director_room_claim(room_id);
    if (!room) goto done;
    item=cJSON_GetObjectItemCaseSensitive(root,"opk");
    if (cJSON_IsString(item)) {
        uint8_t *raw=NULL;
        size_t outlen=0;
        if (!store_unb64(item,&raw,&outlen,sizeof(room->opk)) ||
            outlen!=sizeof(room->opk)) {
            free(raw);
            goto done;
        }
        memcpy(room->opk,raw,sizeof(room->opk));
        free(raw);
        room->has_opk=1;
    }
    item=cJSON_GetObjectItemCaseSensitive(root,"creator");
    if (cJSON_IsString(item)) {
        uint8_t *raw=NULL;
        size_t outlen=0;
        if (!store_unb64(item,&raw,&outlen,sizeof(room->creator_prefix)) ||
            outlen!=sizeof(room->creator_prefix)) {
            free(raw);
            goto done;
        }
        memcpy(room->creator_prefix,raw,sizeof(room->creator_prefix));
        free(raw);
        room->has_creator=1;
    }
    if (!store_get_u64(root,"key_epoch",&v,65536)) goto done;
    room->key_epoch=v;
    item=cJSON_GetObjectItemCaseSensitive(root,"bans");
    if (item) {
        const cJSON *entry;
        if (!cJSON_IsArray(item) ||
            cJSON_GetArraySize(item)>DIRECTOR_MEMBERS_MAX) goto done;
        cJSON_ArrayForEach(entry,item) {
            const cJSON *pk_item=cJSON_GetObjectItemCaseSensitive(entry,"pk");
            const cJSON *until_item=cJSON_GetObjectItemCaseSensitive(entry,
                "until");
            const cJSON *prefix_item=cJSON_GetObjectItemCaseSensitive(entry,
                "prefix");
            uint8_t *raw=NULL, *prefix_raw=NULL;
            size_t rawlen=0, prefix_len=0;
            double until;
            unsigned k;
            int has_prefix=0;
            if (!cJSON_IsString(pk_item) || !pk_item->valuestring ||
                !store_unb64(pk_item,&raw,&rawlen,CCR_PK_BYTES) ||
                rawlen!=CCR_PK_BYTES ||
                !cJSON_IsNumber(until_item)) {
                free(raw);
                goto done;
            }
            until=until_item->valuedouble;
            if (!(until>=0) || until>65535 || floor(until)!=until) {
                free(raw);
                goto done;
            }
            if (prefix_item) {
                if (!store_unb64(prefix_item,&prefix_raw,&prefix_len,16) ||
                    prefix_len!=16 || until!=0) {
                    free(raw);
                    free(prefix_raw);
                    goto done;
                }
                has_prefix=1;
            }
            for (k=0;k<room->banned_n;k++)
                if (!memcmp(room->banned_pk[k],raw,CCR_PK_BYTES)) {
                    free(raw);
                    free(prefix_raw);
                    goto done;
                }
            memcpy(room->banned_pk[room->banned_n],raw,CCR_PK_BYTES);
            room->banned_until[room->banned_n]=(uint16_t)until;
            if (has_prefix) {
                memcpy(room->banned_prefix[room->banned_n],prefix_raw,16);
                room->has_banned_prefix[room->banned_n]=1;
            }
            room->banned_n++;
            free(raw);
            free(prefix_raw);
        }
    }
    if (!store_get_u64(root,"eval_seq",&v,9007199254740992ULL)) goto done;
    room->eval_seq=v;
    item=cJSON_GetObjectItemCaseSensitive(root,"owner_prefixes");
    if (item) {
        const cJSON *entry;
        if (!cJSON_IsArray(item) ||
            cJSON_GetArraySize(item)>DIRECTOR_OWNER_PREFIXES_MAX) goto done;
        cJSON_ArrayForEach(entry,item) {
            uint8_t *raw=NULL;
            size_t rawlen=0;
            unsigned k;
            if (!store_unb64(entry,&raw,&rawlen,16) || rawlen!=16) {
                free(raw);
                goto done;
            }
            for (k=0;k<room->owner_prefix_n;k++)
                if (!memcmp(room->owner_prefixes[k],raw,16)) break;
            if (k==room->owner_prefix_n) {
                memcpy(room->owner_prefixes[room->owner_prefix_n],raw,16);
                room->owner_prefix_n++;
            }
            free(raw);
        }
    }
    /* Absent on pre-lobby files; a missing flag means a normal room. */
    item=cJSON_GetObjectItemCaseSensitive(root,"lobby");
    room->is_lobby=cJSON_IsTrue(item);
    {
        const cJSON *clock=cJSON_GetObjectItemCaseSensitive(root,"clock");
        const cJSON *c, *den_item;
        if (!cJSON_IsObject(clock)) goto done;
        c=cJSON_GetObjectItemCaseSensitive(clock,"c");
        if (!cJSON_IsArray(c) || cJSON_GetArraySize(c)!=2) goto done;
        if (!store_get_arr_u64(cJSON_GetArrayItem(c,0),&room->epoch_num))
            goto done;
        den_item=cJSON_GetArrayItem(c,1);
        if (!cJSON_IsNumber(cJSON_GetArrayItem(c,0)) ||
            !cJSON_IsNumber(den_item) ||
            !(den_item->valuedouble>=1) ||
            !(den_item->valuedouble==1 || den_item->valuedouble==2 ||
                den_item->valuedouble==4 || den_item->valuedouble==8 ||
                den_item->valuedouble==16 || den_item->valuedouble==32 ||
                den_item->valuedouble==64))
            goto done;
        room->epoch_den=(unsigned)den_item->valuedouble;
        /* New T_e at load (§15): the cycle count continues, re-anchored. */
        room->epoch_us=now_us;
        item=cJSON_GetObjectItemCaseSensitive(clock,"cps");
        if (!cJSON_IsNumber(item) || !(item->valuedouble>0) ||
            !(item->valuedouble<=4) || !isfinite(item->valuedouble))
            goto done;
        room->epoch_cps=item->valuedouble;
        item=cJSON_GetObjectItemCaseSensitive(clock,"running");
        room->running=cJSON_IsTrue(item);
        if (!store_get_u64(clock,"seq",&v,9007199254740992ULL)) goto done;
        room->clock_seq=v+1;
    }
    {
        const cJSON *next=cJSON_GetObjectItemCaseSensitive(root,"next");
        if (cJSON_IsObject(next)) {
            if (!store_get_u64(next,"num",&room->next_num,
                    9007199254740992ULL) ||
                !store_get_u64(next,"den",&v,65) ||
                (v!=1 && v!=2 && v!=4 && v!=8 && v!=16 && v!=32 &&
                    v!=64) ||
                !store_get_u64(next,"us",&room->next_us,
                    9007199254740992ULL) ||
                !cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(next,
                    "cps")))
                goto done;
            room->next_den=(unsigned)v;
            room->next_cps=cJSON_GetObjectItemCaseSensitive(next,
                "cps")->valuedouble;
            if (!(room->next_cps>0) || !(room->next_cps<=4) ||
                !isfinite(room->next_cps))
                goto done;
            room->has_next=1;
        }
    }
    {
        const cJSON *policy=cJSON_GetObjectItemCaseSensitive(root,"policy");
        const cJSON *quantum, *den_item;
        if (!cJSON_IsObject(policy)) goto done;
        quantum=cJSON_GetObjectItemCaseSensitive(policy,"quantum");
        if (!cJSON_IsArray(quantum) || cJSON_GetArraySize(quantum)!=2)
            goto done;
        den_item=cJSON_GetArrayItem(quantum,1);
        if (!cJSON_IsNumber(cJSON_GetArrayItem(quantum,0)) ||
            !cJSON_IsNumber(den_item) ||
            !(den_item->valuedouble==1 || den_item->valuedouble==2 ||
                den_item->valuedouble==4 || den_item->valuedouble==8 ||
                den_item->valuedouble==16 || den_item->valuedouble==32 ||
                den_item->valuedouble==64))
            goto done;
        if (!store_get_arr_u64(cJSON_GetArrayItem(quantum,0),
                &room->quantum_num))
            goto done;
        room->quantum_den=(unsigned)den_item->valuedouble;
        item=cJSON_GetObjectItemCaseSensitive(policy,"locked");
        if (!cJSON_IsBool(item)) goto done;
        room->locked=cJSON_IsTrue(item);
        if (!store_get_u64(policy,"max_members",&v,DIRECTOR_MEMBERS_MAX+1) ||
            v==0)
            goto done;
        room->max_members=(unsigned)v;
        item=cJSON_GetObjectItemCaseSensitive(policy,"solos_off");
        if (!cJSON_IsBool(item)) goto done;
        room->solos_off=cJSON_IsTrue(item);
    }
    {
        const cJSON *grants=cJSON_GetObjectItemCaseSensitive(root,"grants");
        const cJSON *entry=NULL;
        if (!cJSON_IsArray(grants)) goto done;
        room->tempo_grant_n=0;
        cJSON_ArrayForEach(entry,grants) {
            uint8_t *raw=NULL;
            size_t outlen=0;
            if (room->tempo_grant_n>=16) goto done;
            if (!store_unb64(entry,&raw,&outlen,32) || outlen!=32) {
                free(raw);
                goto done;
            }
            memcpy(room->tempo_grant_pks[room->tempo_grant_n],raw,32);
            free(raw);
            room->tempo_grant_n++;
        }
    }
    {
        const cJSON *slots=cJSON_GetObjectItemCaseSensitive(root,"slots");
        const cJSON *entry=NULL;
        if (!cJSON_IsArray(slots)) goto done;
        cJSON_ArrayForEach(entry,slots) {
            const cJSON *slot_item, *acl, *write, *id_item, *snap, *log,
                *last;
            DirectorSlot *state;
            unsigned slot, acl_n=0;
            uint32_t ids[16];
            if (!cJSON_IsObject(entry)) goto done;
            slot_item=cJSON_GetObjectItemCaseSensitive(entry,"slot");
            if (!cJSON_IsNumber(slot_item) ||
                !(slot_item->valuedouble>=0) ||
                slot_item->valuedouble>=DIRECTOR_SLOTS_MAX ||
                slot_item->valuedouble!=(double)(uint64_t)slot_item->
                    valuedouble)
                goto done;
            slot=(unsigned)slot_item->valuedouble;
            state=&room->slots[slot];
            if (state->used) goto done;
            {
                uint32_t owner=0;
                if (!store_get_u32(entry,"owner",&owner,4294967295.0))
                    goto done;
                state->owner=owner;
            }
            id_item=cJSON_GetObjectItemCaseSensitive(entry,"muted");
            if (!cJSON_IsBool(id_item)) goto done;
            state->muted=cJSON_IsTrue(id_item);
            acl=cJSON_GetObjectItemCaseSensitive(entry,"acl");
            if (cJSON_IsObject(acl)) {
                write=cJSON_GetObjectItemCaseSensitive(acl,"write");
                if (cJSON_IsArray(write)) {
                    const cJSON *wid=NULL;
                    cJSON_ArrayForEach(wid,write) {
                        if (!cJSON_IsNumber(wid) || !(wid->valuedouble>=1) ||
                            wid->valuedouble>4294967295.0 ||
                            wid->valuedouble!=(double)(uint32_t)wid->
                                valuedouble ||
                            acl_n>=16)
                            goto done;
                        ids[acl_n++]=(uint32_t)wid->valuedouble;
                    }
                }
            }
            memcpy(state->acl,ids,acl_n*sizeof(ids[0]));
            state->acl_n=acl_n;
            id_item=cJSON_GetObjectItemCaseSensitive(entry,"slot_name");
            if (cJSON_IsString(id_item) && id_item->valuestring) {
                size_t n=strlen(id_item->valuestring);
                if (n>1024) goto done;
                state->name_enc=malloc(n+1);
                if (!state->name_enc) goto done;
                memcpy(state->name_enc,id_item->valuestring,n+1);
            }
            snap=cJSON_GetObjectItemCaseSensitive(entry,"snapshot");
            if (cJSON_IsObject(snap)) {
                uint32_t member, seq;
                uint16_t epoch;
                uint8_t kind, flags, *raw=NULL;
                size_t outlen=0;
                if (!store_load_frame(snap,&member,&seq,&epoch,&kind,
                        &flags,&raw,&outlen) || kind!=3 || !member ||
                        member>DIRECTOR_MEMBERS_MAX || !seq) {
                    free(raw);
                    goto done;
                }
                state->snapshot.data=raw;
                state->snapshot.len=outlen;
                state->snapshot.member=member;
                state->snapshot.seq=seq;
                state->snapshot.epoch=epoch;
                state->snapshot.kind=kind;
                state->snapshot.flags=flags;
                state->has_snapshot=1;
            }
            log=cJSON_GetObjectItemCaseSensitive(entry,"log");
            if (cJSON_IsArray(log)) {
                const cJSON *frame=NULL;
                if (cJSON_GetArraySize(log)>DIRECTOR_LOG_CAP) goto done;
                state->log=calloc(DIRECTOR_LOG_CAP,sizeof(*state->log));
                if (!state->log) goto done;
                cJSON_ArrayForEach(frame,log) {
                    uint32_t member, seq;
                    uint16_t epoch;
                    uint8_t kind, flags, *raw=NULL;
                    size_t outlen=0;
                    DirectorStored *dst;
                    if (!cJSON_IsObject(frame)) goto done;
                    if (!store_load_frame(frame,&member,&seq,&epoch,&kind,
                            &flags,&raw,&outlen) || (kind!=1 && kind!=4) ||
                            !member || member>DIRECTOR_MEMBERS_MAX || !seq) {
                        free(raw);
                        goto done;
                    }
                    dst=&state->log[(state->log_start+state->log_count)%
                        DIRECTOR_LOG_CAP];
                    dst->data=raw;
                    dst->len=outlen;
                    dst->member=member;
                    dst->seq=seq;
                    dst->epoch=epoch;
                    dst->kind=kind;
                    dst->flags=flags;
                    dst->serial=++state->next_log_serial;
                    state->log_count++;
                }
            }
            last=cJSON_GetObjectItemCaseSensitive(entry,"last_eval");
            if (cJSON_IsObject(last)) {
                const cJSON *enc=cJSON_GetObjectItemCaseSensitive(last,
                    "enc");
                const cJSON *cycle=cJSON_GetObjectItemCaseSensitive(last,
                    "at_cycle");
                size_t n;
                if (!cJSON_IsString(enc) || !enc->valuestring ||
                    strlen(enc->valuestring)>2*1024u*1024u)
                    goto done;
                if (!cJSON_IsArray(cycle) || cJSON_GetArraySize(cycle)!=2)
                    goto done;
                n=strlen(enc->valuestring);
                state->last_enc=malloc(n+1);
                if (!state->last_enc) goto done;
                memcpy(state->last_enc,enc->valuestring,n+1);
                if (!store_get_u64(last,"seq",&v,9007199254740992ULL))
                    goto done;
                state->last_seq=v;
                {
                    uint32_t author=0, den=0;
                    uint64_t num=0;
                    const cJSON *at0=cJSON_GetArrayItem(cycle,0);
                    const cJSON *at1=cJSON_GetArrayItem(cycle,1);
                    if (!store_get_u32(last,"author",&author,4294967295.0))
                        goto done;
                    state->last_author=author;
                    if (!store_get_arr_u64(at0,&num)) goto done;
                    if (!cJSON_IsNumber(at1)) goto done;
                    {
                        double dv=at1->valuedouble;
                        if (!(dv==1 || dv==2 || dv==4 || dv==8 || dv==16 ||
                                dv==32 || dv==64))
                            goto done;
                        den=(unsigned)dv;
                    }
                    state->last_num=num;
                    state->last_den=den;
                }
                state->has_last=1;
            }
            state->used=1;
        }
    }
    {
        const cJSON *invites=cJSON_GetObjectItemCaseSensitive(root,
            "invites");
        const cJSON *entry=NULL;
        unsigned count=0;
        if (!cJSON_IsArray(invites)) goto done;
        cJSON_ArrayForEach(entry,invites) {
            const cJSON *id_item, *ipk, *osig;
            DirectorInvite *inv;
            uint8_t *raw=NULL;
            size_t outlen=0;
            if (!cJSON_IsObject(entry)) goto done;
            if (count>=DIRECTOR_INVITES_MAX) goto done;
            inv=&room->invites[count];
            id_item=cJSON_GetObjectItemCaseSensitive(entry,"id");
            if (!cJSON_IsString(id_item) || !id_item->valuestring ||
                !store_room_ok(id_item->valuestring))
                goto done;
            snprintf(inv->id,sizeof(inv->id),"%s",id_item->valuestring);
            ipk=cJSON_GetObjectItemCaseSensitive(entry,"ipk");
            if (!store_unb64(ipk,&raw,&outlen,32) || outlen!=32) {
                free(raw);
                goto done;
            }
            memcpy(inv->ipk,raw,32);
            free(raw);
            raw=NULL;
            id_item=cJSON_GetObjectItemCaseSensitive(entry,"role");
            if (!cJSON_IsNumber(id_item) ||
                (id_item->valuedouble!=1 && id_item->valuedouble!=2))
                goto done;
            inv->role=(int)id_item->valuedouble;
            if (!store_get_u64(entry,"epoch",&v,65536)) goto done;
            inv->epoch=(uint16_t)v;
            if (!store_get_u64(entry,"expires",&v,9007199254740992ULL))
                goto done;
            inv->expires=v;
            if (!store_get_u64(entry,"max_uses",&v,65536) || v<1) goto done;
            inv->max_uses=(uint32_t)v;
            if (!store_get_u64(entry,"uses",&v,65536)) goto done;
            inv->uses=(uint32_t)v;
            if (inv->uses>inv->max_uses) goto done;
            id_item=cJSON_GetObjectItemCaseSensitive(entry,"revoked");
            if (!cJSON_IsBool(id_item)) goto done;
            inv->revoked=cJSON_IsTrue(id_item);
            osig=cJSON_GetObjectItemCaseSensitive(entry,"osig");
            if (!store_unb64(osig,&raw,&outlen,64) || outlen!=64) {
                free(raw);
                goto done;
            }
            memcpy(inv->osig,raw,64);
            free(raw);
            inv->used=1;
            count++;
        }
    }
    if (!store_get_u64(root,"created_us",&v,9007199254740992ULL))
        goto done;
    room->created_us=v;
    if (!store_get_u64(root,"active_us",&v,9007199254740992ULL))
        goto done;
    room->active_us=v;
    if (director_room_expired(room,now_us)) goto done;
    room->dirty=0;
    room->save_err=0;
    ok=1;
done:
    if (!ok && room) {
        director_room_destroy(room);
        room=NULL;
    }
    free(text);
    if (file) fclose(file);
    cJSON_Delete(root);
    return ok;
}
void director_store_load_all(void) {
    DIR *dir;
    struct dirent *entry;
    struct stat st;
    uint64_t now_us;
    unsigned loaded=0, skipped=0;
    if (!store_dir[0]) return;
    dir=opendir(store_dir);
    if (!dir) {
        fprintf(stderr,"tompouce-director: cannot read --state-dir\n");
        return;
    }
    store_total=0;
    now_us=director_now_us();
    while ((entry=readdir(dir))!=NULL) {
        const char *name=entry->d_name;
        size_t n=strlen(name);
        char id[27], path[2064];
        if (n!=31 || strcmp(name+n-5,".json")!=0) continue;
        memcpy(id,name,26);
        id[26]=0;
        if (!store_room_ok(id)) {
            skipped++;
            continue;
        }
        snprintf(path,sizeof(path),"%s/%s",store_dir,name);
        if (stat(path,&st)==0 && S_ISREG(st.st_mode) && st.st_size>0) {
            uint64_t size=(uint64_t)st.st_size;
            store_total=size>UINT64_MAX-store_total?
                UINT64_MAX:store_total+size;
        }
        if (store_load_room(id,path,now_us)) loaded++;
        else {
            fprintf(stderr,"tompouce-director: skipping bad room file %s\n",
                name);
            skipped++;
        }
    }
    closedir(dir);
    if (loaded || skipped)
        fprintf(stderr,"tompouce-director: state: %u rooms, %u skipped\n",
            loaded,skipped);
}
void director_store_sweep(void) {
    unsigned i;
    if (!store_dir[0]) return;
    for (i=0;i<DIRECTOR_ROOMS_MAX;i++) {
        DirectorRoom *room=director_room_at(i);
        if (!room || !room->used || !room->dirty) continue;
        if (director_store_save(room)) {
            room->dirty=0;
            room->save_err=0;
        } else if (!room->save_err) {
            room->save_err=1;
            fprintf(stderr,"tompouce-director: state write failed for %s\n",
                room->id);
        }
    }
}
void director_store_flush_all(void) {
    unsigned i;
    if (!store_dir[0]) return;
    for (i=0;i<DIRECTOR_ROOMS_MAX;i++) {
        DirectorRoom *room=director_room_at(i);
        if (!room || !room->used) continue;
        if (director_store_save(room)) {
            room->dirty=0;
            room->save_err=0;
        } else {
            fprintf(stderr,"tompouce-director: state write failed for %s\n",
                room->id);
        }
    }
}
