// BetaController cadence resume (validation/TUNNEL_MAP_STEER_2026-11-14.md,
// "Cadence resume"): the fence in a LOST episode holds the pipeline's BETA
// anchor state; take_cadence_reset() reports the reset exactly once when the
// pause does not resume (deadline, storage epoch, a first POSITION that is not
// LOST). Controller only: synthetic observations, no worker, no pipeline.
#include "runtime/beta_controller.h"
#include "adapter/session_hooks.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <string>
#include <vector>

namespace A = mx5::adapter;
namespace R = mx5::runtime;

namespace {
struct Journal {
    std::vector<std::string> lines; bool failed;
    Journal() : failed(false) {}
    void line(const char* s) { lines.push_back(s); }
    void fail() { failed = true; }
};
const uint64_t S = 1000000000ULL;
int32_t fake_send(void*, A::VehicleData*) { return 0; }
uint64_t clock_fn(void*) { return 0; }
void sink_fn(const A::Observation*, void*) {}
bool provenance_fn(void*, const A::PositionContext&, A::Provenance* out, void*) { memset(out, 0, sizeof *out); return false; }
void storage_fn(void*, const void*) {}
void event_fn(void*, const char*) {}

A::Observation position(uint64_t t, A::PositionClass cls) {
    A::Observation o = A::Observation();
    o.kind = A::Observation::POSITION; o.mono_ns = t; o.position_class = cls;
    o.original_mode = cls == A::POSITION_LOST ? 0 : 1; o.position.mode = o.original_mode;
    return o;
}
A::Observation send(uint64_t t) {
    A::Observation o = A::Observation();
    o.kind = A::Observation::SEND; o.mono_ns = t;
    return o;
}
bool has(const Journal& j, const char* part) {
    for (size_t i = 0; i < j.lines.size(); ++i) if (j.lines[i].find(part) != std::string::npos) return true;
    return false;
}
// GPS lost from 1 s with POSITION/SEND every second until `last` s; the fence
// is due 3 s after the last observation.
void lost_until(R::BetaController& c, Journal& j, unsigned last) {
    c.position(j, position(1 * S, A::POSITION_FIX), 1 * S);
    for (unsigned k = 2; k <= last; ++k) {
        c.position(j, position(k * S, A::POSITION_LOST), k * S);
        c.send(send(k * S + 1000000));
    }
    assert(c.state() == R::BETA_GPS_LOST);
}
}  // namespace

int main() {
    A::Options o = A::Options();
    // tools/replay_beta.cpp start_product(): the vehicle case.
    o.sink = sink_fn; o.clock = clock_fn; o.provenance = provenance_fn; o.max_snapshot_age_ns = 500000000ULL;
    o.allow_assist = false; o.session_reader = A::read_send_session; o.send_storage = storage_fn;
    o.allow_beta = true; o.beta_event = event_fn; o.sessions_declined = true;
    assert(A::configure(fake_send, o) && A::set_mode(A::OBSERVE));
    for (unsigned k = 0; k < 6; ++k) {
        R::BetaShared shared; shared.active.store(0); shared.storage.store(0); shared.storage_epoch.store(0);
        shared.source_epoch.store(0);
        R::BetaController c(shared);
        Journal j;
        assert(c.enable(j, S / 2, 0));
        lost_until(c, j, 5);
        // No fence within 3 s of the last observation; then one, held.
        assert(c.cadence_fence(j, 8 * S) == R::BETA_CADENCE_NONE);
        assert(c.cadence_fence(j, 8 * S + 2000000) == R::BETA_CADENCE_HOLD);
        // Held in GPS_LOST: withdrawn too (tick() publishes only in GPS_LOST
        // or ENGAGED, so nothing can be published during the pause).
        assert(c.state() == R::BETA_WITHDRAWN && has(j, "\"to\":\"WITHDRAWN\",\"reason\":\"cadence_gap\""));
        assert(c.withdrawn_at() == 8 * S + 2000000);
        assert(c.cadence_fences() >= 1 && has(j, "\"kind\":\"beta_cadence_fence\""));
        // Both streams went silent together: one fence, nothing more.
        assert(c.cadence_fence(j, 8 * S + 3000000) == R::BETA_CADENCE_NONE && c.cadence_fences() == 1);
        assert(!c.take_cadence_reset(9 * S));
        if (k == 0) {
            // Deadline: 10 s after the gap start (5.001 s), reported once.
            assert(!c.take_cadence_reset(15 * S));
            assert(c.take_cadence_reset(15 * S + 2000000));
            assert(!c.take_cadence_reset(16 * S));
            c.position(j, position(17 * S, A::POSITION_LOST), 17 * S);   // late: no resume
            assert(!c.take_cadence_reset(17 * S) && c.state() == R::BETA_WITHDRAWN);
        } else if (k == 1) {
            // The first POSITION after the gap is a fix: the reset path, ARMED as today.
            c.position(j, position(9 * S, A::POSITION_FIX), 9 * S);
            assert(c.state() == R::BETA_ARMED);
            assert(c.take_cadence_reset(9 * S) && !c.take_cadence_reset(10 * S));
        } else if (k == 2) {
            // LOST within 10 s, storage unchanged: resumed, no reset ever.
            c.position(j, position(11 * S, A::POSITION_LOST), 11 * S);
            assert(c.state() == R::BETA_GPS_LOST && has(j, "\"from\":\"WITHDRAWN\",\"to\":\"GPS_LOST\",\"reason\":\"cadence_resumed\""));
            assert(c.withdrawn_at() == 0);
            assert(!c.take_cadence_reset(11 * S) && !c.take_cadence_reset(30 * S));
        } else if (k == 3) {
            // A storage epoch change during the pause: reset at the next turn.
            shared.storage_epoch.store(1);
            assert(c.take_cadence_reset(9 * S + 1000000) && !c.take_cadence_reset(10 * S));
        } else if (k == 4) {
            // LOST but after the deadline, before any worker turn: reset.
            c.position(j, position(16 * S, A::POSITION_LOST), 16 * S);
            assert(c.take_cadence_reset(16 * S) && !c.take_cadence_reset(17 * S));
        } else {
            // A second gap after the resume holds again; a fence in ARMED resets at once.
            c.position(j, position(11 * S, A::POSITION_LOST), 11 * S);
            c.send(send(11 * S + 1000000));
            assert(c.cadence_fence(j, 14 * S + 2000000) == R::BETA_CADENCE_HOLD);
            c.position(j, position(15 * S, A::POSITION_FIX), 15 * S);
            assert(c.take_cadence_reset(15 * S) && c.state() == R::BETA_ARMED);
            c.send(send(15 * S + 1000000));
            assert(c.cadence_fence(j, 18 * S + 2000000) == R::BETA_CADENCE_RESET);
            assert(!c.take_cadence_reset(19 * S));
        }
        c.disable(j, 40 * S, "test_end");
        assert(!j.failed);
    }
    {
        // A SEND-only gap (POSITION callbacks still coming): reset at once,
        // as before the resume rule; the episode stays GPS_LOST.
        R::BetaShared shared; shared.active.store(0); shared.storage.store(0); shared.storage_epoch.store(0);
        shared.source_epoch.store(0);
        R::BetaController c(shared);
        Journal j;
        assert(c.enable(j, S / 2, 0));
        lost_until(c, j, 5);
        for (unsigned k = 6; k <= 9; ++k) c.position(j, position(k * S, A::POSITION_LOST), k * S);
        assert(c.cadence_fence(j, 8 * S + 2000000) == R::BETA_CADENCE_RESET);
        assert(c.state() == R::BETA_GPS_LOST && !c.take_cadence_reset(9 * S) && !c.take_cadence_reset(20 * S));
        c.disable(j, 40 * S, "test_end");
    }
    {
        // A new session's SEND bumps the storage epoch in the turn that
        // detects the gap (before the controller journaled it): the hold
        // keeps the epoch from before the gap, so it ends with one reset and
        // a later LOST POSITION does not resume.
        R::BetaShared shared; shared.active.store(0); shared.storage.store(0); shared.storage_epoch.store(0);
        shared.source_epoch.store(0);
        R::BetaController c(shared);
        Journal j;
        assert(c.enable(j, S / 2, 0));
        lost_until(c, j, 5);
        shared.storage_epoch.store(1);
        assert(c.cadence_fence(j, 8 * S + 2000000) == R::BETA_CADENCE_HOLD);
        assert(c.take_cadence_reset(8 * S + 2000000) && !c.take_cadence_reset(9 * S));
        c.position(j, position(9 * S, A::POSITION_LOST), 9 * S);
        assert(c.state() == R::BETA_WITHDRAWN && !c.take_cadence_reset(9 * S) && !has(j, "cadence_resumed"));
        c.disable(j, 40 * S, "test_end");
    }
    {
        // Summary field names (car log 2026-11-24): the nonzero counters count
        // nonzero send RESULTS, and the speed field holds the last speed-only
        // (NO_FIX overlay) publication, not the speed a replacement sends.
        R::BetaShared shared; shared.active.store(0); shared.storage.store(0); shared.storage_epoch.store(0);
        shared.source_epoch.store(0);
        R::BetaController c(shared);
        Journal j;
        assert(c.enable(j, S / 2, 0));
        A::Observation o = send(2 * S); o.type = 1; o.has_payload = true;
        o.choice = A::BETA_REPLACEMENT; o.result = 0; c.send(o);
        o.result = -5; c.send(o);
        o.choice = A::BETA_SPEED_OVERLAY; o.result = 0; c.send(o);
        c.disable(j, 3 * S, "test_end");   // writes the forced summary row
        std::string row;
        for (size_t i = 0; i < j.lines.size(); ++i)
            if (j.lines[i].find("\"kind\":\"beta_summary\"") != std::string::npos) row = j.lines[i];
        assert(row.find("\"replaced_sends\":2,\"replaced_result_nonzero\":1,") != std::string::npos);
        assert(row.find("\"speed_overlay_sends\":1,\"speed_overlay_result_nonzero\":0,") != std::string::npos);
        assert(row.find("\"overlay_speed_mps\":null,") != std::string::npos);
        assert(row.find("\"replaced_nonzero\"") == std::string::npos && row.find("overlay_nonzero\"") == std::string::npos);
        for (size_t i = 0; i < j.lines.size(); ++i) assert(j.lines[i].find(",\"speed_mps\"") == std::string::npos);
    }
    {
        // Replay-only (replay_beta --summary-names old, G11 against 1.0.15):
        // the summary and state rows with the names before 2026-11-25, byte
        // for byte; only before enable().
        R::BetaShared shared; shared.active.store(0); shared.storage.store(0); shared.storage_epoch.store(0);
        shared.source_epoch.store(0);
        R::BetaController c(shared);
        Journal j;
        assert(c.set_old_names(true));
        assert(c.enable(j, S / 2, 0));
        assert(!c.set_old_names(false));
        A::Observation o = send(2 * S); o.type = 1; o.has_payload = true;
        o.choice = A::BETA_REPLACEMENT; o.result = -5; c.send(o);
        c.disable(j, 3 * S, "test_end");
        std::string row, state;
        for (size_t i = 0; i < j.lines.size(); ++i) {
            if (j.lines[i].find("\"kind\":\"beta_summary\"") != std::string::npos) row = j.lines[i];
            if (j.lines[i].find("\"kind\":\"beta_state\"") != std::string::npos) state = j.lines[i];
        }
        assert(row.find("\"replaced_sends\":1,\"replaced_nonzero\":1,") != std::string::npos);
        assert(row.find("\"original_accuracy_m\":null,\"speed_mps\":null,") != std::string::npos);
        assert(row.find(",\"speed_overlay_nonzero\":0,") != std::string::npos && row.find("_result_") == std::string::npos);
        assert(state.find(",\"speed_mps\":null,") != std::string::npos && state.find("overlay_speed") == std::string::npos);
    }
    puts("beta cadence resume tests passed");
    return 0;
}
