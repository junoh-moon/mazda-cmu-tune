#ifndef MX5_NAVIGATION_WHEEL_SCALE_H
#define MX5_NAVIGATION_WHEEL_SCALE_H
// Self-learning wheel distance scale k = GPS distance / wheel distance, carried
// across boots and used only for the outage (tunnel) dead reckoning
// (validation/WHEEL_SCALE_2026-12-11.md 2.1). The learner is the study's
// (private/research/wheel-scale-20261211/impl/study-ws/wslearn.py,
// Learner.block) line for line, with one deliberate change: Dmem 200 km
// instead of the frozen infinity (validation doc 2.6). Pure arithmetic: no
// I/O, allocation or lock.
#include <math.h>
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
}}
#endif
