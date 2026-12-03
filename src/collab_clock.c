#include "collab_clock.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
/* Test-only clock skew (TOMPOUCE_COLLAB_CLOCK_SKEW="offset_s,ppm",
   docs/multiplayer.md §17.3). Shifts every monotonic timestamp entering
   the filter so one client can simulate offset and drift against peers
   that share CLOCK_MONOTONIC on loopback: m' = m + offset +
   (m - base) * ppm / 1e6, anchored at the first skewed sample of each
   spec. The whole filter (offset/drift fit, audio ring) then lives in
   the skewed-m domain, which the fits absorb; S(m), m(S) and a(m)
   stay mutually consistent. cc_client_time/cc_audio_time are pure
   algebra over that domain and take no extra skew, so the S(c)->m(S)->
   a(m) chain stays exact. Dormant unless the variable is set and parses
   (finite, |offset| <= 1000 h, |ppm| <= 10%); production never sets it.
   Callers already serialize these functions under collab_clock_lock (or
   run single-threaded), so the small statics below need no lock. */
static uint64_t cc_skew_apply(uint64_t m) {
    static char spec[64]="";
    static int have_spec=0;
    static double off_us=0.0, ppm=0.0;
    static uint64_t base=0;
    static int have_base=0, on=0;
    const char *env=getenv("TOMPOUCE_COLLAB_CLOCK_SKEW");
    char cur[64];
    size_t n=0;
    const char *p;
    char *end;
    double off_s, parts;
    if (!env || !*env) {
        on=0;
        have_spec=0;
        have_base=0;
        return m;
    }
    while (n<sizeof(cur)-1 && env[n]) {
        cur[n]=env[n];
        n++;
    }
    cur[n]=0;
    if (!have_spec || strcmp(cur,spec)!=0) {
        memcpy(spec,cur,sizeof(spec));
        have_spec=1;
        have_base=0;
        on=0;
        p=cur;
        while (*p==' ' || *p=='\t') p++;
        off_s=strtod(p,&end);
        if (end==p) return m;
        p=end;
        while (*p==' ' || *p=='\t') p++;
        if (*p!=',') return m;
        p++;
        while (*p==' ' || *p=='\t') p++;
        parts=strtod(p,&end);
        if (end==p) return m;
        p=end;
        while (*p==' ' || *p=='\t') p++;
        if (*p) return m;
        if (!isfinite(off_s) || !isfinite(parts) ||
            fabsl(off_s)>3600000.0 || fabsl(parts)>100000.0) return m;
        off_us=off_s*1000000.0;
        ppm=parts;
        on=1;
    }
    if (!on) return m;
    if (!have_base) {
        base=m;
        have_base=1;
    }
    {
        long double skewed=(long double)m+off_us+
            ((long double)m-(long double)base)*ppm/1000000.0L;
        if (!isfinite((double)skewed) || skewed<0.0L) return m;
        if (skewed>9007199254740992.0L) return m;
        return (uint64_t)(skewed+0.5L);
    }
}
void cc_init(CollabClock *cc) {
    unsigned i;
    if (!cc) return;
    for (i=0;i<CC_SAMPLES;i++) {
        cc->m[i]=0;
        cc->theta[i]=0.0;
        cc->delta[i]=0.0;
    }
    for (i=0;i<CC_AUDIO_SAMPLES;i++) {
        cc->am[i]=0;
        cc->aa[i]=0.0;
    }
    cc->start=0;
    cc->count=0;
    cc->m_ref=0;
    cc->alpha=0.0;
    cc->beta=0.0;
    cc->epsilon=0.0;
    cc->delta_min=0.0;
    cc->n_fit=0;
    cc->have_fit=0;
    cc->reset_recommended=0;
    cc->a_start=0;
    cc->a_count=0;
    cc->m_ref_a=0;
    cc->gamma=0.0;
    cc->rho=1.0;
    cc->have_audio_fit=0;
    cc->audio_trusted=0;
}
static void cc_fit(CollabClock *cc) {
    uint64_t newest, oldest;
    double dmin=0.0, amin=0.0;
    unsigned i, nwin=0;
    uint64_t mref=0;
    long double W=0.0L, X=0.0L, Y=0.0L, XX=0.0L, XY=0.0L;
    long double denom, beta=0.0L, alpha=0.0L;
    double eps;
    if (!cc || !cc->count) return;
    newest=cc->m[(cc->start+cc->count-1)%CC_SAMPLES];
    /* Window: samples within the last 120 s. */
    nwin=0;
    for (i=0;i<cc->count;i++) {
        uint64_t m=cc->m[(cc->start+i)%CC_SAMPLES];
        if (newest>=m && newest-m<=CC_WINDOW_US) {
            if (!nwin) mref=m;
            nwin++;
        }
    }
    if (!nwin) {
        cc->have_fit=0;
        cc->n_fit=0;
        return;
    }
    oldest=mref;
    /* delta_min over the last CC_MIN_WINDOW samples in the window. */
    {
        unsigned tail=0, seen=0;
        for (i=cc->count;i>0 && seen<CC_MIN_WINDOW;i--) {
            unsigned at=(cc->start+i-1)%CC_SAMPLES;
            uint64_t m=cc->m[at];
            if (newest<m || newest-m>CC_WINDOW_US) continue;
            if (!tail || cc->delta[at]<dmin) {
                dmin=cc->delta[at];
                amin=cc->theta[at];
            }
            tail=1;
            seen++;
        }
    }
    cc->delta_min=dmin;
    cc->m_ref=oldest;
    if (nwin<(unsigned)CC_MIN_FIT) {
        cc->alpha=amin;
        cc->beta=0.0;
        cc->epsilon=dmin/2.0;
        cc->n_fit=nwin;
        cc->have_fit=1;
        cc->reset_recommended=0;
        return;
    }
    for (i=0;i<cc->count;i++) {
        unsigned at=(cc->start+i)%CC_SAMPLES;
        uint64_t m=cc->m[at];
        double d, th, w, x;
        if (newest<m || newest-m>CC_WINDOW_US) continue;
        d=cc->delta[at];
        th=cc->theta[at];
        if (d>dmin*1.5+2000.0) continue;
        w=1.0/((d+1000.0)*(d+1000.0));
        x=(double)(m-oldest);
        W+=(long double)w;
        X+=(long double)(w*x);
        Y+=(long double)(w*th);
        XX+=(long double)(w*x*x);
        XY+=(long double)(w*x*th);
    }
    if (W<=0.0L) {
        cc->alpha=amin;
        cc->beta=0.0;
        cc->epsilon=dmin/2.0;
        cc->n_fit=0;
        cc->have_fit=1;
        cc->reset_recommended=0;
        return;
    }
    denom=W*XX-X*X;
    if (fabsl(denom)<1e-9L) {
        cc->alpha=(double)(Y/W);
        cc->beta=0.0;
    } else {
        beta=(W*XY-X*Y)/denom;
        alpha=(Y-beta*X)/W;
        if (fabsl(beta)>CC_MAX_DRIFT) {
            cc->alpha=amin;
            cc->beta=0.0;
            cc->epsilon=dmin/2.0;
            cc->n_fit=nwin;
            cc->have_fit=1;
            cc->reset_recommended=1;
            return;
        }
        cc->alpha=(double)alpha;
        cc->beta=(double)beta;
    }
    /* Uncertainty: delta_min/2 plus weighted residual spread. */
    {
        long double num=0.0L;
        for (i=0;i<cc->count;i++) {
            unsigned at=(cc->start+i)%CC_SAMPLES;
            uint64_t m=cc->m[at];
            double d, th, w, x, pred, r;
            if (newest<m || newest-m>CC_WINDOW_US) continue;
            d=cc->delta[at];
            th=cc->theta[at];
            if (d>dmin*1.5+2000.0) continue;
            w=1.0/((d+1000.0)*(d+1000.0));
            x=(double)(m-oldest);
            pred=cc->alpha+cc->beta*x;
            r=th-pred;
            num+=(long double)(w*r*r);
        }
        eps=dmin/2.0+sqrt((double)(num/W));
    }
    cc->epsilon=eps;
    cc->n_fit=nwin;
    cc->have_fit=1;
    cc->reset_recommended=0;
}
int cc_add_sample(CollabClock *cc, uint64_t t0, uint64_t t1, uint64_t t2,
    uint64_t t3) {
    double theta, delta, fwd, back;
    unsigned at;
    if (!cc) return 0;
    /* Skew the client stamps only (t1/t2 are director time). */
    t0=cc_skew_apply(t0);
    t3=cc_skew_apply(t3);
    if (t3<t0 || t2<t1) return 0;
    fwd=(double)t1-(double)t0;
    back=(double)t2-(double)t3;
    theta=(fwd+back)/2.0;
    delta=((double)t3-(double)t0)-((double)t2-(double)t1);
    if (!isfinite(theta) || !isfinite(delta) || delta<0.0) return 0;
    if (cc->count<CC_SAMPLES) {
        at=(cc->start+cc->count)%CC_SAMPLES;
        cc->count++;
    } else {
        at=cc->start;
        cc->start=(cc->start+1)%CC_SAMPLES;
    }
    cc->m[at]=t3;
    cc->theta[at]=theta;
    cc->delta[at]=delta;
    cc_fit(cc);
    return 1;
}
double cc_server_time(const CollabClock *cc, uint64_t m) {
    double base;
    if (!cc || !cc->have_fit) return (double)m;
    m=cc_skew_apply(m);
    base=(double)m+cc->alpha+cc->beta*((double)m-(double)cc->m_ref);
    return base;
}
uint64_t cc_client_time(const CollabClock *cc, double s) {
    double m;
    if (!cc || !cc->have_fit || fabs(1.0+cc->beta)<1e-12)
        return s<0.0?0:(uint64_t)(s+0.5);
    m=(s-cc->alpha+cc->beta*(double)cc->m_ref)/(1.0+cc->beta);
    if (m<0.0) return 0;
    return (uint64_t)(m+0.5);
}
void cc_audio_pin_silent(CollabClock *cc, uint64_t m, double a) {
    unsigned i;
    if (!cc || !isfinite(a)) return;
    for (i=0;i<CC_AUDIO_SAMPLES;i++) {
        cc->am[i]=0;
        cc->aa[i]=0.0;
    }
    cc->a_start=0;
    cc->a_count=0;
    cc->m_ref_a=m;
    cc->gamma=a;
    cc->rho=1.0;
    cc->have_audio_fit=1;
    cc->audio_trusted=1;
}
/* Least-squares line over the 30 s window with MAD-robust 3-sigma
   rejection passes. Falls back to rho = 1 anchored at the newest
   sample (untrusted for steering). */
static void cc_audio_fit(CollabClock *cc) {
    uint64_t newest, oldest=0;
    unsigned i, n=0;
    long double W=0.0L, X=0.0L, Y=0.0L, XX=0.0L, XY=0.0L, denom;
    long double rho=1.0L, gamma=0.0L;
    if (!cc || !cc->a_count) return;
    newest=cc->am[(cc->a_start+cc->a_count-1)%CC_AUDIO_SAMPLES];
    for (i=0;i<cc->a_count;i++) {
        uint64_t m=cc->am[(cc->a_start+i)%CC_AUDIO_SAMPLES];
        if (newest>=m && newest-m<=CC_AUDIO_WINDOW_US) {
            if (!n) oldest=m;
            n++;
        }
    }
    if (!n) {
        cc->have_audio_fit=0;
        return;
    }
    cc->m_ref_a=oldest;
    if (n<2) {
        cc->gamma=cc->aa[(cc->a_start+cc->a_count-1)%CC_AUDIO_SAMPLES];
        cc->m_ref_a=newest;
        cc->rho=1.0;
        cc->have_audio_fit=1;
        cc->audio_trusted=0;
        return;
    }
    for (i=0;i<cc->a_count;i++) {
        unsigned at=(cc->a_start+i)%CC_AUDIO_SAMPLES;
        uint64_t m=cc->am[at];
        long double x, y;
        if (newest<m || newest-m>CC_AUDIO_WINDOW_US) continue;
        x=(long double)m-(long double)oldest;
        y=(long double)cc->aa[at];
        W+=1.0L;
        X+=x;
        Y+=y;
        XX+=x*x;
        XY+=x*y;
    }
    denom=W*XX-X*X;
    if (fabsl(denom)<1e-9L) {
        cc->gamma=(double)(Y/W);
        cc->rho=1.0;
        cc->have_audio_fit=1;
        cc->audio_trusted=0;
        return;
    }
    rho=(W*XY-X*Y)/denom;
    gamma=(Y-rho*X)/W;
    /* Robust 3-sigma rejection passes (up to 3): the scale comes from the
       median absolute deviation, which outliers cannot inflate, so even a
       tilted first fit sheds them. Refit the survivors each pass. */
    {
        int pass;
        for (pass=0;pass<3;pass++) {
            long double res[CC_AUDIO_SAMPLES], tmp[CC_AUDIO_SAMPLES];
            long double med=0.0L, mad=0.0L, scale, thresh;
            unsigned kept=0, dropped=0, k, a, b;
            long double W2=0.0L, X2=0.0L, Y2=0.0L, XX2=0.0L, XY2=0.0L,
                d2, key;
            for (i=0;i<cc->a_count;i++) {
                unsigned at=(cc->a_start+i)%CC_AUDIO_SAMPLES;
                uint64_t m=cc->am[at];
                if (newest<m || newest-m>CC_AUDIO_WINDOW_US) continue;
                res[kept++]=(long double)cc->aa[at]-(gamma+rho*
                    ((long double)m-(long double)oldest));
            }
            if (kept<=2) break;
            for (k=0;k<kept;k++) tmp[k]=res[k];
            for (a=1;a<kept;a++) {
                key=tmp[a];
                b=a;
                while (b>0 && tmp[b-1]>key) {
                    tmp[b]=tmp[b-1];
                    b--;
                }
                tmp[b]=key;
            }
            med=tmp[kept/2];
            for (k=0;k<kept;k++)
                tmp[k]=fabsl(res[k]-med);
            for (a=1;a<kept;a++) {
                key=tmp[a];
                b=a;
                while (b>0 && tmp[b-1]>key) {
                    tmp[b]=tmp[b-1];
                    b--;
                }
                tmp[b]=key;
            }
            mad=tmp[kept/2];
            scale=1.4826L*mad;
            if (scale<=0.0L) break;
            thresh=3.0L*scale;
            for (i=0;i<cc->a_count;i++) {
                unsigned at=(cc->a_start+i)%CC_AUDIO_SAMPLES;
                uint64_t m=cc->am[at];
                long double x, y, r;
                if (newest<m || newest-m>CC_AUDIO_WINDOW_US)
                    continue;
                r=(long double)cc->aa[at]-(gamma+rho*
                    ((long double)m-(long double)oldest));
                if (fabsl(r-med)>thresh) {
                    dropped++;
                    continue;
                }
                x=(long double)m-(long double)oldest;
                y=(long double)cc->aa[at];
                W2+=1.0L;
                X2+=x;
                Y2+=y;
                XX2+=x*x;
                XY2+=x*y;
            }
            if (!dropped) break;
            d2=W2*XX2-X2*X2;
            if (W2<2.0L || fabsl(d2)<1e-9L) break;
            rho=(W2*XY2-X2*Y2)/d2;
            gamma=(Y2-rho*X2)/W2;
        }
    }
    if (!isfinite((double)rho) || fabsl(rho-1.0L)>CC_AUDIO_MAX_SKEW) {
        cc->m_ref_a=newest;
        cc->gamma=cc->aa[(cc->a_start+cc->a_count-1)%CC_AUDIO_SAMPLES];
        cc->rho=1.0;
        cc->have_audio_fit=1;
        cc->audio_trusted=0;
        return;
    }
    cc->gamma=(double)gamma;
    cc->rho=(double)rho;
    cc->have_audio_fit=1;
    cc->audio_trusted=1;
}
int cc_audio_add_sample(CollabClock *cc, uint64_t m, double a) {
    unsigned at;
    if (!cc || !isfinite(a)) return 0;
    m=cc_skew_apply(m);
    if (cc->a_count<CC_AUDIO_SAMPLES) {
        at=(cc->a_start+cc->a_count)%CC_AUDIO_SAMPLES;
        cc->a_count++;
    } else {
        at=cc->a_start;
        cc->a_start=(cc->a_start+1)%CC_AUDIO_SAMPLES;
    }
    cc->am[at]=m;
    cc->aa[at]=a;
    cc_audio_fit(cc);
    return 1;
}
double cc_audio_time(const CollabClock *cc, uint64_t m) {
    if (!cc || !cc->have_audio_fit) return NAN;
    return cc->gamma+cc->rho*((double)m-(double)cc->m_ref_a);
}
int cc_correction(double e_ms, int epoch_changed, double *slew_ms) {
    double mag;
    if (slew_ms) *slew_ms=0.0;
    if (!isfinite(e_ms)) return CC_CORRECT_NONE;
    if (epoch_changed) return CC_CORRECT_REANCHOR;
    mag=fabs(e_ms);
    if (mag<=1.0) return CC_CORRECT_NONE;
    if (mag>50.0) return CC_CORRECT_REANCHOR;
    if (slew_ms) {
        double step=mag<CC_SLEW_STEP_MAX?mag:CC_SLEW_STEP_MAX;
        *slew_ms=e_ms>0.0?-step:step;
    }
    return CC_CORRECT_SLEW;
}
int cc_reanchor_log_step(CcReanchorLog *st, double now_s, double mag_ms) {
    if (!st || !isfinite(now_s) || !isfinite(mag_ms)) return 0;
    if (mag_ms<0.0) mag_ms=-mag_ms;
    if (now_s-st->last_at>=10.0) return 1;
    st->suppressed++;
    if (mag_ms>st->worst_ms) st->worst_ms=mag_ms;
    return 0;
}
void cc_reanchor_log_done(CcReanchorLog *st, double now_s) {
    if (!st || !isfinite(now_s)) return;
    st->last_at=now_s;
    st->suppressed=0;
    st->worst_ms=0.0;
}
int cc_reanchor_absurd(double e_ms) {
    return !isfinite(e_ms) || e_ms>CC_REANCHOR_ABSURD_MS ||
        e_ms<-CC_REANCHOR_ABSURD_MS;
}
