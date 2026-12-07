/* Jam-mode M2 client flow against a real director: Alice joins via the
   public collab API (auth, sealed profile, joined/synced verify, replay),
   sends evals, and applies them plus Bob's; Bob is a minimal scripted
   client that checks the broadcast, the ack relay, the drop path for
   bogus seals and the duplicate-seq gate. One audio engine (Alice's);
   Bob never touches collab.c state. */
#include <assert.h>
#include <curl/curl.h>
#include <errno.h>
#include <ftw.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "../src/audio.c"
#include "../src/scheduler.c"
#include "collab.h"
#include "common.h"
#include "collab_crypto.h"
#include "collab_doc.h"
#include "collab_link.h"
#include "collab_proto.h"
#include "collab_samples.h"
#include "sound_store.h"
#include "track.h"
#include "websamp.h"
#define TEST_ROOM "mfrggzdfmztwq2lknnwg23tpoa"
static const uint8_t room_key[32]={
    0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,
    0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,
    0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,
    0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,0x5a};
static const uint8_t bob_master[32]={
    0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18,
    0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f,0x20,
    0x21,0x22,0x23,0x24,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x2b,0x2c,0x2d,0x2e,0x2f,0x30};
static pid_t test_child=-1;
static pid_t test_proxy=-1;
static char test_keypath[1024]="";
static char test_proxy_ready[1024]="";
static char test_sound_root[128]="";
static int test_sound_created;
static int remove_sound_fixture(const char *path, const struct stat *st,
    int type, struct FTW *info) {
    (void)st;
    (void)type;
    (void)info;
    return remove(path);
}
static void test_cleanup(void) {
    if (test_proxy>0) {
        kill(test_proxy,15);
        waitpid(test_proxy,NULL,0);
        test_proxy=-1;
    }
    if (test_child>0) {
        kill(test_child,15);
        waitpid(test_child,NULL,0);
        test_child=-1;
    }
    if (test_keypath[0]) unlink(test_keypath);
    if (test_proxy_ready[0]) unlink(test_proxy_ready);
    if (test_sound_created) {
        (void)nftw(test_sound_root,remove_sound_fixture,16,FTW_DEPTH|FTW_PHYS);
        test_sound_created=0;
    }
}
static void check(int ok, const char *what, int line) {
    if (!ok) {
        fprintf(stderr,"collab flow FAILED at line %d: %s\n",line,what);
        exit(1);
    }
}
#define CHECK(ok, what) check(!!(ok), what, __LINE__)
static int console_count_contains(const char *needle) {
    char line[512];
    int i, n=console_count_get(), count=0;
    for (i=0;i<n;i++) {
        snprintf(line,sizeof(line),"%s",console_line(i));
        if (strstr(line,needle)) count++;
    }
    return count;
}
/* --- engine driver (Alice hears the room) --- */
static void run_gen(double now) {
    pthread_mutex_lock(&tracks_lock);
    assert(schedule_live_javascript(now));
    pthread_mutex_unlock(&tracks_lock);
}
static void run_ticks(double first, int n) {
    int i;
    /* Manual ticks use fixed start times chosen ahead of the engine, but
       wall-driven realtime ticks may already have advanced past them
       (slower runs, impaired links): starting behind js_tick disables
       querying entirely and yields zero events. Clamp to the live
       position; the requested span still advances from there. */
    pthread_mutex_lock(&tracks_lock);
    if (track_count>0) {
        if (tracks[0].js_tick>first) first=tracks[0].js_tick;
        if (tracks[0].js_phase>first) first=tracks[0].js_phase;
    }
    pthread_mutex_unlock(&tracks_lock);
    for (i=0;i<n;i++) run_gen(first+0.1*i);
}
/* Paced generator ticks advancing with the wall clock, so (m,a) clock
   samples stay consistent (rho≈1) and the audio fit trusts the skew.
   A single continuous test audio clock spans all paced helpers: rebasing
   from js_phase on every call would inject the accumulated steering as
   a fake (m,a) step and untrust the fit. Each iteration also pumps
   collab (pong drain + auto ping). */
static double test_audio_now=0.0;
static double test_audio_wall=0.0;
static int test_audio_ready=0;
static double test_audio_advance(void) {
    double w=now_seconds();
    if (!test_audio_ready) {
        test_audio_now=tracks[0].js_phase;
        test_audio_wall=w;
        test_audio_ready=1;
    } else {
        test_audio_now+=(w-test_audio_wall);
        test_audio_wall=w;
    }
    return test_audio_now;
}
static void run_ticks_realtime(int n) {
    int i;
    for (i=0;i<n;i++) {
        double now;
        usleep(20000);
        now=test_audio_advance();
        run_gen(now);
        CHECK(collab_poll(100)>=0,"paced poll");
    }
}
/* Same wall-clock pacing without polling: proves the generator applies
   a staged epoch at c_b on its own (the applied broadcast, if any,
   stays unread in the socket). Shares the continuous test audio clock
   so the (m,a) fit stays trusted across the realtime/nopoll boundary. */
static void run_ticks_nopoll(int n) {
    int i;
    for (i=0;i<n;i++) {
        double now;
        usleep(20000);
        now=test_audio_advance();
        run_gen(now);
    }
}
static void reset(const char *code) {
    audio_set_bpm(120.0);
    audio_time=100.0;
    audio_toggle_play(0);
    event_queue_clear();
    collab_room_reset();
    collab_disconnect();
    assert(track_load_from_code(code));
    audio_time=100.0;
    audio_toggle_play(1);
    test_audio_ready=0;
}
typedef struct {
    double time, freq;
    int slot;
    int midi;
    char mport[32];
} TaggedKey;
static int tagged_cmp(const void *a, const void *b) {
    const TaggedKey *x=a, *y=b;
    if (x->time<y->time) return -1;
    if (x->time>y->time) return 1;
    if (x->freq<y->freq) return -1;
    if (x->freq>y->freq) return 1;
    return x->slot-y->slot;
}
static int drain_tagged(TaggedKey *out, int cap) {
    QNode *node;
    int n=0;
    pthread_mutex_lock(&tracks_lock);
    for (node=qhead;node && n<cap;node=node->next) {
        out[n].time=node->ev.time;
        out[n].freq=node->ev.freq;
        out[n].slot=node->ev.slot;
        out[n].midi=node->ev.midi_only?1:0;
        snprintf(out[n].mport,sizeof(out[n].mport),"%s",
            node->ev.midi_port);
        n++;
    }
    pthread_mutex_unlock(&tracks_lock);
    event_queue_clear();
    qsort(out,(size_t)n,sizeof(*out),tagged_cmp);
    return n;
}
/* --- minimal raw client (Bob) --- */
typedef struct {
    CURL *handle;
} RawClient;
static size_t discard_write(char *ptr, size_t size, size_t nmemb,
    void *userdata) {
    (void)ptr;
    (void)userdata;
    return size*nmemb;
}
static uint64_t raw_now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (uint64_t)now.tv_sec*1000u+(uint64_t)now.tv_nsec/1000000u;
}
static int raw_send(RawClient *c, const void *data, size_t len, int binary) {
    size_t sent=0;
    while (sent<len) {
        size_t chunk=0;
        CURLcode code=curl_ws_send(c->handle,(const char *)data+sent,
            len-sent,&chunk,0,binary?CURLWS_BINARY:CURLWS_TEXT);
        if (code!=CURLE_OK || chunk==0) return 0;
        sent+=chunk;
    }
    return 1;
}
static int raw_wait(RawClient *c, int timeout_ms) {
    curl_socket_t sock=CURL_SOCKET_BAD;
    struct pollfd fd;
    int ready;
    if (curl_easy_getinfo(c->handle,CURLINFO_ACTIVESOCKET,
            &sock)!=CURLE_OK) {
        return 0;
    }
    if (sock==CURL_SOCKET_BAD) return 0;
    fd.fd=sock;
    fd.events=POLLIN;
    fd.revents=0;
    ready=poll(&fd,1,timeout_ms);
    return ready>0 && (fd.revents&POLLIN);
}
/* One complete WebSocket frame. libcurl may split a frame without setting
   CONT, so bytesleft==0 is the only reliable end marker. */
static int raw_recv_frame(RawClient *c, uint8_t **out, size_t *outlen,
    int *is_binary, int timeout_ms) {
    uint64_t deadline=raw_now_ms()+(uint64_t)timeout_ms;
    uint8_t *buffer;
    size_t length=0, capacity=16384;
    int binary=0;
    *out=NULL;
    *outlen=0;
    *is_binary=0;
    buffer=malloc(capacity);
    if (!buffer) return 0;
    for (;;) {
        char chunk[16384];
        size_t got=0;
        const struct curl_ws_frame *meta=NULL;
        CURLcode code;
        if (raw_now_ms()>=deadline) {
            free(buffer);
            return 0;
        }
        code=curl_ws_recv(c->handle,chunk,sizeof(chunk),&got,&meta);
        if (code==CURLE_AGAIN) {
            int64_t left=(int64_t)(deadline-raw_now_ms());
            if (!raw_wait(c,left>60000?60000:(int)left)) continue;
            continue;
        }
        if (code!=CURLE_OK) {
            free(buffer);
            return 0;
        }
        if (meta && (meta->flags&CURLWS_CLOSE)) {
            free(buffer);
            return 0;
        }
        if (meta && (meta->flags&CURLWS_BINARY)) binary=1;
        if (got) {
            size_t need, grown;
            uint8_t *grown_buffer;
            if (got>4*1024*1024-length-1) {
                free(buffer);
                return 0;
            }
            need=length+got+1;
            if (need>capacity) {
                grown=capacity;
                while (grown<need) grown*=2;
                grown_buffer=realloc(buffer,grown);
                if (!grown_buffer) {
                    free(buffer);
                    return 0;
                }
                buffer=grown_buffer;
                capacity=grown;
            }
            memcpy(buffer+length,chunk,got);
            length+=got;
        }
        if (meta && meta->bytesleft==0) {
            buffer[length]=0;
            *out=buffer;
            *outlen=length;
            *is_binary=binary;
            return 1;
        }
    }
}
/* One complete text frame (binary frames skipped); NULL on timeout. */
static int raw_answer_ping(RawClient *c, cJSON *obj);
/* Frames consumed while looking for a specific message are pushed back so
   later strict expectations still see them in order. */
static cJSON *flow_saved[64];
static int flow_saved_n;
static void flow_save(cJSON *obj) {
    if (flow_saved_n<64) flow_saved[flow_saved_n++]=obj;
    else cJSON_Delete(obj);
}
static cJSON *raw_recv_inner(RawClient *c, int timeout_ms, int use_saved) {
    if (use_saved && flow_saved_n>0) {
        cJSON *saved=flow_saved[0];
        memmove(flow_saved,flow_saved+1,
            (size_t)(flow_saved_n-1)*sizeof(*flow_saved));
        flow_saved_n--;
        return saved;
    }
    /* Spontaneous director ping_req frames arrive every ~2 s per member.
       Answer the echo (like the real client) and keep waiting within the
       caller's total deadline, so strict drains never trip over them. */
    uint64_t deadline=raw_now_ms()+(uint64_t)(timeout_ms<0?0:timeout_ms);
    for (;;) {
        int64_t left=(int64_t)(deadline-raw_now_ms());
        uint8_t *frame=NULL;
        size_t length=0;
        int binary=0;
        cJSON *obj;
        if (left<=0) return NULL;
        if (!raw_recv_frame(c,&frame,&length,&binary,
                left>60000?60000:(int)left)) {
            free(frame);
            return NULL;
        }
        if (binary) {
            free(frame);
            continue;
        }
        obj=cJSON_ParseWithLength((const char *)frame,length);
        free(frame);
        if (obj && raw_answer_ping(c,obj)) {
            cJSON_Delete(obj);
            continue;
        }
        return obj;
    }
}
static cJSON *raw_recv(RawClient *c, int timeout_ms) {
    return raw_recv_inner(c,timeout_ms,1);
}
static cJSON *raw_recv_fresh(RawClient *c, int timeout_ms) {
    return raw_recv_inner(c,timeout_ms,0);
}
static void raw_send_json(RawClient *c, cJSON *obj) {
    char *text=cJSON_PrintUnformatted(obj);
    if (!text) {
        fprintf(stderr,"collab flow: no text\n");
        exit(1);
    }
    if (!raw_send(c,text,strlen(text),0)) {
        fprintf(stderr,"collab flow: raw send failed\n");
        free(text);
        exit(1);
    }
    free(text);
}

static void raw_send_slider(RawClient *c, const uint8_t sub[32],
    const uint8_t pk[32], const uint8_t sk[64], uint16_t epoch, uint8_t type,
    int site, uint64_t num, unsigned den) {
    char *json=ccr_slider_json(site,.7,num,den);
    cJSON *req=cJSON_CreateObject();
    uint8_t *sealed=NULL;
    size_t len=0;
    char enc[CCR_SLIDER_B64_MAX+1];
    CHECK(json && req,"slider fixture allocation");
    CHECK(ccr_seal_ctrl(sub,TEST_ROOM,epoch,type,0,pk,sk,
        (const uint8_t *)json,strlen(json),&sealed,&len),"slider fixture seal");
    free(json);
    CHECK(cp_b64_encode(sealed,len,enc,sizeof(enc))>0,"slider fixture encoding");
    free(sealed);
    CHECK(cJSON_AddStringToObject(req,"t","slider") &&
        cJSON_AddNumberToObject(req,"slot",0) &&
        cJSON_AddStringToObject(req,"enc",enc),"slider fixture frame");
    raw_send_json(c,req);
    cJSON_Delete(req);
}
/* The director pings every joined member on its own clock (§8.2 Phase 3).
   A scripted client answers the echo immediately, like the real client;
   returns 1 when obj was a ping_req (owned by the caller either way). */
static int raw_answer_ping(RawClient *c, cJSON *obj) {
    const cJSON *type=cJSON_GetObjectItemCaseSensitive(obj,"t");
    const cJSON *d0=cJSON_GetObjectItemCaseSensitive(obj,"d0");
    cJSON *rep;
    if (!cJSON_IsString(type) || strcmp(type->valuestring,"ping_req") ||
        !cJSON_IsNumber(d0))
        return 0;
    rep=cJSON_CreateObject();
    cJSON_AddStringToObject(rep,"t","pong_req");
    cJSON_AddNumberToObject(rep,"d0",d0->valuedouble);
    raw_send_json(c,rep);
    cJSON_Delete(rep);
    return 1;
}
static cJSON *raw_expect(RawClient *c, const char *want, int timeout_ms,
    int line) {
    /* Scheduled tempo activation broadcasts clock asynchronously (the
       sweep applies has_next whenever it next runs); a strict-order
       scripted client must not trip over it. Skip clock frames when some
       other type is wanted, but never skip anything else. Spontaneous
       ping_req frames are answered, never skipped: they keep the
       director-measured delay alive exactly like the real client. */
    int skips=0, pings=0;
    for (;;) {
        cJSON *obj=raw_recv(c,timeout_ms);
        const cJSON *type;
        if (!obj) {
            fprintf(stderr,"collab flow: timed out waiting for %s (line %d)\n",
                want,line);
            exit(1);
        }
        if (raw_answer_ping(c,obj) && pings<50) {
            cJSON_Delete(obj);
            pings++;
            continue;
        }
        type=cJSON_GetObjectItemCaseSensitive(obj,"t");
        if (!cJSON_IsString(type) || strcmp(type->valuestring,want)) {
            if (strcmp(want,"member_joined") && cJSON_IsString(type) &&
                (!strcmp(type->valuestring,"member_joined") ||
                 !strcmp(type->valuestring,"member_updated")) && skips<20) {
                cJSON_Delete(obj);
                skips++;
                continue;
            }
            if (strcmp(want,"rekey") && cJSON_IsString(type) &&
                !strcmp(type->valuestring,"rekey") && skips<20) {
                cJSON_Delete(obj);
                skips++;
                continue;
            }
            if (strcmp(want,"sealed_msg") && cJSON_IsString(type) &&
                !strcmp(type->valuestring,"sealed_msg") && skips<20) {
                fprintf(stderr,"flow: skipping async sealed_msg (line %d)\n",
                    line);
                cJSON_Delete(obj);
                skips++;
                continue;
            }
            if (strcmp(want,"clock") && cJSON_IsString(type) &&
                !strcmp(type->valuestring,"clock") && skips<20) {
                char *dump=cJSON_PrintUnformatted(obj);
                fprintf(stderr,"flow: skipping async clock (line %d): %s\n",
                    line,dump?dump:"null");
                free(dump);
                cJSON_Delete(obj);
                skips++;
                continue;
            }
            if (strcmp(want,"error") && cJSON_IsString(type) &&
                !strcmp(type->valuestring,"error")) {
                const cJSON *code=cJSON_GetObjectItemCaseSensitive(obj,
                    "code");
                if (cJSON_IsString(code) && !strcmp(code->valuestring,"rate") &&
                    skips<20) {
                    cJSON_Delete(obj);
                    skips++;
                    continue;
                }
            }
            {
                fprintf(stderr,"expected %s, got another message (line %d)\n",
                    want,line);
                cJSON_Delete(obj);
                exit(1);
            }
        }
        return obj;
    }
}
#define RAW_EXPECT(c, want, ms) (fprintf(stderr,"flow: await %s\n",want), raw_expect(c, want, ms, __LINE__))

static void b64e(const uint8_t *in, size_t len, char *out, size_t cap) {
    assert(cp_b64_encode(in,len,out,cap)>0 || len==0);
}
static uint8_t *raw_make_binary(uint8_t kind, int slot, uint32_t member,
    uint32_t seq, uint16_t epoch, const uint8_t *payload, size_t len,
    size_t *frame_len) {
    uint8_t *frame;
    if (len>SIZE_MAX-CP_BIN_HEADER) return NULL;
    frame=malloc(CP_BIN_HEADER+len);
    if (!frame) return NULL;
    frame[0]=CP_BIN_VER;
    frame[1]=kind;
    frame[2]=(uint8_t)(((uint16_t)slot)>>8);
    frame[3]=(uint8_t)slot;
    frame[4]=(uint8_t)(member>>24);
    frame[5]=(uint8_t)(member>>16);
    frame[6]=(uint8_t)(member>>8);
    frame[7]=(uint8_t)member;
    frame[8]=(uint8_t)(seq>>24);
    frame[9]=(uint8_t)(seq>>16);
    frame[10]=(uint8_t)(seq>>8);
    frame[11]=(uint8_t)seq;
    frame[12]=(uint8_t)(epoch>>8);
    frame[13]=(uint8_t)epoch;
    frame[14]=frame[15]=0;
    frame[16]=(uint8_t)(len>>24);
    frame[17]=(uint8_t)(len>>16);
    frame[18]=(uint8_t)(len>>8);
    frame[19]=(uint8_t)len;
    if (len) memcpy(frame+CP_BIN_HEADER,payload,len);
    *frame_len=CP_BIN_HEADER+len;
    return frame;
}

static void check_guest_cursor(RawClient *guest, const uint8_t frame_key[32],
    const uint8_t pk[32], const uint8_t sk[64], uint8_t client, uint32_t seq,
    unsigned position) {
    uint8_t update[80]={1,client,1};
    uint8_t *sealed=NULL, *frame;
    size_t sealed_len=0, frame_len=0;
    CollabRemoteCursor cursor[2];
    /* One awareness record with single-byte varuint fields. */
    int n=snprintf((char *)update+4,sizeof(update)-4,
        "{\"slot\":0,\"cursor\":[%u,%u]}",position,position);
    CHECK(n>0 && (size_t)n<sizeof(update)-4,"encode guest cursor state");
    update[3]=(uint8_t)n;
    CHECK(ccr_seal_frame(frame_key,TEST_ROOM,0,CP_AWARENESS_SLOT,2,seq,
        pk,sk,update,(size_t)n+4,&sealed,&sealed_len),"seal guest cursor");
    frame=raw_make_binary(2,CP_AWARENESS_SLOT,0,seq,0,sealed,sealed_len,
        &frame_len);
    CHECK(frame && raw_send(guest,frame,frame_len,1),"send guest cursor");
    free(frame);
    free(sealed);
    for (int i=0;i<30;i++) {
        CHECK(collab_poll(100)>=0,"poll guest cursor");
        if (collab_remote_cursors(cursor,2)==1 && cursor[0].member==2 &&
            cursor[0].slot==0 && cursor[0].cursor==position &&
            cursor[0].anchor==position) return;
    }
    CHECK(0,"guest cursor visible on receiving client");
}
/* At controlled points only async clock text may precede the binary we
   want. Any other text is an ordering bug and fails the test. */
static uint8_t *raw_expect_binary(RawClient *c, size_t *len, int timeout_ms) {
    for (;;) {
        uint8_t *frame=NULL;
        size_t frame_len=0;
        int binary=0;
        if (!raw_recv_frame(c,&frame,&frame_len,&binary,timeout_ms)) return NULL;
        if (binary) {
            *len=frame_len;
            return frame;
        }
        {
            cJSON *obj=cJSON_ParseWithLength((const char *)frame,frame_len);
            const cJSON *type=obj?cJSON_GetObjectItemCaseSensitive(obj,"t"):NULL;
            int clock=cJSON_IsString(type) &&
                !strcmp(type->valuestring,"clock");
            if (!clock && obj && raw_answer_ping(c,obj)) {
                /* Spontaneous director ping: answered above, keep
                   waiting for the binary. */
                cJSON_Delete(obj);
                free(frame);
                continue;
            }
            if (!clock) {
                char *dump=cJSON_PrintUnformatted(obj);
                fprintf(stderr,"expected binary, got text: %s\n",
                    dump?dump:"malformed");
                free(dump);
            }
            cJSON_Delete(obj);
            free(frame);
            if (!clock) return NULL;
        }
    }
}

/* Bob's scripted join: probe-connect, hello/challenge, proof auth,
   sealed-profile join, socket timeouts, joined (learning Alice's pk)
   and synced. Reused after a director restart. */
static void bob_join(RawClient *bob, const char *url,
    const uint8_t admission[32], const uint8_t bob_pk[32],
    const uint8_t bob_sk[64], const uint8_t bob_sub[32],
    uint8_t bob_challenge[32], uint8_t alice_pk[32], int *have_alice_pk,
    char *resume_b64, size_t resume_cap) {
    cJSON *msg;
    int i;
    (void)bob_sub;
    {
        struct curl_slist *hdrs=NULL;
        CURL *probe=curl_easy_init();
        CHECK(probe!=NULL,"curl");
        curl_easy_setopt(probe,CURLOPT_URL,url);
        curl_easy_setopt(probe,CURLOPT_CONNECT_ONLY,2L);
        curl_easy_setopt(probe,CURLOPT_WRITEFUNCTION,discard_write);
        for (i=0;i<50;i++) {
            if (i>0) usleep(100000);
            hdrs=curl_slist_append(hdrs,
                "Sec-WebSocket-Protocol: tompouce.collab.v1");
            curl_easy_setopt(probe,CURLOPT_HTTPHEADER,hdrs);
            curl_easy_setopt(probe,CURLOPT_TIMEOUT_MS,200L);
            if (curl_easy_perform(probe)==CURLE_OK) {
                curl_slist_free_all(hdrs);
                break;
            }
            curl_slist_free_all(hdrs);
            hdrs=NULL;
            curl_easy_setopt(probe,CURLOPT_HTTPHEADER,NULL);
        }
        CHECK(i<50,"bob probe connect");
        bob->handle=probe;
    }
    {
        cJSON *hello=cJSON_CreateObject();
        cJSON *proto=cJSON_CreateArray();
        cJSON *caps=cJSON_CreateArray();
        cJSON_AddStringToObject(hello,"t","hello");
        cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
        cJSON_AddItemToObject(hello,"proto",proto);
        cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
        cJSON_AddItemToArray(caps,cJSON_CreateString(CP_CAP_RESYNC));
        cJSON_AddItemToObject(hello,"caps",caps);
        raw_send_json(bob,hello);
        cJSON_Delete(hello);
    }
    msg=RAW_EXPECT(bob,"welcome",10000);
    {
        const cJSON *ch=cJSON_GetObjectItemCaseSensitive(msg,"challenge");
        size_t outlen=0;
        CHECK(cJSON_IsString(ch) &&
            cp_b64_decode(ch->valuestring,bob_challenge,32,
                &outlen) &&
            outlen==32,"bob challenge");
    }
    cJSON_Delete(msg);
    {
        uint8_t sig[64], proof[32];
        uint8_t m[18+32+26+32], amsg[32+26+32];
        char pk_b64[64], sig_b64[128], proof_b64[64];
        cJSON *auth=cJSON_CreateObject();
        memcpy(m,"tompouce-collab-v1",18);
        memcpy(m+18,bob_challenge,32);
        memcpy(m+18+32,TEST_ROOM,26);
        memcpy(m+18+32+26,bob_pk,32);
        CHECK(crypto_sign_detached(sig,NULL,m,sizeof(m),bob_sk)==0,"sign");
        memcpy(amsg,bob_challenge,32);
        memcpy(amsg+32,TEST_ROOM,26);
        memcpy(amsg+32+26,bob_pk,32);
        CHECK(crypto_generichash(proof,sizeof(proof),amsg,sizeof(amsg),
            admission,32)==0,"proof");
        b64e(bob_pk,32,pk_b64,sizeof(pk_b64));
        b64e(sig,64,sig_b64,sizeof(sig_b64));
        b64e(proof,32,proof_b64,sizeof(proof_b64));
        cJSON_AddStringToObject(auth,"t","auth");
        cJSON_AddStringToObject(auth,"room",TEST_ROOM);
        cJSON_AddStringToObject(auth,"pk",pk_b64);
        cJSON_AddStringToObject(auth,"sig",sig_b64);
        cJSON_AddStringToObject(auth,"proof",proof_b64);
        raw_send_json(bob,auth);
        cJSON_Delete(auth);
    }
    msg=RAW_EXPECT(bob,"auth_ok",10000);
    {
        /* Capture the resume token so the test can drive the blob
           endpoint as Bob over plain HTTP. */
        const cJSON *resume=cJSON_GetObjectItemCaseSensitive(msg,
            "resume");
        if (resume_b64 && resume_cap) {
            resume_b64[0]=0;
            if (cJSON_IsString(resume) && resume->valuestring)
                snprintf(resume_b64,resume_cap,"%s",
                    resume->valuestring);
        }
    }
    cJSON_Delete(msg);
    {
        /* Bob's profile is opaque to the director; send a dummy blob so
           Alice exercises the unverified-profile fallback. */
        cJSON *join=cJSON_CreateObject();
        cJSON_AddStringToObject(join,"t","join");
        cJSON_AddStringToObject(join,"room",TEST_ROOM);
        cJSON_AddStringToObject(join,"profile","e30");
        raw_send_json(bob,join);
        cJSON_Delete(join);
    }
    {
        /* Blocking reads with a kernel timeout, like the loopback
           harness: libcurl may already hold complete frames, which
           poll() on the socket cannot see. Never pre-poll; just read. */
        curl_socket_t sock=CURL_SOCKET_BAD;
        struct timeval timeout;
        CHECK(curl_easy_getinfo(bob->handle,CURLINFO_ACTIVESOCKET,
            &sock)==CURLE_OK,"activesocket");
        CHECK(sock!=CURL_SOCKET_BAD,"socket");
        timeout.tv_sec=10;
        timeout.tv_usec=0;
        CHECK(setsockopt(sock,SOL_SOCKET,SO_RCVTIMEO,&timeout,
            sizeof(timeout))==0,"rcvtimeo");
        CHECK(setsockopt(sock,SOL_SOCKET,SO_SNDTIMEO,&timeout,
            sizeof(timeout))==0,"sndtimeo");
    }
    msg=RAW_EXPECT(bob,"joined",10000);
    {
        /* Save Alice's pk for later seal verification. */
        const cJSON *members=cJSON_GetObjectItemCaseSensitive(msg,"members");
        const cJSON *entry=NULL;
        CHECK(cJSON_IsArray(members),"joined members");
        cJSON_ArrayForEach(entry,members) {
            const cJSON *mid=cJSON_GetObjectItemCaseSensitive(entry,
                "member");
            const cJSON *mpk=cJSON_GetObjectItemCaseSensitive(entry,"pk");
            size_t outlen=0;
            if (cJSON_IsNumber(mid) && mid->valuedouble==1 &&
                cJSON_IsString(mpk) && mpk->valuestring &&
                cp_b64_decode(mpk->valuestring,alice_pk,32,
                    &outlen) &&
                outlen==32) {
                *have_alice_pk=1;
            }
        }
        CHECK(*have_alice_pk,"alice pk learned");
    }
    cJSON_Delete(msg);
    msg=RAW_EXPECT(bob,"synced",15000);
    cJSON_Delete(msg);
    fprintf(stderr,"flow: bob joined\n");
}
/* True liveness through the path under test: with CONNECT_ONLY, curl
   perform returns after the TCP handshake (the WS Upgrade runs inside
   the first curl_ws_* call), so a bare perform succeeds through the
   proxy even with nothing listening behind it. A hello that draws a
   welcome proves the director answers. Returns 1 on a welcome. */
static int probe_ready_url(const char *url) {
    struct curl_slist *hdrs=NULL;
    CURL *probe=curl_easy_init();
    RawClient rc;
    cJSON *hello=NULL, *obj=NULL;
    char *text=NULL;
    const cJSON *t;
    uint64_t deadline;
    int ok=0;
    if (!probe) return 0;
    hdrs=curl_slist_append(hdrs,
        "Sec-WebSocket-Protocol: tompouce.collab.v1");
    if (!hdrs) {
        curl_easy_cleanup(probe);
        return 0;
    }
    curl_easy_setopt(probe,CURLOPT_URL,url);
    curl_easy_setopt(probe,CURLOPT_CONNECT_ONLY,2L);
    curl_easy_setopt(probe,CURLOPT_HTTPHEADER,hdrs);
    curl_easy_setopt(probe,CURLOPT_TIMEOUT_MS,5000L);
    if (curl_easy_perform(probe)!=CURLE_OK) goto done;
    curl_slist_free_all(hdrs);
    hdrs=NULL;
    rc.handle=probe;
    hello=cJSON_CreateObject();
    if (hello) {
        cJSON *proto=cJSON_CreateArray();
        cJSON *caps=cJSON_CreateArray();
        cJSON_AddStringToObject(hello,"t","hello");
        cJSON_AddItemToArray(proto,cJSON_CreateNumber(1));
        cJSON_AddItemToObject(hello,"proto",proto);
        cJSON_AddItemToArray(caps,cJSON_CreateString("e2e"));
        cJSON_AddItemToObject(hello,"caps",caps);
        text=cJSON_PrintUnformatted(hello);
        cJSON_Delete(hello);
    }
    if (!text || !raw_send(&rc,text,strlen(text),0)) {
        free(text);
        goto done;
    }
    free(text);
    deadline=raw_now_ms()+5000u;
    for (;;) {
        int64_t left=(int64_t)(deadline-raw_now_ms());
        if (left<=0) break;
        obj=raw_recv(&rc,left>60000?60000:(int)left);
        if (!obj) continue;
        t=cJSON_GetObjectItemCaseSensitive(obj,"t");
        if (cJSON_IsString(t) && !strcmp(t->valuestring,"welcome"))
            ok=1;
        cJSON_Delete(obj);
        if (ok) break;
    }
done:
    if (hdrs) curl_slist_free_all(hdrs);
    if (probe) curl_easy_cleanup(probe);
    return ok;
}
/* Raw HTTP PUT against the director blob endpoint as Bob (bearer is
   his resume token). Returns the HTTP status, or -1 on transport
   failure. Mirrors the URL derivation and subkey-3 sealing the client
   uses; the director only ever sees ciphertext. */
static long bob_blob_put(const char *ws_url, const char *resume_b64,
    const char *blob_id, const uint8_t *data, size_t len) {
    char url[256], auth[192], ad[128];
    uint8_t key[32], *sealed=NULL;
    unsigned long long sealedlen=0;
    size_t sealed_size;
    const char *rest;
    size_t hostlen;
    CURL *h;
    struct curl_slist *hdrs=NULL;
    long code=-1;
    int adlen;
    if (!strncmp(ws_url,"ws://",5)) rest=ws_url+5;
    else if (!strncmp(ws_url,"wss://",6)) rest=ws_url+6;
    else return -1;
    hostlen=strcspn(rest,"/?#");
    if (!hostlen || hostlen>512) return -1;
    {
        int w;
        if (!strncmp(ws_url,"wss://",6))
            w=snprintf(url,sizeof(url),"https://%.*s/v1/blob/%s?room=%s",
                (int)hostlen,rest,blob_id,TEST_ROOM);
        else
            w=snprintf(url,sizeof(url),"http://%.*s/v1/blob/%s?room=%s",
                (int)hostlen,rest,blob_id,TEST_ROOM);
        if (w<0 || (size_t)w>=sizeof(url)) return -1;
    }
    ccr_subkey(room_key,3,key);
    adlen=snprintf(ad,sizeof(ad),"tpc-blob-v1%c%s%c%s",0,TEST_ROOM,0,
        blob_id);
    if (adlen<=0 || (size_t)adlen>=sizeof(ad)) return -1;
    sealed_size=24+len+16;
    sealed=malloc(sealed_size);
    if (!sealed) return -1;
    randombytes_buf(sealed,24);
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(sealed+24,&sealedlen,
            data,len,(const unsigned char *)ad,(unsigned long long)adlen,
            NULL,sealed,key)) {
        free(sealed);
        return -1;
    }
    h=curl_easy_init();
    if (!h) {
        free(sealed);
        return -1;
    }
    snprintf(auth,sizeof(auth),"Authorization: Bearer %s",resume_b64);
    hdrs=curl_slist_append(NULL,auth);
    if (!hdrs) {
        curl_easy_cleanup(h);
        free(sealed);
        return -1;
    }
    curl_easy_setopt(h,CURLOPT_URL,url);
    curl_easy_setopt(h,CURLOPT_HTTPHEADER,hdrs);
    curl_easy_setopt(h,CURLOPT_TIMEOUT,10L);
    curl_easy_setopt(h,CURLOPT_CONNECTTIMEOUT,5L);
    curl_easy_setopt(h,CURLOPT_NOSIGNAL,1L);
    curl_easy_setopt(h,CURLOPT_CUSTOMREQUEST,"PUT");
    curl_easy_setopt(h,CURLOPT_POSTFIELDS,sealed);
    curl_easy_setopt(h,CURLOPT_POSTFIELDSIZE,(long)(24+sealedlen));
    curl_easy_setopt(h,CURLOPT_WRITEFUNCTION,discard_write);
    if (curl_easy_perform(h)==CURLE_OK)
        curl_easy_getinfo(h,CURLINFO_RESPONSE_CODE,&code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(h);
    sodium_memzero(sealed,sealed_size);
    free(sealed);
    sodium_memzero(key,sizeof(key));
    return code;
}
int main(void) {
    char url[64], keypath[]="/tmp/tompouce-flow-key-XXXXXX";
    const char *binary;
    int keyfd, port, attempt;
    pid_t pid=-1;
    char err[256]="";
    CollabConfig cfg;
    uint8_t admission[32];
    uint8_t bob_pk[32], bob_sk[64], bob_sub[32], bob_frame[32];
    uint8_t bob_challenge[32], alice_pk[32];
    int have_alice_pk=0;
    char bob_resume_b64[128]="";
    uint32_t bob_bin_seq=0, alice_first_bin_seq=0;
    uint64_t bob_seq=0, eval_seq=0;
    double eval_cycle=0;
    RawClient bob;
    cJSON *msg;
    int i;
    assert(sodium_init()>=0);
    assert(ccr_init());
    binary=getenv("TOMPOUCE_DIRECTOR_BIN");
    if (!binary || !*binary) binary="./build/tompouce-director";
    if (access(binary,X_OK)!=0) {
        puts("collab flow skipped: no director binary");
        return 0;
    }
    if (atexit(test_cleanup)!=0) return 1;
    /* Redirect the sound store for the whole process: the import hook
       runs on every eval, so it must never touch the user's config. */
    (void)snprintf(test_sound_root,sizeof(test_sound_root),
        "/tmp/tompouce-flow-sounds-XXXXXX");
    CHECK(mkdtemp(test_sound_root)!=NULL,"sound root");
    test_sound_created=1;
    CHECK(setenv("TOMPOUCE_TEST_SOUND_ROOT",test_sound_root,1)==0,
        "sound root env");
    CHECK(setenv("XDG_CONFIG_HOME",test_sound_root,1)==0,
        "config root env");
    keyfd=mkstemp(keypath);
    CHECK(keyfd>=0,"mkstemp");
    /* Admission key pinned by the brief: kdf(room_key, id 0, "tpcadm01"). */
    CHECK(crypto_kdf_derive_from_key(admission,sizeof(admission),0,
        "tpcadm01",room_key)==0,"kdf");
    CHECK(write(keyfd,admission,sizeof(admission))==sizeof(admission),"key");
    close(keyfd);
    snprintf(test_keypath,sizeof(test_keypath),"%s",keypath);
    port=0;
    for (attempt=0;attempt<20 && port==0;attempt++) {
        int probe_fd, bound=0;
        struct sockaddr_in probe_addr;
        int candidate=17529+attempt;
        probe_fd=socket(AF_INET,SOCK_STREAM,0);
        if (probe_fd<0) continue;
        memset(&probe_addr,0,sizeof(probe_addr));
        probe_addr.sin_family=AF_INET;
        probe_addr.sin_port=htons((uint16_t)candidate);
        probe_addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        bound=bind(probe_fd,(struct sockaddr *)&probe_addr,
            sizeof(probe_addr))==0;
        close(probe_fd);
        if (!bound) continue;
        pid=fork();
        CHECK(pid>=0,"fork");
        if (pid==0) {
            static char addr[64];
            snprintf(addr,sizeof(addr),"127.0.0.1:%d",candidate);
            execl(binary,"tompouce-director","--listen",addr,
                "--admission-key-file",keypath,"--blob-store",
                (char *)NULL);
            _exit(127);
        }
        port=candidate;
    }
    CHECK(port>0,"director spawn");
    test_child=pid;
    snprintf(url,sizeof(url),"ws://127.0.0.1:%d/v1",port);
    /* Impaired path (§17.3 end-to-end matrix): route the whole room
       through netem_proxy.py when TOMPOUCE_NETEM is set to
       "up,down,jitter[,loss,loss_ms[,stall_every,stall_for]]" in ms
       (loss as a probability, stalls in s/ms). Unlike the loopback
       fallback this fails hard: a silent direct run would fake the
       matrix. */
    {
        const char *spec=getenv("TOMPOUCE_NETEM");
        if (spec && *spec) {
            double v[7]={0,0,0,0,200,0,0};
            int nv=0, ok=1;
            const char *p=spec;
            char *end=NULL;
            while (*p && nv<7 && ok) {
                while (*p==' ' || *p=='\t') p++;
                v[nv]=strtod(p,&end);
                if (end==p || !isfinite(v[nv])) ok=0;
                else {
                    nv++;
                    p=end;
                    while (*p==' ' || *p=='\t') p++;
                    if (*p==',') p++;
                    else if (*p) ok=0;
                }
            }
            if (ok && (nv==3 || nv==5 || nv==7) && v[0]>=0 && v[1]>=0 &&
                v[2]>=0 && v[3]>=0 && v[3]<=1 && v[4]>=0 && v[5]>=0 &&
                v[6]>=0) {
                char daddr[64], su[32], sd[32], ju[32], jd[32], lo[32],
                    lom[32], se[32], sf[32];
                pid_t ppid;
                int tries, proxy_port=0;
                FILE *rf=NULL;
                snprintf(daddr,sizeof(daddr),"127.0.0.1:%d",port);
                snprintf(test_proxy_ready,sizeof(test_proxy_ready),
                    "/tmp/tompouce-flow-proxy-%d.ready",(int)getpid());
                unlink(test_proxy_ready);
                snprintf(su,sizeof(su),"%g",v[0]);
                snprintf(sd,sizeof(sd),"%g",v[1]);
                snprintf(ju,sizeof(ju),"%g",v[2]);
                snprintf(jd,sizeof(jd),"%g",v[2]);
                if (nv>=5) {
                    snprintf(lo,sizeof(lo),"%g",v[3]);
                    snprintf(lom,sizeof(lom),"%g",v[4]);
                }
                if (nv>=7) {
                    snprintf(se,sizeof(se),"%g",v[5]);
                    snprintf(sf,sizeof(sf),"%g",v[6]);
                }
                ppid=fork();
                CHECK(ppid>=0,"proxy fork");
                if (ppid==0) {
                    if (nv>=7)
                        execl(TOMPOUCE_PYTHON_BIN,"python3",
                            TOMPOUCE_NETEM_PROXY,
                            "--target",daddr,"--listen","127.0.0.1:0",
                            "--ready-file",test_proxy_ready,
                            "--up-delay",su,"--down-delay",sd,
                            "--up-jitter",ju,"--down-jitter",jd,
                            "--up-loss",lo,"--down-loss",lo,
                            "--loss-delay",lom,
                            "--up-stall-every",se,"--down-stall-every",se,
                            "--up-stall-for",sf,"--down-stall-for",sf,
                            "--seed","7",(char *)NULL);
                    else if (nv>=5)
                        execl(TOMPOUCE_PYTHON_BIN,"python3",
                            TOMPOUCE_NETEM_PROXY,
                            "--target",daddr,"--listen","127.0.0.1:0",
                            "--ready-file",test_proxy_ready,
                            "--up-delay",su,"--down-delay",sd,
                            "--up-jitter",ju,"--down-jitter",jd,
                            "--up-loss",lo,"--down-loss",lo,
                            "--loss-delay",lom,
                            "--seed","7",(char *)NULL);
                    else
                        execl(TOMPOUCE_PYTHON_BIN,"python3",
                            TOMPOUCE_NETEM_PROXY,
                            "--target",daddr,"--listen","127.0.0.1:0",
                            "--ready-file",test_proxy_ready,
                            "--up-delay",su,"--down-delay",sd,
                            "--up-jitter",ju,"--down-jitter",jd,
                            "--seed","7",(char *)NULL);
                    _exit(127);
                }
                for (tries=0;tries<50 && !proxy_port;tries++) {
                    char line[64], *nl;
                    usleep(100000);
                    rf=fopen(test_proxy_ready,"r");
                    if (!rf) continue;
                    if (!fgets(line,sizeof(line),rf)) {
                        fclose(rf);
                        continue;
                    }
                    fclose(rf);
                    nl=strchr(line,'\n');
                    if (nl) *nl=0;
                    if (sscanf(line,"127.0.0.1:%d",&proxy_port)!=1 ||
                        proxy_port<=0)
                        proxy_port=0;
                }
                CHECK(proxy_port>0,"netem proxy ready");
                test_proxy=ppid;
                snprintf(url,sizeof(url),"ws://127.0.0.1:%d/v1",proxy_port);
                fprintf(stderr,"flow: impaired path %s ready on %d\n",
                    spec,proxy_port);
            } else {
                fprintf(stderr,"flow: bad TOMPOUCE_NETEM %s\n",spec);
                CHECK(0,"netem spec parses");
            }
        }
    }
    /* Alice: live engine plus the public collab API. */
    reset("$: note(60).s('sine')");
    run_ticks(100.0,5);
    memset(&cfg,0,sizeof(cfg));
    snprintf(cfg.url,sizeof(cfg.url),"%s",url);
    {
        int tries, connected=0;
        for (tries=0;tries<50 && !connected;tries++) {
            if (tries>0) usleep(100000);
            memset(err,0,sizeof(err));
            connected=collab_connect(&cfg,err,sizeof(err));
            if (!connected) collab_disconnect();
        }
        CHECK(connected,"alice connect");
    }
    CHECK(collab_join_room(TEST_ROOM,room_key,1,err,sizeof(err)),err);
    CHECK(collab_joined(),"alice joined");
    CHECK(collab_synced(),"alice synced");
    CHECK(collab_member_count()==1,"alice alone");
    CHECK(collab_self_id()==1,"alice is member 1");
    /* Alice's own eval comes back through the director and stages. */
    CHECK(collab_eval_send(0,"$: note(62).s('sine').gain(slider(.5,0,1,.1))",err,sizeof(err)),
        "alice eval send");
    {
        int tries;
        for (tries=0;tries<50 && !collab_last_eval_seq();tries++)
            CHECK(collab_poll(2000)>=0,"alice poll");
        CHECK(collab_last_eval_seq()==1,"alice eval_seq 1");
    }
    run_ticks(100.5,60);
    {
        TaggedKey keys[64];
        int n=drain_tagged(keys,64), found=0;
        for (i=0;i<n;i++) {
            if (keys[i].freq>293 && keys[i].freq<294 && keys[i].slot==0)
                found=1;
        }
        if (!found) {
            fprintf(stderr,"alice own eval: %d events",n);
            for (i=0;i<n && i<10;i++)
                fprintf(stderr," (%.1f,%.1f,s%d)",keys[i].time,keys[i].freq,
                    keys[i].slot);
            fprintf(stderr,"\n");
        }
        CHECK(found,"alice hears own eval");
    }
    /* §8.7 live-eval acceptance window: stale and far-future cycles are
       dropped before staging, while a valid eval still applies. The
       test-only room-now override makes both sides deterministic. */
    {
        char window[64];
        double room_now=0.0;
        uint64_t before=collab_last_eval_seq();
        int tries, warn_before=console_count_contains(
            "outside the activation window");
        for (tries=0;tries<50 && !collab_clock_have_fit();tries++)
            CHECK(collab_poll(1000)>=0,"acceptance fit poll");
        CHECK(collab_clock_have_fit(),"acceptance clock fit");
        CHECK(collab_room_cycle_now(&room_now),"acceptance room now");
        CHECK(snprintf(window,sizeof(window),"%.3f",room_now+1000.0)<
            (int)sizeof(window),"stale window");
        CHECK(setenv("TOMPOUCE_COLLAB_TEST_EVAL_NOW",window,1)==0,
            "stale window set");
        CHECK(collab_eval_send(0,"$: note(80).s('sine')",err,sizeof(err)),
            "stale eval send");
        for (tries=0;tries<50 && console_count_contains(
                "outside the activation window")==warn_before;tries++)
            CHECK(collab_poll(200)>=0,"stale eval poll");
        CHECK(console_count_contains("outside the activation window")==
            warn_before+1,"stale eval rejected");
        CHECK(collab_last_eval_seq()==before,"stale eval not staged");
        CHECK(snprintf(window,sizeof(window),"%.3f",room_now-1000.0)<
            (int)sizeof(window),"future window");
        CHECK(setenv("TOMPOUCE_COLLAB_TEST_EVAL_NOW",window,1)==0,
            "future window set");
        CHECK(collab_eval_send(0,"$: note(81).s('sine')",err,sizeof(err)),
            "future eval send");
        for (tries=0;tries<50 && console_count_contains(
                "outside the activation window")==warn_before+1;tries++)
            CHECK(collab_poll(200)>=0,"future eval poll");
        CHECK(console_count_contains("outside the activation window")==
            warn_before+2,"future eval rejected");
        CHECK(collab_last_eval_seq()==before,"future eval not staged");
        CHECK(unsetenv("TOMPOUCE_COLLAB_TEST_EVAL_NOW")==0,
            "acceptance override cleared");
        CHECK(collab_eval_send(0,
            "$: note(62).s('sine').gain(slider(.5,0,1,.1))",err,
            sizeof(err)),"valid acceptance eval send");
        for (tries=0;tries<50 && collab_last_eval_seq()==before;tries++)
            CHECK(collab_poll(2000)>=0,"valid acceptance eval poll");
        CHECK(collab_last_eval_seq()!=before,"valid eval still applies");
    }
    /* Bob: scripted handshake with a real proof and sealed profile. */
    assert(ccr_room_keypair(bob_master,TEST_ROOM,bob_pk,bob_sk));
    ccr_subkey(room_key,2,bob_sub);
    ccr_subkey(room_key,1,bob_frame);
    bob_join(&bob,url,admission,bob_pk,bob_sk,bob_sub,bob_challenge,
        alice_pk,&have_alice_pk,bob_resume_b64,sizeof(bob_resume_b64));
    /* Alice learns Bob with a fallback nick: the dummy profile cannot
       verify, so it never renders. */
    {
        int tries;
        char nick[64]="";
        for (tries=0;tries<50 && collab_member_count()<2;tries++)
            CHECK(collab_poll(2000)>=0,"alice member poll");
        CHECK(collab_member_count()==2,"two members");
        CHECK(!collab_member_nick(2,nick,sizeof(nick)),"fallback nick");
        CHECK(!strcmp(nick,"member-2"),"fallback text");
        {
            int c1=collab_member_color(collab_self_id());
            int c2=collab_member_color(2);
            CollabRemoteCursor rc[16];
            CHECK(c1>=0 && c1<8 && c2>=0 && c2<8 && c1!=c2,
                "distinct member colors");
            CHECK(collab_remote_cursors(rc,16)==0,
                "no remote cursors before awareness");
        }
        {
            RawClient replacement={0};
            check_guest_cursor(&bob,bob_frame,bob_pk,bob_sk,1,70,0);
            /* A second connection for Bob's identity replaces his live
               session without a member_left event. A fresh client starts
               with a new Yjs client ID and a fresh presence sequence. */
            bob_join(&replacement,url,admission,bob_pk,bob_sk,bob_sub,
                bob_challenge,alice_pk,&have_alice_pk,bob_resume_b64,
                sizeof(bob_resume_b64));
            curl_easy_cleanup(bob.handle);
            bob=replacement;
            check_guest_cursor(&bob,bob_frame,bob_pk,bob_sk,2,1,1);
        }
        /* Live sliders (§9.4): Alice's signed record reaches Bob with the
           director-supplied author, and Bob's reply is queued locally. */
        {
            int slot=0, site=-1, have, tries, got=0, psite=-1;
            double rv=0, rc=0, pvalue=0;
            uint64_t num=0;
            unsigned den=8;
            char err[256]="";
            for (tries=0;tries<50 && !collab_clock_have_fit();tries++)
                CHECK(collab_poll(1000)>=0,"slider fit poll");
            CHECK(collab_clock_have_fit(),"slider clock fit");
            pthread_mutex_lock(&tracks_lock);
            have=track_count==1 && tracks[0].javascript &&
                javascript_slider_site(tracks[0].javascript,0,&slot,&site);
            pthread_mutex_unlock(&tracks_lock);
            CHECK(have && slot==0 && site>=0,"alice slider site");
            CHECK(collab_slider_send(0,site,0.9,err,sizeof(err)),err);
            CHECK(!scheduler_slider_pending(0,site,NULL,NULL),
                "slider must wait for verified relay");
            CHECK(!collab_slider_take_local(&slot,&psite,&pvalue),
                "slider literal must wait for verified relay");
            for (tries=0;tries<50 &&
                !scheduler_slider_pending(0,site,NULL,NULL);tries++)
                CHECK(collab_poll(1000)>=0,"alice slider echo poll");
            CHECK(scheduler_slider_pending(0,site,&rv,&rc),
                "alice verified slider echo queued");
            CHECK(collab_slider_take_local(&slot,&psite,&pvalue) &&
                slot==0 && psite==site && pvalue==0.9,
                "verified slider echo confirms the author's literal");
            for (tries=0;tries<100 && !got;tries++) {
                cJSON *fr=raw_recv_fresh(&bob,1000);
                const cJSON *type, *author, *slot_item, *enc_item;
                uint8_t *raw=NULL, *plain=NULL;
                size_t rawlen=0, plainlen=0, b64len;
                if (!fr) continue;
                type=cJSON_GetObjectItemCaseSensitive(fr,"t");
                if (!cJSON_IsString(type) ||
                    strcmp(type->valuestring,"slider")) {
                    flow_save(fr);
                    continue;
                }
                author=cJSON_GetObjectItemCaseSensitive(fr,"author");
                slot_item=cJSON_GetObjectItemCaseSensitive(fr,"slot");
                enc_item=cJSON_GetObjectItemCaseSensitive(fr,"enc");
                CHECK(cJSON_IsNumber(author) && author->valuedouble==1,
                    "director relays slider author");
                CHECK(cJSON_IsNumber(slot_item) && slot_item->valuedouble==0,
                    "slider slot");
                CHECK(cJSON_IsString(enc_item) && enc_item->valuestring,
                    "slider enc");
                b64len=strlen(enc_item->valuestring);
                raw=malloc(b64len*3/4+4);
                CHECK(raw!=NULL,"slider raw alloc");
                CHECK(cp_b64_decode(enc_item->valuestring,raw,b64len*3/4+4,
                    &rawlen),"slider b64");
                CHECK(ccr_open_ctrl_typed(bob_sub,TEST_ROOM,0,
                    CCR_CTRL_SLIDER,0,alice_pk,raw,rawlen,&plain,&plainlen,
                    NULL,NULL,NULL)==1,"slider seal verifies");
                free(raw);
                CHECK(ccr_slider_parse((const char *)plain,plainlen,&psite,
                    &pvalue,&num,&den),"slider record parses");
                CHECK(psite==site && pvalue==0.9,"slider site and value");
                free(plain);
                got=1;
                cJSON_Delete(fr);
            }
            CHECK(got,"alice slider relayed to bob");
            cJSON *req=cJSON_CreateObject();
            {
                char *json=ccr_slider_json(site,0.7,num,den);
                uint8_t *enc=NULL;
                size_t enclen=0;
                char b64[1024];
                CHECK(req && json,"bob slider json");
                CHECK(ccr_seal_ctrl(bob_sub,TEST_ROOM,0,CCR_CTRL_SLIDER,0,
                    bob_pk,bob_sk,(const uint8_t *)json,strlen(json),&enc,
                    &enclen),"bob slider seal");
                free(json);
                CHECK(cp_b64_encode(enc,enclen,b64,sizeof(b64))>0,
                    "bob slider b64");
                sodium_memzero(enc,enclen);
                free(enc);
                cJSON_AddStringToObject(req,"t","slider");
                cJSON_AddNumberToObject(req,"slot",0);
                cJSON_AddNumberToObject(req,"author",1);
                cJSON_AddStringToObject(req,"enc",b64);
                raw_send_json(&bob,req);
            }
            for (tries=0;tries<50;tries++) {
                CHECK(collab_poll(20)>=0,"bob slider poll");
                if (scheduler_slider_pending(0,site,&rv,&rc) && rv==0.7)
                    break;
            }
            CHECK(scheduler_slider_pending(0,site,&rv,&rc),
                "bob slider queued");
            CHECK(rv==0.7,"bob slider value");
            CHECK(fabs(rc-(double)num/(double)den)<1e-9,"bob slider cycle");
            scheduler_slider_clear();
            raw_send_json(&bob,req);
            cJSON_Delete(req);
            for (tries=0;tries<50;tries++)
                CHECK(collab_poll(20)>=0,"duplicate slider poll");
            CHECK(!scheduler_slider_pending(0,site,NULL,NULL),
                "consumed slider cannot queue twice");
        }
    }
    /* Sealed bank digests (§11.2): Alice announced hers on join and
       re-announced when Bob joined; Bob verifies the seal against her
       key and checks the digest matches the repo lock files. Bob's own
       crafted digests then drive Alice's mismatch verdict both ways:
       matching clears, differing warns, repeat stays put. */
    {
        uint8_t expected[32], opened[32];
        char hex[65];
        uint8_t *raw=NULL, *plain=NULL;
        size_t rawlen=0, plainlen=0;
        CHECK(cs_bank_digest("scripts/banks.lock.json",
            "scripts/gm-webaudiofont.lock.json",expected)==1,
            "expected digest");
        msg=RAW_EXPECT(&bob,"sealed_msg",15000);
        {
            const cJSON *from=cJSON_GetObjectItemCaseSensitive(msg,"from");
            const cJSON *enc=cJSON_GetObjectItemCaseSensitive(msg,"enc");
            size_t b64len, k;
            CHECK(cJSON_IsNumber(from) && (uint32_t)from->valuedouble==1,
                "manifest from alice");
            CHECK(cJSON_IsString(enc) && enc->valuestring,"manifest sealed");
            b64len=strlen(enc->valuestring);
            raw=malloc(b64len*3/4+4);
            CHECK(raw!=NULL,"oom");
            CHECK(cp_b64_decode(enc->valuestring,raw,b64len*3/4+4,
                &rawlen),"manifest b64");
            CHECK(ccr_open_ctrl_typed(bob_sub,TEST_ROOM,0,
                CCR_CTRL_MANIFEST,0,alice_pk,raw,rawlen,&plain,&plainlen,
                NULL,NULL,NULL)==1,"manifest seal verifies");
            free(raw);
            raw=NULL;
            {
                cJSON *rec=cJSON_ParseWithLength((const char *)plain,
                    plainlen);
                const cJSON *v, *banks;
                CHECK(rec!=NULL,"manifest json");
                v=cJSON_GetObjectItemCaseSensitive(rec,"v");
                banks=cJSON_GetObjectItemCaseSensitive(rec,"banks");
                CHECK(cJSON_IsNumber(v) && v->valuedouble==1.0,
                    "manifest version");
                CHECK(cJSON_IsString(banks) &&
                    strlen(banks->valuestring)==64,"manifest digest hex");
                for (k=0;k<32;k++) {
                    unsigned bv;
                    CHECK(sscanf(banks->valuestring+2*k,"%2x",&bv)==1,
                        "manifest hex parse");
                    opened[k]=(uint8_t)bv;
                }
                cJSON_Delete(rec);
            }
            sodium_memzero(plain,plainlen);
            free(plain);
            plain=NULL;
            CHECK(!memcmp(opened,expected,sizeof(opened)),
                "manifest matches lock files");
            cs_bank_digest_hex(expected,hex);
            fprintf(stderr,"flow: bank digest %s\n",hex);
        }
        cJSON_Delete(msg);
        /* Bob's crafted digests drive Alice's verdict both ways. A helper
           seals {"v":1,"banks":hex} as Bob under type 5. */
        {
            int tries;
            uint8_t other[32];
            char other_hex[65];
            memcpy(other,expected,sizeof(other));
            other[0]^=0xffu;
            cs_bank_digest_hex(other,other_hex);
            /* Matching first: stored without warning. */
            {
                char *json=NULL, *b64=NULL;
                uint8_t *enc=NULL, nonce[24];
                size_t enclen=0, k;
                cJSON *req=NULL;
                for (k=0;k<sizeof(nonce);k++)
                    nonce[k]=(uint8_t)(0xd0+k);
                json=malloc(128);
                CHECK(json!=NULL,"oom");
                snprintf(json,128,"{\"v\":1,\"banks\":\"%s\"}",hex);
                CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                    CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                    (const uint8_t *)json,strlen(json),&enc,
                    &enclen),"bob manifest seal");
                free(json);
                b64=malloc(4*((enclen+2)/3)+1);
                CHECK(b64!=NULL,"oom");
                b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
                sodium_memzero(enc,enclen);
                free(enc);
                req=cJSON_CreateObject();
                cJSON_AddStringToObject(req,"t","sealed_msg");
                cJSON_AddStringToObject(req,"enc",b64);
                free(b64);
                raw_send_json(&bob,req);
                cJSON_Delete(req);
            }
            for (tries=0;tries<50 &&
                    collab_samples_bank_mismatch(2)!=0;tries++)
                CHECK(collab_poll(1000)>=0,"alice manifest poll");
            CHECK(collab_samples_bank_mismatch(2)==0,
                "matching digest clears");
            /* Differing next: stored with a warning. */
            {
                char *json=NULL, *b64=NULL;
                uint8_t *enc=NULL, nonce[24];
                size_t enclen=0, k;
                cJSON *req=NULL;
                for (k=0;k<sizeof(nonce);k++)
                    nonce[k]=(uint8_t)(0xe0+k);
                json=malloc(128);
                CHECK(json!=NULL,"oom");
                snprintf(json,128,"{\"v\":1,\"banks\":\"%s\"}",other_hex);
                CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                    CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                    (const uint8_t *)json,strlen(json),&enc,
                    &enclen),"bob manifest seal");
                free(json);
                b64=malloc(4*((enclen+2)/3)+1);
                CHECK(b64!=NULL,"oom");
                b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
                sodium_memzero(enc,enclen);
                free(enc);
                req=cJSON_CreateObject();
                cJSON_AddStringToObject(req,"t","sealed_msg");
                cJSON_AddStringToObject(req,"enc",b64);
                free(b64);
                raw_send_json(&bob,req);
                cJSON_Delete(req);
            }
            for (tries=0;tries<50 &&
                    collab_samples_bank_mismatch(2)==0;tries++)
                CHECK(collab_poll(1000)>=0,"alice manifest poll");
            CHECK(collab_samples_bank_mismatch(2)==1,
                "differing digest warns");
            /* Repeat of the same digest: still warned, no crash. */
            for (tries=0;tries<5;tries++)
                CHECK(collab_poll(1000)>=0,"alice manifest settle");
            CHECK(collab_samples_bank_mismatch(2)==1,
                "repeat stays warned");
        }
        /* File-level sample manifests (§11.2): Bob's sealed
           {"v":1,"entries":[...]} records store per member with per-file
           hashes. Unknown members read -1, small caps fail closed, an
           update replaces the store, and an unknown version drops. */
        {
            CsManifestEntry sent[2], got[4], one[1];
            char *json=NULL, *b64=NULL;
            uint8_t *enc=NULL, nonce[24];
            size_t enclen=0, k;
            cJSON *req=NULL;
            int tries, n;
            char fpath[256], gpath[256];
            FILE *f;
            memset(sent,0,sizeof(sent));
            strcpy(sent[0].name,"bd");
            sent[0].idx=0;
            strcpy(sent[0].url,"https://example.invalid/bd0.wav");
            memset(sent[0].sha256,0xaa,sizeof(sent[0].sha256));
            sent[0].size=20;
            strcpy(sent[1].name,"sd");
            sent[1].idx=0;
            strcpy(sent[1].url,"https://example.invalid/sd0.wav");
            memset(sent[1].sha256,0xbb,sizeof(sent[1].sha256));
            sent[1].size=99;
            CHECK(collab_samples_manifest_count(2)==-1,
                "unknown manifest -1");
            CHECK(collab_samples_manifest_count(99)==-1,
                "unknown member -1");
            json=cs_manifest_build(sent,2);
            CHECK(json!=NULL,"file manifest build");
            for (k=0;k<sizeof(nonce);k++)
                nonce[k]=(uint8_t)(0xf0+k);
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                (const uint8_t *)json,strlen(json),&enc,
                &enclen),"bob file manifest seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","sealed_msg");
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
            for (tries=0;tries<50 &&
                    collab_samples_manifest_count(2)!=2;tries++)
                CHECK(collab_poll(1000)>=0,"alice file manifest poll");
            CHECK(collab_samples_manifest_count(2)==2,
                "two file entries stored");
            n=collab_samples_manifest(2,got,4);
            CHECK(n==2,"file manifest copy");
            CHECK(!strcmp(got[0].name,sent[0].name) &&
                got[0].idx==sent[0].idx &&
                !strcmp(got[0].url,sent[0].url) &&
                got[0].size==sent[0].size &&
                !memcmp(got[0].sha256,sent[0].sha256,32),
                "first entry matches");
            CHECK(!strcmp(got[1].name,sent[1].name) &&
                got[1].size==sent[1].size,"second entry matches");
            CHECK(collab_samples_manifest(2,got,1)==-1,
                "small cap fails");
            CHECK(collab_samples_manifest(99,got,4)==-1,
                "unknown copy -1");
            /* Per-file hashes verify against local bytes: a matching
               file checks 1, one flipped byte checks 0, missing is -1. */
            assert((size_t)snprintf(fpath,sizeof(fpath),
                "/tmp/tompouce-flow-blob-%d.bin",(int)getpid())<
                sizeof(fpath));
            assert((size_t)snprintf(gpath,sizeof(gpath),
                "/tmp/tompouce-flow-blob2-%d.bin",(int)getpid())<
                sizeof(gpath));
            f=fopen(fpath,"wb");
            CHECK(f!=NULL,"blob open");
            CHECK(fwrite("wave-bytes-0123456789",1,20,f)==20,"blob write");
            CHECK(fclose(f)==0,"blob close");
            {
                CsManifestEntry local;
                uint8_t digest[32];
                uint64_t size=0;
                CHECK(cs_manifest_hash_file(fpath,digest,&size)==1,
                    "blob hash");
                CHECK(size==20,"blob size");
                memset(&local,0,sizeof(local));
                strcpy(local.name,"bd");
                local.idx=0;
                strcpy(local.url,"https://example.invalid/bd0.wav");
                memcpy(local.sha256,digest,sizeof(digest));
                local.size=size;
                CHECK(cs_manifest_check(&local,fpath)==1,
                    "identical file matches");
                f=fopen(fpath,"r+b");
                CHECK(f!=NULL,"blob reopen");
                CHECK(fseek(f,0,SEEK_SET)==0,"blob seek");
                CHECK(fputc('W',f)=='W',"blob flip");
                CHECK(fclose(f)==0,"blob close2");
                CHECK(cs_manifest_check(&local,fpath)==0,
                    "one byte flips");
                CHECK(cs_manifest_check(&local,
                    "/nonexistent/blob.bin")==-1,"missing file -1");
                CHECK(cs_manifest_check(NULL,fpath)==-1,"null entry -1");
            }
            remove(fpath);
            remove(gpath);
            /* Update replaces: one entry with a new hash. */
            memset(one,0,sizeof(one));
            strcpy(one[0].name,"bd");
            one[0].idx=0;
            strcpy(one[0].url,"https://example.invalid/bd0.wav");
            memset(one[0].sha256,0xcc,sizeof(one[0].sha256));
            one[0].size=21;
            json=cs_manifest_build(one,1);
            CHECK(json!=NULL,"update build");
            for (k=0;k<sizeof(nonce);k++)
                nonce[k]=(uint8_t)(0xf1+k);
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                (const uint8_t *)json,strlen(json),&enc,
                &enclen),"bob update seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","sealed_msg");
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
            for (tries=0;tries<50 &&
                    collab_samples_manifest_count(2)!=1;tries++)
                CHECK(collab_poll(1000)>=0,"alice update poll");
            CHECK(collab_samples_manifest_count(2)==1,"update replaces");
            n=collab_samples_manifest(2,got,4);
            CHECK(n==1 && got[0].sha256[0]==0xcc && got[0].size==21,
                "updated hash stored");
            /* Unknown future version drops: the store keeps the last
               good record. */
            {
                const char *bad="{\"v\":2,\"entries\":[]}";
                for (k=0;k<sizeof(nonce);k++)
                    nonce[k]=(uint8_t)(0xf2+k);
                CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                    CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                    (const uint8_t *)bad,strlen(bad),&enc,
                    &enclen),"bob bad version seal");
                b64=malloc(4*((enclen+2)/3)+1);
                CHECK(b64!=NULL,"oom");
                b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
                sodium_memzero(enc,enclen);
                free(enc);
                req=cJSON_CreateObject();
                cJSON_AddStringToObject(req,"t","sealed_msg");
                cJSON_AddStringToObject(req,"enc",b64);
                free(b64);
                raw_send_json(&bob,req);
                cJSON_Delete(req);
            }
            for (tries=0;tries<5;tries++)
                CHECK(collab_poll(1000)>=0,"alice bad-version settle");
            CHECK(collab_samples_manifest_count(2)==1,
                "bad version dropped");
            fprintf(stderr,"flow: file manifest ok (2 -> 1 entries)\n");
        }
        /* Sealed blob maps (§11.2 user sounds): Bob's sealed
           {"v":1,"blobs":[{sha256,blob}]} records store per member.
           Unknown members read -1, small caps fail closed, an update
           replaces the store, and an unknown version drops. */
        {
            CsBlobEntry sent[2], got[4], one[1];
            char *json=NULL, *b64=NULL;
            uint8_t *enc=NULL, nonce[24];
            size_t enclen=0, k;
            cJSON *req=NULL;
            int tries, n;
            memset(sent,0,sizeof(sent));
            memset(sent[0].sha256,0xaa,sizeof(sent[0].sha256));
            strcpy(sent[0].blob,"b01");
            memset(sent[1].sha256,0xbb,sizeof(sent[1].sha256));
            strcpy(sent[1].blob,"b02");
            CHECK(collab_samples_blobmap_count(2)==-1,
                "unknown blobmap -1");
            CHECK(collab_samples_blobmap_count(99)==-1,
                "unknown member -1");
            json=cs_blobmap_build(sent,2);
            CHECK(json!=NULL,"blob map build");
            for (k=0;k<sizeof(nonce);k++)
                nonce[k]=(uint8_t)(0xf3+k);
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                (const uint8_t *)json,strlen(json),&enc,
                &enclen),"bob blob map seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","sealed_msg");
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
            for (tries=0;tries<50 &&
                    collab_samples_blobmap_count(2)!=2;tries++)
                CHECK(collab_poll(1000)>=0,"alice blob map poll");
            CHECK(collab_samples_blobmap_count(2)==2,
                "two blob entries stored");
            n=collab_samples_blobmap(2,got,4);
            CHECK(n==2,"blob map copy");
            CHECK(!memcmp(got[0].sha256,sent[0].sha256,32) &&
                !strcmp(got[0].blob,sent[0].blob),
                "first blob entry matches");
            CHECK(!memcmp(got[1].sha256,sent[1].sha256,32) &&
                !strcmp(got[1].blob,sent[1].blob),
                "second blob entry matches");
            CHECK(collab_samples_blobmap(2,got,1)==-1,
                "small cap fails");
            CHECK(collab_samples_blobmap(99,got,4)==-1,
                "unknown copy -1");
            /* find() resolves the fetch key: present hits, absent
               misses. */
            CHECK(cs_blobmap_find(got,(size_t)n,sent[0].sha256)==0,
                "blob find hit");
            {
                uint8_t missing[32];
                memset(missing,0xcc,sizeof(missing));
                CHECK(cs_blobmap_find(got,(size_t)n,missing)==-1,
                    "blob find miss");
            }
            /* Update replaces: one entry with a new id. */
            memset(one,0,sizeof(one));
            memset(one[0].sha256,0xaa,sizeof(one[0].sha256));
            strcpy(one[0].blob,"b03");
            json=cs_blobmap_build(one,1);
            CHECK(json!=NULL,"blob update build");
            for (k=0;k<sizeof(nonce);k++)
                nonce[k]=(uint8_t)(0xf4+k);
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                (const uint8_t *)json,strlen(json),&enc,
                &enclen),"bob blob update seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","sealed_msg");
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
            for (tries=0;tries<50 &&
                    collab_samples_blobmap_count(2)!=1;tries++)
                CHECK(collab_poll(1000)>=0,"alice blob update poll");
            CHECK(collab_samples_blobmap_count(2)==1,
                "blob update replaces");
            n=collab_samples_blobmap(2,got,4);
            CHECK(n==1 && !strcmp(got[0].blob,"b03"),
                "updated blob stored");
            /* Unknown future version drops: the store keeps the last
               good record. */
            {
                const char *bad="{\"v\":2,\"blobs\":[]}";
                for (k=0;k<sizeof(nonce);k++)
                    nonce[k]=(uint8_t)(0xf5+k);
                CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                    CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                    (const uint8_t *)bad,strlen(bad),&enc,
                    &enclen),"bob bad blob version seal");
                b64=malloc(4*((enclen+2)/3)+1);
                CHECK(b64!=NULL,"oom");
                b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
                sodium_memzero(enc,enclen);
                free(enc);
                req=cJSON_CreateObject();
                cJSON_AddStringToObject(req,"t","sealed_msg");
                cJSON_AddStringToObject(req,"enc",b64);
                free(b64);
                raw_send_json(&bob,req);
                cJSON_Delete(req);
            }
            for (tries=0;tries<5;tries++)
                CHECK(collab_poll(1000)>=0,"alice blob bad-version settle");
            CHECK(collab_samples_blobmap_count(2)==1,
                "bad blob version dropped");
            fprintf(stderr,"flow: blob map ok (2 -> 1 entries)\n");
        }
        /* Blob fetch (§11.2 user sounds): Bob PUTs ciphertext over plain
           HTTP with his resume bearer; Alice fetches by id through the
           new client API, which verifies size and SHA-256 before
           surfacing a single byte. Unknown ids, tampered bytes and
           absurd sizes fail closed with nothing out. */
        {
            static const uint8_t wave[]="wave-bytes-0123456789";
            static const uint8_t other[]="ZZZZZZZZZZZZZZZZZZZZ";
            uint8_t digest[32], wrong[32];
            uint8_t *got=NULL;
            size_t gotlen=0;
            CHECK(bob_resume_b64[0]!=0,"bob resume captured");
            crypto_hash_sha256(digest,wave,sizeof(wave));
            crypto_hash_sha256(wrong,other,sizeof(other));
            CHECK(bob_blob_put(url,bob_resume_b64,"f1",wave,
                sizeof(wave))==200,"bob blob put");
            CHECK(collab_samples_fetch_blob("f1",digest,sizeof(wave),
                &got,&gotlen)==1,"alice fetch ok");
            CHECK(gotlen==sizeof(wave) && !memcmp(got,wave,
                sizeof(wave)),"fetch bytes exact");
            free(got);
            got=NULL;
            CHECK(collab_samples_fetch_blob("nope",digest,sizeof(wave),
                &got,&gotlen)==0,"unknown id fails");
            CHECK(got==NULL && gotlen==0,"nothing out on miss");
            CHECK(bob_blob_put(url,bob_resume_b64,"f2",other,
                sizeof(other))==200,"bob tampered put");
            CHECK(collab_samples_fetch_blob("f2",digest,sizeof(wave),
                &got,&gotlen)==0,"tampered bytes fail");
            CHECK(got==NULL && gotlen==0,"nothing out on mismatch");
            CHECK(collab_samples_fetch_blob("f1",digest,
                CS_BLOB_FILE_MAX+1u,&got,&gotlen)==0,
                "oversize claim fails fast");
            CHECK(collab_samples_fetch_blob("a/b",digest,sizeof(wave),
                &got,&gotlen)==0,"bad id fails");
            CHECK(collab_samples_fetch_blob(NULL,digest,sizeof(wave),
                &got,&gotlen)==0,"null id fails");
            CHECK(collab_samples_fetch_blob("f1",NULL,sizeof(wave),
                &got,&gotlen)==0,"null hash fails");
            CHECK(collab_samples_fetch_blob("f2",wrong,sizeof(other),
                &got,&gotlen)==1,"fetch second blob ok");
            CHECK(gotlen==sizeof(other) && !memcmp(got,other,
                sizeof(other)),"second bytes exact");
            free(got);
            got=NULL;
            fprintf(stderr,"flow: blob fetch ok (verify-then-surface)\n");
        }
    }
    /* Hook wiring (§11.2/11.3): Bob publishes a file manifest with one
       entry backed by his blob map and one unbacked entry, plus the
       ciphertext PUT. The next eval's pre-activation hook imports the
       verified bytes into the user store and records the other entry
       as missing; the UI query APIs must show exactly that. */
    {
        static const uint8_t shared[]="shared-bytes-0123456789";
        CsManifestEntry entries[2];
        CsBlobEntry maps[1];
        uint8_t digest[32], other[32], *enc=NULL;
        char *json=NULL, *b64=NULL, path[1400];
        cJSON *req=NULL;
        size_t enclen=0, k;
        int tries, n;
        const char *dirs[]={"sounds","sounds/assets"};
        for (k=0;k<2;k++) {
            (void)snprintf(path,sizeof(path),"%s/%s",test_sound_root,
                dirs[k]);
            CHECK(mkdir(path,0700)==0 || errno==EEXIST,"sound dir");
        }
        crypto_hash_sha256(digest,shared,sizeof(shared));
        memset(other,0x77,sizeof(other));
        CHECK(collab_samples_missing_count()==0,"no missing yet");
        CHECK(bob_blob_put(url,bob_resume_b64,"sh1",shared,
            sizeof(shared))==200,"bob shared put");
        memset(entries,0,sizeof(entries));
        (void)snprintf(entries[0].name,sizeof(entries[0].name),
            "%s","missone");
        (void)snprintf(entries[0].url,sizeof(entries[0].url),"%s",
            "https://example.invalid/miss.wav");
        memcpy(entries[0].sha256,other,32);
        entries[0].size=10;
        (void)snprintf(entries[1].name,sizeof(entries[1].name),
            "%s","shared");
        entries[1].idx=0;
        (void)snprintf(entries[1].url,sizeof(entries[1].url),"%s",
            "user://shared/0.wav");
        memcpy(entries[1].sha256,digest,32);
        entries[1].size=sizeof(shared);
        memset(maps,0,sizeof(maps));
        memcpy(maps[0].sha256,digest,32);
        (void)snprintf(maps[0].blob,sizeof(maps[0].blob),"%s","sh1");
        /* Publish manifest then blob map; both sealed type 5. */
        for (k=0;k<2;k++) {
            json=k?cs_blobmap_build(maps,1):
                cs_manifest_build(entries,2);
            CHECK(json!=NULL,"hook record build");
            {
                uint8_t nonce[24];
                for (size_t j=0;j<sizeof(nonce);j++)
                    nonce[j]=(uint8_t)((k?0xfa:0xf9)+j);
                CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                    CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                    (const uint8_t *)json,strlen(json),&enc,
                    &enclen),"hook record seal");
            }
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            enc=NULL;
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","sealed_msg");
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
        }
        for (tries=0;tries<50;tries++) {
            CHECK(collab_poll(1000)>=0,"hook records poll");
            n=collab_samples_manifest_count(2);
            if (n==2 && collab_samples_blobmap_count(2)==1) break;
        }
        CHECK(n==2 && collab_samples_blobmap_count(2)==1,
            "hook records stored");
        /* The next Bob eval (sent below) drives the hook; assertions
           follow 'alice applied' in the block below. */
    }
    /* Bob's sealed eval reaches Alice, stages at the shared instant, and
       Alice's ack relays back with the director's eval_seq. */
    char *bob_good_enc=NULL;
    {
        char *json=NULL, *b64=NULL;
        uint8_t *enc=NULL, nonce[24];
        size_t enclen=0, k;
        cJSON *req=NULL;
        for (k=0;k<sizeof(nonce);k++) nonce[k]=(uint8_t)(0xc0+k);
        json=ccr_eval_json(1,++bob_seq,"$: note(67).s('sine')");
        CHECK(json!=NULL,"bob eval json");
        CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,CCR_CTRL_EVAL,1,
            bob_pk,bob_sk,nonce,(const uint8_t *)json,strlen(json),&enc,
            &enclen),"bob seal");
        free(json);
        b64=malloc(4*((enclen+2)/3)+1);
        CHECK(b64!=NULL,"oom");
        b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
        sodium_memzero(enc,enclen);
        free(enc);
        bob_good_enc=b64;
        req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",1);
        cJSON_AddStringToObject(req,"enc",b64);
        raw_send_json(&bob,req);
        cJSON_Delete(req);
    }
    msg=RAW_EXPECT(&bob,"eval",10000);
    {
        const cJSON *seq=cJSON_GetObjectItemCaseSensitive(msg,"eval_seq");
        const cJSON *at=cJSON_GetObjectItemCaseSensitive(msg,"at_cycle");
        const cJSON *slot=cJSON_GetObjectItemCaseSensitive(msg,"slot");
        const cJSON *enc=cJSON_GetObjectItemCaseSensitive(msg,"enc");
        CHECK(cJSON_IsNumber(seq),"bob eval seq");
        eval_seq=(uint64_t)seq->valuedouble;
        CHECK(eval_seq>1,"bob eval seq after acceptance probes");
        CHECK(cJSON_IsArray(at) && cJSON_GetArraySize(at)==2,"cycle pair");
        eval_cycle=(double)cJSON_GetArrayItem(at,0)->valuedouble/
            (double)cJSON_GetArrayItem(at,1)->valuedouble;
        CHECK(isfinite(eval_cycle) && eval_cycle>0,"at_cycle");
        CHECK(cJSON_IsNumber(slot) && slot->valuedouble==1,"slot");
        CHECK(cJSON_IsString(enc),"enc");
    }
    cJSON_Delete(msg);
    fprintf(stderr,"flow: bob eval broadcast (seq %llu)\n",
        (unsigned long long)eval_seq);
    {
        int tries, checked0, fetched0, mism0, wcalls0, wok0;
        int checked1, fetched1, mism1, wcalls1, wok1;
        CollabCap pending_cap;
        char scope[640], pending_scope[640], pending_target[256];
        CHECK(collab_consent_room(scope,sizeof(scope)) &&
            collab_allow(COLLAB_CAP_SAMPLES,scope,"example.invalid"),
            "authorize web prefetch fixture");
        collab_samples_prefetch_stats(&checked0,&fetched0,&mism0);
        websamp_prefetch_stats(&wcalls0,&wok0);
        for (tries=0;tries<50 && collab_last_eval_seq()<eval_seq;tries++)
            CHECK(collab_poll(2000)>=0,"alice eval poll");
        CHECK(collab_last_eval_seq()==eval_seq,"alice applied");
        CHECK(user_sounds_slot_count("shared")==-1,"shared sound still absent");
        CHECK(collab_consent_pending_get(&pending_cap,pending_scope,
            sizeof(pending_scope),pending_target,sizeof(pending_target)) &&
            pending_cap==COLLAB_CAP_SHARED_SOUND && !strcmp(pending_scope,scope) &&
            !strcmp(pending_target,"shared"),"shared sound asks for consent");
        CHECK(collab_deny(COLLAB_CAP_SHARED_SOUND,scope,"shared"),"deny import");
        collab_consent_pending_clear();
        for (tries=0;tries<200 && user_sounds_slot_count("shared")<0;tries++) {
            websamp_prefetch_stats(&wcalls1,&wok1);
            if (wcalls1>wcalls0) break;
            CHECK(collab_poll(25)>=0,"web prefetch poll");
        }
        CHECK(user_sounds_slot_count("shared")==-1,"denial leaves store untouched");
        CHECK(collab_allow(COLLAB_CAP_SHARED_SOUND,scope,"shared"),"approve import");
        for (tries=0;tries<200 && user_sounds_slot_count("shared")==-1;tries++)
            CHECK(collab_poll(25)>=0,"shared sound poll");
        {
            collab_samples_prefetch_stats(&checked1,&fetched1,&mism1);
            websamp_prefetch_stats(&wcalls1,&wok1);
            CHECK(checked1>checked0,"prefetch hook checked manifest");
            CHECK(wcalls1>wcalls0,"prefetch attempted through websamp");
            fprintf(stderr,"flow: prefetch trace checked %d->%d "
                "fetched %d->%d mismatch %d->%d websamp %d->%d\n",
                checked0,checked1,fetched0,fetched1,mism0,mism1,
                wcalls0,wcalls1);
        }
        /* Blob fallback ran: verified bytes imported into the user
           store, and the unbacked entry surfaced as a missing sound. */
        {
            char fpath[1400];
            uint8_t got[sizeof("shared-bytes-0123456789")];
            FILE *f;
            uint32_t mem[32];
            char names[32][64];
            int idxs[32], n, found=0, k;
            CHECK(fetched1>fetched0,"blob fetched and imported");
            CHECK(user_sounds_slot_count("shared")==1,
                "shared slot imported");
            CHECK(user_sounds_slot_file("shared",0,fpath,
                sizeof(fpath))==1,"imported path resolves");
            f=fopen(fpath,"rb");
            CHECK(f!=NULL,"imported file open");
            CHECK(fread(got,1,sizeof(got),f)==sizeof(got),
                "imported bytes");
            CHECK(!memcmp(got,"shared-bytes-0123456789",sizeof(got)),
                "imported bytes exact");
            CHECK(fclose(f)==0,"imported file close");
            CHECK(collab_samples_missing_count()==1,
                "one missing sound recorded");
            n=collab_samples_missing(mem,names,idxs,32);
            CHECK(n==1,"missing list copy");
            for (k=0;k<n;k++)
                if (mem[k]==2 && !strcmp(names[k],"missone") &&
                    idxs[k]==0)
                    found=1;
            CHECK(found,"missing entry is (2,missone,0)");
            CHECK(collab_samples_any_mismatch()==1,
                "missing sound warns in UI");
            fprintf(stderr,"flow: hook import + missing ok\n");
        }
    }
    fprintf(stderr,"flow: alice applied\n");
    msg=RAW_EXPECT(&bob,"ack",10000);
    {
        const cJSON *ref=cJSON_GetObjectItemCaseSensitive(msg,"ref");
        CHECK(cJSON_IsNumber(ref) &&
            (uint64_t)ref->valuedouble==eval_seq,"ack ref");
        CHECK(!cJSON_GetObjectItemCaseSensitive(msg,"late_by"),
            "no late_by on time");
    }
    cJSON_Delete(msg);
    run_ticks(106.5,60);
    {
        TaggedKey keys[64];
        int n=drain_tagged(keys,64), found=0;
        for (i=0;i<n;i++) {
            if (keys[i].freq>391 && keys[i].freq<393 && keys[i].slot==1)
                found=1;
        }
        if (!found) {
            fprintf(stderr,"bob eval: %d events",n);
            for (i=0;i<n && i<16;i++)
                fprintf(stderr," (%.1f,%.1f,s%d)",keys[i].time,keys[i].freq,
                    keys[i].slot);
            fprintf(stderr,"\n");
        }
        CHECK(found,"alice hears bob slot 1");
    }
    /* A bogus seal is dropped without staging; the session stays healthy
       and a duplicate of the good eval is a no-op (no second ack). */
    {
        cJSON *req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",1);
        cJSON_AddStringToObject(req,"enc","bogus");
        raw_send_json(&bob,req);
        cJSON_Delete(req);
    }
    {
        int tries;
        for (tries=0;tries<10;tries++)
            CHECK(collab_poll(1000)>=0,"alice bogus poll");
    }
    CHECK(collab_last_eval_seq()==eval_seq,"bogus dropped");
    {
        /* The director still rebroadcasts the bogus body (it never
           decrypts); drain it so the dup check below sees only its own
           frames. */
        cJSON *bogus=raw_recv(&bob,10000);
        const cJSON *t=bogus?cJSON_GetObjectItemCaseSensitive(bogus,"t"):
            NULL;
        CHECK(bogus && cJSON_IsString(t) &&
            !strcmp(t->valuestring,"eval"),"bogus rebroadcast");
        cJSON_Delete(bogus);
    }
    /* A duplicate of the good eval (same author seq) is a no-op: no
       re-activation, no second ack. */
    {
        cJSON *req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",1);
        cJSON_AddStringToObject(req,"enc",bob_good_enc);
        raw_send_json(&bob,req);
        cJSON_Delete(req);
    }
    {
        int tries;
        for (tries=0;tries<10;tries++)
            CHECK(collab_poll(1000)>=0,"alice dup poll");
    }
    CHECK(collab_last_eval_seq()==eval_seq,"dup dropped");
    {
        /* The director still rebroadcasts the duplicate, but Alice's
           per-author seq gate drops it: no re-activation, no ack. */
        cJSON *dup=raw_recv(&bob,10000);
        const cJSON *t=dup?cJSON_GetObjectItemCaseSensitive(dup,"t"):NULL;
        CHECK(dup && cJSON_IsString(t) && !strcmp(t->valuestring,"eval"),
            "dup rebroadcast");
        cJSON_Delete(dup);
        {
            cJSON *extra=raw_recv(&bob,1500);
            if (extra) {
                char *dump=cJSON_PrintUnformatted(extra);
                fprintf(stderr,"unexpected frame after dup: %s\n",
                    dump?dump:"null");
                free(dump);
                cJSON_Delete(extra);
            }
            CHECK(extra==NULL,"no second ack");
        }
    }
    free(bob_good_enc);
    /* Per-entry mismatch UI (§11.3, TODO M5 acceptance): with HOME
       pointed at a scratch cache, a manifest entry whose bytes are on
       disk verifies clean; flipping one byte records (member,name,idx)
       and surfaces through the query API; a corrected manifest clears
       it again. Hook evals are self-contained (own eval/ack cycles). */
    {
        char home_tmp[]="/tmp/tompouce-flow-prefetch-XXXXXX";
        const char *old_home=getenv("HOME");
        char saved_home[1024]="";
        char cache_path[512], sub[512];
        const char *mm_url="https://example.invalid/mm0.wav";
        static const unsigned char wav[52]={
            'R','I','F','F',44,0,0,0,'W','A','V','E','f','m','t',' ',
            16,0,0,0,1,0,1,0,68,172,0,0,16,177,2,0,2,0,16,0,
            'd','a','t','a',8,0,0,0,0,0,0,0,0,0,0,0};
        CsManifestEntry mm, got[4];
        uint8_t fdigest[32];
        uint64_t fsize=0;
        uint64_t mseq;
        FILE *wf;
        int tries, n, base_mism;
        CHECK(mkdtemp(home_tmp)!=NULL,"mktemp home");
        if (old_home) snprintf(saved_home,sizeof(saved_home),"%s",old_home);
        CHECK(setenv("HOME",home_tmp,1)==0,"scratch HOME");
        CHECK(websamp_cache_path_for_url(mm_url,cache_path,
            sizeof(cache_path))==1,"mapped cache path");
        snprintf(sub,sizeof(sub),"%s/.cache",home_tmp);
        CHECK(mkdir(sub,0700)==0 || errno==EEXIST,"cache dir");
        snprintf(sub,sizeof(sub),"%s/.cache/tompouce",home_tmp);
        CHECK(mkdir(sub,0700)==0 || errno==EEXIST,"cache dir");
        snprintf(sub,sizeof(sub),"%s/.cache/tompouce/web",home_tmp);
        CHECK(mkdir(sub,0700)==0 || errno==EEXIST,"cache dir");
        wf=fopen(cache_path,"wb");
        CHECK(wf!=NULL,"cache write");
        CHECK(fwrite(wav,1,sizeof(wav),wf)==sizeof(wav),"cache bytes");
        CHECK(fclose(wf)==0,"cache close");
        CHECK(cs_manifest_hash_file(cache_path,fdigest,&fsize)==1 &&
            fsize==sizeof(wav),"hash fixture");
        memset(&mm,0,sizeof(mm));
        strcpy(mm.name,"mm");
        mm.idx=0;
        strcpy(mm.url,mm_url);
        memcpy(mm.sha256,fdigest,sizeof(mm.sha256));
        mm.size=fsize;
        /* Matching manifest: stored, and the hook verifies clean. */
        {
            char *json=cs_manifest_build(&mm,1);
            uint8_t *enc=NULL, nonce[24];
            size_t enclen=0, k;
            char *b64;
            cJSON *req;
            CHECK(json!=NULL,"mm build");
            for (k=0;k<sizeof(nonce);k++)
                nonce[k]=(uint8_t)(0xf3+k);
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                (const uint8_t *)json,strlen(json),&enc,
                &enclen),"mm seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","sealed_msg");
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
        }
        for (tries=0;tries<50;tries++) {
            CHECK(collab_poll(1000)>=0,"mm store poll");
            n=collab_samples_manifest(2,got,4);
            if (n==1 && !memcmp(got[0].sha256,fdigest,32)) break;
        }
        CHECK(n==1 && !strcmp(got[0].name,"mm") &&
            !strcmp(got[0].url,mm_url),"mm stored");
        base_mism=collab_samples_entry_mismatch_count();
        {
            char *json=ccr_eval_json(1,++bob_seq,
                "$: note(67).s('sine')");
            uint8_t *enc=NULL, nonce[24];
            size_t enclen=0, k;
            char *b64;
            cJSON *req;
            CHECK(json!=NULL,"mm eval json");
            for (k=0;k<sizeof(nonce);k++)
                nonce[k]=(uint8_t)(0xc8+k);
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,CCR_CTRL_EVAL,1,
                bob_pk,bob_sk,nonce,(const uint8_t *)json,strlen(json),
                &enc,&enclen),"mm eval seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","eval_req");
            cJSON_AddNumberToObject(req,"slot",1);
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
        }
        msg=RAW_EXPECT(&bob,"eval",10000);
        {
            const cJSON *seq=cJSON_GetObjectItemCaseSensitive(msg,
                "eval_seq");
            CHECK(cJSON_IsNumber(seq),"mm eval seq");
            mseq=(uint64_t)seq->valuedouble;
        }
        cJSON_Delete(msg);
        {
            int tries2;
            for (tries2=0;tries2<50 &&
                    collab_last_eval_seq()<mseq;tries2++)
                CHECK(collab_poll(2000)>=0,"mm eval poll");
            CHECK(collab_last_eval_seq()==mseq,"mm eval applied");
        }
        CHECK(collab_samples_entry_mismatch_count()==base_mism,
            "matching bytes verify clean");
        msg=RAW_EXPECT(&bob,"ack",10000);
        cJSON_Delete(msg);
        /* Producer side of §11.2: the real client publishes the sample
           files it actually loaded. Alice registers the cached mm map
           and her staged eval must seal that manifest to the room. */
        {
            char sample_code[256];
            uint64_t before_seq=collab_last_eval_seq();
            int found=0, share_manifest=0, share_blobs=0;
            uint8_t share_digest[32];
            char share_blob[CS_BLOB_ID_MAX]="";
            crypto_hash_sha256(share_digest,wav,sizeof(wav));
            CHECK(user_sounds_import_bytes("sharealice",0,"wav",wav,
                sizeof(wav),share_digest)==1,"share fixture import");
            CHECK(collab_sample_share("sharealice",1),
                "share opt-in persisted");
            CHECK(collab_sample_shared("sharealice"),
                "share opt-in visible");
            collab_consent_reload();
            CHECK(collab_sample_shared("sharealice"),
                "share opt-in reloads");
            /* Keep slot 0's pattern (note 62 + slider) intact: later
               sections rely on its 293 Hz events. */
            CHECK(snprintf(sample_code,sizeof(sample_code),
                "samples({ mm: '%s' });\n"
                "$: note(62).s('sine').gain(slider(.5,0,1,.1))",
                mm_url)<(int)sizeof(sample_code),"sample code fits");
            CHECK(collab_eval_send(0,sample_code,err,sizeof(err)),err);
            for (tries=0;tries<50 &&
                    collab_last_eval_seq()==before_seq;tries++)
                CHECK(collab_poll(2000)>=0,"producer eval poll");
            CHECK(collab_last_eval_seq()!=before_seq,
                "producer eval applied");
            char share_hex[65];
            sodium_bin2hex(share_hex,sizeof(share_hex),share_digest,32);
            for (tries=0;tries<120 &&
                    !(found && share_manifest && share_blobs);tries++) {
                const cJSON *type, *from, *enc_item;
                uint8_t *raw=NULL, *plain=NULL;
                size_t rawlen=0, plainlen=0, b64len;
                CHECK(collab_poll(0)>=0,"producer sample job poll");
                cJSON *fr=raw_recv(&bob,100);
                if (!fr) continue;
                type=cJSON_GetObjectItemCaseSensitive(fr,"t");
                if (!cJSON_IsString(type) ||
                    strcmp(type->valuestring,"sealed_msg")) {
                    cJSON_Delete(fr);
                    continue;
                }
                from=cJSON_GetObjectItemCaseSensitive(fr,"from");
                enc_item=cJSON_GetObjectItemCaseSensitive(fr,"enc");
                CHECK(cJSON_IsNumber(from) &&
                    (uint32_t)from->valuedouble==1 &&
                    cJSON_IsString(enc_item) && enc_item->valuestring,
                    "producer manifest frame");
                b64len=strlen(enc_item->valuestring);
                raw=malloc(b64len*3/4+4);
                CHECK(raw!=NULL,"producer raw alloc");
                CHECK(cp_b64_decode(enc_item->valuestring,raw,
                    b64len*3/4+4,&rawlen),"producer b64");
                if (ccr_open_ctrl_typed(bob_sub,TEST_ROOM,0,
                        CCR_CTRL_MANIFEST,0,alice_pk,raw,rawlen,&plain,
                        &plainlen,NULL,NULL,NULL)==1) {
                    cJSON *rec=cJSON_ParseWithLength(
                        (const char *)plain,plainlen);
                    const cJSON *entries=cJSON_IsObject(rec)?
                        cJSON_GetObjectItemCaseSensitive(rec,"entries"):NULL;
                    const cJSON *blobs=cJSON_IsObject(rec)?
                        cJSON_GetObjectItemCaseSensitive(rec,"blobs"):NULL;
                    const cJSON *entry=NULL;
                    cJSON_ArrayForEach(entry,entries) {
                        const cJSON *name=cJSON_GetObjectItemCaseSensitive(
                            entry,"name");
                        const cJSON *idx=cJSON_GetObjectItemCaseSensitive(
                            entry,"idx");
                        const cJSON *url=cJSON_GetObjectItemCaseSensitive(
                            entry,"url");
                        const cJSON *sha=cJSON_GetObjectItemCaseSensitive(
                            entry,"sha256");
                        if (cJSON_IsString(name) &&
                            !strcmp(name->valuestring,"mm") &&
                            cJSON_IsNumber(idx) && idx->valuedouble==0 &&
                            cJSON_IsString(url) &&
                            !strcmp(url->valuestring,mm_url) &&
                            cJSON_IsString(sha) &&
                            strlen(sha->valuestring)==64)
                            found=1;
                        if (cJSON_IsString(name) &&
                            !strcmp(name->valuestring,"sharealice") &&
                            cJSON_IsNumber(idx) && idx->valuedouble==0 &&
                            cJSON_IsString(sha) &&
                            !strcmp(sha->valuestring,share_hex))
                            share_manifest=1;
                    }
                    cJSON_ArrayForEach(entry,blobs) {
                        const cJSON *sha=cJSON_GetObjectItemCaseSensitive(
                            entry,"sha256");
                        const cJSON *blob=cJSON_GetObjectItemCaseSensitive(
                            entry,"blob");
                        if (cJSON_IsString(sha) &&
                            !strcmp(sha->valuestring,share_hex) &&
                            cJSON_IsString(blob) && blob->valuestring)
                            snprintf(share_blob,sizeof(share_blob),"%s",
                                blob->valuestring);
                        if (share_blob[0]) share_blobs=1;
                    }
                    cJSON_Delete(rec);
                }
                sodium_memzero(plain,plainlen);
                free(plain);
                free(raw);
                cJSON_Delete(fr);
            }
            CHECK(found,"alice publishes her loaded sample manifest");
            CHECK(share_manifest,"shared user sound reaches the manifest");
            CHECK(share_blobs && share_blob[0],
                "shared user sound blob map reaches the room");
            {
                uint8_t *got=NULL, imported_digest[32];
                size_t gotlen=0;
                uint64_t imported_size=0;
                char imported_path[1400];
                CHECK(collab_samples_fetch_blob(share_blob,share_digest,
                    sizeof(wav),&got,&gotlen)==1,"shared blob fetch");
                CHECK(gotlen==sizeof(wav) &&
                    !memcmp(got,wav,sizeof(wav)),"shared blob bytes");
                CHECK(user_sounds_import_bytes("sharepeer",0,"wav",got,
                    gotlen,share_digest)==1,"shared blob import");
                sodium_memzero(got,gotlen);
                free(got);
                CHECK(user_sounds_slot_count("sharepeer")==1,
                    "imported shared sound present");
                CHECK(user_sounds_slot_file("sharepeer",0,imported_path,
                    sizeof(imported_path))==1,"imported shared path");
                CHECK(cs_manifest_hash_file(imported_path,imported_digest,
                    &imported_size)==1 &&
                    imported_size==sizeof(wav) &&
                    !memcmp(imported_digest,share_digest,32),
                    "imported shared bytes match");
            }
            fprintf(stderr,"flow: shared user sound upload/fetch/import ok\n");
            fprintf(stderr,"flow: producer manifest ok\n");
        }
        /* Flip one byte: the next hook run records (2,"mm",0). */
        wf=fopen(cache_path,"r+b");
        CHECK(wf!=NULL,"cache reopen");
        CHECK(fseek(wf,40,SEEK_SET)==0,"cache seek");
        CHECK(fputc('Q',wf)=='Q',"cache flip");
        CHECK(fclose(wf)==0,"cache close2");
        collab_samples_prefetch_stats(NULL,NULL,&n);
        {
            int before_mism=n;
            char *json=ccr_eval_json(1,++bob_seq,
                "$: note(67).s('sine')");
            uint8_t *enc=NULL, nonce[24];
            size_t enclen=0, k;
            char *b64;
            cJSON *req;
            CHECK(json!=NULL,"mm eval2 json");
            for (k=0;k<sizeof(nonce);k++)
                nonce[k]=(uint8_t)(0xc9+k);
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,CCR_CTRL_EVAL,1,
                bob_pk,bob_sk,nonce,(const uint8_t *)json,strlen(json),
                &enc,&enclen),"mm eval2 seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","eval_req");
            cJSON_AddNumberToObject(req,"slot",1);
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
            msg=RAW_EXPECT(&bob,"eval",10000);
            {
                const cJSON *seq=cJSON_GetObjectItemCaseSensitive(msg,
                    "eval_seq");
                CHECK(cJSON_IsNumber(seq),"mm eval2 seq");
                mseq=(uint64_t)seq->valuedouble;
            }
            cJSON_Delete(msg);
            {
                int tries2;
                for (tries2=0;tries2<50 &&
                        collab_last_eval_seq()<mseq;tries2++)
                    CHECK(collab_poll(2000)>=0,"mm eval2 poll");
                CHECK(collab_last_eval_seq()==mseq,"mm eval2 applied");
            }
            CHECK(collab_samples_entry_mismatch_count()==base_mism+1,
                "flipped byte recorded");
            collab_samples_prefetch_stats(NULL,NULL,&n);
            CHECK(n==before_mism+1,"mismatch counter advanced");
            {
                uint32_t members[32];
                char names[32][64];
                int idxs[32], gotn, found=0, k;
                CHECK(collab_samples_any_mismatch()==1,
                    "any-mismatch warns");
                gotn=collab_samples_entry_mismatches(members,names,idxs,
                    32);
                CHECK(gotn==base_mism+1,"list count");
                for (k=0;k<gotn;k++)
                    if (members[k]==2 && !strcmp(names[k],"mm") &&
                        idxs[k]==0)
                        found=1;
                CHECK(found,"list holds (2,mm,0)");
                CHECK(collab_samples_entry_mismatches(NULL,NULL,NULL,0)
                    ==0,"null query safe");
            }
            msg=RAW_EXPECT(&bob,"ack",10000);
            cJSON_Delete(msg);
        }
        /* Corrected manifest (hash of the flipped bytes) clears it. */
        CHECK(cs_manifest_hash_file(cache_path,fdigest,&fsize)==1,
            "hash flipped");
        memcpy(mm.sha256,fdigest,sizeof(mm.sha256));
        mm.size=fsize;
        {
            char *json=cs_manifest_build(&mm,1);
            uint8_t *enc=NULL, nonce[24];
            size_t enclen=0, k;
            char *b64;
            cJSON *req;
            CHECK(json!=NULL,"mm fix build");
            for (k=0;k<sizeof(nonce);k++)
                nonce[k]=(uint8_t)(0xf4+k);
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,
                CCR_CTRL_MANIFEST,0,bob_pk,bob_sk,nonce,
                (const uint8_t *)json,strlen(json),&enc,
                &enclen),"mm fix seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","sealed_msg");
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
        }
        for (tries=0;tries<50;tries++) {
            CHECK(collab_poll(1000)>=0,"mm fix poll");
            n=collab_samples_manifest(2,got,4);
            if (n==1 && !memcmp(got[0].sha256,fdigest,32)) break;
        }
        CHECK(n==1,"mm fix stored");
        CHECK(collab_samples_entry_mismatch_count()==base_mism,
            "corrected manifest clears");
        if (old_home) CHECK(setenv("HOME",saved_home,1)==0,"HOME back");
        else CHECK(unsetenv("HOME")==0,"HOME unset");
        CHECK(remove(cache_path)==0,"cache rm");
        snprintf(sub,sizeof(sub),"%s/.cache/tompouce/web",home_tmp);
        CHECK(rmdir(sub)==0,"cache rmdir");
        snprintf(sub,sizeof(sub),"%s/.cache/tompouce",home_tmp);
        CHECK(rmdir(sub)==0,"cache rmdir");
        snprintf(sub,sizeof(sub),"%s/.cache",home_tmp);
        CHECK(rmdir(sub)==0,"cache rmdir");
        CHECK(rmdir(home_tmp)==0,"home rmdir");
        fprintf(stderr,"flow: entry mismatch ok (match, flip, clear)\n");
    }
    /* Nick change: Alice's sealed profile_update reaches Bob, verifies
       against her key, and renders her new nick. */
    {
        char err[256]="";
        const cJSON *profile=NULL;
        const char *enc=NULL;
        uint8_t *raw=NULL, *plain=NULL;
        size_t rawlen=0, plainlen=0, b64len=0;
        char nick[64]="", color[64]="";
        CHECK(collab_nick_set("alice-flow",err,sizeof(err)),"alice nick");
        CHECK(collab_send_profile_update(err,sizeof(err)),"profile send");
        msg=RAW_EXPECT(&bob,"member_updated",10000);
        {
            const cJSON *member=cJSON_GetObjectItemCaseSensitive(msg,
                "member");
            profile=cJSON_IsObject(member)?
                cJSON_GetObjectItemCaseSensitive(member,"profile"):NULL;
        }
        CHECK(cJSON_IsString(profile),"updated profile");
        enc=profile->valuestring;
        b64len=strlen(enc);
        raw=malloc(b64len*3/4+4);
        CHECK(raw!=NULL,"oom");
        CHECK(cp_b64_decode(enc,raw,b64len*3/4+4,&rawlen),"profile b64");
        CHECK(ccr_open_ctrl_typed(bob_sub,TEST_ROOM,0,CCR_CTRL_PROFILE,0,
            alice_pk,raw,rawlen,&plain,&plainlen,NULL,NULL,NULL)==1,
            "profile open");
        free(raw);
        CHECK(ccr_profile_parse((const char *)plain,plainlen,nick,
            sizeof(nick),color,sizeof(color)),"profile parse");
        CHECK(!strcmp(nick,"alice-flow"),"profile nick");
        sodium_memzero(plain,plainlen);
        free(plain);
        cJSON_Delete(msg);
        {
            char alice_fp[17], bob_fp[17], expected[17], request[512];
            char encoded[384];
            char *profile_json=ccr_profile_json("alice-flow",NULL);
            int n, tries;
            CHECK(profile_json!=NULL,"duplicate profile JSON");
            CHECK(ccr_seal_ctrl(bob_sub,TEST_ROOM,0,CCR_CTRL_PROFILE,0,
                bob_pk,bob_sk,(const uint8_t *)profile_json,
                strlen(profile_json),&raw,&rawlen),"Bob signs duplicate nick");
            free(profile_json);
            b64e(raw,rawlen,encoded,sizeof(encoded));
            free(raw);
            n=snprintf(request,sizeof(request),
                "{\"t\":\"profile_update\",\"enc\":\"%s\"}",encoded);
            CHECK(n>0 && (size_t)n<sizeof(request) &&
                raw_send(&bob,request,(size_t)n,0),"Bob sends duplicate nick");
            for (tries=0;tries<20 &&
                    !collab_roster_fingerprint(2,bob_fp);tries++)
                CHECK(collab_poll(100)>=0,"duplicate nick roster poll");
            CHECK(collab_roster_fingerprint(2,bob_fp),
                "duplicate nick shows Bob's fingerprint");
            ccr_fingerprint(bob_pk,expected);
            CHECK(!strcmp(bob_fp,expected),"duplicate nick uses Bob's key");
            CHECK(collab_roster_fingerprint(collab_self_id(),alice_fp),
                "duplicate nick shows Alice's fingerprint");
            ccr_fingerprint(alice_pk,expected);
            CHECK(!strcmp(alice_fp,expected),"duplicate nick uses Alice's key");
        }
    }
    /* Shared-document typing sync: Alice's local edit is sealed and Bob
       verifies it; Bob's kind=1 and kind=3 frames apply on Alice with UI
       deltas. Slot 14 is Bob's independent Yjs shadow replica for room
       slot 0 (the public client is a singleton, so the scripted peer uses
       the same confined doc host with a different replica id). */
    {
        const int shadow=14;
        const char *prefix="A\303\247\360\237\230\200";
        char *text=NULL, *shadow_text=NULL, *deltas=NULL;
        uint8_t *update=NULL, *snapshot=NULL, *enc=NULL, *frame=NULL;
        uint8_t *plain=NULL, nonce[24];
        size_t update_len=0, snapshot_len=0, enclen=0, frame_len=0;
        size_t plainlen=0, payload_len=0, pos;
        const uint8_t *payload=NULL;
        CpBinHeader hdr;
        double typing_start, typing_ms;
        int tries, converged=0;
        CHECK(cd_slot_create(shadow,err,sizeof(err)),"shadow doc create");
        typing_start=now_seconds();
        CHECK(collab_submit_edit(0,0,0,prefix,err,sizeof(err)),err);
        text=collab_doc_text(0);
        CHECK(text && !strcmp(text,prefix),"alice local doc edit");
        free(text);
        text=NULL;
        frame=raw_expect_binary(&bob,&frame_len,10000);
        CHECK(frame!=NULL,"bob receives alice kind=1");
        CHECK(cp_parse_binary(frame,frame_len,&hdr,&payload,&payload_len)==
            CP_E_NONE,"alice binary header");
        CHECK(hdr.kind==1 && hdr.slot==0 && hdr.member==1 &&
            hdr.flags==0,"alice kind=1 routing");
        alice_first_bin_seq=hdr.seq;
        CHECK(alice_first_bin_seq>0,"alice binary seq starts at one");
        CHECK(ccr_open_frame(bob_frame,TEST_ROOM,hdr.epoch,hdr.slot,
            hdr.kind,hdr.seq,alice_pk,payload,payload_len,&plain,&plainlen)==1,
            "bob verifies alice kind=1 seal");
        CHECK(cd_apply_remote(shadow,plain,plainlen,&deltas,err,
            sizeof(err)),"bob shadow applies alice edit");
        typing_ms=(now_seconds()-typing_start)*1000.0;
        fprintf(stderr,"flow: alice->bob typing %.1f ms\n",typing_ms);
        CHECK(typing_ms>=0.0 && typing_ms<=200.0,
            "alice->bob typing converges within 200 ms");
        free(deltas);
        deltas=NULL;
        free(plain);
        plain=NULL;
        free(frame);
        frame=NULL;
        CHECK(collab_submit_edit(0,strlen(prefix),strlen(prefix),"",err,
            sizeof(err)),"empty local edit accepted");
        {
            /* No frame follows an empty local edit. A spontaneous
               director ping may land inside the window: answer it and
               keep waiting out the caller's 200 ms. */
            uint64_t deadline=raw_now_ms()+200u;
            int clean=1;
            for (;;) {
                uint8_t *quiet=NULL;
                size_t quiet_len=0;
                int quiet_binary=0;
                int64_t left=(int64_t)(deadline-raw_now_ms());
                cJSON *obj;
                if (left<=0) break;
                if (!raw_recv_frame(&bob,&quiet,&quiet_len,&quiet_binary,
                        left>60000?60000:(int)left)) {
                    free(quiet);
                    break;
                }
                if (quiet_binary) {
                    clean=0;
                    free(quiet);
                    break;
                }
                obj=cJSON_ParseWithLength((const char *)quiet,quiet_len);
                free(quiet);
                if (obj && raw_answer_ping(&bob,obj)) {
                    cJSON_Delete(obj);
                    continue;
                }
                cJSON_Delete(obj);
                clean=0;
                break;
            }
            CHECK(clean,"empty local edit sends no frame");
        }
        shadow_text=cd_text(shadow,err,sizeof(err));
        CHECK(shadow_text && !strcmp(shadow_text,prefix),
            "bob shadow matches alice");
        free(shadow_text);
        shadow_text=NULL;

        /* Bob appends B and sends a kind=1 update. */
        shadow_text=cd_text(shadow,err,sizeof(err));
        CHECK(shadow_text!=NULL,"bob shadow text");
        pos=strlen(shadow_text);
        free(shadow_text);
        shadow_text=NULL;
        typing_start=now_seconds();
        CHECK(cd_apply_local(shadow,pos,pos,"B",&update,&update_len,err,
            sizeof(err)),"bob local edit");
        for (pos=0;pos<sizeof(nonce);pos++) nonce[pos]=(uint8_t)(0xb0+pos);
        CHECK(ccr_seal_frame_nonce(bob_frame,TEST_ROOM,0,0,1,
            ++bob_bin_seq,bob_pk,bob_sk,nonce,update,update_len,&enc,
            &enclen),"bob kind=1 seal");
        frame=raw_make_binary(1,0,0,bob_bin_seq,0,enc,enclen,&frame_len);
        CHECK(frame!=NULL,"bob kind=1 frame");
        CHECK(raw_send(&bob,frame,frame_len,1),"bob kind=1 send");
        free(update);
        update=NULL;
        free(enc);
        enc=NULL;
        free(frame);
        frame=NULL;
        for (tries=0;tries<50 && !converged;tries++) {
            text=collab_doc_text(0);
            if (text && !strcmp(text,"A\303\247\360\237\230\200B")) {
                converged=1;
                break;
            }
            free(text);
            text=NULL;
            CHECK(collab_poll(1000)>=0,"alice kind=1 poll");
        }
        CHECK(converged,"alice applies bob kind=1");
        typing_ms=(now_seconds()-typing_start)*1000.0;
        fprintf(stderr,"flow: bob->alice typing %.1f ms\n",typing_ms);
        CHECK(typing_ms>=0.0 && typing_ms<=200.0,
            "bob->alice typing converges within 200 ms");
        free(text);
        text=NULL;
        CHECK(collab_doc_deltas(0,&deltas),"bob edit has UI delta");
        CHECK(!strcmp(deltas,"[[{\"retain\":7},{\"insert\":\"B\"}]]"),
            "byte-offset UI delta");
        free(deltas);
        deltas=NULL;
        {
            char *empty=NULL;
            CHECK(!collab_doc_deltas(0,&empty) && !empty,
                "UI delta outbox drains");
        }

        /* Bob appends S and sends a full kind=3 snapshot. The director
           keeps the overlapping log; reconnect must merge both. */
        shadow_text=cd_text(shadow,err,sizeof(err));
        CHECK(shadow_text!=NULL,"bob snapshot base");
        pos=strlen(shadow_text);
        free(shadow_text);
        shadow_text=NULL;
        CHECK(cd_apply_local(shadow,pos,pos,"S",&update,&update_len,err,
            sizeof(err)),"bob snapshot edit");
        free(update);
        update=NULL;
        CHECK(cd_snapshot(shadow,&snapshot,&snapshot_len,err,sizeof(err)),
            "bob snapshot encode");
        for (pos=0;pos<sizeof(nonce);pos++) nonce[pos]=(uint8_t)(0xc0+pos);
        CHECK(ccr_seal_frame_nonce(bob_frame,TEST_ROOM,0,0,3,
            ++bob_bin_seq,bob_pk,bob_sk,nonce,snapshot,snapshot_len,&enc,
            &enclen),"bob kind=3 seal");
        frame=raw_make_binary(3,0,0,bob_bin_seq,0,enc,enclen,&frame_len);
        CHECK(frame!=NULL,"bob kind=3 frame");
        CHECK(raw_send(&bob,frame,frame_len,1),"bob kind=3 send");
        free(update);
        update=NULL;
        free(snapshot);
        snapshot=NULL;
        free(enc);
        enc=NULL;
        free(frame);
        frame=NULL;
        converged=0;
        for (tries=0;tries<50 && !converged;tries++) {
            text=collab_doc_text(0);
            if (text && !strcmp(text,"A\303\247\360\237\230\200BS")) {
                converged=1;
                break;
            }
            free(text);
            text=NULL;
            CHECK(collab_poll(1000)>=0,"alice kind=3 poll");
        }
        CHECK(converged,"alice applies bob snapshot");
        free(text);
        text=NULL;
        CHECK(collab_doc_deltas(0,&deltas),"snapshot has UI delta");
        CHECK(!strcmp(deltas,"[[{\"retain\":8},{\"insert\":\"S\"}]]"),
            "snapshot byte-offset UI delta");
        free(deltas);
        deltas=NULL;
        free(plain);
        plain=NULL;
    }
    /* Live snapshot_req compaction: Bob floods slot 0 past half the
       director log cap, the director asks Alice (longest-connected editor),
       Alice auto-answers with kind=3, and Bob verifies the seal. */
    {
        const int shadow=14;
        uint8_t *update=NULL, *enc=NULL, *frame=NULL, *plain=NULL;
        uint8_t nonce[24];
        size_t update_len=0, enclen=0, frame_len=0, plainlen=0;
        const uint8_t *payload=NULL;
        size_t payload_len=0, pos;
        CpBinHeader hdr;
        int i, tries, got_snap=0;
        char *drain=NULL;
        for (i=0;i<130;i++) {
            char ch[2]={(char)('a'+(i%26)),0};
            char *cur=cd_text(shadow,err,sizeof(err));
            size_t cur_len=0;
            CHECK(cur!=NULL,"flood base");
            cur_len=strlen(cur);
            free(cur);
            CHECK(cd_apply_local(shadow,cur_len,cur_len,ch,&update,
                &update_len,err,sizeof(err)),"flood edit");
            for (pos=0;pos<sizeof(nonce);pos++)
                nonce[pos]=(uint8_t)(i+pos);
            CHECK(ccr_seal_frame_nonce(bob_frame,TEST_ROOM,0,0,1,
                ++bob_bin_seq,bob_pk,bob_sk,nonce,update,update_len,&enc,
                &enclen),"flood seal");
            frame=raw_make_binary(1,0,0,bob_bin_seq,0,enc,enclen,
                &frame_len);
            CHECK(frame!=NULL,"flood frame");
            CHECK(raw_send(&bob,frame,frame_len,1),"flood send");
            free(update);
            update=NULL;
            free(enc);
            enc=NULL;
            free(frame);
            frame=NULL;
            /* Keep Alice's high-water marks current so the director's
               first snapshot_req is answerable: one relay per send plus
               room for async control frames. */
            CHECK(collab_poll(1000)>=0,"flood poll");
            CHECK(collab_poll(100)!=0 || 1,"flood tick");
        }
        /* Drain until Alice has applied every flood update. */
        for (i=0;i<300;i++) {
            char *cur=collab_doc_text(0);
            size_t want=9+130;
            int done=0;
            if (cur) {
                done=strlen(cur)>=want;
                free(cur);
            }
            if (done) break;
            CHECK(collab_poll(1000)>=0,"flood drain");
        }
        {
            char *cur=collab_doc_text(0);
            CHECK(cur && strlen(cur)>=9+130,"alice caught up");
            free(cur);
        }
        for (tries=0;tries<80 && !got_snap;tries++) {
            uint8_t *bin=NULL;
            size_t bin_len=0;
            CHECK(collab_poll(1000)>=0,"snapshot poll");
            bin=raw_expect_binary(&bob,&bin_len,2000);
            if (!bin) continue;
            if (cp_parse_binary(bin,bin_len,&hdr,&payload,&payload_len)==
                CP_E_NONE && hdr.kind==3 && hdr.slot==0 && hdr.member==1) {
                CHECK(ccr_open_frame(bob_frame,TEST_ROOM,hdr.epoch,
                    hdr.slot,hdr.kind,hdr.seq,alice_pk,payload,payload_len,
                    &plain,&plainlen)==1,"snapshot seal verifies");
                CHECK(plainlen>0,"snapshot nonempty");
                got_snap=1;
                free(plain);
                plain=NULL;
            }
            free(bin);
        }
        CHECK(got_snap,"alice answers snapshot_req with kind=3");
        while (collab_doc_deltas(0,&drain)) free(drain);
        /* Restore the pre-flood base so later offline/undo assertions see
           the documented text: Alice deletes the flood suffix, Bob applies
           the relayed kind=1 to his shadow replica. */
        CHECK(collab_submit_edit(0,9,9+130,"",err,sizeof(err)),
            "flood cleanup edit");
        {
            int cleaned=0;
            for (tries=0;tries<30 && !cleaned;tries++) {
                char *cur=NULL;
                CHECK(collab_poll(1000)>=0,"cleanup poll");
                cur=collab_doc_text(0);
                if (cur && !strcmp(cur,"A\303\247\360\237\230\200BS"))
                    cleaned=1;
                free(cur);
                if (cleaned) break;
            }
            CHECK(cleaned,"alice cleaned flood suffix");
            for (tries=0;tries<30;tries++) {
                uint8_t *bin=NULL;
                size_t bin_len=0;
                bin=raw_expect_binary(&bob,&bin_len,2000);
                if (!bin) continue;
                if (cp_parse_binary(bin,bin_len,&hdr,&payload,
                        &payload_len)==CP_E_NONE && hdr.kind==1 &&
                    hdr.slot==0 && hdr.member==1) {
                    uint8_t *cplain=NULL;
                    size_t cplainlen=0;
                    char *cdeltas=NULL;
                    CHECK(ccr_open_frame(bob_frame,TEST_ROOM,hdr.epoch,
                        hdr.slot,hdr.kind,hdr.seq,alice_pk,payload,
                        payload_len,&cplain,&cplainlen)==1,
                        "cleanup seal verifies");
                    CHECK(cd_apply_remote(shadow,cplain,cplainlen,&cdeltas,
                        err,sizeof(err)),"shadow applies cleanup");
                    free(cdeltas);
                    free(cplain);
                    free(bin);
                    break;
                }
                free(bin);
            }
            {
                char *cur=collab_doc_text(0);
                char *sh=cd_text(shadow,err,sizeof(err));
                CHECK(cur && sh && !strcmp(cur,sh) &&
                    !strcmp(cur,"A\303\247\360\237\230\200BS"),
                    "cleanup converged");
                free(cur);
                free(sh);
            }
        }
        while (collab_doc_deltas(0,&drain)) free(drain);
    }
    /* T8 quarantine and automatic resync: force a deadline on Alice's
       live slot 0 doc, show the resyncing state, then have the director
       ask Bob for a fresh snapshot and apply it. */
    {
        const int shadow=14;
        uint8_t *snapshot=NULL, *enc=NULL, *frame=NULL;
        uint8_t nonce[24];
        size_t snapshot_len=0, enclen=0, frame_len=0, pos;
        cJSON *req=NULL;
        int tries, recovered=0;
        char *text=NULL;
        char *blob=malloc(200001);
        CHECK(blob!=NULL,"resync fixture allocation");
        memset(blob,'x',200000);
        blob[200000]=0;
        cd_set_budget_seconds(0.000000001);
        CHECK(!collab_submit_edit(0,0,0,blob,err,sizeof(err)),
            "deadline rejects a large local insert");
        cd_set_budget_seconds(0.05);
        free(blob);
        CHECK(collab_slot_resyncing(0),"quarantined slot shows resyncing");
        CHECK(collab_resyncing(),"resyncing aggregate is set");
        CHECK(!collab_editor_can_write(0),"quarantined slot is read-only");
        CHECK(!collab_submit_edit(0,0,0,"lost",err,sizeof(err)),
            "quarantine refuses offsets from the old editor");
        /* The next poll sends resync_req; the director picks Bob (Alice is
           the requester and cannot answer from her quarantined doc). */
        for (tries=0;tries<20 && !req;tries++) {
            cJSON *obj;
            const cJSON *type;
            CHECK(collab_poll(100)>=0,"resync request poll");
            obj=raw_recv_fresh(&bob,1000);
            if (!obj) continue;
            type=cJSON_GetObjectItemCaseSensitive(obj,"t");
            if (cJSON_IsString(type) &&
                !strcmp(type->valuestring,"snapshot_req")) req=obj;
            else cJSON_Delete(obj);
        }
        CHECK(req!=NULL,"director requests a peer snapshot");
        {
            const cJSON *item=cJSON_GetObjectItemCaseSensitive(req,"slot");
            const cJSON *resync=cJSON_GetObjectItemCaseSensitive(req,"resync");
            CHECK(cJSON_IsNumber(item) && item->valueint==0,
                "resync snapshot_req slot");
            CHECK(cJSON_IsTrue(resync) &&
                !cJSON_GetObjectItemCaseSensitive(req,"upto"),
                "recovery request is distinct from compaction");
        }
        cJSON_Delete(req);
        req=NULL;
        CHECK(cd_snapshot(shadow,&snapshot,&snapshot_len,err,sizeof(err)),
            "peer resync snapshot encode");
        CHECK(ccr_seal_frame(bob_frame,TEST_ROOM,0,0,3,++bob_bin_seq,
            bob_pk,bob_sk,snapshot,snapshot_len,&enc,&enclen),
            "ordinary snapshot seal during recovery");
        frame=raw_make_binary(3,0,0,bob_bin_seq,0,enc,enclen,&frame_len);
        CHECK(frame && raw_send(&bob,frame,frame_len,1),
            "ordinary snapshot send during recovery");
        free(enc);
        free(frame);
        for (tries=0;tries<20;tries++) {
            CHECK(collab_poll(100)>=0,"ordinary snapshot poll");
            text=collab_doc_text(0);
            if (text && *text) break;
            free(text);
            text=NULL;
        }
        CHECK(text && !strcmp(text,"A\303\247\360\237\230\200BS"),
            "ordinary snapshot merged into the recovering document");
        free(text);
        text=NULL;
        CHECK(collab_slot_resyncing(0) && !collab_doc_take_reload(0),
            "ordinary snapshot alone cannot complete live recovery");
        for (pos=0;pos<sizeof(nonce);pos++) nonce[pos]=(uint8_t)(0xd0+pos);
        CHECK(ccr_seal_frame_nonce(bob_frame,TEST_ROOM,0,0,
            CP_BIN_RESYNC_SNAPSHOT,
            ++bob_bin_seq,bob_pk,bob_sk,nonce,snapshot,snapshot_len,&enc,
            &enclen),"peer resync snapshot seal");
        frame=raw_make_binary(CP_BIN_RESYNC_SNAPSHOT,0,0,bob_bin_seq,0,
            enc,enclen,&frame_len);
        CHECK(frame!=NULL,"peer resync snapshot frame");
        CHECK(raw_send(&bob,frame,frame_len,1),"peer resync snapshot send");
        free(snapshot);
        free(enc);
        free(frame);
        for (tries=0;tries<50 && !recovered;tries++) {
            CHECK(collab_poll(1000)>=0,"resync snapshot poll");
            if (collab_slot_resyncing(0)) continue;
            text=collab_doc_text(0);
            if (text && !strcmp(text,"A\303\247\360\237\230\200BS"))
                recovered=1;
            free(text);
            text=NULL;
        }
        CHECK(recovered,"slot doc resynced from peer snapshot");
        CHECK(!collab_resyncing(),"resyncing state cleared");
        CHECK(collab_editor_can_write(0),"recovered slot is writable");
        CHECK(collab_doc_take_reload(0),"editor must replace stale content");
        CHECK(!collab_doc_take_reload(0),"editor reload is consumed once");
    }
    /* A kind 5 recovery frame may exceed the 64 KiB live-update cap. With
       no recovery pending the director parses and drops it; the connection
       must stay usable. */
    {
        const int temp=13;
        uint8_t *snapshot=NULL, *update=NULL, *enc=NULL, *frame=NULL;
        uint8_t nonce[24];
        size_t snapshot_len=0, update_len=0, enclen=0, frame_len=0, pos;
        char *blob=malloc(70001);
        const char ping[]="{\"t\":\"ping\",\"t0\":0}";
        CHECK(blob!=NULL,"large kind5 fixture allocation");
        memset(blob,'x',70000);
        blob[70000]=0;
        CHECK(cd_slot_create(temp,err,sizeof(err)),"large kind5 doc");
        CHECK(cd_apply_local(temp,0,0,blob,&update,&update_len,err,
            sizeof(err)),"large kind5 edit");
        free(update);
        free(blob);
        CHECK(cd_snapshot(temp,&snapshot,&snapshot_len,err,sizeof(err)),
            "large kind5 encode");
        CHECK(snapshot_len>64u*1024u,"large kind5 exceeds update cap");
        for (pos=0;pos<sizeof(nonce);pos++) nonce[pos]=(uint8_t)(0xe0+pos);
        CHECK(ccr_seal_frame_nonce(bob_frame,TEST_ROOM,0,0,
            CP_BIN_RESYNC_SNAPSHOT,++bob_bin_seq,bob_pk,bob_sk,nonce,
            snapshot,snapshot_len,&enc,&enclen),"large kind5 seal");
        frame=raw_make_binary(CP_BIN_RESYNC_SNAPSHOT,0,0,bob_bin_seq,0,
            enc,enclen,&frame_len);
        CHECK(frame!=NULL,"large kind5 frame");
        CHECK(raw_send(&bob,frame,frame_len,1),"large kind5 send");
        free(snapshot);
        free(enc);
        free(frame);
        CHECK(raw_send(&bob,ping,sizeof(ping)-1,0),"large kind5 barrier");
        msg=RAW_EXPECT(&bob,"pong",5000);
        cJSON_Delete(msg);
    }
    /* M4 clock sampling: the auto-schedule (burst on synced, 2 s cadence)
       converges on its own; explicit pings exercise the public API on top.
       The pong handler feeds the §8.2 filter. Loopback shares a machine
       clock, so the offset must be small and epsilon tight. */
    {
        int i;
        for (i=0;i<40 && !collab_clock_have_fit();i++)
            CHECK(collab_poll(1000)>=0,"clock auto poll");
        CHECK(collab_clock_have_fit(),"auto-schedule fitted");
        for (i=0;i<12;i++) {
            CHECK(collab_ping_send(),"clock ping send");
            CHECK(collab_poll(1000)>=0,"clock pong poll");
        }
        for (i=0;i<10 && !collab_clock_have_fit();i++)
            CHECK(collab_poll(1000)>=0,"clock fit poll");
        CHECK(collab_clock_have_fit(),"clock filter fitted");
        {
            double off=collab_clock_offset_us();
            double eps=collab_clock_epsilon_us();
            /* M2 room_us gate: loopback shares CLOCK_MONOTONIC, so the
               fitted offset must stay within the 20 ms room target (the
               impaired rows validate their own wider bounds). */
            double limit=getenv("TOMPOUCE_NETEM")?1000000.0:20000.0;
            CHECK(fabs(off)<=limit,"clock offset within 20 ms");
            CHECK(eps>=0.0 && eps<=limit,"clock epsilon within 20 ms");
            fprintf(stderr,"flow: clock offset %.0f us eps %.0f us drift %.2f ppm\n",
                off,eps,collab_clock_drift()*1e6);
        }
        {
            char seg[64]="";
            CHECK(collab_clock_status(seg,sizeof(seg)),"status segment live");
            /* Loopback shares a machine clock, so epsilon stays tight
               and the glyph must be ⇄. Under impairment the filter
               honestly reports wide epsilon via ⚠ instead. */
            if (getenv("TOMPOUCE_NETEM"))
                CHECK(strstr(seg,"⇄")!=NULL || strstr(seg,"⚠")!=NULL,
                    "glyph renders under impairment");
            else
                CHECK(strstr(seg,"⇄")!=NULL,
                    "live glyph when epsilon tight");
            fprintf(stderr,"flow: clock status [%s]\n",seg);
        }
        /* Generator (m,a) sampling rode every tick since join: the audio
           fit exists and the S(c)->m(S)->a(m) mapping is finite,
           monotonic, and honors caller latency. */
        CHECK(collab_have_audio_fit(),"audio fit from sampling");
        {
            double a1=0.0, a2=0.0, a1late=0.0;
            CHECK(collab_audio_time_for_cycle(1000000.0,0.0,&a1),
                "a_sch maps");
            CHECK(collab_audio_time_for_cycle(1000010.0,0.0,&a2),
                "a_sch maps");
            CHECK(isfinite(a1) && isfinite(a2) && a2>a1,
                "a_sch monotonic in cycle");
            CHECK(collab_audio_time_for_cycle(1000000.0,20000.0,&a1late),
                "a_sch maps with latency");
            CHECK(fabs((a1-a1late)-0.02)<1e-6,"latency compensation exact");
            fprintf(stderr,"flow: a_sch(1e6) %.3f audio-sec\n",a1);
        }
        /* Output-latency trim: shifts the fallback total by exactly the
           trim and restores cleanly (no backend here: 20 ms default). */
        {
            double base=collab_latency_total_us();
            char err[128]="";
            CHECK(collab_latency_set_trim(50,err,sizeof(err)),"trim set");
            CHECK(collab_latency_trim_ms()==50,"trim reads back");
            CHECK(fabs(collab_latency_total_us()-(base+50000.0))<1.0,
                "trim shifts total by 50 ms");
            CHECK(collab_latency_set_trim(0,err,sizeof(err)),"trim reset");
            CHECK(collab_latency_trim_ms()==0,"trim cleared");
            CHECK(fabs(collab_latency_total_us()-base)<1.0,
                "total restored");
        }
        /* Anchor alignment under a real-time clock: reset the audio
           history (manual ticks are not a consistent clock), then pace
           the generator with the wall clock so (m,a) stay consistent.
           The fit trusts rho≈1 and anchors derive from the room. */
        collab_clock_audio_reset();
        run_ticks_realtime(40);
        CHECK(collab_audio_trusted(),"audio fit trusted");
        CHECK(tracks[0].collab_clock==1,"anchors from room clock");
        {
            double rc=0.0;
            CHECK(fabs(tracks[0].js_seconds-1.0/0.5)<1e-9,
                "seconds follow room cps");
            CHECK(tracks[0].js_origin==tracks[0].js_anchor_time-
                tracks[0].js_anchor_cycle*tracks[0].js_seconds,
                "anchor origin consistent");
            CHECK(tracks[0].js_anchor_cycle==
                floor(tracks[0].js_anchor_cycle),"anchor integral");
            CHECK(collab_room_cycle_now(&rc) &&
                fabs(tracks[0].js_cursor-rc)<2.0,"cursor in room frame");
            fprintf(stderr,"flow: aligned cursor %.2f anchor %.0f\n",
                tracks[0].js_cursor,tracks[0].js_anchor_cycle);
        }
        /* Paced ticks queued room audio; drain it so later note
           presence/absence assertions start clean. */
        {
            TaggedKey keys[64];
            int n=drain_tagged(keys,64);
            (void)n;
        }
    }
    /* Solos override: owner switches soloing off, both branches play;
       back on, only the solo branch plays. */
    fprintf(stderr,"flow: solos off send\n");
    CHECK(collab_send_solos_off(1,err,sizeof(err)),"solos off send");
    msg=RAW_EXPECT(&bob,"room_updated",10000);
    {
        const cJSON *room=cJSON_GetObjectItemCaseSensitive(msg,"room");
        const cJSON *solos=cJSON_IsObject(room)?
            cJSON_GetObjectItemCaseSensitive(room,"solos_off"):NULL;
        CHECK(cJSON_IsTrue(solos),"solos off broadcast");
    }
    cJSON_Delete(msg);
    {
        int tries;
        for (tries=0;tries<20 && !collab_solos_off();tries++)
            CHECK(collab_poll(1000)>=0,"alice solos poll");
        CHECK(collab_solos_off(),"alice stores solos off");
    }
    {
        /* Bob sends a solo plus a plain branch in one body. */
        char *json=ccr_eval_json(1,++bob_seq,
            "$: note(60).s('sine')\nS1$: note(64).s('sine')");
        uint8_t *enc=NULL, nonce[24];
        size_t enclen=0, k;
        cJSON *req=NULL;
        char *b64;
        CHECK(json!=NULL,"solo eval json");
        for (k=0;k<sizeof(nonce);k++) nonce[k]=(uint8_t)(0xd0+k);
        CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,CCR_CTRL_EVAL,1,
            bob_pk,bob_sk,nonce,(const uint8_t *)json,strlen(json),&enc,
            &enclen),"solo seal");
        free(json);
        b64=malloc(4*((enclen+2)/3)+1);
        CHECK(b64!=NULL,"oom");
        b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
        sodium_memzero(enc,enclen);
        free(enc);
        req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",1);
        cJSON_AddStringToObject(req,"enc",b64);
        free(b64);
        raw_send_json(&bob,req);
        cJSON_Delete(req);
    }
    fprintf(stderr,"flow: solos eval sent\n");
    msg=RAW_EXPECT(&bob,"eval",10000);
    cJSON_Delete(msg);
    {
        int tries;
        uint64_t before=collab_last_eval_seq();
        for (tries=0;tries<50 && collab_last_eval_seq()==before;tries++)
            CHECK(collab_poll(2000)>=0,"alice solo poll");
        CHECK(collab_last_eval_seq()>before,"solo eval applied");
    }
    fprintf(stderr,"flow: solos eval #%llu live\n",
        (unsigned long long)collab_last_eval_seq());
    msg=RAW_EXPECT(&bob,"ack",10000);
    cJSON_Delete(msg);
    run_ticks(112.5,150);
    {
        TaggedKey keys[64];
        int n=drain_tagged(keys,64), saw60=0, saw64=0;
        for (i=0;i<n;i++) {
            if (keys[i].slot!=1) continue;
            if (keys[i].freq>261 && keys[i].freq<262) saw60=1;
            if (keys[i].freq>329 && keys[i].freq<330) saw64=1;
        }
        if (!saw60 || !saw64) {
            fprintf(stderr,"solos-off: %d events",n);
            for (i=0;i<n && i<24;i++)
                fprintf(stderr," (%.2f,%.1f,s%d)",keys[i].time,
                    keys[i].freq,keys[i].slot);
            fprintf(stderr,"\n");
        }
        CHECK(saw60 && saw64,"solos off plays both");
    }
    CHECK(collab_send_solos_off(0,err,sizeof(err)),"solos on send");
    msg=RAW_EXPECT(&bob,"room_updated",10000);
    cJSON_Delete(msg);
    {
        int tries;
        for (tries=0;tries<20 && collab_solos_off();tries++)
            CHECK(collab_poll(1000)>=0,"alice solos poll");
        CHECK(!collab_solos_off(),"alice stores solos on");
    }
    {
        /* Same body, new author seq: only the S1$ branch survives. */
        char *json=ccr_eval_json(1,++bob_seq,
            "$: note(60).s('sine')\nS1$: note(64).s('sine')");
        uint8_t *enc=NULL, nonce[24];
        size_t enclen=0, k;
        cJSON *req=NULL;
        char *b64;
        CHECK(json!=NULL,"solo eval json");
        for (k=0;k<sizeof(nonce);k++) nonce[k]=(uint8_t)(0xe0+k);
        CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,CCR_CTRL_EVAL,1,
            bob_pk,bob_sk,nonce,(const uint8_t *)json,strlen(json),&enc,
            &enclen),"solo seal");
        free(json);
        b64=malloc(4*((enclen+2)/3)+1);
        CHECK(b64!=NULL,"oom");
        b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
        sodium_memzero(enc,enclen);
        free(enc);
        req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",1);
        cJSON_AddStringToObject(req,"enc",b64);
        free(b64);
        raw_send_json(&bob,req);
        cJSON_Delete(req);
    }
    fprintf(stderr,"flow: resolo eval sent\n");
    msg=RAW_EXPECT(&bob,"eval",10000);
    cJSON_Delete(msg);
    {
        int tries;
        uint64_t before=collab_last_eval_seq();
        for (tries=0;tries<50 && collab_last_eval_seq()==before;tries++)
            CHECK(collab_poll(2000)>=0,"alice resolo poll");
    }
    msg=RAW_EXPECT(&bob,"ack",10000);
    cJSON_Delete(msg);
    drain_tagged((TaggedKey[64]){0},0);
    run_ticks(124.5,60);
    {
        TaggedKey keys[64];
        int n=drain_tagged(keys,64), saw60=0, saw64=0;
        for (i=0;i<n;i++) {
            if (keys[i].slot!=1) continue;
            if (keys[i].freq>261 && keys[i].freq<262) saw60=1;
            if (keys[i].freq>329 && keys[i].freq<330) saw64=1;
        }
        if (!saw64 || saw60)
            fprintf(stderr,"solos-on: %d events saw60=%d\n",n,saw60);
        CHECK(saw64 && !saw60,"solos on filters");
    }
    /* Tempo: the owner's request takes effect (Bob sees the clock), a
       non-owner request is refused. */
    CHECK(collab_send_tempo(0.6,err,sizeof(err)),"tempo send");
    msg=RAW_EXPECT(&bob,"clock",10000);
    {
        const cJSON *clock=cJSON_GetObjectItemCaseSensitive(msg,"clock");
        const cJSON *next=cJSON_IsObject(clock)?
            cJSON_GetObjectItemCaseSensitive(clock,"next"):NULL;
        const cJSON *cps=cJSON_IsObject(next)?
            cJSON_GetObjectItemCaseSensitive(next,"cps"):NULL;
        if (!cJSON_IsNumber(cps) || cps->valuedouble!=0.6) {
            char *dump=cJSON_PrintUnformatted(msg);
            fprintf(stderr,"clock frame: %s\n",dump?dump:"null");
            free(dump);
        }
        CHECK(cJSON_IsNumber(cps) && cps->valuedouble==0.6,"clock cps");
    }
    cJSON_Delete(msg);
    {
        cJSON *req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","tempo_req");
        cJSON_AddNumberToObject(req,"cps",0.7);
        raw_send_json(&bob,req);
        cJSON_Delete(req);
        msg=RAW_EXPECT(&bob,"error",10000);
        {
            const cJSON *code=cJSON_GetObjectItemCaseSensitive(msg,"code");
            CHECK(cJSON_IsString(code) &&
                !strcmp(code->valuestring,"perm"),"tempo perm");
        }
        cJSON_Delete(msg);
    }
    /* Tempo grants: the owner lists Bob, Bob's tempo_req then takes
       effect; unknown members cannot be granted. */
    {
        uint32_t holders[1]={2};
        CHECK(!collab_send_tempo_grant((uint32_t[]){99},1,err,sizeof(err)),
            "grant unknown fails");
        CHECK(collab_send_tempo_grant(holders,1,err,sizeof(err)),
            "grant send");
        {
            int tries;
            fprintf(stderr,"flow: grant sent, draining:\n");
            for (tries=0;tries<5;tries++) {
                int rc=collab_poll(1000);
                fprintf(stderr,"flow: poll=%d\n",rc);
                if (rc<=0) break;
            }
        }
    }
    /* Bob's tempo_req takes effect once Alice's grant lands; the two
       travel different connections, so under impairment his request can
       arrive first and be denied. Resend until the room announces the
       granted tempo (a denial only moves the room tempo, which later
       phases re-set). */
    {
        int tries, got=0;
        msg=NULL;
        for (tries=0;tries<5 && !got;tries++) {
            cJSON *req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","tempo_req");
            cJSON_AddNumberToObject(req,"cps",0.7);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
            /* The scheduled 0.6 epoch may apply first (the sweep runs on
               its own 1 Hz cadence): skip applied-epoch clocks until the
               next-epoch announcement for 0.7 arrives. */
            for (int guard=0;guard<10 && !got;guard++) {
                const cJSON *clock, *next, *cps;
                cJSON *fr=raw_recv(&bob,10000);
                if (!fr) break;
                clock=cJSON_GetObjectItemCaseSensitive(fr,"clock");
                next=cJSON_IsObject(clock)?
                    cJSON_GetObjectItemCaseSensitive(clock,"next"):NULL;
                cps=cJSON_IsObject(next)?
                    cJSON_GetObjectItemCaseSensitive(next,"cps"):NULL;
                if (cJSON_IsNumber(cps) && cps->valuedouble==0.7) {
                    msg=fr;
                    got=1;
                } else {
                    cJSON_Delete(fr);
                }
            }
        }
        CHECK(got && msg,"granted tempo applies");
    }
    {
        const cJSON *clock=cJSON_GetObjectItemCaseSensitive(msg,"clock");
        const cJSON *next=cJSON_IsObject(clock)?
            cJSON_GetObjectItemCaseSensitive(clock,"next"):NULL;
        const cJSON *cps=cJSON_IsObject(next)?
            cJSON_GetObjectItemCaseSensitive(next,"cps"):NULL;
        CHECK(cJSON_IsNumber(cps) && cps->valuedouble==0.7,
            "granted tempo applies");
    }
    cJSON_Delete(msg);
    /* The scheduled activation broadcasts the applied epoch
       asynchronously (sweep, ~1 s); drain it here so no later expect
       trips over the stray frame. */
    msg=RAW_EXPECT(&bob,"clock",15000);
    {
        const cJSON *clock=cJSON_GetObjectItemCaseSensitive(msg,"clock");
        const cJSON *epoch=cJSON_IsObject(clock)?
            cJSON_GetObjectItemCaseSensitive(clock,"epoch"):NULL;
        const cJSON *cps=cJSON_IsObject(epoch)?
            cJSON_GetObjectItemCaseSensitive(epoch,"cps"):NULL;
        const cJSON *seq=cJSON_IsObject(clock)?
            cJSON_GetObjectItemCaseSensitive(clock,"seq"):NULL;
        CHECK(cJSON_IsNumber(cps) && cps->valuedouble==0.7,
            "applied tempo epoch");
        /* Exactly-once per scheduled tempo: seq is 1 if the earlier 0.6
           request was overwritten before any sweep ran, 2 if the 0.6
           epoch applied first. */
        CHECK(cJSON_IsNumber(seq) && seq->valuedouble>=1 &&
            seq->valuedouble<=2,"applied seq");
    }
    cJSON_Delete(msg);
    /* An empty holder list revokes everyone: Bob is refused again.
       His request travels a different connection than Alice's revoke,
       so under impairment it can arrive first and be accepted; resend
       until the revoke has landed (an accepted request only moves the
       room tempo, which later phases re-set). */
    CHECK(collab_send_tempo_grant(NULL,0,err,sizeof(err)),"grant revoke");
    {
        int tries, denied=0;
        msg=NULL;
        for (tries=0;tries<5 && !denied;tries++) {
            cJSON *req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","tempo_req");
            cJSON_AddNumberToObject(req,"cps",0.8);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
            for (int guard=0;guard<10 && !denied;guard++) {
                const cJSON *t, *code;
                cJSON *fr=raw_recv(&bob,10000);
                if (!fr) break;
                t=cJSON_GetObjectItemCaseSensitive(fr,"t");
                code=cJSON_GetObjectItemCaseSensitive(fr,"code");
                if (cJSON_IsString(t) && !strcmp(t->valuestring,"error") &&
                    cJSON_IsString(code) &&
                    !strcmp(code->valuestring,"perm")) {
                    msg=fr;
                    denied=1;
                } else {
                    cJSON_Delete(fr);
                }
            }
        }
        CHECK(denied && msg,"revoked tempo denied");
        {
            const cJSON *code=cJSON_GetObjectItemCaseSensitive(msg,"code");
            CHECK(cJSON_IsString(code) &&
                !strcmp(code->valuestring,"perm"),"revoked tempo denied");
        }
        cJSON_Delete(msg);
    }
    /* Non-owners cannot grant: Bob's attempt is refused. */
    {
        cJSON *req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","tempo_grant");
        cJSON_AddItemToObject(req,"members",cJSON_CreateArray());
        cJSON_AddStringToObject(req,"osig","e30");
        raw_send_json(&bob,req);
        cJSON_Delete(req);
        msg=RAW_EXPECT(&bob,"error",10000);
        {
            const cJSON *code=cJSON_GetObjectItemCaseSensitive(msg,"code");
            CHECK(cJSON_IsString(code) &&
                !strcmp(code->valuestring,"perm"),"grant owner-only");
        }
        cJSON_Delete(msg);
    }
    /* M4 tempo-epoch re-anchor: a real tempo change moves the anchors to
       the new tempo and re-anchors the window; restoring the old tempo
       moves them back. Ends at the 0.7 cps the tempo section leaves. */
    {
        double anchor0=tracks[0].js_anchor_cycle;
        int i, drained;
        CHECK(collab_send_tempo(0.9,err,sizeof(err)),"re-anchor tempo send");
        for (i=0;i<25 && collab_room_cps_now()!=0.9;i++)
            CHECK(collab_poll(1000)>=0,"re-anchor tempo poll");
        CHECK(collab_room_cps_now()==0.9,"epoch applied");
        for (i=0,drained=0;i<10;i++) {
            cJSON *fr=raw_recv(&bob,1000);
            const cJSON *t;
            if (!fr) break;
            /* Spontaneous director pings are answered, never drained. */
            if (raw_answer_ping(&bob,fr)) {
                cJSON_Delete(fr);
                continue;
            }
            t=cJSON_GetObjectItemCaseSensitive(fr,"t");
            if (!cJSON_IsString(t) || strcmp(t->valuestring,"clock")) {
                char *dump=cJSON_PrintUnformatted(fr);
                fprintf(stderr,"stray frame in tempo drain: %s\n",
                    dump?dump:"null");
                free(dump);
                cJSON_Delete(fr);
                CHECK(0,"only clocks during tempo drain");
            }
            cJSON_Delete(fr);
            drained++;
        }
        CHECK(drained>=1,"tempo clocks relayed");
        collab_clock_audio_reset();
        run_ticks_realtime(20);
        CHECK(tracks[0].collab_clock==1,"still aligned after tempo");
        CHECK(fabs(tracks[0].js_seconds-1.0/0.9)<1e-9,
            "seconds follow new cps");
        CHECK(fabs(audio_get_bpm()-0.9*240.0)<1e-9,
            "engine tempo follows room");
        CHECK(!collab_room_epoch_changed(),"epoch acknowledged");
        CHECK(tracks[0].js_anchor_cycle!=anchor0,"re-anchor moved anchors");
        fprintf(stderr,"flow: re-anchored at %.0f (0.9 cps)\n",
            tracks[0].js_anchor_cycle);
        {
            TaggedKey keys[64];
            int n=drain_tagged(keys,64);
            (void)n;
        }
        CHECK(collab_send_tempo(0.7,err,sizeof(err)),"restore tempo send");
        for (i=0;i<25 && collab_room_cps_now()!=0.7;i++)
            CHECK(collab_poll(1000)>=0,"restore tempo poll");
        CHECK(collab_room_cps_now()==0.7,"restore applied");
        for (i=0,drained=0;i<10;i++) {
            cJSON *fr=raw_recv(&bob,1000);
            const cJSON *t;
            if (!fr) break;
            /* Spontaneous director pings are answered, never drained. */
            if (raw_answer_ping(&bob,fr)) {
                cJSON_Delete(fr);
                continue;
            }
            t=cJSON_GetObjectItemCaseSensitive(fr,"t");
            if (!cJSON_IsString(t) || strcmp(t->valuestring,"clock")) {
                char *dump=cJSON_PrintUnformatted(fr);
                fprintf(stderr,"stray frame in restore drain: %s\n",
                    dump?dump:"null");
                free(dump);
                cJSON_Delete(fr);
                CHECK(0,"only clocks during restore drain");
            }
            cJSON_Delete(fr);
            drained++;
        }
        collab_clock_audio_reset();
        run_ticks_realtime(20);
        CHECK(fabs(tracks[0].js_seconds-1.0/0.7)<1e-9,"seconds restored");
        CHECK(fabs(audio_get_bpm()-0.7*240.0)<1e-9,"engine tempo restored");
        CHECK(tracks[0].collab_clock==1,"aligned after restore");
        {
            TaggedKey keys[64];
            int n=drain_tagged(keys,64);
            (void)n;
        }
    }
    /* M4 staged tempo: the announce stages the change without switching;
       the generator applies it exactly at c_b with no poll in between,
       so the applied broadcast lands as a no-op. */
    {
        double anchor0=tracks[0].js_anchor_cycle;
        int i, staged_path=0;
        collab_clock_audio_reset();
        run_ticks_realtime(20);
        CHECK(collab_audio_trusted(),"fit trusted for staging");
        CHECK(!collab_room_epoch_changed(),"clean slate for staging");
        anchor0=tracks[0].js_anchor_cycle;
        CHECK(collab_send_tempo(0.8,err,sizeof(err)),"staged tempo send");
        for (i=0;i<10 && !collab_room_has_staged() &&
                collab_room_cps_now()!=0.8;i++)
            CHECK(collab_poll(100)>=0,"announce poll");
        if (collab_room_has_staged()) {
            CHECK(fabs(collab_room_cps_now()-0.7)<1e-9,
                "announce stages without switching");
            staged_path=1;
            run_ticks_nopoll(60);
            CHECK(fabs(collab_room_cps_now()-0.8)<1e-9,
                "staged epoch applied at c_b");
            fprintf(stderr,"flow: staged switch without polling\n");
        }
        for (i=0;i<10;i++) {
            cJSON *fr=raw_recv(&bob,1000);
            const cJSON *t;
            if (!fr) break;
            /* Spontaneous director pings are answered, never drained. */
            if (raw_answer_ping(&bob,fr)) {
                cJSON_Delete(fr);
                continue;
            }
            t=cJSON_GetObjectItemCaseSensitive(fr,"t");
            if (!cJSON_IsString(t) || strcmp(t->valuestring,"clock")) {
                char *dump=cJSON_PrintUnformatted(fr);
                fprintf(stderr,"stray frame in staged drain: %s\n",
                    dump?dump:"null");
                free(dump);
                cJSON_Delete(fr);
                CHECK(0,"only clocks during staged drain");
            }
            cJSON_Delete(fr);
        }
        for (i=0;i<25 && collab_room_cps_now()!=0.8;i++)
            CHECK(collab_poll(1000)>=0,"staged catch-up poll");
        CHECK(collab_room_cps_now()==0.8,"epoch applied");
        CHECK(!collab_room_has_staged(),"no stale staged epoch");
        run_ticks_realtime(10);
        CHECK(tracks[0].collab_clock==1,"aligned after staged switch");
        CHECK(!collab_room_epoch_changed(),"staged epoch acked");
        CHECK(fabs(audio_get_bpm()-0.8*240.0)<1e-9,
            "engine follows staged tempo");
        if (staged_path)
            CHECK(tracks[0].js_anchor_cycle!=anchor0,
                "staged switch moved anchors");
        {
            TaggedKey keys[64];
            int n=drain_tagged(keys,64);
            (void)n;
        }
        CHECK(collab_send_tempo(0.7,err,sizeof(err)),"restore 0.7 send");
        for (i=0;i<25 && collab_room_cps_now()!=0.7;i++)
            CHECK(collab_poll(1000)>=0,"restore 0.7 poll");
        CHECK(collab_room_cps_now()==0.7,"restore 0.7 applied");
        /* Director-sent pings ran throughout: the echo fed the
           director-measured delay and a clock broadcast carried the
           room maximum back to the client. */
        {
            double ms=collab_clock_max_delay_ms();
            CHECK(ms>=0.0 && ms<=650.0 && floor(ms)==ms,
                "director delay is ceiling milliseconds within its cap");
        }
        for (i=0;i<10;i++) {
            cJSON *fr=raw_recv(&bob,1000);
            const cJSON *t;
            if (!fr) break;
            /* Spontaneous director pings are answered, never drained. */
            if (raw_answer_ping(&bob,fr)) {
                cJSON_Delete(fr);
                continue;
            }
            t=cJSON_GetObjectItemCaseSensitive(fr,"t");
            if (!cJSON_IsString(t) || strcmp(t->valuestring,"clock")) {
                cJSON_Delete(fr);
                CHECK(0,"only clocks during second restore drain");
            }
            cJSON_Delete(fr);
        }
        run_ticks_realtime(10);
        CHECK(fabs(audio_get_bpm()-0.7*240.0)<1e-9,"engine restored");
        /* Divergent-clock hook (§17.3 TOMPOUCE_COLLAB_CLOCK_SKEW):
           Alice's monotonic clock runs +10 s ahead at +200 ppm while Bob
           shares the director clock. The offset/drift fit absorbs both
           into alpha/beta, the audio fit tracks rho just under 1, and
           room alignment still holds. Skipped under impairment: the
           drift fit needs a far longer baseline than this block budgets
           when jitter is milliseconds (unimpaired coverage already
           gates it); the impaired soak below gates the steady state. */
        if (!getenv("TOMPOUCE_NETEM")) {
            double off, drift, eps;
            const double drift_tol=20e-6;
            CHECK(setenv("TOMPOUCE_COLLAB_CLOCK_SKEW","10,200",1)==0,
                "skew set");
            collab_clock_reset();
            collab_clock_audio_reset();
            /* Early fits can be noisy. Keep sampling until the fit
               meets the tolerance checked below. */
            {
                int j;
                for (j=0;j<16 &&
                        fabs(collab_clock_drift()+200e-6)>=drift_tol;j++)
                    run_ticks_realtime(5);
            }
            CHECK(collab_clock_have_fit(),"skewed fit");
            CHECK(collab_audio_trusted(),"skewed audio trusted");
            CHECK(tracks[0].collab_clock==1,"aligned under skew");
            off=collab_clock_offset_us();
            drift=collab_clock_drift();
            eps=collab_clock_epsilon_us();
            fprintf(stderr,
                "flow: skewed clock off %.0f us drift %.1f ppm eps %.0f us\n",
                off,drift*1e6,eps);
            CHECK(fabs(off)<200000.0,"offset near zero under skew");
            CHECK(fabs(drift+200e-6)<drift_tol,"drift absorbs skew");
            CHECK(eps>=0.0 && eps<100000.0,"epsilon bounded under skew");
            CHECK(unsetenv("TOMPOUCE_COLLAB_CLOCK_SKEW")==0,"skew cleared");
            collab_clock_reset();
            collab_clock_audio_reset();
            {
                TaggedKey keys[64];
                int n=drain_tagged(keys,64);
                (void)n;
            }
            for (i=0;i<10;i++)
                CHECK(collab_poll(1000)>=0,"skew cleanup poll");
        }
    }
    /* Plaintext bodies are rejected on the wire: eval code only travels
       sealed in enc (E2E by default). */
    {
        cJSON *req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",0);
        cJSON_AddStringToObject(req,"body","$: note(60)");
        raw_send_json(&bob,req);
        cJSON_Delete(req);
        msg=RAW_EXPECT(&bob,"error",10000);
        {
            const cJSON *code=cJSON_GetObjectItemCaseSensitive(msg,"code");
            CHECK(cJSON_IsString(code) &&
                !strcmp(code->valuestring,"e2e_required"),"plaintext body");
        }
        cJSON_Delete(msg);
    }
    /* MIDI output gate: denied by default, allowed per exact target.
       Bob's slot-1 midi eval is dropped until Alice allows hw:1,0. */
    {
        TaggedKey keys[64];
        int n=drain_tagged(keys,64);
        (void)n;
    }
    /* Earlier sample hooks may have queued a prompt; the MIDI gate gets
       its own request after this clear. */
    collab_consent_pending_clear();
    {
        char *json=NULL, *b64=NULL;
        uint8_t *enc=NULL, nonce[24];
        size_t enclen=0, k;
        cJSON *req=NULL;
        for (k=0;k<sizeof(nonce);k++) nonce[k]=(uint8_t)(0xf0+k);
        json=ccr_eval_json(1,++bob_seq,
            "$: note(60).midi().midiport('hw:1,0')");
        CHECK(json!=NULL,"midi eval json");
        CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,CCR_CTRL_EVAL,1,
            bob_pk,bob_sk,nonce,(const uint8_t *)json,strlen(json),&enc,
            &enclen),"midi seal");
        free(json);
        b64=malloc(4*((enclen+2)/3)+1);
        CHECK(b64!=NULL,"oom");
        b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
        sodium_memzero(enc,enclen);
        free(enc);
        req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",1);
        cJSON_AddStringToObject(req,"enc",b64);
        free(b64);
        raw_send_json(&bob,req);
        cJSON_Delete(req);
    }
    msg=RAW_EXPECT(&bob,"eval",10000);
    cJSON_Delete(msg);
    {
        int tries;
        uint64_t before=collab_last_eval_seq();
        for (tries=0;tries<50 && collab_last_eval_seq()==before;tries++)
            CHECK(collab_poll(2000)>=0,"alice midi poll");
        CHECK(collab_last_eval_seq()>before,"midi eval staged");
    }
    msg=RAW_EXPECT(&bob,"ack",10000);
    cJSON_Delete(msg);
    run_ticks(130.5,60);
    {
        TaggedKey keys[64];
        int n=drain_tagged(keys,64), i, midi_hits=0;
        for (i=0;i<n;i++) {
            if (keys[i].slot==1 && keys[i].midi) midi_hits++;
        }
        if (midi_hits)
            fprintf(stderr,"midi without consent: %d hits\n",midi_hits);
        CHECK(!midi_hits,"midi denied without consent");
    }
    /* The denied generator event queues one interactive consent request;
       a denied answer suppresses repeats for this process, and an allow
       removes the refusal. */
    {
        CollabCap cap;
        char room[640], target[256], scoped[640], legacy[640];
        CHECK(collab_consent_room(scoped,sizeof(scoped)),
            "consent room key");
        snprintf(legacy,sizeof(legacy),"%s",collab_room_tag());
        collab_consent_pending_clear();
        CHECK(collab_consent_request(COLLAB_CAP_MIDI_OUT,"hw:1,0"),
            "midi consent request queued");
        CHECK(collab_consent_pending_get(&cap,room,sizeof(room),target,
            sizeof(target)),"midi consent pending");
        CHECK(cap==COLLAB_CAP_MIDI_OUT &&
            !strcmp(room,scoped) && !strcmp(target,"hw:1,0"),
            "midi consent detail");
        collab_consent_pending_clear();
        CHECK(collab_deny(COLLAB_CAP_MIDI_OUT,scoped,"hw:1,0"),
            "deny records refusal");
        CHECK(!collab_consent_request(COLLAB_CAP_MIDI_OUT,"hw:1,0"),
            "denied target is not re-asked");
        /* A grant saved by an older build is URL-only. It must not carry
           into the room now that consent is keyed by URL and room id. */
        CHECK(collab_allow(COLLAB_CAP_MIDI_OUT,legacy,"hw:1,0"),
            "legacy URL grant saved");
        CHECK(!collab_capability_allowed(1,COLLAB_CAP_MIDI_OUT,"hw:1,0"),
            "legacy URL grant ignored");
    }
    {
        char scoped[640];
        CHECK(collab_consent_room(scoped,sizeof(scoped)),
            "consent room key");
        CHECK(collab_allow(COLLAB_CAP_MIDI_OUT,scoped,"hw:1,0"),
            "midi allow");
    }
    CHECK(!collab_consent_request(COLLAB_CAP_MIDI_OUT,"hw:1,0"),
        "allowed target is not re-asked");
    {
        int allowed=collab_capability_allowed(1,COLLAB_CAP_MIDI_OUT,
            "hw:1,0");
        fprintf(stderr,"flow: direct gate check=%d\n",allowed);
        CHECK(allowed,"gate honors allow");
    }
    {
        char *json=NULL, *b64=NULL;
        uint8_t *enc=NULL, nonce[24];
        size_t enclen=0, k;
        cJSON *req=NULL;
        for (k=0;k<sizeof(nonce);k++) nonce[k]=(uint8_t)(0xf1+k);
        json=ccr_eval_json(1,++bob_seq,
            "$: note(64).midi().midiport('hw:1,0')");
        CHECK(json!=NULL,"midi eval json");
        CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,CCR_CTRL_EVAL,1,
            bob_pk,bob_sk,nonce,(const uint8_t *)json,strlen(json),&enc,
            &enclen),"midi seal");
        free(json);
        b64=malloc(4*((enclen+2)/3)+1);
        CHECK(b64!=NULL,"oom");
        b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
        sodium_memzero(enc,enclen);
        free(enc);
        req=cJSON_CreateObject();
        cJSON_AddStringToObject(req,"t","eval_req");
        cJSON_AddNumberToObject(req,"slot",1);
        cJSON_AddStringToObject(req,"enc",b64);
        free(b64);
        raw_send_json(&bob,req);
        cJSON_Delete(req);
    }
    msg=RAW_EXPECT(&bob,"eval",10000);
    cJSON_Delete(msg);
    {
        int tries;
        uint64_t before=collab_last_eval_seq();
        for (tries=0;tries<50 && collab_last_eval_seq()==before;tries++)
            CHECK(collab_poll(2000)>=0,"alice midi2 poll");
        CHECK(collab_last_eval_seq()>before,"midi eval staged");
    }
    msg=RAW_EXPECT(&bob,"ack",10000);
    cJSON_Delete(msg);
    run_ticks(136.5,60);
    {
        TaggedKey keys[64];
        int n=drain_tagged(keys,64), i, midi_hits=0;
        for (i=0;i<n;i++) {
            if (keys[i].slot==1 && keys[i].midi &&
                !strcmp(keys[i].mport,"hw:1,0"))
                midi_hits++;
        }
        if (!midi_hits) {
            fprintf(stderr,"midi with consent: %d events\n",n);
            for (i=0;i<n && i<10;i++)
                fprintf(stderr," (%.1f,%.1f,s%d,m%d,%s)",keys[i].time,
                    keys[i].freq,keys[i].slot,keys[i].midi,keys[i].mport);
            fprintf(stderr,"\n");
        }
        CHECK(midi_hits,"midi allowed with consent");
    }
    {
        char scoped[640];
        CHECK(collab_consent_room(scoped,sizeof(scoped)),
            "consent room key");
        CHECK(collab_deny(COLLAB_CAP_MIDI_OUT,scoped,"hw:1,0"),
            "midi deny");
    }
    /* Roster attribution: authors tracked per slot from verified evals. */
    CHECK(collab_slot_owner(0)==1,"alice owns slot 0");
    CHECK(collab_slot_owner(1)==2,"bob owns slot 1");
    CHECK(!collab_slot_muted(0) && !collab_slot_muted(1),"unmuted");
    CHECK(!collab_slot_name(0) && !collab_slot_name(1),"unnamed");
    {
        int slots[16], n=collab_room_slots(slots,16);
        CHECK(n==2 && slots[0]==0 && slots[1]==1,"room slots");
        CHECK(collab_room_slot_body(1)!=NULL,"slot 1 body");
    }
    /* Slot moderation (§7, §13.5): Alice creates slot 2 (owner alone in
       the default share), shares it with Bob, unshares, mutes, unmutes,
       locks/unlocks the room and sets the quantum, all through the
       public API. The announced-ACL rule matrix is asserted locally;
       enforcement is asserted against the director. */
    {
        uint64_t qnum=0;
        unsigned qden=1;
        CHECK(collab_slot_create(2,"share-test",0,NULL,0,err,sizeof(err)),
            err);
        msg=RAW_EXPECT(&bob,"slot_created",10000);
        {
            const cJSON *owner=cJSON_GetObjectItemCaseSensitive(msg,
                "owner");
            const cJSON *acl=cJSON_GetObjectItemCaseSensitive(msg,"acl");
            const cJSON *write=cJSON_IsObject(acl)?
                cJSON_GetObjectItemCaseSensitive(acl,"write"):NULL;
            CHECK(cJSON_IsNumber(owner) && owner->valuedouble==1,
                "creator owns slot");
            CHECK(cJSON_IsArray(write) && cJSON_GetArraySize(write)==1 &&
                cJSON_GetArrayItem(write,0)->valuedouble==1,
                "default share is owner alone");
        }
        cJSON_Delete(msg);
        {
            int tries, has=0;
            for (tries=0;tries<50 && !has;tries++) {
                int s[16], n=collab_room_slots(s,16), k;
                for (k=0;k<n;k++) if (s[k]==2) has=1;
                if (!has) CHECK(collab_poll(2000)>=0,"alice slot poll");
            }
            CHECK(has,"slot 2 rostered");
        }
        /* Rule matrix on the announced roster state. */
        CHECK(collab_author_may_write(1,2),"owner writes anywhere");
        CHECK(!collab_author_may_write(2,2),"editor blocked unshared");
        CHECK(collab_author_may_write(2,0),"slot 0 is shared");
        CHECK(!collab_author_may_write(99,2),"unknown author denied");
        CHECK(!collab_author_may_write(2,99),"bad slot denied");
        {
            uint32_t holders[1]={2};
            CHECK(collab_slot_share(2,holders,1,err,sizeof(err)),err);
        }
        msg=RAW_EXPECT(&bob,"slot_updated",10000);
        cJSON_Delete(msg);
        {
            int tries, shared=0;
            for (tries=0;tries<50 && !shared;tries++) {
                uint32_t ids[16];
                int n=collab_slot_acl(2,ids,16);
                if (n==1 && ids[0]==2) shared=1;
                else CHECK(collab_poll(2000)>=0,"alice share poll");
            }
            CHECK(shared,"share stored");
        }
        CHECK(collab_author_may_write(2,2),"shared editor writes");
        CHECK(collab_author_may_write(1,2),"owner keeps write");
        /* Bob's eval on the shared slot is accepted and applied. */
        {
            char *json=NULL, *b64=NULL;
            uint8_t *enc=NULL, nonce[24];
            size_t enclen=0, k;
            cJSON *req=NULL;
            uint64_t before=collab_last_eval_seq();
            for (k=0;k<sizeof(nonce);k++) nonce[k]=(uint8_t)(0xf0+k);
            json=ccr_eval_json(2,++bob_seq,"$: note(74).s('sine')");
            CHECK(json!=NULL,"share eval json");
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,CCR_CTRL_EVAL,2,
                bob_pk,bob_sk,nonce,(const uint8_t *)json,strlen(json),
                &enc,&enclen),"share seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","eval_req");
            cJSON_AddNumberToObject(req,"slot",2);
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
            msg=RAW_EXPECT(&bob,"eval",10000);
            {
                const cJSON *slot=cJSON_GetObjectItemCaseSensitive(msg,
                    "slot");
                const cJSON *author=cJSON_GetObjectItemCaseSensitive(msg,
                    "author");
                CHECK(cJSON_IsNumber(slot) && slot->valuedouble==2,
                    "shared slot");
                CHECK(cJSON_IsNumber(author) && author->valuedouble==2,
                    "shared author");
            }
            cJSON_Delete(msg);
            {
                int tries;
                for (tries=0;tries<50 &&
                        collab_last_eval_seq()==before;tries++)
                    CHECK(collab_poll(2000)>=0,"alice share poll");
                CHECK(collab_last_eval_seq()!=before,"shared eval applied");
            }
            msg=RAW_EXPECT(&bob,"ack",10000);
            cJSON_Delete(msg);
        }
        run_ticks(143.5,60);
        {
            TaggedKey keys[64];
            int n=drain_tagged(keys,64), found=0;
            for (i=0;i<n;i++) {
                if (keys[i].slot!=2) continue;
                if (keys[i].freq>586 && keys[i].freq<588) found=1;
            }
            if (!found) {
                fprintf(stderr,"shared slot: %d events",n);
                for (i=0;i<n && i<10;i++)
                    fprintf(stderr," (%.1f,%.1f,s%d)",keys[i].time,
                        keys[i].freq,keys[i].slot);
                fprintf(stderr,"\n");
            }
            CHECK(found,"alice hears shared slot 2");
        }
        /* Unshare: the editor loses write locally and remotely. */
        CHECK(collab_slot_share(2,NULL,0,err,sizeof(err)),err);
        msg=RAW_EXPECT(&bob,"slot_updated",10000);
        cJSON_Delete(msg);
        {
            int tries, unshared=0;
            for (tries=0;tries<50 && !unshared;tries++) {
                if (collab_slot_acl(2,NULL,0)==0) unshared=1;
                else CHECK(collab_poll(2000)>=0,"alice unshare poll");
            }
            CHECK(unshared,"shares cleared");
        }
        CHECK(!collab_author_may_write(2,2),"unshared editor blocked");
        {
            char *json=NULL, *b64=NULL;
            uint8_t *enc=NULL, nonce[24];
            size_t enclen=0, k;
            cJSON *req=NULL;
            for (k=0;k<sizeof(nonce);k++) nonce[k]=(uint8_t)(0xf1+k);
            json=ccr_eval_json(2,++bob_seq,"$: note(75).s('sine')");
            CHECK(json!=NULL,"unshared eval json");
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,CCR_CTRL_EVAL,2,
                bob_pk,bob_sk,nonce,(const uint8_t *)json,strlen(json),
                &enc,&enclen),"unshared seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","eval_req");
            cJSON_AddNumberToObject(req,"slot",2);
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
            msg=RAW_EXPECT(&bob,"error",10000);
            {
                const cJSON *code=cJSON_GetObjectItemCaseSensitive(msg,
                    "code");
                CHECK(cJSON_IsString(code) &&
                    !strcmp(code->valuestring,"perm"),"unshared refused");
            }
            cJSON_Delete(msg);
        }
        /* Room-wide mute filters at the output stage: Alice's eval still
           applies, but slot 2 goes silent while slot 1 keeps playing. */
        CHECK(collab_slot_set_muted(2,1,err,sizeof(err)),err);
        msg=RAW_EXPECT(&bob,"slot_updated",10000);
        cJSON_Delete(msg);
        {
            int tries;
            for (tries=0;tries<50 && !collab_slot_muted(2);tries++)
                CHECK(collab_poll(2000)>=0,"alice mute poll");
            CHECK(collab_slot_muted(2),"slot 2 muted");
        }
        CHECK(collab_eval_send(2,"$: note(76).s('sine')",err,sizeof(err)),
            err);
        {
            int tries;
            uint64_t before=collab_last_eval_seq();
            for (tries=0;tries<50 &&
                    collab_last_eval_seq()==before;tries++)
                CHECK(collab_poll(2000)>=0,"alice muted eval poll");
            CHECK(collab_last_eval_seq()!=before,"muted eval applied");
        }
        msg=RAW_EXPECT(&bob,"eval",10000);
        cJSON_Delete(msg);
        run_ticks(149.5,60);
        {
            TaggedKey keys[64];
            int n=drain_tagged(keys,64), saw0=0, saw2=0;
            for (i=0;i<n;i++) {
                if (keys[i].slot==2) saw2=1;
                if (keys[i].slot==0 && keys[i].freq>293 &&
                    keys[i].freq<294)
                    saw0=1;
            }
            if (!saw0 || saw2) {
                fprintf(stderr,"muted slot: %d events saw0=%d saw2=%d\n",
                    n,saw0,saw2);
                for (i=0;i<n && i<16;i++)
                    fprintf(stderr," (%.1f,%.1f,s%d)",keys[i].time,
                        keys[i].freq,keys[i].slot);
                fprintf(stderr,"\n");
            }
            CHECK(saw0 && !saw2,"muted slot silent, rest audible");
        }
        CHECK(collab_slot_set_muted(2,0,err,sizeof(err)),err);
        msg=RAW_EXPECT(&bob,"slot_updated",10000);
        cJSON_Delete(msg);
        CHECK(collab_eval_send(2,"$: note(77).s('sine')",err,sizeof(err)),
            err);
        {
            int tries;
            uint64_t before=collab_last_eval_seq();
            for (tries=0;tries<50 &&
                    collab_last_eval_seq()==before;tries++)
                CHECK(collab_poll(2000)>=0,"alice unmuted eval poll");
            CHECK(collab_last_eval_seq()!=before,"unmuted eval applied");
        }
        msg=RAW_EXPECT(&bob,"eval",10000);
        cJSON_Delete(msg);
        run_ticks(155.5,60);
        {
            TaggedKey keys[64];
            int n=drain_tagged(keys,64), found=0;
            for (i=0;i<n;i++) {
                if (keys[i].slot!=2) continue;
                if (keys[i].freq>697 && keys[i].freq<699) found=1;
            }
            CHECK(found,"unmuted slot audible again");
        }
        /* Room policy: lock gate and quantum, both echoed to everyone. */
        CHECK(collab_room_set_locked(1,err,sizeof(err)),err);
        {
            int tries;
            for (tries=0;tries<50 && !collab_room_locked();tries++)
                CHECK(collab_poll(2000)>=0,"alice lock poll");
            CHECK(collab_room_locked(),"locked on");
        }
        msg=RAW_EXPECT(&bob,"room_updated",10000);
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(msg,"room"),"locked")),
            "lock broadcast");
        cJSON_Delete(msg);
        CHECK(collab_room_set_locked(0,err,sizeof(err)),err);
        {
            int tries;
            for (tries=0;tries<50 && collab_room_locked();tries++)
                CHECK(collab_poll(2000)>=0,"alice unlock poll");
            CHECK(!collab_room_locked(),"locked off");
        }
        msg=RAW_EXPECT(&bob,"room_updated",10000);
        cJSON_Delete(msg);
        CHECK(collab_room_set_quantum(1,4,err,sizeof(err)),err);
        {
            int tries, got=0;
            for (tries=0;tries<50 && !got;tries++) {
                collab_room_quantum(&qnum,&qden);
                if (qnum==1 && qden==4) got=1;
                else CHECK(collab_poll(2000)>=0,"alice quantum poll");
            }
            CHECK(got,"quantum 1/4 stored");
        }
        msg=RAW_EXPECT(&bob,"room_updated",10000);
        cJSON_Delete(msg);
        CHECK(collab_room_set_quantum(0,1,err,sizeof(err)),err);
        {
            int tries, got=0;
            for (tries=0;tries<50 && !got;tries++) {
                collab_room_quantum(&qnum,&qden);
                if (qnum==0 && qden==1) got=1;
                else CHECK(collab_poll(2000)>=0,"alice live poll");
            }
            CHECK(got,"quantum live stored");
        }
        msg=RAW_EXPECT(&bob,"room_updated",10000);
        cJSON_Delete(msg);
        /* Delete the scratch slot; the room is tidy for the rejoin. */
        CHECK(collab_slot_delete(2,err,sizeof(err)),err);
        msg=RAW_EXPECT(&bob,"slot_deleted",10000);
        cJSON_Delete(msg);
        {
            int tries, gone=0;
            for (tries=0;tries<50 && !gone;tries++) {
                int s[16], n=collab_room_slots(s,16), k, found=0;
                for (k=0;k<n;k++) if (s[k]==2) found=1;
                if (!found) gone=1;
                else CHECK(collab_poll(2000)>=0,"alice delete poll");
            }
            CHECK(gone,"slot 2 deleted");
        }
    }
    /* Reconnect (§10.4): an abrupt drop keeps the member server-side.
       Bob edits while Alice is offline and Alice queues a local edit;
       resume merges the snapshot/log replay, then Alice sends the missing
       kind=4 diff and Bob's shadow replica converges. */
    {
        uint32_t self_before=collab_self_id();
        uint64_t before;
        char *text=NULL, *shadow_text=NULL, *deltas=NULL;
        uint8_t *update=NULL, *enc=NULL, *frame=NULL, *plain=NULL;
        uint8_t nonce[24];
        size_t update_len=0, enclen=0, frame_len=0, plainlen=0;
        size_t payload_len=0, pos, i;
        const uint8_t *payload=NULL;
        CpBinHeader hdr;
        CHECK(self_before==1,"alice is member 1");
        CHECK(collab_room_slot_body(1)!=NULL,"slot 1 body present");
        collab_disconnect();
        msg=RAW_EXPECT(&bob,"member_left",10000);
        cJSON_Delete(msg);

        /* Bob's offline-to-Alice kind=1 edit is stored by the director. */
        shadow_text=cd_text(14,err,sizeof(err));
        CHECK(shadow_text!=NULL,"offline bob shadow");
        pos=strlen(shadow_text);
        free(shadow_text);
        shadow_text=NULL;
        CHECK(cd_apply_local(14,pos,pos,"R",&update,&update_len,err,
            sizeof(err)),"bob offline edit");
        for (i=0;i<sizeof(nonce);i++) nonce[i]=(uint8_t)(0xd0+i);
        CHECK(ccr_seal_frame_nonce(bob_frame,TEST_ROOM,0,0,1,
            ++bob_bin_seq,bob_pk,bob_sk,nonce,update,update_len,&enc,
            &enclen),"bob offline kind=1 seal");
        frame=raw_make_binary(1,0,0,bob_bin_seq,0,enc,enclen,&frame_len);
        CHECK(frame!=NULL,"bob offline frame");
        CHECK(raw_send(&bob,frame,frame_len,1),"bob offline kind=1 send");
        free(update);
        update=NULL;
        free(enc);
        enc=NULL;
        free(frame);
        frame=NULL;

        /* Persist a malformed CRDT payload in a different slot. Its
           authenticated envelope passes the director's opaque store. */
        {
            static const uint8_t invalid_update[]={1};
            const char ping[]="{\"t\":\"ping\",\"t0\":0}";
            CHECK(ccr_seal_frame(bob_frame,TEST_ROOM,0,1,1,++bob_bin_seq,
                bob_pk,bob_sk,invalid_update,sizeof(invalid_update),&enc,
                &enclen),"signed opaque replay fixture");
            frame=raw_make_binary(1,1,0,bob_bin_seq,0,enc,enclen,&frame_len);
            CHECK(frame && raw_send(&bob,frame,frame_len,1),
                "store invalid Yjs payload in slot 1");
            free(frame);
            frame=NULL;
            free(enc);
            enc=NULL;
            CHECK(raw_send(&bob,ping,sizeof(ping)-1,0),"replay send barrier");
            msg=RAW_EXPECT(&bob,"pong",5000);
            cJSON_Delete(msg);
        }
        /* Alice's public edit API accepts and queues while disconnected. */
        text=collab_doc_text(0);
        CHECK(text!=NULL,"alice offline doc");
        pos=strlen(text);
        free(text);
        text=NULL;
        CHECK(collab_submit_edit(0,pos,pos,"L",err,sizeof(err)),err);
        text=collab_doc_text(0);
        CHECK(text && !strcmp(text,"A\303\247\360\237\230\200BSL"),
            "alice offline edit queued locally");
        free(text);
        text=NULL;

        CHECK(collab_reconnect(err,sizeof(err)),err);
        CHECK(collab_joined() && collab_synced(),"rejoined after drop");
        CHECK(collab_self_id()==self_before,"same member after resume");
        CHECK(collab_slot_resyncing(1) && !collab_slot_resyncing(0),
            "bad replay quarantines only its own slot");
        {
            int tries, back=0;
            for (tries=0;tries<50 && !back;tries++) {
                if (collab_member_count()==2) back=1;
                else CHECK(collab_poll(2000)>=0,"rejoin member poll");
            }
            CHECK(back,"roster restored");
        }
        CHECK(collab_room_slot_body(1)!=NULL,"slot 1 body survives drop");
        msg=RAW_EXPECT(&bob,"member_joined",10000);
        cJSON_Delete(msg);
        frame=raw_expect_binary(&bob,&frame_len,10000);
        CHECK(frame!=NULL,"bob receives alice kind=4");
        CHECK(cp_parse_binary(frame,frame_len,&hdr,&payload,&payload_len)==
            CP_E_NONE,"kind=4 header");
        CHECK(hdr.kind==4 && hdr.slot==0 && hdr.member==1 &&
            hdr.flags==0 && hdr.seq>alice_first_bin_seq,
            "kind=4 routing and resume-preserved seq");
        CHECK(ccr_open_frame(bob_frame,TEST_ROOM,hdr.epoch,hdr.slot,
            hdr.kind,hdr.seq,alice_pk,payload,payload_len,&plain,&plainlen)==1,
            "bob verifies alice kind=4");
        CHECK(cd_apply_remote(14,plain,plainlen,&deltas,err,sizeof(err)),
            "bob applies reconnect diff");
        free(deltas);
        deltas=NULL;
        free(plain);
        plain=NULL;
        free(frame);
        frame=NULL;
        text=collab_doc_text(0);
        shadow_text=cd_text(14,err,sizeof(err));
        CHECK(text && shadow_text && !strcmp(text,shadow_text),
            "offline edits converge through kind=4");
        free(text);
        text=NULL;
        free(shadow_text);
        shadow_text=NULL;
        CHECK(collab_doc_deltas(0,&deltas),"replay remote edit has UI delta");
        free(deltas);
        deltas=NULL;

        CHECK(collab_poll(0)>=0,"replay quarantine request pump");
        msg=RAW_EXPECT(&bob,"snapshot_req",5000);
        {
            static const uint8_t empty_snapshot[]={0,0};
            const cJSON *slot=cJSON_GetObjectItemCaseSensitive(msg,"slot");
            int tries;
            CHECK(cJSON_IsNumber(slot) && slot->valueint==1 &&
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg,"resync")),
                "bad replay requests recovery only for slot 1");
            CHECK(ccr_seal_frame(bob_frame,TEST_ROOM,0,1,
                CP_BIN_RESYNC_SNAPSHOT,++bob_bin_seq,bob_pk,bob_sk,
                empty_snapshot,sizeof(empty_snapshot),&enc,&enclen),
                "healthy empty slot snapshot");
            frame=raw_make_binary(CP_BIN_RESYNC_SNAPSHOT,1,0,bob_bin_seq,0,
                enc,enclen,&frame_len);
            CHECK(frame && raw_send(&bob,frame,frame_len,1),
                "send recovery snapshot for slot 1");
            free(frame);
            frame=NULL;
            free(enc);
            enc=NULL;
            for (tries=0;tries<20 && collab_slot_resyncing(1);tries++)
                CHECK(collab_poll(100)>=0,"replay recovery poll");
            CHECK(!collab_slot_resyncing(1),"invalid replay slot recovers");
        }
        cJSON_Delete(msg);

        /* The room still works after resume. */
        CHECK(collab_eval_send(0,"$: note(63).s('sine')",err,sizeof(err)),
            err);
        before=collab_last_eval_seq();
        {
            int tries;
            for (tries=0;tries<50 &&
                    collab_last_eval_seq()==before;tries++)
                CHECK(collab_poll(2000)>=0,"post-resume poll");
            CHECK(collab_last_eval_seq()!=before,"post-resume eval applied");
        }
        msg=RAW_EXPECT(&bob,"eval",10000);
        cJSON_Delete(msg);
        free(update);
        free(enc);
        free(frame);
        free(plain);
        /* Acks relay to the eval author (Alice herself here); Bob gets
           the broadcast only. */
    }
    /* Disaster recovery: the director restarts with empty state. Resume
       fails, so reconnect falls back to the original admission and
       recreates the room (same opk: the pin still matches); Bob rejoins
       and the room works again. */
    {
        char daddr[64];
        pid_t pid;
        CHECK(test_child>0,"director child");
        kill(test_child,15);
        waitpid(test_child,NULL,0);
        test_child=-1;
        snprintf(daddr,sizeof(daddr),"127.0.0.1:%d",port);
        usleep(200000);
        pid=fork();
        CHECK(pid>=0,"respawn fork");
        if (pid==0) {
            execl(binary,"tompouce-director","--listen",daddr,
                "--admission-key-file",keypath,"--blob-store",
                (char *)NULL);
            _exit(127);
        }
        test_child=pid;
        {
            /* A bare CONNECT_ONLY perform succeeds on TCP alone, which
               the proxy completes even with nothing behind it: wait for
               a hello that draws a welcome instead. */
            int tries, up=0;
            for (tries=0;tries<50 && !up;tries++) {
                if (tries>0) usleep(100000);
                up=probe_ready_url(url);
            }
            CHECK(up,"director respawned");
        }
        /* Bob's old connection died with the director. */
        curl_easy_cleanup(bob.handle);
        memset(&bob,0,sizeof(bob));
        CHECK(collab_reconnect(err,sizeof(err)),err);
        CHECK(collab_joined() && collab_synced(),"rejoined fresh room");
        CHECK(collab_self_id()==1,"owner is member 1 again");
        {
            int s[16], n=collab_room_slots(s,16);
            CHECK(n==1 && s[0]==0,"fresh room has only empty slot 0");
            CHECK(collab_room_slot_body(0)==NULL &&
                collab_room_slot_body(1)==NULL,"no bodies survive restart");
        }
        bob_join(&bob,url,admission,bob_pk,bob_sk,bob_sub,bob_challenge,
            alice_pk,&have_alice_pk,NULL,0);
        CHECK(collab_self_id()==1,"still member 1");
        {
            int tries, back=0;
            for (tries=0;tries<50 && !back;tries++) {
                if (collab_member_count()==2) back=1;
                else CHECK(collab_poll(2000)>=0,"post-restart poll");
            }
            CHECK(back,"roster restored after restart");
        }
        CHECK(collab_eval_send(0,"$: note(64).s('sine')",err,sizeof(err)),
            err);
        {
            int tries;
            uint64_t b3=collab_last_eval_seq();
            for (tries=0;tries<50 &&
                    collab_last_eval_seq()==b3;tries++)
                CHECK(collab_poll(2000)>=0,"fresh room eval poll");
            CHECK(collab_last_eval_seq()!=b3,"fresh room eval applied");
        }
        msg=RAW_EXPECT(&bob,"eval",10000);
        cJSON_Delete(msg);
    }
    /* Owner invites via the public API (§14.2): link material is
       shape-checked, the owner self-verifies, and Bob (preshared, no
       certificate) still verifies while the pin is trust-on-first-use.
       Alice then leaves and redeems her own invite with the owner key
       pinned: the pin goes strong, Bob becomes an unverified ghost, and
       his fresh evals never stage. */
    {
        char invite_id[27], invite_isk_b64[88];
        uint8_t isk[64];
        size_t outlen=0;
        uint32_t alice_new=0;
        uint64_t before=0;
        CHECK(collab_invite_create(1,4,3600,invite_id,invite_isk_b64,err,
            sizeof(err)),err);
        CHECK(strlen(invite_id)==26,"invite id shape");
        CHECK(cp_b64_decode(invite_isk_b64,isk,sizeof(isk),&outlen) &&
            outlen==sizeof(isk),"invite secret shape");
        {
            char invite_link[CL_LINK_MAX+1];
            CollabLink parsed;
            memset(&parsed,0,sizeof(parsed));
            CHECK(collab_invite_link(invite_id,invite_isk_b64,invite_link,
                sizeof(invite_link)),"LAN invite link");
            CHECK(!strncmp(invite_link,"http://127.0.0.1:",
                strlen("http://127.0.0.1:")),"plaintext invite scheme");
            CHECK(cl_parse_link(invite_link,&parsed,err,sizeof(err)),
                "parse LAN invite");
            CHECK(parsed.kind==COLLAB_LINK_INVITE && parsed.plaintext==1 &&
                parsed.port==(unsigned)port &&
                !strcmp(parsed.room,TEST_ROOM),"LAN invite fields");
            cl_link_clear(&parsed);
        }
        CHECK(collab_member_verified(collab_self_id()),
            "owner self verified");
        CHECK(collab_member_verified(2),"preshared bob verified under TOFU");
        /* Finish the ordered relay batch with a valid record. Bob uses a
           fresh message bucket here, away from the earlier manifest burst. */
        {
            double room_now=0;
            uint64_t on_grid;
            int tries;
            for (tries=0;tries<100;tries++) {
                if (collab_room_cycle_now(&room_now) && room_now>0.5) break;
                CHECK(collab_poll(30)>=0,"slider receive window poll");
            }
            CHECK(room_now>0.5,"slider receive window clock");
            on_grid=(uint64_t)ceil((room_now+.4)*8);
            raw_send_slider(&bob,bob_sub,bob_pk,bob_sk,0,CCR_CTRL_SLIDER,
                1,on_grid*8+1,64);
            raw_send_slider(&bob,bob_sub,bob_pk,bob_sk,0,CCR_CTRL_SLIDER,
                2,on_grid+800,8);
            raw_send_slider(&bob,bob_sub,bob_pk,bob_sk,0,CCR_CTRL_SLIDER,
                3,0,8);
            raw_send_slider(&bob,bob_sub,bob_pk,bob_sk,0,CCR_CTRL_EVAL,
                4,on_grid,8);
            raw_send_slider(&bob,bob_sub,bob_pk,bob_sk,0,CCR_CTRL_SLIDER,
                5,on_grid,8);
            for (tries=0;tries<100 &&
                !scheduler_slider_pending(0,5,NULL,NULL);tries++)
                CHECK(collab_poll(30)>=0,"slider receive validation poll");
            CHECK(scheduler_slider_pending(0,5,NULL,NULL),"valid grid slider");
            for (int bad=1;bad<=4;bad++)
                CHECK(!scheduler_slider_pending(0,bad,NULL,NULL),
                    "invalid slider left queue untouched");
        }
        CHECK(collab_leave_room(),"invite leave");
        CHECK(!scheduler_slider_pending(0,5,NULL,NULL),"sealed leave clears slider");
        msg=RAW_EXPECT(&bob,"member_left",10000);
        cJSON_Delete(msg);
        {
            int tries, connected=0;
            for (tries=0;tries<50 && !connected;tries++) {
                if (tries>0) usleep(100000);
                memset(err,0,sizeof(err));
                connected=collab_connect(&cfg,err,sizeof(err));
                if (!connected) collab_disconnect();
            }
            CHECK(connected,"alice reconnect");
        }
        CHECK(collab_join_invite(TEST_ROOM,room_key,invite_id,isk,
            have_alice_pk?alice_pk:NULL,err,sizeof(err)),err);
        sodium_memzero(isk,sizeof(isk));
        CHECK(collab_joined() && collab_synced(),"alice rejoined");
        alice_new=collab_self_id();
        CHECK(alice_new!=0 && alice_new!=2,"alice new member id");
        CHECK(collab_member_verified(alice_new),"owner verified via pin");
        {
            int tries;
            for (tries=0;tries<50 && collab_member_count()<2;tries++)
                CHECK(collab_poll(2000)>=0,"rejoin member poll");
            CHECK(collab_member_count()==2,"two members after rejoin");
        }
        CHECK(!collab_member_verified(2),"bob is a ghost under strong pin");
        /* The director still relays Bob's correctly signed slot-0 frame,
           but Alice's certificate/ACL re-check must drop the ghost's CRDT
           update before it reaches Yjs or the UI outbox. */
        {
            char *text=NULL, *after=NULL, *empty=NULL, *pending=NULL;
            uint8_t *update=NULL, *enc=NULL, *frame=NULL, nonce[24];
            size_t update_len=0, enclen=0, frame_len=0, i;
            int tries;
            CHECK(collab_doc_deltas(0,&pending),"rejoin replay UI delta");
            free(pending);
            pending=NULL;
            CHECK(cd_slot_create(15,err,sizeof(err)),"ghost update doc");
            CHECK(cd_apply_local(15,0,0,"ghost",&update,&update_len,err,
                sizeof(err)),"ghost update encode");
            CHECK(cd_slot_drop(15),"ghost update doc drop");
            for (i=0;i<sizeof(nonce);i++) nonce[i]=(uint8_t)(0xe0+i);
            CHECK(ccr_seal_frame_nonce(bob_frame,TEST_ROOM,0,0,1,
                ++bob_bin_seq,bob_pk,bob_sk,nonce,update,update_len,&enc,
                &enclen),"ghost kind=1 seal");
            frame=raw_make_binary(1,0,0,bob_bin_seq,0,enc,enclen,&frame_len);
            CHECK(frame!=NULL,"ghost kind=1 frame");
            CHECK(raw_send(&bob,frame,frame_len,1),"ghost kind=1 send");
            text=collab_doc_text(0);
            CHECK(text!=NULL,"pre-ghost doc");
            for (tries=0;tries<5;tries++)
                CHECK(collab_poll(1000)>=0,"ghost document poll");
            after=collab_doc_text(0);
            CHECK(after && !strcmp(after,text),"ghost document update dropped");
            CHECK(!collab_doc_deltas(0,&empty) && !empty,
                "ghost update emits no UI delta");
            free(empty);
            free(pending);
            free(after);
            free(text);
            free(update);
            free(enc);
            free(frame);
        }
        before=collab_last_eval_seq();
        /* Drain Alice's rejoin announcement from Bob's queue so the
           eval expect below sees the broadcast, not the roster. */
        msg=RAW_EXPECT(&bob,"member_joined",10000);
        cJSON_Delete(msg);
        {
            char *json=NULL, *b64=NULL;
            uint8_t *enc=NULL, nonce[24];
            size_t enclen=0, k;
            cJSON *req=NULL;
            for (k=0;k<sizeof(nonce);k++) nonce[k]=(uint8_t)(0xe0+k);
            json=ccr_eval_json(1,++bob_seq,"$: note(69).s('sine')");
            CHECK(json!=NULL,"ghost eval json");
            CHECK(ccr_seal_ctrl_nonce(bob_sub,TEST_ROOM,0,CCR_CTRL_EVAL,1,
                bob_pk,bob_sk,nonce,(const uint8_t *)json,strlen(json),
                &enc,&enclen),"ghost seal");
            free(json);
            b64=malloc(4*((enclen+2)/3)+1);
            CHECK(b64!=NULL,"oom");
            b64[cp_b64_encode(enc,enclen,b64,4*((enclen+2)/3)+1)]=0;
            sodium_memzero(enc,enclen);
            free(enc);
            req=cJSON_CreateObject();
            cJSON_AddStringToObject(req,"t","eval_req");
            cJSON_AddNumberToObject(req,"slot",1);
            cJSON_AddStringToObject(req,"enc",b64);
            free(b64);
            raw_send_json(&bob,req);
            cJSON_Delete(req);
        }
        msg=RAW_EXPECT(&bob,"eval",10000);
        cJSON_Delete(msg);
        {
            int tries;
            for (tries=0;tries<5;tries++)
                CHECK(collab_poll(1000)>=0,"ghost poll");
        }
        CHECK(collab_last_eval_seq()==before,"ghost eval dropped");
        /* No ack follows a dropped eval. The scheduled 0.7 tempo
           activation may broadcast its clock here; drain clocks, fail
           on anything else. */
        {
            int quiet=0, guard=0;
            while (guard++<10) {
                cJSON *extra=raw_recv(&bob,1500);
                const cJSON *t;
                if (!extra) {
                    quiet=1;
                    break;
                }
                t=cJSON_GetObjectItemCaseSensitive(extra,"t");
                if (cJSON_IsString(t) &&
                    !strcmp(t->valuestring,"clock")) {
                    char *dump=cJSON_PrintUnformatted(extra);
                    fprintf(stderr,"flow: draining async clock: %s\n",
                        dump?dump:"null");
                    free(dump);
                    cJSON_Delete(extra);
                    continue;
                }
                {
                    char *dump=cJSON_PrintUnformatted(extra);
                    fprintf(stderr,"unexpected frame after ghost eval: %s\n",
                        dump?dump:"null");
                    free(dump);
                    cJSON_Delete(extra);
                    break;
                }
            }
            CHECK(quiet,"no ack for ghost eval");
        }
    }
    /* Jam-slot undo/redo uses the local-origin Yjs history, not the UI's
       snapshot stack, and emits ordinary kind=1 updates. */
    {
        char *before=collab_doc_text(0), *undone=NULL, *redone=NULL;
        CHECK(before!=NULL,"doc before undo");
        CHECK(collab_doc_undo(0,err,sizeof(err)),err);
        undone=collab_doc_text(0);
        CHECK(undone!=NULL && strcmp(undone,before)!=0,
            "Yjs undo changes local document");
        CHECK(collab_doc_redo(0,err,sizeof(err)),err);
        redone=collab_doc_text(0);
        CHECK(redone!=NULL && !strcmp(redone,before),
            "Yjs redo restores local document");
        free(before);
        free(undone);
        free(redone);
    }
    /* Soak gate (§8 acceptance): with both clients on the room, Alice's
       offset p95 stays under the configured bound and the generator
       barely re-anchors, while periodic evals activate at the identical
       cycle on both clients (a late application would stall the round
       trip or force a re-anchor, both gated). Off by default so ctest
       is unaffected; scripts/netem-matrix.sh drives the rows
       (TOMPOUCE_NETEM plus a duration). Bob's socket is pumped each
       block (a lone ping_req at a time, well under his rate limit);
       anything unexpected on it fails the soak. */
    {
        const char *sev=getenv("TOMPOUCE_SOAK_SECONDS");
        long secs=sev?atol(sev):0;
        if (secs>0) {
            const char *smax=getenv("TOMPOUCE_SOAK_MAX_OFF_US");
            const char *sre=getenv("TOMPOUCE_SOAK_MAX_REANCHORS");
            double max_off_us=smax?atof(smax):2000.0;
            unsigned long long max_re=sre?(unsigned long long)atol(sre):1ULL;
            double max_off=0.0, max_eps=0.0, max_drift=0.0, p95=0.0;
            double *offs=NULL, key;
            size_t ncap=(size_t)(secs<0?0:secs)*2+64, noff=0, k, a;
            unsigned long long re0, re1, last_seq;
            double end, next_eval;
            int eval_alt=0, gate_started=0, warm_evals=2;
            offs=malloc(ncap*sizeof(*offs));
            CHECK(offs!=NULL,"soak sample buffer");
            fprintf(stderr,"flow: soak %ld s (p95 off %.0f us, max re %llu)\n",
                secs<0?0:secs,max_off_us,max_re);
            /* Settle through any reset transient first (the skew block
               above drops both fits); only the steady state is gated,
               as with the matrix warmup exclusion. */
            run_ticks_realtime(40);
            {
                cJSON *stray=raw_recv(&bob,20);
                CHECK(stray==NULL,"soak settle quiet except pings");
            }
            re0=scheduler_collab_reanchors();
            last_seq=collab_last_eval_seq();
            end=now_seconds()+(double)(secs<0?0:secs);
            next_eval=now_seconds()+5.0;
            while (now_seconds()<end) {
                double off, eps, drift;
                cJSON *stray;
                run_ticks_realtime(8);
                off=fabs(collab_clock_offset_us());
                eps=collab_clock_epsilon_us();
                drift=fabs(collab_clock_drift());
                if (off>max_off) max_off=off;
                if (eps>max_eps) max_eps=eps;
                if (drift>max_drift) max_drift=drift;
                if (noff<ncap) offs[noff++]=off;
                stray=raw_recv(&bob,20);
                CHECK(stray==NULL,"soak bob quiet except pings");
                if (now_seconds()>=next_eval) {
                    const char *body=eval_alt?
                        "$: note(64).s('sine')":"$: note(60).s('sine')";
                    uint64_t num=0;
                    unsigned den=1;
                    cJSON *fr;
                    const cJSON *at;
                    eval_alt=!eval_alt;
                    next_eval=now_seconds()+30.0;
                    CHECK(collab_eval_send(0,body,err,sizeof(err)),
                        "soak eval send");
                    for (i=0;i<25 && collab_last_eval_seq()==last_seq;i++)
                        CHECK(collab_poll(1000)>=0,"soak eval poll");
                    CHECK(collab_last_eval_seq()!=last_seq,
                        "soak eval applied");
                    last_seq=collab_last_eval_seq();
                    fr=RAW_EXPECT(&bob,"eval",15000);
                    at=cJSON_GetObjectItemCaseSensitive(fr,"at_cycle");
                    CHECK(cJSON_IsArray(at) && cJSON_GetArraySize(at)==2,
                        "soak cycle pair");
                    num=(uint64_t)cJSON_GetArrayItem(at,0)->valuedouble;
                    den=(unsigned)cJSON_GetArrayItem(at,1)->valuedouble;
                    CHECK(den>=1 && fabs((double)num/(double)den-
                        collab_last_eval_cycle())<1e-9,
                        "soak same instant both clients");
                    cJSON_Delete(fr);
                    /* No ack wait: the director routes acks to the eval's
                       author, so Alice's own ack comes back to her, not
                       Bob. Her timely application is covered by the
                       round trip completing inside the expect timeouts
                       with no re-anchor beyond the row bound. */
                    fprintf(stderr,"flow: soak eval #%llu at %.4f\n",
                        (unsigned long long)last_seq,
                        collab_last_eval_cycle());
                    if (!gate_started) {
                        /* The first evals after the preceding rejoin/rotate
                           sections re-acquire the room cursor. Exclude those
                           transient activations, then gate a full
                           steady-state window. */
                        if (warm_evals>1) {
                            warm_evals--;
                        } else {
                        gate_started=1;
                        run_ticks_realtime(40);
                        for (i=0;i<10;i++) {
                            cJSON *extra=raw_recv(&bob,100);
                            const cJSON *t;
                            if (!extra) break;
                            if (raw_answer_ping(&bob,extra)) {
                                cJSON_Delete(extra);
                                continue;
                            }
                            t=cJSON_GetObjectItemCaseSensitive(extra,"t");
                            if (!cJSON_IsString(t) ||
                                (strcmp(t->valuestring,"sealed_msg") &&
                                 strcmp(t->valuestring,"clock"))) {
                                char *dump=cJSON_PrintUnformatted(extra);
                                fprintf(stderr,"soak gate drain: %s\n",
                                    dump?dump:"null");
                                free(dump);
                                cJSON_Delete(extra);
                                CHECK(0,"soak gate drain async only");
                            }
                            cJSON_Delete(extra);
                        }
                        re0=scheduler_collab_reanchors();
                        end=now_seconds()+(double)(secs<0?0:secs);
                        noff=0;
                        max_off=max_eps=max_drift=0.0;
                        fprintf(stderr,"flow: soak gate starts after warmup "
                            "eval\n");
                    }
                }
            }
            }
            re1=scheduler_collab_reanchors();
            /* p95 over the steady-state samples, matching the §17.3
               "p95 room_us" language; the maximum is reported alongside
               for diagnostics but not gated. */
            for (k=1;k<noff;k++) {
                key=offs[k];
                a=k;
                while (a>0 && offs[a-1]>key) {
                    offs[a]=offs[a-1];
                    a--;
                }
                offs[a]=key;
            }
            if (noff>0)
                p95=offs[(size_t)(0.95*(double)noff+0.999999)-1];
            free(offs);
            fprintf(stderr,
                "flow: soak max off %.0f us p95 %.0f us eps %.0f us drift %.1f ppm re-anchors %llu\n",
                max_off,p95,max_eps,max_drift*1e6,re1-re0);
            CHECK(p95<=max_off_us,"soak p95 within row bound");
            CHECK(re1-re0<=max_re,"soak re-anchors within row bound");
        }
    }
    /* Leave: Alice's departure relays to Bob. */
    {
        uint32_t leaving=collab_self_id();
        CHECK(leaving!=0,"alice still joined");
        CHECK(collab_leave_room(),"leave");
        msg=RAW_EXPECT(&bob,"member_left",10000);
        {
            const cJSON *member=cJSON_GetObjectItemCaseSensitive(msg,
                "member");
            const cJSON *mid=cJSON_IsObject(member)?
                cJSON_GetObjectItemCaseSensitive(member,"member"):NULL;
            CHECK(cJSON_IsNumber(mid) &&
                (uint32_t)mid->valuedouble==leaving,"left id");
        }
        cJSON_Delete(msg);
    }
    /* Owner rotation (§14.6): rejoin as owner after the leave, rotate the
       room key, and verify the director broadcasts a signed envelope to
       Bob and both clients clear pending state. */
    {
        uint16_t before;
        CcrRekeyEntry entries[16];
        uint8_t digest[32], sig[64], new_key[32], sealed[80];
        const cJSON *entry, *sig_item;
        size_t outlen=0, n=0;
        int epoch, tries, found=0, at;
        {
            int rejoined;
            CHECK(collab_connect(&cfg,err,sizeof(err)),"owner reconnect");
            rejoined=collab_join_room(TEST_ROOM,room_key,1,err,
                sizeof(err));
            CHECK(rejoined,err[0]?err:"owner rejoin for rotate");
        }
        for (tries=0;tries<50 && collab_member_count()<2;tries++)
            CHECK(collab_poll(2000)>=0,"rotate roster poll");
        CHECK(collab_member_count()==2,"bob still present for rotate");
        before=collab_key_epoch();
        CHECK(collab_rotate(err,sizeof(err)),err);
        CHECK(collab_key_rotation_pending()==1,"rotation pending");
        msg=RAW_EXPECT(&bob,"rekey",10000);
        {
            const cJSON *epoch_item=cJSON_GetObjectItemCaseSensitive(msg,
                "epoch");
            const cJSON *array=cJSON_GetObjectItemCaseSensitive(msg,
                "entries");
            CHECK(cJSON_IsNumber(epoch_item),"rekey epoch");
            epoch=(int)epoch_item->valuedouble;
            CHECK(epoch==(int)before+1,"epoch bumped once");
            sig_item=cJSON_GetObjectItemCaseSensitive(msg,"osig");
            CHECK(cJSON_IsString(sig_item) &&
                cp_b64_decode(sig_item->valuestring,sig,sizeof(sig),
                    &outlen) && outlen==sizeof(sig),"rekey sig");
            cJSON_ArrayForEach(entry,array) {
                const cJSON *mid=cJSON_GetObjectItemCaseSensitive(entry,
                    "member");
                const cJSON *se=cJSON_GetObjectItemCaseSensitive(entry,
                    "sealed");
                CHECK(n<16 && cJSON_IsNumber(mid) && cJSON_IsString(se) &&
                    cp_b64_decode(se->valuestring,sealed,sizeof(sealed),
                        &outlen) && outlen==sizeof(sealed),"rekey entry");
                entries[n].member=(uint32_t)mid->valuedouble;
                entries[n].len=sizeof(sealed);
                memcpy(entries[n].sealed,sealed,sizeof(sealed));
                if (entries[n].member==collab_self_id()) found=1;
                n++;
            }
            CHECK(n==(size_t)collab_member_count() && found==1,
                "one entry per member");
            CHECK(ccr_rekey_digest(entries,n,digest),"rekey digest");
            CHECK(ccr_rekey_verify(alice_pk,TEST_ROOM,(uint16_t)epoch,
                digest,sig),"owner rekey signature");
            at=-1;
            for (i=0;i<(int)n;i++)
                if (entries[i].member==2) at=i;
            CHECK(at>=0 && ccr_rekey_open(bob_sk,entries[at].sealed,
                new_key),"bob opens envelope");
        }
        cJSON_Delete(msg);
        for (tries=0;tries<50 && (collab_key_epoch()!=(uint16_t)epoch ||
                collab_key_rotation_pending());tries++)
            CHECK(collab_poll(2000)>=0,"rotate poll");
        CHECK(collab_key_epoch()==(uint16_t)epoch,
            "alice installed new epoch");
        CHECK(collab_key_rotation_pending()==0,"alice pending cleared");
        msg=RAW_EXPECT(&bob,"snapshot_req",5000);
        {
            const cJSON *slot=cJSON_GetObjectItemCaseSensitive(msg,"slot");
            const cJSON *upto=cJSON_GetObjectItemCaseSensitive(msg,"upto");
            CHECK(cJSON_IsNumber(slot) && slot->valueint==0 &&
                cJSON_IsObject(upto) && !upto->child &&
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg,"refresh")),
                "rekey requests a stored snapshot with an empty log");
        }
        cJSON_Delete(msg);
        msg=RAW_EXPECT(&bob,"snapshot_req",5000);
        {
            const cJSON *slot=cJSON_GetObjectItemCaseSensitive(msg,"slot");
            CHECK(cJSON_IsNumber(slot) && slot->valueint==1 &&
                cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(msg,"refresh")),
                "rekey requests a refresh from the owner of slot 1");
        }
        cJSON_Delete(msg);
        sodium_memzero(new_key,sizeof(new_key));
        fprintf(stderr,"flow: rotate ok (epoch %u -> %d)\n",
            (unsigned)before,epoch);
    }
    /* Owner kick (§14.6): the target gets `kicked`, remaining members get
       a verified `member_kicked` and drop the member from their roster. */
    {
        int tries;
        const cJSON *ban;
        uint16_t before=collab_key_epoch();
        CHECK(collab_member_present(2),"bob present before kick");
        CHECK(!collab_kick(collab_self_id(),0,err,sizeof(err)),
            "owner cannot kick their own key");
        CHECK(!collab_kick(2,2,err,sizeof(err)) && collab_member_present(2),
            "invalid kick action leaves member present");
        CHECK(collab_kick(2,0,err,sizeof(err)),err);
        CHECK(!collab_rotate(err,sizeof(err)),
            "rotation waits for verified removal");
        msg=RAW_EXPECT(&bob,"kicked",10000);
        ban=cJSON_GetObjectItemCaseSensitive(msg,"ban");
        CHECK(cJSON_IsFalse(ban) || !ban,"kicked is not a ban");
        cJSON_Delete(msg);
        for (tries=0;tries<50 && collab_member_present(2);tries++)
            CHECK(collab_poll(2000)>=0,"kick roster poll");
        CHECK(!collab_member_present(2),"bob removed from roster");
        for (tries=0;tries<100 && (collab_key_epoch()==before ||
                collab_key_rotation_pending());tries++)
            CHECK(collab_poll(1000)>=0,"post-kick rotation poll");
        CHECK(collab_key_epoch()==before+1 && !collab_member_present(2),
            "rotation completes with removed member excluded");
        fprintf(stderr,"flow: kick ok\n");
    }
    /* Room id generation: shape-checked, distinct, valid. */
    {
        char id1[27], id2[27];
        uint8_t key1[32], key2[32];
        CHECK(collab_generate_room(id1,key1),"gen room");
        CHECK(collab_generate_room(id2,key2),"gen room");
        CHECK(strlen(id1)==26 && ccr_room_ok(id1),"room id shape");
        CHECK(strcmp(id1,id2) && memcmp(key1,key2,sizeof(key1)),
            "room ids unique");
        sodium_memzero(key1,sizeof(key1));
        sodium_memzero(key2,sizeof(key2));
    }
    CHECK(collab_room_delete(err,sizeof(err)),err);
    CHECK(!collab_joined(),"room delete ends the joined session");
    CHECK(collab_clock_max_delay_ms()<0.0,"leaving clears director delay");
    CHECK(collab_clock_have_fit(),"converged clock before reconnect");
    memset(&cfg,0,sizeof(cfg));
    snprintf(cfg.url,sizeof(cfg.url),"%s",url);
    CHECK(collab_connect(&cfg,err,sizeof(err)),err);
    CHECK(collab_clock_have_fit(),"same endpoint retains clock fit");
    snprintf(cfg.url,sizeof(cfg.url),"ws://localhost%s",url+strlen("ws://127.0.0.1"));
    CHECK(collab_connect(&cfg,err,sizeof(err)),err);
    CHECK(!collab_clock_have_fit(),"new endpoint clears the old clock fit");
    curl_easy_cleanup(bob.handle);
    collab_disconnect();
    sodium_memzero(bob_sk,sizeof(bob_sk));
    puts("collab flow ok");
    return 0;
}
