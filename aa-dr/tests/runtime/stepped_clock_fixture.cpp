// One definition of the shared stepped-clock state for every test that
// compiles the runtime with MX5DR_TEST_STEP_CLOCK. The product seams declare
// these symbols; only test binaries link this file, so no product object sees
// them. See stepped_clock_fixture.h for the contract.
#include "stepped_clock_fixture.h"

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
