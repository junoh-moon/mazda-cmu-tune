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
// ---- Evidence: timed GPS pairs, the ten gates, 1 km blocks, still, dirty ----
static const uint64_t SEC=1000000000ULL, MSEC=1000000ULL;
static const double PI=3.14159265358979323846;
// WGS84 local radii (validation doc 2.1), written apart from the header so its
// chord formula is checked, not copied.
static double meridian_m(double lat) {
    const double a=6378137.0,f=1/298.257223563,e2=f*(2-f),s=std::sin(lat*PI/180);
    const double w=std::sqrt(1-e2*s*s); return a*(1-e2)/(w*w*w);
}
static double prime_m(double lat) {
    const double a=6378137.0,f=1/298.257223563,e2=f*(2-f),s=std::sin(lat*PI/180);
    return a/std::sqrt(1-e2*s*s);
}
// Ruling T3-e: the stub records the window it was asked about.
struct Yaw {
    double deg; bool ok; mutable uint64_t begin,end;
    bool operator()(uint64_t b,uint64_t e,double* out) const { begin=b; end=e; *out=deg; return ok; }
};
// A straight, level synthetic road: wheel samples at 10 Hz, timed fixes at 1 Hz
// (utc +1), course 90 deg, hd 0.8, each fix moved by the position speed x 1 s.
// lag: wheel samples already fed past the fix time when the fix is handled
// (the product handles a fix 0.6 s or more after its measurement time).
struct Road {
    WheelScale ws; Yaw yaw;
    uint64_t wt,ft,utc,lag,epoch;
    double lat,lon,course,hd,gps_kmh,pos_kmh,wheel_mps,spread;
    bool timed,rmc_ok;
    explicit Road(double kmh=72,double wheel_kmh=72) : wt(100*SEC),ft(100*SEC),utc(1765400000),lag(0),
        epoch(7),lat(37.5),lon(127.0),course(90),hd(0.8),gps_kmh(kmh),pos_kmh(kmh),
        wheel_mps(wheel_kmh/3.6),spread(0),timed(true),rmc_ok(true) { yaw.deg=0; yaw.ok=true; yaw.begin=yaw.end=0; }
    void wheels_to(uint64_t end) {
        for (;wt<=end;wt+=100*MSEC) ws.wheel(wt,wheel_mps,wheel_mps+spread/2,wheel_mps-spread/2,epoch);
    }
    WheelScaleFix fix() const {
        WheelScaleFix f; f.t_ns=ft; f.utc_s=utc; f.valid=true; f.fix_class=true; f.timed=timed;
        f.rmc_ok=rmc_ok; f.mode=2; f.lat_deg=lat; f.lon_deg=lon; f.course_deg=course;
        f.kmh=gps_kmh; f.hd=hd; return f;
    }
    void post(const WheelScaleFix& f) { wheels_to(f.t_ns+lag); ws.fix(f,yaw); }
    void post() { post(fix()); }
    // One second on along an arc that turns the course by turn_deg: the chord
    // runs along the mean course and has the arc's chord length.
    void move(double turn_deg=0) {
        const double s=pos_kmh/3.6,th=turn_deg*PI/180,brg=(course+turn_deg/2)*PI/180;
        const double chord=th!=0?s*std::sin(th/2)/(th/2):s;
        double dlat=chord*std::cos(brg)/meridian_m(lat)*180/PI;
        const double mid=lat+dlat/2;
        dlat=chord*std::cos(brg)/meridian_m(mid)*180/PI;
        lon+=chord*std::sin(brg)/(prime_m(mid)*std::cos(mid*PI/180))*180/PI; lat+=dlat;
        course=std::fmod(course+turn_deg+360,360); ft+=SEC; ++utc;
    }
    void step(double turn_deg=0) { move(turn_deg); post(); }
};
static const int NONE=WS_GATE_COUNT;
static bool counts_are(const WheelScaleCounts& c,unsigned accepted,unsigned untimed,int gate) {
    if (c.accepted!=accepted||c.untimed!=untimed) return false;
    for (int i=0;i<WS_GATE_COUNT;++i) if (c.gate[i]!=(i==gate?1u:0u)) return false;
    return true;
}
// One pair a -> b on a fresh road; the hook edits the road between the fixes.
template<class Edit> static WheelScaleCounts pair_with(Edit edit,double kmh=72,double wheel_kmh=72) {
    Road r(kmh,wheel_kmh); r.post(); edit(r); return r.ws.counts();
}
static void learns_ratio() {
    Road r(72,72/1.01); r.lag=600*MSEC;
    r.post();
    uint32_t seen=0; unsigned merged=0;
    for (int i=0;i<350;++i) {     // 7 km at 20 m/s
        r.step();
        if (r.ws.report_seq()==seen) continue;
        CHECK(r.ws.report_seq()==seen+1); seen=r.ws.report_seq();
        WheelScaleReport rep; CHECK(r.ws.report(seen,&rep));
        CHECK(rep.seq==seen&&rep.result==WS_MERGED); ++merged;
        CHECK(rep.w_m>=WS_BLOCK_M&&rep.w_m<WS_BLOCK_M+20);
        CHECK(near(rep.r,1.01,1e-8)&&near(rep.g_m,rep.r*rep.w_m,1e-6));
        CHECK(rep.t_ns==r.ft&&same(rep.state,r.ws.learner().state()));
        CHECK(rep.boot_g_m==r.ws.learner().boot_g_m()&&rep.boot_w_m==r.ws.learner().boot_w_m());
        CHECK(rep.counts.accepted==r.ws.counts().accepted&&rep.counts.accepted==unsigned(i+1));
    }
    CHECK(seen>=6&&merged==seen);
    CHECK(near(r.ws.k(),1.01,1e-4)&&r.ws.k()==r.ws.learner().k());
    CHECK(counts_are(r.ws.counts(),350,0,NONE));
    CHECK(near(r.ws.counts().accepted_w_m,350*20/1.01,1e-6));
    CHECK(r.ws.dirty());
    // Four reports are kept: the oldest are overwritten, none exists ahead.
    WheelScaleReport rep;
    CHECK(!r.ws.report(0,&rep)&&!r.ws.report(seen+1,&rep));
    CHECK(!r.ws.report(seen-4,&rep)&&r.ws.report(seen-3,&rep)&&rep.seq==seen-3);
    // begin(): a new worker keeps only the carried state.
    const WheelScaleState kept=r.ws.learner().state();
    r.ws.begin(kept);
    CHECK(same(r.ws.learner().state(),kept)&&r.ws.report_seq()==0&&!r.ws.report(seen,&rep));
    CHECK(counts_are(r.ws.counts(),0,0,NONE)&&r.ws.counts().accepted_w_m==0&&!r.ws.dirty());
    CHECK(r.ws.learner().boot_w_m()==0&&!r.ws.still(r.wt,0));
    r.step();                                  // no previous fix, no wheel history before it
    CHECK(counts_are(r.ws.counts(),0,0,NONE));
    r.step(); CHECK(counts_are(r.ws.counts(),1,0,NONE));
}
static void gate_each() {
    Road plain; plain.post(); plain.step();
    CHECK(counts_are(plain.ws.counts(),1,0,NONE));
    CHECK(near(plain.ws.counts().accepted_w_m,20,1e-9));
    CHECK(plain.yaw.begin==100*SEC&&plain.yaw.end==101*SEC);   // the gyro window is (T_a, T_b)
    // 1 time: utc +2; dt 2.0 s with utc +1.
    CHECK(counts_are(pair_with([](Road& r){ r.move(); ++r.utc; r.post(); }),0,0,WS_GATE_TIME));
    CHECK(counts_are(pair_with([](Road& r){ r.move(); r.ft+=SEC; r.post(); }),0,0,WS_GATE_TIME));
    CHECK(counts_are(pair_with([](Road& r){ r.move(); r.ft-=410*MSEC; r.post(); }),0,0,WS_GATE_TIME));
    // 2 wheelhole: a 0.7 s gap between two samples, or a new source epoch.
    CHECK(counts_are(pair_with([](Road& r){ r.wt+=600*MSEC; r.step(); }),0,0,WS_GATE_WHEELHOLE));
    CHECK(counts_are(pair_with([](Road& r){ ++r.epoch; r.step(); }),0,0,WS_GATE_WHEELHOLE));
    CHECK(counts_are(pair_with([](Road& r){ r.wt+=400*MSEC; r.step(); }),1,0,NONE));   // 0.5 s holds
    // 3 reverse: 1 at T_a - 1 s (back to 0 before T_a); still in reverse from
    // before the window; out of reverse before the window is fine.
    CHECK(counts_are(pair_with([](Road& r){ r.ws.reverse(r.ft-SEC,1); r.ws.reverse(r.ft-500*MSEC,0);
        r.step(); }),0,0,WS_GATE_REVERSE));
    CHECK(counts_are(pair_with([](Road& r){ r.ws.reverse(r.ft-3*SEC,1); r.step(); }),0,0,WS_GATE_REVERSE));
    CHECK(counts_are(pair_with([](Road& r){ r.ws.reverse(r.ft-3*SEC,1); r.ws.reverse(r.ft-2500*MSEC,0);
        r.step(); }),1,0,NONE));
    CHECK(counts_are(pair_with([](Road& r){ r.ws.reverse(r.ft-3*SEC,1); r.ws.reverse(r.ft-SEC,0);
        r.step(); }),0,0,WS_GATE_REVERSE));    // in reverse at T_a - 2 s
    // 4 speed: 25 km/h; GPS at 72 but wheels at 25.
    CHECK(counts_are(pair_with([](Road& r){ r.step(); },25,25),0,0,WS_GATE_SPEED));
    CHECK(counts_are(pair_with([](Road& r){ r.step(); },72,25),0,0,WS_GATE_SPEED));
    CHECK(counts_are(pair_with([](Road& r){ r.step(); },25,72),0,0,WS_GATE_SPEED));
    // 5 accel: wheels jump 1.5 m/s inside the pair.
    CHECK(counts_are(pair_with([](Road& r){ r.wheel_mps+=1.5; r.step(); }),0,0,WS_GATE_ACCEL));
    // 6 slip: front - rear 0.5 m/s at 20 m/s (limit 0.4); 0.35 passes.
    CHECK(counts_are(pair_with([](Road& r){ r.spread=0.5; r.step(); }),0,0,WS_GATE_SLIP));
    CHECK(counts_are(pair_with([](Road& r){ r.spread=0.35; r.step(); }),1,0,NONE));
    // 7 turn: course +6 deg on its arc; a straight course with gyro 6 deg, -6
    // deg or no gyro.
    CHECK(counts_are(pair_with([](Road& r){ r.step(6); }),0,0,WS_GATE_TURN));
    CHECK(counts_are(pair_with([](Road& r){ r.step(4); }),1,0,NONE));
    CHECK(counts_are(pair_with([](Road& r){ r.yaw.deg=6; r.step(); }),0,0,WS_GATE_TURN));
    CHECK(counts_are(pair_with([](Road& r){ r.yaw.deg=-6; r.step(); }),0,0,WS_GATE_TURN));
    CHECK(counts_are(pair_with([](Road& r){ r.yaw.ok=false; r.step(); }),0,0,WS_GATE_TURN));
    // 8 accuracy: hd 2.5 (a good fix up to 3); 2.0 passes.
    CHECK(counts_are(pair_with([](Road& r){ r.hd=2.5; r.step(); }),0,0,WS_GATE_ACCURACY));
    CHECK(counts_are(pair_with([](Road& r){ r.hd=2.0; r.step(); }),1,0,NONE));
    // 9 doppler: GPS speed 10 % above the position speed at both fixes.
    Road fast; fast.gps_kmh=72*1.1; fast.post(); fast.step();
    CHECK(counts_are(fast.ws.counts(),0,0,WS_GATE_DOPPLER));
    // The Doppler limit is max(1 m, 5 %): 1.2 m passes at 30 m/s, 0.8 m at 10 m/s.
    Road quick(108,108); quick.gps_kmh=108*1.04; quick.post(); quick.step();
    CHECK(counts_are(quick.ws.counts(),1,0,NONE));
    Road town(36,36); town.gps_kmh=36*1.08; town.post(); town.step();
    CHECK(counts_are(town.ws.counts(),1,0,NONE));
    // 10 wheelratio: wheels 7 % slow; 4 % passes.
    CHECK(counts_are(pair_with([](Road& r){ r.step(); },72,72*0.93),0,0,WS_GATE_WHEELRATIO));
    CHECK(counts_are(pair_with([](Road& r){ r.step(); },72,72*0.96),1,0,NONE));
    // Samples after T_b, already fed when the fix is handled, do not count.
    Road late; late.lag=600*MSEC; late.post(); late.move(); late.wheels_to(late.ft);
    late.wheel_mps=25; late.post();
    CHECK(counts_are(late.ws.counts(),1,0,NONE)&&near(late.ws.counts().accepted_w_m,20,1e-9));
}
// The wheelratio gate measures g against k x dw, k the learner's scale at the
// pair (deliberate change #2, validation doc 2.7): with a carried k = 1.03 a
// pair at g/dw = 1.075 is 4.4 % off and passes, one at 0.975 is 5.3 % off and
// fails. At k = 1.0, carried or initial, it is the old |g/dw - 1| <= 5 %.
static WheelScaleCounts ratio_pair(double k,double ratio,bool carried) {
    Road r(72,72/ratio);
    if (carried) { WheelScaleState s={5000*k,5000,k}; r.ws.begin(s); }
    r.post(); r.step(); return r.ws.counts();
}
static void ratio_follows_k() {
    CHECK(counts_are(ratio_pair(1.03,1.075,true),1,0,NONE));
    CHECK(counts_are(ratio_pair(1.03,0.975,true),0,0,WS_GATE_WHEELRATIO));
    CHECK(counts_are(ratio_pair(0.97,0.925,true),1,0,NONE));
    CHECK(counts_are(ratio_pair(0.97,1.025,true),0,0,WS_GATE_WHEELRATIO));
    const double ratios[]={0.94,0.945,0.955,0.96,1.0,1.04,1.045,1.055,1.06};
    for (size_t i=0;i<sizeof ratios/sizeof ratios[0];++i) {
        const double x=ratios[i];
        const int gate=std::fabs(x-1)<=WS_WHEEL_RATIO_MAX?NONE:WS_GATE_WHEELRATIO;
        CHECK(counts_are(ratio_pair(1.0,x,false),gate==NONE?1:0,0,gate));
        CHECK(counts_are(ratio_pair(1.0,x,true),gate==NONE?1:0,0,gate));
    }
}
// k moves inside one worker (no begin() in between) and the very next pair is
// gated on the new k, not on the k the worker began with. Wheels 2.5 % slow:
// from zero k goes 1.0 -> 1.025 at the block where S_W first reaches Dmin;
// from a carried 1.0 the first four blocks are screened and the fifth fires
// the detector. The next pair, at g/dw = 1.06, is 6 % off the old k and 3.4 %
// off the new one: it passes. A later pair at 0.97 (3 % off the old k, 5.4 %
// off the new) fails.
static void k_moves_then_gates(bool carried) {
    const double wheel_kmh=72/1.025;
    Road r(72,wheel_kmh);
    if (carried) r.ws.begin(S(100000,100000,1.0));
    r.post();
    for (int i=0;i<400&&r.ws.k()==1.0;++i) r.step();
    WheelScaleReport rep; CHECK(r.ws.report(r.ws.report_seq(),&rep));
    CHECK(rep.result==(carried?WS_FIRED:WS_MERGED)&&(!carried||r.ws.report_seq()==5));
    CHECK(near(r.ws.k(),1.025,1e-6)&&rep.state.k==r.ws.k());
    const WheelScaleCounts was=r.ws.counts();
    r.pos_kmh=r.gps_kmh=wheel_kmh*1.06; r.step();
    CHECK(r.ws.counts().accepted==was.accepted+1);
    CHECK(r.ws.counts().gate[WS_GATE_WHEELRATIO]==was.gate[WS_GATE_WHEELRATIO]);
    r.pos_kmh=r.gps_kmh=72; r.step();
    r.pos_kmh=r.gps_kmh=wheel_kmh*0.97; r.step();
    CHECK(r.ws.counts().accepted==was.accepted+2);
    CHECK(r.ws.counts().gate[WS_GATE_WHEELRATIO]==was.gate[WS_GATE_WHEELRATIO]+1);
}
static void ratio_follows_k_inside_worker() { k_moves_then_gates(false); k_moves_then_gates(true); }
// The reverse ring keeps 8 events: once one has fallen out, a time before the
// oldest kept event has an unknown state and counts as reverse.
static void reverse_ring_unknown() {
    CHECK(counts_are(pair_with([](Road& r){
        for (int i=0;i<8;++i) r.ws.reverse(r.ft-1500*MSEC+i*MSEC,0);
        r.step(); }),1,0,NONE));
    CHECK(counts_are(pair_with([](Road& r){
        for (int i=0;i<9;++i) r.ws.reverse(r.ft-1500*MSEC+i*MSEC,0);
        r.step(); }),0,0,WS_GATE_REVERSE));
}
// GPS distance is the arc: chord x (th/2)/sin(th/2), th the course change
// (wrapped across north here). A chord-only distance would give r = 0.9998.
static void arc_distance() {
    Road r; r.course=350; r.yaw.deg=4; r.post();
    for (int i=0;i<60&&!r.ws.report_seq();++i) r.step(4);
    WheelScaleReport rep;
    CHECK(r.ws.report_seq()==1&&r.ws.report(1,&rep));
    CHECK(near(rep.r,1.0,1e-7)&&r.ws.counts().gate[WS_GATE_TURN]==0);
}
static void untimed_counted() {
    Road r; r.post(); r.timed=false; r.step();
    CHECK(counts_are(r.ws.counts(),0,1,NONE));
    r.timed=true; r.step();                    // an untimed fix stays in the chain
    CHECK(counts_are(r.ws.counts(),0,2,NONE));
    r.step();
    CHECK(counts_are(r.ws.counts(),1,2,NONE));
    Road slow(4,4); slow.timed=false; slow.post(); slow.step();
    CHECK(counts_are(slow.ws.counts(),0,0,NONE));
    slow.timed=true; slow.step(); slow.step();
    CHECK(counts_are(slow.ws.counts(),0,0,NONE));
}
// Silent skips: dt outside (0.3, 2.6) s, no wheel integral at an end.
static void silent_skips() {
    CHECK(counts_are(pair_with([](Road& r){ r.move(); r.ft-=700*MSEC; r.post(); }),0,0,NONE));
    CHECK(counts_are(pair_with([](Road& r){ r.move(); r.ft+=1600*MSEC; r.post(); }),0,0,NONE));
    CHECK(counts_are(pair_with([](Road& r){ r.move(); r.ft+=1500*MSEC; r.post(); }),0,0,WS_GATE_TIME));
    // Wheels stopped arriving: T_b more than 0.5 s after the newest sample.
    CHECK(counts_are(pair_with([](Road& r){ r.move(); r.ws.fix(r.fix(),r.yaw); }),0,0,NONE));
    // T_b 0.5 s after the newest sample: the newest speed holds for 0.5 s.
    CHECK(counts_are(pair_with([](Road& r){ r.move(); r.wheels_to(r.ft-500*MSEC);
        r.ws.fix(r.fix(),r.yaw); }),1,0,NONE));
    // The last sample at or before T_b is 0.6 s old (a later one exists): no
    // wheel speed at T_b, so the speed gate.
    CHECK(counts_are(pair_with([](Road& r){ r.move(); r.wheels_to(r.ft-600*MSEC); r.wt=r.ft+200*MSEC;
        r.lag=300*MSEC; r.post(); }),0,0,WS_GATE_SPEED));
}
// An equal UTC (even on a bad fix) and a UTC of 0 change nothing. Ruling T3-d: an
// older UTC becomes last_utc and breaks the chain, as the study's references() did;
// that fix is not good there, so it starts no chain either.
static void repeat_utc_ignored() {
    Road r; r.post();
    WheelScaleFix again=r.fix(); again.t_ns+=500*MSEC; again.hd=9; r.post(again);
    CHECK(counts_are(r.ws.counts(),0,0,NONE));
    WheelScaleFix none=r.fix(); none.t_ns+=600*MSEC; none.utc_s=0; none.hd=9; r.post(none);
    CHECK(counts_are(r.ws.counts(),0,0,NONE));
    r.step();                                  // pairs with the first fix: dt 1.0 s
    CHECK(counts_are(r.ws.counts(),1,0,NONE));
    WheelScaleFix older=r.fix(); older.t_ns+=600*MSEC; older.utc_s-=1; r.post(older);
    CHECK(counts_are(r.ws.counts(),1,0,NONE));
    r.step();                                  // utc +1 on the step back: starts the chain
    CHECK(counts_are(r.ws.counts(),1,0,NONE));
    r.step(); CHECK(counts_are(r.ws.counts(),2,0,NONE));
}
// Ruling T3-d: one far-future UTC must not stop pairing for the life of the worker.
static void future_utc_recovers() {
    Road r; r.post(); r.step();
    CHECK(counts_are(r.ws.counts(),1,0,NONE));
    r.move(); r.utc+=1000; r.post(); r.utc-=1000;   // 1000 s ahead: the time gate
    CHECK(counts_are(r.ws.counts(),1,0,WS_GATE_TIME));
    r.step(); CHECK(counts_are(r.ws.counts(),1,0,WS_GATE_TIME));   // back at the real time: the step back
    r.step(); CHECK(counts_are(r.ws.counts(),1,0,WS_GATE_TIME));   // starts the chain
    r.step(); CHECK(counts_are(r.ws.counts(),2,0,WS_GATE_TIME));   // pairs again
    for (int i=0;i<3;++i) r.step();
    CHECK(counts_are(r.ws.counts(),5,0,WS_GATE_TIME));
}
// Ruling T1-a: rmc_ok false makes a fix not good; it ends the chain.
static void rmc_not_good() {
    Road r; r.post(); r.rmc_ok=false; r.step();
    CHECK(counts_are(r.ws.counts(),0,0,NONE));
    r.rmc_ok=true; r.step();
    CHECK(counts_are(r.ws.counts(),0,0,NONE));
    r.step();
    CHECK(counts_are(r.ws.counts(),1,0,NONE));
}
static void good_fix_rule() {
    for (int v=0;v<8;++v) {
        Road r; r.post(); r.move();
        WheelScaleFix f=r.fix();
        switch (v) {
        case 0: f.fix_class=false; break;
        case 1: f.mode=0; break;
        case 2: f.mode=3; break;
        case 3: f.course_deg=-1; break;
        case 4: f.course_deg=360; break;
        case 5: f.hd=0; break;
        case 6: f.hd=3.01; break;
        default: f.valid=false; break;
        }
        r.post(f); CHECK(counts_are(r.ws.counts(),0,0,NONE));
        r.step(); CHECK(counts_are(r.ws.counts(),0,0,NONE));
        r.step(); CHECK(counts_are(r.ws.counts(),1,0,NONE));
    }
    CHECK(counts_are(pair_with([](Road& r){ r.move(); WheelScaleFix f=r.fix(); f.mode=1; r.post(f); }),
                     1,0,NONE));
    CHECK(counts_are(pair_with([](Road& r){ r.move(); WheelScaleFix f=r.fix(); f.hd=3.0; r.post(f); }),
                     0,0,WS_GATE_ACCURACY));
    Road north; north.course=0; north.post(); north.step();
    CHECK(counts_are(north.ws.counts(),1,0,NONE));
}
static void open_block_survives_break() {
    Road r; r.post();
    for (int i=0;i<30;++i) r.step();           // 600 m
    CHECK(counts_are(r.ws.counts(),30,0,NONE)&&!r.ws.report_seq());
    r.ws.break_chain();
    r.step();
    CHECK(counts_are(r.ws.counts(),30,0,NONE));
    for (int i=0;i<25;++i) r.step();           // 500 m more
    CHECK(counts_are(r.ws.counts(),55,0,NONE)&&r.ws.report_seq()==1);
    WheelScaleReport rep; CHECK(r.ws.report(1,&rep));
    CHECK(rep.w_m>=WS_BLOCK_M&&rep.w_m<WS_BLOCK_M+21&&near(rep.r,1.0,1e-8));
}
// break_chain also ends wheel continuity: a pair whose start lies before the
// first sample after the break crosses a wheel hole.
static void break_ends_wheel_continuity() {
    Road r; r.lag=600*MSEC; r.post();          // wheels fed to T + 0.6 s
    r.ws.break_chain();
    r.ft+=650*MSEC; ++r.utc; r.lon+=13/(prime_m(r.lat)*std::cos(r.lat*PI/180))*180/PI;
    r.post();                                  // T_a before the first sample after the break
    CHECK(counts_are(r.ws.counts(),0,0,NONE));
    r.step();
    CHECK(counts_are(r.ws.counts(),0,0,WS_GATE_WHEELHOLE));
    r.step();
    CHECK(r.ws.counts().accepted==1);
}
static void still_rule() {
    Road r; r.post();
    CHECK(!r.ws.still(r.ft,0));                // moving
    r.wheels_to(110*SEC); r.wheel_mps=0; r.wheels_to(115000*MSEC);
    CHECK(!r.ws.still(115000*MSEC,5*SEC));     // 4.9 s of zeros
    r.wheels_to(115100*MSEC);
    CHECK(r.ws.still(115100*MSEC,5*SEC));      // 5.0 s of exact-zero samples
    CHECK(!r.ws.still(115100*MSEC,5100*MSEC));
    CHECK(r.ws.still(116100*MSEC,5*SEC));      // newest sample 1.0 s old
    CHECK(!r.ws.still(116300*MSEC,5*SEC));     // 1.2 s old
    Road blip; blip.post(); blip.wheels_to(110*SEC); blip.wheel_mps=0; blip.wheels_to(112*SEC);
    blip.wheel_mps=0.01; blip.wheels_to(112100*MSEC); blip.wheel_mps=0; blip.wheels_to(115100*MSEC);
    CHECK(!blip.ws.still(115100*MSEC,5*SEC));
    CHECK(blip.ws.still(115100*MSEC,2900*MSEC));
    // A stop longer than the wheel ring (25.6 s at 10 Hz) stays still.
    blip.wheels_to(180*SEC);
    CHECK(blip.ws.still(180*SEC,60*SEC)&&!blip.ws.still(180*SEC,68*SEC));
    WheelScale none; CHECK(!none.still(SEC,0));
}
static void stored_clears_dirty() {
    Road r; r.post();
    for (int i=0;i<60&&r.ws.report_seq()<1;++i) r.step();
    CHECK(r.ws.report_seq()==1&&r.ws.dirty());
    const uint32_t first=r.ws.report_seq();
    r.ws.stored(first);
    CHECK(!r.ws.dirty());
    for (int i=0;i<60&&r.ws.report_seq()<2;++i) r.step();
    WheelScaleReport rep;
    CHECK(r.ws.report(2,&rep)&&rep.result==WS_MERGED&&r.ws.dirty());
    r.ws.stored(first);
    CHECK(r.ws.dirty());
    r.ws.stored(r.ws.report_seq());
    CHECK(!r.ws.dirty());
    // A screened block changes no state: not dirty.
    Road far(72,72/1.03); far.ws.begin(S(100000,100000,1.0)); far.post();
    for (int i=0;i<60&&far.ws.report_seq()<1;++i) far.step();
    CHECK(far.ws.report(1,&rep)&&rep.result==WS_DROPPED_SCREEN&&!far.ws.dirty());
    CHECK(far.ws.k()==1.0);
    // adopt (test seam): the state is loaded and dirty until stored.
    far.ws.adopt(S(10050,10000,1.005));
    CHECK(far.ws.dirty()&&far.ws.k()==1.005&&same(far.ws.learner().state(),S(10050,10000,1.005)));
    far.ws.stored(far.ws.report_seq());
    CHECK(!far.ws.dirty());
}
static void gate_names() {
    static const char* const want[]={"time","wheelhole","reverse","speed","accel","slip","turn",
        "accuracy","doppler","wheelratio"};
    for (int i=0;i<WS_GATE_COUNT;++i) CHECK(!std::strcmp(wheel_scale_gate_name(WheelScaleGate(i)),want[i]));
    CHECK(WS_GATE_COUNT==10&&!std::strcmp(wheel_scale_gate_name(WS_GATE_COUNT),"unknown"));
}
int main() {
    fresh_needs_dmin(); range_drop(); screen_drop_counts_boot(); detector_fires_once();
    fresh_never_fires(); fire_out_of_range_keeps_k(); held_out_of_range(); state_ok();
    result_names();
    learns_ratio(); gate_each(); ratio_follows_k(); ratio_follows_k_inside_worker(); reverse_ring_unknown(); arc_distance(); untimed_counted();
    silent_skips(); repeat_utc_ignored(); future_utc_recovers(); rmc_not_good(); good_fix_rule(); open_block_survives_break();
    break_ends_wheel_continuity(); still_rule(); stored_clears_dirty(); gate_names();
    std::printf("MODEL wheel scale learner and evidence: %u checks (synthetic)\n",checks);
}
