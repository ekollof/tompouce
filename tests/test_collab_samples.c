/* Jam-mode bank-set digest (docs/multiplayer.md §11.2): SHA-256 over the
   canonical form of the two bank lock files. Deterministic across
   formatting (whitespace, key order, number spelling), sensitive to any
   content change, fail-closed on missing/invalid/oversize input. Hermetic
   fixtures only; no network, no engine. */
#include "collab_samples.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sodium.h>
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
    remove(banks);
    remove(gm);
    remove(extra);
    remove(dir);
    puts("collab samples ok");
    return 0;
}
