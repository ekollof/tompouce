#define _GNU_SOURCE
#include "audio.h"
#include "audio_output.h"
#include <portaudio.h>
#include <math.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#include "js_number.h"
#include "wavetable.h"
#include "sampler.h"
#include "midi.h"
#include "convolution.h"
#include "stretch.h"
#include "vocoder.h"
#include "scheduler.h"
#include "prep_pool.h"
#include "prep_profile.h"
#include "convolution_mix.h"
#include "render_block.h"
#include "soa_voice.h"
#include "delay_simd.h"
#include "live_lv2.h"
#include "carla_host.h"
#include "collab.h"
#ifdef TOMPOUCE_RENDER_PROFILE
static _Atomic unsigned long long section_voice, section_fx, section_master;
static unsigned long long audio_cycles(void) {
    unsigned int low, high;
    __asm__ __volatile__("rdtsc" : "=a"(low), "=d"(high));
    return ((unsigned long long)high << 32) | low;
}
static _Atomic unsigned long long source_cycles, route_cycles, source_calls, route_calls;
void audio_hot_profile_stats(unsigned long long *source, unsigned long long *route,
    unsigned long long *scalls, unsigned long long *rcalls) {
    if (source) *source=atomic_load(&source_cycles);
    if (route) *route=atomic_load(&route_cycles);
    if (scalls) *scalls=atomic_load(&source_calls);
    if (rcalls) *rcalls=atomic_load(&route_calls);
}
void audio_section_profile_stats(unsigned long long *voice,
    unsigned long long *fx, unsigned long long *master) {
    if (voice) *voice=atomic_load(&section_voice);
    if (fx) *fx=atomic_load(&section_fx);
    if (master) *master=atomic_load(&section_master);
}
#endif
#ifdef __linux__
#include <alsa/asoundlib.h>
/* ALSA probing spams stderr, which shares the terminal with the Notcurses
   UI and corrupts arbitrary screen rows. Silence it; we log our own. */
static void alsa_silent(const char *file, int line, const char *func,
                         int err, const char *fmt, ...) {
    (void)file; (void)line; (void)func; (void)err; (void)fmt;
}
#endif

static _Atomic double bpm = 120.0;
static _Atomic double effect_bpm = 120.0;
static atomic_int playing;
static atomic_int reference_mode;
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"output gain requires lock-free integer atomics");
static atomic_uint output_gain_units=1000000;
static _Atomic unsigned peak_units;
static atomic_int render_rt_priority=-1;
void audio_peak_reset(void) { atomic_store(&peak_units,0); }
double audio_peak_level(void) { return atomic_load(&peak_units)/1000000.0; }
int audio_render_realtime(void) { return atomic_load(&render_rt_priority); }
int audio_set_output_gain(double value) {
    if (!isfinite(value) || value<0 || value>1) return 0;
    atomic_store_explicit(&output_gain_units,(unsigned)lround(value*1000000),memory_order_relaxed);
    return 1;
}
double audio_get_output_gain(void) {
    return atomic_load_explicit(&output_gain_units,memory_order_relaxed)/1000000.0;
}
/* Wavetable phase randomization. Reference renders and the compare harness
   use the same LCG seed; the live engine reseeds from time/pid in audio_init. */
static uint32_t wt_random_state = 0xc0ffeeu;
static double wt_random_next(void) {
    wt_random_state = wt_random_state * 1664525u + 1013904223u;
    return wt_random_state / 4294967296.0;
}
void audio_set_reference_mode(int mode) {
    if (mode) wt_random_state = 0xc0ffeeu;
    atomic_store(&reference_mode,mode);
}
void audio_live_randomize(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) { now.tv_sec = 0; now.tv_nsec = 0; }
    uint32_t seed = (uint32_t)now.tv_sec * 1000000u ^ (uint32_t)now.tv_nsec ^ (uint32_t)getpid();
    wt_random_state = seed ? seed : 1u;
}
int audio_reference_mode(void) { return atomic_load(&reference_mode); }
static unsigned long audio_block_frames = 256;

void audio_set_block(unsigned long n) {
    if (n < 64) n = 64;
    if (n > 4096) n = 4096;
    audio_block_frames = n;
}

/* master fx params (engine reads them in the callback; see Batch: fx chain) */
static double fx_drive = 0.0;
static double fx_cutoff = 1.0;
static double fx_delay = 0.0;
static double fx_verb = 0.0;
/* Per-orbit delay. <0 keeps Strudel's defaults: 3/16 of a cycle, feedback 0.5.
   Ducking drops that orbit on a trigger and releases over duck_atk seconds. */
/* Per-sample work must never allocate, so the orbit tables are sized on the
   publishing path the first time an orbit needs them and then reused. The
   gate inside each processing function therefore only checks for the buffer,
   never grows it. */
static float *dbuf[N_ORBITS];
static float *feedback_quantum[N_ORBITS];
static float *comb[N_ORBITS];
static float *allpass[N_ORBITS];
static int ensure_orbit_delay(int orbit);
static int ensure_orbit_reverb(int orbit);

#define ORBIT_DELAY 88200
static double orbit_dt[N_ORBITS];static double orbit_fb[N_ORBITS];
/* Shared orbit DJF (two-pole DJ filter) state and value. Installed on the
   first hap carrying djf and persisting like the deployed node between
   the orbit summing node and its output. The worklet reads its value
   input's first sample per block, so the LFO contribution latches at
   block starts. */
static double djf_s0[N_ORBITS][2], djf_s1[N_ORBITS][2];
static double orbit_djf[N_ORBITS];
static int orbit_djf_on[N_ORBITS];
static double orbit_djf_lfo[N_ORBITS];
static double orbit_djf_latched[N_ORBITS];
/* Per-sample generic-LFO sums for the shared orbit delay line. The deployed
   LFO nodes connect to one AudioParam per orbit, so every voice's output
   adds onto the same delayTime/feedback value. Zeroed each sample before
   voices step, consumed by orbit_delay after. */
static double orbit_lfo_dt[N_ORBITS];static double orbit_lfo_fb[N_ORBITS];
static double duck_depth[N_ORBITS];
static double duck_atk[N_ORBITS];
static double duck_t[N_ORBITS];
static double audio_time = 0.0;
static struct {
    int enabled, hold;
    double initial, target, begin, minimum, end;
} web_duck[N_ORBITS];
/* Accepted timer callbacks outlive source voices and program replacements.
   The capacity bound matches the event queue, but the table grows on demand
   under voice_lock from the publishing path, so an idle engine does not
   reserve 8,192 slots up front. All access is under voice_lock. */
typedef struct {
    double time, source_time;
    unsigned long long serial;
    unsigned mask;
    DuckControl controls[N_ORBITS];
} PendingDuck;
#define MAX_PENDING_DUCKS 8192
static PendingDuck *pending_ducks;
static int pending_duck_count, pending_duck_capacity;
static unsigned long long pending_duck_serial;
typedef struct {
    double time, delay, feedback;
    unsigned long long serial;
    int orbit;
    unsigned fields;
} PendingDelay;
#define MAX_PENDING_DELAYS 8192
static PendingDelay pending_delays[MAX_PENDING_DELAYS];
static int pending_delay_count;
static unsigned long long pending_delay_serial;
static int web_delay_created[N_ORBITS];
static int orbits_ready;
static ConvState convolvers[N_ORBITS];
static _Atomic(const ConvKernel *) requested_ir[N_ORBITS];
static _Atomic unsigned long long ir_revision[N_ORBITS];
static unsigned long long rendered_ir_revision[N_ORBITS];
typedef struct RoomState {
    ConvState state;
    unsigned long long revision;
    struct RoomState *next;
} RoomState;
static _Atomic(RoomState *) pending_room_state[N_ORBITS];
/* Serialized publishers consume this SPSC retirement ring; only the callback
   produces. Detaching pending work before draining bounds outstanding returns
   to one in-flight swap plus the newly published swap (two entries). */
static struct {
    RoomState *slots[2];
    _Atomic unsigned read, write;
} retired_rooms[N_ORBITS];
static const int room_fields[]={DSP_SIZE,DSP_ROOMFADE,DSP_ROOMLP,DSP_ROOMDIM};
static double room_parameters[N_ORBITS][6];
static int room_samples[N_ORBITS];
static unsigned room_defined[N_ORBITS];
static int room_created[N_ORBITS];
static double room_stereo_until[N_ORBITS];
static pthread_mutex_t voice_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned prepared_rooms;
enum { ROOM_REQUESTS=32 };
typedef struct {
    PrepJob job;
    int orbit;
    unsigned generation;
    double parameters[4];
} RoomJob;
static unsigned room_count;
static int room_worker_started,room_worker_busy,room_worker_stop;
static pthread_mutex_t room_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t room_wake=PTHREAD_COND_INITIALIZER;
static unsigned room_failures;
enum { ROOM_ERRORS=16 };
typedef struct { int orbit,previous; double parameters[4]; const char *reason; } RoomError;
static RoomError room_errors[ROOM_ERRORS];
static unsigned room_error_count;
/* Called with voice_lock held; reporting stays outside callback/shared locks. */
static void record_room_failure(int orbit,const double *parameters,const char *reason) {
    if (room_failures<UINT_MAX) room_failures++;
    if (room_error_count>=ROOM_ERRORS) return;
    RoomError *error=&room_errors[room_error_count++];
    error->orbit=orbit; error->previous=atomic_load(&requested_ir[orbit])!=NULL;
    error->reason=reason?reason:"IR generation failed";
    memcpy(error->parameters,parameters,sizeof(error->parameters));
}
static _Atomic unsigned created_orbits;

unsigned audio_register_orbit(int orbit) {
    if (orbit<0 || orbit>=N_ORBITS) return atomic_load(&created_orbits);
    unsigned bit=1u<<orbit;
    return atomic_fetch_or(&created_orbits,bit)|bit;
}

static void free_room_state(RoomState *room) {
    if (!room) return;
    convolution_state_free(&room->state);
    free(room);
}

static void free_room_states(RoomState *room) {
    while (room) {
        RoomState *next=room->next;
        free_room_state(room); room=next;
    }
}

/* Preparation only: never inspect or resize the callback's active state. */
static RoomState *prepare_room_state(const ConvKernel *kernel) {
    RoomState *room=calloc(1,sizeof(*room));
    if (!room) return NULL;
    if (!convolution_state_reserve(&room->state,kernel->parts)) {
        free(room); return NULL;
    }
    convolution_set(&room->state,kernel);
    return room;
}

/* Writers hold voice_lock. Return owned garbage for freeing after unlocking;
   neither rendering nor the callback-shared lock performs history cleanup. */
static RoomState *publish_room(int orbit, RoomState *room, int rebuild) {
    const ConvKernel *kernel=room->state.kernel;
    if (!rebuild && atomic_load(&requested_ir[orbit])==kernel) {
        return room;
    }
    RoomState *garbage=atomic_exchange(&pending_room_state[orbit],NULL);
    unsigned read=atomic_load(&retired_rooms[orbit].read);
    unsigned write=atomic_load(&retired_rooms[orbit].write);
    while (read!=write) {
        RoomState *retired=retired_rooms[orbit].slots[read%2];
        retired->next=garbage; garbage=retired;
        atomic_store(&retired_rooms[orbit].read,++read);
    }
    atomic_fetch_add(&ir_revision[orbit],1);
    atomic_store(&requested_ir[orbit],kernel);
    room->revision=atomic_fetch_add(&ir_revision[orbit],1)+1;
    atomic_store(&pending_room_state[orbit],room);
    return garbage;
}

static void room_job_run(PrepJob *base) {
    RoomJob *job=(RoomJob *)base;
    pthread_mutex_lock(&room_lock);
    if (room_count) room_count--;
    room_worker_busy=1;
    pthread_cond_broadcast(&room_wake);
    pthread_mutex_unlock(&room_lock);
    const double *p=job->parameters;
    const char *error=NULL;
    const ConvKernel *kernel=convolution_prepare_reverb_ex(p[0],p[1],p[2],p[3],&error);
    RoomState *room=kernel?prepare_room_state(kernel):NULL;
    RoomState *garbage=NULL;
    if (kernel && !room) { kernel=NULL; error="room convolution memory limit"; }
    unsigned generation=event_queue_generation_guard_begin();
    int current=!job->generation || job->generation==generation;
    pthread_mutex_lock(&voice_lock);
    if (kernel && current) { garbage=publish_room(job->orbit,room,1); room=NULL; }
    else if (!kernel && current) record_room_failure(job->orbit,p,error);
    pthread_mutex_unlock(&voice_lock);
    event_queue_generation_guard_end();
    free_room_states(garbage);
    free_room_state(room);
    pthread_mutex_lock(&room_lock);
    room_worker_busy=0;
    pthread_cond_broadcast(&room_wake);
    pthread_mutex_unlock(&room_lock);
}

static void room_job_destroy(PrepJob *base) {
    free(base);
}

/* Start the shared pool on demand. The serial lane keeps generated rooms in
   request order without extending a callback-shared voice_lock window. */
static int start_room_worker(void) {
    if (!prep_pool_start(0,0)) return 0;
    pthread_mutex_lock(&room_lock);
    room_worker_stop=0;
    room_worker_started=1;
    pthread_mutex_unlock(&room_lock);
    return 1;
}

/* Producer only, with voice_lock held. The pool never holds room_lock while
   acquiring voice_lock. Requests own scalar parameters and process-lived IRs. */
static const char *request_room(const AudioEvent *event) {
    pthread_mutex_lock(&room_lock);
    if (!room_worker_started || room_count>=ROOM_REQUESTS || room_worker_stop) {
        const char *reason=room_count>=ROOM_REQUESTS?"IR request queue full (32 pending)":"room worker stopped";
        pthread_mutex_unlock(&room_lock); return reason;
    }
    RoomJob *job=calloc(1,sizeof(*job));
    if (!job) { pthread_mutex_unlock(&room_lock); return "IR job allocation failed"; }
    prep_job_init(&job->job,room_job_run,room_job_destroy);
    job->orbit=event->orbit;
    job->generation=event->generation;
    for (int i=0;i<4;i++) job->parameters[i]=event->dsp.p[room_fields[i]];
    room_count++;
    pthread_mutex_unlock(&room_lock);
    if (!prep_pool_submit_serial(&job->job)) {
        pthread_mutex_lock(&room_lock);
        if (room_count) room_count--;
        pthread_cond_broadcast(&room_wake);
        pthread_mutex_unlock(&room_lock);
        prep_job_release(&job->job);
        return "preparation pool stopped or serial queue full";
    }
    prep_job_release(&job->job);
    return NULL;
}

/* Offline tools only. Live scheduling and rendering never wait for IR work. */
void audio_wait_room_preparation(void) {
    pthread_mutex_lock(&room_lock);
    while (room_count || room_worker_busy) pthread_cond_wait(&room_wake,&room_lock);
    pthread_mutex_unlock(&room_lock);
}

static void stop_room_worker(void) {
    pthread_mutex_lock(&room_lock);
    room_worker_stop=1;
    pthread_mutex_unlock(&room_lock);
    audio_wait_room_preparation();
    pthread_mutex_lock(&room_lock);
    room_worker_started=0; room_worker_stop=0;
    room_count=0; room_worker_busy=0;
    pthread_mutex_unlock(&room_lock);
}

static void orbits_ensure(void) {
    if (orbits_ready) return;
    for (int i = 0; i < N_ORBITS; i++) {
        orbit_dt[i] = -1.0;
        orbit_fb[i] = -1.0;
    }
    orbits_ready = 1;
}

static double orbit_duck_gain_at(int orbit, double time) {
    if (orbit < 0 || orbit >= N_ORBITS) return 1;
    if (web_duck[orbit].enabled) {
        double begin=web_duck[orbit].begin,minimum=web_duck[orbit].minimum,end=web_duck[orbit].end;
        double initial=web_duck[orbit].initial,target=web_duck[orbit].target;
        if (time<begin) return initial;
        if (time<minimum && minimum>begin)
            return initial*pow(target/initial,(time-begin)/(minimum-begin));
        if (web_duck[orbit].hold) return target;
        if (time<end && end>minimum)
            return target*pow(1/target,(time-minimum)/(end-minimum));
        return 1;
    }
    if (duck_depth[orbit] <= 0 || duck_atk[orbit] <= 0 || duck_t[orbit] >= duck_atk[orbit])
        return 1;
    return 1 - duck_depth[orbit] * (1 - duck_t[orbit] / duck_atk[orbit]);
}

static double orbit_duck_gain(int orbit) { return orbit_duck_gain_at(orbit,audio_time); }

void audio_fx_set(const char *name, double v) {
    if (!name || !isfinite(v)) return;
    if (v < 0) v = 0;
    if (v > 1) v = 1;
    if (strcmp(name, "drive") == 0) fx_drive = v;
    else if (strcmp(name, "cutoff") == 0) fx_cutoff = v;
    else if (strcmp(name, "delay") == 0) fx_delay = v;
    else if (strcmp(name, "verb") == 0) fx_verb = v;
}
static double silent_clock_origin;
static int silent_clock;
/* Current sources and bounded retiring graphs have separate physical slots.
   Moving a Voice transfers its prepared references; the callback never frees. */
enum { VOICE_SLOTS = MAX_VOICES*2 };
static Voice voices[VOICE_SLOTS];
/* Live phase-vocoder pool for plain osc + stretch voices. Slots are
   claimed at trigger under voice_lock and reclaimed lazily the same way;
   the callback only reads and writes, never allocates or frees. */
enum { LIVE_VOCODERS = 32 };
static LiveVocoder live_pool[LIVE_VOCODERS];
static int live_owner[LIVE_VOCODERS]; /* owning voice slot +1, 0 free */
static void live_vocoder_catchup(Voice *V);
static unsigned long long live_serial[LIVE_VOCODERS];

/* Plain osc + stretch voices render through a per-voice streaming
   phase vocoder (the deployed chain runs the raw oscillator into the
   vocoder before the gain envelope). Qualifying voices hold no source
   modulation the chunked refill cannot reproduce exactly: no FM, no
   pitch envelope, no frequency/cents LFOs, raw oscillator only. */
static int live_vocoder_eligible(const AudioEvent *ev, const Voice *v) {
    int reason = 0;
    if (ev->stretch <= 0 || ev->is_drum || ev->smp >= 0 || ev->wt_frames > 0) reason = 1;
    else if (v->inst != INST_SINE && v->inst != INST_SAW &&
        v->inst != INST_SQUARE && v->inst != INST_TRI) reason = 2;
    else if (v->dsp.fm_active || v->dsp.pitch_active) reason = 4;
    else if (ev->lpf != 0) reason = 5;
    else if (ev->dsp.noise_mix != 0 || ev->dsp.source_noise) reason = 6;
    else for (int i = 0; i < LFO_SLOTS; i++) {
        int t = ev->lfo[i].tgt;
        if (t >= GEN_TGT_BASE && t < GEN_TGT_BASE + NGEN) {
            int gi = t - GEN_TGT_BASE;
            if ((gi >= GEN_FMI1 && gi <= GEN_FMI8) ||
                (gi >= GEN_FMH1 && gi <= GEN_FMH8)) { reason = 8; break; }
        }
    }
    return reason == 0;
}

/* Live stretched-sample voices need a modulated factor (static stretch
   keeps the baked buffer) and no source modulation the block refill
   cannot reproduce exactly: no FM or vibrato LFOs (frequency/cents
   slots step in the refill). The baked preparation already folds static
   pitch envelopes and vibrato into its input timeline, which the refill
   replicates per sample. */
static int live_sample_eligible(const AudioEvent *ev, const Voice *v) {
    if (!ev->stretch_buffer) return 0;
    int modulated = 0;
    for (int i = 0; i < LFO_SLOTS; i++) {
        int t = ev->lfo[i].tgt;
        if (!(ev->lfo[i].hz > 0.0)) continue;
        if (t == GEN_TGT_BASE+GEN_STRETCH || t == 5 || t == 7) { modulated = 1; break; }
    }
    if (!modulated) return 0;
    if (ev->wt_frames > 0) return 0;
    if (v->dsp.fm_active) return 0;
    if (ev->dsp.noise_mix != 0 || ev->dsp.source_noise) return 0;
    for (int i = 0; i < LFO_SLOTS; i++) {
        int t = ev->lfo[i].tgt;
        if (t >= GEN_TGT_BASE && t < GEN_TGT_BASE + NGEN) {
            int gi = t - GEN_TGT_BASE;
            if (gi == GEN_VIB || gi == GEN_VIBMOD) return 0;
            if ((gi >= GEN_FMI1 && gi <= GEN_FMI8) ||
                (gi >= GEN_FMH1 && gi <= GEN_FMH8)) return 0;
        }
    }
    return 1;
}

static int live_vocoder_try_claim(int slot) {
    for (int i = 0; i < LIVE_VOCODERS; i++) {
        int owner = live_owner[i]-1;
        if (live_owner[i] != 0 && owner >= 0 && owner < VOICE_SLOTS &&
            voices[owner].active && voices[owner].onset_serial == live_serial[i] &&
            voices[owner].live_voc == i+1) continue;
        live_owner[i] = slot+1;
        live_serial[i] = 0; /* recorded once the voice owns a serial */
        return i+1;
    }
    return 0;
}
/* Sorted active-slot list. Scanning this instead of the whole 256-slot pool
   keeps the per-frame renderer proportional to sounding voices while
   preserving slot order and therefore mixing order. */
static int active_slots[VOICE_SLOTS];
static unsigned char active_listed[VOICE_SLOTS];
static unsigned active_count;

static void active_voice_reset(void) {
    active_count=0;
    memset(active_listed,0,sizeof(active_listed));
}
static void active_voice_add(int slot) {
    if (slot<0 || slot>=VOICE_SLOTS || active_listed[slot]) return;
    unsigned pos=active_count;
    while (pos>0 && active_slots[pos-1]>slot) {
        active_slots[pos]=active_slots[pos-1];
        pos--;
    }
    active_slots[pos]=slot;
    active_listed[slot]=1;
    active_count++;
}
static void active_voice_compact(void) {
    unsigned write=0;
    for (unsigned i=0;i<active_count;i++) {
        int slot=active_slots[i];
        if (voices[slot].active) active_slots[write++]=slot;
        else active_listed[slot]=0;
    }
    active_count=write;
}
/* Four-frame routing staging. Only used while voice_lock is held and the
   block contains no pending onsets, scope voices or named targets. */
static int block_staging, block_lock_held;
static unsigned block_frame;
static double block_input_l[VOICE_SLOTS][RENDER_BLOCK_FRAMES];
static double block_input_r[VOICE_SLOTS][RENDER_BLOCK_FRAMES];
static unsigned char block_staged[VOICE_SLOTS][RENDER_BLOCK_FRAMES];
static double frame_scope[RENDER_BLOCK_FRAMES][N_PATTERN_SCOPES];
static SoaVoiceBank soa_bank;
static Voice *soa_bank_owner[SOA_VOICE_LANES];
static double soa_out_l[SOA_VOICE_FRAMES*SOA_VOICE_LANES];
static double soa_out_r[SOA_VOICE_FRAMES*SOA_VOICE_LANES];
static void soa_bank_reset(void);
static void soa_bank_release(Voice *v);

static int soa_kind_for(const Voice *v) {
    if (v->smpbuf)
        return v->smp_channels>=1 && v->smp_channels<=2 ? SOA_KIND_SAMPLE : -1;
    switch (v->inst) {
        case INST_SINE: return SOA_KIND_SINE;
        case INST_SAW: return SOA_KIND_SAW;
        case INST_SQUARE: return SOA_KIND_SQUARE;
        case INST_TRI: return SOA_KIND_TRI;
        case INST_SUPERSAW: return SOA_KIND_SUPERSAW;
        default: return -1;
    }
}

static int soa_bank_eligible(const Voice *v) {
    if (!v->active || v->retiring || v->stretch_buffer ||
        v->fx_stage_count>0) return 0;
    /* Live-vocoder voices chunk their source through a 128-sample
       transform the batch lanes cannot stage. */
    if (v->live_voc > 0) return 0;
    /* Generic voice LFOs and envelopes render per sample in the scalar
       path; the batch lanes have no slot support. Filter LFOs are excluded
       separately via lfo_sample_rate below. */
    for (int i = 0; i < LFO_SLOTS; i++)
        if (v->vlfo[i].tgt != 0) return 0;
    if (v->wt_sample_frames>0) return 0;
    if (native_synth_effect(v->native_program)) return 0;
    if (!v->dsp.control.enabled) return 0;
    if (v->dsp.control.lfo_sample_rate) return 0;
    int filter_type=-1;
    if (v->dsp.effects_active) {
        filter_type=dsp_single_filter(&v->dsp);
        if (filter_type<0) return 0;
    } else if (v->dsp.control.noise_mix>0 || v->dsp.control.source_noise) {
        return 0;
    }
    if (v->out_target || v->graph_end>v->graph_fade_start) return 0;
    if (v->dsp.pitch_active || v->dsp.fm_active) return 0;
    if (v->lpf_hz>0) return 0;
    int kind=soa_kind_for(v);
    if (kind<0) return 0;
    if (kind==SOA_KIND_SUPERSAW) {
        if (v->dsp.effects_active) {
            if (dsp_single_filter(&v->dsp_right)!=filter_type) return 0;
        } else if (v->dsp_right.effects_active) {
            return 0;
        }
    } else if (kind==SOA_KIND_SAMPLE) {
        if (v->cut_pending || v->smpstep<0) return 0;
        if (v->dsp.control.p[DSP_LOOP]>0) return 0;
        if (v->smppos<0 || v->smplen<=0) return 0;
        if (v->smp_channels==2) {
            if (v->dsp.effects_active) {
                if (dsp_single_filter(&v->dsp_right)!=filter_type) return 0;
            } else if (v->dsp_right.effects_active) {
                return 0;
            }
        }
    }
    return 1;
}

/* Persistent two-lane filter for scalar stereo voices that the SoA bank did
   not admit. It avoids rebuilding coefficients/state for every sample. */
static int prepare_stereo_filter(Voice *v) {
    if (!v) return 0;
    v->stereo_filter_type=-1;
    if (v->stretch_buffer || v->lpf_hz>0) return 0;
    if (!(v->smp_channels==2 || v->inst==INST_SUPERSAW)) return 0;
    int type=dsp_single_filter(&v->dsp);
    if (type<0 || dsp_single_filter(&v->dsp_right)!=type) return 0;
    DspBiquad pair[2]={v->dsp.filter[type*2],v->dsp_right.filter[type*2]};
    dsp_biquad2_init(&v->stereo_filter,pair);
    v->stereo_filter_type=type;
    return 1;
}

static void soa_bank_release(Voice *v) {
    if (!v) return;
    int lane=v->soa_lane;
    if (v->soa_active && lane>=0 && lane<SOA_VOICE_LANES) {
        soa_voice_bank_remove(&soa_bank,lane);
        soa_bank_owner[lane]=NULL;
    }
    v->soa_active=0; v->soa_lane=-1; v->soa_pending=0;
}

static void soa_bank_reset(void) {
    soa_voice_bank_clear(&soa_bank);
    memset(soa_bank_owner,0,sizeof(soa_bank_owner));
    for (int i=0;i<VOICE_SLOTS;i++) {
        voices[i].soa_active=0;
        voices[i].soa_lane=-1;
        voices[i].soa_pending=0;
    }
}

static void soa_lane_from_voice(SoaVoiceLane *l, Voice *v, int kind) {
    memset(l,0,sizeof(*l));
    l->owner=v; l->onset_serial=v->onset_serial; l->kind=kind;
    l->orbit=v->orbit; l->out_target=v->out_target;
    l->route_dsp=v->route_dsp;
    l->ll=v->route_ll; l->lr=v->route_lr; l->rl=v->route_rl;
    l->rr=v->route_rr; l->left=v->route_left; l->right=v->route_right;
    l->dry=v->route_dry; l->delay=v->route_delay;
    l->room=v->route_room; l->room_size=v->route_room_size;
    l->scope_mask=v->scope_mask; l->scope_generation=v->scope_generation;
    l->amp=v->amp; l->wave_gain=v->waveform_gain>0?v->waveform_gain:1;
    l->age=v->age; l->gate=v->gate_end-v->start_time;
    l->att=v->vatt; l->dec=v->vdec; l->sus=v->vsus; l->rel=v->vrel;
    l->raw_rel=v->vrel;
    l->env_att=v->vatt>=0?v->vatt:0.005;
    l->env_dec=v->vdec>=0?v->vdec:0.1;
    l->env_sus=v->vsus>=0?v->vsus:0.6;
    l->env_rel=v->vrel>=0?v->vrel:0.15;
    if (l->env_att<0.001) l->env_att=0.001;
    if (l->env_dec<0) l->env_dec=0;
    if (l->env_sus<0) l->env_sus=0;
    if (l->env_sus>1) l->env_sus=1;
    if (l->env_rel<0.005) l->env_rel=0.005;
    l->env=v->env; l->released=v->released;
    l->note_off_time=v->note_off_time;
    l->release_time=v->release_time;
    l->release_start_level=v->release_start_level;
    l->tick=v->dsp.tick;
    l->filterless=!v->dsp.effects_active;
    if (l->filterless) {
        /* dsp_process bypasses its filter and only clamps; an identity biquad
           reproduces that exactly in the shared four-lane kernel. */
        memset(&l->biquad_l,0,sizeof(l->biquad_l));
        memset(&l->biquad_r,0,sizeof(l->biquad_r));
        l->biquad_l.b0=1; l->biquad_r.b0=1;
    } else {
        l->filter_type=dsp_single_filter(&v->dsp);
        int at=l->filter_type*2;
        l->biquad_l=v->dsp.filter[at];
        l->biquad_r=v->dsp_right.filter[at];
        const double *p=v->dsp.control.p;
        int base=l->filter_type*7;
        l->filter_cutoff=p[base]; l->filter_q=p[base+1];
        l->filter_env=p[base+2]; l->filter_anchor=p[DSP_ANCHOR];
        l->filter_a=p[base+3]; l->filter_d=p[base+4];
        l->filter_s=p[base+5]; l->filter_r=p[base+6];
    }
    if (kind==SOA_KIND_SAMPLE) {
        l->buf=v->smpbuf; l->channels=v->smp_channels; l->smplen=v->smplen;
        l->pos=v->smppos; l->step=v->smpstep;
        l->stereo_filter=l->channels==2;
    } else {
        l->freq=v->freq*(v->stretch_factor>0?v->stretch_factor:1);
        l->phase=v->phase;
        l->phase_inc=2*M_PI*l->freq/SR;
        l->pw=v->pw;
        if (kind==SOA_KIND_SUPERSAW) {
            l->dsp=&v->dsp;
            l->source_begin=v->source_begin;
            l->stretch=v->stretch_factor;
            l->stereo_filter=1;
        }
    }
}

/* Lanes start at four-frame block boundaries, so the scalar path has advanced
   the owner through the previous block and no state is copied per block. */
static void soa_bank_admit_pending(void) {
    for (unsigned ai=0;ai<active_count;ai++) {
        int i=active_slots[ai];
        Voice *v=&voices[i];
        if (!v->active || !v->soa_pending || v->soa_active) continue;
        v->soa_pending=0;
        if (!soa_bank_eligible(v)) continue;
        SoaVoiceLane lane;
        soa_lane_from_voice(&lane,v,soa_kind_for(v));
        int index=soa_voice_bank_add(&soa_bank,&lane);
        if (index<0) continue;
        soa_bank_owner[index]=v;
        v->soa_lane=index; v->soa_active=1;
    }
}

static void soa_bank_process(const double *times, unsigned count) {
    if (!count || count>SOA_VOICE_FRAMES) return;
    soa_voice_bank_process(&soa_bank,count,times,soa_out_l,soa_out_r);
    if (block_staging) {
        for (int index=0;index<SOA_VOICE_LANES;index++) {
            Voice *v=soa_bank_owner[index];
            if (!v || !v->soa_active || v->soa_lane!=index ||
                v->onset_serial!=soa_bank.lanes[index].onset_serial) continue;
            int slot=(int)(v-voices);
            if (slot<0 || slot>=VOICE_SLOTS) continue;
            unsigned rendered=soa_bank.lanes[index].rendered;
            for (unsigned j=0;j<count;j++) {
                if (!(rendered&(1u<<j))) continue;
                block_input_l[slot][j]=soa_out_l[j*SOA_VOICE_LANES+index];
                block_input_r[slot][j]=soa_out_r[j*SOA_VOICE_LANES+index];
                block_staged[slot][j]=1;
            }
        }
    }
}

/* Refresh a lane owner's scalar fields. Eviction copies the Voice, so the
   mirrored state must be current before retire_voice_locked runs. */
static void soa_bank_sync_one(Voice *v) {
    if (!v || !v->soa_active) return;
    int index=v->soa_lane;
    if (index<0 || index>=SOA_VOICE_LANES || soa_bank_owner[index]!=v) return;
    SoaVoiceLane *l=&soa_bank.lanes[index];
    if (v->onset_serial!=l->onset_serial) return;
    int group=index/4, sub=index%4;
    v->age=l->age; v->smppos=l->pos; v->phase=l->phase;
    v->env=l->env; v->released=l->released; v->dsp.tick=l->tick;
    v->release_time=l->release_time;
    v->release_start_level=l->release_start_level;
    int at=l->filter_type*2;
    v->dsp.filter[at].b0=soa_bank.filter_l[group].b0[sub];
    v->dsp.filter[at].b1=soa_bank.filter_l[group].b1[sub];
    v->dsp.filter[at].b2=soa_bank.filter_l[group].b2[sub];
    v->dsp.filter[at].a1=soa_bank.filter_l[group].a1[sub];
    v->dsp.filter[at].a2=soa_bank.filter_l[group].a2[sub];
    v->dsp.filter[at].z1=soa_bank.filter_l[group].z1[sub];
    v->dsp.filter[at].z2=soa_bank.filter_l[group].z2[sub];
    if (l->stereo_filter) {
        v->dsp_right.filter[at].b0=soa_bank.filter_r[group].b0[sub];
        v->dsp_right.filter[at].b1=soa_bank.filter_r[group].b1[sub];
        v->dsp_right.filter[at].b2=soa_bank.filter_r[group].b2[sub];
        v->dsp_right.filter[at].a1=soa_bank.filter_r[group].a1[sub];
        v->dsp_right.filter[at].a2=soa_bank.filter_r[group].a2[sub];
        v->dsp_right.filter[at].z1=soa_bank.filter_r[group].z1[sub];
        v->dsp_right.filter[at].z2=soa_bank.filter_r[group].z2[sub];
    }
    if (v->stereo_filter_type>=0) {
        DspBiquad pair[2]={v->dsp.filter[at],v->dsp_right.filter[at]};
        dsp_biquad2_init(&v->stereo_filter,pair);
    }
}

static void soa_bank_sync_back(void) {
    for (int index=0;index<SOA_VOICE_LANES;index++) {
        Voice *v=soa_bank_owner[index];
        if (!v) continue;
        SoaVoiceLane *l=&soa_bank.lanes[index];
        /* The slot may have been cleared or reused without trigger_voice
           (owned tests and direct reset paths). Drop the orphan lane instead
           of writing stale state into the new occupant. */
        if (!v->soa_active || v->soa_lane!=index ||
            v->onset_serial!=l->onset_serial) {
            soa_voice_bank_remove(&soa_bank,index);
            soa_bank_owner[index]=NULL;
            continue;
        }
        soa_bank_sync_one(v);
        if (l->ended) {
            v->active=0;
            soa_bank_release(v);
        }
    }
}
static unsigned retirement_overflow;
/* Producers already hold voice_lock. Only the scheduler formats/logs errors;
   the callback writes bounded records, including when playback is stopped. */
enum { DUCK_ERROR_CAPACITY = 64 };
typedef struct { int orbit, returning, timer; double time; } DuckError;
static DuckError duck_errors[DUCK_ERROR_CAPACITY];
static unsigned duck_error_count;
static int duck_error_overflow;

static void record_duck_error(int orbit, int stage) {
    if (duck_error_count < DUCK_ERROR_CAPACITY)
        duck_errors[duck_error_count++]=(DuckError){.orbit=orbit,.returning=stage==1,.timer=stage==2,.time=audio_time};
    else duck_error_overflow=1;
}

void audio_report_errors(void) {
    DuckError errors[DUCK_ERROR_CAPACITY];
    RoomError failed[ROOM_ERRORS];
    pthread_mutex_lock(&voice_lock);
    unsigned count=duck_error_count;
    int overflow=duck_error_overflow;
    unsigned lost_tails=retirement_overflow; retirement_overflow=0;
    unsigned failed_rooms=room_failures; room_failures=0;
    unsigned room_count_snapshot=room_error_count; room_error_count=0;
    memcpy(failed,room_errors,room_count_snapshot*sizeof(*failed));
    memcpy(errors,duck_errors,count*sizeof(*errors));
    duck_error_count=0; duck_error_overflow=0;
    pthread_mutex_unlock(&voice_lock);
    for (unsigned i=0;i<count;i++) {
        if (errors[i].timer)
            log_console("duck: orbit %d rejected timer creation at %.6f s (negative/non-finite stop time)",errors[i].orbit,errors[i].time);
        else log_console("duck: orbit %d rejected %s ramp at %.6f s",errors[i].orbit,
                         errors[i].returning?"return":"downward",errors[i].time);
    }
    if (overflow) log_console("duck: additional automation errors omitted");
    if (lost_tails) log_console("voices: retirement capacity exceeded; %u fading graphs replaced early",lost_tails);
    for (unsigned i=0;i<room_count_snapshot;i++) {
        RoomError *e=&failed[i]; const double *p=e->parameters;
        log_console("room: orbit %d %s (roomsize=%.6g fade=%.6g lp=%.6g dim=%.6g); %s",
            e->orbit,e->reason,p[0],p[1],p[2],p[3],e->previous?"previous room retained":"no previous room; wet output silent");
        if (!strcmp(e->reason,"IR duration outside native capacity"))
            log_console("room: roomsize/size maximum %d s; duration must produce at least one frame (IR maximum %d frames at %.0f Hz)",
                CONV_MAX_ROOM_SIZE,CONV_MAX_FRAMES,SR);
    }
    if (failed_rooms>room_count_snapshot)
        log_console("room: %u additional IR failures omitted",failed_rooms-room_count_snapshot);
}

int audio_prepare_duck_timer(int orbit,double time) {
    if (isfinite(time) && time-.01>=0) return 1;
    pthread_mutex_lock(&voice_lock);
    if (silent_clock) audio_time=audio_time_now();
    record_duck_error(orbit,2);
    pthread_mutex_unlock(&voice_lock);
    return 0;
}
static CsoundProgram *csound_program;
static double next_voice_onset=HUGE_VAL;
static unsigned long long voice_onset_serial;

void audio_set_csound(CsoundProgram *program) {
    csound_program_retain(program);
    pthread_mutex_lock(&voice_lock);
    CsoundProgram *old = csound_program;
    if (old==program) {
        pthread_mutex_unlock(&voice_lock);
        csound_program_free(program);
        return;
    }
    csound_program = program;
    csound_program_activate(program,audio_time);
    pthread_mutex_unlock(&voice_lock);
    csound_program_free(old);
}

/* scope ring for the viz pane: single writer (callback), lock-free reader */
#define SCOPE_N 4096
static float scope_buf[SCOPE_N];
static unsigned scope_pos = 0;

/* Fixed lock-free snapshots. Generation tags prevent a re-evaluated call site
   from displaying samples left behind by the previous program. */
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2,"pattern scopes require lock-free 64-bit atomics");
static atomic_ullong pattern_scope[N_PATTERN_SCOPES][SCOPE_N];
static atomic_uint pattern_scope_pos;
static unsigned pattern_scope_generation[N_PATTERN_SCOPES]; /* voice_lock */
static double pattern_scope_frame[N_PATTERN_SCOPES]; /* callback only */

/* Superdough analyze(id) taps share the scope ring position and generation
   tags. FFT size is selected by the latest fft exponent for that id. */
static atomic_ullong analyser_tap[N_ANALYSERS][SCOPE_N];
static unsigned analyser_generation[N_ANALYSERS]; /* voice_lock */
static double analyser_frame[N_ANALYSERS]; /* callback only */
static atomic_int analyser_fft_size[N_ANALYSERS];

int audio_pattern_scope_copy(unsigned mask, unsigned generation, float *out, int n) {
    if (!out || n <= 0) return 0;
    if (n > SCOPE_N) n = SCOPE_N;
    int feeds[N_PATTERN_SCOPES], count = 0;
    for (int i = 0; mask; i++, mask >>= 1) if (mask&1u) feeds[count++] = i;
    unsigned position = atomic_load_explicit(&pattern_scope_pos,memory_order_acquire);
    for (int j = 0; j < n; j++) {
        double value = 0;
        unsigned at = (position-(unsigned)n+(unsigned)j)&(SCOPE_N-1);
        if (position >= (unsigned)(n-j)) for (int i = 0; i < count; i++) {
            unsigned long long packed = atomic_load_explicit(&pattern_scope[feeds[i]][at],memory_order_relaxed);
            if (generation && (unsigned)(packed>>32) == generation) {
                unsigned bits = (unsigned)packed; float sample;
                memcpy(&sample,&bits,sizeof(sample)); value += sample;
            }
        }
        out[j] = (float)value;
    }
    return n;
}

static void pattern_scope_publish(void) {
    unsigned position = atomic_load_explicit(&pattern_scope_pos,memory_order_relaxed);
    for (int i = 0; i < N_PATTERN_SCOPES; i++) {
        float sample = (float)pattern_scope_frame[i]; unsigned bits;
        memcpy(&bits,&sample,sizeof(bits));
        unsigned long long packed = ((unsigned long long)pattern_scope_generation[i]<<32)|bits;
        atomic_store_explicit(&pattern_scope[i][position&(SCOPE_N-1)],packed,memory_order_relaxed);
    }
    for (int i = 0; i < N_ANALYSERS; i++) {
        float sample = (float)analyser_frame[i]; unsigned bits;
        memcpy(&bits,&sample,sizeof(bits));
        unsigned long long packed = ((unsigned long long)analyser_generation[i]<<32)|bits;
        atomic_store_explicit(&analyser_tap[i][position&(SCOPE_N-1)],packed,memory_order_relaxed);
    }
    atomic_store_explicit(&pattern_scope_pos,position+1,memory_order_release);
}

int audio_analyser_copy(int analyser, unsigned generation, float *out, int n) {
    if (!out || analyser <= 0 || analyser > N_ANALYSERS || n <= 0) return 0;
    if (n > SCOPE_N) n = SCOPE_N;
    int feed = analyser - 1;
    unsigned position = atomic_load_explicit(&pattern_scope_pos,memory_order_acquire);
    for (int j = 0; j < n; j++) {
        double value = 0;
        unsigned at = (position-(unsigned)n+(unsigned)j)&(SCOPE_N-1);
        if (position >= (unsigned)(n-j)) {
            unsigned long long packed = atomic_load_explicit(&analyser_tap[feed][at],memory_order_relaxed);
            if (!generation || (unsigned)(packed>>32) == generation) {
                unsigned bits = (unsigned)packed; float sample;
                memcpy(&sample,&bits,sizeof(sample)); value = sample;
            }
        }
        out[j] = (float)value;
    }
    return n;
}

int audio_analyser_fft_size(int analyser) {
    if (analyser <= 0 || analyser > N_ANALYSERS) return 0;
    return atomic_load_explicit(&analyser_fft_size[analyser-1],memory_order_relaxed);
}

int audio_scope_copy(float *out, int n) {
    if (!out || n <= 0) return 0;
    if (n > SCOPE_N) n = SCOPE_N;
    unsigned p = scope_pos; /* torn read = 1-sample glitch at most */
    unsigned start = p > (unsigned)n ? p - (unsigned)n : 0;
    for (int i = 0; i < n; i++)
        out[i] = scope_buf[(start + (unsigned)i) & (SCOPE_N - 1)];
    return n;
}


double audio_time_now(void){ return silent_clock?now_seconds()-silent_clock_origin:audio_time; }
void audio_set_bpm(double b){
    if (!isfinite(b) || b<0 || (b>0 && (!isfinite(240/b) || 240/b<=0))) return;
    bpm=b;
    if (b>0) effect_bpm=b;
}
double audio_get_bpm(void){ return bpm; }
double audio_sec_per_beat(void){ double b=bpm; return b>0?60.0/b:HUGE_VAL; }
double audio_sec_per_cycle(void){ double b=bpm; return b>0?240.0/b:HUGE_VAL; } // 4 beats per cycle
double audio_cycle_beats(void){ return 4.0; }

int note_name_to_midi(const char *name) {
    if (!name) return 60;
    // if numeric
    char *end;
    long v = strtol(name, &end, 10);
    if (*end == 0 && end != name) {
        if (v < 0) v = 0;
        if (v > 127) v = 127;
        return (int)v;
    }
    // parse note name
    const char *p = name;
    char note = tolower((unsigned char)*p++);
    int semitone = 0;
    switch (note) {
    case 'c': semitone = 0; break;
    case 'd': semitone = 2; break;
    case 'e': semitone = 4; break;
    case 'f': semitone = 5; break;
    case 'g': semitone = 7; break;
    case 'a': semitone = 9; break;
    case 'b': semitone = 11; break;
    default: return 60;
    }
    // accidental
    while (*p == '#' || *p == 'b' || *p == 's' || *p == 'f') {
        if (*p == '#') { semitone++; p++; }
        else if (*p == 'b') { semitone--; p++; }
        else if (*p == 's') { p++; } // sharp shorthand? skip
        else break;
    }
    int octave = 4;
    if (*p) {
        // parse number possibly negative
        octave = atoi(p);
    }
    int midi = (octave + 1)*12 + semitone;
    if (midi < 0) midi = 0;
    if (midi > 127) midi = 127;
    return midi;
}
double midi_to_freq(int midi) {
    return 440.0 * pow(2.0, (midi - 69)/12.0);
}

/* Printable ASCII only, so a hap token cannot break the snapshot line. */
static void dbg_token(char *dst, size_t n, const char *src) {
    size_t w = 0;
    if (!dst || n == 0) return;
    if (src) {
        for (size_t i = 0; src[i] && w + 1 < n; i++) {
            unsigned char c = (unsigned char)src[i];
            if (c <= 32 || c >= 127) c = '_';
            dst[w++] = (char)c;
        }
    }
    if (w == 0) dst[w++] = '-';
    dst[w] = 0;
}

/* Called under voice_lock at the duck timer or source onset respectively.
   No allocation, decoding, JavaScript or resource destruction occurs here. */
static double duck_endpoint_number(const char *text) {
    return js_number_parse(text);
}

static void apply_duck(const PendingDuck *pending) {
    for (int o=0;o<N_ORBITS;o++) if (pending->mask&(1u<<o)) {
        DuckControl control=pending->controls[o];
        /* AudioParam.value is the last rendered sample when the timer fires,
           not the next frame's value. This also anchors failed replacement
           ramps after cancellation at the gain the artist actually heard. */
        double initial=fmax(.01,(float)orbit_duck_gain_at(o,fmax(0,audio_time-1/SR)));
        double minimum=fmax(pending->source_time,audio_time)+control.onset;
        double return_time=minimum+fmax(.002,control.attack);
        if (control.string_onset==DUCK_ONSET_SUMMARY) {
            duck_onset_times(control.long_onset,fmax(pending->source_time,audio_time),
                fmax(.002,control.attack),&minimum,&return_time);
        } else if (control.string_onset) {
            char text[224],attack[32]; JSDTOATempMem temporary;
            int length=js_dtoa(text,fmax(pending->source_time,audio_time),10,0,JS_DTOA_FORMAT_FREE,&temporary);
            size_t suffix=strlen(control.onset_text);
            memcpy(text+length,control.onset_text,suffix+1);
            minimum=duck_endpoint_number(text);
            int attack_length=js_dtoa(attack,fmax(.002,control.attack),10,0,JS_DTOA_FORMAT_FREE,&temporary);
            memcpy(text+length+suffix,attack,(size_t)attack_length+1);
            return_time=duck_endpoint_number(text);
        }
        web_duck[o].enabled=1;
        web_duck[o].hold=0;
        web_duck[o].initial=fmax(.01,initial);
        web_duck[o].target=fmin(initial,fmax(.01,1-sqrt(control.depth)));
        web_duck[o].begin=audio_time;
        web_duck[o].minimum=fmax(audio_time,minimum);
        web_duck[o].end=fmax(audio_time,return_time);
        /* WebAudio validates each ramp only after cancel/anchor. A failed
           first ramp holds the anchor; a failed return retains the first
           ramp and holds its target. Never propagate NaN into audio PCM. */
        if (isnan(control.depth) || control.depth<0 || !isfinite(minimum) || minimum<0) {
            record_duck_error(o,0);
            web_duck[o].target=initial;
            web_duck[o].minimum=audio_time;
            web_duck[o].end=audio_time;
            web_duck[o].hold=1;
        } else if (!isfinite(control.attack) || !isfinite(return_time) || return_time<0) {
            record_duck_error(o,1);
            web_duck[o].end=web_duck[o].minimum;
            web_duck[o].hold=1;
        }
        duck_depth[o]=control.depth; duck_atk[o]=control.attack; duck_t[o]=0;
    }
}

static int duck_before(const PendingDuck *a, const PendingDuck *b) {
    return a->time<b->time || (a->time==b->time && a->serial<b->serial);
}

static void dispatch_ducks_locked(void) {
    while (pending_duck_count && pending_ducks[0].time<=audio_time+1e-10) {
        PendingDuck due=pending_ducks[0],last=pending_ducks[--pending_duck_count];
        int at=0;
        while (at*2+1<pending_duck_count) {
            int child=at*2+1;
            if (child+1<pending_duck_count && duck_before(&pending_ducks[child+1],&pending_ducks[child])) child++;
            if (!duck_before(&pending_ducks[child],&last)) break;
            pending_ducks[at]=pending_ducks[child]; at=child;
        }
        if (pending_duck_count) pending_ducks[at]=last;
        apply_duck(&due);
    }
}

/* voice_lock held, publishing path only: grow the pending table on demand.
   Never called from the audio callback, which only reads existing entries. */
static int grow_pending_ducks_locked(void) {
    if (pending_duck_count < pending_duck_capacity) return 1;
    if (pending_duck_capacity >= MAX_PENDING_DUCKS) return 0;
    int next = pending_duck_capacity ? pending_duck_capacity * 2 : 64;
    if (next > MAX_PENDING_DUCKS) next = MAX_PENDING_DUCKS;
    PendingDuck *grown = realloc(pending_ducks,(size_t)next*sizeof(*grown));
    if (!grown) return 0;
    pending_ducks = grown;
    pending_duck_capacity = next;
    return 1;
}

static int schedule_duck_locked(const AudioEvent *event) {
    if (!event->dsp.enabled || !event->duck_mask) return 1;
    dispatch_ducks_locked();
    if (!grow_pending_ducks_locked()) return 0;
    PendingDuck pending={.time=fmax(audio_time,event->time-.01),.source_time=event->time,
        .serial=++pending_duck_serial,.mask=event->duck_mask};
    for (int o=0;o<N_ORBITS;o++) if (event->duck_mask&(1u<<o))
        pending.controls[o]=event->duck_values?event->ducks[o]:
            (DuckControl){.onset=event->duck_onset,.attack=event->duck_attack,.depth=event->duck_depth};
    int at=pending_duck_count++;
    while (at>0) {
        int parent=(at-1)/2;
        if (!duck_before(&pending,&pending_ducks[parent])) break;
        pending_ducks[at]=pending_ducks[parent]; at=parent;
    }
    pending_ducks[at]=pending;
    dispatch_ducks_locked();
    return 1;
}

static int delay_before(const PendingDelay *a, const PendingDelay *b) {
    return a->time<b->time || (a->time==b->time && a->serial<b->serial);
}

static void dispatch_delays_locked(void) {
    while (pending_delay_count && pending_delays[0].time<=audio_time+1e-10) {
        PendingDelay due=pending_delays[0],last=pending_delays[--pending_delay_count];
        int at=0;
        while (at*2+1<pending_delay_count) {
            int child=at*2+1;
            if (child+1<pending_delay_count && delay_before(&pending_delays[child+1],&pending_delays[child])) child++;
            if (!delay_before(&pending_delays[child],&last)) break;
            pending_delays[at]=pending_delays[child]; at=child;
        }
        if (pending_delay_count) pending_delays[at]=last;
        if (due.fields&1) orbit_dt[due.orbit]=due.delay;
        if (due.fields&2) orbit_fb[due.orbit]=due.feedback;
    }
}

int audio_prepare_delay(AudioEvent *event) {
    if (!event) return 0;
    if (event->delay_prepared) return 1;
    if (!event->dsp.enabled || event->delay_send<=0 || event->delay_time<=0 || event->delay_fb<=0) {
        event->delay_prepared=1; return 1;
    }
    if (!isfinite(event->time) || !isfinite(event->delay_time) || !isfinite(event->delay_fb)) return 0;
    int orbit=event->orbit;
    if (orbit<0 || orbit>=N_ORBITS) return 0;
    double delay=(float)fmin(1,event->delay_time),feedback=(float)fmin(.98,event->delay_fb);
    /* Size the orbit's line before it can be heard; the callback never
       allocates. A failure leaves the orbit dry rather than silent-mute. */
    ensure_orbit_delay(orbit);
    pthread_mutex_lock(&voice_lock);
    if (silent_clock) audio_time=audio_time_now();
    orbits_ensure(); dispatch_delays_locked();
    double current_delay=web_delay_created[orbit]?orbit_dt[orbit]:delay;
    double current_feedback=web_delay_created[orbit]?orbit_fb[orbit]:feedback;
    unsigned fields=(current_delay!=event->delay_time?1u:0u)|(current_feedback!=event->delay_fb?2u:0u);
    if (fields && pending_delay_count==MAX_PENDING_DELAYS) {
        pthread_mutex_unlock(&voice_lock); return 0;
    }
    if (!web_delay_created[orbit]) {
        orbit_dt[orbit]=delay; orbit_fb[orbit]=feedback; web_delay_created[orbit]=1;
    }
    if (fields) {
        PendingDelay pending={.time=fmax(audio_time,event->time),.delay=delay,.feedback=feedback,
            .serial=++pending_delay_serial,.orbit=orbit,.fields=fields};
        int at=pending_delay_count++;
        while (at>0) {
            int parent=(at-1)/2;
            if (!delay_before(&pending,&pending_delays[parent])) break;
            pending_delays[at]=pending_delays[parent]; at=parent;
        }
        pending_delays[at]=pending;
    }
    dispatch_delays_locked();
    event->delay_prepared=1;
    pthread_mutex_unlock(&voice_lock);
    return 1;
}

void audio_inherit_room(AudioEvent *event, unsigned explicit_fields) {
    if (!event || !event->dsp.enabled || event->dsp.p[DSP_ROOM]<=0 ||
        event->orbit<0 || event->orbit>=N_ORBITS) return;
    pthread_mutex_lock(&voice_lock);
    event->room_defined=explicit_fields&48u;
    int regenerate=room_created[event->orbit] && room_samples[event->orbit]!=event->room_sample;
    if (room_created[event->orbit]) for (int i=0;i<4;i++)
        if ((explicit_fields&(1u<<i)) &&
            event->dsp.p[room_fields[i]]!=room_parameters[event->orbit][i]) regenerate=1;
    if (room_created[event->orbit] &&
        (((explicit_fields&16) && (!(room_defined[event->orbit]&16) || event->room_speed!=room_parameters[event->orbit][4])) ||
         ((explicit_fields&32) && (!(room_defined[event->orbit]&32) || event->room_begin!=room_parameters[event->orbit][5])))) regenerate=1;
    /* The web's equality guards ignore undefined arguments. Once any
       explicit argument changes, generate() receives the original arguments
       and its defaults apply to all omitted controls. */
    if (room_created[event->orbit] && !regenerate) for (int i=0;i<4;i++)
        if (!(explicit_fields&(1u<<i)))
            event->dsp.p[room_fields[i]]=room_parameters[event->orbit][i];
    if (room_created[event->orbit] && !regenerate) {
        event->room_defined=room_defined[event->orbit];
        if (!(explicit_fields&16)) event->room_speed=room_parameters[event->orbit][4];
        if (!(explicit_fields&32)) event->room_begin=room_parameters[event->orbit][5];
    }
    event->room_rebuild=!room_created[event->orbit] || regenerate;
    pthread_mutex_unlock(&voice_lock);
}

/* Preparation only. Source disconnection can precede the original hap's
   cleanup: a non-looping BufferSource ends when its PCM runs out. */
static double sample_connection_duration(const AudioEvent *event,int frames) {
    double rate=fabs(event->smp_speed);
    if (event->freq>0) rate*=event->freq/midi_to_freq(smp_base_midi(event->smp));
    rate=fmax(.001,fmin(4096,rate));
    const double *p=event->dsp.p;
    double gate=event->smp_gate?event->duration:frames*(p[DSP_END]-p[DSP_BEGIN])/(rate*SR);
    double stop=fmax(0,gate)+event->rel+.01;
    if (p[DSP_LOOP]>0) return stop;
    double remaining=fmax(0,frames*(1-p[DSP_BEGIN]));
    if (!p[DSP_PENV] && p[DSP_VIB]<=0) return fmin(stop,remaining/(rate*SR));
    double start=event->time*SR,nearest=round(start);
    if (fabs(start-nearest)<1e-7) start=nearest;
    double frame=ceil(start),first=ceil(start/128)*128/SR-event->time;
    double quantum=floor(frame/128)*128;
    double ratio=quantum/SR<event->time?1:dsp_sample_pitch_multiplier(&event->dsp,
        quantum/SR-event->time,gate,first);
    remaining-=(frame-start)*rate*ratio;
    /* At most ~95 seconds of quantum work; unusually long modulation keeps
       the conservative stop deadline instead of unbounded preparation. */
    for (unsigned block=0;block<32768 && frame/SR<event->time+stop;block++) {
        quantum=floor(frame/128)*128;
        ratio=quantum/SR<event->time?1:dsp_sample_pitch_multiplier(&event->dsp,
            quantum/SR-event->time,gate,first);
        double step=rate*ratio,count=quantum+128-frame;
        if (step>0 && remaining<=count*step)
            return fmin(stop,fmax(0,(frame+ceil(fmax(0,remaining)/step))/SR-event->time));
        remaining-=count*step; frame+=count;
    }
    return stop;
}

void audio_prepare_room(AudioEvent *event) {
    if (!event || event->room_prepared) return;
    if (event->dsp.enabled && event->dsp.p[DSP_ROOM]>0 &&
        event->orbit>=0 && event->orbit<N_ORBITS) {
        int generated=event->room_params_valid && event->room_sample<0 && !event->ir_kernel;
        int ready=!generated || !event->room_rebuild || start_room_worker();
        /* A cached custom IR on an unchanged event is already published.
           Linearize this no-op at the snapshot; avoid allocating a full
           history for every note that uses the same room. */
        int reuse=event->ir_kernel && !event->room_rebuild &&
            atomic_load(&requested_ir[event->orbit])==event->ir_kernel;
        RoomState *room=event->ir_kernel && !reuse?prepare_room_state(event->ir_kernel):NULL;
        RoomState *garbage=NULL;
        int stereo=event->has_pan || event->stretch_buffer || event->inst==INST_SUPERSAW ||
            event->inst==INST_PULSE || native_synth_stereo(event->native_synth);
        double connected=event->duration+fmax(event->fx_release,event->rel+.01);
        if (event->smp>=0) {
            float *pcm; int frames,channels;
            smp_get_stereo(event->smp,&pcm,&frames,&channels);
            stereo|=channels==2;
            if (stereo && frames>0 && !event->has_pan && !event->stretch_buffer && !event->native_synth)
                connected=sample_connection_duration(event,frames);
            if (event->wt_frames>0) {
                double wt_duration=event->duration;
                if (event->clip>0) wt_duration=fmin(60,wt_duration*event->clip);
                connected=wt_duration+fmax(event->fx_release,event->rel+.01);
            }
        }
        pthread_mutex_lock(&voice_lock);
        /* Sends are connected at preparation time, including future and
           silent notes. Source cleanup keeps that channel width alive. */
        if (stereo && !event->control_only) room_stereo_until[event->orbit]=fmax(room_stereo_until[event->orbit],
            event->time+connected);
        if (event->room_params_valid) {
            for (int i=0;i<4;i++) room_parameters[event->orbit][i]=event->dsp.p[room_fields[i]];
            room_parameters[event->orbit][4]=event->room_speed;
            room_parameters[event->orbit][5]=event->room_begin;
            room_samples[event->orbit]=event->room_sample;
            room_defined[event->orbit]=event->room_defined;
            room_created[event->orbit]=1;
        }
        atomic_fetch_or(&prepared_rooms,1u<<event->orbit);
        if (generated) {
            if (event->room_rebuild) {
                const char *reason=ready?request_room(event):"preparation worker startup failed";
                if (reason) {
                    double p[4]; for (int i=0;i<4;i++) p[i]=event->dsp.p[room_fields[i]];
                    record_room_failure(event->orbit,p,reason);
                    ensure_orbit_reverb(event->orbit);
                }
            }
        } else if (!event->ir_kernel) {
            /* No prepared IR: the native fallback network serves this orbit. */
            ensure_orbit_reverb(event->orbit);
        } else if (reuse) {
            /* The earlier publication owns its pending or active history. */
        } else if (!room) {
            /* A failed preparation retains the previous room. */
            atomic_fetch_or(&prepared_rooms,1u<<event->orbit);
            log_console("room: convolution memory limit for this impulse");
        } else { garbage=publish_room(event->orbit,room,event->room_rebuild); room=NULL; }
        pthread_mutex_unlock(&voice_lock);
        free_room_states(garbage);
        free_room_state(room);
    }
    event->room_prepared=1;
}

static double sample_pitch_ratio(Voice *v,double now) {
    if (!v->dsp.pitch_active) return 1;
    double quantum=native_synth_quantum_time(now);
    if (quantum!=v->sample_pitch_quantum) {
        v->sample_pitch_quantum=quantum;
        /* A silent pre-onset quantum does not consume automation events.
           Their first real evaluation clamps older events to that boundary. */
        double first=ceil(v->start_time*SR/128)*128/SR-v->start_time;
        v->sample_pitch_ratio=quantum<v->start_time?1:
            dsp_sample_pitch_multiplier(&v->dsp.control,quantum-v->start_time,v->gate_end-v->start_time,first);
    }
    return v->sample_pitch_ratio;
}

/* Sample transport for a voice whose vibrato rate is LFO-modulated. The
   deployed k-rate detune samples the integrated oscillator output at
   each quantum's first frame and holds it; native mirrors that with a
   separate quantum cache (the static cache cannot express the integrated
   phase). The deviation keeps stepping every sample, evaluated before
   the step so each block reads the phase through the previous sample. */
static double sample_transport_ratio(Voice *v, double now) {
    DspParams *c = &v->dsp.control;
    if (!(c->vib_lfo && c->p[DSP_VIB] > 0)) return sample_pitch_ratio(v, now);
    double quantum = native_synth_quantum_time(now);
    if (quantum != v->sample_viblfo_quantum) {
        v->sample_viblfo_quantum = quantum;
        double qage = quantum - v->start_time;
        double first=ceil(v->start_time*SR/128)*128/SR-v->start_time;
        v->sample_viblfo_ratio = dsp_sample_pitch_viblfo(&v->dsp, qage,
            v->gate_end-v->start_time, first);
    }
    v->dsp.vib_phase += 2*M_PI*c->gen_lfo[GEN_VIB]/SR;
    if (v->dsp.vib_phase > 2*M_PI || v->dsp.vib_phase < -2*M_PI)
        v->dsp.vib_phase = fmod(v->dsp.vib_phase,2*M_PI);
    return v->sample_viblfo_ratio;
}

static void voice_onset(Voice *v) {
    v->onset_pending=0;
    if (v->dsp.control.source_noise)
        v->dsp.source_noise_position=fmod(fmax(0,audio_time-v->start_time)*SR,88200);
    /* BufferSource starts on the next render frame but retains the fractional
       source position and envelope time. Apply this once, after preparation;
       stretched PCM already includes its own alignment to the playback grid. */
    if (v->dsp.control.enabled && v->smpbuf && !v->stretch_buffer) {
        double elapsed=fmax(0,audio_time-v->start_time);
        v->age=elapsed;
        if (v->wt_sample_frames==0)
            v->smppos+=elapsed*SR*v->smpstep*sample_pitch_ratio(v,audio_time);
    }
    for (int i=0;i<N_PATTERN_SCOPES;i++) if (v->scope_mask&(1u<<i))
        pattern_scope_generation[i]=v->scope_generation;
    if (v->analyser_id>0 && v->analyser_id<=N_ANALYSERS) {
        int index=v->analyser_id-1;
        analyser_generation[index]=v->scope_generation;
        int exponent=v->analyser_fft;
        if (exponent<0) exponent=0;
        if (exponent>10) exponent=10;
        long size=1L<<(exponent+5);
        if (size<32) size=32;
        if (size>SCOPE_N) size=SCOPE_N;
        atomic_store_explicit(&analyser_fft_size[index],(int)size,memory_order_relaxed);
    }
    if (!v->dsp.control.enabled && v->delay_send>0) {
        if (v->onset_delay_time>=0) orbit_dt[v->orbit]=v->onset_delay_time;
        if (v->onset_delay_feedback>=0) orbit_fb[v->orbit]=v->onset_delay_feedback;
    }
    if (!v->dsp.control.enabled && v->onset_duck_mask && v->onset_duck_depth>0) {
        for (int o=0;o<N_ORBITS;o++) if (v->onset_duck_mask&(1u<<o)) {
            duck_depth[o]=fmin(1,v->onset_duck_depth);
            web_duck[o].enabled=0;
            duck_atk[o]=fmax(0,v->onset_duck_attack); duck_t[o]=0;
        }
    }
    if (soa_bank_eligible(v)) v->soa_pending=1;
}

/* Web sample cut schedules gain automation when the source is prepared.
   Its future unity set also overrides an earlier pool-retirement ramp. */
static void prepare_source_cut(Voice *v) {
    double cut=v->dsp.control.enabled && v->sampled_source?v->dsp.control.p[DSP_CUT]:0;
    if (cut>0) for (int i=0;i<VOICE_SLOTS;i++) {
        Voice *old=&voices[i];
        if (old!=v && old->active && old->sampled_source && old->dsp.control.enabled && old->dsp.control.p[DSP_CUT]==cut &&
            (old->start_time<v->start_time ||
             (old->start_time==v->start_time && old->onset_serial<v->onset_serial)) && !old->cut_pending) {
            old->cut_pending=1;
            old->cut_time=v->start_time;
        }
    }
}

static void dispatch_voice_onsets(void) {
    dispatch_delays_locked();
    dispatch_ducks_locked();
    if (next_voice_onset>audio_time+1e-10) return;
    int due[VOICE_SLOTS], count=0;
    next_voice_onset=HUGE_VAL;
    for (unsigned ai=0;ai<active_count;ai++) {
        int i=active_slots[ai];
        Voice *v=&voices[i];
        if (!v->active || !v->onset_pending) continue;
        if (v->start_time>audio_time+1e-10) { next_voice_onset=fmin(next_voice_onset,v->start_time); continue; }
        int at=count++;
        while (at>0) {
            Voice *previous=&voices[due[at-1]];
            if (previous->start_time<v->start_time ||
                (previous->start_time==v->start_time && previous->onset_serial<v->onset_serial)) break;
            due[at]=due[at-1]; at--;
        }
        due[at]=i;
    }
    for (int i=0;i<count;i++) if (voices[due[i]].active) voice_onset(&voices[due[i]]);
}

/* A voice LFO targeting pan overrides the static pan split every
   sample with an equal-power StereoPanner matrix, matching the deployed pan
   node. Static routing stays untouched. */
static int voice_pan_lfo_active(const Voice *v) {
    for (int i = 0; i < LFO_SLOTS; i++)
        if (v->vlfo[i].tgt == 8 && v->vlfo[i].hz > 0.0) return 1;
    return 0;
}

/* Recompute voice route coefficients for an LFO-modulated pan. Matches the
   static equal-power matrices in cache_routing. */
static void voice_lfo_pan_routing(Voice *v, double pan) {
    int dsp = v->dsp.control.enabled;
    /* A compressor in the chain forces its stereo output on the panner
       (DynamicsCompressorNode always renders two channels), selecting
       the deployed stereo crossfeed law like stereo sources do. */
    int stereo = v->smp_channels == 2 || v->inst == INST_SUPERSAW ||
        v->inst == INST_PULSE || native_synth_stereo(v->native_program) ||
        v->dsp.control.compressor_on;
    double ll = 1, lr = 0, rl = 0, rr = 1, left = 1, right = 1;
    if (dsp) {
        if (!stereo) {
            double theta = (pan + 1) * M_PI / 4;
            ll = cos(theta); rr = sin(theta);
        } else if (pan <= 0) {
            lr = cos((pan + 1) * M_PI / 2); rr = sin((pan + 1) * M_PI / 2);
        } else {
            ll = cos(pan * M_PI / 2); rl = sin(pan * M_PI / 2);
        }
    } else {
        /* Non-DSP voices use the same equal-power split while modulated;
           the static linear law only applies to unmodulated pan. */
        double theta = (pan + 1) * M_PI / 4;
        left = cos(theta); right = sin(theta);
    }
    v->route_ll = ll; v->route_lr = lr; v->route_rl = rl; v->route_rr = rr;
    v->route_left = left; v->route_right = right;
    v->route_side_one = left == 1 && right == 1;
}

/* superdough lfo-processor wave output (0..1 range) plus depth/dc/curve and
   the output clamp for one voice slot at an absolute phase in radians.
   Non-finite curve output survives the clamp; GEN-target callers add nothing
   for it, matching the deployed node reading its target default. */
static double lfo_slot_output(const LfoSlot *sl, double phase) {
    double u = phase / (2.0 * M_PI);
    u -= floor(u);
    /* superdough lfo-processor waveforms (0..1 range). */
    double wave;
    switch (sl->wave) {
    case 1: wave = sin(2.0*M_PI*u)*.5+.5; break;
    case 2: wave = u; break;
    case 3: wave = 1.0-u; break;
    case 4: wave = (u < sl->skew) ? 1.0 : 0.0; break;
    default: {
        double t = sl->skew;
        if (t <= 0.0) t = .5;
        if (t >= 1.0) t = .5;
        wave = (u < t) ? u/t : 1.0-(u-t)/(1.0-t);
        break;
    }
    }
    double g = (wave+sl->dc)*sl->depth;
    if (sl->curve != 1.0)
        g = pow(g,sl->curve);
    if (g < sl->min) g = sl->min;
    if (g > sl->max) g = sl->max;
    return g;
}

/* Advance active voice LFO slots one sample; additive outputs match the
   deployed lfo-processor output for each target. Gain/Hz apply directly;
   sample cents accumulate for transport scaling; pan accumulates for the
   per-sample routing split and resonance offsets go straight to the DSP
   filter state read each sample. The site sums every entry per target;
   native keeps one slot per entry in encounter order and sums them too. */
static void voice_lfo_step_all(Voice *v, double *amp, double *freq,
                               double *cents, double *pan, int *nonfinite) {
    double qoff[3] = {0.0, 0.0, 0.0};
    for (int gi = 0; gi < NGEN; gi++) {
        v->dsp.control.gen_lfo[gi] = 0.0;
        v->dsp_right.control.gen_lfo[gi] = 0.0;
    }
    for (int li = 0; li < LFO_SLOTS; li++) {
        LfoSlot *sl = &v->vlfo[li];
        if (sl->tgt <= 0 || !(sl->hz > 0.0)) continue;
        /* Shared orbit-line slots step exclusively in the orbit pass
           below, which outlives the voice through the enclosing block. */
        if (sl->tgt >= GEN_TGT_BASE && sl->tgt < GEN_TGT_BASE + NGEN) {
            int gi = sl->tgt - GEN_TGT_BASE;
            if (gi == GEN_DELAYTIME || gi == GEN_DELAYFB || gi == GEN_DJF) continue;
            /* Stretch LFOs on live-vocoder voices step in the refill that
               stages the next block, so the block's factor is the last
               sample's value like the worklet's parameters read. */
            if (gi == GEN_STRETCH && v->live_voc > 0) continue;
        }
        /* Source-frequency LFOs on live-vocoder voices step in the refill
           that stages the next block, bending the source like the
           pre-vocoder AudioParam. */
        if (v->live_voc > 0 && (sl->tgt == 5 || sl->tgt == 7)) continue;
        double g = lfo_slot_output(sl, v->lfo_phase[li]);
        if (!isfinite(g)) {
            /* The deployed node reads the target AudioParam default
               instead of adding (gain 1, frequency 440, detune/pan 0).
               DSP-param targets have no measured default, so a non-finite
               curve output contributes nothing there. */
            if (sl->tgt < GEN_TGT_BASE) *nonfinite |= 1 << sl->tgt;
            v->lfo_phase[li] += (2.0 * M_PI * sl->hz) / SR;
            if (v->lfo_phase[li] > 2.0 * M_PI)
                v->lfo_phase[li] -= 2.0 * M_PI * floor(v->lfo_phase[li] / (2.0 * M_PI));
            continue;
        }
        v->lfo_phase[li] += (2.0 * M_PI * sl->hz) / SR;
        if (v->lfo_phase[li] > 2.0 * M_PI)
            v->lfo_phase[li] -= 2.0 * M_PI * floor(v->lfo_phase[li] / (2.0 * M_PI));
        switch (sl->tgt) {
        case 2:
            *amp += g;
            break;
        case 5:
            if (v->sampled_source) {
                /* Exact Hz-to-cents conversion for a voice that resolved to
                   a sample; the Hz routing only fits oscillator voices. */
                if (v->freq > 0 && v->freq+g > 0)
                    *cents += 1200.0*log2((v->freq+g)/v->freq);
            } else {
                *freq += g;
                if (*freq < 0.01) *freq = 0.01;
            }
            break;
        case 7:
            /* Sample detune in cents; oscillator voices apply the
               accumulated cents at use. */
            *cents += g;
            break;
        case 8:
            *pan += g;
            break;
        case 9: case 10: case 11:
            qoff[sl->tgt - 9] += g;
            break;
        default:
            if (sl->tgt >= GEN_TGT_BASE && sl->tgt < GEN_TGT_BASE + NGEN) {
                int gi = sl->tgt - GEN_TGT_BASE;
                v->dsp.control.gen_lfo[gi] += g;
                v->dsp_right.control.gen_lfo[gi] += g;
            }
            break;
        }
    }
    for (int t = 0; t < 3; t++) {
        double base = v->dsp.control.p[t*7+1];
        if (!(base > 0)) base = 1;
        double off = qoff[t];
        if (*nonfinite & (1 << (9+t))) off = 1.0 - base;
        v->dsp.control.q_lfo[t] = off;
        v->dsp_right.control.q_lfo[t] = off;
    }
}

/* Per-frame generic FM offsets (rows 0..7 GEN_FMI1..8, 8..15 GEN_FMH1..8) for
   the quantum refill the following dsp_frequency_traj call performs. The
   phases are the pre-step values, so row k equals the output the per-sample
   stepping below produces for that frame; the stepping then advances from
   the same base. Returns 0 when no slot targets an FM operator, leaving the
   legacy sample-held value in place. */
static int voice_fm_traj(const Voice *v, double traj[16][128]) {
    int need = 0;
    for (int li = 0; li < LFO_SLOTS; li++) {
        int t = v->vlfo[li].tgt;
        if (t >= GEN_TGT_BASE && t < GEN_TGT_BASE + NGEN && v->vlfo[li].hz > 0.0) {
            int gi = t - GEN_TGT_BASE;
            if ((gi >= GEN_FMI1 && gi <= GEN_FMI8) ||
                (gi >= GEN_FMH1 && gi <= GEN_FMH8)) {
                need = 1;
                break;
            }
        }
    }
    if (!need) return 0;
    for (int k = 0; k < 16; k++)
        for (int n = 0; n < 128; n++) traj[k][n] = 0.0;
    for (int li = 0; li < LFO_SLOTS; li++) {
        const LfoSlot *sl = &v->vlfo[li];
        int t = sl->tgt;
        if (t < GEN_TGT_BASE || t >= GEN_TGT_BASE + NGEN || !(sl->hz > 0.0)) continue;
        int gi = t - GEN_TGT_BASE;
        int row;
        if (gi >= GEN_FMI1 && gi <= GEN_FMI8) row = gi - GEN_FMI1;
        else if (gi >= GEN_FMH1 && gi <= GEN_FMH8) row = 8 + gi - GEN_FMH1;
        else continue;
        double ph = v->lfo_phase[li];
        double inc = (2.0 * M_PI * sl->hz) / SR;
        for (int n = 0; n < 128; n++) {
            double g = lfo_slot_output(sl, ph);
            if (isfinite(g)) traj[row][n] += g;
            ph += inc;
            if (ph > 2.0 * M_PI)
                ph -= 2.0 * M_PI * floor(ph / (2.0 * M_PI));
        }
    }
    return 1;
}

/* Freeze per-event pan/send constants once, when the voice is created. The
   callback still applies them in the original order: fade -> pan law -> dry
   and send multiplication. */
static void cache_routing(Voice *v) {
    int dsp = v->dsp.control.enabled;
    v->route_dsp = dsp;
    double ll = 1, lr = 0, rl = 0, rr = 1, left = 1, right = 1;
    /* Pan-LFO voices start from unity; the callback recomputes the split
       every sample from the modulated pan. */
    int pan_lfo = voice_pan_lfo_active(v);
    if (dsp) {
        int stereo = v->smp_channels == 2 || v->inst == INST_SUPERSAW ||
            v->inst == INST_PULSE || native_synth_stereo(v->native_program) ||
            v->dsp.control.compressor_on;
        double pan = fmax(-1, fmin(1, v->pan));
        if (pan_lfo) {
            /* Unity base; per-sample split follows in the callback. */
        } else if (!v->has_pan) {
            /* With no pan control, WebAudio upmixes mono at unity. */
        } else if (!stereo) {
            ll = cos((pan + 1) * M_PI / 4); rr = sin((pan + 1) * M_PI / 4);
        } else if (pan <= 0) {
            lr = cos((pan + 1) * M_PI / 2); rr = sin((pan + 1) * M_PI / 2);
        } else {
            ll = cos(pan * M_PI / 2); rl = sin(pan * M_PI / 2);
        }
        v->route_dry = v->dsp.control.p[DSP_DRY];
        v->route_room = v->dsp.control.p[DSP_ROOM];
        v->route_room_size = v->dsp.control.p[DSP_SIZE];
    } else if (pan_lfo) {
        /* Unity base; per-sample split follows in the callback. */
        left = 1;
        right = 1;
    } else {
        left = v->pan <= 0 ? 1 : 1 - v->pan;
        right = v->pan >= 0 ? 1 : 1 + v->pan;
        v->route_dry = 1;
        v->route_room = 0;
        v->route_room_size = -1;
    }
    int source_stereo = v->smp_channels==2 || v->inst==INST_SUPERSAW ||
        v->inst==INST_PULSE || native_synth_stereo(v->native_program);
    /* FX stages run before the source pan matrix, matching the deployed
       source -> FX -> panner order. */
    v->route_fx_stereo = source_stereo;
    v->route_ll = ll; v->route_lr = lr; v->route_rl = rl; v->route_rr = rr;
    v->route_left = left; v->route_right = right;
    v->route_delay = v->delay_send;
    v->route_side_one = left == 1 && right == 1;
    v->route_cached = 1;
}

static void trigger_voice(Voice *v, AudioEvent *ev) {
    soa_bank_release(v);
    memset(v, 0, sizeof(Voice));
    v->soa_lane=-1;
    v->live_voc=0; /* streaming vocoder pool slot +1, claimed below */
    v->scope_mask = ev->scope_mask; v->scope_generation = ev->generation;
    v->out_target = ev->out_target;
    v->analyser_id = ev->analyser_id; v->analyser_fft = ev->analyser_fft;
    dbg_token(v->token, sizeof(v->token), ev->token);
    if (ev->dsp.enabled) dsp_init(&v->dsp, &ev->dsp);
    else v->dsp.control.enabled=v->dsp_right.control.enabled=0;
    if (ev->dsp.enabled && (ev->inst == INST_SUPERSAW || ev->inst == INST_NATIVE ||
        ev->stretch_buffer || native_synth_effect(ev->native_synth))) dsp_init(&v->dsp_right,&ev->dsp);
    v->dsp.noise_seed ^= (unsigned)fmod(audio_time*SR,4294967295.0) + (unsigned)(v-voices)*97u;
    v->active = 1;
    active_voice_add((int)(v-voices));
    v->native_program=ev->native_synth;
    v->inst = ev->is_drum ? ev->inst : ev->inst;
    // if drum token, map
    if (ev->is_drum) {
        /* hh:1 is the same drum as hh; the number picks a sample. */
        char base[64];
        const char *tok = ev->token;
        const char *col = strchr(ev->token, ':');
        if (col && col > ev->token && (size_t)(col - ev->token) < sizeof(base)) {
            memcpy(base, ev->token, (size_t)(col - ev->token));
            base[col - ev->token] = 0;
            tok = base;
        }
        static const struct { const char *name; int inst; } drum_names[] = {
            {"bd",INST_KICK}, {"sd",INST_SNARE}, {"sn",INST_SNARE},
            {"hh",INST_HH}, {"hat",INST_HH}, {"cp",INST_CP},
            {"clap",INST_CP}, {"tom",INST_TOM}
        };
        v->inst = INST_HH;
        for (unsigned i=0;i<sizeof(drum_names)/sizeof(drum_names[0]);i++)
            if (!strcmp(tok,drum_names[i].name)) {
                v->inst=drum_names[i].inst;
                break;
            }
    }
    v->freq = ev->freq > 0 ? ev->freq : 440.0;
    v->amp = ev->dsp.enabled ? ev->gain : (ev->gain > 0 ? ev->gain : 0.8);
    v->pan = ev->pan;
    v->has_pan=ev->has_pan;
    v->waveform_gain=ev->waveform_gain>0?ev->waveform_gain:1;
    v->start_time = fmax(audio_time,ev->time);
    /* Live-vocoder voices start their source on the deployed 40 ms
       preroll (t -= 0.04) so the overlap state aligns at the musical
       onset; the envelope and gate derive from the shifted start. The
       trigger lands at/after the preroll, so the missed blocks are
       fast-forwarded below once the voice is fully set up. */
    if (live_vocoder_eligible(ev, v)) {
        int slot = live_vocoder_try_claim((int)(v-voices));
        if (slot > 0) {
            v->live_voc = slot;
            v->start_time = ev->time-.04;
        }
    } else if (live_sample_eligible(ev, v)) {
        /* Stretched samples keep their voice timing (the baked grid
           already anticipates the preroll); only the streamed input
           timeline runs 40 ms early. */
        StretchLiveKey lk;
        int slot = live_vocoder_try_claim((int)(v-voices));
        if (slot > 0 && stretch_live_key(ev, &lk)) {
            v->live_voc = slot;
            v->live_origin = lk.origin;
            v->live_step = lk.step;
            v->live_gate = lk.gate;
            v->live_begin = lk.begin;
            v->live_frames = lk.frames;
        }
    }
    v->dsp.control.lfo_start_time = v->start_time;
    v->dsp_right.control.lfo_start_time = v->start_time;
    /* The transient node holds its first render quantum silent; the hold
       reads the absolute voice start like the LFO quantum hold. */
    if (ev->dsp.transient_on) {
        long long qs = (long long)floor(v->start_time*SR/128.0 + 1e-9);
        long hold = (long)ceil((qs+1)*128LL - v->start_time*SR - 1e-9);
        if (hold < 0) hold = 0;
        if (hold > 128) hold = 128;
        v->dsp.trans_hold = v->dsp_right.trans_hold = (int)hold;
    }
    /* The Blink envelope divisions quantize to absolute 32-sample
       boundaries, and the node pre-rolls silence from render start:
       reproduce both from the absolute start frame. */
    if (ev->dsp.compressor_on) {
        long long f0 = llround(v->start_time*SR);
        if (f0 < 0) f0 = 0;
        comp_silence_preroll(&v->dsp, f0, ev->dsp.p[DSP_COMPATT], ev->dsp.p[DSP_COMPREL]);
        comp_silence_preroll(&v->dsp_right, f0, ev->dsp.p[DSP_COMPATT], ev->dsp.p[DSP_COMPREL]);
    }
    /* Superdough's wavetable path applies clip to the already clipped hap
       duration a second time (Zo: Z = min(e + clip*duration, ...)). */
    double source_duration = ev->duration;
    if (ev->wt_frames > 0)
        source_duration = fmin(60, source_duration * (ev->clip > 0 ? ev->clip : 1));
    v->note_off_time = v->start_time + (source_duration > 0 ? source_duration : 0.25);
    v->gate_end = v->note_off_time;
    v->phase = 0;
    v->age = 0;
    if (v->inst==INST_SINE || v->inst==INST_SAW || v->inst==INST_SQUARE ||
        v->inst==INST_TRI || v->inst==INST_ADDITIVE)
        dsp_oscillator_onset(&v->dsp,ev->time);
    v->env = 0;
    v->released = 0;
    v->vatt = ev->att;
    v->vrel = ev->rel;
    v->graph_end=v->note_off_time+fmax(0,v->vrel);
    v->graph_gate_end=v->note_off_time;
    v->graph_fade_start=v->graph_end;
    if (native_synth_effect(ev->native_synth) || native_synth_graph(ev->native_synth)) {
        v->fx_release=ev->fx_release;
        v->graph_fade_start=v->graph_gate_end+ev->graph_release;
        v->graph_end=v->graph_gate_end+fmax(ev->graph_release,v->fx_release);
    }
    v->vdec = ev->dec;
    v->vsus = ev->sus;
    v->pw = ev->pw;
    v->lpf_hz = ev->dsp.enabled ? 0 : ev->lpf;
    v->lpf_z = 0;
    v->lpq = ev->lpq;
    v->lpenv = ev->lpenv;
    v->has_lpenv = ev->has_lpenv;
    v->lpa = ev->lpa;
    v->smp_end = (ev->smp_end > 0.0 && ev->smp_end <= 1.0) ? ev->smp_end : 1.0;
    if (ev->dsp.enabled) {
        v->smp_end = ev->dsp.p[DSP_END];
        v->smp_begin = ev->dsp.p[DSP_BEGIN];
    }
    v->delay_send = ev->delay_send;
    v->orbit = ev->orbit;
    if (v->orbit < 0 || v->orbit >= N_ORBITS) v->orbit = 0;
    /* The orbit DJF node is installed on the first hap carrying djf and
       persists; later haps update its value like setValueAtTime. */
    if (ev->has_djf) {
        orbit_djf_on[v->orbit] = 1;
        orbit_djf[v->orbit] = ev->djf;
    }
    orbits_ensure();
    v->onset_serial=++voice_onset_serial;
    if (v->live_voc > 0) live_serial[v->live_voc-1]=v->onset_serial;
    if (v->inst==INST_PULSE || v->inst==INST_SUPERSAW) {
        /* Worklet begin/time parameters are Float32. At an exact quantum
           boundary their rounding decides which block is first active. */
        double begin=(float)v->start_time;
        v->source_begin=(floor(begin*SR/128)+1)*128/SR;
        if (v->inst==INST_PULSE) {
            double lfo=begin*v->dsp.control.p[DSP_PWRATE];
            v->dsp.pulse_lfo_phase=lfo-floor(lfo);
        }
    }
    if (v->inst==INST_SUPERSAW)
        dsp_supersaw_init(&v->dsp,v->dsp.noise_seed ^ (unsigned)v->onset_serial*0x9e3779b9u);
    v->sampled_source=ev->smp>=0 || ev->stretch_buffer!=NULL;
    v->onset_pending=1;
    v->onset_delay_time=ev->delay_time; v->onset_delay_feedback=ev->delay_fb;
    v->onset_duck_mask=ev->duck_mask; v->onset_duck_depth=ev->duck_depth; v->onset_duck_attack=ev->duck_attack;
    for (int i = 0; i < LFO_SLOTS; i++) {
        v->vlfo[i] = ev->lfo[i];
        double cycles = ev->lfo[i].timebase*ev->lfo[i].hz + ev->lfo[i].phase;
        v->lfo_phase[i] = (cycles-floor(cycles))*2.0*M_PI;
    }
    /* A stretch LFO the voice cannot consume (no live path) modulates
       nothing; the deployed node it targets does not exist here. */
    if (v->live_voc <= 0) for (int i = 0; i < LFO_SLOTS; i++)
        if (v->vlfo[i].tgt == GEN_TGT_BASE+GEN_STRETCH) {
            log_console(v->stretch_buffer ?
                "stretch: voice has no live vocoder path; static stretched-buffer fallback" :
                "stretch: voice has no live vocoder path; static transpose fallback");
            break;
        }
    /* Shared-line LFOs outlive the voice: the deployed worklet renders
       whole blocks whose start precedes end, so the orbit line keeps
       bending through the enclosing block. */
    v->has_orbit_lfo = 0;
    v->orbit_lfo_end = 0;
    for (int i = 0; i < LFO_SLOTS; i++) {
        int t = v->vlfo[i].tgt;
        if (t >= GEN_TGT_BASE && t < GEN_TGT_BASE + NGEN && v->vlfo[i].hz > 0.0) {
            int gi = t - GEN_TGT_BASE;
            if (gi == GEN_DELAYTIME || gi == GEN_DELAYFB || gi == GEN_DJF) { v->has_orbit_lfo = 1; break; }
        }
    }
    if (v->has_orbit_lfo) {
        double end = v->gate_end + fmax(ev->rel, ev->fx_release);
        double s = end * SR - 1e-7;
        if (!(s > 0)) s = 0;
        v->orbit_lfo_end = (floor(s / 128) + 1) * 128 / SR;
    }
    /* The deployed lfo-processor leaves its output at zero for the render
       quantum containing the node start (currentTime <= begin) while the
       absolute phase stays frozen, exactly like the scalar filter path's
       one-quantum base hold. */
    {
        v->lfo_hold = (floor(v->start_time*SR/128.0)+1.0)*128.0/SR - v->start_time;
        if (!(v->lfo_hold > 0)) v->lfo_hold = 0;
    }
    v->wt = ev->wt;
    if (v->wt < 0 && ev->is_drum) v->wt = wt_find("sine");
    v->wtpos = 0;
    v->smp = ev->smp;
    v->smpbuf = NULL;
    v->smp_channels = 0;
    v->smplen = 0;
    v->smppos = 0;
    v->smpstep = 1.0;
    v->sample_pitch_quantum=-1; v->sample_pitch_ratio=1;
    v->sample_viblfo_quantum=-1; v->sample_viblfo_ratio=1;
    v->smp_gate = ev->smp_gate;
    v->wt_sample_frames = ev->wt_frames;
    v->wt_sample_frame_len = ev->wt_frame_len;
    v->wt_sample_position = ev->wt_position;
    v->wt_sample_warp = ev->wt_warp;
    v->wt_sample_warp_mode = ev->wt_warp_mode;
    v->wt_sample_lfo_hz = ev->wt_lfo_hz;
    v->wt_sample_lfo_depth = ev->wt_lfo_depth;
    v->wt_sample_lfo_shape = ev->wt_lfo_shape;
    v->wt_sample_lfo_skew = ev->wt_lfo_skew;
    v->wt_sample_lfo_dc = ev->wt_lfo_dc;
    v->wt_sample_env_amount = ev->wt_env_amount;
    for (int i = 0; i < 4; i++) v->wt_sample_env[i] = ev->wt_env[i];
    v->wt_sample_warp_env_amount = ev->wt_warp_env_amount;
    for (int i = 0; i < 4; i++) v->wt_sample_warp_env[i] = ev->wt_warp_env[i];
    v->wt_sample_warp_lfo_hz = ev->wt_warp_lfo_hz;
    v->wt_sample_warp_lfo_depth = ev->wt_warp_lfo_depth;
    v->wt_sample_warp_lfo_shape = ev->wt_warp_lfo_shape;
    v->wt_sample_warp_lfo_skew = ev->wt_warp_lfo_skew;
    v->wt_sample_warp_lfo_dc = ev->wt_warp_lfo_dc;
    v->wt_sample_detune = ev->wt_detune;
    v->wt_sample_spread = ev->wt_spread;
    v->wt_sample_voices = ev->wt_voices > 0 ? ev->wt_voices : 1;
    v->wt_sample_phase_rand = ev->wt_phase_rand;
    int phase_voices = v->wt_sample_voices > 0 ? v->wt_sample_voices : 1;
    if (v->wt_sample_frames > 0)
        for (int i = 0; i < phase_voices; i++)
            v->wt_sample_phase[i] = wt_random_next() * v->wt_sample_phase_rand;
    for (int i = phase_voices; i < WT_SAMPLE_VOICES; i++) v->wt_sample_phase[i] = 0;
    v->wt_sample_lfo_phase = v->start_time * v->wt_sample_lfo_hz;
    v->wt_sample_lfo_phase -= floor(v->wt_sample_lfo_phase);
    v->wt_sample_warp_lfo_phase = v->start_time * v->wt_sample_warp_lfo_hz;
    v->wt_sample_warp_lfo_phase -= floor(v->wt_sample_warp_lfo_phase);
    if (v->wt_sample_frames > 0) {
        double begin = (float)v->start_time;
        v->source_begin = (floor(begin*SR/128)+1)*128/SR;
    }
    v->stretch_factor = ev->stretch > 0 ? ev->stretch : 1;
    v->stretch_buffer=ev->stretch_buffer;
    stretch_retain(v->stretch_buffer);
    if (v->stretch_buffer) v->age=stretch_age_offset(v->stretch_buffer);
    if (ev->smp >= 0) {
        smp_get_stereo(ev->smp, &v->smpbuf, &v->smplen,&v->smp_channels);
        if (ev->dsp.enabled && (v->smp_channels == 2 || ev->wt_frames > 0))
            dsp_init(&v->dsp_right, &ev->dsp);
        if (v->smpbuf && v->smplen > 0 && ev->freq > 0) {
            double base = midi_to_freq(smp_base_midi(ev->smp));
            if (base > 0) v->smpstep = ev->freq / base;
        }
        /* 0 is natural speed. Negative speed walks the buffer backwards. */
        double sp = ev->dsp.enabled ? ev->smp_speed : ((ev->smp_speed != 0.0) ? ev->smp_speed : 1.0);
        v->smpstep *= sp;
        double mag = fabs(v->smpstep);
        if (ev->dsp.enabled) {
            if (mag > 0 && mag < .001) mag = .001;
        } else if (mag < 0.05) mag = 0.05;
        if (mag > (ev->dsp.enabled ? 4096 : 8)) mag = ev->dsp.enabled ? 4096 : 8;
        v->smpstep = (v->smpstep < 0.0) ? -mag : mag;
        if (ev->dsp.enabled && v->smpstep < 0) {
            double begin = v->smp_begin;
            v->smp_begin = 1-v->smp_end; v->smp_end = 1-begin;
            double loop_begin = v->dsp.control.p[DSP_LOOPBEGIN];
            v->dsp.control.p[DSP_LOOPBEGIN] = 1-v->dsp.control.p[DSP_LOOPEND];
            v->dsp.control.p[DSP_LOOPEND] = 1-loop_begin;
        }
        if (v->smpstep < 0.0 && v->smplen > 1)
            v->smppos = fmax(0,(ev->dsp.enabled ? v->smplen*v->smp_end : ceil(v->smplen*v->smp_end))-1);
        else v->smppos = v->smplen*v->smp_begin;
        if (v->smp_end <= v->smp_begin) v->active = 0;
        if (ev->dsp.enabled && !v->smp_gate && mag > 0) {
            v->gate_end = v->start_time+v->smplen*(v->smp_end-v->smp_begin)/(mag*SR);
            v->note_off_time = v->gate_end;
        }
    }
    prepare_stereo_filter(v);
    v->fx_stage_count=ev->fx_stage_count;
    v->fx_room_present=ev->fx_room_present;
    v->fx_chain_gain=ev->fx_chain_gain>0?ev->fx_chain_gain:1;
    v->fx_chain_folded=ev->fx_chain_folded;
    if (v->fx_stage_count>AUDIO_FX_STAGES_MAX) v->fx_stage_count=AUDIO_FX_STAGES_MAX;
    if (v->fx_stage_count>0) {
        memcpy(v->fx_stages,ev->fx_stages,
            (size_t)v->fx_stage_count*sizeof(v->fx_stages[0]));
        for (int i=0;i<v->fx_stage_count;i++)
            if (v->fx_stages[i].type>=AUDIO_FX_LPF &&
                v->fx_stages[i].type<=AUDIO_FX_BPF) {
                dsp_filter_q(&v->fx_filters[0][i],v->fx_stages[i].type,
                    v->fx_stages[i].a,v->fx_stages[i].b);
                dsp_filter_q(&v->fx_filters[1][i],v->fx_stages[i].type,
                    v->fx_stages[i].a,v->fx_stages[i].b);
            }
    }
    cache_routing(v);
    if (v->live_voc > 0) live_vocoder_catchup(v);
    if (v->start_time<=audio_time+1e-10) voice_onset(v);
    else next_voice_onset=fmin(next_voice_onset,v->start_time);
}

/* WebAudio exponentialRampToValueAtTime: equal ratio per unit time. */
static double exp_seg(double a, double b, double u) {
    if (u <= 0.0) return a;
    if (u >= 1.0) return b;
    if (a < 1.0) a = 1.0;
    if (b < 1.0) b = 1.0;
    return a * pow(b / a, u);
}

/* Value of the filter envelope at `age` seconds, before release.
   start is the frequency at the beginning of the attack, peak is the
   frequency at the end of it. The segment targets match createFilter;
   the path between them is exponential. */
static double filter_adsr(double age, double start, double peak,
                          double attack, double decay, double sus) {
    if (age < attack) {
        double u = attack > 0.0 ? age / attack : 1.0;
        return exp_seg(start, peak, u);
    }
    if (sus >= 1.0) return peak;
    double sustain_fc = start + sus * (peak - start);
    if (age < attack + decay) {
        double dlt = decay > 0.0 ? (age - attack) / decay : 1.0;
        return exp_seg(peak, sustain_fc, dlt);
    }
    return sustain_fc;
}

/* Strudel createFilter, anchor 0: the two ends are `fc` and
   `fc * 2^|lpenv|`. A negative lpenv starts at the high end, so
   lpenv(-4) at 800 Hz falls from 12800 Hz to 800 Hz. Setting lpa
   with no filter decay holds that end (sustain 1). Otherwise the
   default envelope is 5 ms attack, 140 ms decay, sustain 0. */
static double voice_fc(const Voice *V, double fc) {
    if (fc <= 0.0) return 0.0;
    if (V->has_lpenv) {
        double env_abs = fabs(V->lpenv);
        double start = fc;
        double peak = fc * pow(2.0, env_abs);
        double attack, decay, sus, rel, held, at;
        if (V->lpenv < 0.0) {
            double swap = start;
            start = peak;
            peak = swap;
        }
        if (V->lpa > 0.0) {
            attack = V->lpa;
            decay = 0.001;
            sus = 1.0;
            rel = 0.01;
        } else {
            attack = 0.005;
            decay = 0.14;
            sus = 0.0;
            rel = 0.1;
        }
        if (attack < 0.001) attack = 0.001;
        if (V->released) {
            at = V->release_time - V->start_time;
            if (at < 0.0) at = 0.0;
            held = filter_adsr(at, start, peak, attack, decay, sus);
            if (rel < 0.005) rel = 0.005;
            double u = (audio_time - V->release_time) / rel;
            if (u < 0.0) u = 0.0;
            if (u > 1.0) u = 1.0;
            fc = exp_seg(held, start, u);
        } else {
            fc = filter_adsr(V->age, start, peak, attack, decay, sus);
        }
    }
    if (fc < 20.0) fc = 20.0;
    if (fc > 18000.0) fc = 18000.0;
    return fc;
}

static double apply_lpf(Voice *V, double x, double fc) {
    if (fc <= 0.0) return x;
    if (V->lpq > 0.05) {
        double Q = V->lpq;
        if (Q > 24.0) Q = 24.0;
        double w0 = 2.0 * M_PI * fc / SR;
        double cw = cos(w0);
        double sw = sin(w0);
        double alpha = sw / (2.0 * Q);
        double a0 = 1.0 + alpha;
        double b0 = ((1.0 - cw) * 0.5) / a0;
        double b1 = (1.0 - cw) / a0;
        double b2 = b0;
        double a1 = (-2.0 * cw) / a0;
        double a2 = (1.0 - alpha) / a0;
        double y = b0 * x + b1 * V->bx1 + b2 * V->bx2 - a1 * V->by1 - a2 * V->by2;
        if (!isfinite(y)) y = 0.0;
        if (y > 1.5) y = 1.5;
        if (y < -1.5) y = -1.5;
        V->bx2 = V->bx1;
        V->bx1 = x;
        V->by2 = V->by1;
        V->by1 = y;
        return y;
    }
    double coef = 1.0 - exp(-2.0 * M_PI * fc / SR);
    V->lpf_z += coef * (x - V->lpf_z);
    return V->lpf_z;
}

/* Recent triggers. Short hats die before a live-voice poll. */
#define DBG_RING 48
typedef struct {
    char token[24];
    int slot, inst, smp, channels, smplen, orbit, active, released;
    double t, freq, gain, age, gate, att, dec, sus, rel;
    double begin, end, pos, step;
    double cut, q, ft, fc, hcut, hq, hfc, band, bq, bfc, delay, shape;
} DbgRow;

static DbgRow dbg_ring[DBG_RING];
static int dbg_pos;
static int dbg_count;

static void dbg_from_voice(DbgRow *r, const Voice *v, int slot) {
    double gate = v->gate_end - v->start_time;
    memset(r, 0, sizeof(*r));
    memcpy(r->token, v->token, sizeof(r->token));
    r->token[sizeof(r->token) - 1] = 0;
    if (!r->token[0]) r->token[0] = '-';
    r->slot = slot;
    r->inst = v->inst;
    r->smp = v->smp;
    r->channels = v->smp_channels;
    r->smplen = v->smplen;
    r->orbit = v->orbit;
    r->active = v->active;
    r->released = v->released;
    r->t = v->start_time;
    r->freq = v->freq;
    r->gain = v->amp;
    r->age = v->age;
    r->gate = isfinite(gate) && gate > 0 ? gate : 0;
    r->att = v->vatt;
    r->dec = v->vdec;
    r->sus = v->vsus;
    r->rel = v->vrel;
    r->begin = v->smp_begin;
    r->end = v->smp_end;
    r->pos = v->smppos;
    r->step = v->smpstep;
    r->delay = v->delay_send;
    if (v->dsp.control.enabled) {
        const DspParams *p = &v->dsp.control;
        r->cut = p->p[DSP_LPF];
        r->q = p->p[DSP_LPQ];
        r->ft = p->p[DSP_FTYPE];
        r->fc = dsp_filter_frequency(p, 0, v->age, r->gate);
        r->hcut = p->p[DSP_HPF];
        r->hq = p->p[DSP_HPQ];
        r->hfc = dsp_filter_frequency(p, 1, v->age, r->gate);
        r->band = p->p[DSP_BPF];
        r->bq = p->p[DSP_BPQ];
        r->bfc = dsp_filter_frequency(p, 2, v->age, r->gate);
        r->shape = p->p[DSP_SHAPE];
    } else {
        r->cut = v->lpf_hz;
        r->q = v->lpq;
        r->ft = -1;
        r->fc = voice_fc(v, v->lpf_hz);
    }
}

static void dbg_push(const Voice *v, int slot) {
    dbg_from_voice(&dbg_ring[dbg_pos], v, slot);
    dbg_pos = (dbg_pos + 1) % DBG_RING;
    if (dbg_count < DBG_RING) dbg_count++;
}

static size_t dbg_add(char *out, size_t cap, size_t pos, const char *fmt, ...) {
    va_list ap;
    int n;
    if (!out || cap == 0) return 0;
    if (pos >= cap) return cap - 1;
    va_start(ap, fmt);
    n = vsnprintf(out + pos, cap - pos, fmt, ap);
    va_end(ap);
    if (n < 0) {
        out[pos] = 0;
        return pos;
    }
    if ((size_t)n >= cap - pos) return cap - 1;
    return pos + (size_t)n;
}

static size_t dbg_row(char *out, size_t cap, size_t pos, const char *kind, const DbgRow *r) {
    return dbg_add(out, cap, pos,
        "%s%d inst=%s tok=%s freq=%.2f gain=%.3f age=%.3f gate=%.3f "
        "att=%.3f dec=%.3f sus=%.3f rel=%.3f off=%d "
        "smp=%d ch=%d begin=%.3f end=%.3f pos=%.2f len=%d step=%.3f "
        "cut=%.3f q=%.3f ft=%.0f fc=%.2f hcut=%.3f hq=%.3f hfc=%.2f "
        "band=%.3f bq=%.3f bfc=%.2f orb=%d dly=%.3f shape=%.3f at=%.3f\n",
        kind, r->slot, audio_inst_name(r->inst), r->token,
        r->freq, r->gain, r->age, r->gate,
        r->att, r->dec, r->sus, r->rel, r->released,
        r->smp, r->channels, r->begin, r->end, r->pos, r->smplen, r->step,
        r->cut, r->q, r->ft, r->fc, r->hcut, r->hq, r->hfc,
        r->band, r->bq, r->bfc, r->orbit, r->delay, r->shape, r->t);
}

int audio_debug_snapshot(char *out, size_t outlen, int limit) {
    DbgRow live[DBG_RING];
    DbgRow trig[DBG_RING];
    int nlive = 0, ntrig = 0, active = 0, retiring = 0, i;
    size_t pos = 0;
    if (!out || outlen < 2) return -1;
    if (limit < 1) limit = 1;
    if (limit > DBG_RING) limit = DBG_RING;
    out[0] = 0;
    pthread_mutex_lock(&voice_lock);
    for (i = 0; i < MAX_VOICES; i++) {
        if (!voices[i].active) continue;
        active++;
        if (nlive < limit) dbg_from_voice(&live[nlive++], &voices[i], i);
    }
    for (i=MAX_VOICES;i<VOICE_SLOTS;i++) retiring+=voices[i].active!=0;
    ntrig = dbg_count < limit ? dbg_count : limit;
    for (i = 0; i < ntrig; i++) {
        int idx = (dbg_pos - 1 - i + DBG_RING * 2) % DBG_RING;
        trig[i] = dbg_ring[idx];
    }
    pthread_mutex_unlock(&voice_lock);
    pos = dbg_add(out, outlen, pos,
        "t=%.3f playing=%s bpm=%.1f pool=%d/%d retiring=%d/%d\n"
        "fx drive=%.3f cutoff=%.3f delay=%.3f verb=%.3f\n"
        "voices %d showing %d\n",
        audio_time, playing ? "yes" : "no", bpm, active, MAX_VOICES, retiring, MAX_VOICES,
        fx_drive, fx_cutoff, fx_delay, fx_verb, active, nlive);
    for (i = 0; i < nlive; i++) pos = dbg_row(out, outlen, pos, "v", &live[i]);
    pos = dbg_add(out, outlen, pos, "triggers %d\n", ntrig);
    for (i = 0; i < ntrig; i++) pos = dbg_row(out, outlen, pos, "t", &trig[i]);
    return (int)pos;
}

typedef struct {
    NativeSynthState *left, *right;
    const StretchBuffer *stretch;
} VoiceResources;

static VoiceResources voice_resources(const Voice *voice) {
    return (VoiceResources){voice->native_state,voice->native_right,voice->stretch_buffer};
}

/* Match inserting a linear ramp into the source's existing gain automation.
   Oscillator gain is its ADSR; sampled sources have a separate unity cut gain.
   In particular, do not multiply an oscillator envelope by a second fade. */
static VoiceResources retire_voice_locked(int chosen, double incoming_time) {
    int slot=MAX_VOICES;
    for (;slot<VOICE_SLOTS;slot++) if (!voices[slot].active) break;
    if (slot==VOICE_SLOTS) {
        slot=MAX_VOICES;
        for (int i=MAX_VOICES+1;i<VOICE_SLOTS;i++)
            if (voices[i].retire_end<voices[slot].retire_end) slot=i;
        if (retirement_overflow<UINT_MAX) retirement_overflow++;
    }
    VoiceResources displaced=voice_resources(&voices[slot]);
    voices[slot]=voices[chosen];
    Voice *voice=&voices[slot];
    /* A retired graph is always rendered by the scalar path; its former lane
       stays with the source slot until trigger_voice releases it. */
    voice->soa_active=0; voice->soa_lane=-1; voice->soa_pending=0;
    voice->retiring=1;
    active_voice_add(slot);
    voice->retire_end=incoming_time+.25;
    voice->retire_anchor=audio_time; voice->retire_level=1;
    if (!voice->sampled_source && !native_synth_enveloped(voice->native_program)) {
        double gate=fmax(0,voice->gate_end-voice->start_time);
        double attack=fmax(.001,voice->vatt),decay=fmax(0,voice->vdec);
        double sustain=fmax(0,fmin(1,voice->vsus)),release=fmax(.005,voice->vrel);
        double times[]={0,fmin(attack,gate),fmin(attack+decay,gate),gate,gate+release};
        voice->retire_anchor=voice->start_time; voice->retire_level=0;
        for (unsigned i=0;i<sizeof(times)/sizeof(times[0]);i++) {
            double at=voice->start_time+times[i];
            if (at<=voice->retire_end && at>=voice->retire_anchor) {
                voice->retire_anchor=at;
                voice->retire_level=dsp_envelope(times[i],gate,attack,decay,sustain,release);
            }
        }
    }
    return displaced;
}

static double retiring_envelope(const Voice *voice, double envelope) {
    if (!voice->retiring || audio_time<voice->retire_anchor) return envelope;
    double span=voice->retire_end-voice->retire_anchor;
    return span>0 ? voice->retire_level*fmax(0,(voice->retire_end-audio_time)/span) : 0;
}

static double source_cut_gain(const Voice *voice) {
    double cut=voice->cut_pending?fmax(0,fmin(1,1-(audio_time-voice->cut_time)/.01)):1;
    if (!voice->retiring) return cut;
    if (voice->cut_pending && voice->cut_time<=voice->retire_end) {
        if (voice->cut_time+.01<voice->retire_end) return cut;
        if (audio_time<voice->cut_time) return 1;
        return fmax(0,(voice->retire_end-audio_time)/(voice->retire_end-voice->cut_time));
    }
    return retiring_envelope(voice,1);
}

/* A rest or failed source removes an entry without inserting a replacement. */
static int oldest_full_pool_voice(void) {
    int chosen=0;
    for (int i=0;i<MAX_VOICES;i++) {
        if (!voices[i].active) return -1;
        if (voices[i].onset_serial<voices[chosen].onset_serial) chosen=i;
    }
    return chosen;
}

void audio_trigger_event(AudioEvent *ev) {
    if (!playing && !atomic_load(&reference_mode)) return;
    /* Last line before a process or a plugin worker. The generator
       already strips these for a remote slot; this covers any other
       queue path. */
    if (ev->carla_project[0] && !collab_capability_allowed(ev->slot,
            COLLAB_CAP_LV2,ev->carla_project)) {
        collab_consent_request(COLLAB_CAP_LV2,ev->carla_project);
        ev->carla_project[0]=0;
    }
    if (ev->lv2_uri[0] && !collab_capability_allowed(ev->slot,
            COLLAB_CAP_LV2,ev->lv2_uri)) {
        collab_consent_request(COLLAB_CAP_LV2,ev->lv2_uri);
        ev->lv2_uri[0]=0;
        ev->lv2_preset[0]=0;
        ev->lv2_state[0]=0;
        ev->lv2_param_count=0;
        ev->live_lv2=0;
    }
    if (ev->carla_project[0]) {
        char error[128];
        carla_acquire(ev->carla_project,ev->carla_target,error,sizeof(error));
    }
    if (ev->csound_only || ev->osc_only || ev->midi_only) return;
    if (ev->live_lv2==0 && (ev->lv2_param_count>0 || ev->lv2_preset[0] ||
        ev->lv2_state[0]) && ev->lv2_uri[0]) {
        int acquired=live_lv2_acquire(ev->lv2_uri,SR,audio_time_now(),NULL,0);
        if (acquired>=0) ev->live_lv2=acquired+1;
    }
    if (ev->live_lv2 > 0) {
        int slot=ev->live_lv2-1;
        if (ev->lv2_state[0]) live_lv2_state(slot,ev->time,ev->lv2_state);
        if (ev->lv2_preset[0]) live_lv2_preset(slot,ev->time,ev->lv2_preset);
        for (int i=0;i<ev->lv2_param_count;i++)
            live_lv2_control(slot,ev->time,ev->lv2_params[i].name,
                ev->lv2_params[i].value);
        if (ev->control_only) return;
        if (ev->gain <= 0) return;
        int channel=ev->midi_chan>=0?(ev->midi_chan&15):0;
        int note=ev->midi_note;
        if (note<0) {
            double frequency=ev->freq>0?ev->freq:440;
            note=(int)fmax(0,fmin(127,round(69+12*log2(frequency/440))));
        }
        int velocity=(int)fmax(1,fmin(127,round(ev->gain*127)));
        int cc=-1;
        if (ev->dsp.enabled) {
            double cutoff=ev->dsp.p[DSP_LPF];
            if (cutoff>0) {
                double t=log2(fmax(20,fmin(20000,cutoff))/20)/log2(1000);
                cc=(int)fmax(0,fmin(127,round(t*127)));
            }
        }
        double duration=ev->duration>0?ev->duration:0.25;
        live_lv2_note(slot,ev->time,duration,channel,note,velocity,cc,cc);
        return;
    }
    if (ev->eviction_only) {
        VoiceResources previous={0};
        pthread_mutex_lock(&voice_lock);
        if (silent_clock) audio_time=audio_time_now();
        int chosen=oldest_full_pool_voice();
        if (chosen>=0) {
            previous=retire_voice_locked(chosen,ev->time-(ev->stretch>0?.04:0));
            memset(&voices[chosen],0,sizeof(voices[chosen]));
        }
        pthread_mutex_unlock(&voice_lock);
        native_synth_state_free(previous.left); native_synth_state_free(previous.right);
        stretch_release(previous.stretch);
        return;
    }
    if (!ev->control_only) audio_register_orbit(ev->orbit);
    /* Size an orbit's delay line / fallback room network on this (non-callback)
       thread the first time the event needs them, so the per-sample code only
       ever reads buffers that already exist. */
    if (ev->orbit>=0 && ev->orbit<N_ORBITS && ev->dsp.enabled) {
        if (ev->delay_send>0) ensure_orbit_delay(ev->orbit);
        if (ev->dsp.p[DSP_ROOM]>0 && !ev->ir_kernel) ensure_orbit_reverb(ev->orbit);
    }
    if (ev->dsp.enabled && ev->duck_mask) for (int o=0;o<N_ORBITS;o++) if (ev->duck_mask&(1u<<o)) {
        if (!audio_prepare_duck_timer(o,ev->time)) return;
        break;
    }
    AudioEvent prepared_event;
    if (!ev->delay_prepared || !ev->room_prepared) {
        prepared_event=*ev; ev=&prepared_event;
        if (!audio_prepare_delay(ev)) log_console("delay: invalid event or pending control capacity exceeded");
        audio_prepare_room(ev);
    }
    pthread_mutex_lock(&voice_lock);
    if (silent_clock) audio_time=audio_time_now();
    int controls_ready=schedule_duck_locked(ev);
    pthread_mutex_unlock(&voice_lock);
    if (!controls_ready) log_console("duck: pending control capacity exceeded");
    if (ev->control_only) return;
    if (ev->inst==INST_ADDITIVE && !ev->dsp.periodic && !dsp_prepare_periodic(&ev->dsp)) {
        log_console("oscillator: periodic-wave preparation/cache limit exceeded"); return;
    }
    if (!ev->dsp.source_noise) {
        int color=ev->inst==INST_NOISE?0:ev->inst==INST_PINK?1:ev->inst==INST_BROWN?2:-1;
        if (color<0 && ev->dsp.noise_mix>0 && (ev->inst==INST_SINE || ev->inst==INST_SAW ||
            ev->inst==INST_TRI || ev->inst==INST_SQUARE || ev->inst==INST_ADDITIVE)) color=1;
        if (color>=0 && !(ev->dsp.source_noise=dsp_prepare_noise(color))) {
            log_console("oscillator: noise-buffer allocation failed"); return;
        }
    }
    if (ev->dsp.enabled && !dsp_prepare_fm(&ev->dsp)) {
        log_console("oscillator: FM noise-buffer allocation failed"); return;
    }
    NativeSynthState *prepared=ev->native_synth?native_synth_state_new(ev->native_synth):NULL;
    if (ev->native_synth && !prepared) {
        NativeSynthState *retired[VOICE_SLOTS*2]; int count=0;
        pthread_mutex_lock(&voice_lock);
        for (int i=0;i<VOICE_SLOTS;i++) if (!voices[i].active && voices[i].native_state) {
            retired[count++]=voices[i].native_state; voices[i].native_state=NULL;
            if (voices[i].native_right) { retired[count++]=voices[i].native_right; voices[i].native_right=NULL; }
        }
        pthread_mutex_unlock(&voice_lock);
        for (int i=0;i<count;i++) native_synth_state_free(retired[i]);
        prepared=native_synth_state_new(ev->native_synth);
    }
    if (ev->native_synth && !prepared) { log_console("native synth: state memory budget exceeded"); return; }
    pthread_mutex_lock(&voice_lock);    // find free voice
    int chosen = -1;
    for (int i = 0; i < MAX_VOICES; i++) {
        if (!voices[i].active) { chosen = i; break; }
    }
    if (chosen < 0) {
        /* Superdough's source Map evicts in insertion order, independently of
           gain and target time. Future notes can arrive out of time order. */
        chosen = 0;
        for (int i = 1; i < MAX_VOICES; i++) {
            if (voices[i].onset_serial < voices[chosen].onset_serial) {
                chosen = i;
            }
        }
    }
    /* Superdough applies the vocoder's 40 ms preroll before pool eviction. */
    double source_time=ev->time-(ev->stretch>0?.04:0);
    soa_bank_sync_one(&voices[chosen]);
    VoiceResources previous=voices[chosen].active?retire_voice_locked(chosen,source_time):voice_resources(&voices[chosen]);
    trigger_voice(&voices[chosen], ev);
    if (voices[chosen].active)
        prep_profile_event(PREP_RESERVED_SOURCE,ev->time,audio_time_now());
    prepare_source_cut(&voices[chosen]);
    voices[chosen].native_state=prepared;
    dbg_push(&voices[chosen], chosen);
    pthread_mutex_unlock(&voice_lock);
    native_synth_state_free(previous.left);
    native_synth_state_free(previous.right);
    stretch_release(previous.stretch);
}

typedef struct {
    double left, right, delay_l, delay_r, room_l, room_r, room_size;
    double fx_room_l, fx_room_r, fx_room_ratio, fx_room_weight;
    int fx_room;
} VoiceMix;

/* Named-target dry taps. The default bus keeps its exact operation order;
   these accumulators are written in parallel and consumed by extra streams. */
static double target_dry_l[AUDIO_OUTPUT_NAMED_MAX+1], target_dry_r[AUDIO_OUTPUT_NAMED_MAX+1];
float *out_target_buffers[AUDIO_OUTPUT_NAMED_MAX+1];

static void target_add(int target, double l, double r) {
    if (target>0 && target<=AUDIO_OUTPUT_NAMED_MAX) {
        target_dry_l[target]+=l; target_dry_r[target]+=r;
    }
}

/* Pattern FX room sends a mono left feed plus the source channel ratio. The
   deployed player scales that feed with the source pan; measured factors are
   1.423 at center, 1.86 at half pan and 2.012 at full pan. */
static double fx_room_gain(const Voice *v) {
    if (!v->has_pan) return 1;
    double p=fabs(v->pan);
    if (p>1) p=1;
    return 1.423 + 1.159*p - .57*p*p;
}

static void mix_fx_room(VoiceMix *mix, double l, double r, double room,
                        double room_size, double gain) {
    double left=l*room*gain;
    mix->fx_room_l += left;
    mix->fx_room_r += r*room*gain;
    mix->fx_room=1;
    if (room>0) mix->room_size=room_size;
    double weight=fabs(left);
    if (weight>0) {
        double ratio=l!=0?r/l:0;
        if (mix->fx_room_weight>0)
            mix->fx_room_ratio=(mix->fx_room_ratio*mix->fx_room_weight+
                ratio*weight)/(mix->fx_room_weight+weight);
        else mix->fx_room_ratio=ratio;
        mix->fx_room_weight+=weight;
    }
}

/* Post-source pattern FX stage chain. Source pan is applied first, then the
   stages replay in the order recorded from FX(...). Pan follows WebAudio's
   stereo panner law: a mono signal uses equal-power mono gains; a signal that
   is already stereo uses the StereoPanner cross-feed law. */
static double fx_soft(double x,double t) { return tanh(x*(1+t)); }
static double fx_scurve(double x,double t) {
    return (1+t)*x/(1+t*fabs(x));
}
static double fx_fold(double x,double t) {
    double n=(1+.5*t)*x;
    double a=fmod(n+1,4); if (a<0) a+=4;
    return 1-fabs(a-2);
}
static double fx_diode_asym(double x,double t,int asym) {
    double a=1+2*t;
    double l=log1p(t);
    double offset=.07*(l/(1+l));
    double c=fx_soft(x+offset,2*t);
    double d=fx_soft(asym?offset:-x+offset,2*t);
    double i=1/cosh(a*offset);
    double r=i*i;
    double u=fmax(1e-8,(asym?1:2)*a*r);
    return fx_soft((c-d)/u,t);
}
static double fx_cubic(double x,double t) {
    double l=log1p(t), n=l/(1+l);
    double a=(x-n/3*x*x*x)/(1-n/3);
    return fx_soft(a,t);
}
static double fx_chebyshev(double x,double t) {
    double n=10*log1p(t);
    double a=1,s=x,o,c=0;
    for (int d=1;d<64;d++) {
        if (d<2) { c+=d==0?a:s; continue; }
        o=2*x*a-s; s=a; a=o;
        if (d%2==0) c+=fmin(1.3*n/d,2)*o;
    }
    return fx_soft(c,n/20);
}

static void route_voice_fx(Voice *v, double l, double r, VoiceMix *mix) {
    /* The deployed chain is source -> stage gain -> effect -> main gain.
       Source paths arrive with the event gain already folded in, so undo it
       for the nonlinear stages and restore it after the chain. */
    double amp=v->amp;
    double chain=v->fx_chain_gain>0?v->fx_chain_gain:1;
    double left_in, right_in;
    if (v->fx_chain_folded) {
        /* Source DSP voices already carry the chain gains in the event gain. */
        left_in=l;
        right_in=r;
    } else if (amp != 0) {
        left_in=l*chain/amp;
        right_in=r*chain/amp;
    } else {
        left_in=0;
        right_in=0;
    }
    int stereo=v->route_fx_stereo;
    for (int i=0;i<v->fx_stage_count;i++) {
        const AudioFxStage *stage=&v->fx_stages[i];
        if (stage->type==AUDIO_FX_PAN) {
            double pan=fmax(-1,fmin(1,stage->a));
            if (!stereo) {
                double theta=(pan+1)*M_PI/4;
                double next_l=left_in*cos(theta);
                double next_r=right_in*sin(theta);
                left_in=next_l; right_in=next_r; stereo=1;
            } else if (pan<=0) {
                double c=cos((pan+1)*M_PI/2), s=sin((pan+1)*M_PI/2);
                double next_l=left_in+right_in*c;
                double next_r=right_in*s;
                left_in=next_l; right_in=next_r;
            } else {
                double c=cos(pan*M_PI/2), s=sin(pan*M_PI/2);
                double next_l=left_in*c;
                double next_r=right_in+left_in*s;
                left_in=next_l; right_in=next_r;
            }
            continue;
        }
        if (stage->type==AUDIO_FX_LPF || stage->type==AUDIO_FX_HPF ||
            stage->type==AUDIO_FX_BPF) {
            left_in=dsp_biquad_process(&v->fx_filters[0][i],left_in);
            right_in=dsp_biquad_process(&v->fx_filters[1][i],right_in);
        } else if (stage->type==AUDIO_FX_SHAPE) {
            double shape=fmax(0,fmin(.99,stage->a));
            double k=2*shape, volume=stage->b;
            left_in=(1+k)*left_in/(1+k*fabs(left_in))*volume;
            right_in=(1+k)*right_in/(1+k*fabs(right_in))*volume;
        } else if (stage->type==AUDIO_FX_DISTORT) {
            double drive=fmax(0,fmin(100,stage->a));
            double t=expm1(drive);
            double volume=fmax(.001,fmin(1,stage->b));
            switch (stage->variant) {
            case 0:
                left_in=fx_soft(left_in,t)*volume;
                right_in=fx_soft(right_in,t)*volume;
                break;
            case 1:
                left_in=fx_fold(left_in,t)*volume;
                right_in=fx_fold(right_in,t)*volume;
                break;
            case 2:
                left_in=fmax(-1,fmin(1,(1+t)*left_in))*volume;
                right_in=fmax(-1,fmin(1,(1+t)*right_in))*volume;
                break;
            case 3:
                left_in=sin(M_PI/2*fx_fold(left_in,t))*volume;
                right_in=sin(M_PI/2*fx_fold(right_in,t))*volume;
                break;
            case 4:
                left_in=fx_chebyshev(left_in,t)*volume;
                right_in=fx_chebyshev(right_in,t)*volume;
                break;
            case 5:
                left_in=fx_scurve(left_in,t)*volume;
                right_in=fx_scurve(right_in,t)*volume;
                break;
            case 6:
                left_in=fx_diode_asym(left_in,t,0)*volume;
                right_in=fx_diode_asym(right_in,t,0)*volume;
                break;
            case 7:
                left_in=fx_diode_asym(left_in,t,1)*volume;
                right_in=fx_diode_asym(right_in,t,1)*volume;
                break;
            case 8:
                left_in=fx_cubic(left_in,t)*volume;
                right_in=fx_cubic(right_in,t)*volume;
                break;
            default:
                left_in=((1+t)*left_in/(1+t*fabs(left_in)))*volume;
                right_in=((1+t)*right_in/(1+t*fabs(right_in)))*volume;
                break;
            }
        }
    }
    double ll=v->route_ll, lr=v->route_lr;
    double rl=v->route_rl, rr=v->route_rr;
    if (!v->fx_chain_folded) {
        left_in *= amp;
        right_in *= amp;
    }
    if (stereo && v->has_pan) {
        double pan=fmax(-1,fmin(1,v->pan));
        if (pan<=0) {
            ll=1; lr=cos((pan+1)*M_PI/2); rl=0; rr=sin((pan+1)*M_PI/2);
        } else {
            ll=cos(pan*M_PI/2); lr=0; rl=sin(pan*M_PI/2); rr=1;
        }
    }
    double base_l, base_r;
    if (lr == 0 && rl == 0) {
        base_l = left_in * ll;
        base_r = right_in * rr;
    } else {
        base_l = left_in * ll + right_in * lr;
        base_r = left_in * rl + right_in * rr;
    }
    double left=v->route_left, right=v->route_right;
    if (!v->route_side_one) { base_l*=left; base_r*=right; }
    double dry=v->route_dry;
    double delay_use=v->route_delay+v->dsp.control.gen_lfo[GEN_DELAY];
    unsigned scope_mask=v->scope_mask;
    for (int i=0;scope_mask;i++,scope_mask>>=1)
        if ((scope_mask&1u) && v->scope_generation==pattern_scope_generation[i])
            pattern_scope_frame[i]+=(base_l+base_r)*dry*.5;
    if (v->analyser_id>0 && v->analyser_id<=N_ANALYSERS &&
        v->scope_generation==analyser_generation[v->analyser_id-1])
        analyser_frame[v->analyser_id-1]+=(base_l+base_r)*dry*.5;
    target_add(v->out_target,base_l*dry,base_r*dry);
    if (v->out_target>0) return;
    mix->left += base_l*dry; mix->right += base_r*dry;
    mix->delay_l += base_l*delay_use;
    mix->delay_r += base_r*delay_use;
    if (v->route_dsp) {
        double room=v->route_room+v->dsp.control.gen_lfo[GEN_ROOM];
        if (v->fx_room_present && v->route_room > 0) {
            mix_fx_room(mix,base_l,base_r,room,v->route_room_size,
                fx_room_gain(v));
        } else {
            mix->room_l += base_l*room; mix->room_r += base_r*room;
            if (v->route_room > 0) mix->room_size=v->route_room_size;
        }
    }
}

static void route_voice_impl(Voice *v, double l, double r, VoiceMix *mix) {
    /* Routing inputs are frozen at note-on. Directly constructed voices
       (internal tests) start with route_cached == 0. */
    if (!v->route_cached) cache_routing(v);
    /* Source transport may shorten note_off_time. The outer release node
       keeps the original hap and raw-release anchors instead. */
    if (v->graph_end>v->graph_fade_start && audio_time>v->graph_fade_start) {
        double span=v->graph_end-v->graph_fade_start;
        double fade=fmax(0,(v->graph_end-audio_time)/span);
        l*=fade; r*=fade;
    }
    if (v->fx_stage_count>0 ||
        (v->fx_chain_gain>0 && v->fx_chain_gain!=1)) {
        route_voice_fx(v,l,r,mix);
        return;
    }
    if (block_staging && v>=voices && v<voices+VOICE_SLOTS &&
        block_frame<RENDER_BLOCK_FRAMES) {
        unsigned slot=(unsigned)(v-voices);
        block_input_l[slot][block_frame]=l;
        block_input_r[slot][block_frame]=r;
        block_staged[slot][block_frame]=1;
        return;
    }
    /* Pan law and send constants are frozen at note-on; the multiplication
       order below is identical to the original per-sample calculation.
       Generic voice LFOs on dry/delay/room ride the per-sample offsets
       below (voice slots bypass the SoA lanes, so only these scalar and
       SIMD mix paths need them). */
    double in_l = l, in_r = r;
    double delay_use = v->route_delay + v->dsp.control.gen_lfo[GEN_DELAY];
    double room_use = v->route_room + v->dsp.control.gen_lfo[GEN_ROOM];
#if defined(__SSE2__)
    /* Left and right are adjacent doubles and use the same pan/send math.
       Per-lane operations match the scalar path exactly; no cross-lane sum
       occurs. Scope and named-target voices stay on the scalar path. */
    if (v->scope_mask == 0 && v->out_target == 0 && v->analyser_id == 0) {
        __m128d in = _mm_set_pd(in_r,in_l);
        __m128d routed;
        if (v->route_lr == 0 && v->route_rl == 0)
            routed = _mm_mul_pd(in,_mm_set_pd(v->route_rr,v->route_ll));
        else
            routed = _mm_add_pd(
                _mm_mul_pd(_mm_set1_pd(in_l),
                    _mm_set_pd(v->route_rl,v->route_ll)),
                _mm_mul_pd(_mm_set1_pd(in_r),
                    _mm_set_pd(v->route_rr,v->route_lr)));
        __m128d side=_mm_set_pd(v->route_right,v->route_left);
        __m128d base=routed;
        if (!v->route_side_one) base=_mm_mul_pd(base,side);
        __m128d dry=v->route_dry==1?base:
            _mm_mul_pd(base,_mm_set1_pd(v->route_dry));
        _mm_storeu_pd(&mix->left,
            _mm_add_pd(_mm_loadu_pd(&mix->left),dry));
        __m128d delayed=_mm_mul_pd(base,_mm_set1_pd(delay_use));
        _mm_storeu_pd(&mix->delay_l,
            _mm_add_pd(_mm_loadu_pd(&mix->delay_l),delayed));
        if (v->route_dsp) {
            double room=room_use;
            __m128d roomed=_mm_mul_pd(base,_mm_set1_pd(room));
            if (v->fx_room_present && v->route_room > 0) {
                double pair[2];
                _mm_storeu_pd(pair,base);
                mix_fx_room(mix,pair[0],pair[1],room,v->route_room_size,
                    fx_room_gain(v));
            } else {
                _mm_storeu_pd(&mix->room_l,
                    _mm_add_pd(_mm_loadu_pd(&mix->room_l),roomed));
                if (v->route_room > 0) mix->room_size=v->route_room_size;
            }
        }
        return;
    }
#endif
    if (v->route_lr == 0 && v->route_rl == 0) {
        l = in_l * v->route_ll; r = in_r * v->route_rr;
    } else {
        l = in_l * v->route_ll + in_r * v->route_lr;
        r = in_l * v->route_rl + in_r * v->route_rr;
    }
    double left = v->route_left, right = v->route_right;
    double dry = v->route_dry;
    unsigned scope_mask = v->scope_mask;
    for (int i = 0; scope_mask; i++, scope_mask >>= 1) if ((scope_mask&1u) && v->scope_generation == pattern_scope_generation[i])
        pattern_scope_frame[i] += (l*left+r*right)*dry*.5;
    if (v->analyser_id>0 && v->analyser_id<=N_ANALYSERS &&
        v->scope_generation == analyser_generation[v->analyser_id-1])
        analyser_frame[v->analyser_id-1] += (l*left+r*right)*dry*.5;
    target_add(v->out_target,l*left*dry,r*right*dry);
    /* Named targets bypass the shared orbit/effect bus entirely; their dry
       source is carried by the target buffer, never by the default stream. */
    if (v->out_target>0) return;
    mix->left += l*left*v->route_dry; mix->right += r*right*v->route_dry;
    mix->delay_l += l*left*delay_use;
    mix->delay_r += r*right*delay_use;
    if (v->route_dsp) {
        double room = room_use;
        if (v->fx_room_present && v->route_room > 0) {
            mix_fx_room(mix,l*left,r*right,room,v->route_room_size,
                fx_room_gain(v));
        } else {
            mix->room_l += l*left*room; mix->room_r += r*right*room;
            if (v->route_room > 0) mix->room_size = v->route_room_size;
        }
    }
}
#ifdef TOMPOUCE_RENDER_PROFILE
static void route_voice(Voice *v, double l, double r, VoiceMix *mix) {
    unsigned long long started=audio_cycles();
    route_voice_impl(v,l,r,mix);
    atomic_fetch_add(&route_calls,1);
    atomic_fetch_add(&route_cycles,audio_cycles()-started);
}
#else
#define route_voice route_voice_impl
#endif

static void transient_set_gain(Voice *v, double g) {
    /* The deployed transient node sits before the voice gain; native folds
       that gain into the DSP input, so the divisor travels alongside. */
    v->dsp.control.transient_gain = g;
    v->dsp_right.control.transient_gain = g;
}

/* Worklet input is the enveloped source, before event gain and native effects.
   One graph reads the first input channel and supplies both output channels. */
static void mix_graph_effect(Voice *v,double left,double right,VoiceMix *mix) {
    double gate=v->gate_end-v->start_time;
    native_synth_process(v->native_state,audio_time,v->graph_gate_end-v->start_time,
                         v->freq,v->start_time,left,right,&left,&right);
    transient_set_gain(v,v->amp);
    left=dsp_process(&v->dsp,left*v->amp,v->age,gate);
    right=dsp_process(&v->dsp_right,right*v->amp,v->age,gate);
    route_voice(v,left,right,mix);
}

static void mix_voice(Voice *v, double sample, VoiceMix *mix) {
    if (native_synth_effect(v->native_program)) {
        /* Legacy procedural drums arrive with event gain already applied. */
        double input=v->amp!=0?sample/v->amp:0;
        mix_graph_effect(v,input,input,mix); return;
    }
    if (v->dsp.control.enabled)
        sample = dsp_process(&v->dsp,sample,v->age,v->gate_end-v->start_time);
    route_voice(v,sample,sample,mix);
}

static void mix_supersaw(Voice *v, double amplitude, VoiceMix *mix) {
    double left=v->dsp.supersaw_l*amplitude;
    double right=v->dsp.supersaw_r*amplitude;
    if (v->dsp.control.enabled) {
        double age = v->age, gate = v->gate_end-v->start_time;
        double fl,fr;
        if (v->stereo_filter_type>=0 &&
            dsp_stereo_filter_step(&v->dsp,&v->dsp_right,&v->stereo_filter,
                v->stereo_filter_type,left,right,age,gate,&fl,&fr)) {
            left=fl; right=fr;
        } else {
            left = dsp_process(&v->dsp,left,age,gate);
            right = dsp_process(&v->dsp_right,right,age,gate);
        }
    }
    route_voice(v,left,right,mix);
}

static int voice_has_effect_tail(const Voice *v) {
    const double *p=v->dsp.control.p;
    return v->dsp.control.enabled && (native_synth_effect(v->native_program) ||
        p[DSP_LPF]>0 || p[DSP_HPF]>0 || p[DSP_BPF]>0 || p[DSP_VOWEL]>=0 ||
        p[DSP_PHASER]>0 || p[DSP_CHORUS]>0 || p[DSP_COARSE]>1);
}

static int ensure_orbit_delay(int orbit) {
    if (orbit < 0 || orbit >= N_ORBITS) return 0;
    if (!dbuf[orbit]) {
        /* Interleaved L/R frames: frame i is [2*i], [2*i+1]. */
        dbuf[orbit] = calloc(2*ORBIT_DELAY,sizeof(*dbuf[orbit]));
        if (!dbuf[orbit]) return 0;
    }
    if (!feedback_quantum[orbit]) {
        /* Interleaved L/R feedback slots for the 128-frame quantum ring. */
        feedback_quantum[orbit] = calloc(2*128,sizeof(*feedback_quantum[orbit]));
        if (!feedback_quantum[orbit]) return 0;
    }
    return 1;
}

static int ensure_orbit_reverb(int orbit) {
    if (orbit < 0 || orbit >= N_ORBITS) return 0;
    if (!comb[orbit]) {
        comb[orbit] = calloc(2*4*16384,sizeof(*comb[orbit]));
        if (!comb[orbit]) return 0;
    }
    if (!allpass[orbit]) {
        allpass[orbit] = calloc(2*2*2048,sizeof(*allpass[orbit]));
        if (!allpass[orbit]) return 0;
    }
    return 1;
}

static void native_reverb(int orbit, VoiceMix *mix) {
    static unsigned pos[N_ORBITS], ap_pos[N_ORBITS];
    static double size[N_ORBITS];
    static int fx_mode[N_ORBITS];
    static double fx_ratio[N_ORBITS];
    const int lengths[] = {1116,1188,1277,1356};
    if (orbit < 0 || orbit >= N_ORBITS || !mix) return;
    unsigned long long revision=atomic_load(&ir_revision[orbit]);
    if (!(revision&1) && atomic_load(&pending_room_state[orbit])) {
        RoomState *room=atomic_exchange(&pending_room_state[orbit],NULL);
        if (room) {
            ConvState previous=convolvers[orbit];
            convolvers[orbit]=room->state;
            room->state=previous;
            rendered_ir_revision[orbit]=room->revision;
            unsigned write=atomic_load(&retired_rooms[orbit].write);
            retired_rooms[orbit].slots[write%2]=room;
            atomic_store(&retired_rooms[orbit].write,write+1);
        }
    }
    const ConvKernel *kernel=convolvers[orbit].kernel;
    if (kernel) {
        double left, right;
        int stereo=kernel->channels!=1 ||
            native_synth_quantum_time(audio_time)<room_stereo_until[orbit];
        if (mix->fx_room) {
            fx_mode[orbit]=1;
            fx_ratio[orbit]=mix->fx_room_weight>0?mix->fx_room_ratio:1;
        } else if (mix->room_l!=0 || mix->room_r!=0) {
            fx_mode[orbit]=0;
        }
        if (fx_mode[orbit]) {
            double input=mix->fx_room?mix->fx_room_l:0;
            convolution_process_input(&convolvers[orbit],input,0,0,&left,&right);
            right=left*fx_ratio[orbit];
            if (!mix->fx_room && convolvers[orbit].remaining==0)
                fx_mode[orbit]=0;
        } else {
            convolution_process_input(&convolvers[orbit],mix->room_l,
                mix->room_r,stereo,&left,&right);
        }
        mix->left += left; mix->right += right;
        return;
    }
    /* A WebAudio convolver with no completed buffer has no wet output. */
    if (atomic_load(&prepared_rooms)&(1u<<orbit)) return;
    /* Never-used orbit: no room send has ever reached it and no size was set,
       so the fallback network has only ever seen zero input and its buffers
       are still exactly zero. Skipping is bit-identical and avoids running
       twelve idle reverbs. */
    if (mix->room_size < 0 && size[orbit] == 0 && mix->room_l == 0 && mix->room_r == 0) return;
    /* Sized on the preparation path; never grown here. */
    if (!comb[orbit] || !allpass[orbit]) return;
    if (mix->room_size >= 0) size[orbit] = mix->room_size;
    else if (size[orbit] == 0) size[orbit] = 1;
    for (int ch = 0; ch < 2; ch++) {
        double input = ch ? mix->room_r : mix->room_l, wet = 0;
        for (int k = 0; k < 4; k++) {
            int delay = (int)(lengths[k]*(.25+size[orbit]*.75)) + ch*23;
            if (delay > 16383) delay = 16383;
            unsigned read = (pos[orbit]-(unsigned)delay)&16383;
            float *line = comb[orbit]+((size_t)ch*4+k)*16384;
            double sample = line[read];
            line[pos[orbit]&16383] = (float)tanh(input+sample*.84);
            wet += sample*.25;
        }
        for (int k = 0; k < 2; k++) {
            unsigned read = (ap_pos[orbit]-(unsigned)(k ? 441 : 556))&2047;
            float *line = allpass[orbit]+((size_t)ch*2+k)*2048;
            double sample = line[read];
            line[ap_pos[orbit]&2047] = (float)(wet+sample*.5);
            wet = sample-wet*.5;
        }
        if (ch) mix->right += wet*.4; else mix->left += wet*.4;
    }
    pos[orbit]++; ap_pos[orbit]++;
}

/* Shared orbit DJF (two-pole DJ filter): filters the whole orbit mix
   after delay/reverb returns, like the deployed node between the orbit
   summing node and its output. The worklet reads its value input's first
   sample per block, so the latched block-start value drives the type and
   cutoff; the center dead zone passes audio through with frozen state. */
static void orbit_djf_process(int orbit, VoiceMix *mix) {
    if (orbit < 0 || orbit >= N_ORBITS || !mix) return;
    if (!orbit_djf_on[orbit]) return;
    double v = orbit_djf[orbit] + orbit_djf_latched[orbit];
    if (v < 0) v = 0;
    else if (v > 1) v = 1;
    int type = 0; /* 0 bypass, 1 lowpass, 2 highpass */
    double cutoff = 0;
    if (v > 0.51) {
        type = 2;
        cutoff = pow((v - 0.5) * 2 * 11, 4);
    } else if (v < 0.49) {
        type = 1;
        cutoff = pow(v * 2 * 11, 4);
    } else return;
    if (cutoff < 0) cutoff = 0;
    if (cutoff > SR * .5 - 1) cutoff = SR * .5 - 1;
    double c = 2 * sin(cutoff * M_PI / SR);
    if (c < 0) c = 0;
    else if (c > 1.14) c = 1.14;
    double r = pow(.5, 8 * .1 + 1);
    double mrc = 1 - r * c;
    double in_l = mix->left, in_r = mix->right, out_l, out_r;
    double s0 = djf_s0[orbit][0], s1 = djf_s1[orbit][0];
    double ns0 = mrc * s0 - c * s1 + c * in_l;
    double ns1 = mrc * s1 + c * ns0;
    djf_s0[orbit][0] = ns0; djf_s1[orbit][0] = ns1;
    out_l = type == 1 ? ns1 : in_l - ns1;
    s0 = djf_s0[orbit][1]; s1 = djf_s1[orbit][1];
    ns0 = mrc * s0 - c * s1 + c * in_r;
    ns1 = mrc * s1 + c * ns0;
    djf_s0[orbit][1] = ns0; djf_s1[orbit][1] = ns1;
    out_r = type == 1 ? ns1 : in_r - ns1;
    mix->left = out_l;
    mix->right = out_r;
}

/* Event sends stay on their orbit. The TUI fx delay is a separate master line. */
static void orbit_delay(int orbit, VoiceMix *mix) {
    static int dpos[N_ORBITS];
    static unsigned feedback_pos[N_ORBITS];
    static int used[N_ORBITS];
    if (orbit < 0 || orbit >= N_ORBITS || !mix) return;
    /* An orbit that has never carried a delay send has an all-zero line and
       an all-zero feedback quantum, so its echo is exactly zero. Skipping is
       bit-identical; the first non-zero send starts normal processing, whose
       silent history is zeros either way. */
    if (!used[orbit]) {
        if (mix->delay_l == 0 && mix->delay_r == 0) return;
        used[orbit] = 1;
    }
    if (!dbuf[orbit] || !feedback_quantum[orbit]) return;
    double b = effect_bpm;
    double dt = orbit_dt[orbit] >= 0 ? orbit_dt[orbit] : (0.75 * 60.0 / b);
    double fb = orbit_fb[orbit] >= 0 ? orbit_fb[orbit] : 0.5;
    double maximum_fb=web_delay_created[orbit]?(float).98:.98;
    if (fb > maximum_fb) fb = maximum_fb;
    if (fb < 0) fb = 0;
    if (dt > 1.99) dt = 1.99;
    if (!web_delay_created[orbit] && dt < 1.0 / SR) dt = 1.0 / SR;
    /* Generic delaytime/delayfeedback LFOs sum onto the shared line like
       the deployed AudioParam inputs. DelayNode.delayTime clamps to
       [0, maxDelayTime=1]; feedback gain sums unclamped. */
    double lfo_dt = orbit_lfo_dt[orbit], lfo_fb = orbit_lfo_fb[orbit];
    dt += lfo_dt;
    fb += lfo_fb;
    if (lfo_dt != 0 || lfo_fb != 0) {
        if (dt > 1) dt = 1;
        if (dt < 0) dt = 0;
    }
    double frames=web_delay_created[orbit]?(float)((float)dt*(float)SR):dt*SR;
    int dl = (int)frames;
    if (dl < (web_delay_created[orbit]?0:1)) dl = web_delay_created[orbit]?0:1;
    if (dl >= ORBIT_DELAY) dl = ORBIT_DELAY - 1;
    unsigned fp=feedback_pos[orbit];
    int rp = dpos[orbit] - dl;
    if (rp < 0) rp += ORBIT_DELAY;
    int previous=rp?rp-1:ORBIT_DELAY-1;
    float fraction=(float)(frames-dl);
    double de_l=0, de_r=0;
    dsp_delay2(dbuf[orbit],feedback_quantum[orbit],(unsigned)dpos[orbit],
        (unsigned)rp,(unsigned)previous,fp,web_delay_created[orbit],
        fraction,mix->delay_l,mix->delay_r,fb,&de_l,&de_r);
    feedback_pos[orbit]=(fp+1)&127;
    if (++dpos[orbit] >= ORBIT_DELAY) dpos[orbit] = 0;
    mix->left += de_l;
    mix->right += de_r;
}

/* Superdough wavetable-oscillator-processor parity. Positions scan 2048-frame
   tables; the site interpolates between frames and warps phase per sample. */
static double wt_wrap(double x) { return x - floor(x); }
static double wt_clamp(double x, double lo, double hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}
static unsigned wt_hash(unsigned x) {
    x = x + 2127912214u + (x << 12);
    x = x ^ 3345072700u ^ (x >> 19);
    x = x + 374761393u + (x << 5);
    x = (x + 3550635116u) ^ (x << 9);
    x = x + 4251993797u + (x << 3);
    x = x ^ 3042594569u ^ (x >> 16);
    return x;
}
static double wt_hash_unit(double x) {
    double base = floor(x), fraction = x - base;
    double a = (wt_hash((unsigned)(long long)base) >> 8) / 16777216.0;
    double b = (wt_hash((unsigned)(long long)base + 1u) >> 8) / 16777216.0;
    return a + (b - a) * fraction;
}
static double wt_brownian(double x) {
    double scale = .5, sum = 0, total = 0, harmonic = 1;
    for (int octave = 0; octave < 4; octave++) {
        sum += scale * wt_hash_unit(x * harmonic);
        total += scale;
        scale *= .5;
        harmonic *= 2;
    }
    return sum / total * 2 - 1;
}
static int wt_next_prime(int n) {
    if (n < 2) return 2;
    if ((n & 1) == 0) n++;
    for (;; n += 2) {
        int prime = 1;
        for (int d = 3; d * d <= n; d += 2)
            if (n % d == 0) { prime = 0; break; }
        if (prime) return n;
    }
}
static unsigned wt_reverse_bits(unsigned value, int bits) {
    unsigned reversed = 0;
    for (int i = 0; i < bits; i++) {
        reversed = (reversed << 1) | (value & 1u);
        value >>= 1;
    }
    return reversed;
}
static double wt_bits(double t, double low, double high) {
    double exponent = high + (low - high) * t;
    return round(pow(2, exponent));
}
static double wt_warp_phase(double t, double amount, int mode) {
    switch (mode) {
    case 1: { /* ASYM */
        double pivot = .01 + .99 * amount;
        return t < pivot ? .5 * t / pivot : .5 + .5 * (t - pivot) / (1 - pivot);
    }
    case 2: { /* MIRROR */
        double asym = t < .01 + .99 * amount ? .5 * t / (.01 + .99 * amount)
            : .5 + .5 * (t - .01 - .99 * amount) / (1 - .01 - .99 * amount);
        return 1 - fabs(2 * asym - 1);
    }
    case 3: /* BENDP */
        return pow(t, 1 + 3 * amount);
    case 4: /* BENDM */
        return pow(t, 1 / (1 + 3 * amount));
    case 5: /* BENDMP */
        return amount < .5 ? wt_warp_phase(t, 1 - 2 * amount, 3)
                           : wt_warp_phase(t, 2 * amount - 1, 4);
    case 6: /* SYNC */
        return fmod(t * pow(16, amount * amount), 1);
    case 7: { /* QUANT */
        double steps = wt_bits(amount, 2, 12);
        return round(t * steps) / steps;
    }
    case 8: { /* FOLD */
        double folds = 1 + fmax(1, round(7 * amount));
        return fabs((folds * t - floor(folds * t)) - .5) * 2;
    }
    case 9: { /* PWM */
        double pivot = wt_clamp(.5 + .49 * (2 * amount - 1), 0, 1);
        return t < pivot ? t / pivot * .5 : .5 + (t - pivot) / (1 - pivot) * .5;
    }
    case 10: /* ORBIT */
        return wt_wrap(t + .5 * amount * sin(2 * M_PI * 3 * t));
    case 11: { /* SPIN */
        double steps = wt_bits(amount, 1, 6);
        return wt_wrap(t + .5 * amount * sin(2 * M_PI * steps * t));
    }
    case 12: /* CHAOS */
        return wt_clamp((1 - amount) * t + amount * (3.7 + .3 * amount) * t * (1 - t), 0, 1);
    case 13: { /* PRIMES */
        double steps = wt_next_prime((int)wt_bits(amount, 3, 12));
        return round(t * steps) / steps;
    }
    case 14: { /* BINARY */
        double exponent = 12 + (3 - 12) * amount;
        int bits = (int)lround(exponent);
        unsigned steps = 1u << bits;
        return wt_reverse_bits((unsigned)lround(t * steps), bits) / (double)steps;
    }
    case 15: /* BROWNIAN */
        return wt_wrap(t + .25 * amount * wt_brownian(64 * t));
    case 16: { /* RECIPROCAL */
        double amount2 = 2 + 4 * amount, near = t * amount2, far = t + (1 - t) * amount2;
        return wt_clamp(far > 1e-12 ? near / far : 0, 0, 1);
    }
    case 17: { /* WORMHOLE */
        double inner = wt_clamp(.8 * amount, 0, 1), lo = .5 * (1 - inner), hi = .5 * (1 + inner);
        return t < lo ? t / lo * .5 : t > hi ? .5 * (1 + (t - hi) / (1 - hi)) : .5;
    }
    case 18: { /* LOGISTIC */
        double value = t, rate = 3.6 + .4 * amount;
        int iterations = 1 + (int)lround(2 * amount);
        for (int i = 0; i < iterations; i++) value = rate * value * (1 - value);
        return wt_clamp(value, 0, 1);
    }
    case 19: { /* SIGMOID */
        double steep = 1 + 10 * amount, centered = t - .5;
        double value = 1 / (1 + exp(-steep * centered));
        double lo = 1 / (1 + exp(.5 * steep)), hi = 1 / (1 + exp(-.5 * steep));
        return (value - lo) / (hi - lo);
    }
    case 20: /* FRACTAL */
        return wt_wrap(t + .5 * sin(2 * M_PI * t) * amount);
    default: /* NONE and FLIP leave phase unchanged. */
        return t;
    }
}
static double wt_frame_value(const Voice *v, int frame, double phase) {
    int base = frame * v->wt_sample_frame_len;
    int len = v->wt_sample_frame_len;
    if (base >= v->smplen) return 0;
    if (base + len > v->smplen) len = v->smplen - base;
    if (len < 1) return 0;
    double position = phase * len;
    int index = (int)position;
    if (index >= len || index < 0) index = 0;
    int next = index + 1 < len ? index + 1 : 0;
    double a = v->smpbuf[(size_t)(base + index) * 2];
    double b = v->smpbuf[(size_t)(base + next) * 2];
    return a + (b - a) * (position - index);
}
static double wt_lfo_value(double phase, int shape, double skew) {
    switch (shape) {
    case 1: return sin(2 * M_PI * phase) * .5 + .5;
    case 2: return phase;
    case 3: return 1 - phase;
    case 4: return phase >= skew ? 0 : 1;
    default: return phase >= skew ? 1 / (1 - skew) - phase / (1 - skew) : phase / skew;
    }
}
static double wt_env_value(double age, double gate, double amount, const double env[4]) {
    double attack = env[0], decay = env[1], sustain = env[2], release = env[3];
    double peak = amount, hold = amount * sustain;
    double at_gate;
    if (gate < attack) at_gate = attack > 0 ? peak * gate / attack : peak;
    else if (gate < attack + decay) at_gate = peak + (hold - peak) * ((gate - attack) / decay);
    else at_gate = hold;
    if (age >= gate) {
        double elapsed = age - gate;
        if (release <= 0 || elapsed >= release) return 0;
        return at_gate * (1 - elapsed / release);
    }
    if (age < attack) return attack > 0 ? peak * age / attack : peak;
    if (age < attack + decay) return peak + (hold - peak) * ((age - attack) / decay);
    return hold;
}
static void wt_sample_voice(Voice *v, double age, double gate, double *left, double *right) {
    int frames = v->wt_sample_frames;
    double position = v->wt_sample_position + v->dsp.control.gen_lfo[GEN_WTPOS];
    if (v->wt_sample_env_amount != 0)
        position += wt_env_value(age, gate, v->wt_sample_env_amount, v->wt_sample_env);
    if (v->wt_sample_lfo_depth != 0) {
        double *gen = v->dsp.control.gen_lfo;
        double depth = v->wt_sample_lfo_depth + gen[GEN_WTDEPTH];
        double phase = v->wt_sample_lfo_phase;
        int shape = v->wt_sample_lfo_shape + (int)gen[GEN_WTSHAPE];
        double skew = v->wt_sample_lfo_skew + gen[GEN_WTSKEW];
        double tri = wt_lfo_value(phase, shape, skew);
        position += (tri + v->wt_sample_lfo_dc) * depth;
        v->wt_sample_lfo_phase = wt_wrap(phase +
            (v->wt_sample_lfo_hz + gen[GEN_WTRATE]) / SR);
    }
    position = wt_clamp(position, 0, 1);
    double warp = v->wt_sample_warp + v->dsp.control.gen_lfo[GEN_WARPPOS];
    if (v->wt_sample_warp_env_amount != 0)
        warp += wt_env_value(age, gate, v->wt_sample_warp_env_amount, v->wt_sample_warp_env);
    if (v->wt_sample_warp_lfo_depth != 0) {
        double *gen = v->dsp.control.gen_lfo;
        double depth = v->wt_sample_warp_lfo_depth + gen[GEN_WARPDEPTH];
        double phase = v->wt_sample_warp_lfo_phase;
        int shape = v->wt_sample_warp_lfo_shape + (int)gen[GEN_WARPSHAPE];
        double skew = v->wt_sample_warp_lfo_skew + gen[GEN_WARPSKEW];
        double value = wt_lfo_value(phase, shape, skew);
        warp += (value + v->wt_sample_warp_lfo_dc) * depth;
        v->wt_sample_warp_lfo_phase = wt_wrap(phase +
            (v->wt_sample_warp_lfo_hz + gen[GEN_WARPRATE]) / SR);
    }
    warp = wt_clamp(warp, 0, 1);
    double frame_position = position * (frames - 1);
    int frame = (int)floor(frame_position);
    if (frame < 0) frame = 0;
    if (frame > frames - 1) frame = frames - 1;
    double blend = wt_clamp(frame_position - frame, 0, 1);
    int next_frame = frame + 1 < frames ? frame + 1 : frames - 1;
    int voices = v->wt_sample_voices > 0 ? v->wt_sample_voices : 1;
    double gain = 1 / sqrt((double)voices);
    double out_left = 0, out_right = 0;
    for (int voice = 0; voice < voices; voice++) {
        double spread = voices > 1 ?
            ((double)voice / (voices - 1)) * v->wt_sample_detune - .5 * v->wt_sample_detune : 0;
        double freq = v->freq * pow(2, spread / 12);
        double phase = v->wt_sample_phase[voice];
        if (!(phase >= 0 && phase < 1)) phase = 0;
        double warped = wt_warp_phase(phase, warp, v->wt_sample_warp_mode);
        double sample = wt_frame_value(v, frame, warped);
        double following = wt_frame_value(v, next_frame, warped);
        sample += (following - sample) * blend;
        if (v->wt_sample_warp_mode == 21 && phase < warp) sample = -sample;
        double pan = voices > 1 ? v->wt_sample_spread : 0;
        double spread_lfo = (double)(float)v->dsp.control.gen_lfo[GEN_SPREAD];
        if (voices > 1 && spread_lfo != 0 && isfinite(spread_lfo)) {
            /* A generic spread LFO modulates the deployed panspread per
               sample; clamp the sum to keep the gains finite. */
            double spread = v->wt_sample_spread + spread_lfo;
            pan = spread < 0 ? 0 : spread > 1 ? 1 : spread;
        }
        double left_gain = sqrt(.5 - .5 * pan), right_gain = sqrt(.5 + .5 * pan);
        if (voice & 1) {
            double swap = left_gain;
            left_gain = right_gain;
            right_gain = swap;
        }
        out_left += sample * left_gain * gain;
        out_right += sample * right_gain * gain;
        v->wt_sample_phase[voice] = wt_wrap(phase + freq / SR);
    }
    *left = out_left;
    *right = out_right;
}

static double source_value_impl(const Voice *v, double position, int channel) {
    if (v->dsp.control.p[DSP_LOOP] > 0) {
        double lo = v->smplen*v->dsp.control.p[DSP_LOOPBEGIN];
        double hi = v->smplen*v->dsp.control.p[DSP_LOOPEND];
        if (hi > lo && ((v->smpstep >= 0 && position >= hi) || (v->smpstep < 0 && position < lo))) {
            position = lo+fmod(position-lo,hi-lo);
            if (position < lo) position += hi-lo;
        }
    }
    /* Deployed reverseBuffer copies each reversed channel at an offset equal
       to its channel index. Preserve the right channel's leading zero and
       one-source-frame displacement for web sample playback. */
    int reverse_offset=v->dsp.control.enabled && v->smpstep<0 && v->smp_channels==2 && channel==1;
    if (reverse_offset) position+=1;
    if (position < 0 || position >= v->smplen || !isfinite(position)) return 0;
    int index = (int)position;
    double fraction = position-index;
    double a = v->smpbuf[(size_t)index*2+channel];
    double b = index+1 < v->smplen ? v->smpbuf[(size_t)(index+1)*2+channel] : reverse_offset?0:a;
    return a+(b-a)*fraction;
}
#ifdef TOMPOUCE_RENDER_PROFILE
static double source_value(const Voice *v, double position, int channel) {
    unsigned long long started=audio_cycles();
    double result=source_value_impl(v,position,channel);
    atomic_fetch_add(&source_calls,1);
    atomic_fetch_add(&source_cycles,audio_cycles()-started);
    return result;
}
#else
#define source_value source_value_impl
#endif

/* Per-sample source-frequency LFO for live-vocoder refills. Mirrors
   the drain's voice_lfo_step_all targets 5/7 plus its nonfinite
   fallbacks: oscillator voices bend Hz directly, sample voices take the
   deployed detune fallback in cents. Everything else keeps stepping in
   the drain. */
static void live_source_lfo_step(Voice *V, double age_j, double *freq_hz, double *cents, int *nf) {
    for (int li = 0; li < LFO_SLOTS; li++) {
        LfoSlot *sl = &V->vlfo[li];
        if ((sl->tgt != 5 && sl->tgt != 7) || !(sl->hz > 0.0)) continue;
        if (age_j < V->lfo_hold) continue;
        double g = lfo_slot_output(sl, V->lfo_phase[li]);
        if (!isfinite(g)) {
            if (sl->tgt < GEN_TGT_BASE) *nf |= 1 << sl->tgt;
            V->lfo_phase[li] += (2.0*M_PI*sl->hz)/SR;
            if (V->lfo_phase[li] > 2.0*M_PI)
                V->lfo_phase[li] -= 2.0*M_PI*floor(V->lfo_phase[li]/(2.0*M_PI));
            continue;
        }
        V->lfo_phase[li] += (2.0*M_PI*sl->hz)/SR;
        if (V->lfo_phase[li] > 2.0*M_PI)
            V->lfo_phase[li] -= 2.0*M_PI*floor(V->lfo_phase[li]/(2.0*M_PI));
        if (sl->tgt == 5) {
            if (V->sampled_source) {
                if (V->freq > 0 && V->freq+g > 0)
                    *cents += 1200.0*log2((V->freq+g)/V->freq);
            } else {
                *freq_hz += g;
                if (*freq_hz < 0.01) *freq_hz = 0.01;
            }
        } else {
            *cents += g;
        }
    }
}

/* Per-sample stretch factor with last value winning, mirroring the
   worklet's pitchFactor[last] read. Steps only GEN_STRETCH slots;
   everything else steps in the drain. The base is the raw static shift
   (inverted from the parsed mapped factor). */
static double live_stretch_factor(Voice *V, double age_j) {
    double st = V->stretch_factor;
    double shift = st >= 1 ? st-1 : (st-1)*4;
    double g = 0;
    for (int li = 0; li < LFO_SLOTS; li++) {
        LfoSlot *sl = &V->vlfo[li];
        if (sl->tgt != GEN_TGT_BASE+GEN_STRETCH || !(sl->hz > 0.0)) continue;
        if (age_j < V->lfo_hold) continue;
        double gg = lfo_slot_output(sl, V->lfo_phase[li]);
        if (isfinite(gg)) g += gg;
        V->lfo_phase[li] += (2.0*M_PI*sl->hz)/SR;
        if (V->lfo_phase[li] > 2.0*M_PI)
            V->lfo_phase[li] -= 2.0*M_PI*floor(V->lfo_phase[li]/(2.0*M_PI));
    }
    return vocoder_factor(shift+g);
}

/* Stage one absolute 128-sample block of raw oscillator into the
   voice's streaming vocoder, then transform. The source replicates the
   scalar oscillator code sample for sample; samples before the first
   rendered sample stay zero like a freshly created worklet node. The stretch factor is evaluated per sample with last
   value winning, mirroring the worklet's pitchFactor[last] read; only
   GEN_STRETCH slots step here, everything else steps in the drain. */
static void live_vocoder_refill_block(Voice *V) {
    LiveVocoder *voc = &live_pool[V->live_voc-1];
    long B = (long)V->live_next;
    double f = V->freq;
    double pw = V->pw;
    double pwrate = V->dsp.control.p[DSP_PWRATE];
    double pwsweep = V->dsp.control.p[DSP_PWSWEEP];
    int w = V->inst;
    /* The deployed source node applies its ADSR before the vocoder
       (oscillator into gain into envelope into the chain); the release
       node fades after it. The refill stages the enveloped source while
       the drain keeps only the release fade, so attack and decay shape
       the vocoder input exactly like the worklet chain. */
    double gate = V->gate_end - V->start_time;
    double ea = V->vatt >= 0 ? V->vatt : 0.005;
    double ed = V->vdec >= 0 ? V->vdec : 0.1;
    double esus = V->vsus >= 0 ? V->vsus : 0.6;
    double er = V->vrel >= 0 ? V->vrel : 0.15;
    if (ea < 0.001) ea = 0.001;
    if (ed < 0) ed = 0;
    if (esus < 0) esus = 0;
    if (esus > 1) esus = 1;
    if (er < 0.005) er = 0.005;
    for (int j = 0; j < VOCODE_HOP; j++) {
        long S = B+j;
        double age_j = S/SR - V->start_time;
        double src = 0;
        /* The oscillator starts at the exact shifted start; earlier
           staging slots stay zero like a fresh worklet node. */
        if (age_j >= 0) {
            /* Same source computation as the scalar oscillator path:
               naive switch on the incremental phase, then the polyBLEP
               override. Source-frequency LFOs bend the per-sample pitch
               like the pre-vocoder AudioParam; FM, pitch envelopes and
               the transpose stay out of the live path by eligibility. */
            double fj = f, fcents = 0;
            int fnf = 0;
            live_source_lfo_step(V, age_j, &fj, &fcents, &fnf);
            if (fnf & (1<<5)) fj = 440.0;
            if (!(fnf & (1<<7)) && fcents != 0) {
                fj *= pow(2.0, fcents/1200.0);
                if (fj < 0.01) fj = 0.01;
            }
            double pwuse = pw;
            if (pwrate > 0) pwuse += sin(2*M_PI*age_j*pwrate)*pwsweep;
            switch (w) {
            case INST_SINE:
                src = sin(V->phase);
                break;
            case INST_SAW:
                src = 2.0*(V->phase/(2*M_PI) - floor(V->phase/(2*M_PI)+0.5));
                break;
            case INST_SQUARE:
                if (pwuse >= 0.0) {
                    double pu = pwuse;
                    if (pu < 0.05) pu = 0.05;
                    if (pu > 0.95) pu = 0.95;
                    double u = V->phase/(2.0*M_PI);
                    u -= floor(u);
                    src = (u < pu) ? 1.0 : -1.0;
                } else {
                    src = (sin(V->phase) >= 0) ? 1.0 : -1.0;
                }
                break;
            case INST_TRI: {
                double t = V->phase/(2*M_PI); t -= floor(t);
                src = 4.0*fabs(t-0.5)-1.0;
                break;
            }
            default:
                src = sin(V->phase);
                break;
            }
            if (w == INST_SAW) src = dsp_oscillator(0,V->phase,fj,.5);
            else if (w == INST_SQUARE)
                src = dsp_oscillator(1,V->phase,fj,pwuse >= 0 ? pwuse : .5);
            else if (w == INST_TRI) src = dsp_oscillator(2,V->phase,fj,.5);
            /* The source-node ADSR shapes the vocoder input; the drain
               keeps only the release fade (see the release node). */
            src *= dsp_envelope(age_j,gate,ea,ed,esus,er);
            V->phase += (2*M_PI*fj)/SR;
            if (V->phase > 2*M_PI || V->phase < -2*M_PI) V->phase = fmod(V->phase,2*M_PI);
        }
        live_vocoder_set_factor(voc, live_stretch_factor(V, age_j));
        live_vocoder_push(voc, (float)src, (float)src);
    }
    V->live_next = B+VOCODE_HOP;
}

/* Streaming stretched-sample input: a line-for-line port of the baked
   preparation input staging (stretch.c block loop) with the transport
   position carried in the voice across blocks. Reverse stereo keeps its
   per-channel copy offset, loops wrap identically, and the envelope and
   pitch multiplier read the same age-based functions. */
static void live_vocoder_refill_sample(Voice *V) {
    LiveVocoder *voc = &live_pool[V->live_voc-1];
    long B = (long)V->live_next;
    int length = V->smplen, channels = V->smp_channels;
    if (channels != 1 && channels != 2) channels = 2;
    float *source = V->smpbuf;
    double step = V->live_step;
    double position = V->live_pos;
    int started = V->live_started;
    double loop_lo = length*V->dsp.control.p[DSP_LOOPBEGIN];
    double loop_hi = length*V->dsp.control.p[DSP_LOOPEND];
    if (step < 0) { double swap = loop_lo; loop_lo = length-loop_hi; loop_hi = length-swap; }
    for (int j = 0; j < VOCODE_HOP; j++) {
        long S = B+j;
        double age_j = S/SR - V->live_origin;
        float staged_l = 0, staged_r = 0;
        if (source && age_j >= 0) {
            if (!started) { position += age_j*SR*step; started = 1; }
            if (V->dsp.control.p[DSP_LOOP] <= 0 &&
                (position < 0 || position >= length)) {
                if (V->live_exit < 0) V->live_exit = S;
            } else {
                double env = dsp_envelope(age_j, V->live_gate,
                    V->vatt, V->vdec, V->vsus, V->vrel);
                if (age_j < V->live_gate+V->vrel+.01 &&
                    position >= 0 && position < length) {
                    int index = (int)position;
                    double fraction = position-index;
                    for (int channel = 0; channel < (channels == 1 ? 1 : 2); channel++) {
                        int offset = step < 0 && channels == 2 ? channel : 0;
                        int read_index = index+offset;
                        double a = read_index < length ?
                            source[(size_t)read_index*2+channel] : 0;
                        double b = read_index+1 < length ?
                            source[(size_t)(read_index+1)*2+channel] : offset ? 0 : a;
                        float v = (float)((a+(b-a)*fraction)*(float)env);
                        if (channel == 0) staged_l = v; else staged_r = v;
                    }
                    if (channels == 1) staged_r = staged_l;
                }
            }
            /* Source-frequency LFOs bend the transport like the deployed
               detune fallback, evaluated per sample from the pre-step
               phases like the scalar path. */
            double ratio = dsp_pitch_multiplier(&V->dsp.control, age_j, V->live_gate);
            {
                /* Sample voices take the cents branch of the stepper;
                   fhz carries no meaning here. */
                double fh = 0.0, cents = 0;
                int nf = 0;
                live_source_lfo_step(V, age_j, &fh, &cents, &nf);
                if (!(nf & (1<<7)) && cents != 0) ratio *= pow(2.0, cents/1200.0);
            }
            position += step*ratio;
            if (V->dsp.control.p[DSP_LOOP] > 0 && loop_hi > loop_lo &&
                ((step >= 0 && position >= loop_hi) ||
                (step < 0 && position < loop_lo))) {
                position = loop_lo+fmod(position-loop_lo, loop_hi-loop_lo);
                if (position < loop_lo) position += loop_hi-loop_lo;
            }
        }
        live_vocoder_set_factor(voc, live_stretch_factor(V, age_j));
        live_vocoder_push(voc, staged_l, staged_r);
    }
    V->live_pos = position;
    V->live_started = started;
    V->live_next = B+VOCODE_HOP;
}

/* Fast-forward a live voice from its shifted start through already
   rendered time. The trigger lands at/after the preroll in both the
   realtime consumer and the offline renderer, so the missed blocks run
   here (scheduler thread, never the callback): source, stretch factor
   and envelope advance exactly as if rendering since start. */
static void live_vocoder_catchup(Voice *V) {
    long long now_frame = (long long)ceil(audio_time*SR - 1e-3);
    int channels = V->smp_channels == 2 ? 2 : 1;
    if (V->stretch_buffer) {
        V->live_first = (long long)floor(V->live_origin*SR) - VOCODE_HOP;
        V->live_pos = V->live_step < 0 ?
            V->smplen-1-V->smplen*V->live_begin : V->smplen*V->live_begin;
        V->live_started = 0;
        V->live_exit = -1;
    } else {
        channels = 1;
        V->live_first = (long long)floor(V->start_time*SR) - VOCODE_HOP;
    }
    long blk = V->live_first >= 0 ? (V->live_first/VOCODE_HOP)*VOCODE_HOP
        : ((V->live_first-VOCODE_HOP+1)/VOCODE_HOP)*VOCODE_HOP;
    /* The refill stages whole blocks including leading pre-onset zeros,
       so the init skip stays zero (a nonzero skip is only for callers
       that push fewer than 128 samples for the first block). */
    live_vocoder_init(&live_pool[V->live_voc-1], blk, 0, V->stretch_factor, channels);
    V->live_next = blk;
    int guard = 0;
    while (V->live_next+VOCODE_HOP <= now_frame && guard++ < 64) {
        if (V->stretch_buffer) live_vocoder_refill_sample(V);
        else live_vocoder_refill_block(V);
    }
    if (V->live_next+VOCODE_HOP <= now_frame) {
        /* Absurdly late trigger: restart the effect cold at now. */
        long blk2 = now_frame >= 0 ? (now_frame/VOCODE_HOP)*VOCODE_HOP
            : ((now_frame-VOCODE_HOP+1)/VOCODE_HOP)*VOCODE_HOP;
        live_vocoder_init(&live_pool[V->live_voc-1], blk2,
            0, V->stretch_factor, channels);
        V->live_first = now_frame;
        V->live_next = blk2;
        if (V->stretch_buffer) {
            V->live_pos = V->live_step < 0 ?
                V->smplen-1-V->smplen*V->live_begin : V->smplen*V->live_begin;
            V->live_started = 0;
            V->live_exit = -1;
        }
    }
    /* Sync the counted age to true time; the scalar path would otherwise
       start the envelope 40 ms in. V->env keeps tracking the input ADSR
       per sample in the drain for the release level. Sample voices track
       source time like the baked path (age starts at the 40 ms preroll);
       oscillator voices already shift their start. */
    double age_now = audio_time - (V->stretch_buffer ? V->live_origin : V->start_time);
    if (!(age_now > 0)) age_now = 0;
    V->age = age_now;
    V->live_frame = V->live_first-1; /* primed; first drain adopts */
}

/* Consume one transformed sample for the absolute render sample: adopt
   the primed state on first render, restart cold on clock jumps, refill
   whole absolute blocks ahead and return the block-relative outputs.
   Oscillator voices render mono (mirrored); sample voices use the
   source channel count prepared at trigger. */
static void live_vocoder_consume(Voice *V, long long sn, float *l, float *r) {
    if (V->live_frame == V->live_first-1) {
        V->live_frame = sn; /* primed; state caught up */
        V->live_stop = sn + V->live_frames;
    } else if (sn != V->live_frame ||
        sn < V->live_next-VOCODE_HOP) {
        /* Clock jump or absurd trigger gap: restart the effect cold at
           the render sample. The refill stages the whole block, so skip
           is zero; the offset only positions consumption. */
        long blk = sn >= 0 ? (sn/VOCODE_HOP)*VOCODE_HOP
            : ((sn-VOCODE_HOP+1)/VOCODE_HOP)*VOCODE_HOP;
        int channels = V->stretch_buffer && V->smp_channels == 2 ? 2 : 1;
        live_vocoder_init(&live_pool[V->live_voc-1], blk,
            0, V->stretch_factor, channels);
        V->live_first = sn;
        V->live_next = blk;
        V->live_frame = sn;
        V->live_stop = sn + V->live_frames;
        V->live_exit = -1;
        V->live_started = 0;
    }
    while (sn >= V->live_next) {
        if (V->stretch_buffer) live_vocoder_refill_sample(V);
        else live_vocoder_refill_block(V);
    }
    LiveVocoder *lv = &live_pool[V->live_voc-1];
    long LB = (long)V->live_next-VOCODE_HOP;
    int Lpos = (int)(sn-LB);
    float o = (Lpos >= 0 && Lpos < VOCODE_HOP) ? lv->out[0][Lpos] : 0;
    float o2 = (Lpos >= 0 && Lpos < VOCODE_HOP) ? lv->out[1][Lpos] : 0;
    if (l) *l = o;
    if (r) *r = o2;
    V->live_frame = sn+1;
}

/* Audio callback */
static int pa_callback(const void *input, void *output, unsigned long frameCount,
                       const PaStreamCallbackTimeInfo *timeInfo, PaStreamCallbackFlags statusFlags, void *userData) {
    (void)input; (void)timeInfo; (void)statusFlags; (void)userData;
    float *out = (float*)output;
    const double output_gain=audio_get_output_gain();
    VoiceMix frame_mixes[RENDER_BLOCK_FRAMES][N_ORBITS];
    double frame_cs_l[RENDER_BLOCK_FRAMES], frame_cs_r[RENDER_BLOCK_FRAMES];
    float frame_live_l[RENDER_BLOCK_FRAMES], frame_live_r[RENDER_BLOCK_FRAMES];
    double frame_duck_g[RENDER_BLOCK_FRAMES][N_ORBITS];
    double frame_times[RENDER_BLOCK_FRAMES];
    for (unsigned long base=0; base<frameCount; ) {
        unsigned long count=frameCount-base;
        if (count>RENDER_BLOCK_FRAMES) count=RENDER_BLOCK_FRAMES;
        frame_times[0]=audio_time;
        for (unsigned long j=1;j<count;j++) frame_times[j]=frame_times[j-1]+1.0/SR;
        /* Stage routing for full blocks with no voice onset or named target.
           Holding voice_lock makes the routing coefficients and scope
           generations stable through the block; partial blocks use the scalar
           path. Pattern scopes are published from the staged taps. */
        block_staging=0; block_lock_held=0;
        int render_active=playing || atomic_load(&reference_mode);
        if (render_active) {
            pthread_mutex_lock(&voice_lock);
            block_lock_held=1;
            active_voice_compact();
            soa_bank_admit_pending();
            if (count==RENDER_BLOCK_FRAMES) {
                double last=frame_times[count-1];
                if (next_voice_onset>last+1e-10) {
                    int stage=1;
                    for (unsigned ai=0;ai<active_count && stage;ai++) {
                        int slot=active_slots[ai];
                        if (voices[slot].active &&
                            (voices[slot].out_target ||
                             voices[slot].fx_stage_count>0 ||
                             voices[slot].fx_room_present))
                            stage=0;
                    }
                    if (stage) {
                        block_staging=1;
                        memset(block_staged,0,sizeof(block_staged));
                    }
                }
            }
            soa_bank_process(frame_times,count);
        }
        for (unsigned long j=0;j<count;j++) {
        audio_time=frame_times[j];
        block_frame=(unsigned)j;
        VoiceMix *mixes=frame_mixes[j];
        memset(pattern_scope_frame,0,sizeof(pattern_scope_frame));
        memset(analyser_frame,0,sizeof(analyser_frame));
        for (int o = 0; o < N_ORBITS; o++) {
            mixes[o] = (VoiceMix){0};
            mixes[o].room_size = -1;
            orbit_lfo_dt[o] = 0.0;
            orbit_lfo_fb[o] = 0.0;
            orbit_djf_lfo[o] = 0.0;
        }
        for (int t=1;t<=AUDIO_OUTPUT_NAMED_MAX;t++) target_dry_l[t]=target_dry_r[t]=0;
        double cs_l = 0, cs_r = 0;
        double duck_g[N_ORBITS];
        orbits_ensure();
#ifdef TOMPOUCE_RENDER_PROFILE
        unsigned long long c_voice=audio_cycles();
#endif
        if (playing || atomic_load(&reference_mode)) {
            if (!block_lock_held) pthread_mutex_lock(&voice_lock);
            double dt = 1.0/SR;
            dispatch_voice_onsets();
            for (unsigned ai = 0; ai < active_count; ai++) {
                int v = active_slots[ai];
                Voice *V = &voices[v];
                if (!V->active) {
                    if (V->stretch_buffer) { stretch_release(V->stretch_buffer); V->stretch_buffer=NULL; }
                    continue;
                }
                if (V->soa_active) {
                    /* The lane already rendered this frame. Route at the
                       voice's slot position so the mixing order matches the
                       scalar loop exactly. */
                    if (!block_staging) {
                        SoaVoiceLane *lane=&soa_bank.lanes[V->soa_lane];
                        if (lane->rendered&(1u<<block_frame)) {
                            int orbit=V->orbit;
                            if (orbit<0 || orbit>=N_ORBITS) orbit=0;
                            route_voice(V,
                                soa_out_l[block_frame*SOA_VOICE_LANES+V->soa_lane],
                                soa_out_r[block_frame*SOA_VOICE_LANES+V->soa_lane],
                                &mixes[orbit]);
                        }
                    }
                    continue;
                }
                if (V->retiring && audio_time>=V->retire_end-1e-10) {
                    /* stop() silences the source, while its downstream nodes
                       remain connected until the original graph cleanup. */
                    if (voice_has_effect_tail(V) && audio_time<V->graph_end) {
                        double gate=V->gate_end-V->start_time;
                        /* The web's eviction gain sits downstream of the
                           phaser: a retired phaser goes silent at stop while
                           downstream biquads still ring. Bypass the swept
                           allpass cascade here so its frozen state cannot be
                           pumped back up; everything else flushes normally. */
                        double phaser=V->dsp.control.p[DSP_PHASER];
                        double phaser_right=V->dsp_right.control.p[DSP_PHASER];
                        V->dsp.control.p[DSP_PHASER]=0;
                        V->dsp_right.control.p[DSP_PHASER]=0;
                        if (native_synth_effect(V->native_program)) mix_graph_effect(V,0,0,&mixes[V->orbit]);
                        else {
                            double left=dsp_process(&V->dsp,0,V->age,gate),right=left;
                            if(V->smp_channels==2 || V->inst==INST_SUPERSAW || V->inst==INST_NATIVE)
                                right=dsp_process(&V->dsp_right,0,V->age,gate);
                            route_voice(V,left,right,&mixes[V->orbit]);
                        }
                        V->dsp.control.p[DSP_PHASER]=phaser;
                        V->dsp_right.control.p[DSP_PHASER]=phaser_right;
                        V->age+=dt;
                        continue;
                    }
                    V->active=0;
                    if (V->stretch_buffer) { stretch_release(V->stretch_buffer); V->stretch_buffer=NULL; }
                    continue;
                }
                if (V->start_time>audio_time+1e-10) continue;
                int orbit = V->orbit;
                if (orbit < 0 || orbit >= N_ORBITS) orbit = 0;
                VoiceMix *vm = &mixes[orbit];
                double age = V->age;
                /* Sample cut fades the source before its downstream effects;
                   retain the graph until its original envelope/lifetime ends. */
                double cut_gain=source_cut_gain(V);
                /* audioin() keeps feeding silence after the source ends.
                   A graph source keeps running with its gate low instead. */
                if (native_synth_effect(V->native_program)) {
                    if (native_synth_quantum_time(audio_time)>=V->graph_end) { V->active=0; continue; }
                    /* Fractional onsets leave age a sample behind the output
                       clock, so the cleanup deadline is the note-off clock. */
                    if (V->source_finished || audio_time>=V->note_off_time+V->vrel ||
                        age>=V->gate_end-V->start_time+V->vrel ||
                        (V->stretch_buffer && V->stretch_frame>=(unsigned)stretch_frames(V->stretch_buffer)) ||
                        (V->smpbuf && (V->smppos<0 || V->smppos>=V->smplen))) {
                        V->source_finished=1;
                        V->env=0;
                        mix_graph_effect(V,0,0,vm); V->age+=dt; continue;
                    }
                }
                if (V->stretch_buffer) {
                    const float *pcm=stretch_pcm(V->stretch_buffer);
                    if (V->stretch_frame>=(unsigned)stretch_frames(V->stretch_buffer)) {
                        V->active=0; stretch_release(V->stretch_buffer); V->stretch_buffer=NULL; continue;
                    }
                    if (V->live_voc > 0) {
                        /* Streaming sample vocoder: the baked buffer stays
                           as fallback while the live path stages the same
                           input timeline per block with a modulated factor.
                           Ends when the rendered count reaches the baked
                           frame count, or at the enclosing block end after
                           the transport leaves the source bounds. */
                        long long sn = llround(audio_time*SR);
                        if (V->live_frame != V->live_first-1) {
                            if (sn >= V->live_stop) {
                                V->active=0; stretch_release(V->stretch_buffer);
                                V->stretch_buffer=NULL; continue;
                            }
                            if (V->live_exit >= 0 && sn >= ((V->live_exit+VOCODE_HOP-1)/VOCODE_HOP)*VOCODE_HOP) {
                                V->active=0; stretch_release(V->stretch_buffer);
                                V->stretch_buffer=NULL; continue;
                            }
                        }
                        float lo = 0, ro = 0;
                        live_vocoder_consume(V, sn, &lo, &ro);
                        if (sn >= V->live_stop) {
                            V->active=0; stretch_release(V->stretch_buffer);
                            V->stretch_buffer=NULL; continue;
                        }
                        if (V->live_exit >= 0 && sn >= ((V->live_exit+VOCODE_HOP-1)/VOCODE_HOP)*VOCODE_HOP) {
                            V->active=0; stretch_release(V->stretch_buffer);
                            V->stretch_buffer=NULL; continue;
                        }
                        double lgate=V->gate_end-V->start_time;
                        double lstamp = 0, lstcents = 0, lstpan = 0, lstfreq = 0;
                        int lst_nf = 0;
                        if (age >= V->lfo_hold) {
                            voice_lfo_step_all(V, &lstamp, &lstfreq, &lstcents, &lstpan, &lst_nf);
                            if (lst_nf & (1<<2)) lstamp = 1.0 - V->amp;
                            if (lst_nf & (1<<8)) lstpan = -V->pan;
                        }
                        double lsamp_use = V->amp + lstamp;
                        if (age >= V->lfo_hold && voice_pan_lfo_active(V))
                            voice_lfo_pan_routing(V, V->pan + lstpan);
                        double lleft=(double)lo*lsamp_use*cut_gain;
                        double lright=(double)ro*lsamp_use*cut_gain;
                        V->env=dsp_envelope(age,lgate,V->vatt,V->vdec,V->vsus,V->vrel);
                        transient_set_gain(V,lsamp_use);
                        route_voice(V,dsp_process(&V->dsp,lleft,age,lgate),dsp_process(&V->dsp_right,lright,age,lgate),vm);
                        V->smppos+=V->smpstep; V->age+=dt; continue;
                    }
                    double gate=V->gate_end-V->start_time;
                    double stamp = 0, stcents = 0, stpan = 0, stfreq = 0;
                    int st_nf = 0;
                    if (age >= V->lfo_hold) {
                        voice_lfo_step_all(V, &stamp, &stfreq, &stcents, &stpan, &st_nf);
                        if (st_nf & (1<<2)) stamp = 1.0 - V->amp;
                        if (st_nf & (1<<8)) stpan = -V->pan;
                    }
                    double samp_use = V->amp + stamp;
                    if (age >= V->lfo_hold && voice_pan_lfo_active(V))
                        voice_lfo_pan_routing(V, V->pan + stpan);
                    double left=pcm[(size_t)V->stretch_frame*2]*samp_use*cut_gain;
                    double right=pcm[(size_t)V->stretch_frame*2+1]*samp_use*cut_gain;
                    V->env=dsp_envelope(age,gate,V->vatt,V->vdec,V->vsus,V->vrel);
                    if (native_synth_effect(V->native_program))
                        mix_graph_effect(V,pcm[(size_t)V->stretch_frame*2]*cut_gain,pcm[(size_t)V->stretch_frame*2+1]*cut_gain,vm);
                    else { transient_set_gain(V,samp_use); route_voice(V,dsp_process(&V->dsp,left,age,gate),dsp_process(&V->dsp_right,right,age,gate),vm); }
                    V->stretch_frame++; V->smppos+=V->smpstep; V->age+=dt; continue;
                }
                if (V->inst==INST_NATIVE) {
                    double gate=V->gate_end-V->start_time, left=0,right=0;
                    int graph=native_synth_graph(V->native_program);
                    /* The worklet stops when the quantum start reaches
                       hap end + max(release, fxr), after finishing any quantum
                       that began earlier. Delay length does not extend it. */
                    if (graph && native_synth_quantum_time(audio_time)>=V->graph_end) { V->active=0; continue; }
                    int own_envelope=native_synth_enveloped(V->native_program);
                    double env=retiring_envelope(V,own_envelope?1:dsp_envelope(age,gate,V->vatt,V->vdec,V->vsus,V->vrel));
                    /* Generic voice LFOs and envelopes on K() graph voices:
                       frequency and gain modulate the graph call, pan
                       recomputes routing. */
                    double namp = 0, nfreq = 0, ncents = 0, npan = 0;
                    int n_nf = 0;
                    double nfreq_use = V->freq;
                    if (age >= V->lfo_hold) {
                        voice_lfo_step_all(V, &namp, &nfreq, &ncents, &npan, &n_nf);
                        nfreq_use = (n_nf & (1<<5)) ? 440.0 : V->freq + nfreq;
                        if (!(n_nf & (1<<7)) && ncents != 0) nfreq_use *= pow(2.0, ncents/1200.0);
                        if (nfreq_use < 0.01 && (nfreq != 0 || ncents != 0 || (n_nf & (1<<5)))) nfreq_use = 0.01;
                        if (n_nf & (1<<2)) namp = 1.0 - V->amp;
                        if (n_nf & (1<<8)) npan = -V->pan;
                        if (voice_pan_lfo_active(V))
                            voice_lfo_pan_routing(V, V->pan + npan);
                    }
                    double tail=native_synth_tail(V->native_program);
                    double clock=graph?audio_time:age;
                    if ((!graph && tail>=0 && age>=gate+fmax(V->vrel,tail)) ||
                        !native_synth_process(V->native_state,clock,gate,nfreq_use,V->start_time,0,0,&left,&right)) {
                        V->active=0; continue;
                    }
                    V->env=env;
                    transient_set_gain(V,V->amp+namp);
                    left=dsp_process(&V->dsp,left*env*(V->amp+namp),age,gate);
                    right=dsp_process(&V->dsp_right,right*env*(V->amp+namp),age,gate);
                    route_voice(V,left,right,vm); V->age+=dt; continue;
                }
                // envelope
                double env = 0;
                // ADSR (for synth). For drums use custom.
                int is_drum = (V->inst >= INST_KICK && V->inst <= INST_TOM);
                int smp_lim = V->smplen;
                double lower = 0;
                /* Legacy notes use a hard slice. WebAudio samples run to the
                   buffer boundary; end sets the default envelope gate, so
                   release can continue beyond the slice. Explicit clip/loop/
                   release instead use the hap duration set by trigger_voice. */
                if (!V->dsp.control.enabled) {
                    lower = V->smplen * V->smp_begin;
                    if (V->smp_end > 0.0 && V->smp_end < 1.0) {
                        smp_lim = (int)(V->smplen * V->smp_end);
                        if (smp_lim < 1) smp_lim = 1;
                    }
                }
                if (V->smpbuf && V->wt_sample_frames > 0) {
                    /* The wavetable AudioWorklet emits from the next render
                       quantum; its LFO and oscillator phases stay frozen until
                       then while the gain envelope has already started. */
                    if (audio_time + 1e-10 < V->source_begin) { V->age += dt; continue; }
                    if (V->smp_gate && !V->released && audio_time >= V->note_off_time)
                        V->released = 1;
                    double g = 1.0;
                    double gate = V->gate_end - V->start_time;
                    if (V->dsp.control.enabled) {
                        if (age >= gate) V->released = 1;
                        g = dsp_envelope(age,gate,V->vatt,V->vdec,V->vsus,V->vrel);
                        if (age >= gate + V->vrel) { V->active = 0; continue; }
                    } else if (V->smp_gate && V->released) {
                        double r = V->vrel >= 0 ? V->vrel : 0.08;
                        if (r < 0.005) r = 0.005;
                        double rt = audio_time - V->note_off_time;
                        if (rt >= r) { V->active = 0; continue; }
                        g = 1.0 - rt / r;
                    }
                    double left, right;
                    double wt_amp = 0, wt_f = 0, wt_c = 0, wt_pan = 0;
                    int wt_nf = 0;
                    if (age >= V->lfo_hold) {
                        voice_lfo_step_all(V, &wt_amp, &wt_f, &wt_c, &wt_pan, &wt_nf);
                        if (wt_nf & (1<<2)) wt_amp = 1.0 - V->amp;
                        if (wt_nf & (1<<8)) wt_pan = -V->pan;
                    }
                    if (age >= V->lfo_hold && voice_pan_lfo_active(V))
                        voice_lfo_pan_routing(V, V->pan + wt_pan);
                    wt_sample_voice(V, age, gate, &left, &right);
                    /* The site's wavetable gain envelope peaks at 0.3. */
                    g *= cut_gain * .3;
                    left *= (V->amp + wt_amp) * g;
                    right *= (V->amp + wt_amp) * g;
                    if (V->dsp.control.enabled) {
                        transient_set_gain(V,V->amp+wt_amp);
                        route_voice(V, dsp_process(&V->dsp, left, age, gate),
                            dsp_process(&V->dsp_right, right, age, gate), vm);
                    }
                    else route_voice(V, left, right, vm);
                    V->age += dt;
                    continue;
                }
                if (V->smpbuf && V->smppos >= 0.0 && (int)V->smppos < smp_lim) {
                    /* one-shot bank sample, mono center, linear interp.
                       Gated voices (melodic banks) stop at note end.
                       A negative step plays the buffer backwards. */
                    if (V->smp_gate && !V->released && audio_time >= V->note_off_time)
                        V->released = 1;
                    double g = 1.0;
                    if (V->dsp.control.enabled) {
                        double gate = V->gate_end-V->start_time;
                        if (age >= gate) V->released = 1;
                        g = dsp_envelope(age,gate,V->vatt,V->vdec,V->vsus,V->vrel);
                        if (age >= gate+V->vrel) { V->active = 0; continue; }
                    } else if (V->smp_gate && V->released) {
                        double r = V->vrel >= 0 ? V->vrel : 0.08;
                        if (r < 0.005) r = 0.005;
                        double rt = audio_time - V->note_off_time;
                        if (rt >= r) { V->active = 0; continue; }
                        g = 1.0 - rt / r;
                    }
                    double left = source_value(V,V->smppos,0), right = source_value(V,V->smppos,1);
                    /* Generic voice LFOs on samples: gain adds, source
                       targets bend transport in cents (deployed detune
                       fallback), pan recomputes routing (see helpers). */
                    double samp_amp = 0, samp_freq = 0, samp_cents = 0, samp_pan = 0;
                    int samp_nf = 0;
                    double amp_use = V->amp;
                    /* Transport resolves after LFO stepping so the integrated
                       vib-rate phase uses this sample's LFO output. */
                    double transport = 0;
                    if (age >= V->lfo_hold) {
                        voice_lfo_step_all(V, &samp_amp, &samp_freq, &samp_cents, &samp_pan, &samp_nf);
                        if (samp_nf & (1<<2)) amp_use = 1.0;
                        else amp_use = V->amp + samp_amp;
                        if (samp_nf & (1<<7)) samp_cents = 0.0;
                        if (samp_nf & (1<<8)) samp_pan = -V->pan;
                        if (voice_pan_lfo_active(V))
                            voice_lfo_pan_routing(V, V->pan + samp_pan);
                    }
                    transport = V->smpstep*sample_transport_ratio(V,audio_time);
                    if (samp_cents != 0) transport *= pow(2.0, samp_cents/1200.0);
                    g*=cut_gain;
                    double s = left*amp_use*g;
                    if (native_synth_effect(V->native_program)) {
                        /* mix_graph_effect folds V->amp back in; expose the
                           LFO-modulated gain for this sample. */
                        double kept_amp = V->amp;
                        V->amp = amp_use;
                        mix_graph_effect(V,left*g,right*g,vm);
                        V->amp = kept_amp;
                    }
                    else if (V->smp_channels == 2 && V->stereo_filter_type>=0) {
                        right *= amp_use*g;
                        double gate = V->gate_end-V->start_time, fl,fr;
                        transient_set_gain(V,amp_use);
                        if (dsp_stereo_filter_step(&V->dsp,&V->dsp_right,&V->stereo_filter,
                                V->stereo_filter_type,s,right,age,gate,&fl,&fr))
                            route_voice(V,fl,fr,vm);
                        else route_voice(V,dsp_process(&V->dsp,s,age,gate),
                            dsp_process(&V->dsp_right,right,age,gate),vm);
                    } else if (V->smp_channels == 2 && (V->dsp.control.enabled || V->lpf_hz <= 0)) {
                        right *= amp_use*g;
                        double gate = V->gate_end-V->start_time;
                        transient_set_gain(V,amp_use);
                        route_voice(V,dsp_process(&V->dsp,s,age,gate),dsp_process(&V->dsp_right,right,age,gate),vm);
                    } else {
                        if (V->smp_channels == 2) s = (s+right*amp_use*g)*.5;
                        if (V->lpf_hz > 0.0) s = apply_lpf(V, s, voice_fc(V, V->lpf_hz));
                        transient_set_gain(V,amp_use);
                        mix_voice(V,s,vm);
                    }
                    V->smppos += transport;
                    V->age += dt;
                    if (V->dsp.control.enabled && V->dsp.control.p[DSP_LOOP] > 0) {
                        double lo = V->smplen*V->dsp.control.p[DSP_LOOPBEGIN];
                        double hi = V->smplen*V->dsp.control.p[DSP_LOOPEND];
                        if (hi > lo && ((V->smpstep >= 0 && V->smppos >= hi) ||
                                        (V->smpstep < 0 && V->smppos < lo))) {
                            V->smppos = lo + fmod(V->smppos-lo,hi-lo);
                            if (V->smppos < lo) V->smppos += hi-lo;
                        }
                    }
                    if (V->smppos < lower || V->smppos >= smp_lim) {
                        if (native_synth_effect(V->native_program)) V->source_finished=1;
                        else V->active=0;
                    }
                    continue;
                } else if (V->smpbuf) { V->active = 0; continue; }
                if (is_drum) {
                    /* Stolen drums fade like every other evicted source; the
                       web ramps each evicted pool entry to zero at the
                       incoming target plus 250 ms regardless of type. */
                    double drum_fade = retiring_envelope(V,1.0);
                    /* Generic voice LFOs on procedural drums: gain and pitch
                       offsets add to the hardcoded sweeps; pan recomputes
                       routing (see voice_lfo_step_all). */
                    double damp = 0, dfreq = 0, dcents = 0, dpan = 0;
                    int d_nf = 0;
                    double damp_use = V->amp;
                    if (age >= V->lfo_hold) {
                        voice_lfo_step_all(V, &damp, &dfreq, &dcents, &dpan, &d_nf);
                        damp_use = (d_nf & (1<<2)) ? 1.0 : V->amp + damp;
                        if (d_nf & (1<<5)) dfreq = 440.0 - V->freq;
                        if (d_nf & (1<<7)) dcents = 0.0;
                        if (d_nf & (1<<8)) dpan = -V->pan;
                        if (voice_pan_lfo_active(V))
                            voice_lfo_pan_routing(V, V->pan + dpan);
                    }
                    // per-drum envelope
                    switch (V->inst) {
                    case INST_KICK: {
                        double t = age;
                        double dur = 0.35;
                        if (t >= dur) { V->active = 0; continue; }
                        double fenv = exp(-t*8.0);
                        env = fenv;
                        double pitch = 150.0 - 100.0*(t/dur);
                        if (pitch < 50) pitch = 50;
                        V->freq = (1-pow(t/dur,0.5))*100 + 50; // overridden each sample? okay
                        pitch = V->freq + dfreq;
                        if (dcents != 0) pitch *= pow(2.0, dcents/1200.0);
                        if (pitch < 0.01) pitch = 0.01;
                        // phase
                        V->phase += (2*M_PI * pitch)/SR;
                        double s = wt_sample(V->wt, V->phase/(2*M_PI)) * env;
                        mix_voice(V,s*damp_use*.9*drum_fade,vm);
                        break;
                    }
                    case INST_SNARE: {
                        double t = age;
                        double dur = 0.25;
                        if (t >= dur) { V->active = 0; continue; }
                        double env = exp(-t*10.0);
                        // noise + tone
                        double noise = ((double)rand()/RAND_MAX)*2-1;
                        double tone = wt_sample(V->wt, 200.0*audio_time); // fixed 200
                        double s = (0.7*noise + 0.3*tone)*env;
                        mix_voice(V,s*damp_use*.7*drum_fade,vm);
                        break;
                    }
                    case INST_HH: {
                        double t = age;
                        double dur = 0.08;
                        if (t >= dur) { V->active = 0; continue; }
                        double env = exp(-t*40.0);
                        double noise = ((double)rand()/RAND_MAX)*2-1;
                        // simple highpass: difference
                        static double prev = 0;
                        double hp = noise - prev; prev = noise*0.5 + prev*0.5; // crude
                        double s = hp*env;
                        mix_voice(V,s*damp_use*.5*drum_fade,vm);
                        break;
                    }
                    case INST_CP: {
                        double t = age;
                        double dur = 0.2;
                        if (t >= dur) { V->active = 0; continue; }
                        double env = exp(-t*12.0);
                        double noise = ((double)rand()/RAND_MAX)*2-1;
                        double s = noise*env;
                        mix_voice(V,s*damp_use*.6*drum_fade,vm);
                        break;
                    }
                    case INST_TOM: {
                        double t = age;
                        double dur = 0.3;
                        if (t >= dur) { V->active = 0; continue; }
                        double env = exp(-t*6.0);
                        double pitch = V->freq + dfreq;
                        if (dcents != 0) pitch *= pow(2.0, dcents/1200.0);
                        if (pitch < 0.01) pitch = 0.01;
                        V->phase += (2*M_PI * pitch)/SR;
                        double s = wt_sample(V->wt, V->phase/(2*M_PI))*env;
                        mix_voice(V,s*damp_use*.8*drum_fade,vm);
                        break;
                    }
                    default:
                        break;
                    }
                } else {
                    // synth with ADSR gate until note_off
                    // determine if released
                    if (!V->released && audio_time >= V->note_off_time) {
                        V->released = 1;
                        V->release_start_level = V->env;
                        V->release_time = audio_time;
                    }
                    double a = V->vatt >= 0 ? V->vatt : 0.005;
                    double d = V->vdec >= 0 ? V->vdec : 0.1;
                    double sus = V->vsus >= 0 ? V->vsus : 0.6;
                    double r = V->vrel >= 0 ? V->vrel : 0.15;
                    if (a < 0.001) a = 0.001;
                    if (d < 0) d = 0;
                    if (sus < 0) sus = 0;
                    if (sus > 1) sus = 1;
                    if (r < 0.005) r = 0.005;
                    // ADSR simple
                    double tgate = audio_time - V->start_time;
                    double envtarget = 0;
                    if (!V->released) {
                        if (tgate < a) envtarget = tgate/a;
                        else if (d > 0 && tgate < a+d) envtarget = 1.0 - (1.0-sus)*(tgate-a)/d;
                        else envtarget = sus;
                    } else {
                        double rt = audio_time - V->release_time;
                        if (rt >= r) {
                            envtarget = 0;
                            if (!(native_synth_effect(V->native_program) && audio_time<V->graph_end))
                                V->active = 0;
                        }
                        else envtarget = V->release_start_level * (1.0 - rt/r);
                    }
                    if (V->dsp.control.enabled)
                        V->env = dsp_envelope(age,V->gate_end-V->start_time,a,d,sus,r);
                    else V->env += (envtarget - V->env) * 0.02;
                    env = retiring_envelope(V,V->env);
                    /* one LFO per voice: triangle, sine, saw, square */
                    double freq = V->freq;
                    double amp = V->amp;
                    double pwuse = V->pw;
                    if (V->dsp.control.enabled && V->dsp.control.p[DSP_PWRATE] > 0) {
                        const double *p = V->dsp.control.p;
                        pwuse += sin(2*M_PI*age*p[DSP_PWRATE])*p[DSP_PWSWEEP];
                    }
                    /* Generic voice LFO slots (gain, source Hz, sample
                       cents, pan); see voice_lfo_step_all. The onset quantum
                       holds the static values while the deployed worklet
                       leaves its first block unwritten. */
                    double pan_lfo = 0, cents_lfo = 0;
                    int lfo_nf = 0;
                    /* The FM quantum about to refill renders 128 modulator
                       frames at once; precompute the per-frame worklet
                       outputs from the pre-step phases so the fill bends
                       each operator per sample like the a-rate AudioParam.
                       The hold gate mirrors the stepping below, keeping the
                       legacy zero while the deployed first block is silent. */
                    double fm_traj[16][128];
                    const double *fm_traj_p = NULL;
                    if (V->dsp.fm_active && V->dsp.fm_frame >= 128 &&
                        age >= V->lfo_hold && voice_fm_traj(V, fm_traj))
                        fm_traj_p = &fm_traj[0][0];
                    if (age >= V->lfo_hold) {
                        voice_lfo_step_all(V, &amp, &freq, &cents_lfo, &pan_lfo, &lfo_nf);
                        if (lfo_nf & (1<<2)) amp = 1.0;
                        if (lfo_nf & (1<<5)) freq = 440.0;
                        if (lfo_nf & (1<<7)) cents_lfo = 0.0;
                        if (lfo_nf & (1<<8)) pan_lfo = -V->pan;
                        if (cents_lfo != 0) {
                            freq *= pow(2.0, cents_lfo/1200.0);
                            if (freq < 0.01) freq = 0.01;
                        }
                    }
                    if (age >= V->lfo_hold && voice_pan_lfo_active(V))
                        voice_lfo_pan_routing(V, V->pan + pan_lfo);
                    // oscillator
                    /* Live-vocoder voices run the raw oscillator; the
                       transform applies the stretch factor per block. */
                    freq = dsp_frequency_traj(&V->dsp,freq*(V->live_voc>0?1:(V->stretch_factor > 0 ? V->stretch_factor : 1)),V->age,V->gate_end-V->start_time,fm_traj_p);
                    /* OscillatorNode clamps frequency to ±Nyquist and keeps
                       advancing phase there. A sine fades out across the top
                       third-octave because that partial is culled. */
                    double render_freq=freq;
                    float sine_gain=1;
                    if (V->dsp.fm_active) {
                        double nyquist=SR*.5;
                        if (render_freq>nyquist) render_freq=nyquist;
                        else if (render_freq<-nyquist) render_freq=-nyquist;
                        sine_gain=dsp_oscillator_nyquist_gain((float)render_freq);
                    }
                    double phaseinc = (2*M_PI * render_freq)/SR;
                    double sample = 0;
                    int w = V->inst;
                    if (V->live_voc > 0) {
                        /* Streaming vocoder: whole absolute blocks are
                           refilled ahead, then one transformed sample per
                           frame is consumed through the identical
                           downstream chain. */
                        long long sn = llround(audio_time*SR);
                        float lo = 0;
                        live_vocoder_consume(V, sn, &lo, NULL);
                        sample = lo;
                        /* Raw switch sources carry no periodic-table gain
                           match; saw/square need it like the scalar path. */
                        sample *= V->waveform_gain>0?V->waveform_gain:1;
                    } else {
                    switch (w) {
                        case INST_SINE: sample = sin(V->phase)*sine_gain; break;
                        case INST_WT: {
                            double pos = V->wtpos / WT_SIZE;
                            sample = wt_sample(V->wt, pos);
                            V->wtpos += render_freq * WT_SIZE / SR;
                            if (V->wtpos >= WT_SIZE) V->wtpos -= WT_SIZE * floor(V->wtpos / WT_SIZE);
                            break;
                        }
                        case INST_SAW: sample = 2.0*(V->phase/(2*M_PI) - floor(V->phase/(2*M_PI)+0.5)); break;
                        case INST_SQUARE:
                            if (pwuse >= 0.0) {
                                if (pwuse < 0.05) pwuse = 0.05;
                                if (pwuse > 0.95) pwuse = 0.95;
                                double u = V->phase / (2.0 * M_PI);
                                u -= floor(u);
                                sample = (u < pwuse) ? 1.0 : -1.0;
                            } else {
                                sample = (sin(V->phase) >= 0) ? 1.0 : -1.0;
                            }
                            break;
                        case INST_TRI: {
                            double t = V->phase/(2*M_PI); t -= floor(t);
                            sample = 4.0*fabs(t-0.5)-1.0; break;
                        }
                        case INST_NOISE:
                            sample=V->dsp.control.enabled?dsp_source_noise(&V->dsp):((double)rand()/RAND_MAX)*2-1; break;
                        case INST_PINK: case INST_BROWN:
                            sample=V->dsp.control.enabled?dsp_source_noise(&V->dsp):dsp_noise(&V->dsp,w==INST_PINK?1:2); break;
                        case INST_SUPERSAW:
                            if (audio_time+1e-10>=V->source_begin) sample=dsp_supersaw(&V->dsp,render_freq);
                            else V->dsp.supersaw_l=V->dsp.supersaw_r=0;
                            break;
                        case INST_PULSE:
                            if (audio_time+1e-10>=V->source_begin) sample=dsp_pulse(&V->dsp,(float)render_freq);
                            break;
                        case INST_ADDITIVE: sample = dsp_additive(&V->dsp,V->phase,render_freq); break;
                        default: sample = sin(V->phase)*sine_gain; break;
                    }
                    if (V->dsp.control.enabled) {
                        switch (V->inst) {
                        case INST_SAW:
                            sample=dsp_oscillator(0,V->phase,render_freq,.5);
                            break;
                        case INST_SQUARE:
                            sample=dsp_oscillator(1,V->phase,render_freq,
                                pwuse >= 0 ? pwuse : .5);
                            break;
                        case INST_TRI:
                            sample=dsp_oscillator(2,V->phase,render_freq,.5);
                            break;
                        default:
                            break;
                        }
                    }
                    if (V->lpf_hz > 0.0) {
                        sample = apply_lpf(V, sample, voice_fc(V, V->lpf_hz));
                    }
                    sample *= V->waveform_gain>0?V->waveform_gain:1;
                    if (V->dsp.control.noise_mix>0 && (w==INST_SINE || w==INST_SAW ||
                        w==INST_SQUARE || w==INST_TRI || w==INST_ADDITIVE)) {
                        double wet=V->dsp.control.noise_mix;
                        double dry_gain=wet<.5?1:2-2*wet;
                        double wet_gain=wet>.5?1:2*wet;
                        sample=sample*dry_gain+dsp_source_noise(&V->dsp)*wet_gain;
                    }
                    V->phase += phaseinc;
                    if (V->phase > 2*M_PI || V->phase < -2*M_PI) V->phase = fmod(V->phase,2*M_PI);
                    } /* end non-live oscillator source */
                    if (native_synth_effect(V->native_program)) {
                        double source_gain=env*(V->dsp.control.enabled && w!=INST_PULSE?.3:1);
                        if (w==INST_SUPERSAW) mix_graph_effect(V,V->dsp.supersaw_l*source_gain,V->dsp.supersaw_r*source_gain,vm);
                        else mix_graph_effect(V,sample*source_gain,sample*source_gain,vm);
                        V->age+=dt; continue;
                    }
                    V->age += dt;
                    /* Live-vocoder voices carry the source ADSR in the
                       staged input; the drain keeps only the release fade
                       (the deployed release node), which the retiring
                       envelope then folds in for stolen voices. */
                    if (V->live_voc > 0) {
                        env = 1.0;
                        if (V->released) {
                            double rr = V->vrel >= 0 ? V->vrel : 0.15;
                            if (rr < 0.005) rr = 0.005;
                            double rt = audio_time - V->release_time;
                            env = rt < rr ? V->release_start_level*(1.0-rt/rr) : 0.0;
                        }
                        env = retiring_envelope(V, env);
                    }
                    double smp = sample * env * amp;
                    /* Superdough oscillator sources have a fixed 0.3 gain
                       before the amplitude envelope and effects. */
                    transient_set_gain(V,amp);
                    if (V->dsp.control.enabled && w!=INST_PULSE) { smp *= .3; amp *= .3; }
                    if (V->inst == INST_SUPERSAW) mix_supersaw(V,env*amp,vm);
                    else mix_voice(V,smp,vm);
                    (void)age;
                    continue;
                }
                V->age += dt;
            }
            /* Shared orbit-line LFOs step here rather than in
               voice_lfo_step_all: the deployed worklet renders whole
               blocks whose start precedes end, so the orbit sum must
               continue past voice silence through orbit_lfo_end. Slots
               are disjoint from the voice-stepped set. */
            for (int i = 0; i < VOICE_SLOTS; i++) {
                Voice *ov = &voices[i];
                if (!ov->has_orbit_lfo) continue;
                if (!(audio_time < ov->orbit_lfo_end - 1e-9)) continue;
                if (ov->age < ov->lfo_hold) continue;
                int oorbit = ov->orbit;
                if (oorbit < 0 || oorbit >= N_ORBITS) continue;
                for (int li = 0; li < LFO_SLOTS; li++) {
                    LfoSlot *sl = &ov->vlfo[li];
                    int t = sl->tgt;
                    if (t < GEN_TGT_BASE || t >= GEN_TGT_BASE + NGEN ||
                        !(sl->hz > 0.0)) continue;
                    int gi = t - GEN_TGT_BASE;
                    if (gi != GEN_DELAYTIME && gi != GEN_DELAYFB && gi != GEN_DJF) continue;
                    /* Shared orbit-line targets sum onto one AudioParam per
                       orbit. The worklet writes float output. */
                    double g = (float)lfo_slot_output(sl, ov->lfo_phase[li]);
                    if (isfinite(g)) {
                        if (gi == GEN_DELAYTIME) orbit_lfo_dt[oorbit] += g;
                        else if (gi == GEN_DELAYFB) orbit_lfo_fb[oorbit] += g;
                        else orbit_djf_lfo[oorbit] += g;
                    }
                    ov->lfo_phase[li] += (2.0 * M_PI * sl->hz) / SR;
                    if (ov->lfo_phase[li] > 2.0 * M_PI)
                        ov->lfo_phase[li] -= 2.0 * M_PI *
                            floor(ov->lfo_phase[li] / (2.0 * M_PI));
                }
            }
            /* The DJF worklet reads its value input's first sample per
               block, so latch each orbit's LFO sum at block starts
               (audio-time grid). After the LFO window the sum stays zero
               and the base value rules. */
            {
                unsigned long long sn = (unsigned long long)(audio_time * SR + 0.5);
                if (sn % 128 == 0)
                    for (int o = 0; o < N_ORBITS; o++) orbit_djf_latched[o] = orbit_djf_lfo[o];
            }
            csound_program_sample(csound_program,&cs_l,&cs_r);
            for (int o = 0; o < N_ORBITS; o++) {
                duck_g[o] = orbit_duck_gain(o);
                duck_t[o] += dt;
            }
            /* Staged blocks publish their scope taps after routing the whole
               block, in the same per-frame order. */
            if (!block_staging) pattern_scope_publish();
            if (!block_lock_held) pthread_mutex_unlock(&voice_lock);
        } else {
            if (!block_lock_held) pthread_mutex_lock(&voice_lock);
            double discard_l = 0, discard_r = 0;
            csound_program_sample(csound_program,&discard_l,&discard_r);
            for (int o = 0; o < N_ORBITS; o++) {
                duck_g[o] = orbit_duck_gain(o);
                duck_t[o] += 1.0 / SR;
            }
            pattern_scope_publish();
            if (!block_lock_held) pthread_mutex_unlock(&voice_lock);
        }
        frame_cs_l[j]=cs_l; frame_cs_r[j]=cs_r;
        for (int o = 0; o < N_ORBITS; o++) frame_duck_g[j][o]=duck_g[o];
#ifdef TOMPOUCE_RENDER_PROFILE
        atomic_fetch_add(&section_voice,audio_cycles()-c_voice);
#endif
        }
        if (block_staging) {
            VoiceMixBlock orbit_blocks[N_ORBITS];
            memset(orbit_blocks,0,sizeof(orbit_blocks));
            for (int o=0;o<N_ORBITS;o++)
                for (unsigned j=0;j<RENDER_BLOCK_FRAMES;j++)
                    orbit_blocks[o].room_size[j]=-1;
            memset(frame_scope,0,sizeof(frame_scope));
            double frame_analyser[RENDER_BLOCK_FRAMES][N_ANALYSERS];
            memset(frame_analyser,0,sizeof(frame_analyser));
            for (unsigned ai=0;ai<active_count;ai++) {
                int slot=active_slots[ai];
                unsigned mask=0;
                for (unsigned j=0;j<RENDER_BLOCK_FRAMES;j++)
                    if (block_staged[slot][j]) mask|=1u<<j;
                if (!mask) continue;
                int orbit=voices[slot].orbit;
                if (orbit<0 || orbit>=N_ORBITS) orbit=0;
                double scope[RENDER_BLOCK_FRAMES]={0};
                unsigned scope_mask=voices[slot].scope_mask;
                int analyser=voices[slot].analyser_id;
                int tap=scope_mask || (analyser>0 && analyser<=N_ANALYSERS);
                render_block_route_mask_scope(&voices[slot],block_input_l[slot],
                    block_input_r[slot],&orbit_blocks[orbit],mask,
                    tap?scope:NULL);
                for (unsigned m=scope_mask, i=0;m;i++,m>>=1)
                    if ((m&1u) && voices[slot].scope_generation==pattern_scope_generation[i])
                        for (unsigned j=0;j<RENDER_BLOCK_FRAMES;j++)
                            if (mask&(1u<<j)) frame_scope[j][i]+=scope[j];
                if (analyser>0 && analyser<=N_ANALYSERS &&
                    voices[slot].scope_generation==analyser_generation[analyser-1])
                    for (unsigned j=0;j<RENDER_BLOCK_FRAMES;j++)
                        if (mask&(1u<<j)) frame_analyser[j][analyser-1]+=scope[j];
            }
            for (unsigned j=0;j<RENDER_BLOCK_FRAMES;j++) {
                memcpy(pattern_scope_frame,frame_scope[j],sizeof(pattern_scope_frame));
                memcpy(analyser_frame,frame_analyser[j],sizeof(analyser_frame));
                pattern_scope_publish();
            }
            for (int o=0;o<N_ORBITS;o++) for (unsigned j=0;j<RENDER_BLOCK_FRAMES;j++) {
                VoiceMix *m=&frame_mixes[j][o];
                m->left=orbit_blocks[o].left[j];
                m->right=orbit_blocks[o].right[j];
                m->delay_l=orbit_blocks[o].delay_l[j];
                m->delay_r=orbit_blocks[o].delay_r[j];
                m->room_l=orbit_blocks[o].room_l[j];
                m->room_r=orbit_blocks[o].room_r[j];
                m->room_size=orbit_blocks[o].room_size[j];
            }
            soa_bank_sync_back();
            pthread_mutex_unlock(&voice_lock);
            block_lock_held=0;
            block_staging=0;
        } else if (block_lock_held) {
            soa_bank_sync_back();
            pthread_mutex_unlock(&voice_lock);
            block_lock_held=0;
        }
        for (unsigned j=0;j<count;j++) {
            frame_live_l[j]=0;
            frame_live_r[j]=0;
        }
        live_lv2_mix(frame_live_l,frame_live_r,(unsigned)count);
        if (!render_active) {
            for (unsigned j=0;j<count;j++) {
                frame_live_l[j]=0;
                frame_live_r[j]=0;
            }
        }
        for (unsigned long j=0;j<count;j++) {
        audio_time=frame_times[j];
        VoiceMix *mixes=frame_mixes[j];
        double cs_l=frame_cs_l[j], cs_r=frame_cs_r[j];
        double L=0, R=0;
        double *duck_g=frame_duck_g[j];
#ifdef TOMPOUCE_RENDER_PROFILE
        unsigned long long c_fx=audio_cycles();
#endif
        for (int o = 0; o < N_ORBITS; o++) {
            native_reverb(o, &mixes[o]);
            orbit_delay(o, &mixes[o]);
            orbit_djf_process(o, &mixes[o]);
            L += mixes[o].left * duck_g[o];
            R += mixes[o].right * duck_g[o];
        }
#ifdef TOMPOUCE_RENDER_PROFILE
        atomic_fetch_add(&section_fx,audio_cycles()-c_fx);
        unsigned long long c_master=audio_cycles();
#endif
        L += cs_l + frame_live_l[j];
        R += cs_r + frame_live_r[j];
        /* ---- master fx chain (all params plain doubles, lock-free) ---- */
        {
            int fx_on = fx_drive > 0.001 || fx_cutoff < 0.999 ||
                        fx_delay > 0.001 || fx_verb > 0.001;
            if (fx_on) {
                /* drive: pre-gain into saturation */
                if (fx_drive > 0.001) {
                    double g = 1.0 + 3.0 * fx_drive;
                    L = tanh(g * L);
                    R = tanh(g * R);
                }
                /* lowpass: one-pole, 200Hz..18kHz */
                {
                    static double lp_l = 0, lp_r = 0;
                    double fc = 200.0 * pow(90.0, fx_cutoff < 0 ? 0 : (fx_cutoff > 1 ? 1 : fx_cutoff));
                    double a = 1.0 - exp(-2.0 * 3.141592653589793 * fc / SR);
                    lp_l += a * (L - lp_l);
                    lp_r += a * (R - lp_r);
                    L = lp_l; R = lp_r;
                }
                /* schroeder verb: 4 combs + 2 allpass, mono-ized send */
                {
                    #define NCB 4
                    static float cb[NCB][1400];
                    static int cp[NCB] = {0};
                    static const int cl[NCB] = {1116, 1188, 1277, 1356};
                    static float ap[2][600];
                    static int app[2] = {0};
                    static const int apl[2] = {556, 441};
                    double mono = (L + R) * 0.5 * fx_verb;
                    double rev = 0;
                    for (int k = 0; k < NCB; k++) {
                        float d = cb[k][cp[k]];
                        cb[k][cp[k]] = (float)(mono + d * 0.84);
                        if (++cp[k] >= cl[k]) cp[k] = 0;
                        rev += d;
                    }
                    rev *= 0.25;
                    for (int k = 0; k < 2; k++) {
                        float d = ap[k][app[k]];
                        ap[k][app[k]] = (float)(rev + d * 0.5);
                        if (++app[k] >= apl[k]) app[k] = 0;
                        rev = d - (float)rev * 0.5;
                    }
                    L += rev * 0.4;
                    R += rev * 0.4;
                }
            }
        }
        /* TUI `fx delay` is its own master send. Pattern `.delay()` uses orbit_delay.
           Keep ticking after the knob returns to 0 so the tail can finish. */
        {
            static float dbuf[2][ORBIT_DELAY];
            static int dpos = 0;
            double b = effect_bpm;
            double dt = 0.75 * 60.0 / b;
            if (dt > 1.99) dt = 1.99;
            int dl = (int)(dt * SR);
            if (dl < 1) dl = 1;
            if (dl >= ORBIT_DELAY) dl = ORBIT_DELAY - 1;
            int rp = dpos - dl;
            if (rp < 0) rp += ORBIT_DELAY;
            float de_l = dbuf[0][rp], de_r = dbuf[1][rp];
            double send = fx_delay > 0.001 ? fx_delay : 0;
            dbuf[0][dpos] = (float)(L * send + de_l * 0.5);
            dbuf[1][dpos] = (float)(R * send + de_r * 0.5);
            if (++dpos >= ORBIT_DELAY) dpos = 0;
            if (send > 0 || de_l > 1e-5f || de_l < -1e-5f || de_r > 1e-5f || de_r < -1e-5f) {
                L += de_l;
                R += de_r;
            }
        }
        /* DC blocker + tanh soft-clip limiter (replaces hard clip) */
        if (atomic_load_explicit(&reference_mode,memory_order_relaxed) == 1) {
            /* Offline web-reference PCM: Superdough's destination gain is
               unity and PCM gates pin this exact clamp. */
            L = fmax(-1,fmin(1,L)); R = fmax(-1,fmin(1,R));
        } else {
            static double dc_l = 0, dc_r = 0, lp_l = 0, lp_r = 0;
            double x = L - dc_l + 0.995 * lp_l;
            dc_l = L; lp_l = x; L = x;
            x = R - dc_r + 0.995 * lp_r;
            dc_r = R; lp_r = x; R = x;
            L = tanh(1.2 * L) * 1.1995;
            R = tanh(1.2 * R) * 1.1995;
        }
#ifdef TOMPOUCE_RENDER_PROFILE
        atomic_fetch_add(&section_master,audio_cycles()-c_master);
#endif
        /* All backends consume this bus, including held Csound notes and
           effect tails. Unity preserves the existing PCM operation order. */
        if (output_gain==0) L=R=0;
        else if (output_gain!=1) { L*=output_gain; R*=output_gain; }
        out[(base+j)*2] = (float)L;
        out[(base+j)*2+1] = (float)R;
        for (int t=1;t<=AUDIO_OUTPUT_NAMED_MAX;t++) {
            float *buffer=out_target_buffers[t];
            if (!buffer) continue;
            double gain=output_gain;
            buffer[(base+j)*2]=(float)(target_dry_l[t]*gain);
            buffer[(base+j)*2+1]=(float)(target_dry_r[t]*gain);
        }
        /* scope tap: lock-free ring for the viz pane (single writer) */
        scope_buf[scope_pos & (SCOPE_N - 1)] = (float)((L + R) * 0.5);
        scope_pos++;
        }
        base += count;
        audio_time=frame_times[count-1]+1.0/SR;
    }
    return paContinue;
}

static void render_output(float *output, unsigned long frames) {
    int policy=0;
    struct sched_param parameter={0};
    if (pthread_getschedparam(pthread_self(),&policy,&parameter)==0) {
#ifdef SCHED_RESET_ON_FORK
        policy &= ~SCHED_RESET_ON_FORK;
#endif
        atomic_store(&render_rt_priority,
            policy==SCHED_FIFO || policy==SCHED_RR ? parameter.sched_priority : 0);
    } else
        atomic_store(&render_rt_priority,0);
    (void)pa_callback(NULL,output,frames,NULL,0,NULL);
    unsigned peak=0;
    for (unsigned long i=0;i<frames*2;i++) {
        float sample=fabsf(output[i]);
        unsigned units=(unsigned)(sample*1000000.0f);
        if (units>peak) peak=units;
    }
    unsigned previous=atomic_load(&peak_units);
    while (peak>previous && !atomic_compare_exchange_weak(&peak_units,&previous,peak)) {}
}

void audio_init(void) {
    live_lv2_shutdown();
    convolution_simd_init();
    wt_init();
#ifdef __linux__
    snd_lib_error_set_handler(alsa_silent);
#endif
    midi_init();
    memset(voices, 0, sizeof(voices));
    active_voice_reset();
    retirement_overflow=0;
    pending_duck_count=0; pending_duck_serial=0;
    duck_error_count=0; duck_error_overflow=0;
    pending_delay_count=0; pending_delay_serial=0;
    memset(web_delay_created,0,sizeof(web_delay_created));
    memset(room_created,0,sizeof(room_created));
    memset(room_stereo_until,0,sizeof(room_stereo_until));
    atomic_store(&prepared_rooms,0);
    room_failures=0;
    room_error_count=0;
    atomic_store(&created_orbits,0);
    memset(web_duck,0,sizeof(web_duck));
    playing = 1;
    audio_live_randomize();
    silent_clock=!audio_output_start(render_output,audio_block_frames);
    if (silent_clock) silent_clock_origin=now_seconds()-audio_time;
}
void audio_shutdown(void) {
    stop_room_worker();
    carla_shutdown();
    midi_shutdown();
    audio_output_stop();
    silent_clock=0;
    for (int i=0;i<VOICE_SLOTS;i++) {
        native_synth_state_free(voices[i].native_state); voices[i].native_state=NULL;
        native_synth_state_free(voices[i].native_right); voices[i].native_right=NULL;
        stretch_release(voices[i].stretch_buffer); voices[i].stretch_buffer=NULL;
    }
    audio_set_csound(NULL);
}
void audio_toggle_play(int on) {
    playing = on ? 1 : 0;
    if (on) { audio_peak_reset(); soa_bank_reset(); }
    else {
        live_lv2_all_notes_off();
        carla_stop_all();
    }
}
int audio_is_playing(void) { return playing; }
int audio_is_stream_active(void) {
    return audio_output_active();
}
const char *audio_backend_name(void) { return audio_output_name(); }

const char *audio_inst_name(int inst) {
    switch (inst) {
        case INST_SINE: return "sine";
        case INST_SAW: return "saw";
        case INST_SQUARE: return "square";
        case INST_TRI: return "tri";
        case INST_NOISE: return "noise";
        case INST_KICK: return "kick";
        case INST_SNARE: return "snare";
        case INST_HH: return "hh";
        case INST_CP: return "clap";
        case INST_TOM: return "tom";
        case INST_WT: return "wt";
        case INST_SUPERSAW: return "supersaw";
        case INST_PULSE: return "pulse";
        case INST_PINK: return "pink";
        case INST_BROWN: return "brown";
        case INST_ADDITIVE: return "additive";
        case INST_NATIVE: return "native";
        default: return "?";
    }
}

int audio_active_voices(void) {
    int n = 0;
    pthread_mutex_lock(&voice_lock);
    for (int i = 0; i < MAX_VOICES; i++)
        if (voices[i].active) n++;
    pthread_mutex_unlock(&voice_lock);
    return n;
}

int audio_retiring_voices(void) {
    int n = 0;
    pthread_mutex_lock(&voice_lock);
    for (int i = MAX_VOICES; i < VOICE_SLOTS; i++)
        if (voices[i].active) n++;
    pthread_mutex_unlock(&voice_lock);
    return n;
}

void audio_voice_stats(int *active_out, int by_inst[10]) {
    int n = 0;
    int tmp[10] = {0};
    pthread_mutex_lock(&voice_lock);
    for (int i = 0; i < MAX_VOICES; i++) {
        if (!voices[i].active) continue;
        n++;
        int k = voices[i].inst;
        if (k >= 0 && k < 10) tmp[k]++;
    }
    pthread_mutex_unlock(&voice_lock);
    if (active_out) *active_out = n;
    if (by_inst) memcpy(by_inst, tmp, sizeof(tmp));
}
