#include "load.h"
static uint64_t expected_us;
static uint64_t lag_us;
static uint64_t refused_joins;
static int shedding;
void director_load_reset(uint64_t now_us) {
    expected_us=now_us+DIRECTOR_LOAD_INTERVAL_US;
    lag_us=0;
    refused_joins=0;
    shedding=0;
}
uint64_t director_load_tick(uint64_t now_us) {
    uint64_t lag=0;
    if (expected_us && now_us>expected_us) lag=now_us-expected_us;
    lag_us=lag;
    shedding=lag>DIRECTOR_LOAD_LAG_LIMIT_US;
    expected_us=now_us+DIRECTOR_LOAD_INTERVAL_US;
    return lag;
}
int director_load_shedding(void) {
    return shedding;
}
uint64_t director_load_lag_us(void) {
    return lag_us;
}
void director_load_refuse_join(void) {
    refused_joins++;
}
uint64_t director_load_refused_joins(void) {
    return refused_joins;
}
