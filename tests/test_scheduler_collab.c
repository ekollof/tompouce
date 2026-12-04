/* Staged activation: window splitting, late-path equivalence and queued-note
   survival. Drives schedule_live_javascript directly with a silent clock:
   no audio device, no UI, no threads. */
#include <assert.h>
#include <math.h>
#include <string.h>
#include "../src/audio.c"
#include "collab.h"
#ifdef HAVE_COLLAB
static int reanchor_test;
static int stop_during_tick;
static int test_joined(void) { return reanchor_test; }
static double test_room_cps(void) { return reanchor_test?0.5:0.0; }
static int test_room_cycle(double *cycle) {
    *cycle=10.25;
    return reanchor_test;
}
static double test_audio_shift;
static int test_room_audio(double cycle, double latency, double *time) {
    (void)latency;
    *time=100.0+(cycle-10)*2-test_audio_shift;
    return reanchor_test;
}
static void test_update_visuals(JsProgram *program, double now, double origin,
    double seconds) {
    if (stop_during_tick) {
        assert(tracks[0].js_cursor==10 && tracks[0].js_anchor_time==100);
        scheduler_transport_set(0);
    } else {
        javascript_update_visuals(program,now,origin,seconds);
    }
}
#define collab_joined test_joined
#define collab_audio_trusted test_joined
#define collab_room_cps_now test_room_cps
#define collab_room_cycle_now test_room_cycle
#define collab_audio_time_for_cycle test_room_audio
#define javascript_update_visuals test_update_visuals
#endif
#include "../src/scheduler.c"
#include "track.h"
#define PROG_A "$: note(\"c4*8\").s(\"sine\")"
#define PROG_B "$: note(\"e4*8\").s(\"sine\")"
#define PROG_SLIDER "$: note(\"c4*8\").s(\"sine\").gain(slider(.5,0,1,.1))"
typedef struct {
    double time, freq;
} EvKey;
static int evkey_cmp(const void *a, const void *b) {
    const EvKey *x=a, *y=b;
    if (x->time<y->time) return -1;
    if (x->time>y->time) return 1;
    if (x->freq<y->freq) return -1;
    if (x->freq>y->freq) return 1;
    return 0;
}
static void run_gen(double now) {
    pthread_mutex_lock(&tracks_lock);
    assert(schedule_live_javascript(now));
    pthread_mutex_unlock(&tracks_lock);
}
/* Tick like the 100 ms driver: each call re-queries once it is due. */
static void run_ticks(double first, int n) {
    int i;
    for (i=0;i<n;i++) run_gen(first+0.1*i);
}
/* Identical starting conditions for every run: stopped, cleared, loaded
   fresh at audio time 100 with 120 bpm, then playing. The clear must come
   before the load: clearing after would bump the queue generation past
   the program's compile generation and the generator would (correctly)
   treat every window as stale. */
static void reset(const char *code) {
    audio_set_bpm(120.0);
    audio_time=100.0;
    audio_toggle_play(0);
    event_queue_clear();
    assert(track_load_from_code(code));
    audio_time=100.0;
    audio_toggle_play(1);
}
/* Compile exactly like track_load_from_code does, for staging. */
static int compile_slot(const char *code, JsProgram **prog, cJSON **meta) {
    char error[512];
    JsProgram *previous=NULL;
    pthread_mutex_lock(&tracks_lock);
    if (track_count==1 && tracks[0].javascript) {
        previous=tracks[0].javascript;
        javascript_retain(previous);
    }
    pthread_mutex_unlock(&tracks_lock);
    *prog=javascript_compile_from(code,audio_get_bpm(),previous,meta,error,
        sizeof(error));
    if (*prog && !javascript_prepare_csound_from(*prog,*meta,previous,error,
            sizeof(error))) {
        javascript_free(*prog);
        *prog=NULL;
        cJSON_Delete(*meta);
        *meta=NULL;
    }
    javascript_free(previous);
    return *prog!=NULL;
}
/* Copy the accepted queue in cycle order. Local single programs carry no
   hap id and stay slot 0; room composites tag events per slot. */
static int drain(EvKey *out, int cap) {
    QNode *node;
    int n=0;
    pthread_mutex_lock(&tracks_lock);
    for (node=qhead;node && n<cap;node=node->next) {
        assert(node->ev.slot==0);
        out[n].time=node->ev.time;
        out[n].freq=node->ev.freq;
        n++;
    }
    pthread_mutex_unlock(&tracks_lock);
    event_queue_clear();
    qsort(out,(size_t)n,sizeof(*out),evkey_cmp);
    return n;
}
/* Same copy without clearing: lets the test read the baseline pitch. */
static int peek(EvKey *out, int cap) {
    QNode *node;
    int n=0;
    pthread_mutex_lock(&tracks_lock);
    for (node=qhead;node && n<cap;node=node->next) {
        out[n].time=node->ev.time;
        out[n].freq=node->ev.freq;
        n++;
    }
    pthread_mutex_unlock(&tracks_lock);
    qsort(out,(size_t)n,sizeof(*out),evkey_cmp);
    return n;
}
static void check_same(const EvKey *a, int na, const EvKey *b, int nb,
    const char *what) {
    int i;
    fprintf(stderr,"run A (%d):",na);
    for (i=0;i<na && i<16;i++) fprintf(stderr," (%.17g,%.17g)",a[i].time,a[i].freq);
    fprintf(stderr,"\nrun B (%d):",nb);
    for (i=0;i<nb && i<16;i++) fprintf(stderr," (%.17g,%.17g)",b[i].time,b[i].freq);
    fprintf(stderr,"\n");
    assert(na==nb);
    /* Onset times may differ by 1 ulp of float association: the staged
       path anchors the new program as anchor + (pending - anchor) * s
       while an immediate load anchors it as js_phase + .1. Same shared
       instant, inaudible difference (a sample is ~2e-5 s). */
    for (i=0;i<na;i++) {
        assert(fabs(a[i].time-b[i].time)<=1e-9);
        assert(a[i].freq==b[i].freq);
    }
    (void)what;
}
int main(void) {
    EvKey first[4096], second[4096];
    int n1, n2, i;
    JsProgram *staged=NULL;
    cJSON *meta=NULL;
    audio_set_bpm(120.0);
    audio_time=100.0;
    assert(track_count==0 && compile_slot(PROG_B,&staged,&meta));
    assert(track_stage_program(staged,meta,0.25,1));
    scheduler_transport_set(1);
    run_ticks(100.0,2);
    assert(!tracks[0].javascript && tracks[0].pending==staged);
    assert(!qhead);
    run_ticks(100.2,5);
    assert(tracks[0].javascript==staged && !tracks[0].pending);
    n1=drain(first,4096);
    assert(n1>0);
    for (i=0;i<n1;i++) {
        assert(first[i].time>=100.6-1e-9);
        assert(fabs(first[i].freq-329.63)<1.0);
    }
    /* Late path matches an immediate load event for event. */
    reset(PROG_A);
    run_ticks(100.0,1);
    assert(compile_slot(PROG_B,&staged,&meta));
    pthread_mutex_lock(&tracks_lock);
    assert(tracks[0].js_cursor>0);
    pthread_mutex_unlock(&tracks_lock);
    /* Stage at the current cycle: behind the query cursor on next run. */
    pthread_mutex_lock(&tracks_lock);
    {
        double at=tracks[0].js_cursor;
        pthread_mutex_unlock(&tracks_lock);
        assert(track_stage_program(staged,meta,at,7));
    }
    run_ticks(100.1,4);
    n1=drain(first,4096);
    assert(n1>0);
    /* Same run through an immediate load instead of a stage. */
    reset(PROG_A);
    run_ticks(100.0,1);
    assert(track_load_from_code(PROG_B));
    run_ticks(100.1,4);
    n2=drain(second,4096);
    check_same(first,n1,second,n2,"late path");
    /* Split path: A before the staged cycle, B at and after it; an
       accepted A note that spans the split survives activation. */
    reset(PROG_A);
    run_ticks(100.0,1);
    {
        EvKey base[4096];
        double afreq;
        int nb;
        nb=peek(base,4096);
        assert(nb>0);
        afreq=base[0].freq;
        for (i=1;i<nb;i++) assert(base[i].freq==afreq);
        assert(compile_slot(PROG_B,&staged,&meta));
        assert(track_stage_program(staged,meta,0.21,8));
        run_ticks(100.1,4);
        n1=drain(first,4096);
        {
            double amax=-1, bmin=1e300;
            int bcount=0;
            for (i=0;i<n1;i++) {
                if (first[i].freq==afreq) {
                    if (first[i].time>amax) amax=first[i].time;
                } else {
                    bcount++;
                    if (first[i].time<bmin) bmin=first[i].time;
                }
            }
            /* B plays only at/after the split; the earliest accepted A
               note survives activation. */
            assert(bcount>0);
            assert(amax<bmin);
            assert(first[0].freq==afreq);
        }
    }
    /* A superseding stage wins; clearing drops the stage silently. */
    reset(PROG_A);
    assert(compile_slot(PROG_B,&staged,&meta));
    assert(track_stage_program(staged,meta,5.0,9));
    assert(compile_slot(PROG_A,&staged,&meta));
    assert(track_stage_program(staged,meta,6.0,10));
    pthread_mutex_lock(&tracks_lock);
    assert(tracks[0].pending!=NULL && tracks[0].pending_cycle==6.0 &&
        tracks[0].pending_seq==10);
    pthread_mutex_unlock(&tracks_lock);
    track_clear_pending();
    run_gen(100.0);
    n1=drain(first,4096);
    assert(n1>0);
    for (i=0;i<n1;i++) assert(fabs(first[i].freq-261.63)<1.0);
    /* A huge phase gap is a clock discontinuity, not a backlog: the cursor
       jumps to now instead of replaying (and teleporting) every window. */
    reset(PROG_A);
    run_ticks(100.0,1);
    pthread_mutex_lock(&tracks_lock);
    tracks[0].js_phase=-1.0e6;
    tracks[0].js_tick=0.0;
    pthread_mutex_unlock(&tracks_lock);
    run_gen(100.0);
    pthread_mutex_lock(&tracks_lock);
    assert(tracks[0].js_phase>=100.0 && tracks[0].js_phase<=100.2+1e-9);
    assert(tracks[0].js_cursor>-10.0 && tracks[0].js_cursor<1000.0);
    pthread_mutex_unlock(&tracks_lock);
    /* Room sliders change the query-time bank at the signed cycle, not at
       the next window, and never re-evaluate the pattern. */
    reset(PROG_SLIDER);
    {
        JsProgram *active=NULL;
        int slot=-1, site=-1, have;
        double v=0;
        unsigned rev;
        pthread_mutex_lock(&tracks_lock);
        active=tracks[0].javascript;
        have=javascript_slider_site(active,0,&slot,&site);
        pthread_mutex_unlock(&tracks_lock);
        assert(have && slot==0 && site>=0);
        assert(slider_info(0,&v,NULL,NULL,NULL) && v==.5);
        rev=slider_revision();
        assert(scheduler_slider_queue(slot,site,.9,0.5));
        run_gen(100.0);
        run_gen(100.3);
        assert(slider_info(0,&v,NULL,NULL,NULL) && v==.5);
        run_gen(101.0);
        assert(slider_info(0,&v,NULL,NULL,NULL) && v==.9);
        assert(slider_revision()!=rev);
        pthread_mutex_lock(&tracks_lock);
        assert(tracks[0].javascript==active);
        pthread_mutex_unlock(&tracks_lock);
    }
    reset("$: note(\"c4*256\").s('sine').gain(slider(.5,0,1,.1))");
    {
        JsProgram *program=tracks[0].javascript;
        int slot, site;
        double seconds=2, anchor_cycle=0, anchor_time=100.11, origin=100.11;
        int event_tempo=0, before=0, middle=0, after=0;
        unsigned room_generation=slider_event_generation();
        assert(javascript_slider_site(program,0,&slot,&site));
        assert(!scheduler_slider_queue(slot,site,.8,-1));
        assert(scheduler_slider_queue(slot,site,.8,3.0/256));
        assert(scheduler_slider_queue(slot,site,.7,1.0/256));
        assert(scheduler_slider_queue(slot,site,.6,0));
        assert(query_segment_sliders(program,0,6.0/256,HUGE_VAL,100,100,1,
            tracks[0].compile_generation,room_generation,1,&seconds,
            &anchor_cycle,&anchor_time,&origin,&event_tempo)==6.0/256);
        for (QNode *node=qhead;node;node=node->next) {
            double time=node->ev.time;
            double gain=node->ev.gain;
            if (time<anchor_time+2.0/256-1e-9) {
                assert(fabs(gain-.6)<1e-12);
                before++;
            } else if (time<anchor_time+6.0/256-1e-9) {
                assert(fabs(gain-.7)<1e-12);
                middle++;
            } else {
                assert(fabs(gain-.8)<1e-12);
                after++;
            }
        }
        assert(before==1 && middle==2 && after==3);
        assert(!scheduler_slider_pending(slot,site,NULL,NULL));
        assert(scheduler_slider_queue(slot,site,.2,.03));
        scheduler_slider_clear();
        assert(scheduler_slider_queue(slot,site,.4,.03));
        assert(slider_event_boundary(program,.03,HUGE_VAL,room_generation)==HUGE_VAL);
        assert(scheduler_slider_pending(slot,site,NULL,NULL));
        scheduler_slider_clear();
        assert(!scheduler_slider_pending(slot,site,NULL,NULL));
    }
    reset(PROG_A);
    {
        int slot, site;
        double value;
        assert(compile_slot(PROG_SLIDER,&staged,&meta));
        assert(javascript_slider_site(staged,0,&slot,&site));
        assert(track_stage_program(staged,meta,1.0/64,11));
        assert(scheduler_slider_queue(slot,site,.8,1.0/64));
        run_gen(100);
        assert(tracks[0].javascript==staged);
        assert(slider_info(0,&value,NULL,NULL,NULL) && value==.8);
        assert(scheduler_slider_queue(slot,site,.7,1.0/64));
        run_gen(100.1);
        assert(tracks[0].javascript==staged);
        assert(slider_info(0,&value,NULL,NULL,NULL) && fabs(value-.7)<1e-12);
    }
#ifdef HAVE_COLLAB
    /* 128 frames reported with the rate inverted is 6,144,000 seconds.
       The room tick stays put, and the next pass does not re-acquire. */
    reset(PROG_A);
    run_ticks(100.0,1);
    test_audio_shift=128.0*48000.0;
    reanchor_test=1;
    run_gen(100.0);
    pthread_mutex_lock(&tracks_lock);
    assert(fabs(tracks[0].js_cursor-10.25)<1.0);
    assert(fabs(tracks[0].js_origin+tracks[0].js_cursor*tracks[0].js_seconds-
        tracks[0].js_phase)<1.0);
    pthread_mutex_unlock(&tracks_lock);
    n1=drain(first,4096);
    for (i=0;i<n1;i++) assert(first[i].time>90.0 && first[i].time<102.0);
    {
        unsigned long long once=0, twice=0;
        scheduler_collab_reanchor_stats(&once,NULL);
        run_gen(100.2);
        scheduler_collab_reanchor_stats(&twice,NULL);
        assert(twice==once);
    }
    pthread_mutex_lock(&tracks_lock);
    assert(fabs(tracks[0].js_cursor-10.25)<2.0);
    pthread_mutex_unlock(&tracks_lock);
    n1=drain(first,4096);
    for (i=0;i<n1;i++) assert(first[i].time>90.0 && first[i].time<103.0);
    reanchor_test=0;
    test_audio_shift=0.0;
#endif
#ifdef HAVE_COLLAB
    reset(PROG_A);
    tracks[0].collab_clock=1;
    tracks[0].js_cursor=200;
    reanchor_test=stop_during_tick=1;
    run_gen(100.0);
    assert(!audio_is_playing() && tracks[0].js_cursor==0 &&
        tracks[0].js_anchor_cycle==0 && tracks[0].js_tick==HUGE_VAL &&
        tracks[0].js_phase==0 && tracks[0].next_cycle==0);
#endif
    puts("scheduler collab ok");
    return 0;
}
