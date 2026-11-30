#ifndef COLLAB_CLOCK_H
#define COLLAB_CLOCK_H
#include <stddef.h>
#include <stdint.h>
/* Jam Mode clock filter (docs/multiplayer.md §8.2-8.3).
   Pure and deterministic: NTP-style offset sampling over the same
   WebSocket, min-delay gate, weighted least-squares drift fit.
   All times are microseconds; m is the client monotonic clock, S the
   director monotonic clock. No I/O, no threads, no allocation. */
#define CC_SAMPLES 64
#define CC_MIN_WINDOW 32
#define CC_MIN_FIT 8
#define CC_WINDOW_US (120u*1000000u)
#define CC_MAX_DRIFT 0.0005 /* 500 ppm: larger means bad samples/step */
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
#endif
