/* M4 clock filter unit test (docs/multiplayer.md §8.2-8.3, §17 table).
   Pure estimator against fake clocks: synthetic ping streams with a known
   offset (±10 s), drift (±200 ppm), jitter, outliers and a step. No sleeps,
   no network; deterministic LCG so failures reproduce. */
#include "../src/collab_clock.c"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
static uint64_t rng_state=0x12345678u;
static uint64_t rng_next(void) {
    rng_state^=rng_state<<13;
    rng_state^=rng_state>>7;
    rng_state^=rng_state<<17;
    return rng_state;
}
/* Uniform in [-1,1). */
static double rng_unit(void) {
    return (double)(rng_next()%2000000u)/1000000.0-1.0;
}
typedef struct {
    double offset;
    double drift;
    double fwd;
    double back;
    double jitter;
    double outlier_p;
    double outlier_add;
} NetModel;
/* True server time at client time m (µs) from stream start. */
static double true_server(uint64_t m, uint64_t m0, const NetModel *net) {
    return (double)m+net->offset+net->drift*((double)m-(double)m0);
}
/* One synthetic round through NetModel; symmetric processing delay 40 µs. */
static void feed_round(CollabClock *cc, uint64_t m, uint64_t m0,
    const NetModel *net) {
    double df, db, s_arr, t1, t2, t3;
    uint64_t u1, u2, u3;
    df=net->fwd+net->jitter*rng_unit();
    db=net->back+net->jitter*rng_unit();
    if (df<0.0) df=0.0;
    if (db<0.0) db=0.0;
    if ((double)(rng_next()%1000u)/1000.0<net->outlier_p) df+=net->outlier_add;
    s_arr=true_server(m,m0,net)+df;
    t1=s_arr;
    t2=s_arr+40.0;
    t3=(double)m+df+40.0+db;
    u1=(uint64_t)(t1+0.5);
    u2=(uint64_t)(t2+0.5);
    u3=(uint64_t)(t3+0.5);
    assert(cc_add_sample(cc,m,u1,u2,u3));
}
static void check_stream(const char *name, const NetModel *net, double bound) {
    CollabClock cc;
    uint64_t m0=1000000000u, m;
    unsigned k;
    double err, derr;
    cc_init(&cc);
    rng_state=0x12345678u;
    for (k=0;k<40;k++) {
        m=m0+(uint64_t)k*1000000u;
        feed_round(&cc,m,m0,net);
    }
    assert(cc.have_fit);
    m=m0+40u*1000000u;
    err=fabs(cc_server_time(&cc,m)-true_server(m,m0,net));
    assert(err<=bound && "offset estimate within delay bound");
    derr=fabs(cc.beta-net->drift);
    assert(derr<=5e-6 && "drift within 5 ppm");
    printf("clock %-12s ok (err %.1f us, drift %.2f ppm, eps %.1f us)\n",
        name,err,derr*1e6,cc.epsilon);
    (void)bound;
}
int main(void) {
    /* Symmetric 10 ms legs: delta ~20 ms, bound delta_min/2 + 0.5 ms. */
    {
        NetModel net={10000000.0,0.0,10000.0,10000.0,1000.0,0.0,0.0};
        check_stream("offset+10s", &net, 11000.0);
    }
    {
        NetModel net={-10000000.0,200e-6,10000.0,10000.0,1000.0,0.0,0.0};
        check_stream("drift+200ppm", &net, 11000.0);
    }
    {
        NetModel net={10000000.0,-200e-6,10000.0,10000.0,1000.0,0.0,0.0};
        check_stream("drift-200ppm", &net, 11000.0);
    }
    /* Asymmetric legs add bias no one-way method can remove; the bound
       still holds because it scales with the measured delay. */
    {
        NetModel net={10000000.0,50e-6,4000.0,16000.0,1000.0,0.0,0.0};
        check_stream("asymmetric", &net, 11000.0);
    }
    /* Outliers: 10% of rounds ride a +100 ms spike; the min-delay gate
       must keep the estimate inside the same bound. */
    {
        NetModel net={10000000.0,0.0,10000.0,10000.0,1000.0,0.10,100000.0};
        check_stream("outliers", &net, 11000.0);
    }
    /* Step: +100 ms jump halfway; the drift fit must flag reset. */
    {
        CollabClock cc;
        NetModel pre={10000000.0,0.0,10000.0,10000.0,500.0,0.0,0.0};
        NetModel post={10100000.0,0.0,10000.0,10000.0,500.0,0.0,0.0};
        uint64_t m0=2000000000u, m;
        unsigned k;
        cc_init(&cc);
        rng_state=0xabcdef01u;
        for (k=0;k<20;k++) {
            m=m0+(uint64_t)k*1000000u;
            feed_round(&cc,m,m0,&pre);
        }
        assert(!cc.reset_recommended);
        for (k=20;k<40;k++) {
            m=m0+(uint64_t)k*1000000u;
            feed_round(&cc,m,m0,&post);
        }
        assert(cc.reset_recommended && "step flags reset");
        /* Fresh instance on post-step samples converges to the new offset. */
        cc_init(&cc);
        for (k=0;k<30;k++) {
            m=m0+(uint64_t)(100+k)*1000000u;
            feed_round(&cc,m,m0+100u*1000000u,&post);
        }
        m=m0+140u*1000000u;
        assert(fabs(cc_server_time(&cc,m)-true_server(m,m0,&post))<=
            11000.0 && "post-step reconverges");
        assert(!cc.reset_recommended);
        printf("clock step         ok (reset flagged, reconverged)\n");
    }
    /* Invalid samples never enter the ring. */
    {
        CollabClock cc;
        cc_init(&cc);
        assert(!cc_add_sample(&cc,10,11,20,15));
        assert(!cc_add_sample(&cc,10,11,10,12));
        assert(!cc_add_sample(&cc,12,11,13,11));
        assert(!cc.have_fit);
        printf("clock invalid      ok\n");
    }
    /* Round trip: S(m) and m(S) invert within a microsecond. */
    {
        CollabClock cc;
        NetModel net={5000000.0,100e-6,8000.0,8000.0,500.0,0.0,0.0};
        uint64_t m0=3000000000u, m=m0+123456789u, back;
        double s;
        cc_init(&cc);
        rng_state=0x12345678u;
        for (unsigned k=0;k<30;k++)
            feed_round(&cc,m0+(uint64_t)k*1000000u,m0,&net);
        s=cc_server_time(&cc,m);
        back=cc_client_time(&cc,s);
        assert(llabs((long long)back-(long long)m)<=1);
        printf("clock roundtrip    ok\n");
    }
    /* Audio mapping: silent pin is exact; a skewed crystal fits within
       5 ppm and predicts within 100 us; 10% +5 ms spikes are rejected. */
    {
        CollabClock cc;
        uint64_t m0=4000000000u, m;
        unsigned k;
        cc_init(&cc);
        assert(isnan(cc_audio_time(&cc,m0)));
        cc_audio_pin_silent(&cc,m0,2000.5);
        assert(cc.have_audio_fit && cc.rho==1.0);
        assert(cc_audio_time(&cc,m0+500)==2500.5);
        assert(!cc_audio_add_sample(&cc,m0+1,NAN));
        printf("clock audio-silent ok\n");
        cc_init(&cc);
        rng_state=0x2468ace0u;
        for (k=0;k<60;k++) {
            double jitter=((double)(rng_next()%1000u)/1000.0-0.5)*100.0;
            double a=5000.0+1.0001*((double)(k*500000u))+jitter;
            if (k%10==9) a+=5000.0;
            assert(cc_audio_add_sample(&cc,m0+(uint64_t)k*500000u,a));
        }
        assert(cc.have_audio_fit);
        assert(cc.audio_trusted && "good fit steers");
        assert(fabs(cc.rho-1.0001)<=5e-6 && "audio skew within 5 ppm");
        m=m0+60u*500000u;
        assert(fabs(cc_audio_time(&cc,m)-(5000.0+1.0001*
            (double)(m-m0)))<=100.0 && "audio predicts within 100 us");
        printf("clock audio-fit    ok (rho %.2f ppm)\n",
            (cc.rho-1.0)*1e6);
        /* Wild skew falls back to rho = 1 and stops steering. */
        cc_init(&cc);
        for (k=0;k<20;k++)
            assert(cc_audio_add_sample(&cc,m0+(uint64_t)k*500000u,
                7000.0));
        assert(cc.have_audio_fit && cc.rho==1.0);
        assert(!cc.audio_trusted && "fallback never steers");
        cc_audio_pin_silent(&cc,m0,2000.5);
        assert(cc.audio_trusted && "silent pin steers");
        printf("clock audio-trust  ok\n");
    }
    /* Correction policy (§8.6): dead band, slew cap, re-anchor. */
    {
        double slew=99.0;
        assert(cc_correction(0.5,0,&slew)==CC_CORRECT_NONE && slew==0.0);
        assert(cc_correction(1.0,0,&slew)==CC_CORRECT_NONE && slew==0.0);
        assert(cc_correction(10.0,0,&slew)==CC_CORRECT_SLEW &&
            slew==-0.5);
        assert(cc_correction(-30.0,0,&slew)==CC_CORRECT_SLEW &&
            slew==0.5);
        assert(cc_correction(60.0,0,&slew)==CC_CORRECT_REANCHOR &&
            slew==0.0);
        assert(cc_correction(-60.0,0,&slew)==CC_CORRECT_REANCHOR);
        assert(cc_correction(0.0,1,&slew)==CC_CORRECT_REANCHOR);
        assert(cc_correction(NAN,0,NULL)==CC_CORRECT_NONE);
        printf("clock correction   ok\n");
    }
    puts("collab clock ok");
    return 0;
}
