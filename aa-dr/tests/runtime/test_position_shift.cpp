// GPS lag shift (validation/GPS_LAG_SHIFT_2026-12-11.md, owner approved
// 2026-12-11), end to end through the product code: the real Pipeline (MODEL
// + BETA), the real BetaController and the real adapter POSITION/SEND path
// with an authored OEM send. A synthetic car with a known true path: wheel
// events at 10 Hz, yaw windows at 10 Hz, worker turns every 50 ms; every fix
// reports where the car was when the receiver measured it (its age before the
// POSITION hook). Not vehicle evidence.
//   * shift: the coordinates that leave are where the car is at the send
//     (straight and in a turn; with the LDS latitude write time, without it,
//     and with a wait outside 0..2 s); no other byte changes; choice 9;
//   * ramp: nothing at 5 km/h and below, half at 7.5, all from 10 km/h;
//   * hold: a failed moved send holds BETA like the other changed sends, an
//     ORIGINAL 0 clears it; the same fix sent again is never moved back; a fix
//     without a course takes the shift of the send before it;
//   * stale: without a fresh motion table the fix's own GPS speed times its
//     age stands in, and after 3.5 s the last shift is kept;
//   * loss: the frozen fix of the first mode-0 sends keeps moving with the
//     car; a full replacement is advanced by its own age;
//   * anchor: the BETA anchor starts at the moved fix;
//   * gap: a short wheel gap just before a loss: the anchor takes the move
//     its fix was sent with, so the first replaced position does not step back;
//   * session, withdrawn: another session storage, or a loss the worker has
//     withdrawn from, stops the shift at once (nothing remembered crosses);
//   * course: an empty course (the number 0 with the LDS lineage saying
//     empty, or without lineage) moves nothing north; a present 0 is north;
//   * bearing: with the garage bearing overlay (choice 6) the coordinates
//     move along the bearing that is sent;
//   * repeat: a fix polled again with its LDS write time takes that time;
//   * cap: a fix older than 3.5 s keeps its last shift;
//   * off: with the switch off every send is the stock's, byte for byte, and
//     the journal says nothing about the shift.
#include "runtime/beta_controller.h"
#include "adapter/session_hooks.h"
#include "navigation/pipeline.h"
#include "runtime/lds_association_protocol.h"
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

namespace {
const uint64_t MS = 1000000ULL, S = 1000000000ULL;
const double PI = 3.14159265358979323846, LAT0 = 37.5, LON0 = 127.0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
int failures, reported;
// One line per scenario: PASS only when none of its checks failed.
#define RESULT(...) do { printf(failures == reported ? "PASS " : "FAIL "); printf(__VA_ARGS__); reported = failures; } while (0)
struct Journal {
    std::vector<std::string> lines; bool failed;
    Journal() : failed(false) {}
    void line(const char* s) { lines.push_back(s); }
    void fail() { failed = true; }
};
uint64_t g_now;
std::vector<A::Observation> pending;
R::BetaShared shared;
int manager_object, storage_object, storage_other;
void* storage = &storage_object;   // the session storage of the next sends
uint8_t sent[48];
int32_t next_result;
uint64_t utc = 1700000000;
// The LDS latitude write time of the next POSITION (0: no association).
uint64_t write_ns;
// What the next POSITIONs say about the course: the number (NO_NUMBER: the
// car's true course) and, with an association, the lineage's presence flag.
const double NO_NUMBER = -2.0;
double course_number = NO_NUMBER;
mx5::sensors::nmea_course_token::Presence course_presence = mx5::sensors::nmea_course_token::UNKNOWN;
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
// The association the way runtime.cpp hands it over: a request trace and a
// record that the adapter itself checks against it.
R::request_trace::Result request_fn(const void*, R::request_trace::Trace* out, void*) {
    *out = R::request_trace::Trace();
    if (!write_ns) return R::request_trace::NOT_FOUND;
    out->request.id = 7; out->request.epoch = 1; out->worker.id = 9; out->worker.epoch = 1;
    return R::request_trace::OK;
}
bool association_fn(const A::PositionContext& c, L::Owned* out, void*) {
    if (!write_ns) return false;
    L::Owned a = L::Owned();
    a.result = L::MATCHED_LOCKED_FOR_SEND; a.stage = L::LOCKED_FOR_SEND;
    a.call_sequence = c.call_sequence; a.prediction_generation = c.prediction_generation;
    a.view_revision = 1; a.layout_version = L::protocol::VERSION; a.source_instance = 1; a.record_sequence = 1;
    a.locked_observed_ns = g_now; a.request_id = 7; a.request_epoch = 1; a.worker_id = 9; a.worker_epoch = 1;
    a.fields[mx5::sensors::lds_lineage::LATITUDE].write_sequence = 1;
    a.fields[mx5::sensors::lds_lineage::LATITUDE].observed_ns = write_ns;
    a.heading_presence = course_presence;
    if (course_presence != mx5::sensors::nmea_course_token::UNKNOWN)
        a.fields[mx5::sensors::lds_lineage::HEADING].write_sequence = 1;
    *out = a;
    return true;
}
void put32(uint8_t* p, uint32_t v) { for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
void put64(uint8_t* p, uint64_t v) { put32(p, uint32_t(v)); put32(p + 4, uint32_t(v >> 32)); }
void putd(uint8_t* p, double v) { uint64_t b; memcpy(&b, &v, 8); put64(p, b); }
uint32_t get32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }

struct Truth { uint64_t t; double north, east, heading; };   // m from LAT0/LON0, rad
struct Sent { int choice, reason, source, why; uint32_t age_ms; bool ran; double north, east; uint8_t bytes[48], original[48]; };

double north_of(const uint8_t* b) { return (int32_t(get32(b + 8)) / 1e7 - LAT0) * 111320.0; }
double east_of(const uint8_t* b) {
    return (int32_t(get32(b + 12)) / 1e7 - LON0) * 111320.0 * cos(LAT0 * PI / 180);
}

// One scenario: the product objects and the synthetic car.
struct Car {
    N::Pipeline nav;
    R::BetaController beta;
    Journal j;
    uint64_t seq, last_motion, next_tick;
    double kmh, yaw_dps;          // wheel speed (all four) and heading rate, clockwise positive
    bool wheels_on;
    bool notes;                   // the worker is told what each send did (Pipeline::note_send)
    std::vector<Truth> path;      // the true path at every 50 ms tick
    Truth now;
    Car(bool hook_on, bool worker_on) : beta(shared), seq(0), last_motion(0), next_tick(0), kmh(0), yaw_dps(0),
                                        wheels_on(true), notes(true) {
        const mx5_dr_context x = {1, 1, 1};
        assert(nav.init_model(N::research_model_profile(), mx5_dr_default_config(), x, true, true, true));
        assert(nav.enable_beta(R::beta_profile_tunnel()));
        nav.set_position_shift(worker_on);
        assert(beta.set_position_shift(hook_on));
        A::set_position_shift(hook_on);
        g_now = S; write_ns = 0; next_result = 0;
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
        const double c = (kmh - p.wheel_zero_kmh) / p.wheel_kmh_per_count;
        e.raw[0] = e.raw[1] = e.raw[2] = e.raw[3] = uint16_t(lround(c));
        assert(nav.enqueue_raw(e) == N::PIPELINE_OK);
        last_motion = t;
    }
    void yaw(uint64_t t) {
        const N::ModelProfile p = N::research_model_profile();
        N::RawEvent e = N::RawEvent();
        e.kind = N::YAW; e.epoch = 1; e.receive_seq = ++seq; e.received_ns = t; e.count = 5;
        e.raw[0] = uint16_t(lround((p.yaw_zero + yaw_dps * PI / 180 / p.yaw_rad_per_count) * 5));
        const N::PipelineResult r = nav.enqueue_raw(e);
        if (r != N::PIPELINE_OK && r != N::PIPELINE_WAITING) {
            fprintf(stderr, "yaw %s\n", N::pipeline_result_name(r)); assert(false);
        }
    }
    void turn(uint64_t t) {
        g_now = t;
        for (size_t i = 0; i < pending.size(); ++i) {
            const A::Observation& o = pending[i];
            if (o.kind == A::Observation::SEND) { beta.send(o); if (notes) nav.note_send(o); }
            else { nav.enqueue_position(o); beta.position(j, o, t); }
        }
        pending.clear();
        if (t > nav.reorder_ns()) nav.drain(t - nav.reorder_ns());
        const char* fault = A::faulted() ? "adapter_fault" : A::mode() != A::BETA ? "adapter_mode_changed" : 0;
        beta.tick(j, t, nav, true, last_motion, 1, fault);
    }
    // Advance to `until`: the true path, wheels and yaw every 100 ms, worker turns every 50 ms.
    void run(uint64_t until) {
        while (next_tick + 50 * MS <= until) {
            next_tick += 50 * MS;
            const double dt = 0.05, v = kmh / 3.6, mid = now.heading + yaw_dps * PI / 180 * dt / 2;
            now.north += v * cos(mid) * dt; now.east += v * sin(mid) * dt;
            now.heading += yaw_dps * PI / 180 * dt; now.t = next_tick;
            path.push_back(now);
            if (wheels_on && (next_tick / (50 * MS)) % 2 == 0) wheel(next_tick);
            if ((next_tick / (50 * MS)) % 2 == 1) yaw(next_tick);
            turn(next_tick);
        }
        g_now = until;
    }
    Truth at(uint64_t t) const {
        for (size_t i = path.size(); i-- > 0;) if (path[i].t <= t) return path[i];
        return path[0];
    }
    // One OEM POSITION with its LOCATION at the present time: the receiver
    // measured the car age_ms ago (the fix reports that place, course and the
    // given GPS speed); wait_ms >= 0: the LDS wrote the latitude that long ago.
    Sent fix(int mode, unsigned age_ms, int wait_ms, double gps_kmh, bool course = true, const Truth* frozen = 0) {
        const uint64_t t = g_now;
        const Truth m = frozen ? *frozen : at(t - age_ms * MS);
        if (mode) ++utc;
        const double lat = LAT0 + m.north / 111320.0, lon = LON0 + m.east / (111320.0 * cos(LAT0 * PI / 180));
        const double course_deg = course_number != NO_NUMBER ? course_number : fmod(m.heading * 180 / PI + 720, 360);
        uint8_t position[72]; memset(position, 0, sizeof position);
        put32(position, uint32_t(mode)); put64(position + 8, utc);
        putd(position + 16, lat); putd(position + 24, lon); putd(position + 40, course ? course_deg : -1.0);
        putd(position + 48, gps_kmh); putd(position + 56, mode ? 1.0 : 99.0); putd(position + 64, mode ? 1.0 : 99.0);
        Sent r = Sent();
        for (unsigned i = 0; i < 48; ++i) r.original[i] = uint8_t(0x40 + i);
        put64(r.original, utc * 1000);
        put32(r.original + 8, uint32_t(int32_t(lround(lat * 1e7)))); put32(r.original + 12, uint32_t(int32_t(lround(lon * 1e7))));
        r.original[16] = mode ? 1 : 0; put32(r.original + 20, 3000);
        r.original[32] = 1; put32(r.original + 36, uint32_t(lround(gps_kmh / 3.6 * 1000)));
        r.original[40] = 1; put32(r.original + 44, uint32_t(lround(course_deg * 1e6)));
        uint8_t payload[48]; memcpy(payload, r.original, 48);
        A::VehicleData data = {1, payload, 48};
        const size_t before = pending.size();
        write_ns = wait_ms >= 0 ? t - uint64_t(wait_ms) * MS : 0;
        A::position_enter(&manager_object, position);
        assert(A::send_vehicle_data(storage, &data) == next_result);
        A::position_leave();
        write_ns = 0;
        assert(!memcmp(payload, r.original, 48));               // OEM memory untouched
        r.choice = -1;
        for (size_t i = before; i < pending.size(); ++i)
            if (pending[i].kind == A::Observation::SEND) {
                r.choice = int(pending[i].choice); r.reason = int(pending[i].reason); r.source = pending[i].shift_source; r.why = pending[i].shift_why;
                r.age_ms = pending[i].shift_age_ms; r.ran = pending[i].shift_ran;
                assert(!memcmp(pending[i].outgoing, sent, 48) && !memcmp(pending[i].original, r.original, 48));
            }
        memcpy(r.bytes, sent, 48);
        r.north = north_of(sent); r.east = east_of(sent);
        return r;
    }
    // How far the sent coordinates are from where the car is now (m).
    double error(const Sent& s) const { return hypot(s.north - now.north, s.east - now.east); }
    double moved(const Sent& s) const { return hypot(s.north - north_of(s.original), s.east - east_of(s.original)); }
    bool has(const char* part) const {
        for (size_t i = 0; i < j.lines.size(); ++i) if (j.lines[i].find(part) != std::string::npos) return true;
        return false;
    }
};
void show(const Car& c, const Sent& s, const char* what) {
    fprintf(stderr, "  %s: choice %d reason %d ran %d source %d why %d age %u ms moved %g m error %.2f m\n", what, s.choice,
            s.reason, int(s.ran), s.source, s.why, s.age_ms, c.moved(s), c.error(s));
}
// Only the coordinates (8..15) may differ from the stock bytes.
bool only_coordinates(const Sent& s) {
    for (unsigned i = 0; i < 48; ++i) if ((i < 8 || i > 15) && s.bytes[i] != s.original[i]) return false;
    return true;
}
// Drive `seconds` with a fix every second (age 1.25 s, no association).
uint64_t settle(Car& c, uint64_t t, unsigned seconds, double kmh) {
    c.kmh = kmh;
    for (unsigned k = 0; k < seconds; ++k) { t += S; c.run(t); c.fix(1, 1250, -1, kmh); }
    return t;
}

void shift_math() {
    Car c(true, true);
    uint64_t t = settle(c, S, 6, 72.0);
    // With the latitude write time: receiver 0.60 s + 0.40 s in the cache.
    t += S; c.run(t);
    Sent s = c.fix(1, 1000, 400, 72.0);
    CHECK(s.choice == A::BETA_POSITION_SHIFT && s.ran && s.source == A::SHIFT_TABLE && s.why == A::SHIFT_OK);
    CHECK(s.age_ms == 1000 && only_coordinates(s));
    CHECK(fabs(c.moved(s) - 20.0) < 0.3 && c.error(s) < 0.3);
    // Without it: the mean lag 1.25 s.
    t += S; c.run(t); s = c.fix(1, 1250, -1, 72.0);
    CHECK(s.choice == A::BETA_POSITION_SHIFT && s.age_ms == 1250 && fabs(c.moved(s) - 25.0) < 0.3 && c.error(s) < 0.3);
    // A wait outside 0..2 s is not believed: the mean lag again.
    t += S; c.run(t); s = c.fix(1, 1250, 2500, 72.0);
    CHECK(s.age_ms == 1250 && fabs(c.moved(s) - 25.0) < 0.3);
    // A long wait inside the limit: 0.60 + 1.10 s.
    t += S; c.run(t); s = c.fix(1, 1700, 1100, 72.0);
    CHECK(s.age_ms == 1700 && fabs(c.moved(s) - 34.0) < 0.3 && c.error(s) < 0.3);
    // In a turn (8 deg/s to the right at 54 km/h) the shift follows the arc.
    c.kmh = 54.0; c.yaw_dps = 8.0;
    for (unsigned k = 0; k < 6; ++k) {
        t += S; c.run(t); s = c.fix(1, 1000, 400, 54.0);
        if (k >= 3) {
            CHECK(s.choice == A::BETA_POSITION_SHIFT && s.source == A::SHIFT_TABLE && only_coordinates(s));
            CHECK(fabs(c.moved(s) - 15.0) < 0.4 && c.error(s) < 0.3);
            // The table reads the yaw history in one pass: its turn per slot
            // is motion_turn's, to the bit.
            float along[A::MOTION_SLOTS + 1], cross[A::MOTION_SLOTS + 1], turn[A::MOTION_SLOTS + 1];
            const int slots = c.nav.motion_table(t, along, cross, turn, A::MOTION_SLOTS);
            CHECK(slots == A::MOTION_SLOTS);
            for (int q = 1; q <= slots; ++q)
                CHECK(turn[q] == float(c.nav.motion_turn(t - q * A::MOTION_STEP_NS, t)) && turn[q] > 0.02f * q);
        }
    }
    // Braking 54 -> 18 km/h within 2 s: the way actually driven, not speed times age.
    c.yaw_dps = 0;
    for (unsigned k = 0; k < 20; ++k) { c.kmh = 54.0 - 1.8 * (k + 1); c.run(t + (k + 1) * 100 * MS); }
    t += 2 * S; c.run(t); s = c.fix(1, 1000, 400, 36.0);
    CHECK(s.source == A::SHIFT_TABLE && c.error(s) < 0.8 && c.moved(s) < 8.0);
    c.run(t + 1100 * MS);
    CHECK(c.has("\"position_shift\":[") && !c.j.failed);
    RESULT("shift_math\n");
}

void ramp() {
    Car c(true, true);
    uint64_t t = settle(c, S, 5, 4.0);
    // 4 km/h: the stock bytes, an ORIGINAL send.
    t += S; c.run(t); Sent s = c.fix(1, 1250, -1, 4.0);
    CHECK(s.choice == A::ORIGINAL && s.ran && !memcmp(s.bytes, s.original, 48));
    t += S; c.run(t); s = c.fix(1, 1250, -1, 5.0);
    CHECK(s.choice == A::ORIGINAL && !memcmp(s.bytes, s.original, 48));
    // 7.5 km/h: half of the way; 10 km/h and above: all of it.
    t = settle(c, t, 4, 7.5);
    t += S; c.run(t); s = c.fix(1, 1250, -1, 7.5);
    CHECK(s.choice == A::BETA_POSITION_SHIFT && fabs(c.moved(s) - 0.5 * 7.5 / 3.6 * 1.25) < 0.15);
    t = settle(c, t, 4, 10.0);
    t += S; c.run(t); s = c.fix(1, 1250, -1, 10.0);
    CHECK(s.choice == A::BETA_POSITION_SHIFT && fabs(c.moved(s) - 10.0 / 3.6 * 1.25) < 0.15);
    // Standing: untouched again.
    t = settle(c, t, 4, 0.0);
    t += S; c.run(t); s = c.fix(1, 1250, -1, 0.0);
    CHECK(s.choice == A::ORIGINAL && !memcmp(s.bytes, s.original, 48));
    // A receiver that stops moving its position while the car drives on: each
    // later second reports the same place with 0 km/h. The wheels say the car
    // moves, so the move already sent is not taken back: the held place goes
    // out one lag ahead of where it was measured, like the fix before it.
    // (Its speed is the stale speed check's business.)
    t = settle(c, t, 5, 72.0);
    t += S; c.run(t); const Truth stuck = c.at(t - 1250 * MS); const Sent first = c.fix(1, 1250, -1, 72.0);
    CHECK(first.choice == A::BETA_POSITION_SHIFT);
    for (unsigned k = 0; k < 3; ++k) {
        t += S; c.run(t); s = c.fix(1, 0, -1, 0.0, true, &stuck);
        if (fabs(c.moved(s) - 25.0) >= 0.3) show(c, s, "held place");
        CHECK(s.ran && fabs(c.moved(s) - 25.0) < 0.3 && s.east > first.east - 0.05);
    }
    RESULT("ramp\n");
}

void hold() {
    Car c(true, true);
    uint64_t t = settle(c, S, 6, 72.0);
    // A failed moved send holds BETA like the other changed sends; the next
    // send is the stock's own and its 0 clears the hold.
    next_result = -3; t += S; c.run(t); Sent s = c.fix(1, 1250, -1, 72.0);
    CHECK(s.choice == A::BETA_POSITION_SHIFT);
    next_result = 0; CHECK(A::beta_held());
    t += S; c.run(t); s = c.fix(1, 1250, -1, 72.0);
    CHECK(s.choice == A::ORIGINAL && s.ran && s.why == A::SHIFT_WHY_HOLD && !memcmp(s.bytes, s.original, 48));
    CHECK(!A::beta_held());
    t += S; c.run(t); s = c.fix(1, 1250, -1, 72.0);
    CHECK(s.choice == A::BETA_POSITION_SHIFT && c.error(s) < 0.3);
    // A fix without a course while the car moves: the shift of the send before it.
    t += S; c.run(t); const Sent before = c.fix(1, 1250, -1, 72.0);
    t += S; c.run(t); s = c.fix(1, 1250, -1, 72.0, false);
    CHECK(s.choice == A::BETA_POSITION_SHIFT && s.source == A::SHIFT_HELD && s.why == A::SHIFT_WHY_NO_COURSE);
    CHECK(fabs(c.moved(s) - c.moved(before)) < 0.05 && c.error(s) < 0.5);
    // The same fix polled again half a second later (same second): it is as
    // old as its first POSITION said, so it moves on, never back.
    t += S; c.run(t); const Truth frozen = c.at(t - 1250 * MS); const Sent first = c.fix(1, 1250, -1, 72.0);
    t += 500 * MS; c.run(t); --utc; s = c.fix(1, 0, -1, 72.0, true, &frozen);
    CHECK(s.choice == A::BETA_POSITION_SHIFT && s.age_ms == 1750 && fabs(c.moved(s) - 35.0) < 0.3 && c.error(s) < 0.3);
    CHECK(c.moved(s) > c.moved(first));
    c.run(t + 1100 * MS);
    CHECK(!c.j.failed);
    RESULT("hold\n");
}

void stale() {
    Car c(true, true);
    uint64_t t = settle(c, S, 6, 72.0);
    // The wheel stream stops: no new motion table. Within 3 s the last table
    // still serves (the time since is covered by its wheel speed).
    c.wheels_on = false;
    t += 2 * S; c.run(t); Sent s = c.fix(1, 1250, -1, 72.0);
    CHECK(s.source == A::SHIFT_TABLE && c.error(s) < 0.5);
    // Older than 3 s: the fix's own GPS speed times its age.
    t += 2 * S; c.run(t); const Truth frozen = c.at(t - 1250 * MS); s = c.fix(1, 1250, -1, 72.0);
    CHECK(s.choice == A::BETA_POSITION_SHIFT && s.source == A::SHIFT_GPS_SPEED && s.why == A::SHIFT_WHY_NO_TABLE);
    CHECK(fabs(c.moved(s) - 25.0) < 0.05 && only_coordinates(s));
    // The same fix again 1.5 s later (2.75 s old): still its GPS speed.
    t += 1500 * MS; c.run(t); --utc; s = c.fix(1, 0, -1, 72.0, true, &frozen);
    CHECK(s.source == A::SHIFT_GPS_SPEED && s.age_ms == 2750 && fabs(c.moved(s) - 55.0) < 0.05);
    const Sent last = s;
    // And again 1 s later (3.75 s old, past 3.5 s): the last shift is kept.
    t += S; c.run(t); --utc; s = c.fix(1, 0, -1, 72.0, true, &frozen);
    CHECK(s.choice == A::BETA_POSITION_SHIFT && s.source == A::SHIFT_HELD);
    CHECK(!memcmp(s.bytes + 8, last.bytes + 8, 8));
    // The wheels return: the table serves the next fixes again.
    c.wheels_on = true;
    for (unsigned k = 0; k < 4; ++k) { t += S; c.run(t); s = c.fix(1, 1250, -1, 72.0); }
    CHECK(s.source == A::SHIFT_TABLE && c.error(s) < 0.3);
    RESULT("stale\n");
}

void loss() {
    // The hook alone (worker anchor unmoved) against the same drive with the
    // shift off: the dead reckoning is the same, so the difference is the hook's.
    double off_north = 0, off_east = 0; uint8_t off_bytes[48];
    for (int pass = 0; pass < 2; ++pass) {
        Car c(pass == 1, false);
        uint64_t t = settle(c, S, 10, 72.0);
        // The last fix, then the receiver reports the loss with that fix frozen.
        t += S; c.run(t);
        const Truth frozen = c.at(t - 1250 * MS);
        c.fix(1, 0, -1, 72.0, true, &frozen);
        t += S; c.run(t);
        Sent s = c.fix(0, 0, -1, 72.0, true, &frozen);
        if (pass == 1) {
            // The first mode-0 send: the frozen fix moved to where the car is,
            // whatever the loss speed did to the speed bytes.
            CHECK((s.choice == A::BETA_LOSS_SPEED || s.choice == A::BETA_POSITION_SHIFT) && s.source == A::SHIFT_TABLE);
            CHECK(s.age_ms == 2250 && c.error(s) < 0.5 && s.bytes[16] == 0);
        } else CHECK(s.source == A::SHIFT_NONE && !s.ran && !memcmp(s.bytes + 8, s.original + 8, 8));
        // Engaged: full replacements.
        Sent r = Sent();
        for (unsigned k = 0; k < 4; ++k) { t += S; c.run(t); r = c.fix(0, 0, -1, 72.0, true, &frozen); }
        if (r.choice != A::BETA_REPLACEMENT) show(c, r, "loss");
        CHECK(r.choice == A::BETA_REPLACEMENT);
        if (pass == 0) { off_north = r.north; off_east = r.east; memcpy(off_bytes, r.bytes, 48); continue; }
        // Advanced along its own bearing by its own speed times its age.
        CHECK(r.ran && r.source == A::SHIFT_ESTIMATE_AGE);
        for (unsigned i = 0; i < 48; ++i)
            if (i > 15 && r.bytes[i] != off_bytes[i]) {   // 0..7 is the time, 8..15 the coordinates
                fprintf(stderr, "  byte %u: %02x, off %02x\n", i, r.bytes[i], off_bytes[i]); CHECK(false);
            }
        const double d = int32_t(get32(r.bytes + 36)) / 1000.0 * r.age_ms / 1000.0;
        const double b = int32_t(get32(r.bytes + 44)) / 1e6 * PI / 180;
        CHECK(fabs((r.north - off_north) - d * cos(b)) < 0.05 && fabs((r.east - off_east) - d * sin(b)) < 0.05);
    }
    RESULT("loss\n");
}

void anchor() {
    // The BETA estimate right after a fix is where the car is, not where the
    // receiver measured it 1.25 s before: by the worker's own table for a fix
    // whose send it did not see (pass 1), else as that send went out: unmoved
    // (pass 2, the hook off) or moved (pass 3).
    double err[4];
    for (int pass = 0; pass < 4; ++pass) {
        Car c(pass == 3, pass > 0);
        c.notes = pass != 1;
        uint64_t t = settle(c, S, 12, 72.0);
        c.run(t + 300 * MS);
        const mx5_dr_snapshot& e = c.nav.beta_estimate();
        const Truth then = c.at(e.frontier_ns);
        const double north = (e.latitude_deg - LAT0) * 111320.0, east = (e.longitude_deg - LON0) * 111320.0 * cos(LAT0 * PI / 180);
        err[pass] = hypot(north - then.north, east - then.east);
    }
    CHECK(fabs(err[0] - 25.0) < 2.0);   // unmoved: one lag behind
    CHECK(err[1] < 2.0);
    CHECK(fabs(err[2] - 25.0) < 2.0);
    CHECK(err[3] < 2.0);
    RESULT("anchor (off %.2f m, on %.2f m, after an unmoved send %.2f m, after a moved send %.2f m)\n", err[0], err[1],
           err[2], err[3]);
}

void gap() {
    // The wheel stream misses 0.6 s just before a tunnel. The hook still moves
    // the last fix (its table covers the gap with the wheel speed); the worker
    // cannot add up the way across the gap itself. The estimate has to start
    // where that fix was sent, or the first replaced position steps back.
    Car c(true, true);
    uint64_t t = settle(c, S, 10, 72.0);
    c.wheels_on = false; c.run(t + 600 * MS); c.wheels_on = true;
    t += S; c.run(t);
    const Truth frozen = c.at(t - 1250 * MS);
    Sent s = c.fix(1, 0, -1, 72.0, true, &frozen);
    if (c.error(s) >= 0.5) show(c, s, "gap fix");
    CHECK(s.choice == A::BETA_POSITION_SHIFT && c.error(s) < 0.5);
    double east = s.east; unsigned replaced = 0;
    for (unsigned k = 0; k < 4; ++k) {
        t += S; c.run(t); s = c.fix(0, 0, -1, 72.0, true, &frozen);
        if (s.east < east || c.error(s) >= 3.0) show(c, s, "gap loss");
        CHECK(s.east >= east && c.error(s) < 3.0);
        east = s.east; replaced += s.choice == A::BETA_REPLACEMENT;
    }
    CHECK(replaced >= 2);
    RESULT("gap\n");
}

void session() {
    // Android Auto reconnects with another session storage while the car
    // drives on. The send that sees the new storage is the stock's, and
    // nothing remembered before it crosses over: not the last move (a fix
    // without a course), not the motion table (no new one: the wheels stopped).
    Car c(true, true);
    uint64_t t = settle(c, S, 6, 72.0);
    c.wheels_on = false;
    storage = storage == &storage_object ? static_cast<void*>(&storage_other) : static_cast<void*>(&storage_object);
    t += S; c.run(t); Sent s = c.fix(1, 1250, -1, 72.0);
    if (s.choice != A::ORIGINAL) show(c, s, "new session");
    CHECK(s.choice == A::ORIGINAL && !memcmp(s.bytes, s.original, 48));
    t += S; c.run(t); s = c.fix(1, 1250, -1, 72.0, false);
    if (s.choice != A::ORIGINAL) show(c, s, "new session, no course");
    CHECK(s.choice == A::ORIGINAL && !memcmp(s.bytes, s.original, 48));
    t += 500 * MS; c.run(t); s = c.fix(1, 1250, -1, 72.0);
    if (s.source != A::SHIFT_GPS_SPEED) show(c, s, "new session, next fix");
    CHECK(s.choice == A::BETA_POSITION_SHIFT && s.source == A::SHIFT_GPS_SPEED && fabs(c.moved(s) - 25.0) < 0.05);
    RESULT("session\n");
}

void withdrawn() {
    // A replaced send fails in the tunnel: the worker withdraws for the rest
    // of this loss. The stock's own next send clears the adapter's hold, but
    // the frozen fix is not moved again until a fix returns.
    Car c(true, true);
    uint64_t t = settle(c, S, 10, 72.0);
    t += S; c.run(t);
    const Truth frozen = c.at(t - 1250 * MS);
    c.fix(1, 0, -1, 72.0, true, &frozen);
    Sent s = Sent(); unsigned replaced = 0;
    for (unsigned k = 0; k < 5 && replaced < 2; ++k) {
        t += S; c.run(t); s = c.fix(0, 0, -1, 72.0, true, &frozen); replaced += s.choice == A::BETA_REPLACEMENT;
    }
    CHECK(replaced == 2);
    next_result = -3; t += S; c.run(t); s = c.fix(0, 0, -1, 72.0, true, &frozen); next_result = 0;
    CHECK(s.choice == A::BETA_REPLACEMENT && A::beta_held());
    t += S; c.run(t); s = c.fix(0, 0, -1, 72.0, true, &frozen);
    CHECK(s.choice == A::ORIGINAL && !A::beta_held());
    for (unsigned k = 0; k < 3; ++k) {
        t += S; c.run(t); s = c.fix(0, 0, -1, 72.0, true, &frozen);
        if (s.choice != A::ORIGINAL) show(c, s, "withdrawn");
        CHECK(c.beta.state() == R::BETA_WITHDRAWN && s.choice == A::ORIGINAL && !memcmp(s.bytes, s.original, 48));
    }
    // The fix returns: where the car is, again.
    t += S; c.run(t); s = c.fix(1, 1250, -1, 72.0);
    if (c.error(s) >= 1.0) show(c, s, "fix after the withdrawal");
    CHECK(s.choice == A::BETA_POSITION_SHIFT && c.error(s) < 1.0);
    RESULT("withdrawn\n");
}

void course() {
    namespace T = mx5::sensors::nmea_course_token;
    // An empty RMC course reaches the POSITION as the number 0, like true
    // north (validation/LDS_COURSE_PRODUCT_2026-10-02.md); the LDS lineage of
    // the fix says which. The car drives east.
    Car c(true, true);
    uint64_t t = settle(c, S, 6, 72.0);
    t += S; c.run(t); Sent s = c.fix(1, 1000, 400, 72.0);
    CHECK(s.source == A::SHIFT_TABLE && c.error(s) < 0.3);
    // Empty: no course. The move of the send before it, nothing to the north.
    course_number = 0; course_presence = T::EMPTY;
    t += S; c.run(t); s = c.fix(1, 1000, 400, 72.0);
    if (s.source != A::SHIFT_HELD) show(c, s, "empty course");
    CHECK(s.choice == A::BETA_POSITION_SHIFT && s.source == A::SHIFT_HELD && s.why == A::SHIFT_WHY_NO_COURSE);
    CHECK(fabs(s.north - north_of(s.original)) < 0.05 && c.error(s) < 0.5);
    // Without the lineage an exact 0 is no course either.
    course_presence = T::UNKNOWN;
    t += S; c.run(t); s = c.fix(1, 1000, -1, 72.0);
    if (s.source != A::SHIFT_HELD) show(c, s, "0 without lineage");
    CHECK(s.source == A::SHIFT_HELD && s.why == A::SHIFT_WHY_NO_COURSE && fabs(s.north - north_of(s.original)) < 0.05);
    course_number = NO_NUMBER;
    // The held receiver of the ramp scenario with an empty course: the move
    // of the send before it stays.
    t += S; c.run(t); const Truth stuck = c.at(t - 1000 * MS); const Sent first = c.fix(1, 1000, 400, 72.0);
    course_number = 0; course_presence = T::EMPTY;
    t += S; c.run(t); s = c.fix(1, 0, 400, 0.0, true, &stuck);
    if (s.source != A::SHIFT_HELD) show(c, s, "held place, empty course");
    CHECK(s.source == A::SHIFT_HELD && fabs(c.moved(s) - c.moved(first)) < 0.05 && fabs(s.north - north_of(s.original)) < 0.05);
    course_number = NO_NUMBER; course_presence = T::UNKNOWN;
    // True north, said to be present: moved north. Turn left to north first.
    c.yaw_dps = -30.0; t = settle(c, t, 3, 72.0);
    c.yaw_dps = 0; t = settle(c, t, 5, 72.0);
    course_number = 0; course_presence = T::PRESENT;
    t += S; c.run(t); s = c.fix(1, 1000, 400, 72.0);
    if (c.error(s) >= 0.5) show(c, s, "present north");
    CHECK(s.choice == A::BETA_POSITION_SHIFT && s.source == A::SHIFT_TABLE && s.why == A::SHIFT_OK);
    CHECK(fabs(s.north - north_of(s.original) - 20.0) < 0.3 && c.error(s) < 0.5);
    course_number = NO_NUMBER; course_presence = T::UNKNOWN;
    RESULT("course\n");
}

void bearing() {
    // The garage bearing overlay (choice 6, validation/G3_SEND_2026-10-13.md)
    // sends the carried heading (east here) in place of the stock course,
    // whatever that says: nothing (0 without the LDS flag) or a number the
    // receiver still holds from before the car parked (200, 335 deg). The
    // coordinates of the same send move along the bearing that is sent.
    namespace T = mx5::sensors::nmea_course_token;
    static const double stock[3] = {0, 200, 335};
    for (unsigned n = 0; n < 3; ++n) {
        Car c(true, true);
        uint64_t t = settle(c, S, 6, 72.0);
        A::set_bearing_overlay(true);
        course_number = stock[n]; course_presence = n ? T::PRESENT : T::UNKNOWN;
        for (unsigned k = 0; k < 3; ++k) {
            t += S; c.run(t);
            A::Provenance p;
            CHECK(R::beta_provenance(shared, &p));
            A::DrSnapshot b = A::DrSnapshot();
            b.prediction_generation = A::generation(); b.source_epoch = p.source_epoch; b.session_epoch = p.session_epoch;
            b.frontier_mono_ns = t; b.valid_until_mono_ns = t + S; b.travel_bearing_deg = 90.0;
            b.ready = b.beta = b.bearing_only = true;
            CHECK(A::publish_snapshot(b));
            const Sent s = c.fix(1, 1250, -1, 72.0);
            if (c.error(s) >= 0.5) show(c, s, n ? "bearing overlay, stock course" : "bearing overlay");
            CHECK(s.choice == A::BETA_BEARING_OVERLAY && s.ran && get32(s.bytes + 44) == 90000000U);
            CHECK(fabs(s.north - north_of(s.original)) < 0.05 && fabs(s.east - east_of(s.original) - 25.0) < 0.5 && c.error(s) < 0.5);
        }
        A::set_bearing_overlay(false); course_number = NO_NUMBER; course_presence = T::UNKNOWN;
    }
    RESULT("bearing\n");
}

void repeat() {
    // A fix measured 0.8 s ago (receiver 0.6 s, 0.2 s in the LDS cache). Its
    // first poll comes without the LDS write time: 1.25 s is assumed.
    Car c(true, true);
    uint64_t t = settle(c, S, 6, 72.0);
    t += S; c.run(t); const Truth frozen = c.at(t - 800 * MS);
    Sent s = c.fix(1, 0, -1, 72.0, true, &frozen);
    CHECK(s.choice == A::BETA_POSITION_SHIFT && s.age_ms == 1250);
    // Polled again a second later, now with its write time (1.2 s ago): the
    // measured time wins over the assumed one, 1.8 s, not 2.25 s.
    t += S; c.run(t); --utc; s = c.fix(1, 0, 1200, 72.0, true, &frozen);
    if (s.age_ms != 1800) show(c, s, "same fix, with its write time");
    CHECK(s.age_ms == 1800 && c.error(s) < 0.3);
    // And once more without it: the measured time stays.
    t += 500 * MS; c.run(t); --utc; s = c.fix(1, 0, -1, 72.0, true, &frozen);
    if (s.age_ms != 2300) show(c, s, "same fix, without it again");
    CHECK(s.age_ms == 2300 && c.error(s) < 0.3);
    RESULT("repeat\n");
}

void cap() {
    // The same fix polled on while the wheel stream is gone: its table moves
    // it on with the last wheel speed, but only until the fix is 3.5 s old;
    // then the last shift is kept.
    Car c(true, true);
    uint64_t t = settle(c, S, 6, 72.0);
    t += S; c.run(t); const Truth frozen = c.at(t - 1250 * MS);
    Sent s = c.fix(1, 0, -1, 72.0, true, &frozen);
    c.wheels_on = false;
    t += 2 * S; c.run(t); --utc; s = c.fix(1, 0, -1, 72.0, true, &frozen);
    CHECK(s.source == A::SHIFT_TABLE && s.age_ms == 3250 && fabs(c.moved(s) - 65.0) < 0.5);
    const Sent last = s;
    for (unsigned k = 0; k < 2; ++k) {
        t += 500 * MS; c.run(t); --utc; s = c.fix(1, 0, -1, 72.0, true, &frozen);
        if (memcmp(s.bytes + 8, last.bytes + 8, 8)) show(c, s, "older than 3.5 s");
        CHECK(s.choice == A::BETA_POSITION_SHIFT && s.source == A::SHIFT_HELD && !memcmp(s.bytes + 8, last.bytes + 8, 8));
    }
    RESULT("cap\n");
}

void off() {
    Car c(false, false);
    uint64_t t = S;
    c.kmh = 72.0;
    for (unsigned k = 0; k < 8; ++k) {
        t += S; c.run(t);
        const Sent s = c.fix(1, 1000, 400, 72.0);
        CHECK(s.choice == A::ORIGINAL && !s.ran && s.source == A::SHIFT_NONE && !memcmp(s.bytes, s.original, 48));
    }
    c.run(t + 1100 * MS);
    CHECK(!c.has("position_shift") && !c.j.failed && !A::position_shift());
    RESULT("off\n");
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
        {"math", shift_math}, {"ramp", ramp}, {"hold", hold}, {"stale", stale}, {"loss", loss}, {"anchor", anchor},
        {"gap", gap}, {"session", session}, {"withdrawn", withdrawn}, {"course", course}, {"bearing", bearing},
        {"repeat", repeat}, {"cap", cap}, {"off", off}};
    for (int a = 1; a < argc || a == 1; ++a)
        for (size_t k = 0; k < sizeof all / sizeof all[0]; ++k)
            if (argc == 1 || !strcmp(argv[a], all[k].name)) all[k].run();
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    return 0;
}
