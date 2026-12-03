#ifndef COLLAB_CLOCK_H
#define COLLAB_CLOCK_H
#include <stddef.h>
#include <stdint.h>
/* Jam Mode clock filter (docs/multiplayer.md §8.2-8.6).
   Pure and deterministic: NTP-style offset sampling over the same
   WebSocket, min-delay gate, weighted least-squares drift fit, plus the
   audio↔monotonic mapping and the per-iteration correction decision.
   All times are microseconds; m is the client monotonic clock, S the
   director monotonic clock, a the audio clock. No I/O, no threads,
   no allocation. */
#define CC_SAMPLES 64
#define CC_MIN_WINDOW 32
#define CC_MIN_FIT 8
#define CC_WINDOW_US (120u*1000000u)
#define CC_MAX_DRIFT 0.0005 /* 500 ppm: larger means bad samples/step */
#define CC_AUDIO_SAMPLES 256
#define CC_AUDIO_WINDOW_US (30u*1000000u)
#define CC_AUDIO_MAX_SKEW 0.001 /* |rho - 1| above this falls back to rho = 1 */
/* Correction decision (§8.6): none (dead band), slew the next window, or
   re-anchor at the next integer cycle. */
#define CC_CORRECT_NONE 0
#define CC_CORRECT_SLEW 1
#define CC_CORRECT_REANCHOR 2
#define CC_SLEW_STEP_MAX 0.5 /* ms: at most 1% over 50 ms windows */
typedef struct {
    uint64_t m[CC_SAMPLES];
    double theta[CC_SAMPLES];
    double delta[CC_SAMPLES];
    unsigned start;
    unsigned count;
    /* Fit results, refreshed by cc_add_sample. */
    uint64_t m_ref;
    double alpha;
    double beta;
    double epsilon;
    double delta_min;
    unsigned n_fit;
    int have_fit;
    int reset_recommended;
    /* Audio mapping a(m) = gamma + rho*(m - m_ref_a) (§8.4). */
    uint64_t am[CC_AUDIO_SAMPLES];
    double aa[CC_AUDIO_SAMPLES];
    unsigned a_start;
    unsigned a_count;
    uint64_t m_ref_a;
    double gamma;
    double rho;
    int have_audio_fit;
    /* Trusted for steering: set when a real least-squares fit lands
       inside the skew bound. The rho = 1 fallbacks (too few samples,
       degenerate window, wild skew) and the silent pin stay fittable
       for mapping but never steer the generator. */
    int audio_trusted;
} CollabClock;
void cc_init(CollabClock *cc);
/* One ping round: t0=m_send, t1=S_recv, t2=S_send, t3=m_recv.
   Returns 1 when stored (and the fit refreshed), 0 on invalid input. */
int cc_add_sample(CollabClock *cc, uint64_t t0, uint64_t t1, uint64_t t2,
    uint64_t t3);
/* S(m) = m + alpha + beta*(m - m_ref); identity until the first fit. */
double cc_server_time(const CollabClock *cc, uint64_t m);
/* Inverse m(S), rounded to the nearest microsecond, clamped at zero. */
uint64_t cc_client_time(const CollabClock *cc, double s);
/* Audio mapping (§8.4): a(m) = gamma + rho*(m - m_ref_a), all
   microsecond-domain (m monotonic µs, a audio µs). Fit over the last
   30 s with MAD-robust 3-sigma rejection; falls back to rho = 1 on
   wild skew. */
/* Silent clock: rho is exactly 1 and gamma the known origin. */
void cc_audio_pin_silent(CollabClock *cc, uint64_t m, double a);
/* One generator sample pair (m, a), both microseconds. Returns 1 when
   stored, 0 on bad input. */
int cc_audio_add_sample(CollabClock *cc, uint64_t m, double a);
/* Audio microseconds for monotonic m; NaN until the first audio fit. */
double cc_audio_time(const CollabClock *cc, uint64_t m);
/* Correction for misalignment e = a_planned - a_sch in milliseconds (§8.6).
   Returns CC_CORRECT_NONE/SLEW/REANCHOR; *slew_ms gets the window shift
   for SLEW (0 otherwise). Any epoch change forces a re-anchor. */
int cc_correction(double e_ms, int epoch_changed, double *slew_ms);
/* Absurd-error gate (§8.6): a correction beyond this cannot come from a
   synced room (healthy rooms correct ms-scale drift; tempo epochs land
   close). Adopting it would poison the window — and the catch-up path
   can then teleport the cursor millions of cycles out, after which
   every later error is lever-amplified fit noise that never converges.
   The caller must re-acquire room-now instead. */
#define CC_REANCHOR_ABSURD_MS 5000.0
int cc_reanchor_absurd(double e_ms);
/* Console heartbeat for re-anchors: the correction loop can fire every
   generator tick, so the log line is throttled — first event always
   prints, then at most one per 10 s. Suppressed events accumulate in
   the same struct for the summary line. No I/O; the caller formats. */
typedef struct {
    double last_at;
    unsigned long long suppressed;
    double worst_ms;
} CcReanchorLog;
#define CC_REANCHOR_LOG_INIT { -1.0e9, 0, 0.0 }
/* 1 when a line is due for the event at now_s (caller prints, then
   cc_reanchor_log_done); 0 when counted as suppressed. */
int cc_reanchor_log_step(CcReanchorLog *st, double now_s, double mag_ms);
void cc_reanchor_log_done(CcReanchorLog *st, double now_s);
#endif
