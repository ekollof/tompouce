#ifndef DIRECTOR_LOAD_H
#define DIRECTOR_LOAD_H
#include <stdint.h>
/* Event-loop responsiveness sampling. The director's 1 Hz sweep compares
   its actual arrival against the expected one-second cadence; sustained
   lateness beyond 50 ms means new joins are shed until the loop catches
   up. Existing rooms keep running and their frames keep flowing. */
#define DIRECTOR_LOAD_INTERVAL_US 1000000ULL
#define DIRECTOR_LOAD_LAG_LIMIT_US 50000ULL
void director_load_reset(uint64_t now_us);
/* Update the shedding state from the sweep's arrival time. Returns the
   measured lag in microseconds. */
uint64_t director_load_tick(uint64_t now_us);
int director_load_shedding(void);
uint64_t director_load_lag_us(void);
/* Count joins refused by the shedding gate; surfaced in /metrics. */
void director_load_refuse_join(void);
uint64_t director_load_refused_joins(void);
#endif
