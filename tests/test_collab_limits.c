/* Rate-limit unit tests (§13.6): pure token-bucket logic against a fake
   clock, so refill windows, error throttling and the sustained-abuse
   cutoff are exact with no sleeps. */
#include "../director/rate_limits.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int failures=0;
static void check(int ok, const char *what, int line) {
    if (!ok) {
        fprintf(stderr,"collab limits FAILED at line %d: %s\n",line,what);
        failures++;
    }
}
#define CHECK(ok, what) check(!!(ok), what, __LINE__)
static int allowed(RateState *r, RateKind k, uint64_t now) {
    int close_conn=0;
    int ok=rl_check(r,k,now,&close_conn);
    if (close_conn) {
        fprintf(stderr,"unexpected sustained-abuse close\n");
        exit(1);
    }
    return ok;
}
int main(void) {
    /* Eval bucket: 2/s, burst 6. */
    {
        RateState r;
        int i, n=0;
        rl_init(&r,1000000u);
        for (i=0;i<6;i++) n+=allowed(&r,RL_EVAL,1000000u);
        CHECK(n==6,"eval burst 6");
        CHECK(!allowed(&r,RL_EVAL,1000000u),"eval 7th denied");
        /* Half a second refills one token at 2/s. */
        CHECK(allowed(&r,RL_EVAL,1500000u),"eval refills");
        CHECK(!allowed(&r,RL_EVAL,1500000u),"eval empty again");
        /* Three idle seconds refill the whole bucket. */
        CHECK(allowed(&r,RL_EVAL,4500000u),"eval refilled");
        n=0;
        for (i=0;i<5;i++) n+=allowed(&r,RL_EVAL,4500000u);
        CHECK(n==5,"eval burst restored");
    }
    /* Buckets are independent per kind. */
    {
        RateState r;
        int i;
        rl_init(&r,0);
        for (i=0;i<6;i++) CHECK(allowed(&r,RL_EVAL,0),"drain eval");
        CHECK(!allowed(&r,RL_EVAL,0),"eval empty");
        CHECK(allowed(&r,RL_PING,0),"ping unaffected");
        CHECK(!allowed(&r,(RateKind)99,0),"bad kind denied");
    }
    /* One kind's traffic never steals another kind's refill: pings at
       t=10 must not eat the eval refill window. */
    {
        RateState r;
        int i;
        rl_init(&r,0);
        for (i=0;i<6;i++) CHECK(allowed(&r,RL_EVAL,0),"drain eval4");
        CHECK(!allowed(&r,RL_EVAL,0),"eval empty4");
        CHECK(allowed(&r,RL_PING,10000000u),"ping later");
        CHECK(allowed(&r,RL_EVAL,10000000u),"eval refilled despite ping");
    }
    /* Tempo admin: 2/s, burst 12. Room setup and moderation legitimately
       burst many slot ops (measured: 3 within 114 us, 7 within 215 ms in
       the flow test's mute/lock/quantum sequence), so the burst covers
       whole flurries while the sustained rate still stops floods. */
    {
        RateState r;
        int i, n=0;
        rl_init(&r,0);
        for (i=0;i<12;i++) n+=allowed(&r,RL_TEMPO,0);
        CHECK(n==12,"tempo burst 12");
        CHECK(!allowed(&r,RL_TEMPO,0),"tempo 13th denied");
        CHECK(allowed(&r,RL_TEMPO,500000u),"tempo refills in 0.5s");
    }
    /* Ping: 4/s, burst 16. */
    {
        RateState r;
        int i, n=0;
        rl_init(&r,0);
        for (i=0;i<16;i++) n+=allowed(&r,RL_PING,0);
        CHECK(n==16,"ping burst 16");
        CHECK(!allowed(&r,RL_PING,0),"ping 17th denied");
    }
    /* Profile: 1/5 s, burst 2. */
    {
        RateState r;
        rl_init(&r,0);
        CHECK(allowed(&r,RL_PROFILE,0),"profile 1");
        CHECK(allowed(&r,RL_PROFILE,0),"profile 2");
        CHECK(!allowed(&r,RL_PROFILE,0),"profile 3rd denied");
        CHECK(allowed(&r,RL_PROFILE,5000000u),"profile refills in 5s");
    }
    /* Sealed messages: 1/s, burst 5. Invite ops: 2/s, burst 10 (create/
       revoke/list cluster in lifecycle flows, so the burst covers a
       whole create-revoke-recreate-list sequence). */
    {
        RateState r;
        int i, n=0;
        rl_init(&r,0);
        for (i=0;i<5;i++) n+=allowed(&r,RL_MSG,0);
        CHECK(n==5,"msg burst 5");
        CHECK(!allowed(&r,RL_MSG,0),"msg 6th denied");
        n=0;
        for (i=0;i<10;i++) n+=allowed(&r,RL_INVITE,0);
        CHECK(n==10,"invite burst 10");
        CHECK(!allowed(&r,RL_INVITE,0),"invite 11th denied");
    }
    /* Drop counters: only over-limit frames count, per kind. */
    {
        RateState r;
        int i;
        uint64_t before=rl_drops_total(RL_PROFILE);
        rl_init(&r,0);
        CHECK(rl_drops_total(RL_PROFILE)==before,"no drops yet");
        for (i=0;i<2;i++) CHECK(allowed(&r,RL_PROFILE,0),"profile burst");
        CHECK(!allowed(&r,RL_PROFILE,0),"profile over");
        CHECK(rl_drops_total(RL_PROFILE)==before+1,"one profile drop");
        CHECK(rl_drops_total((RateKind)99)==0,"bad kind reads zero");
        CHECK(!strcmp(rl_kind_name(RL_PING),"ping"),"ping label");
        CHECK(!strcmp(rl_kind_name(RL_NKINDS),"unknown"),"unknown label");
    }
    /* Error replies are throttled to one per second. */
    {
        uint64_t last=0;
        CHECK(rl_error_ok(&last,1000000u),"first error ok");
        CHECK(!rl_error_ok(&last,1000000u),"error throttled");
        CHECK(!rl_error_ok(&last,1500000u),"still throttled");
        CHECK(rl_error_ok(&last,2000001u),"error after 1s");
        CHECK(!rl_error_ok(NULL,2000001u),"null guard");
    }
    /* Sustained abuse (>30 s over the limit) asks for a close, while
       refills below the burst keep counting as abuse. */
    {
        RateState r;
        int close_conn=0, i, t, k, allows=0, closes=0;
        rl_init(&r,0);
        for (i=0;i<6;i++) CHECK(rl_check(&r,RL_EVAL,0,&close_conn)==1 &&
            !close_conn,"drain");
        CHECK(rl_check(&r,RL_EVAL,0,&close_conn)==0 && !close_conn,
            "over starts window");
        for (t=1;t<=31;t++) {
            for (k=0;k<3;k++) {
                int ok=rl_check(&r,RL_EVAL,(uint64_t)t*1000000u,
                    &close_conn);
                if (ok) allows++;
                else if (close_conn) closes++;
            }
        }
        CHECK(allows>0,"refill still allows some");
        CHECK(closes>0,"sustained abuse closes");
    }
    /* Recovery clears the sustained window once the bucket is full. */
    {
        RateState r;
        int close_conn=0, i;
        rl_init(&r,0);
        for (i=0;i<6;i++) CHECK(allowed(&r,RL_EVAL,0),"drain2");
        CHECK(!rl_check(&r,RL_EVAL,0,&close_conn),"over2");
        CHECK(allowed(&r,RL_EVAL,10000000u),"recovers after idle");
        for (i=0;i<5;i++) CHECK(allowed(&r,RL_EVAL,10000000u),"drain3");
        CHECK(rl_check(&r,RL_EVAL,10000000u,&close_conn)==0 &&
            !close_conn,"fresh window, no close");
        /* One second later only the refill arrived: two sends go
           through, the third is over but far from sustained. */
        CHECK(rl_check(&r,RL_EVAL,11000000u,&close_conn)==1 &&
            !close_conn,"refill allows");
        CHECK(rl_check(&r,RL_EVAL,11000000u,&close_conn)==1 &&
            !close_conn,"refill allows again");
        CHECK(rl_check(&r,RL_EVAL,11000000u,&close_conn)==0 &&
            !close_conn,"1s over is tolerated");
    }
    /* A backwards clock never grants extra tokens or a bogus close. */
    {
        RateState r;
        int close_conn=0, i;
        rl_init(&r,100000000u);
        for (i=0;i<6;i++) CHECK(allowed(&r,RL_EVAL,100000000u),"drain3");
        CHECK(!rl_check(&r,RL_EVAL,100000000u,&close_conn) && !close_conn,
            "empty stays empty");
        CHECK(!rl_check(&r,RL_EVAL,50000000u,&close_conn) && !close_conn,
            "backwards clock is safe");
        CHECK(allowed(&r,RL_EVAL,100000000u+3000000u),
            "forward clock refills");
    }
    if (failures) return 1;
    printf("collab limits ok\n");
    return 0;
}
