#include "navigation/wheel_scale.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
using namespace mx5::navigation;
static unsigned checks;
#define CHECK(x) do { ++checks; if(!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x); std::exit(1); } } while(0)
static bool near(double a,double b,double tol) { return std::fabs(a-b)<=tol; }
static WheelScaleState S(double sg,double sw,double k) { WheelScaleState s={sg,sw,k}; return s; }
static bool same(const WheelScaleState& a,const WheelScaleState& b) {
    return a.sg_m==b.sg_m&&a.sw_m==b.sw_m&&a.k==b.k;
}
// From zero, Dmem 200 km keeps S_W below Dmin after five 1 km blocks
// (validation/WHEEL_SCALE_2026-12-11.md 2.6): k is first applied at the sixth.
static void fresh_needs_dmin() {
    WheelScaleLearner l;
    CHECK(same(l.state(),wheel_scale_initial())&&same(wheel_scale_initial(),S(0,0,1.0)));
    for(int i=0;i<5;++i) { CHECK(l.block(1005,1000)==WS_MERGED); CHECK(l.k()==1.0); }
    const double lam=std::exp(-0.005);
    CHECK(near(l.state().sw_m,1000*(1-std::pow(lam,5))/(1-lam),1e-9));
    CHECK(near(l.state().sw_m,4950.37,0.01));
    CHECK(near(l.state().sg_m,1.005*l.state().sw_m,1e-9));
    CHECK(l.block(1005,1000)==WS_MERGED);
    CHECK(l.state().sw_m>=WS_DMIN_M);
    CHECK(l.k()==l.state().sg_m/l.state().sw_m&&near(l.k(),1.005,1e-12));
    CHECK(l.state().k==l.k()&&!l.out_of_range()&&!l.fired());
}
// The block ratio window is inclusive; a dropped block touches nothing.
static void range_drop() {
    WheelScaleLearner l;
    CHECK(l.block(1060,1000)==WS_DROPPED_RANGE);
    CHECK(l.block(940,1000)==WS_DROPPED_RANGE);
    CHECK(same(l.state(),wheel_scale_initial())&&l.boot_g_m()==0&&l.boot_w_m()==0);
    CHECK(!l.out_of_range());
    l.reset(S(10050,10000,1.005));
    CHECK(l.block(1060,1000)==WS_DROPPED_RANGE);
    CHECK(same(l.state(),S(10050,10000,1.005))&&l.boot_g_m()==0&&l.boot_w_m()==0);
    CHECK(l.block(1050,1000)==WS_DROPPED_SCREEN);
    WheelScaleLearner edge;
    CHECK(edge.block(1050,1000)==WS_MERGED&&edge.block(950,1000)==WS_MERGED);
    CHECK(edge.boot_w_m()==2000);
}
// A screened block is still this boot's evidence for the detector.
static void screen_drop_counts_boot() {
    WheelScaleLearner l; l.reset(S(10050,10000,1.005));
    CHECK(l.block(1025,1000)==WS_DROPPED_SCREEN);
    CHECK(same(l.state(),S(10050,10000,1.005)));
    CHECK(l.boot_w_m()==1000&&l.boot_g_m()==1025);
}
static void detector_fires_once() {
    WheelScaleLearner l; l.reset(S(100500,100000,1.005)); l.begin_boot();
    for(int i=0;i<4;++i) CHECK(l.block(1025,1000)==WS_DROPPED_SCREEN);
    CHECK(!l.fired()&&same(l.state(),S(100500,100000,1.005)));
    CHECK(l.block(1025,1000)==WS_FIRED);
    CHECK(l.fired());
    CHECK(near(l.state().sg_m,5125,1e-9)&&near(l.state().sw_m,5000,1e-9));
    CHECK(near(l.k(),1.025,1e-12));
    CHECK(l.block(1025,1000)==WS_MERGED);
    CHECK(near(l.k(),1.025,1e-12)&&l.boot_w_m()==6000);
    // Once per boot: more disagreeing evidence is screened, never a second fire.
    for(int i=0;i<10;++i) CHECK(l.block(1005,1000)==WS_DROPPED_SCREEN);
    l.begin_boot();
    CHECK(!l.fired()&&l.boot_g_m()==0&&l.boot_w_m()==0);
    for(int i=0;i<4;++i) CHECK(l.block(1005,1000)==WS_DROPPED_SCREEN);
    CHECK(l.block(1005,1000)==WS_FIRED);
    CHECK(near(l.state().sw_m,5000,1e-9)&&near(l.k(),1.005,1e-12));
}
// No carried value: the boot's own evidence is the learning, not a change.
static void fresh_never_fires() {
    WheelScaleLearner l;
    for(int i=0;i<20;++i) CHECK(l.block(1020,1000)!=WS_FIRED);
    CHECK(!l.fired()&&near(l.k(),1.02,1e-12));
}
static void fire_out_of_range_keeps_k() {
    WheelScaleLearner l; l.reset(S(100000,100000,1.000));
    for(int i=0;i<4;++i) CHECK(l.block(1040,1000)==WS_DROPPED_SCREEN);
    CHECK(l.block(1040,1000)==WS_FIRED);
    CHECK(near(l.state().sg_m,5200,1e-9)&&near(l.state().sw_m,5000,1e-9));
    CHECK(l.k()==1.000&&!l.out_of_range());
    CHECK(wheel_scale_state_ok(l.state()));
}
// An estimate outside the apply range keeps the last k; it is never clipped.
static void held_out_of_range() {
    WheelScaleLearner l; l.reset(S(10300,10000,1.03));
    CHECK(l.block(1045,1000)==WS_HELD);
    CHECK(l.k()==1.03&&l.out_of_range()==1);
    CHECK(l.state().sw_m>10000&&l.state().sg_m/l.state().sw_m>1.03);
    CHECK(wheel_scale_state_ok(l.state()));
    WheelScaleLearner inside; inside.reset(S(10300,10000,1.02));
    CHECK(inside.block(1045,1000)==WS_HELD&&inside.k()==1.02);
}
static void state_ok() {
    const double nan=std::numeric_limits<double>::quiet_NaN();
    const double inf=std::numeric_limits<double>::infinity();
    CHECK(wheel_scale_state_ok(wheel_scale_initial()));
    CHECK(wheel_scale_state_ok(S(0,0,0.97))&&wheel_scale_state_ok(S(0,0,1.03)));
    CHECK(wheel_scale_state_ok(S(10050,10000,1.005)));
    CHECK(wheel_scale_state_ok(S(250000*1.05,250000,1.03)));
    CHECK(wheel_scale_state_ok(S(9500,10000,0.97)));
    CHECK(!wheel_scale_state_ok(S(0,0,0.9699))&&!wheel_scale_state_ok(S(0,0,1.0301)));
    CHECK(!wheel_scale_state_ok(S(-1,-1,1.0))&&!wheel_scale_state_ok(S(0,-1,1.0)));
    CHECK(!wheel_scale_state_ok(S(250001,250001,1.0)));
    CHECK(!wheel_scale_state_ok(S(0,10,1.0))&&!wheel_scale_state_ok(S(10,0,1.0)));
    CHECK(!wheel_scale_state_ok(S(10600,10000,1.0))&&!wheel_scale_state_ok(S(9400,10000,1.0)));
    CHECK(!wheel_scale_state_ok(S(nan,10000,1.0))&&!wheel_scale_state_ok(S(10000,nan,1.0)));
    CHECK(!wheel_scale_state_ok(S(10000,10000,nan))&&!wheel_scale_state_ok(S(nan,0,1.0)));
    CHECK(!wheel_scale_state_ok(S(inf,10000,1.0))&&!wheel_scale_state_ok(S(inf,inf,1.0)));
}
static void result_names() {
    CHECK(!std::strcmp(wheel_scale_result_name(WS_MERGED),"merged"));
    CHECK(!std::strcmp(wheel_scale_result_name(WS_HELD),"held"));
    CHECK(!std::strcmp(wheel_scale_result_name(WS_DROPPED_RANGE),"dropped_range"));
    CHECK(!std::strcmp(wheel_scale_result_name(WS_DROPPED_SCREEN),"dropped_screen"));
    CHECK(!std::strcmp(wheel_scale_result_name(WS_FIRED),"fired"));
}
int main() {
    fresh_needs_dmin(); range_drop(); screen_drop_counts_boot(); detector_fires_once();
    fresh_never_fires(); fire_out_of_range_keeps_k(); held_out_of_range(); state_ok();
    result_names();
    std::printf("MODEL wheel scale learner: %u checks (synthetic)\n",checks);
}
