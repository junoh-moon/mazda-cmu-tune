#ifndef MX5DR_TEST_STEPPED_CLOCK_FIXTURE_H
#define MX5DR_TEST_STEPPED_CLOCK_FIXTURE_H

// Test-only stepped monotonic time for paced AA DR drives. The shared clock is
// read by the runtime's clock_ns() and by the channel's ingress check; both
// fall back to CLOCK_MONOTONIC when the switch is off. No product build sees
// any of this (MX5DR_TEST_STEP_CLOCK is defined for the BETA and SHADOW
// worker test builds).
//
// A drive sets the clock to the authored input time, offers the input, then
// publishes the authored step and waits for the worker to acknowledge that
// exact step with the newest input sequence it actually drained. The worker
// samples the published step before it starts a turn, so a turn that begins
// before publication acknowledges the older step; an empty turn is no
// exception. Only after that real drain, the completed turn and the journal
// writer's progress may the clock advance. A preceding or empty turn cannot
// satisfy the wait: it carries a different step id, or a drained sequence
// behind the one the fixture offered. Every wait runs on a fixture thread,
// never on the worker. A fixture watchdog names the awaited acknowledgement
// if progress stops. Real motion input age has a separate physical verdict,
// measured from each offer to the socket read.
//
// One rule governs the fixture: fixture waits run only on fixture threads;
// no interval of a product thread is ever subtracted from a physical score;
// while the worker owes an acknowledgement, a probe datagram is always in
// flight.

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <time.h>
#include "motion_sender_fixture.h"

extern "C" {
extern std::atomic<uint64_t> mx5dr_test_clock_ns;
extern std::atomic<unsigned> mx5dr_test_clock_on;
// Fixture-published authored step and the last input sequence offered in it.
extern std::atomic<uint64_t> mx5dr_test_step_id;
extern std::atomic<uint64_t> mx5dr_test_last_offered_seq;
// Worker-published progress: newest sequence really drained, and the last
// completed turn's acknowledgement of (authored step, drained sequence).
extern std::atomic<uint64_t> mx5dr_test_drained_seq;
extern std::atomic<uint64_t> mx5dr_test_ack_step;
extern std::atomic<uint64_t> mx5dr_test_ack_seq;
extern std::atomic<uint64_t> mx5dr_test_late_ingress;
extern std::atomic<uint64_t> mx5dr_test_rejected_ingress;
void mx5dr_test_note_drain_seq(uint64_t seq);
void mx5dr_test_ack_turn(uint64_t step_at_turn_start);
}

void stepped_bind_worker();
void stepped_bind_feeder();
int stepped_motion_result(uint64_t offered);

inline bool stepped_enabled() {
    return mx5dr_test_clock_on.load(std::memory_order_acquire)!=0;
}
inline void stepped_begin(uint64_t ns) {
    stepped_bind_feeder();
    mx5dr_test_clock_ns.store(ns,std::memory_order_release);
    mx5dr_test_clock_on.store(1,std::memory_order_release);
}
inline void stepped_set(uint64_t ns) {
    mx5dr_test_clock_ns.store(ns,std::memory_order_release);
}
inline void stepped_end() {
    mx5dr_test_clock_on.store(0,std::memory_order_release);
}

void stepped_wait_ack(uint64_t step,uint64_t need_seq,mx5::navigation::MotionSender& sender);

// RAII: publish the authored step once the step's offers are complete, then
// wait for that step's real drain and completed turn. A `continue` in a paced
// loop still acknowledges the step. The sequence counter is read at
// destruction, i.e. after every offer the loop made for this step.
struct SteppedTurnAck {
    bool armed;
    uint64_t step;
    const uint64_t* sequence;
    mx5::navigation::MotionSender& sender;
    SteppedTurnAck(bool on,uint64_t step_id,const uint64_t* seq,mx5::navigation::MotionSender& motion)
        :armed(on),step(step_id),sequence(seq),sender(motion) {}
    ~SteppedTurnAck() {
        if(!armed)return;
        const uint64_t last=sequence?*sequence:0;
        mx5dr_test_last_offered_seq.store(last,std::memory_order_release);
        // Publish the step id last: it arms the worker's acknowledgement of
        // this step, so the wait below cannot be satisfied by an older turn.
        mx5dr_test_step_id.store(step,std::memory_order_release);
        stepped_wait_ack(step,last,sender);
    }
};

#endif
