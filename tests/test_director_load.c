/* Director load shedding and hard bounds: 1 Hz lag sampling, join refusal,
   per-connection TX queue cap and the global session cap. session.c is
   included here with a small queue limit so the cap can be exercised
   without allocating 64 MiB. */
#include <assert.h>
#include <libwebsockets.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define DIRECTOR_SESSION_TX_MAX (256u*1024u)
static int writable_calls;
static int test_writable(struct lws *wsi) {
    (void)wsi;
    writable_calls++;
    return 0;
}
#define lws_callback_on_writable(wsi) test_writable(wsi)
#include "../director/session.c"
#include "../director/load.h"
static void check_lag(void) {
    director_load_reset(0);
    assert(director_load_tick(1000000u)==0);
    assert(!director_load_shedding());
    /* Exactly 50 ms is still healthy; one microsecond over sheds. */
    assert(director_load_tick(2050000u)==50000u);
    assert(!director_load_shedding());
    director_load_reset(0);
    assert(director_load_tick(1050001u)==50001u);
    assert(director_load_shedding());
    assert(director_load_lag_us()==50001u);
    assert(director_load_tick(2050002u)==1u);
    assert(!director_load_shedding());
    /* Sustained lateness keeps shedding until a sweep catches up. */
    director_load_reset(0);
    assert(director_load_tick(1100000u)==100000u);
    assert(director_load_shedding());
    assert(director_load_tick(2200000u)==100000u);
    assert(director_load_shedding());
    assert(director_load_tick(3200000u)==0);
    assert(!director_load_shedding());
    director_load_refuse_join();
    director_load_refuse_join();
    assert(director_load_refused_joins()==2);
    printf("load lag         ok\n");
}
static void check_connections(void) {
    unsigned capacity=director_session_capacity();
    DirectorSession **list;
    unsigned i;
    assert(capacity>=1 && capacity<=65536);
    director_sessions_init();
    director_session_set_limits(8,DIRECTOR_SESSION_TX_MAX);
    capacity=director_session_capacity();
    assert(capacity==8);
    assert(director_session_tx_max()==DIRECTOR_SESSION_TX_MAX);
    list=calloc(capacity,sizeof(*list));
    assert(list);
    for (i=0;i<capacity;i++) {
        list[i]=director_session_create(NULL);
        assert(list[i]);
    }
    assert(director_session_count()==capacity);
    assert(director_session_create(NULL)==NULL);
    for (i=0;i<capacity;i++) director_session_free(list[i]);
    assert(director_session_count()==0);
    free(list);
    printf("load connections ok\n");
}
static void check_queue(void) {
    static char chunk[64*1024];
    DirectorSession *session;
    unsigned sent=0;
    memset(chunk,0x5a,sizeof(chunk));
    director_sessions_init();
    session=director_session_create(NULL);
    assert(session);
    while (director_session_send(session,chunk,sizeof(chunk))) {
        sent++;
        assert(sent<16);
    }
    assert(session->tx_failed);
    assert(session->tx_bytes<=DIRECTOR_SESSION_TX_MAX);
    assert(sent>=1);
    assert(writable_calls>0);
    director_session_free(session);
    assert(director_session_count()==0);
    session=director_session_create(NULL);
    assert(session);
    assert(!director_session_send(session,chunk,
        (size_t)DIRECTOR_SESSION_TX_MAX+1));
    assert(session->tx_failed);
    assert(session->tx_bytes==0);
    director_session_free(session);
    printf("load queue       ok\n");
}
static void check_strike(void) {
    uint8_t pk[32]={0x5a};
    DirectorRoom *room=director_room_create("mfrggzdfmztwq2lknnwg23tpoa",
        NULL,1000000u);
    DirectorMember *member;
    assert(room);
    member=director_member_add(room,pk,0,1000000u);
    assert(member);
    assert(director_strike(room,member,1000000u)==1);
    assert(director_strike(room,member,1000000u+100000u)==2);
    assert(director_strike(room,member,1000000u+200000u)==3);
    /* The window is ten seconds; one microsecond past it starts over. */
    assert(director_strike(room,member,11100001u)==1);
    director_room_destroy(room);
    printf("load strike      ok\n");
}
int main(void) {
    check_lag();
    check_connections();
    check_queue();
    check_strike();
    printf("director load ok\n");
    return 0;
}
