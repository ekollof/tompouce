#include "collab_samples.h"
#include <cjson/cJSON.h>
#include <math.h>
#include <sodium.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
/* 1 MiB cap: lock files are tens of KiB; anything larger is not one. */
#define CS_LOCK_MAX_BYTES (1024u*1024u)
#define CS_CANON_DEPTH_MAX 64
typedef struct {
    char *text;
    size_t len;
    size_t cap;
    int ok;
} CanonBuf;
static void canon_reserve(CanonBuf *b, size_t extra) {
    size_t need;
    char *grown;
    if (!b->ok) return;
    need=b->len+extra+1;
    if (need<=b->cap) return;
    if (need<64) need=64;
    if (need>64u*1024u*1024u) {
        b->ok=0;
        return;
    }
    grown=realloc(b->text,need);
    if (!grown) {
        b->ok=0;
        return;
    }
    b->text=grown;
    b->cap=need;
}
static void canon_addn(CanonBuf *b, const char *s, size_t n) {
    if (!b->ok) return;
    canon_reserve(b,n);
    if (!b->ok) return;
    memcpy(b->text+b->len,s,n);
    b->len+=n;
    b->text[b->len]=0;
}
static void canon_add(CanonBuf *b, const char *s) {
    canon_addn(b,s,strlen(s));
}
/* JSON string quoting with the minimal escape set; other bytes (including
   UTF-8) pass through verbatim so equal inputs hash equal. */
static void canon_string(CanonBuf *b, const char *s) {
    static const char *hex="0123456789abcdef";
    const unsigned char *p;
    canon_add(b,"\"");
    if (!s) {
        canon_add(b,"\"");
        return;
    }
    for (p=(const unsigned char *)s;*p;p++) {
        switch (*p) {
        case '"': canon_add(b,"\\\""); break;
        case '\\': canon_add(b,"\\\\"); break;
        case '\b': canon_add(b,"\\b"); break;
        case '\f': canon_add(b,"\\f"); break;
        case '\n': canon_add(b,"\\n"); break;
        case '\r': canon_add(b,"\\r"); break;
        case '\t': canon_add(b,"\\t"); break;
        default:
            if (*p<0x20) {
                char esc[7];
                esc[0]='\\';
                esc[1]='u';
                esc[2]='0';
                esc[3]='0';
                esc[4]=hex[*p>>4];
                esc[5]=hex[*p&15];
                esc[6]=0;
                canon_add(b,esc);
            } else {
                canon_reserve(b,1);
                if (!b->ok) return;
                b->text[b->len++]=(char)*p;
                b->text[b->len]=0;
            }
            break;
        }
    }
    canon_add(b,"\"");
}
static int canon_key_cmp(const void *a, const void *b) {
    const cJSON *const *x=a, *const *y=b;
    const char *sx=(*x)->string?(*x)->string:"";
    const char *sy=(*y)->string?(*y)->string:"";
    return strcmp(sx,sy);
}
static void canon_value(CanonBuf *b, const cJSON *v, int depth);
static void canon_object(CanonBuf *b, const cJSON *obj, int depth) {
    const cJSON *child;
    cJSON **keys=NULL;
    size_t n=0, i;
    int first=1;
    canon_add(b,"{");
    for (child=obj->child;child;child=child->next) n++;
    if (n) {
        keys=malloc(n*sizeof(*keys));
        if (!keys) {
            b->ok=0;
            return;
        }
        i=0;
        for (child=obj->child;child;child=child->next) keys[i++]=
            (cJSON *)child;
        qsort(keys,n,sizeof(*keys),canon_key_cmp);
        for (i=0;i<n && b->ok;i++) {
            if (!first) canon_add(b,",");
            first=0;
            canon_string(b,keys[i]->string?keys[i]->string:"");
            canon_add(b,":");
            canon_value(b,keys[i],depth+1);
        }
        free(keys);
    }
    canon_add(b,"}");
}
static void canon_value(CanonBuf *b, const cJSON *v, int depth) {
    const cJSON *child;
    int first;
    char num[32];
    if (!b->ok || !v) {
        b->ok=0;
        return;
    }
    if (depth>CS_CANON_DEPTH_MAX) {
        b->ok=0;
        return;
    }
    if (cJSON_IsNull(v)) {
        canon_add(b,"null");
        return;
    }
    if (cJSON_IsTrue(v)) {
        canon_add(b,"true");
        return;
    }
    if (cJSON_IsFalse(v)) {
        canon_add(b,"false");
        return;
    }
    if (cJSON_IsNumber(v)) {
        /* Integers print exactly; anything else gets full precision so
           equal doubles hash equal regardless of source spelling. */
        if (isfinite(v->valuedouble) &&
            v->valuedouble==floor(v->valuedouble) &&
            fabsl((long double)v->valuedouble)<9007199254740992.0L) {
            snprintf(num,sizeof(num),"%lld",(long long)v->valuedouble);
        } else if (isfinite(v->valuedouble)) {
            snprintf(num,sizeof(num),"%.17g",v->valuedouble);
        } else {
            b->ok=0;
            return;
        }
        canon_add(b,num);
        return;
    }
    if (cJSON_IsString(v)) {
        canon_string(b,v->valuestring);
        return;
    }
    if (cJSON_IsArray(v)) {
        first=1;
        canon_add(b,"[");
        for (child=v->child;child;child=child->next) {
            if (!first) canon_add(b,",");
            first=0;
            canon_value(b,child,depth+1);
        }
        canon_add(b,"]");
        return;
    }
    if (cJSON_IsObject(v)) {
        canon_object(b,v,depth+1);
        return;
    }
    b->ok=0;
}
/* Whole-file canonical form. Returns a malloc'd NUL-terminated buffer
   (NULL on any failure); the length without the NUL goes to *len_out. */
static char *canon_file(const char *path, size_t *len_out) {
    FILE *file=NULL;
    long size=0;
    char *raw=NULL, *out=NULL;
    size_t got;
    cJSON *root=NULL;
    CanonBuf b={0,0,0,1};
    if (len_out) *len_out=0;
    if (!path || !*path) return NULL;
    file=fopen(path,"rb");
    if (!file) return NULL;
    if (fseek(file,0,SEEK_END)!=0) goto done;
    size=ftell(file);
    if (size<0 || (unsigned long)size>CS_LOCK_MAX_BYTES) goto done;
    if (fseek(file,0,SEEK_SET)!=0) goto done;
    raw=malloc((size_t)size+1);
    if (!raw) goto done;
    got=fread(raw,1,(size_t)size,file);
    if (got!=(size_t)size) goto done;
    raw[got]=0;
    root=cJSON_ParseWithLength(raw,got);
    if (!root || !cJSON_IsObject(root)) goto done;
    canon_value(&b,root,0);
    if (!b.ok) {
        free(b.text);
        b.text=NULL;
    } else if (len_out) {
        *len_out=b.len;
    }
    out=b.text;
done:
    if (file) fclose(file);
    free(raw);
    cJSON_Delete(root);
    return out;
}
int cs_bank_digest(const char *banks_lock_path, const char *gm_lock_path,
    uint8_t out[32]) {
    char *banks=NULL, *gm=NULL;
    size_t banks_len=0, gm_len=0;
    crypto_hash_sha256_state st;
    static const unsigned char sep=0;
    if (!banks_lock_path || !gm_lock_path || !out) return 0;
    banks=canon_file(banks_lock_path,&banks_len);
    if (!banks) return 0;
    gm=canon_file(gm_lock_path,&gm_len);
    if (!gm) {
        free(banks);
        return 0;
    }
    crypto_hash_sha256_init(&st);
    crypto_hash_sha256_update(&st,(const unsigned char *)banks,banks_len);
    crypto_hash_sha256_update(&st,&sep,1);
    crypto_hash_sha256_update(&st,(const unsigned char *)gm,gm_len);
    crypto_hash_sha256_final(&st,out);
    free(banks);
    free(gm);
    return 1;
}
void cs_bank_digest_hex(const uint8_t in[32], char out[65]) {
    static const char digits[]="0123456789abcdef";
    unsigned i;
    if (!in || !out) return;
    for (i=0;i<32;i++) {
        out[2*i]=digits[in[i]>>4];
        out[2*i+1]=digits[in[i]&15];
    }
    out[64]=0;
}
/* Runtime lock-file lookup for installed and dev-tree layouts. The
   installer copies both JSON files under scripts/ (RUNTIME_FILES), so
   an installed tompouce finds them next to its own executable; a dev
   tree has them under the working directory. First complete pair wins;
   0 when neither layout has both files. */
int cs_bank_paths(char *banks, size_t banks_cap, char *gm,
    size_t gm_cap) {
    static const char *bnames[]={"banks.lock.json",
        "gm-webaudiofont.lock.json"};
    char exe[1024], roots[2][1024];
    struct stat st;
    int r, k;
    if (!banks || !banks_cap || !gm || !gm_cap) return 0;
    if (snprintf(roots[0],sizeof(roots[0]),"./scripts")>=
        (int)sizeof(roots[0]))
        return 0;
    roots[1][0]=0;
    {
        ssize_t n=readlink("/proc/self/exe",exe,sizeof(exe)-1);
        if (n>0 && (size_t)n<sizeof(exe)) {
            char *slash;
            exe[n]=0;
            slash=strrchr(exe,'/');
            if (slash) {
                *slash=0;
                if (snprintf(roots[1],sizeof(roots[1]),"%s/../scripts",
                        exe)>=(int)sizeof(roots[1]))
                    roots[1][0]=0;
            }
        }
    }
    for (r=0;r<2;r++) {
        char b[1152], g[1152];
        size_t blen, glen;
        int ok;
        if (!roots[r][0]) continue;
        blen=(size_t)snprintf(b,sizeof(b),"%s/%s",roots[r],bnames[0]);
        glen=(size_t)snprintf(g,sizeof(g),"%s/%s",roots[r],bnames[1]);
        if (blen>=sizeof(b) || glen>=sizeof(g) ||
            blen>=banks_cap || glen>=gm_cap)
            continue;
        ok=stat(b,&st)==0 && S_ISREG(st.st_mode);
        ok=ok && stat(g,&st)==0 && S_ISREG(st.st_mode);
        if (!ok) continue;
        for (k=0;b[k];k++) banks[k]=b[k];
        banks[k]=0;
        for (k=0;g[k];k++) gm[k]=g[k];
        gm[k]=0;
        return 1;
    }
    return 0;
}
/* ---- sealed sample manifest (§11.2) ---- */
#define CS_MANIFEST_MAX_BYTES (1024u*1024u)
#define CS_MANIFEST_MAX_SIZE ((uint64_t)0xffffffffffffull)
static int entry_name_ok(const char *name) {
    size_t i, n;
    if (!name || !(n=strlen(name)) || n>=CS_MANIFEST_NAME_MAX) return 0;
    for (i=0;i<n;i++) {
        unsigned char c=(unsigned char)name[i];
        if (c<0x20 || c==0x7f) return 0;
    }
    return 1;
}
static int hex_val(char c) {
    if (c>='0' && c<='9') return c-'0';
    if (c>='a' && c<='f') return c-'a'+10;
    if (c>='A' && c<='F') return c-'A'+10;
    return -1;
}
static int entry_cmp(const void *a, const void *b) {
    const CsManifestEntry *x=a, *y=b;
    int r=strcmp(x->name,y->name);
    if (r) return r<0?-1:1;
    if (x->idx!=y->idx) return x->idx<y->idx?-1:1;
    r=strcmp(x->url,y->url);
    if (r) return r<0?-1:1;
    r=memcmp(x->sha256,y->sha256,sizeof(x->sha256));
    if (r) return r<0?-1:1;
    if (x->size!=y->size) return x->size<y->size?-1:1;
    return 0;
}
static void canon_u64(CanonBuf *b, uint64_t v) {
    char num[24];
    snprintf(num,sizeof(num),"%llu",(unsigned long long)v);
    canon_add(b,num);
}
static void canon_hex(CanonBuf *b, const uint8_t in[32]) {
    static const char digits[]="0123456789abcdef";
    unsigned i;
    canon_reserve(b,64);
    if (!b->ok) return;
    for (i=0;i<32;i++) {
        b->text[b->len+2*i]=digits[in[i]>>4];
        b->text[b->len+2*i+1]=digits[in[i]&15];
    }
    b->len+=64;
    b->text[b->len]=0;
}
char *cs_manifest_build(const CsManifestEntry *entries, size_t n) {
    CsManifestEntry *sorted=NULL;
    CanonBuf b={0,0,0,1};
    size_t i;
    if (n>CS_MANIFEST_MAX_ENTRIES || (!entries && n)) return NULL;
    if (n) {
        sorted=malloc(n*sizeof(*sorted));
        if (!sorted) return NULL;
        for (i=0;i<n;i++) {
            if (!entry_name_ok(entries[i].name) ||
                entries[i].idx<-1000000 || entries[i].idx>1000000 ||
                !entries[i].url[0] ||
                strlen(entries[i].url)>=CS_MANIFEST_URL_MAX ||
                entries[i].size>CS_MANIFEST_MAX_SIZE) {
                free(sorted);
                return NULL;
            }
            sorted[i]=entries[i];
        }
        qsort(sorted,n,sizeof(*sorted),entry_cmp);
    }
    canon_add(&b,"{\"v\":1,\"entries\":[");
    for (i=0;i<n && b.ok;i++) {
        if (i) canon_add(&b,",");
        canon_add(&b,"{\"name\":");
        canon_string(&b,sorted[i].name);
        canon_add(&b,",\"idx\":");
        {
            char num[16];
            snprintf(num,sizeof(num),"%d",sorted[i].idx);
            canon_add(&b,num);
        }
        canon_add(&b,",\"url\":");
        canon_string(&b,sorted[i].url);
        canon_add(&b,",\"sha256\":\"");
        canon_hex(&b,sorted[i].sha256);
        canon_add(&b,"\",\"size\":");
        canon_u64(&b,sorted[i].size);
        canon_add(&b,"}");
    }
    free(sorted);
    canon_add(&b,"]}");
    if (!b.ok) {
        free(b.text);
        return NULL;
    }
    return b.text;
}
static int parse_sha256(const cJSON *item, uint8_t out[32]) {
    size_t k;
    if (!cJSON_IsString(item) || !item->valuestring) return 0;
    if (strlen(item->valuestring)!=64) return 0;
    for (k=0;k<32;k++) {
        int hi=hex_val(item->valuestring[2*k]);
        int lo=hex_val(item->valuestring[2*k+1]);
        if (hi<0 || lo<0) return 0;
        out[k]=(uint8_t)((hi<<4)|lo);
    }
    return 1;
}
int cs_manifest_parse(const char *json, size_t len, CsManifestEntry *out,
    size_t cap) {
    cJSON *root=NULL, *entries=NULL, *item=NULL;
    size_t n=0, idx=0;
    int count=0;
    if (!json || !len || len>CS_MANIFEST_MAX_BYTES || !out || !cap)
        return -1;
    root=cJSON_ParseWithLength(json,len);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return -1;
    }
    {
        const cJSON *v=cJSON_GetObjectItemCaseSensitive(root,"v");
        if (!cJSON_IsNumber(v) || v->valuedouble!=1.0) {
            cJSON_Delete(root);
            return -1;
        }
    }
    entries=cJSON_GetObjectItemCaseSensitive(root,"entries");
    if (!cJSON_IsArray(entries)) {
        cJSON_Delete(root);
        return -1;
    }
    n=(size_t)cJSON_GetArraySize(entries);
    if (n>CS_MANIFEST_MAX_ENTRIES || n>cap) {
        cJSON_Delete(root);
        return -1;
    }
    cJSON_ArrayForEach(item,entries) {
        const cJSON *name, *id, *url, *sha, *size;
        CsManifestEntry *e;
        if (idx>=cap) {
            cJSON_Delete(root);
            return -1;
        }
        e=&out[idx];
        name=cJSON_GetObjectItemCaseSensitive(item,"name");
        id=cJSON_GetObjectItemCaseSensitive(item,"idx");
        url=cJSON_GetObjectItemCaseSensitive(item,"url");
        sha=cJSON_GetObjectItemCaseSensitive(item,"sha256");
        size=cJSON_GetObjectItemCaseSensitive(item,"size");
        if (!cJSON_IsObject(item) || !cJSON_IsString(name) ||
            !entry_name_ok(name->valuestring) || !cJSON_IsNumber(id) ||
            id->valuedouble!=(double)(int)id->valuedouble ||
            id->valuedouble<-1000000.0 || id->valuedouble>1000000.0 ||
            !cJSON_IsString(url) || !url->valuestring[0] ||
            strlen(url->valuestring)>=CS_MANIFEST_URL_MAX ||
            !parse_sha256(sha,e->sha256) || !cJSON_IsNumber(size) ||
            !isfinite(size->valuedouble) || size->valuedouble<0.0 ||
            size->valuedouble>4503599627370495.0 ||
            size->valuedouble!=floor(size->valuedouble)) {
            cJSON_Delete(root);
            return -1;
        }
        memcpy(e->name,name->valuestring,strlen(name->valuestring)+1);
        e->idx=(int)id->valuedouble;
        memcpy(e->url,url->valuestring,strlen(url->valuestring)+1);
        e->size=(uint64_t)size->valuedouble;
        idx++;
    }
    count=(int)idx;
    cJSON_Delete(root);
    return count;
}
int cs_manifest_hash_file(const char *path, uint8_t out[32],
    uint64_t *size_out) {
    FILE *file=NULL;
    uint64_t total=0;
    crypto_hash_sha256_state st;
    if (size_out) *size_out=0;
    if (!path || !*path || !out) return 0;
    file=fopen(path,"rb");
    if (!file) return 0;
    crypto_hash_sha256_init(&st);
    for (;;) {
        unsigned char chunk[16384];
        size_t got=fread(chunk,1,sizeof(chunk),file);
        if (got) {
            total+= (uint64_t)got;
            crypto_hash_sha256_update(&st,chunk,got);
        }
        if (got<sizeof(chunk)) break;
    }
    if (ferror(file)) {
        fclose(file);
        return 0;
    }
    fclose(file);
    crypto_hash_sha256_final(&st,out);
    if (size_out) *size_out=total;
    return 1;
}
int cs_manifest_check(const CsManifestEntry *entry, const char *path) {
    uint8_t digest[32];
    uint64_t size=0;
    if (!entry) return -1;
    if (!cs_manifest_hash_file(path,digest,&size)) return -1;
    if (size!=entry->size || memcmp(digest,entry->sha256,sizeof(digest)))
        return 0;
    return 1;
}
/* ---- sealed blob map (§11.2 user sounds) ---- */
static int blob_id_ok(const char *id) {
    size_t i, n;
    if (!id || !(n=strlen(id)) || n>=CS_BLOB_ID_MAX) return 0;
    for (i=0;i<n;i++) {
        unsigned char c=(unsigned char)id[i];
        if (!(c>='0' && c<='9') && !(c>='a' && c<='z') &&
            !(c>='A' && c<='Z') && c!='_' && c!='-')
            return 0;
    }
    return 1;
}
static int blob_cmp(const void *a, const void *b) {
    const CsBlobEntry *x=a, *y=b;
    int r=memcmp(x->sha256,y->sha256,sizeof(x->sha256));
    if (r) return r<0?-1:1;
    r=strcmp(x->blob,y->blob);
    if (r) return r<0?-1:1;
    return 0;
}
char *cs_blobmap_build(const CsBlobEntry *entries, size_t n) {
    CsBlobEntry *sorted=NULL;
    CanonBuf b={0,0,0,1};
    size_t i;
    if (n>CS_BLOB_MAX_ENTRIES || (!entries && n)) return NULL;
    if (n) {
        sorted=malloc(n*sizeof(*sorted));
        if (!sorted) return NULL;
        for (i=0;i<n;i++) {
            if (!blob_id_ok(entries[i].blob)) {
                free(sorted);
                return NULL;
            }
            sorted[i]=entries[i];
        }
        qsort(sorted,n,sizeof(*sorted),blob_cmp);
    }
    canon_add(&b,"{\"v\":1,\"blobs\":[");
    for (i=0;i<n && b.ok;i++) {
        if (i) canon_add(&b,",");
        canon_add(&b,"{\"sha256\":\"");
        canon_hex(&b,sorted[i].sha256);
        canon_add(&b,"\",\"blob\":");
        canon_string(&b,sorted[i].blob);
        canon_add(&b,"}");
    }
    free(sorted);
    canon_add(&b,"]}");
    if (!b.ok) {
        free(b.text);
        return NULL;
    }
    return b.text;
}
int cs_blobmap_parse(const char *json, size_t len, CsBlobEntry *out,
    size_t cap) {
    cJSON *root=NULL, *blobs=NULL, *item=NULL;
    size_t n=0, idx=0;
    int count=0;
    if (!json || !len || len>CS_MANIFEST_MAX_BYTES || !out || !cap)
        return -1;
    root=cJSON_ParseWithLength(json,len);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return -1;
    }
    {
        const cJSON *v=cJSON_GetObjectItemCaseSensitive(root,"v");
        if (!cJSON_IsNumber(v) || v->valuedouble!=1.0) {
            cJSON_Delete(root);
            return -1;
        }
    }
    blobs=cJSON_GetObjectItemCaseSensitive(root,"blobs");
    if (!cJSON_IsArray(blobs)) {
        cJSON_Delete(root);
        return -1;
    }
    n=(size_t)cJSON_GetArraySize(blobs);
    if (n>CS_BLOB_MAX_ENTRIES || n>cap) {
        cJSON_Delete(root);
        return -1;
    }
    cJSON_ArrayForEach(item,blobs) {
        const cJSON *sha, *blob;
        CsBlobEntry *e;
        if (idx>=cap) {
            cJSON_Delete(root);
            return -1;
        }
        e=&out[idx];
        sha=cJSON_GetObjectItemCaseSensitive(item,"sha256");
        blob=cJSON_GetObjectItemCaseSensitive(item,"blob");
        if (!cJSON_IsObject(item) ||
            !parse_sha256(sha,e->sha256) || !cJSON_IsString(blob) ||
            !blob_id_ok(blob->valuestring)) {
            cJSON_Delete(root);
            return -1;
        }
        memcpy(e->blob,blob->valuestring,strlen(blob->valuestring)+1);
        idx++;
    }
    count=(int)idx;
    cJSON_Delete(root);
    return count;
}
int cs_blobmap_find(const CsBlobEntry *entries, size_t n,
    const uint8_t sha256[32]) {
    size_t i;
    if (!entries || !sha256) return -1;
    for (i=0;i<n;i++)
        if (!memcmp(entries[i].sha256,sha256,sizeof(entries[i].sha256)))
            return (int)i;
    return -1;
}
