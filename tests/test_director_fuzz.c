/* Bounded-memory frame-level fuzz/load for the director session layer.
   The real director limits are compile-time; this target lowers them so
   the test can prove the caps without allocating 64 MiB per connection:
   64 sessions, 64 KiB queued per connection. Random mutated control and
   binary frames go through the same director_session_receive() path as
   live WebSocket frames. Default 100k frames; set TOMPOUCE_FUZZ_SECONDS
   for the long 30-minute soak. */
#include <assert.h>
#include <libwebsockets.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#define DIRECTOR_SESSIONS_MAX 64
#define DIRECTOR_SESSION_TX_MAX (64u*1024u)
static uint64_t writable_calls;
static int test_writable(struct lws *wsi) {
    (void)wsi;
    writable_calls++;
    return 0;
}
#define lws_callback_on_writable(wsi) test_writable(wsi)
/* The fuzzer intentionally rejects most frames; keep ctest output quiet. */
void director_log(const char *fmt, ...) {
    (void)fmt;
}
#include "../director/session.c"
#define FRAME_MAX 4096
static uint64_t rng_state=0x9e3779b97f4a7c15ULL;
static uint32_t rnd(void) {
    rng_state^=rng_state>>12;
    rng_state^=rng_state<<25;
    rng_state^=rng_state>>27;
    return (uint32_t)((rng_state*2685821657736338717ULL)>>32);
}
static long maxrss_kb(void) {
#if defined(__linux__)
    struct rusage usage;
    assert(getrusage(RUSAGE_SELF,&usage)==0);
    return usage.ru_maxrss;
#else
    return 0;
#endif
}
static double now_seconds(void) {
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC,&ts)==0);
    return (double)ts.tv_sec+(double)ts.tv_nsec/1e9;
}
static void feed(DirectorSession *session, const void *data, size_t len,
    int binary, int first, int final, const DirectorConfig *config) {
    /* Keep the fuzzer in the parser/dispatch paths instead of the
       per-session rate buckets. */
    session->bucket.ctrl_tokens=1000000000.0;
    session->bucket.bin_tokens=1000000000.0;
    session->bucket.bucket_us=0;
    director_session_receive(session,(const uint8_t *)data,len,binary,
        first,final,config);
}
static void hello(DirectorSession *session, const DirectorConfig *config) {
    static const char text[]="{\"t\":\"hello\",\"proto\":[1],"
        "\"caps\":[\"e2e\"]}";
    feed(session,text,sizeof(text)-1,0,1,1,config);
}
static void mutate(const char *seed, char *out, size_t cap, size_t *outlen) {
    size_t len=strlen(seed);
    unsigned changes=1+(rnd()%4);
    if (len>=cap) len=cap-1;
    memcpy(out,seed,len);
    while (changes--) {
        unsigned op=rnd()%3;
        if (op==0 && len) {
            out[rnd()%len]=(char)(rnd()&0xff);
        } else if (op==1 && len) {
            len=rnd()%(len+1);
        } else if (len+1<cap) {
            size_t at=rnd()%(len+1);
            memmove(out+at+1,out+at,len-at);
            out[at]=(char)(rnd()&0xff);
            len++;
        }
    }
    *outlen=len;
}
int main(void) {
    static const char *seeds[]={
        "{\"t\":\"hello\",\"proto\":[1],\"caps\":[\"e2e\"]}",
        "{\"t\":\"auth\",\"id\":1,\"room\":\"aaaaaaaaaaaaaaaaaaaaaaaaaa\","
        "\"pk\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\","
        "\"sig\":\"AAAA\",\"owner\":true}",
        "{\"t\":\"join\",\"room\":\"aaaaaaaaaaaaaaaaaaaaaaaaaa\","
        "\"profile\":\"e30\"}",
        "{\"t\":\"ping\",\"t0\":1}",
        "{\"t\":\"ping_req\",\"d0\":1}",
        "{\"t\":\"eval_req\",\"slot\":0,\"enc\":\"AAAA\"}",
        "{\"t\":\"sealed_msg\",\"enc\":\"AAAA\"}",
        "{\"t\":\"slot_create\",\"slot\":1,\"slot_name\":\"AAAA\"}",
        "{\"t\":\"room_update\",\"locked\":true}",
        "{\"t\":\"member_ban\",\"member\":2,\"kcert\":\"AAAA\"}",
        "{\"t\":\"rekey\",\"epoch\":2,\"entries\":[],\"osig\":\"AAAA\"}",
        "{\"t\":\"invite_create\",\"invite_id\":\"aaaa\",\"ipk\":\"AAAA\"}"
    };
    DirectorConfig config;
    DirectorSession *clients[DIRECTOR_SESSIONS_MAX];
    char frame[FRAME_MAX];
    unsigned i;
    uint64_t frames=100000;
    double seconds=0.0, started;
    unsigned long text_frames=0, binary_frames=0;
    int queue_capped=0;
    long rss_before, rss_after;
    const char *env;
    memset(&config,0,sizeof(config));
    config.server_name="tompouce-director";
    config.server_version=DIRECTOR_VERSION;
    director_sessions_init();
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        clients[i]=director_session_create(NULL);
        assert(clients[i]);
        hello(clients[i],&config);
    }
    assert(director_session_count()==DIRECTOR_SESSIONS_MAX);
    assert(director_session_create(NULL)==NULL);
    assert(director_session_capacity()==DIRECTOR_SESSIONS_MAX);
    rss_before=maxrss_kb();
    env=getenv("TOMPOUCE_FUZZ_FRAMES");
    if (env && *env) frames=strtoull(env,NULL,10);
    env=getenv("TOMPOUCE_FUZZ_SECONDS");
    if (env && *env) seconds=strtod(env,NULL);
    started=now_seconds();
    for (uint64_t n=0;seconds>0.0?now_seconds()-started<seconds:n<frames;
            n++) {
        DirectorSession *session=clients[rnd()%DIRECTOR_SESSIONS_MAX];
        size_t len;
        if (rnd()%5==0) {
            len=rnd()%FRAME_MAX;
            for (size_t k=0;k<len;k++) frame[k]=(char)(rnd()&0xff);
            feed(session,frame,len,1,1,1,&config);
            binary_frames++;
        } else {
            mutate(seeds[rnd()%(sizeof(seeds)/sizeof(seeds[0]))],
                frame,sizeof(frame),&len);
            if ((rnd()%10)==0 && len>1) {
                size_t cut=len/2;
                feed(session,frame,cut,0,1,0,&config);
                feed(session,frame+cut,len-cut,0,0,1,&config);
            } else {
                feed(session,frame,len,0,1,1,&config);
            }
            text_frames++;
        }
        if ((n&0xffff)==0) {
            unsigned idx=rnd()%DIRECTOR_SESSIONS_MAX;
            for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
                assert(clients[i]->tx_bytes<=DIRECTOR_SESSION_TX_MAX);
                if (clients[i]->tx_failed) queue_capped=1;
            }
            director_session_free(clients[idx]);
            clients[idx]=director_session_create(NULL);
            assert(clients[idx]);
            hello(clients[idx],&config);
        }
    }
    rss_after=maxrss_kb();
    for (i=0;i<DIRECTOR_SESSIONS_MAX;i++) {
        assert(clients[i]->tx_bytes<=DIRECTOR_SESSION_TX_MAX);
        if (clients[i]->tx_failed) queue_capped=1;
        director_session_free(clients[i]);
    }
    assert(director_session_count()==0);
    assert(writable_calls>0);
    assert(queue_capped);
    if (rss_before>0) {
        /* 64 live session buffers plus parse/queue peaks; this is a
           high-water bound, not a target. */
        assert(rss_after-rss_before<64*1024);
    }
    printf("director fuzz ok: %.0f frames/s text=%lu binary=%lu rss_delta=%ld KiB\n",
        (double)(text_frames+binary_frames)/(now_seconds()-started),
        text_frames,binary_frames,rss_after-rss_before);
    return 0;
}
