#include "collab_samples.h"
#include <cjson/cJSON.h>
#include <math.h>
#include <sodium.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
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
