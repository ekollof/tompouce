#include "rate_limits.h"
/* Process-wide drop counters for /metrics. Aggregate only: no member,
   room or address is recorded, only the kind that was over limit.
   Single-threaded event loop, no atomics needed. */
static uint64_t rl_drop_total[RL_NKINDS];
uint64_t rl_drops_total(RateKind kind) {
    if (kind<0 || kind>=RL_NKINDS) return 0;
    return rl_drop_total[kind];
}
const char *rl_kind_name(RateKind kind) {
    switch (kind) {
    case RL_EVAL: return "eval";
    case RL_TEMPO: return "tempo";
    case RL_PING: return "ping";
    case RL_PROFILE: return "profile";
    case RL_MSG: return "msg";
    case RL_INVITE: return "invite";
    case RL_NKINDS: break;
    }
    return "unknown";
}
static void rl_params(RateKind kind, double *rate, double *burst) {
    switch (kind) {
    case RL_EVAL:
        *rate=2.0;
        *burst=6.0;
        return;
    case RL_TEMPO:
        *rate=2.0;
        *burst=12.0;
        return;
    case RL_PING:
        *rate=4.0;
        *burst=16.0;
        return;
    case RL_PROFILE:
        *rate=0.2;
        *burst=2.0;
        return;
    case RL_MSG:
        *rate=1.0;
        *burst=5.0;
        return;
    case RL_INVITE:
        *rate=2.0;
        *burst=10.0;
        return;
    case RL_NKINDS:
        break;
    }
    *rate=1.0;
    *burst=1.0;
}
void rl_init(RateState *r, uint64_t now_us) {
    int k;
    if (!r) return;
    for (k=0;k<RL_NKINDS;k++) {
        double rate, burst;
        rl_params((RateKind)k,&rate,&burst);
        r->tokens[k]=burst;
        r->stamp_us[k]=now_us;
    }
    r->over_since_us=0;
    r->over_set=0;
}
int rl_check(RateState *r, RateKind kind, uint64_t now_us, int *close_conn) {
    double rate, burst, elapsed;
    int over;
    if (close_conn) *close_conn=0;
    if (!r || kind<0 || kind>=RL_NKINDS) return 0;
    rl_params(kind,&rate,&burst);
    /* Monotonic time only moves forward; ignore jumps back. Each kind
       refills on its own clock so interleaved kinds stay independent. */
    if (now_us>r->stamp_us[kind]) {
        elapsed=(double)(now_us-r->stamp_us[kind])/1000000.0;
        r->tokens[kind]+=elapsed*rate;
        if (r->tokens[kind]>burst) r->tokens[kind]=burst;
        r->stamp_us[kind]=now_us;
    }
    /* A fully refilled bucket means the sender is back under the rate:
       the over-limit stretch is over. Partial refills do not forgive an
       ongoing flood. */
    if (r->tokens[kind]>=burst) {
        r->over_since_us=0;
        r->over_set=0;
    }
    over=r->tokens[kind]<1.0;
    if (!over) {
        r->tokens[kind]-=1.0;
        return 1;
    }
    rl_drop_total[kind]++;
    if (!r->over_set) {
        r->over_since_us=now_us;
        r->over_set=1;
    }
    if (close_conn && now_us>=r->over_since_us &&
        now_us-r->over_since_us>30000000u)
        *close_conn=1;
    return 0;
}
int rl_error_ok(uint64_t *last_err_us, uint64_t now_us) {
    if (!last_err_us) return 0;
    if (now_us-*last_err_us<1000000u) return 0;
    *last_err_us=now_us;
    return 1;
}
