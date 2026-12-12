// Wheel scale in the pipeline (validation/WHEEL_SCALE_2026-12-11.md): the
// learned k feeds from the drained wheel, reverse and POSITION events and is
// used at one place only, the BETA core's wheel speed. End to end through the
// real Pipeline (MODEL + BETA), BetaController and adapter POSITION/SEND path
// with the synthetic car of test_position_shift.cpp: wheel events at 10 Hz,
// yaw windows at 10 Hz, worker turns every 50 ms, a fix every second that
// reports where the car was 1.25 s before its POSITION hook, with the LDS
// latitude write time 0.65 s before the hook (receiver 0.60 s + 0.65 s).
// GPS lag shift on, as in the product. Not vehicle evidence.
//   * learns_in_pipeline: wheels 1 % slow on a straight drive: k = 1.01 after
//     8 km and the applied factor follows; off, nothing is fed;
//   * nonreplacement_sends_identical: k = 1.02 against off on the same drive
//     with a 30 s loss: every send but a replacement (choice 3; loss speed,
//     choice 8, and the GPS lag shift, choice 9, included) is the same 48
//     bytes; the replacement runs 2 % further from the loss point and
//     reports a 2 % higher speed;
//   * frozen_during_outage: a block that closes at the last good fix before
//     a loss changes k, but the applied factor keeps its value through the
//     loss and takes k only after the fix returns;
//   * rmc_status_fields: a fix whose LDS heading has an origin and the RMC
//     status V forms no pair; status A, or V without an origin, pairs;
//   * reset_keeps_k: a pipeline reset keeps k and the factor, the next fix
//     forms no pair, and a REVERSE change discarded with the queue still
//     reaches the scale;
//   * no_sequence_reject: through all of these, and while k moves between
//     every two worker turns, the BETA core never rejects a step for
//     E_SEQUENCE (a speed change without a new SPEED sample).
#include "runtime/beta_controller.h"
#include "adapter/session_hooks.h"
#include "navigation/pipeline.h"
#include "navigation/wheel_scale.h"
#include "runtime/lds_association_protocol.h"
#include "sensors/nmea_course_token.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

namespace A = mx5::adapter;
namespace N = mx5::navigation;
namespace R = mx5::runtime;
namespace L = mx5::runtime::lds_association;
namespace T = mx5::sensors::nmea_course_token;

namespace {
const uint64_t MS = 1000000ULL, S = 1000000000ULL;
const uint64_t AGE_MS = 1250, WAIT_MS = 650;   // fix age at the hook; LDS write before the hook
const double PI = 3.14159265358979323846, LAT0 = 37.5, LON0 = 127.0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
int failures, reported;
// One line per scenario: PASS only when none of its checks failed.
#define RESULT(...) do { printf(failures == reported ? "PASS " : "FAIL "); printf(__VA_ARGS__); reported = failures; } while (0)
// Over every worker turn of every scenario run so far.
unsigned long ticks_seen, sequence_rejects;
struct Journal {
    std::vector<std::string> lines; bool failed;
    Journal() : failed(false) {}
    void line(const char* s) { lines.push_back(s); }
    void fail() { failed = true; }
};
uint64_t g_now;
std::vector<A::Observation> pending;
R::BetaShared shared;
int manager_object, storage_object;
uint8_t sent[48];
uint64_t utc = 1700000000;
bool hooking;   // inside a POSITION hook: the association has an LDS write time
// rmc_status_fields: the HEADING origin and RMC status the association
// reports, and whether the POSITION the pipeline receives loses that origin
// after the adapter's checks. Elsewhere: no origin, status unknown.
uint64_t heading_origin;
T::RmcStatus heading_rmc = T::RMC_UNKNOWN;
bool strip_heading_origin;
uint64_t clock_fn(void*) { return g_now; }
void sink_fn(const A::Observation* o, void*) { pending.push_back(*o); }
bool provenance_fn(void*, const A::PositionContext&, A::Provenance* out, void*) {
    if (R::beta_provenance(shared, out)) return true;
    memset(out, 0, sizeof *out); return false;
}
void storage_fn(void*, const void* storage) { R::beta_observe_storage(shared, storage); }
void event_fn(void*, const char* what) { R::beta_count_event(shared, what); }
int32_t fake_send(void*, A::VehicleData* d) {
    if (d && d->payload && d->length == 48) memcpy(sent, d->payload, 48);
    return 0;
}
// The association the way runtime.cpp hands it over: a request trace and a
// record that the adapter itself checks against it. The LDS wrote the
// latitude WAIT_MS before the hook, so every fix is timed.
R::request_trace::Result request_fn(const void*, R::request_trace::Trace* out, void*) {
    *out = R::request_trace::Trace();
    if (!hooking) return R::request_trace::NOT_FOUND;
    out->request.id = 7; out->request.epoch = 1; out->worker.id = 9; out->worker.epoch = 1;
    return R::request_trace::OK;
}
bool association_fn(const A::PositionContext& c, L::Owned* out, void*) {
    if (!hooking) return false;
    L::Owned a = L::Owned();
    a.result = L::MATCHED_LOCKED_FOR_SEND; a.stage = L::LOCKED_FOR_SEND;
    a.call_sequence = c.call_sequence; a.prediction_generation = c.prediction_generation;
    a.view_revision = 1; a.layout_version = L::protocol::VERSION; a.source_instance = 1; a.record_sequence = 1;
    a.locked_observed_ns = g_now; a.request_id = 7; a.request_epoch = 1; a.worker_id = 9; a.worker_epoch = 1;
    a.fields[mx5::sensors::lds_lineage::LATITUDE].write_sequence = 1;
    a.fields[mx5::sensors::lds_lineage::LATITUDE].observed_ns = g_now - WAIT_MS * MS;
    a.fields[mx5::sensors::lds_lineage::HEADING].write_sequence = heading_origin;
    a.heading_rmc_status = heading_rmc;
    *out = a;
    return true;
}
void put32(uint8_t* p, uint32_t v) { for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
void put64(uint8_t* p, uint64_t v) { put32(p, uint32_t(v)); put32(p + 4, uint32_t(v >> 32)); }
void putd(uint8_t* p, double v) { uint64_t b; memcpy(&b, &v, 8); put64(p, b); }
uint32_t get32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }

// Metres per degree at LAT0 with the WGS84 radii the learner measures GPS
// distance with (wheel_scale_chord_m), so fixes on this east-bound drive are
// exactly as far apart as the car drove.
double wgs84_w() { const double f = 1 / 298.257223563, e2 = f * (2 - f), s = sin(LAT0 * PI / 180); return sqrt(1 - e2 * s * s); }
double m_per_deg_lat() { const double f = 1 / 298.257223563, e2 = f * (2 - f), w = wgs84_w(); return 6378137.0 * (1 - e2) / (w * w * w) * PI / 180; }
double m_per_deg_lon() { return 6378137.0 / wgs84_w() * cos(LAT0 * PI / 180) * PI / 180; }
double north_of(const uint8_t* b) { return (int32_t(get32(b + 8)) / 1e7 - LAT0) * m_per_deg_lat(); }
double east_of(const uint8_t* b) { return (int32_t(get32(b + 12)) / 1e7 - LON0) * m_per_deg_lon(); }
double speed_of(const uint8_t* b) { return int32_t(get32(b + 36)) / 1000.0; }   // m/s

N::WheelScaleState state(double sg_m, double sw_m, double k) { N::WheelScaleState s = {sg_m, sw_m, k}; return s; }

struct Truth { uint64_t t; double north, east, heading; };   // m from LAT0/LON0, rad
struct Sent { int choice; double north, east; uint8_t bytes[48], original[48]; };
// After each worker turn: the BETA outage flag, the factor the BETA core uses,
// k and the number of closed blocks.
struct Tick { uint64_t t; bool outage; double applied, k; uint32_t blocks; };

// One scenario: the product objects and the synthetic car.
struct Car {
    N::Pipeline nav;
    R::BetaController beta;
    Journal j;
    uint64_t seq, last_motion, next_tick, utc_base;
    double kmh, wheel_ratio;      // true (GPS) speed; the wheels report kmh / wheel_ratio
    std::vector<Truth> path;      // the true path at every 50 ms tick
    Truth now;
    std::vector<Tick> ticks;
    Car(bool ws_on, const N::WheelScaleState& carried) : beta(shared), seq(0), last_motion(0), next_tick(0),
                                                          utc_base(utc), kmh(0), wheel_ratio(1.0) {
        const mx5_dr_context x = {1, 1, 1};
        assert(nav.init_model(N::research_model_profile(), mx5_dr_default_config(), x, true, true, true));
        assert(nav.enable_beta(R::beta_profile_tunnel()));
        nav.wheel_scale_begin(ws_on, carried);
        nav.set_position_shift(true);
        assert(beta.set_position_shift(true));
        A::set_position_shift(true);
        g_now = S;
        pending.clear();          // the last sends of the scenario before belong to its worker
        assert(beta.enable(j, g_now, 0) && A::mode() == A::BETA);
        next_tick = g_now;
        now.t = g_now; now.north = now.east = 0; now.heading = PI / 2;
        path.push_back(now);
    }
    ~Car() { beta.disable(j, g_now, "test_end"); A::set_position_shift(false); }
    void wheel(uint64_t t) {
        const N::ModelProfile p = N::research_model_profile();
        N::RawEvent e = N::RawEvent();
        e.kind = N::WHEELS; e.epoch = 1; e.receive_seq = ++seq; e.received_ns = t;
        const double c = (kmh / wheel_ratio - p.wheel_zero_kmh) / p.wheel_kmh_per_count;
        e.raw[0] = e.raw[1] = e.raw[2] = e.raw[3] = uint16_t(lround(c));
        assert(nav.enqueue_raw(e) == N::PIPELINE_OK);
        last_motion = t;
    }
    void yaw(uint64_t t) {
        const N::ModelProfile p = N::research_model_profile();
        N::RawEvent e = N::RawEvent();
        e.kind = N::YAW; e.epoch = 1; e.receive_seq = ++seq; e.received_ns = t; e.count = 5;
        e.raw[0] = uint16_t(lround(p.yaw_zero * 5));
        const N::PipelineResult r = nav.enqueue_raw(e);
        if (r != N::PIPELINE_OK && r != N::PIPELINE_WAITING) {
            fprintf(stderr, "yaw %s\n", N::pipeline_result_name(r)); assert(false);
        }
    }
    void turn(uint64_t t) {
        g_now = t;
        for (size_t i = 0; i < pending.size(); ++i) {
            const A::Observation& o = pending[i];
            if (o.kind == A::Observation::SEND) { beta.send(o); nav.note_send(o); }
            else {
                A::Observation p = o;
                if (strip_heading_origin) p.lds_association.fields[mx5::sensors::lds_lineage::HEADING].write_sequence = 0;
                nav.enqueue_position(p); beta.position(j, o, t);
            }
        }
        pending.clear();
        if (t > nav.reorder_ns()) nav.drain(t - nav.reorder_ns());
        const char* fault = A::faulted() ? "adapter_fault" : A::mode() != A::BETA ? "adapter_mode_changed" : 0;
        beta.tick(j, t, nav, true, last_motion, 1, fault);
        ++ticks_seen;
        if (nav.beta_core_result() == MX5_DR_E_SEQUENCE || nav.beta_core_failure() == MX5_DR_E_SEQUENCE) {
            fprintf(stderr, "  E_SEQUENCE at %.2f s\n", t / 1e9); ++sequence_rejects;
        }
        const Tick k = {t, nav.wheel_episode().active, nav.wheel_scale_applied(), nav.wheel_scale().k(),
                        nav.wheel_scale().report_seq()};
        ticks.push_back(k);
    }
    // Advance to `until`: the true path, wheels and yaw every 100 ms, worker turns every 50 ms.
    void run(uint64_t until) {
        while (next_tick + 50 * MS <= until) {
            next_tick += 50 * MS;
            const double dt = 0.05, v = kmh / 3.6;
            now.north += v * cos(now.heading) * dt; now.east += v * sin(now.heading) * dt; now.t = next_tick;
            path.push_back(now);
            if ((next_tick / (50 * MS)) % 2 == 0) wheel(next_tick);
            else yaw(next_tick);
            turn(next_tick);
        }
        g_now = until;
    }
    Truth at(uint64_t t) const {
        for (size_t i = path.size(); i-- > 0;) if (path[i].t <= t) return path[i];
        return path[0];
    }
    // One OEM POSITION with its LOCATION at the present time. mode 1: the
    // place the receiver measured AGE_MS ago; frozen: that place instead (a
    // receiver that has lost the fix repeats its last one).
    Sent fix(int mode, double gps_kmh, const Truth* frozen = 0) {
        const uint64_t t = g_now;
        const Truth m = frozen ? *frozen : at(t - AGE_MS * MS);
        if (mode) ++utc;
        const double lat = LAT0 + m.north / m_per_deg_lat(), lon = LON0 + m.east / m_per_deg_lon();
        const double course_deg = fmod(m.heading * 180 / PI + 720, 360);
        uint8_t position[72]; memset(position, 0, sizeof position);
        put32(position, uint32_t(mode)); put64(position + 8, utc);
        putd(position + 16, lat); putd(position + 24, lon); putd(position + 40, course_deg);
        putd(position + 48, gps_kmh); putd(position + 56, mode ? 1.0 : 99.0); putd(position + 64, mode ? 1.0 : 99.0);
        Sent r = Sent();
        for (unsigned i = 0; i < 48; ++i) r.original[i] = uint8_t(0x40 + i);
        // The send's own time counts from the car's start, so two cars on the
        // same drive send the same stock bytes (the POSITION UTC must keep
        // rising across scenarios for the adapter and the learner).
        put64(r.original, (1700000000ULL + utc - utc_base) * 1000);
        put32(r.original + 8, uint32_t(int32_t(lround(lat * 1e7)))); put32(r.original + 12, uint32_t(int32_t(lround(lon * 1e7))));
        r.original[16] = mode ? 1 : 0; put32(r.original + 20, 3000);
        r.original[32] = 1; put32(r.original + 36, uint32_t(lround(gps_kmh / 3.6 * 1000)));
        r.original[40] = 1; put32(r.original + 44, uint32_t(lround(course_deg * 1e6)));
        uint8_t payload[48]; memcpy(payload, r.original, 48);
        A::VehicleData data = {1, payload, 48};
        const size_t before = pending.size();
        hooking = true;
        A::position_enter(&manager_object, position);
        assert(A::send_vehicle_data(&storage_object, &data) == 0);
        A::position_leave();
        hooking = false;
        assert(!memcmp(payload, r.original, 48));               // OEM memory untouched
        r.choice = -1;
        for (size_t i = before; i < pending.size(); ++i)
            if (pending[i].kind == A::Observation::SEND) r.choice = int(pending[i].choice);
        memcpy(r.bytes, sent, 48);
        r.north = north_of(sent); r.east = east_of(sent);
        return r;
    }
};
// Drive `seconds` at the car's speed with a good fix every second.
uint64_t drive(Car& c, uint64_t t, unsigned seconds, std::vector<Sent>* sends = 0) {
    for (unsigned k = 0; k < seconds; ++k) {
        t += S; c.run(t);
        const Sent s = c.fix(1, c.kmh);
        if (sends) sends->push_back(s);
    }
    return t;
}
bool same_counts(const N::WheelScaleCounts& a, const N::WheelScaleCounts& b) {
    if (a.accepted != b.accepted || a.untimed != b.untimed) return false;
    for (unsigned g = 0; g < N::WS_GATE_COUNT; ++g) if (a.gate[g] != b.gate[g]) return false;
    return true;
}
unsigned gate_total(const N::WheelScaleCounts& c) {
    unsigned n = 0;
    for (unsigned g = 0; g < N::WS_GATE_COUNT; ++g) n += c.gate[g];
    return n;
}

void learns_in_pipeline() {
    {
        // 72 km/h, wheels 1 % slow: k = GPS / wheel = 1.01 (the wheel count
        // rounds 71.287 km/h to 71.29, 4e-5 off).
        Car c(true, N::wheel_scale_initial());
        c.kmh = 72.0; c.wheel_ratio = 1.01;
        const uint64_t t = drive(c, S, 400);            // 8 km
        c.run(t + 500 * MS);                            // the last fix drained, a SPEED after it
        const N::WheelScale& w = c.nav.wheel_scale();
        const N::WheelScaleCounts& n = w.counts();
        CHECK(fabs(w.k() - 1.01) <= 2e-4 && c.nav.wheel_scale_applied() == w.k());
        CHECK(w.report_seq() >= 5 && w.learner().state().sw_m >= N::WS_DMIN_M);
        // Every pair of the clean drive is judged and accepted: the wheel
        // samples and yaw windows up to each fix were drained before it.
        CHECK(n.accepted >= 397 && n.untimed == 0 && gate_total(n) == 0);
        printf("  k %.6f applied %.6f blocks %u accepted %u gates %u\n", w.k(), c.nav.wheel_scale_applied(),
               w.report_seq(), n.accepted, gate_total(n));
    }
    {
        Car c(false, N::wheel_scale_initial());
        c.kmh = 72.0; c.wheel_ratio = 1.01;
        const uint64_t t = drive(c, S, 100);
        c.run(t + 500 * MS);
        const N::WheelScale& w = c.nav.wheel_scale();
        CHECK(!c.nav.wheel_scale_on() && w.k() == 1.0 && c.nav.wheel_scale_applied() == 1.0);
        CHECK(w.counts().accepted == 0 && w.counts().untimed == 0 && gate_total(w.counts()) == 0 && w.report_seq() == 0);
    }
    RESULT("learns_in_pipeline\n");
}

// Straight at 72 km/h, a 30 s loss (the receiver repeats its last fix), the fix returns.
struct Outage { std::vector<Sent> sends; size_t last_fix; };
Outage outage_drive(bool on) {
    Outage d;
    Car c(on, on ? state(10200, 10000, 1.02) : N::wheel_scale_initial());
    c.kmh = 72.0;
    uint64_t t = drive(c, S, 20, &d.sends);
    t += S; c.run(t);
    const Truth frozen = c.at(t - AGE_MS * MS);
    d.last_fix = d.sends.size(); d.sends.push_back(c.fix(1, 72.0));
    for (unsigned k = 0; k < 30; ++k) { t += S; c.run(t); d.sends.push_back(c.fix(0, 72.0, &frozen)); }
    drive(c, t, 10, &d.sends);
    CHECK(c.nav.wheel_scale_applied() == (on ? 1.02 : 1.0));
    return d;
}
void nonreplacement_sends_identical() {
    const Outage a = outage_drive(true), b = outage_drive(false);
    CHECK(a.sends.size() == b.sends.size());
    unsigned compared = 0, replaced = 0, loss_speed = 0, shifted = 0;
    size_t last = 0;
    for (size_t i = 0; i < a.sends.size() && i < b.sends.size(); ++i) {
        const Sent& x = a.sends[i];
        const Sent& y = b.sends[i];
        if (x.choice != y.choice) { fprintf(stderr, "  send %zu: choice %d, off %d\n", i, x.choice, y.choice); CHECK(false); }
        if (x.choice == A::BETA_REPLACEMENT) { ++replaced; last = i; continue; }
        if (x.choice == A::BETA_LOSS_SPEED) ++loss_speed;
        if (x.choice == A::BETA_POSITION_SHIFT) ++shifted;
        ++compared;
        if (memcmp(x.bytes, y.bytes, 48)) {
            for (unsigned k = 0; k < 48; ++k)
                if (x.bytes[k] != y.bytes[k]) fprintf(stderr, "  send %zu choice %d byte %u: %02x, off %02x\n", i, x.choice, k, x.bytes[k], y.bytes[k]);
            CHECK(false);
        }
    }
    // The lag shift moves a FIX send by the motion table (wheel speed times
    // active_scale): it must not see k.
    CHECK(replaced >= 1 && compared >= 30 && shifted >= 1);
    // The loss point: where the last good fix was sent. Driving east, the
    // along-track distance is the east difference.
    const double loss = a.sends[a.last_fix].east;
    const double da = a.sends[last].east - loss, db = b.sends[last].east - loss;
    const double sa = speed_of(a.sends[last].bytes), sb = speed_of(b.sends[last].bytes);
    CHECK(db > 300 && fabs(da / db - 1.02) <= 0.003);
    // The choice-3 speed field comes from the core estimate: it follows k.
    CHECK(sb > 15 && fabs(sa / sb - 1.02) <= 0.003);
    RESULT("nonreplacement_sends_identical (%u compared, %u of them choice 8, %u choice 9; %u replaced; last replacement"
           " %.1f m vs %.1f m off, ratio %.4f; speed %.3f vs %.3f m/s)\n", compared, loss_speed, shifted, replaced,
           da, db, da / db, sa, sb);
}

void frozen_during_outage() {
    // Carried 5 km at 1.0; the drive's GPS ratio is 1.01, so the first block
    // merges and moves k. Drive until the next fix will close that block (a
    // constant speed adds the same wheel distance per pair).
    Car c(true, state(5000, 5000, 1.0));
    c.kmh = 72.0; c.wheel_ratio = 1.01;
    uint64_t t = S;
    double before = 0;
    for (unsigned n = 0; n < 120; ++n) {
        t += S; c.run(t); c.fix(1, 72.0);
        c.run(t + 500 * MS);                            // that fix is drained
        const double w = c.nav.wheel_scale().counts().accepted_w_m, step = w - before;
        before = w;
        if (step > 0 && w + step >= N::WS_BLOCK_M) break;
    }
    CHECK(c.nav.wheel_scale().report_seq() == 0 && c.nav.wheel_scale_applied() == 1.0);
    // The last good fix (hook at a wheel sample) closes the block; the loss
    // begins 50 ms later, before the next wheel sample.
    t += S; c.run(t);
    const Truth frozen = c.at(t - AGE_MS * MS);
    c.fix(1, 72.0);
    const size_t from = c.ticks.size();
    c.run(t + 50 * MS); c.fix(0, 72.0, &frozen);
    for (unsigned k = 0; k < 10; ++k) { t += S; c.run(t); c.fix(0, 72.0, &frozen); }
    t = drive(c, t, 3);
    c.run(t + 500 * MS);
    size_t start = c.ticks.size(), end = c.ticks.size(), changed = c.ticks.size();
    for (size_t i = from; i < c.ticks.size(); ++i) {
        if (start == c.ticks.size() && c.ticks[i].outage) start = i;
        if (start != c.ticks.size() && end == c.ticks.size() && !c.ticks[i].outage) end = i;
        if (changed == c.ticks.size() && c.ticks[i].applied != 1.0) changed = i;
    }
    CHECK(start < end && end < c.ticks.size() && end - start >= 150);   // a 10 s outage, 20 turns a second
    if (start < c.ticks.size()) {
        const Tick& s = c.ticks[start];
        const double kept = s.applied;
        // At the first mode-0 POSITION the block has closed and k moved, the
        // factor has not.
        CHECK(kept == 1.0 && s.blocks == 1 && s.k > 1.0005);
        for (size_t i = start; i < end; ++i) if (c.ticks[i].applied != kept) { CHECK(false); break; }
        // It takes k only after the first fix of the return.
        CHECK(changed >= end && changed < c.ticks.size() && c.ticks[changed].applied == s.k);
        CHECK(c.ticks.back().applied == c.ticks.back().k && c.ticks.back().k == s.k);
        RESULT("frozen_during_outage (k 1.0 -> %.6f at the last good fix; factor %.6f through %zu turns of the loss,"
               " k %zu turn(s) after the return)\n", s.k, kept, end - start, changed >= end ? changed - end : 0);
    } else RESULT("frozen_during_outage (no outage)\n");
}

// 20 s at 72 km/h with the given HEADING lineage: the pair counts.
N::WheelScaleCounts rmc_drive(uint64_t origin, T::RmcStatus rmc, bool strip) {
    heading_origin = origin; heading_rmc = rmc; strip_heading_origin = strip;
    N::WheelScaleCounts n;
    {
        Car c(true, N::wheel_scale_initial());
        c.kmh = 72.0;
        const uint64_t t = drive(c, S, 20);
        c.run(t + 500 * MS);
        n = c.nav.wheel_scale().counts();
    }
    heading_origin = 0; heading_rmc = T::RMC_UNKNOWN; strip_heading_origin = false;
    return n;
}
void rmc_status_fields() {
    // Ruling T1-a: the RMC status counts only when the LDS heading has an
    // origin. Status V with an origin makes the fix no reference, so no pair
    // forms at all (WheelScale has no gate count for it: it skips such a fix
    // like one without a course). Status A with an origin pairs as usual.
    const N::WheelScaleCounts a = rmc_drive(1, T::RMC_A, false), v = rmc_drive(1, T::RMC_V, false);
    CHECK(a.accepted >= 15 && a.untimed == 0 && gate_total(a) == 0);
    CHECK(v.accepted == 0 && v.untimed == 0 && gate_total(v) == 0);
    // V without an origin never passes the adapter (association_matches
    // drops the association), so those fixes reach the pipeline untimed.
    const N::WheelScaleCounts n = rmc_drive(0, T::RMC_V, false);
    CHECK(n.accepted == 0 && n.untimed >= 15);
    // The pipeline's own rule past that check: V whose origin is gone counts
    // as no status, and the fixes pair.
    const N::WheelScaleCounts s = rmc_drive(1, T::RMC_V, true);
    CHECK(s.accepted >= 15 && s.untimed == 0 && gate_total(s) == 0);
    RESULT("rmc_status_fields (accepted: A %u, V %u, V past the adapter without origin %u;"
           " V without origin through the adapter %u untimed)\n", a.accepted, v.accepted, s.accepted, n.untimed);
}

void reset_keeps_k() {
    Car c(true, N::wheel_scale_initial());
    c.nav.wheel_scale_adopt(state(10100, 10000, 1.01));
    c.kmh = 72.0;
    uint64_t t = drive(c, S, 10);
    c.run(t + 500 * MS);
    const double k = c.nav.wheel_scale().k(), applied = c.nav.wheel_scale_applied();
    CHECK(k == 1.01 && applied == k);                   // the adopted k, taken at a SPEED event
    // A REVERSE change still in the queue when the pipeline resets.
    N::RawEvent e = N::RawEvent();
    e.kind = N::REVERSE; e.epoch = 1; e.receive_seq = ++c.seq; e.received_ns = g_now; e.reverse = 1;
    CHECK(c.nav.enqueue_raw(e) == N::PIPELINE_OK);
    c.nav.reset(c.nav.context());
    CHECK(c.nav.wheel_scale().k() == k && c.nav.wheel_scale_applied() == applied);
    const N::WheelScaleCounts held = c.nav.wheel_scale().counts();
    // The next fix forms no pair.
    t += S; c.run(t); c.fix(1, 72.0); c.run(t + 500 * MS);
    CHECK(same_counts(c.nav.wheel_scale().counts(), held));
    // The one after it pairs: its wheel distance crosses the reset (a hole).
    t += S; c.run(t); c.fix(1, 72.0); c.run(t + 500 * MS);
    const N::WheelScaleCounts hole = c.nav.wheel_scale().counts();
    CHECK(hole.gate[N::WS_GATE_WHEELHOLE] == held.gate[N::WS_GATE_WHEELHOLE] + 1 && gate_total(hole) == gate_total(held) + 1);
    // The next pair has whole wheel data and lies after the discarded change:
    // the scale saw it, so the pair is a reverse one.
    t += S; c.run(t); c.fix(1, 72.0); c.run(t + 500 * MS);
    const N::WheelScaleCounts after = c.nav.wheel_scale().counts();
    CHECK(after.gate[N::WS_GATE_REVERSE] == hole.gate[N::WS_GATE_REVERSE] + 1 && after.accepted == held.accepted);
    CHECK(c.nav.wheel_scale().k() == k && c.nav.wheel_scale_applied() == applied);
    RESULT("reset_keeps_k\n");
}

void no_sequence_reject() {
    // Run alone: the other scenarios first.
    if (!ticks_seen) { learns_in_pipeline(); nonreplacement_sends_identical(); frozen_during_outage(); reset_keeps_k(); }
    {
        // In those, k moves only when a good fix closes a block, and that fix
        // also reseeds the BETA core. Here k moves between every two worker
        // turns (the adopt seam) for 2 s while the core steps: the factor
        // still waits for the next SPEED sample.
        Car c(true, N::wheel_scale_initial());
        c.kmh = 72.0;
        const uint64_t t = drive(c, S, 10);
        bool seeded = true;
        for (unsigned k = 1; k <= 40; ++k) {
            c.nav.wheel_scale_adopt(k % 2 ? state(10200, 10000, 1.02) : state(10100, 10000, 1.01));
            c.run(t + k * 50 * MS);
            seeded = seeded && c.nav.beta_seeded();
            if (k % 20 == 0) c.fix(1, 72.0);
        }
        CHECK(seeded && (c.nav.wheel_scale_applied() == 1.01 || c.nav.wheel_scale_applied() == 1.02));
    }
    CHECK(ticks_seen > 0 && sequence_rejects == 0);
    RESULT("no_sequence_reject (%lu worker turns, %lu E_SEQUENCE)\n", ticks_seen, sequence_rejects);
}
}  // namespace

int main(int argc, char** argv) {
    A::Options o = A::Options();
    o.sink = sink_fn; o.clock = clock_fn; o.provenance = provenance_fn; o.max_snapshot_age_ns = 500000000ULL;
    o.allow_assist = false; o.session_reader = A::read_send_session; o.send_storage = storage_fn;
    o.allow_beta = true; o.beta_event = event_fn; o.sessions_declined = true;
    o.request_reader = request_fn; o.association_reader = association_fn;
    assert(A::configure(fake_send, o) && A::set_mode(A::OBSERVE));
    // No argument: every scenario; otherwise the named ones, in the given order.
    static const struct { const char* name; void (*run)(); } all[] = {
        {"learns_in_pipeline", learns_in_pipeline}, {"nonreplacement_sends_identical", nonreplacement_sends_identical},
        {"frozen_during_outage", frozen_during_outage}, {"rmc_status_fields", rmc_status_fields},
        {"reset_keeps_k", reset_keeps_k},
        {"no_sequence_reject", no_sequence_reject}};
    for (int a = 1; a < argc || a == 1; ++a)
        for (size_t k = 0; k < sizeof all / sizeof all[0]; ++k)
            if (argc == 1 || !strcmp(argv[a], all[k].name)) all[k].run();
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    return 0;
}
