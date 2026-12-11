#ifndef MX5_NAVIGATION_WHEEL_SCALE_H
#define MX5_NAVIGATION_WHEEL_SCALE_H
// Self-learning wheel distance scale k = GPS distance / wheel distance, carried
// across boots and used only for the outage (tunnel) dead reckoning
// (validation/WHEEL_SCALE_2026-12-11.md 2.1). The learner is the study's
// (private/research/wheel-scale-20261211/impl/study-ws/wslearn.py,
// Learner.block) line for line, with one deliberate change: Dmem 200 km
// instead of the frozen infinity (validation doc 2.6). Pure arithmetic: no
// I/O, allocation or lock.
//
// WheelScale below adds the evidence: accepted (GPS, wheel) distance pairs
// from wheel samples, reverse events and timed GPS fixes, closed into 1 km
// blocks for the learner. It ports the study's wsx.py pair_rows, drf.py Sig
// (wheel integral) and wsdata.py gate (the gate set G), with the good-fix
// rule of motion.py references() (validation doc 2.1). Fixed rings, no heap.
#include <math.h>
#include <stddef.h>
#include <stdint.h>

namespace mx5 { namespace navigation {
static const double WS_BLOCK_M=1000.0, WS_BLOCK_RATIO_MIN=0.95, WS_BLOCK_RATIO_MAX=1.05;
static const double WS_DMIN_M=5000.0, WS_DMEM_M=200000.0, WS_SCREEN=0.015;
static const double WS_DETECT_MIN_M=5000.0, WS_DETECT_MAX_M=20000.0, WS_DETECT_DELTA=0.006;
static const double WS_APPLY_MIN=0.97, WS_APPLY_MAX=1.03;
// S_G and S_W: the decayed sums of merged block GPS and wheel distance.
struct WheelScaleState { double sg_m, sw_m, k; };
inline WheelScaleState wheel_scale_initial() { WheelScaleState s={0.0,0.0,1.0}; return s; }
// A carried state the learner accepts. Every test is a closed range, so NaN
// and infinities fail too. 250 km leaves room above the Dmem steady state
// S_W ~ Dmem + w/2 (200.5 km for 1 km blocks).
inline bool wheel_scale_state_ok(const WheelScaleState& s) {
    if (!(s.k>=WS_APPLY_MIN && s.k<=WS_APPLY_MAX)) return false;
    if (!(s.sw_m>=0.0 && s.sw_m<=250000.0)) return false;
    if (s.sw_m==0.0) return s.sg_m==0.0;
    const double r=s.sg_m/s.sw_m;
    return r>=WS_BLOCK_RATIO_MIN && r<=WS_BLOCK_RATIO_MAX;
}
enum WheelScaleResult { WS_MERGED=0, WS_HELD=1, WS_DROPPED_RANGE=2, WS_DROPPED_SCREEN=3, WS_FIRED=4 };
inline const char* wheel_scale_result_name(WheelScaleResult result) {
    static const char* const names[]={"merged","held","dropped_range","dropped_screen","fired"};
    return unsigned(result)<sizeof names/sizeof names[0]?names[result]:"unknown";
}
// The caller closes a block once its accepted wheel distance reaches
// WS_BLOCK_M and passes the block's GPS and wheel sums.
class WheelScaleLearner {
public:
    WheelScaleLearner() : state_(wheel_scale_initial()), out_of_range_(0) { begin_boot(); }
    // The caller has checked wheel_scale_state_ok. Loading a state begins a boot.
    void reset(const WheelScaleState& carried) { state_=carried; begin_boot(); }
    void begin_boot() { boot_g_=boot_w_=0.0; carried_=state_.sw_m>0.0; fired_=false; }
    WheelScaleResult block(double g_m,double w_m) {
        const double r=g_m/w_m;
        if (!(r>=WS_BLOCK_RATIO_MIN && r<=WS_BLOCK_RATIO_MAX)) return WS_DROPPED_RANGE;
        boot_g_+=g_m; boot_w_+=w_m;
        // Detector, once per boot: this boot's evidence replaces the carried sums.
        if (carried_ && !fired_ && boot_w_>=WS_DETECT_MIN_M && boot_w_<=WS_DETECT_MAX_M &&
            fabs(boot_g_/boot_w_-state_.k)>WS_DETECT_DELTA) {
            fired_=true;
            state_.sg_m=boot_g_; state_.sw_m=boot_w_;
            const double est=state_.sg_m/state_.sw_m;
            if (est>=WS_APPLY_MIN && est<=WS_APPLY_MAX) state_.k=est;
            return WS_FIRED;
        }
        if (state_.sw_m>=WS_DMIN_M && fabs(r-state_.sg_m/state_.sw_m)>WS_SCREEN) return WS_DROPPED_SCREEN;
        const double lam=exp(-w_m/WS_DMEM_M);
        state_.sg_m=lam*state_.sg_m+g_m;
        state_.sw_m=lam*state_.sw_m+w_m;
        const double est=state_.sg_m/state_.sw_m;
        if (state_.sw_m>=WS_DMIN_M) {
            if (!(est>=WS_APPLY_MIN && est<=WS_APPLY_MAX)) { ++out_of_range_; return WS_HELD; }
            state_.k=est;
        }
        return WS_MERGED;
    }
    const WheelScaleState& state() const { return state_; }
    double k() const { return state_.k; }
    double boot_g_m() const { return boot_g_; }
    double boot_w_m() const { return boot_w_; }
    bool fired() const { return fired_; }
    // Held blocks (estimate outside the apply range) over the learner's life.
    unsigned out_of_range() const { return out_of_range_; }
private:
    WheelScaleState state_;
    double boot_g_, boot_w_;
    bool carried_, fired_;
    unsigned out_of_range_;
};
// ---- Evidence ----
static const double WS_DT_MIN_S=0.6, WS_DT_MAX_S=1.4, WS_OPEN_DT_MIN_S=0.3, WS_OPEN_DT_MAX_S=2.6;
static const double WS_MIN_KMH=30.0, WS_SKIP_KMH=5.0, WS_ACCEL_MAX=1.0, WS_SLIP_BASE=0.1, WS_SLIP_PER_MPS=0.015;
static const double WS_TURN_MAX_DEG=5.0, WS_HD_GOOD_MAX=3.0, WS_HD_PAIR_MAX=2.0;
static const double WS_DOPPLER_MIN_M=1.0, WS_DOPPLER_FRACTION=0.05, WS_WHEEL_RATIO_MAX=0.05;
static const uint64_t WS_HOLD_NS=500000000ULL, WS_REVERSE_BEFORE_NS=2000000000ULL, WS_FRESH_NS=1000000000ULL;
static const size_t WS_WHEEL_RING=256, WS_REVERSE_RING=8, WS_REPORT_RING=4;
// The pair gates in the order they are tried; a pair counts at its first failure.
enum WheelScaleGate { WS_GATE_TIME=0, WS_GATE_WHEELHOLE, WS_GATE_REVERSE, WS_GATE_SPEED, WS_GATE_ACCEL,
                      WS_GATE_SLIP, WS_GATE_TURN, WS_GATE_ACCURACY, WS_GATE_DOPPLER, WS_GATE_WHEELRATIO,
                      WS_GATE_COUNT };
inline const char* wheel_scale_gate_name(WheelScaleGate gate) {
    static const char* const names[]={"time","wheelhole","reverse","speed","accel","slip","turn",
                                      "accuracy","doppler","wheelratio"};
    return unsigned(gate)<sizeof names/sizeof names[0]?names[gate]:"unknown";
}
// One GPS fix. t_ns: the measurement time, meaningful only when timed (the
// LDS write time was known). course_deg: -1 when there is none. rmc_ok: false
// when the LDS heading field had an origin and its RMC status was V or other.
struct WheelScaleFix { uint64_t t_ns, utc_s; bool valid, fix_class, timed, rmc_ok; int32_t mode;
                       double lat_deg, lon_deg, course_deg, kmh, hd; };
// Pair outcomes since begin(): accepted, untimed, and the first failing gate.
struct WheelScaleCounts { uint32_t accepted, untimed, gate[WS_GATE_COUNT]; double accepted_w_m; };
// One closed block: its sums and result, the learner after it, the counts then.
struct WheelScaleReport { uint32_t seq; WheelScaleResult result; double r, g_m, w_m;
                          WheelScaleState state; double boot_g_m, boot_w_m; WheelScaleCounts counts; uint64_t t_ns; };
// A course difference in [-180, 180) degrees (motion.py wrap).
inline double wheel_scale_wrap_deg(double d) {
    d=fmod(d+180.0,360.0);
    if (d<0) d+=360.0;
    return d-180.0;
}
// Chord metres between two fixes: WGS84 meridian and prime-vertical radii at
// the mean latitude (wsx.py wgs).
inline double wheel_scale_chord_m(double lat0,double lon0,double lat1,double lon1) {
    const double a=6378137.0, f=1/298.257223563, e2=f*(2-f), rad=3.14159265358979323846/180.0;
    const double p=(lat0+lat1)/2*rad, sp=sin(p), w=sqrt(1-e2*sp*sp);
    const double north=(lat1-lat0)*rad*(a*(1-e2)/(w*w*w));
    const double east=wheel_scale_wrap_deg(lon1-lon0)*rad*(a/w)*cos(p);
    return sqrt(north*north+east*east);
}
class WheelScale {
public:
    WheelScale() { begin(wheel_scale_initial()); }
    // Once per worker start. The caller has checked wheel_scale_state_ok.
    void begin(const WheelScaleState& carried) {
        learner_.reset(carried);              // reset() begins the learner's boot
        wheel_head_=wheel_n_=rev_head_=rev_n_=0;
        wheel_broken_=zero_run_=rev_lost_=have_prev_=dirty_=false;
        zero_since_=last_utc_=0;
        counts_=WheelScaleCounts();
        open_g_=open_w_=0.0;
        report_seq_=dirty_seq_=0;
    }
    // Forget the previous fix and the wheel continuity; the open block stays.
    void break_chain() { have_prev_=false; wheel_broken_=true; }
    // A wheel sample: v the four-wheel mean, front and rear the axle means (m/s).
    void wheel(uint64_t t_ns,double v_mps,double front_mps,double rear_mps,uint64_t epoch) {
        Wheel s; s.t=t_ns; s.epoch=epoch; s.v=v_mps; s.spread=fabs(front_mps-rear_mps);
        s.cum_m=s.bad_s=0.0;
        if (wheel_n_) {
            const Wheel& p=wheel_at(wheel_n_-1);
            if (t_ns<p.t) return;                 // out of order: the ring stays sorted
            const uint64_t dt=t_ns-p.t;
            s.cum_m=p.cum_m; s.bad_s=p.bad_s;
            // drf.py Sig: hold the previous speed across a step of up to
            // 0.5 s in one source epoch; anything else is a hole.
            if (!wheel_broken_ && dt<=WS_HOLD_NS && epoch==p.epoch) s.cum_m+=p.v*(double(dt)/1e9);
            else s.bad_s+=double(dt)/1e9;
        }
        wheel_broken_=false;
        if (v_mps!=0.0) zero_run_=false;
        else if (!zero_run_) { zero_run_=true; zero_since_=t_ns; }
        if (wheel_n_<WS_WHEEL_RING) wheels_[(wheel_head_+wheel_n_++)%WS_WHEEL_RING]=s;
        else { wheels_[wheel_head_]=s; wheel_head_=(wheel_head_+1)%WS_WHEEL_RING; }
    }
    // A reverse change: value 1 in reverse, 0 forward.
    void reverse(uint64_t t_ns,int value) {
        if (rev_n_ && t_ns<rev_at(rev_n_-1).t) return;
        Reverse e; e.t=t_ns; e.value=value;
        if (rev_n_<WS_REVERSE_RING) revs_[(rev_head_+rev_n_++)%WS_REVERSE_RING]=e;
        else { revs_[rev_head_]=e; rev_head_=(rev_head_+1)%WS_REVERSE_RING; rev_lost_=true; }
    }
    // yaw_deg(begin_ns, end_ns, &deg): the gyro turn over the window, false if unknown.
    template<class Yaw> void fix(const WheelScaleFix& f,const Yaw& yaw_deg) {
        if (!f.utc_s || f.utc_s==last_utc_) return;   // no UTC or a repeated UTC second: nothing
        // Ruling T3-d: a step back becomes last_utc and breaks the chain, as the
        // study's references() did, so one far-future UTC cannot stop pairing.
        if (f.utc_s<last_utc_) { last_utc_=f.utc_s; have_prev_=false; return; }
        last_utc_=f.utc_s;
        if (!good(f)) { have_prev_=false; return; }
        if (have_prev_) judge_pair(prev_,f,yaw_deg);
        prev_=f; have_prev_=true;
    }
    double k() const { return learner_.k(); }
    const WheelScaleLearner& learner() const { return learner_; }
    const WheelScaleCounts& counts() const { return counts_; }
    uint32_t report_seq() const { return report_seq_; }
    bool report(uint32_t seq,WheelScaleReport* out) const {
        if (!seq || seq>report_seq_ || report_seq_-seq>=WS_REPORT_RING) return false;
        *out=reports_[(seq-1)%WS_REPORT_RING];
        return true;
    }
    // The newest sample is at most WS_FRESH_NS old and every sample of the
    // last need_ns is exactly 0 (the zero run began need_ns or more ago).
    bool still(uint64_t now_ns,uint64_t need_ns) const {
        if (!wheel_n_ || !zero_run_) return false;
        const uint64_t newest=wheel_at(wheel_n_-1).t;
        return newest<=now_ns && now_ns-newest<=WS_FRESH_NS && zero_since_<=now_ns &&
               now_ns-zero_since_>=need_ns;
    }
    bool dirty() const { return dirty_; }
    void stored(uint32_t report_seq_at_post) { if (dirty_seq_<=report_seq_at_post) dirty_=false; }
    void adopt(const WheelScaleState& s) { learner_.reset(s); dirty_=true; }
private:
    struct Wheel { uint64_t t, epoch; double v, spread, cum_m, bad_s; };
    struct Reverse { uint64_t t; int value; };
    const Wheel& wheel_at(size_t j) const { return wheels_[(wheel_head_+j)%WS_WHEEL_RING]; }
    const Reverse& rev_at(size_t j) const { return revs_[(rev_head_+j)%WS_REVERSE_RING]; }
    // Binary search: the number of samples at or before t.
    size_t wheels_upto(uint64_t t) const {
        size_t lo=0, hi=wheel_n_;
        while (lo<hi) { const size_t mid=lo+(hi-lo)/2; if (wheel_at(mid).t<=t) lo=mid+1; else hi=mid; }
        return lo;
    }
    size_t revs_upto(uint64_t t) const {
        size_t lo=0, hi=rev_n_;
        while (lo<hi) { const size_t mid=lo+(hi-lo)/2; if (rev_at(mid).t<=t) lo=mid+1; else hi=mid; }
        return lo;
    }
    // drf.py Sig.wint: the integral at t from the last sample i <= t, holding
    // its speed for at most 0.5 s; none before the first sample or after the
    // newest + 0.5 s. *i is that sample.
    bool wint(uint64_t t,size_t* i,double* m,double* bad) const {
        const size_t n=wheels_upto(t);
        if (!n || t>wheel_at(wheel_n_-1).t+WS_HOLD_NS) return false;
        const Wheel& s=wheel_at(*i=n-1);
        const uint64_t part=t-s.t<WS_HOLD_NS?t-s.t:WS_HOLD_NS;
        *m=s.cum_m+s.v*(double(part)/1e9); *bad=s.bad_s;
        return true;
    }
    // The speed of sample i if it is at most 0.5 s before t, else -1.
    double speed_near(size_t i,uint64_t t) const {
        const Wheel& s=wheel_at(i);
        return t-s.t<=WS_HOLD_NS?s.v:-1.0;
    }
    // In reverse at t: the last change at or before t says 1. Before the
    // oldest kept change, unknown once a change has fallen out: reverse.
    bool reverse_at(uint64_t t) const {
        const size_t n=revs_upto(t);
        return n?rev_at(n-1).value==1:rev_lost_;
    }
    bool reversed(uint64_t ta,uint64_t tb) const {
        const uint64_t lo=ta>WS_REVERSE_BEFORE_NS?ta-WS_REVERSE_BEFORE_NS:0;
        if (reverse_at(lo)||reverse_at(ta)||reverse_at(tb)) return true;
        for (size_t j=lo?revs_upto(lo-1):0; j<rev_n_ && rev_at(j).t<=tb; ++j)
            if (rev_at(j).value==1) return true;
        return false;
    }
    // motion.py references(): FIX class, mode 1/2, a course, 0 < hd <= 3, a
    // valid position, and the RMC status rule (ruling T1-a). New UTC is checked
    // by fix().
    static bool good(const WheelScaleFix& f) {
        return f.valid && f.fix_class && f.rmc_ok && (f.mode==1||f.mode==2) &&
               f.course_deg>=0 && f.course_deg<360 && f.hd>0 && f.hd<=WS_HD_GOOD_MAX;
    }
    template<class Yaw> void judge_pair(const WheelScaleFix& a,const WheelScaleFix& b,const Yaw& yaw_deg) {
        // Silent skips (wsx.py pair_rows), except that untimed pairs are counted.
        if (!a.timed || !b.timed) {
            if (a.kmh>=WS_SKIP_KMH && b.kmh>=WS_SKIP_KMH) ++counts_.untimed;
            return;
        }
        const double dt=b.t_ns>=a.t_ns?double(b.t_ns-a.t_ns)/1e9:-double(a.t_ns-b.t_ns)/1e9;
        if (!(dt>WS_OPEN_DT_MIN_S && dt<WS_OPEN_DT_MAX_S)) return;
        if (!(a.kmh>=WS_SKIP_KMH || b.kmh>=WS_SKIP_KMH)) return;
        size_t ia, ib; double wa_m, wb_m, bad_a, bad_b;
        if (!wint(a.t_ns,&ia,&wa_m,&bad_a) || !wint(b.t_ns,&ib,&wb_m,&bad_b)) return;
        // wsdata.py gate, in order. Each test states the pass condition, so a
        // NaN fails it.
        const double va=speed_near(ia,a.t_ns), vb=speed_near(ib,b.t_ns), dw=wb_m-wa_m;
        double g=0.0;
        WheelScaleGate fail=WS_GATE_COUNT;
        if (b.utc_s-a.utc_s!=1 || !(dt>=WS_DT_MIN_S && dt<=WS_DT_MAX_S)) fail=WS_GATE_TIME;
        else if (bad_b-bad_a>0) fail=WS_GATE_WHEELHOLE;
        else if (reversed(a.t_ns,b.t_ns)) fail=WS_GATE_REVERSE;
        else if (!(a.kmh>=WS_MIN_KMH && b.kmh>=WS_MIN_KMH && va*3.6>=WS_MIN_KMH && vb*3.6>=WS_MIN_KMH))
            fail=WS_GATE_SPEED;
        else if (!(fabs(vb-va)/dt<=WS_ACCEL_MAX)) fail=WS_GATE_ACCEL;
        else if (!(spread_max(ia,ib)<=WS_SLIP_BASE+WS_SLIP_PER_MPS*(va>vb?va:vb))) fail=WS_GATE_SLIP;
        else {
            const double dh=wheel_scale_wrap_deg(b.course_deg-a.course_deg);
            double turn=0.0;
            if (!(fabs(dh)<=WS_TURN_MAX_DEG) || !yaw_deg(a.t_ns,b.t_ns,&turn) || !(fabs(turn)<=WS_TURN_MAX_DEG))
                fail=WS_GATE_TURN;
            else if (!(a.hd<=WS_HD_PAIR_MAX && b.hd<=WS_HD_PAIR_MAX)) fail=WS_GATE_ACCURACY;
            else {
                // The arc of a constant turn through the course change th.
                const double th=dh*(3.14159265358979323846/180.0);
                g=wheel_scale_chord_m(a.lat_deg,a.lon_deg,b.lat_deg,b.lon_deg);
                if (fabs(th)>1e-9) g*=(th/2)/sin(th/2);
                const double dop=(a.kmh+b.kmh)/2/3.6*dt, tol=WS_DOPPLER_FRACTION*dop;
                if (!(fabs(g-dop)<=(tol>WS_DOPPLER_MIN_M?tol:WS_DOPPLER_MIN_M))) fail=WS_GATE_DOPPLER;
                // Centred on the learner's k (validation doc 2.7): a gate at
                // 1.0 cut one tail and pulled block ratios toward 1.0.
                else if (!(dw>0 && fabs(g/(learner_.state().k*dw)-1)<=WS_WHEEL_RATIO_MAX))
                    fail=WS_GATE_WHEELRATIO;
            }
        }
        if (fail!=WS_GATE_COUNT) { ++counts_.gate[fail]; return; }
        ++counts_.accepted; counts_.accepted_w_m+=dw;
        open_g_+=g; open_w_+=dw;
        if (open_w_>=WS_BLOCK_M) close_block(b.t_ns);
    }
    // The largest |front - rear| over samples ia..ib (wsx.py spmax).
    double spread_max(size_t ia,size_t ib) const {
        double m=0.0;
        for (size_t j=ia;j<=ib;++j) if (wheel_at(j).spread>m) m=wheel_at(j).spread;
        return m;
    }
    void close_block(uint64_t t_ns) {
        const WheelScaleResult result=learner_.block(open_g_,open_w_);
        WheelScaleReport& rep=reports_[report_seq_++%WS_REPORT_RING];
        rep.seq=report_seq_; rep.result=result; rep.r=open_g_/open_w_; rep.g_m=open_g_; rep.w_m=open_w_;
        rep.state=learner_.state(); rep.boot_g_m=learner_.boot_g_m(); rep.boot_w_m=learner_.boot_w_m();
        rep.counts=counts_; rep.t_ns=t_ns;
        if (result==WS_MERGED || result==WS_HELD || result==WS_FIRED) { dirty_=true; dirty_seq_=report_seq_; }
        open_g_=open_w_=0.0;
    }
    WheelScaleLearner learner_;
    Wheel wheels_[WS_WHEEL_RING];
    size_t wheel_head_, wheel_n_;
    bool wheel_broken_, zero_run_;
    uint64_t zero_since_;
    Reverse revs_[WS_REVERSE_RING];
    size_t rev_head_, rev_n_;
    bool rev_lost_;
    WheelScaleFix prev_;
    bool have_prev_;
    uint64_t last_utc_;
    WheelScaleCounts counts_;
    double open_g_, open_w_;
    WheelScaleReport reports_[WS_REPORT_RING];
    uint32_t report_seq_, dirty_seq_;
    bool dirty_;
};
}}
#endif
