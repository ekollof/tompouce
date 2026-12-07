/* V11: measure a remote-profile composite compile, the client-side part
   covered by eval_compile_allowance_ms (docs/multiplayer.md §8.7).
   Each slot is evaluated through javascript_compile_slots_ex() with
   js_profile_remote(), so this is the QuickJS path used for a room
   composite, not the optional V8 query worker. */
#include "javascript.h"
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_SLOTS 16
#define MAX_ITER 9
static const char *const slot_code[]={
    "$: s(\"bd*4, [~ hh]*2, ~ sn:2\").gain(0.8)\n",
    "$: note(\"c3 e3 g3 b3\").s(\"sawtooth\").lpf(1200)\n",
    "$: note(\"<[c3,e3,g3] [f3,a3,c4]>\").s(\"triangle\").room(0.3)\n",
    "$: n(\"0 2 4 6\").scale(\"C:minor\").s(\"sine\")\n",
    "$: note(\"c2 eb2 g2\").s(\"sine\").attack(0.01).release(0.2)\n",
    "$: s(\"hh*8\").gain(\"<.2 .4 .3 .5>\")\n",
    "$: note(\"g4 a4 b4 d5\").s(\"triangle\").delay(0.2)\n",
    "$: note(\"c3\").s(\"sine\").pan(\"-0.4\")\n",
    "$: note(\"e3\").s(\"sine\").pan(\"0.4\")\n",
    "$: note(\"g3\").s(\"sine\").room(0.5)\n",
    "$: s(\"bd:2*2\").gain(0.6)\n",
    "$: note(\"<c4 e4 g4>\").s(\"sawtooth\").lpf(\"<800 1600 2400>\")\n",
    "$: note(\"a3 c4 e4\").s(\"triangle\").release(0.3)\n",
    "$: s(\"[~ cp]*2\").gain(0.3)\n",
    "$: note(\"f3 a3 c4\").s(\"sine\").attack(0.02)\n",
    "$: note(\"d3 f3 a3\").s(\"sine\").release(0.4)\n"
};
static double now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC,&ts)!=0) return 0.0;
    return (double)ts.tv_sec*1000.0+(double)ts.tv_nsec/1e6;
}
static int cmp_double(const void *a, const void *b) {
    double x=*(const double *)a, y=*(const double *)b;
    return x<y?-1:x>y?1:0;
}
static int run_once(int nslots, double *out, char *err, size_t errlen) {
    CollabSlotText slots[MAX_SLOTS];
    JsProfile profile=js_profile_remote();
    cJSON *metadata=NULL;
    JsProgram *program;
    double start, elapsed;
    int i;
    if (nslots<1 || nslots>MAX_SLOTS) return 0;
    for (i=0;i<nslots;i++) {
        slots[i].slot=i+1;
        slots[i].text=slot_code[i%((int)(sizeof(slot_code)/
            sizeof(slot_code[0])))];
    }
    start=now_ms();
    program=javascript_compile_slots_ex(slots,nslots,120.0,NULL,&profile,0,
        &metadata,err,errlen);
    elapsed=now_ms()-start;
    if (!program) {
        if (metadata) cJSON_Delete(metadata);
        return 0;
    }
    javascript_free(program);
    if (metadata) cJSON_Delete(metadata);
    *out=elapsed;
    return 1;
}
int main(void) {
    const int counts[]={1,4,8,16};
    int c, i;
    char err[256]="";
    printf("remote-profile composite compile (QuickJS, bpm=120)\n");
    for (c=0;c<(int)(sizeof(counts)/sizeof(counts[0]));c++) {
        double samples[MAX_ITER];
        int n=0;
        /* One untimed warm-up plus measured runs. */
        if (!run_once(counts[c],&samples[0],err,sizeof(err))) {
            fprintf(stderr,"compile failed for %d slots: %s\n",counts[c],
                err[0]?err:"no reason");
            return 1;
        }
        for (i=0;i<5;i++) {
            if (!run_once(counts[c],&samples[n],err,sizeof(err))) {
                fprintf(stderr,"compile failed for %d slots: %s\n",
                    counts[c],err[0]?err:"no reason");
                return 1;
            }
            n++;
        }
        qsort(samples,(size_t)n,sizeof(samples[0]),cmp_double);
        printf("%2d slot%s  min=%7.2f ms  median=%7.2f ms  p95=%7.2f ms  "
            "max=%7.2f ms\n",counts[c],counts[c]==1?" ":"s",samples[0],
            samples[n/2],samples[(n*95)/100],samples[n-1]);
        if (samples[(n*95)/100]>=350.0)
            printf("  WARNING: p95 exceeds the 350 ms compile allowance\n");
    }
    printf("budget=350 ms (eval_compile_allowance_ms); "
        "compiled outside the audio callback\n");
    return 0;
}
