// One definition of the shared stepped-clock state for every test that
// compiles the runtime with MX5DR_TEST_STEP_CLOCK. The product seams declare
// these symbols; only test binaries link this file, so no product object sees
// them. See stepped_clock_fixture.h for the contract.
#include "stepped_clock_fixture.h"
#include "physical_timing_fixture.h"

namespace PT=physical_timing;
namespace {
PT::MaxSample worker_turn(200000000ULL);
PT::ThreadClock::Stamp turn_started;
PT::Sample turn_spent;
PT::ThreadClock& turn_clock() {
    static PT::ThreadClock clock(PT::lane_enabled());
    return clock;
}
}

int stepped_worker_turn_result() {
    const PT::Verdict verdict=worker_turn.verdict("worker turn");
    assert(verdict!=PT::FAIL && "worker turn exceeded 200 ms");
    return verdict==PT::INCONCLUSIVE?77:0;
}

extern "C" {
std::atomic<uint64_t> mx5dr_test_clock_ns(0);
std::atomic<unsigned> mx5dr_test_clock_on(0);
std::atomic<uint64_t> mx5dr_test_step_id(0);
std::atomic<uint64_t> mx5dr_test_last_offered_seq(0);
std::atomic<uint64_t> mx5dr_test_drained_seq(0);
std::atomic<uint64_t> mx5dr_test_ack_step(0);
std::atomic<uint64_t> mx5dr_test_ack_seq(0);
std::atomic<uint64_t> mx5dr_test_late_ingress(0);
std::atomic<uint64_t> mx5dr_test_rejected_ingress(0);
void mx5dr_test_note_drain_seq(uint64_t seq) {
    // Monotonic max: the newest input sequence this worker really drained.
    uint64_t cur=mx5dr_test_drained_seq.load(std::memory_order_relaxed);
    while(cur<seq && !mx5dr_test_drained_seq.compare_exchange_weak(
              cur,seq,std::memory_order_release,std::memory_order_relaxed)) {}
}
void mx5dr_test_resume_turn() {
    turn_started=turn_clock().start();
}
void mx5dr_test_begin_turn() {
    static const bool bound=[] {
        turn_clock().bind();
        return true;
    }();
    (void)bound;
    turn_spent=PT::Sample();
    mx5dr_test_resume_turn();
}
void mx5dr_test_pause_turn() {
    const PT::Sample span(turn_started,turn_clock().finish());
    turn_spent.wall+=span.wall;
    turn_spent.cpu+=span.cpu;
    turn_spent.queued+=span.queued;
    turn_spent.suspended|=span.suspended;
    turn_spent.unaccounted_switch|=span.unaccounted_switch;
}
void mx5dr_test_end_turn() {
    mx5dr_test_pause_turn();
    worker_turn.add(turn_spent);
}
void mx5dr_test_ack_turn(uint64_t step_at_turn_start) {
    // Publish the drained sequence before the step id: seeing a new ack_step
    // (acquire) then guarantees the matching ack_seq is visible. The step was
    // published before this turn began, so an empty turn cannot acknowledge a
    // later step either.
    mx5dr_test_ack_seq.store(mx5dr_test_drained_seq.load(std::memory_order_acquire),
                             std::memory_order_release);
    mx5dr_test_ack_step.store(step_at_turn_start,std::memory_order_release);
}
}
