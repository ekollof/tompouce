#include "collab_clock.h"
#include <math.h>
void cc_init(CollabClock *cc) {
    unsigned i;
    if (!cc) return;
    for (i=0;i<CC_SAMPLES;i++) {
        cc->m[i]=0;
        cc->theta[i]=0.0;
        cc->delta[i]=0.0;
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
