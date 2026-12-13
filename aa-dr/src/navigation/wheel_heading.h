#ifndef MX5_NAVIGATION_WHEEL_HEADING_H
#define MX5_NAVIGATION_WHEEL_HEADING_H
// v1.0.7 front-wheel-differential heading during BETA GPS outages
// (validation/WHEEL_HEADING_V107_2026-11-08.md). Header-only, no allocation,
// no I/O. Slots 0/1 are the front left/right wheels (non-driven), verified
// from the vehicle data in that record; the rate is clockwise positive like
// the product's gyro rate.
#include <cmath>
#include <stdint.h>

namespace mx5 { namespace navigation {

static const double WHEEL_TRACK_M=1.50;              // 10.61 deg/s per km/h of difference
static const double WHEEL_EPS_FALLBACK=-0.00055;     // -0.055 %
static const unsigned WHEEL_EPS_MIN_BLOCKS=10;
static const uint64_t WHEEL_STALE_NS=250000000ULL;   // newest wheel event older than this: gyro
static const double WHEEL_FRONT_STOP_MPS=0.05;       // the pipeline's per-wheel stop definition

// Yaw rate (rad/s, clockwise positive) from the front difference (left -
// right, m/s) and the mean wheel speed (m/s).
inline double wheel_yaw_rate(double front_diff_mps,double speed_mps,double eps) {
    return (front_diff_mps-eps*speed_mps)/WHEEL_TRACK_M;
}

// Whether the wheel rate replaces the gyro for one outage interval ending at
// end_ns (validation/WHEEL_HEADING_V107_2026-11-08.md section 3): a drained
// wheel event at most WHEEL_STALE_NS old, no one-stopped-wheel conflict,
// forward, both front wheels above the stop definition, a finite rate within
// the core's physical limit. Otherwise the gyro rate is used.
inline bool wheel_rate_usable(bool have_wheel,uint64_t wheel_ns,uint64_t end_ns,bool zero_conflict,
                              int reverse_active,double front_low_mps,double rate,double max_rate) {
    return have_wheel&&wheel_ns<=end_ns&&end_ns-wheel_ns<=WHEEL_STALE_NS&&!zero_conflict&&
        reverse_active==0&&front_low_mps>WHEEL_FRONT_STOP_MPS&&std::isfinite(rate)&&std::fabs(rate)<=max_rate;
}

// Low-speed gyro (validation/ENTRY_HEADING_LOWSPEED_GYRO_2026-11-14.md): in a
// turn tighter than this radius the front-wheel difference under-reads the
// rotation (Ackermann geometry: 0.84-0.97 of the gyro at 4-25 m), so the gyro
// rate is used for that interval. The radius comes from the wheel rate
// itself, |omega| * R > v: one multiply and one compare per interval.
static const double WHEEL_TIGHT_RADIUS_M=20.0;
inline bool wheel_turn_tight(double rate,double speed_mps) {
    return std::fabs(rate)*WHEEL_TIGHT_RADIUS_M>speed_mps;
}

// Same-drive eps learner: 5-interval blocks of good GPS fixes relate the
// integrated front difference to the GPS course change; least squares over
// the newest BLOCKS blocks. Starts empty with the process; never persisted.
class WheelEps {
public:
    static const unsigned BLOCKS=128, BLOCK_FIXES=5;
    static const uint64_t FIX_GAP_NS=1500000000ULL, BLOCK_SPAN_NS=6000000000ULL, WHEEL_GAP_NS=500000000ULL;
    static double min_kmh() { return 10.0; }
    WheelEps() : n_(0), next_(0), open_(false), fixes_(0), start_ns_(0), last_fix_ns_(0), course_(0), dc_(0),
                 sf_(0), sv_(0), wheel_ns_(0), have_wheel_(false), last_diff_(0), last_v_(0), last_utc_(0) {}
    // Every drained wheel event in time order.
    void wheel(uint64_t t,double front_diff_mps,double speed_mps) {
        if (have_wheel_&&t>wheel_ns_&&t-wheel_ns_<=WHEEL_GAP_NS) {
            const double dt=double(t-wheel_ns_)/1e9;
            sf_+=last_diff_*dt; sv_+=last_v_*dt;
        } else open_=false;   // a wheel gap (or time going back) breaks the block
        wheel_ns_=t; have_wheel_=true;
        last_diff_=std::isfinite(front_diff_mps)?front_diff_mps:0; last_v_=std::isfinite(speed_mps)?speed_mps:0;
        if (!std::isfinite(front_diff_mps)||!std::isfinite(speed_mps)) open_=false;
    }
    // Every GPS fix BETA sees. good: valid mode 1/2 fix with a course, HDOP
    // in (0,3], speed >= min_kmh(), not reversing (decided by the caller).
    void fix(uint64_t t,uint64_t utc,bool good,double course_deg) {
        if (utc&&utc==last_utc_) return;   // a re-poll of the same fix
        last_utc_=utc;
        if (!good||!have_wheel_||t<wheel_ns_||t-wheel_ns_>WHEEL_GAP_NS) { open_=false; return; }
        const double c=course_deg*3.14159265358979323846/180.0;
        if (open_&&t>last_fix_ns_&&t-last_fix_ns_<=FIX_GAP_NS&&t-start_ns_<=BLOCK_SPAN_NS) {
            dc_+=::remainder(c-course_,2*3.14159265358979323846);
            ++fixes_;
            if (fixes_==BLOCK_FIXES) {
                Block& b=blocks_[next_]; b.sf=sf_; b.sv=sv_; b.dc=dc_;
                next_=(next_+1)%BLOCKS; if (n_<BLOCKS) ++n_;
                begin(t,c);
            } else { last_fix_ns_=t; course_=c; }
            return;
        }
        begin(t,c);
    }
    unsigned blocks() const { return n_; }
    bool learned() const { return n_>=WHEEL_EPS_MIN_BLOCKS; }
    double eps() const {
        if (n_<WHEEL_EPS_MIN_BLOCKS) return WHEEL_EPS_FALLBACK;
        double num=0, den=0;
        for (unsigned i=0;i<n_;++i) {
            num+=(blocks_[i].sf-WHEEL_TRACK_M*blocks_[i].dc)*blocks_[i].sv;
            den+=blocks_[i].sv*blocks_[i].sv;
        }
        return den>0&&std::isfinite(num/den)?num/den:WHEEL_EPS_FALLBACK;
    }
private:
    struct Block { double sf, sv, dc; };
    void begin(uint64_t t,double c) {
        open_=true; fixes_=0; start_ns_=last_fix_ns_=t; course_=c; dc_=0; sf_=0; sv_=0;
    }
    Block blocks_[BLOCKS];
    unsigned n_, next_;
    bool open_; unsigned fixes_;
    uint64_t start_ns_, last_fix_ns_;
    double course_, dc_, sf_, sv_;
    uint64_t wheel_ns_; bool have_wheel_; double last_diff_, last_v_;
    uint64_t last_utc_;
};

// One BETA GPS outage as seen by the pipeline (record rows only): the
// product heading and the gyro shadow at their last integrated interval.
struct WheelEpisode {
    uint64_t start_ns;          // mono_ns of the mode-0 POSITION that started it (0: none yet)
    uint64_t end_ns;            // frontier of the last integrated interval
    bool active;                // still in the outage
    bool shadow_ok;             // the shadow core integrated every interval
    double wheel_heading_rad;   // product BETA body heading
    double gyro_heading_rad;    // shipped gyro rule (fixed zero) from the same start
    uint32_t wheel_steps, gyro_steps;
    // Of gyro_steps: intervals with a usable wheel rate that took the gyro
    // because the turn was tight (wheel_turn_tight).
    uint32_t tight_steps;
    double eps;                 // eps in use at the last wheel interval
    bool eps_learned;
    // Tunnel centreline steering (validation/TUNNEL_MAP_STEER_2026-11-14.md),
    // set only when a chain was locked in this outage (map). wheel_heading_rad
    // then stays the sensor-only heading (the parallel sensor heading), not
    // the steered core. map_s_m is the along-position at end_ns; the two
    // positions are the steered core and the sensor-only shadow at end_ns
    // (sens_ok: the shadow integrated every interval).
    bool map, sens_ok;
    uint8_t map_rel;            // TunnelRelease
    uint64_t map_rel_ns;        // interval end at the release (0: none)
    double map_len_m, map_s_m, map_dev_deg;
    double core_lat, core_lon, core_heading_rad;
    double sens_lat, sens_lon;
    // The entry check of this outage as Pipeline::tunnel_lock ran it (record
    // only: the tunnel_map row). outage counts the outages of this worker from
    // 1. chk_why is a TunnelMapWhy (0: no check ran); the chk_* values are the
    // ones the check used: its speed and fix age, and the side distance,
    // along-position, course difference and length of the matched chain or of
    // the nearest candidate (chk_near: there was one).
    uint32_t outage;
    uint8_t chk_why;
    bool chk_near;
    uint16_t chk_cand;
    float chk_kmh, chk_age_s, chk_side_m, chk_s_m, chk_dh_deg, chk_len_m;
};
enum TunnelRelease { TUNNEL_REL_NONE=0, TUNNEL_REL_YAW=1, TUNNEL_REL_END=2, TUNNEL_REL_REV=3 };

} }
#endif
