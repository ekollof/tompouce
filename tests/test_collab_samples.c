/* Jam-mode bank-set digest (docs/multiplayer.md §11.2): SHA-256 over the
   canonical form of the two bank lock files. Deterministic across
   formatting (whitespace, key order, number spelling), sensitive to any
   content change, fail-closed on missing/invalid/oversize input. Hermetic
   fixtures only; no network, no engine. */
#include "collab_samples.h"
#include "websamp.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sodium.h>
#include <unistd.h>
static void write_file(const char *path, const char *text) {
    FILE *f=fopen(path,"wb");
    assert(f!=NULL);
    assert(fwrite(text,1,strlen(text),f)==strlen(text));
    assert(fclose(f)==0);
}
static void write_bytes(const char *path, size_t n, char fill) {
    FILE *f=fopen(path,"wb");
    size_t i;
    assert(f!=NULL);
    for (i=0;i<n;i++) fputc(fill,f);
    assert(fclose(f)==0);
}
static void write_wav(const char *path) {
    static const unsigned char wav[]={
        'R','I','F','F',44,0,0,0,'W','A','V','E','f','m','t',' ',
        16,0,0,0,1,0,1,0,68,172,0,0,136,88,1,0,2,0,16,0,
        'd','a','t','a',8,0,0,0,0,32,0,192,0,16,0,48};
    FILE *f=fopen(path,"wb");
    assert(f!=NULL);
    assert(fwrite(wav,1,sizeof(wav),f)==sizeof(wav));
    assert(fclose(f)==0);
}
/* Small lock-shaped fixtures (same schema as the scripts lock files). */
static const char banks_a[]=
    "{\n  \"version\": 1,\n  \"sources\": {\n"
    "    \"dirt\": {\n      \"repo\": \"tidalcycles/Dirt-Samples\",\n"
    "      \"commit\": \"c74fc80f8de6038f6a33648ffef5ac00a07ad402\",\n"
    "      \"credits\": [\"bass1/_readme_and_license.txt\"]\n    },\n"
    "    \"dough\": {\n      \"repo\": \"felixroos/dough-samples\",\n"
    "      \"commit\": \"9eacfc86ec4393e68a463ff52b01c19cfaa77f38\",\n"
    "      \"credits\": [\"README.md\"]\n    }\n  }\n}\n";
static const char banks_reordered[]=
    "{\"sources\":{\"dough\":{\"credits\":[\"README.md\"],"
    "\"commit\":\"9eacfc86ec4393e68a463ff52b01c19cfaa77f38\","
    "\"repo\":\"felixroos/dough-samples\"},"
    "\"dirt\":{\"credits\":[\"bass1/_readme_and_license.txt\"],"
    "\"commit\":\"c74fc80f8de6038f6a33648ffef5ac00a07ad402\","
    "\"repo\":\"tidalcycles/Dirt-Samples\"}},\"version\":1.0}";
static const char banks_changed[]=
    "{\"version\":1,\"sources\":{"
    "\"dirt\":{\"repo\":\"tidalcycles/Dirt-Samples\","
    "\"commit\":\"0000000000000000000000000000000000000000\","
    "\"credits\":[\"bass1/_readme_and_license.txt\"]},"
    "\"dough\":{\"repo\":\"felixroos/dough-samples\","
    "\"commit\":\"9eacfc86ec4393e68a463ff52b01c19cfaa77f38\","
    "\"credits\":[\"README.md\"]}}}";
static const char gm_a[]=
    "{\"version\":1,\"source\":{\"repo\":\"felixroos/webaudiofontdata\","
    "\"commit\":\"23ca907d4370a04fd89ca483a92915e4d6159ab9\"},"
    "\"packs\":[{\"name\":\"gm_accordion\","
    "\"sha256\":\"16f98d1e6ec1db8fe5c4d64d7516ca317c79d7cd08041447\"}]}";
static const char gm_changed[]=
    "{\"version\":1,\"source\":{\"repo\":\"felixroos/webaudiofontdata\","
    "\"commit\":\"23ca907d4370a04fd89ca483a92915e4d6159ab9\"},"
    "\"packs\":[{\"name\":\"gm_accordion\","
    "\"sha256\":\"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff\"}]}";
int main(void) {
    char dir[]="/tmp/tompouce-bank-digest-XXXXXX";
    char banks[256], gm[256], extra[256];
    uint8_t d1[32], d2[32], d3[32];
    char hex[65];
    unsigned i, diff;
    assert(sodium_init()>=0);
    assert(mkdtemp(dir)!=NULL);
    assert((size_t)snprintf(banks,sizeof(banks),"%s/banks.json",dir)<
        sizeof(banks));
    assert((size_t)snprintf(gm,sizeof(gm),"%s/gm.json",dir)<sizeof(gm));
    assert((size_t)snprintf(extra,sizeof(extra),"%s/extra.json",dir)<
        sizeof(extra));
    write_file(banks,banks_a);
    write_file(gm,gm_a);
    /* Baseline digests. */
    assert(cs_bank_digest(banks,gm,d1)==1);
    assert(cs_bank_digest(banks,gm,d2)==1);
    assert(!memcmp(d1,d2,sizeof(d1)) && "digest deterministic");
    cs_bank_digest_hex(d1,hex);
    assert(strlen(hex)==64 && strspn(hex,"0123456789abcdef")==64);
    printf("bank digest ok (%s)\n",hex);
    /* Formatting-only variants hash identically: reordered keys, no
       whitespace, 1 vs 1.0 number spelling. */
    write_file(banks,banks_reordered);
    assert(cs_bank_digest(banks,gm,d2)==1);
    assert(!memcmp(d1,d2,sizeof(d1)) && "formatting does not matter");
    printf("bank digest canonical ok\n");
    /* Any content change flips the digest (avalanche sanity included). */
    write_file(banks,banks_changed);
    assert(cs_bank_digest(banks,gm,d3)==1);
    assert(memcmp(d1,d3,sizeof(d1)) && "commit change matters");
    write_file(banks,banks_a);
    write_file(gm,gm_changed);
    assert(cs_bank_digest(banks,gm,d3)==1);
    assert(memcmp(d1,d3,sizeof(d1)) && "pack hash change matters");
    diff=0;
    for (i=0;i<32;i++) {
        unsigned v=(unsigned)(d1[i]^d3[i]);
        while (v) {
            diff+=v&1u;
            v>>=1;
        }
    }
    assert(diff>64 && "single change avalanches");
    printf("bank digest sensitivity ok (%u bits flip)\n",diff);
    /* Fail closed: missing files, invalid JSON, non-object roots,
       oversize input (the >1 MiB body is all one line of digits). */
    assert(cs_bank_digest("/nonexistent/banks.json",gm,d2)==0);
    assert(cs_bank_digest(banks,"/nonexistent/gm.json",d2)==0);
    assert(cs_bank_digest(NULL,gm,d2)==0);
    assert(cs_bank_digest(banks,NULL,d2)==0);
    assert(cs_bank_digest(banks,gm,NULL)==0);
    write_file(extra,"[1,2,3]");
    assert(cs_bank_digest(extra,gm,d2)==0 && "array root rejected");
    write_file(extra,"{\"a\":1,");
    assert(cs_bank_digest(extra,gm,d2)==0 && "truncated rejected");
    write_file(extra,"{\"a\":{}");
    assert(cs_bank_digest(extra,gm,d2)==0 && "unbalanced rejected");
    write_bytes(extra,1024u*1024u+16,'9');
    assert(cs_bank_digest(extra,gm,d2)==0 && "oversize rejected");
    /* Deep nesting fails closed instead of recursing the C stack. */
    {
        FILE *f=fopen(extra,"wb");
        size_t k;
        assert(f!=NULL);
        for (k=0;k<200;k++) fputc('[',f);
        for (k=0;k<200;k++) fputc(']',f);
        assert(fclose(f)==0);
        assert(cs_bank_digest(extra,gm,d2)==0 && "deep nesting rejected");
    }
    /* Sealed manifest: build/parse round-trips, ordering, strictness. */
    {
        CsManifestEntry in[3], out[4];
        char *json;
        int n;
        memset(in,0,sizeof(in));
        strcpy(in[0].name,"bd");
        in[0].idx=3;
        strcpy(in[0].url,"https://example.invalid/bd3.wav");
        memset(in[0].sha256,0x11,sizeof(in[0].sha256));
        in[0].size=1234;
        strcpy(in[1].name,"bd");
        in[1].idx=1;
        strcpy(in[1].url,"https://example.invalid/bd1.wav");
        memset(in[1].sha256,0x22,sizeof(in[1].sha256));
        in[1].size=4321;
        strcpy(in[2].name,"sd");
        in[2].idx=0;
        strcpy(in[2].url,"https://example.invalid/sd0.wav");
        memset(in[2].sha256,0x33,sizeof(in[2].sha256));
        in[2].size=99;
        json=cs_manifest_build(in,3);
        assert(json!=NULL);
        /* Sorted by (name, idx): bd:1 before bd:3 before sd:0. */
        assert(strstr(json,"\"name\":\"bd\",\"idx\":1")!=NULL);
        assert(strstr(json,"\"name\":\"bd\",\"idx\":1")<
            strstr(json,"\"name\":\"bd\",\"idx\":3"));
        assert(strstr(json,"\"name\":\"bd\",\"idx\":3")<
            strstr(json,"\"name\":\"sd\""));
        n=cs_manifest_parse(json,strlen(json),out,4);
        assert(n==3);
        assert(!strcmp(out[0].name,"bd") && out[0].idx==1 &&
            !strcmp(out[0].url,"https://example.invalid/bd1.wav") &&
            out[0].size==4321 && out[0].sha256[0]==0x22);
        assert(!strcmp(out[2].name,"sd") && out[2].idx==0);
        /* Identical entries rebuild to identical bytes. */
        {
            char *json2=cs_manifest_build(out,3);
            assert(json2!=NULL && !strcmp(json,json2));
            free(json2);
        }
        free(json);
        /* Empty manifest round-trips. */
        json=cs_manifest_build(NULL,0);
        assert(json!=NULL && !strcmp(json,"{\"v\":1,\"entries\":[]}"));
        assert(cs_manifest_parse(json,strlen(json),out,4)==0);
        free(json);
        /* Strict parse rejects: wrong version, missing fields, bad hex,
           bad numbers, oversize array, truncated input. */
        assert(cs_manifest_parse(
            "{\"v\":2,\"entries\":[]}",20,out,4)==-1);
        assert(cs_manifest_parse(
            "{\"v\":1}",9,out,4)==-1);
        assert(cs_manifest_parse(
            "{\"v\":1,\"entries\":[{\"name\":\"\"}]}",30,out,4)==-1);
        assert(cs_manifest_parse(
            "{\"v\":1,\"entries\":[{\"name\":\"bd\",\"idx\":1,"
            "\"url\":\"u\",\"sha256\":\"zz\",\"size\":1}]}",
            80,out,4)==-1);
        assert(cs_manifest_parse(
            "{\"v\":1,\"entries\":[{\"name\":\"bd\",\"idx\":1.5,"
            "\"url\":\"u\",\"sha256\":\""
            "1111111111111111111111111111111111111111111111111111111111111111"
            "\",\"size\":1}]}",200,out,4)==-1);
        /* Over the entry cap and past the output cap both fail. */
        {
            static char big[4*1024*1024];
            size_t at=0;
            strcpy(big,"{\"v\":1,\"entries\":[");
            at=strlen(big);
            while (at+80<sizeof(big)-4) {
                int w=snprintf(big+at,sizeof(big)-at,
                    "%s{\"name\":\"n\",\"idx\":0,\"url\":\"u\",\"sha256\":\""
                    "0000000000000000000000000000000000000000000000000000000000000000"
                    "\",\"size\":1}",
                    at>22?",":"");
                if (w<=0) break;
                at+=(size_t)w;
            }
            strcpy(big+at,"]}");
            assert(cs_manifest_parse(big,strlen(big),out,4)==-1);
        }
        {
            /* 300 small entries stay under the byte cap but break the
               256-entry cap. */
            static char many[64*1024];
            size_t at=0;
            int k, first=1;
            strcpy(many,"{\"v\":1,\"entries\":[");
            at=strlen(many);
            for (k=0;k<300;k++) {
                int w=snprintf(many+at,sizeof(many)-at,
                    "%s{\"name\":\"n%d\",\"idx\":%d,\"url\":\"u\",\"sha256\":\""
                    "0000000000000000000000000000000000000000000000000000000000000000"
                    "\",\"size\":1}",
                    first?"":",",k,k);
                first=0;
                if (w<=0 || (size_t)w>=sizeof(many)-at) break;
                at+=(size_t)w;
            }
            strcat(many,"]}");
            assert(k==300);
            assert(cs_manifest_parse(many,strlen(many),out,300)==-1);
        }
        printf("sample manifest build/parse ok\n");
    }
    /* Sealed blob map: sha256→blob id round-trips, ordering, strictness,
       lookup. Blob ids are short URL-safe tokens minted by the director;
       content/bytes live in the ciphertext store, never in this record. */
    {
        CsBlobEntry in[3], out[4];
        char *json;
        int n;
        memset(in,0,sizeof(in));
        memset(in[0].sha256,0x33,sizeof(in[0].sha256));
        strcpy(in[0].blob,"zz9-top");
        memset(in[1].sha256,0x11,sizeof(in[1].sha256));
        strcpy(in[1].blob,"a01");
        memset(in[2].sha256,0x11,sizeof(in[2].sha256));
        strcpy(in[2].blob,"a02");
        json=cs_blobmap_build(in,3);
        assert(json!=NULL);
        /* Sorted by sha256, then blob: 11/a01 before 11/a02 before 33. */
        assert(strstr(json,"\"blob\":\"a01\"")!=NULL);
        assert(strstr(json,"\"blob\":\"a01\"")<
            strstr(json,"\"blob\":\"a02\""));
        assert(strstr(json,"\"blob\":\"a02\"")<
            strstr(json,"\"blob\":\"zz9-top\""));
        n=cs_blobmap_parse(json,strlen(json),out,4);
        assert(n==3);
        assert(out[0].sha256[0]==0x11 && !strcmp(out[0].blob,"a01"));
        assert(out[1].sha256[0]==0x11 && !strcmp(out[1].blob,"a02"));
        assert(out[2].sha256[0]==0x33 && !strcmp(out[2].blob,"zz9-top"));
        /* Identical entries rebuild to identical bytes. */
        {
            char *json2=cs_blobmap_build(out,3);
            assert(json2!=NULL && !strcmp(json,json2));
            free(json2);
        }
        free(json);
        /* Empty map round-trips. */
        json=cs_blobmap_build(NULL,0);
        assert(json!=NULL && !strcmp(json,"{\"v\":1,\"blobs\":[]}"));
        assert(cs_blobmap_parse(json,strlen(json),out,4)==0);
        free(json);
        /* Lookup: first index wins, misses read -1, NULL is safe. */
        assert(cs_blobmap_find(out,0,in[1].sha256)==-1);
        {
            uint8_t want[32];
            memset(want,0x11,sizeof(want));
            assert(cs_blobmap_find(in,3,want)==1);
            memset(want,0x33,sizeof(want));
            assert(cs_blobmap_find(in,3,want)==0);
            memset(want,0x44,sizeof(want));
            assert(cs_blobmap_find(in,3,want)==-1);
            assert(cs_blobmap_find(NULL,3,want)==-1);
            assert(cs_blobmap_find(in,3,NULL)==-1);
        }
        /* Build rejects empty, oversize and non-token blob ids. */
        {
            CsBlobEntry bad;
            char longid[CS_BLOB_ID_MAX+8];
            memset(&bad,0,sizeof(bad));
            memset(bad.sha256,0x55,sizeof(bad.sha256));
            bad.blob[0]=0;
            assert(cs_blobmap_build(&bad,1)==NULL);
            strcpy(bad.blob,"a/b");
            assert(cs_blobmap_build(&bad,1)==NULL);
            strcpy(bad.blob,"a b");
            assert(cs_blobmap_build(&bad,1)==NULL);
            memset(longid,'a',sizeof(longid)-1);
            longid[sizeof(longid)-1]=0;
            assert(strlen(longid)>=CS_BLOB_ID_MAX);
            memcpy(bad.blob,longid,CS_BLOB_ID_MAX);
            assert(cs_blobmap_build(&bad,1)==NULL);
            assert(cs_blobmap_build(in,CS_BLOB_MAX_ENTRIES+1)==NULL);
            assert(cs_blobmap_build(NULL,2)==NULL);
        }
        /* Strict parse rejects: wrong version, missing array, bad hex,
           empty/bad/oversize blob ids, truncated input. */
        assert(cs_blobmap_parse("{\"v\":2,\"blobs\":[]}",20,out,4)==-1);
        assert(cs_blobmap_parse("{\"v\":1}",9,out,4)==-1);
        assert(cs_blobmap_parse(
            "{\"v\":1,\"blobs\":[{\"sha256\":\"11",30,out,4)==-1);
        assert(cs_blobmap_parse(
            "{\"v\":1,\"blobs\":[{\"sha256\":\"zz\"}]}",30,out,4)==-1);
        assert(cs_blobmap_parse(
            "{\"v\":1,\"blobs\":[{\"sha256\":\""
            "1111111111111111111111111111111111111111111111111111111111111111"
            "\",\"blob\":\"\"}]}",100,out,4)==-1);
        assert(cs_blobmap_parse(
            "{\"v\":1,\"blobs\":[{\"sha256\":\""
            "1111111111111111111111111111111111111111111111111111111111111111"
            "\",\"blob\":\"a/b\"}]}",100,out,4)==-1);
        {
            char over[256];
            int w=snprintf(over,sizeof(over),
                "{\"v\":1,\"blobs\":[{\"sha256\":\""
                "2222222222222222222222222222222222222222222222222222222222222222"
                "\",\"blob\":\"");
            size_t at=(size_t)w, k;
            assert(w>0 && (size_t)w<sizeof(over));
            for (k=0;k<CS_BLOB_ID_MAX;k++) over[at++]='b';
            assert(at+4<sizeof(over));
            strcpy(over+at,"\"}]}");
            assert(cs_blobmap_parse(over,strlen(over),out,4)==-1);
        }
        /* Over the entry cap and past the output cap both fail. */
        {
            static char big[4*1024*1024];
            size_t at=0;
            strcpy(big,"{\"v\":1,\"blobs\":[");
            at=strlen(big);
            while (at+110<sizeof(big)-4) {
                int w=snprintf(big+at,sizeof(big)-at,
                    "%s{\"sha256\":\""
                    "0000000000000000000000000000000000000000000000000000000000000000"
                    "\",\"blob\":\"b%u\"}",
                    at>18?",":"",(unsigned)at);
                if (w<=0) break;
                at+=(size_t)w;
            }
            strcpy(big+at,"]}");
            assert(cs_blobmap_parse(big,strlen(big),out,4)==-1);
        }
        {
            /* 300 small entries stay under the byte cap but break the
               256-entry cap. */
            static char many[64*1024];
            size_t at=0;
            int k, first=1;
            strcpy(many,"{\"v\":1,\"blobs\":[");
            at=strlen(many);
            for (k=0;k<300;k++) {
                int w=snprintf(many+at,sizeof(many)-at,
                    "%s{\"sha256\":\""
                    "0000000000000000000000000000000000000000000000000000000000000000"
                    "\",\"blob\":\"e%d\"}",
                    first?"":",",k);
                first=0;
                if (w<=0 || (size_t)w>=sizeof(many)-at) break;
                at+=(size_t)w;
            }
            strcat(many,"]}");
            assert(k==300);
            assert(cs_blobmap_parse(many,strlen(many),out,300)==-1);
        }
        printf("blob map build/parse ok\n");
    }
    /* Per-file hashing and match/mismatch/missing verdicts. */
    {
        CsManifestEntry e;
        uint8_t digest[32];
        uint64_t size=0;
        char fpath[256], gpath[256];
        FILE *f;
        int r;
        assert((size_t)snprintf(fpath,sizeof(fpath),"%s/blob.bin",dir)<
            sizeof(fpath));
        assert((size_t)snprintf(gpath,sizeof(gpath),"%s/blob2.bin",dir)<
            sizeof(gpath));
        f=fopen(fpath,"wb");
        assert(f!=NULL);
        assert(fwrite("wave-bytes-0123456789",1,20,f)==20);
        assert(fclose(f)==0);
        assert(cs_manifest_hash_file(fpath,digest,&size)==1);
        assert(size==20);
        memset(&e,0,sizeof(e));
        strcpy(e.name,"bd");
        e.idx=0;
        strcpy(e.url,"https://example.invalid/bd0.wav");
        memcpy(e.sha256,digest,sizeof(digest));
        e.size=20;
        assert(cs_manifest_check(&e,fpath)==1 && "identical file matches");
        f=fopen(fpath,"r+b");
        assert(f!=NULL);
        assert(fseek(f,0,SEEK_SET)==0);
        assert(fputc('W',f)=='W');
        assert(fclose(f)==0);
        assert(cs_manifest_check(&e,fpath)==0 && "one byte flips");
        e.size=21;
        f=fopen(gpath,"wb");
        assert(f!=NULL);
        assert(fwrite("wave-bytes-0123456789!",1,21,f)==21);
        assert(fclose(f)==0);
        assert(cs_manifest_hash_file(gpath,digest,&size)==1);
        memcpy(e.sha256,digest,sizeof(digest));
        assert(cs_manifest_check(&e,gpath)==1 && "size tracked too");
        assert(cs_manifest_check(&e,"/nonexistent/blob.bin")==-1);
        assert(cs_manifest_check(NULL,fpath)==-1);
        assert(cs_manifest_hash_file("/nonexistent/blob.bin",digest,&size)
            ==0);
        r=remove(fpath);
        assert(r==0);
        assert(remove(gpath)==0);
        printf("sample manifest verify ok\n");
    }
    /* Explicit sample snapshot for the producer side of §11.2: only
       entries with a present, magic-checked cache file are included. */
    {
        char home[]="/tmp/tompouce-manifest-home-XXXXXX";
        char cache[512], web[512], tompouce[512], dotcache[512];
        char *old_home=getenv("HOME")?strdup(getenv("HOME")):NULL;
        const char *url="https://example.invalid/manifest0.wav";
        CsManifestEntry entries[4];
        uint8_t digest[32];
        uint64_t size=0;
        int n;
        assert(mkdtemp(home)!=NULL);
        assert(setenv("HOME",home,1)==0);
        assert(websamp_cache_path_for_url(url,cache,sizeof(cache))==1);
        write_wav(cache);
        websamp_load_arguments(
            "[[{\"bd\":\"https://example.invalid/manifest0.wav\"}]]");
        n=websamp_manifest_entries(entries,4);
        assert(n==1);
        assert(!strcmp(entries[0].name,"bd") && entries[0].idx==0);
        assert(!strcmp(entries[0].url,url));
        assert(cs_manifest_hash_file(cache,digest,&size)==1);
        assert(entries[0].size==size);
        assert(!memcmp(entries[0].sha256,digest,32));
        assert(websamp_manifest_entries(entries,0)==-1);
        websamp_load_arguments(
            "[[{\"bd\":\"https://example.invalid/missing.wav\"}]]");
        assert(websamp_manifest_entries(entries,4)==0);
        if (old_home) assert(setenv("HOME",old_home,1)==0);
        else assert(unsetenv("HOME")==0);
        free(old_home);
        assert(snprintf(web,sizeof(web),"%s/.cache/tompouce/web",home)<
            (int)sizeof(web));
        assert(snprintf(tompouce,sizeof(tompouce),"%s/.cache/tompouce",
            home)<(int)sizeof(tompouce));
        assert(snprintf(dotcache,sizeof(dotcache),"%s/.cache",home)<
            (int)sizeof(dotcache));
        remove(cache);
        rmdir(web);
        rmdir(tompouce);
        rmdir(dotcache);
        rmdir(home);
    }
    remove(banks);
    remove(gm);
    remove(extra);
    remove(dir);
    puts("collab samples ok");
    return 0;
}