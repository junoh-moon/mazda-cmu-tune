// Stale stock speed check (validation/STALE_SPEED_2026-11-25.md, owner
// approved 2026-11-25), end to end through the product code: the real
// Pipeline (MODEL + BETA), the real BetaController and the real adapter
// POSITION/SEND path with an authored OEM send. Synthetic receipt-time wheel
// streams at 10 Hz and 1 Hz fixes; the worker turn runs every 50 ms in the
// runtime order (observations, motion, drain, BETA tick). Not vehicle evidence.
//   * band: a stock speed inside [lo - margin, hi + margin] of the wheel mean
//     over [t - 2.25 s, t - 0.25 s] is never touched; outside it only the
//     speed bytes take the wheel speed, released per fix;
//   * freshness: a wheel stream gap (sensor silence) and missing band
//     coverage publish no candidate; slip (|rear - front| > 3 km/h) neither;
//   * switched off with BETA (disable, fault), in a G3 bearing window and
//     with set_stale_speed(false);
//   * the first mode-0 send of a loss carries the wheel speed (choice 8) and
//     the loss row records it.
#include "runtime/beta_controller.h"
#include "adapter/session_hooks.h"
#include "navigation/pipeline.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

namespace A = mx5::adapter;
namespace N = mx5::navigation;
namespace R = mx5::runtime;

namespace {
const uint64_t MS = 1000000ULL, S = 1000000000ULL;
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
int32_t next_result;
// One utc for every scenario: the adapter's class state is process-wide.
uint64_t utc = 1700000000;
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
    return next_result;
}
void put32(uint8_t* p, uint32_t v) { for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
void put64(uint8_t* p, uint64_t v) { put32(p, uint32_t(v)); put32(p + 4, uint32_t(v >> 32)); }
void putd(uint8_t* p, double v) { uint64_t b; memcpy(&b, &v, 8); put64(p, b); }
uint32_t get32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }

// One scenario: the product objects and the synthetic car.
struct Car {
    N::Pipeline nav;
    R::BetaController beta;
    Journal j;
    uint64_t seq, last_motion, next_tick;
    double front_kmh, rear_kmh;   // wheel speeds (front pair, rear pair)
    bool wheels_on;
    explicit Car(bool stale_on = true) : beta(shared), seq(0), last_motion(0),
                                         next_tick(0), front_kmh(0), rear_kmh(0), wheels_on(true) {
        const mx5_dr_context x = {1, 1, 1};
        assert(nav.init_model(N::research_model_profile(), mx5_dr_default_config(), x, true, true, true));
        assert(nav.enable_beta(R::beta_profile_tunnel()));
        assert(beta.set_stale_speed(stale_on));
        g_now = S;
        assert(beta.enable(j, g_now, 0) && A::mode() == A::BETA);
        next_tick = g_now;
    }
    ~Car() { beta.disable(j, g_now, "test_end"); }
    void wheel(uint64_t t) {
        const N::ModelProfile p = N::research_model_profile();
        N::RawEvent e = N::RawEvent();
        e.kind = N::WHEELS; e.epoch = 1; e.receive_seq = ++seq; e.received_ns = t;
        const double f = (front_kmh - p.wheel_zero_kmh) / p.wheel_kmh_per_count;
        const double r = (rear_kmh - p.wheel_zero_kmh) / p.wheel_kmh_per_count;
        e.raw[0] = e.raw[1] = uint16_t(lround(f)); e.raw[2] = e.raw[3] = uint16_t(lround(r));
        assert(nav.enqueue_raw(e) == N::PIPELINE_OK);
        last_motion = t;
    }
    // Yaw windows (5 samples at the zero rate) between the wheel events: the
    // MODEL drains a stream only as far as every sensor covers it.
    void yaw(uint64_t t) {
        N::RawEvent e = N::RawEvent();
        e.kind = N::YAW; e.epoch = 1; e.receive_seq = ++seq; e.received_ns = t; e.count = 5;
        e.raw[0] = uint16_t(lround(N::research_model_profile().yaw_zero * 5));
        const N::PipelineResult r = nav.enqueue_raw(e);   // the first window only opens (WAITING)
        if (r != N::PIPELINE_OK && r != N::PIPELINE_WAITING) {
            fprintf(stderr, "yaw %s\n", N::pipeline_result_name(r)); assert(false);
        }
    }
    void turn(uint64_t now) {
        g_now = now;
        for (size_t i = 0; i < pending.size(); ++i) {
            const A::Observation& o = pending[i];
            if (o.kind == A::Observation::SEND) beta.send(o);
            else { nav.enqueue_position(o); beta.position(j, o, now); }
        }
        pending.clear();
        if (now > nav.reorder_ns()) nav.drain(now - nav.reorder_ns());
        const char* fault = A::faulted() ? "adapter_fault" : A::mode() != A::BETA ? "adapter_mode_changed" : 0;
        beta.tick(j, now, nav, true, last_motion, 1, fault);
    }
    // Advance to `until`: wheels every 100 ms, worker turns every 50 ms.
    void run(uint64_t until) {
        while (next_tick + 50 * MS <= until) {
            next_tick += 50 * MS;
            if (wheels_on && (next_tick / (50 * MS)) % 2 == 0) wheel(next_tick);
            if ((next_tick / (50 * MS)) % 2 == 1) yaw(next_tick);
            turn(next_tick);
        }
        g_now = until;
    }
    // One OEM POSITION with its LOCATION. Returns the choice of the send.
    int fix(int mode, double stock_kmh, uint8_t out[48] = 0) {
        uint8_t position[72]; memset(position, 0, sizeof position);
        if (mode) ++utc;
        const double lat = 37.5, lon = 127.0;
        put32(position, uint32_t(mode)); put64(position + 8, utc);
        putd(position + 16, lat); putd(position + 24, lon); putd(position + 40, 90.0);
        putd(position + 48, stock_kmh); putd(position + 56, mode ? 1.0 : 99.0); putd(position + 64, mode ? 1.0 : 99.0);
        uint8_t original[48];
        for (unsigned i = 0; i < 48; ++i) original[i] = uint8_t(0x40 + i);
        put64(original, utc * 1000);
        put32(original + 8, uint32_t(int32_t(lround(lat * 1e7)))); put32(original + 12, uint32_t(int32_t(lround(lon * 1e7))));
        original[16] = mode ? 1 : 0; put32(original + 20, 3000);
        original[32] = 1; put32(original + 36, uint32_t(lround(stock_kmh / 3.6 * 1000)));
        original[40] = 1; put32(original + 44, 90000000);
        uint8_t payload[48]; memcpy(payload, original, 48);
        A::VehicleData data = {1, payload, 48};
        const size_t before = pending.size();
        A::position_enter(&manager_object, position);
        assert(A::send_vehicle_data(&storage_object, &data) == next_result);
        A::position_leave();
        assert(!memcmp(payload, original, 48));                 // OEM memory untouched
        int choice = -1;
        for (size_t i = before; i < pending.size(); ++i)
            if (pending[i].kind == A::Observation::SEND) choice = int(pending[i].choice);
        // Whatever was decided: only hasSpeed (32) and speed (36..39) may differ
        // unless the dead reckoning replaced the call.
        if (choice != A::BETA_REPLACEMENT)
            for (unsigned i = 0; i < 48; ++i)
                if (i != 32 && !(i >= 36 && i < 40)) assert(sent[i] == original[i]);
        if (out) memcpy(out, sent, 48);
        return choice;
    }
    double sent_kmh() const { return int32_t(get32(sent + 36)) * 0.0036; }
    bool has(const char* part) const {
        for (size_t i = 0; i < j.lines.size(); ++i) if (j.lines[i].find(part) != std::string::npos) return true;
        return false;
    }
    std::string last(const char* part) const {
        for (size_t i = j.lines.size(); i-- > 0;) if (j.lines[i].find(part) != std::string::npos) return j.lines[i];
        return std::string();
    }
};

// Steady driving, then the drive decelerates while the stock holds its old
// speed (the receiver's stale velocity), then it agrees again.
void band_and_release() {
    Car c;
    c.front_kmh = c.rear_kmh = 50;
    uint64_t t = S;
    for (unsigned k = 0; k < 6; ++k) { t += S; c.run(t); assert(c.fix(1, 50.0) == A::ORIGINAL); }
    // The summary counts: no change yet, candidates published.
    c.run(t + 1100 * MS); t += 1100 * MS;
    const std::string sum = c.last("\"kind\":\"beta_summary\"");
    // Nothing replaced yet: no counters in the summary.
    assert(sum.find("speed_check") == std::string::npos);
    // A stock speed that agrees with the wheels within the margin is never touched.
    t += S; c.run(t); assert(c.fix(1, 50.0 + 4.4) == A::ORIGINAL);   // 3 + 1.5 = 4.5 km/h margin
    t += S; c.run(t); assert(c.fix(1, 50.0 - 4.4) == A::ORIGINAL);
    // Outside the margin: only the speed takes the wheel speed.
    t += S; c.run(t); assert(c.fix(1, 50.0 + 4.7) == A::BETA_STALE_SPEED); assert(fabs(c.sent_kmh() - 50.0) < 0.05);
    // Decelerate 50 -> 20 km/h in 3 s; the stock holds 50.
    for (unsigned k = 0; k < 30; ++k) { c.front_kmh = c.rear_kmh = 50 - k; c.run(t + (k + 1) * 100 * MS); }
    t += 3 * S;
    c.front_kmh = c.rear_kmh = 20; t += S; c.run(t);
    assert(c.fix(1, 50.0) == A::BETA_STALE_SPEED); assert(fabs(c.sent_kmh() - 20.0) < 0.05);
    // Release per fix: the next agreeing fix is the stock's again.
    t += S; c.run(t); assert(c.fix(1, 21.0) == A::ORIGINAL);
    t += S; c.run(t); assert(c.fix(1, 20.0) == A::ORIGINAL);
    // The send row values: the observation carries the band and the wheel speed.
    t += S; c.run(t); assert(c.fix(1, 5.0) == A::BETA_STALE_SPEED);
    c.run(t + 1100 * MS);
    assert(c.has("\"speed_check\":[3,0,0,0,0]") && !c.j.failed);
    printf("PASS band_and_release\n");
}

// The receiver's lag: a stock speed inside what the wheels did 0.25-2.25 s
// ago is not stale (the band is that window, not the wheel speed now).
void lag_window() {
    Car c;
    c.front_kmh = c.rear_kmh = 60;
    uint64_t t = S;
    for (unsigned k = 0; k < 4; ++k) { t += S; c.run(t); c.fix(1, 60.0); }
    // Brake 60 -> 40 km/h within 1 s; a fix right after reports 55 (lagging).
    for (unsigned k = 0; k < 10; ++k) { c.front_kmh = c.rear_kmh = 60 - 2 * (k + 1); c.run(t + (k + 1) * 100 * MS); }
    t += S; c.run(t);
    assert(c.fix(1, 55.0) == A::ORIGINAL);   // inside the lag band 40..60
    // The wheels now 40 for 2.5 s: the band is 40..40 and 55 is stale.
    t += 2500 * MS; c.run(t);
    assert(c.fix(1, 55.0) == A::BETA_STALE_SPEED && fabs(c.sent_kmh() - 40.0) < 0.05);
    printf("PASS lag_window\n");
}

// Freshness and slip: no candidate, so the stock leaves.
void freshness_and_slip() {
    Car c;
    c.front_kmh = c.rear_kmh = 30;
    uint64_t t = S;
    for (unsigned k = 0; k < 4; ++k) { t += S; c.run(t); c.fix(1, 30.0); }
    t += S; c.run(t); assert(c.fix(1, 5.0) == A::BETA_STALE_SPEED);
    // Rear 14 km/h faster than front (the 2026-10-11 slip): no candidate.
    c.rear_kmh = 44; t += S; c.run(t);
    assert(c.fix(1, 5.0) == A::ORIGINAL);
    // 2.9 km/h apart is not slip.
    c.rear_kmh = 32.9; t += 2500 * MS; c.run(t);
    assert(c.fix(1, 5.0) == A::BETA_STALE_SPEED);
    // The slip leaves the window only after 2.25 s.
    c.rear_kmh = 34; t += 300 * MS; c.run(t); c.rear_kmh = 30;
    t += 1500 * MS; c.run(t); assert(c.fix(1, 5.0) == A::ORIGINAL);
    t += 1000 * MS; c.run(t); assert(c.fix(1, 5.0) == A::BETA_STALE_SPEED);
    // Wheel stream silent for 400 ms: sensor silence, the slot is cleared at once.
    c.wheels_on = false; t += 400 * MS; c.run(t);
    assert(c.fix(1, 5.0) == A::ORIGINAL);
    // Back after 300 ms: the hole between two events is 0.5 s, within the
    // band's gap limit, so the check resumes at once.
    c.wheels_on = true; t += 300 * MS; c.run(t);
    assert(c.fix(1, 5.0) == A::BETA_STALE_SPEED);
    // A longer hole (1 s) inside the window: no band until it has left it.
    c.wheels_on = false; t += 1000 * MS; c.run(t); c.wheels_on = true;
    t += 300 * MS; c.run(t); assert(c.fix(1, 5.0) == A::ORIGINAL);
    t += 2500 * MS; c.run(t); assert(c.fix(1, 5.0) == A::BETA_STALE_SPEED);
    assert(!c.j.failed);
    printf("PASS freshness_and_slip\n");
}

// Switched off: G3 bearing window, BETA disabled, the replay/test switch.
void switched_off() {
    {
        Car c;
        c.front_kmh = c.rear_kmh = 30;
        uint64_t t = S;
        for (unsigned k = 0; k < 4; ++k) { t += S; c.run(t); c.fix(1, 30.0); }
        A::set_bearing_overlay(true);
        t += S; c.run(t); assert(c.fix(1, 5.0) == A::ORIGINAL);   // the G3 window owns the slot
        A::set_bearing_overlay(false);
        t += S; c.run(t); assert(c.fix(1, 5.0) == A::BETA_STALE_SPEED);
        c.beta.disable(c.j, t, "capture_stop");
        t += S; c.run(t); assert(c.fix(1, 5.0) == A::ORIGINAL && A::mode() == A::OBSERVE);
    }
    {
        Car c(false);
        c.front_kmh = c.rear_kmh = 30;
        uint64_t t = S;
        for (unsigned k = 0; k < 6; ++k) { t += S; c.run(t); assert(c.fix(1, 5.0) == A::ORIGINAL); }
        // ... and no first mode-0 speed either.
        t += S; c.run(t); assert(c.fix(0, 5.0) == A::ORIGINAL);
        // Off is the behaviour before the check, journal included (G11 replay
        // identity with --stale-speed off, 2026-11-25: 19 private boots had a
        // beta_loss row and a speed_check field [0,0,0,0,N] in the summaries).
        c.run(t + 6 * S); t += 6 * S;
        assert(!c.has("\"kind\":\"beta_loss\"") && !c.has("\"speed_check\""));
    }
    printf("PASS switched_off\n");
}

// A failed overlaid send holds BETA like the other overlays; an ORIGINAL 0
// clears it and the check resumes.
void hold() {
    Car c;
    c.front_kmh = c.rear_kmh = 30;
    uint64_t t = S;
    for (unsigned k = 0; k < 4; ++k) { t += S; c.run(t); c.fix(1, 30.0); }
    next_result = -3; t += S; c.run(t); assert(c.fix(1, 5.0) == A::BETA_STALE_SPEED);
    next_result = 0; assert(A::beta_held());
    t += S; c.run(t); assert(c.fix(1, 5.0) == A::ORIGINAL && !A::beta_held());
    t += S; c.run(t); assert(c.fix(1, 5.0) == A::BETA_STALE_SPEED);
    c.run(t + 1100 * MS);
    assert(c.has("\"speed_check\":[2,1,"));
    printf("PASS hold\n");
}

// The first mode-0 send of a loss: the wheel speed, the loss row, and the
// later sends (the worker publishes for LOST only after it saw that call).
void loss_first() {
    Car c;
    c.front_kmh = c.rear_kmh = 40;
    uint64_t t = S;
    for (unsigned k = 0; k < 8; ++k) { t += S; c.run(t); c.fix(1, 40.0); }
    // The receiver froze 52 km/h; the car brakes to 40 (already there).
    t += S; c.run(t);
    uint8_t out[48];
    assert(c.fix(0, 52.0, out) == A::BETA_LOSS_SPEED && fabs(c.sent_kmh() - 40.0) < 0.05);
    assert(out[32] == 1 && out[16] == 0);
    c.run(t + 200 * MS);
    t += S; c.run(t); const int second = c.fix(0, 52.0);
    assert(second != A::BETA_LOSS_SPEED);                      // once per loss
    c.run(t + 6 * S); t += 6 * S;
    const std::string row = c.last("\"kind\":\"beta_loss\"");
    assert(!row.empty() && row.find("\"first\":[8,0]") != std::string::npos);
    assert(row.find("\"stock_kmh\":40") != std::string::npos && row.find("\"wheel_kmh\":40") != std::string::npos);
    // The GPS returns; a later loss after a sensor gap (no candidate) leaves the
    // first send as stock and says so.
    t += S; c.run(t); c.fix(1, 40.0);
    t += S; c.run(t); c.fix(1, 40.0);
    c.wheels_on = false; t += S; c.run(t);
    assert(c.fix(0, 40.0) == A::ORIGINAL);
    c.wheels_on = true; c.run(t + 6 * S); t += 6 * S;
    assert(c.last("\"kind\":\"beta_loss\"").find("\"first\":[0,") != std::string::npos);
    assert(c.last("\"kind\":\"beta_summary\"").find("\"speed_check\":[0,0,1,0,1]") != std::string::npos);
    assert(!c.j.failed);
    printf("PASS loss_first\n");
}
}  // namespace

int main(int argc, char** argv) {
    A::Options o = A::Options();
    o.sink = sink_fn; o.clock = clock_fn; o.provenance = provenance_fn; o.max_snapshot_age_ns = 500000000ULL;
    o.allow_assist = false; o.session_reader = A::read_send_session; o.send_storage = storage_fn;
    o.allow_beta = true; o.beta_event = event_fn; o.sessions_declined = true;
    assert(A::configure(fake_send, o) && A::set_mode(A::OBSERVE));
    const std::string only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "band") band_and_release();
    if (only.empty() || only == "lag") lag_window();
    if (only.empty() || only == "fresh") freshness_and_slip();
    if (only.empty() || only == "off") switched_off();
    if (only.empty() || only == "hold") hold();
    if (only.empty() || only == "loss") loss_first();
    return 0;
}
