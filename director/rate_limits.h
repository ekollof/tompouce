#ifndef DIRECTOR_LIMITS_H
#define DIRECTOR_LIMITS_H
#include <stddef.h>
#include <stdint.h>
/* Per-message-kind token buckets (§13.6). Rates are per member while
   joined; unknown/connection-level frames keep the coarse global bucket
   in director_session_receive. All state advances on explicit timestamps
   so unit tests can use fake clocks. */
typedef enum {
    RL_EVAL = 0,   /* eval_req: 2/s, burst 6 */
    RL_TEMPO,      /* tempo/transport/slot/room/kick/rekey admin: 2/s, 12 */
    RL_PING,       /* ping: 4/s, burst 16 */
    RL_PROFILE,    /* profile_update: 1/5s, burst 2 */
    RL_MSG,        /* sealed_msg/slider: 1/s, burst 5 */
    RL_INVITE,     /* invite create/revoke/list: 2/s, burst 10 */
    RL_NKINDS
} RateKind;
typedef struct {
    double tokens[RL_NKINDS];
    /* Per-kind refill timestamps: a shared stamp would let one kind's
       traffic steal another kind's refill window, throttling honest
       mixed traffic (eval + pings) below its configured rate. */
    uint64_t stamp_us[RL_NKINDS];
    /* Start of the current over-limit stretch, with over_set distinguishing
       "unset" from a genuine t=0 start. Past 30 s of it the peer is kicked
       (close the connection; rejoining re-authenticates, so this only
       breaks automated floods). */
    uint64_t over_since_us;
    int over_set;
} RateState;
void rl_init(RateState *r, uint64_t now_us);
/* Returns 1 when the frame may proceed (consumes one token). Returns 0
   when over the limit; sets *close_conn when the abuse is sustained
   (over 30 s), in which case the caller should close the connection. */
int rl_check(RateState *r, RateKind kind, uint64_t now_us, int *close_conn);
/* Error replies themselves are capped at one per second per session to
   keep error storms from becoming an amplifier. Updates *last_err_us on
   true. */
int rl_error_ok(uint64_t *last_err_us, uint64_t now_us);
uint64_t rl_drops_total(RateKind kind);
const char *rl_kind_name(RateKind kind);
#endif
