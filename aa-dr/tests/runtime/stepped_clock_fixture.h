#ifndef MX5DR_TEST_STEPPED_CLOCK_FIXTURE_H
#define MX5DR_TEST_STEPPED_CLOCK_FIXTURE_H

// Test-only stepped monotonic time for paced AA DR drives. The shared clock is
// read by the runtime's clock_ns() and by the channel's ingress check; both
// fall back to CLOCK_MONOTONIC when the switch is off. No product build sees
// any of this (the seam is behind MX5DR_TEST_STEP_CLOCK, defined only for the
// test_worker_beta target in aa-dr/Makefile).
//
// A drive sets the clock to the authored input time, offers the input, and
// advances it only after the worker has acknowledged a completed turn. Input
// age is then the authored gap, never a host scheduling delay. The watchdog
// below is wall time: a worker that never takes a turn is a test failure.

#include <atomic>
#include <cassert>
#include <cstdint>
#include <time.h>
#include "datagram_sender_fixture.h"

extern "C" {
extern std::atomic<uint64_t> mx5dr_test_clock_ns;
extern std::atomic<unsigned> mx5dr_test_clock_on;
extern std::atomic<uint64_t> mx5dr_test_turns;
extern std::atomic<uint64_t> mx5dr_test_drains;
void mx5dr_test_worker_turn();
void mx5dr_test_drain_done();
}

inline bool stepped_enabled() {
    return mx5dr_test_clock_on.load(std::memory_order_acquire)!=0;
}
inline void stepped_begin(uint64_t ns) {
    mx5dr_test_clock_ns.store(ns,std::memory_order_release);
    mx5dr_test_clock_on.store(1,std::memory_order_release);
}
inline void stepped_set(uint64_t ns) {
    mx5dr_test_clock_ns.store(ns,std::memory_order_release);
}
inline void stepped_end() {
    mx5dr_test_clock_on.store(0,std::memory_order_release);
}
inline uint64_t stepped_turns() {
    return mx5dr_test_turns.load(std::memory_order_acquire);
}
inline void stepped_wait_turn(uint64_t drain_target,uint64_t turn_target,
                              uint64_t watchdog_ns=2000000000ULL) {
    const uint64_t deadline=fixture_sender_clock_ns()+watchdog_ns;
    while(mx5dr_test_drains.load(std::memory_order_acquire)<drain_target ||
          mx5dr_test_turns.load(std::memory_order_acquire)<turn_target) {
        assert(fixture_sender_clock_ns()<deadline);
        const timespec pause={0,1000000};
        nanosleep(&pause,0);
    }
}

// RAII: a `continue` in a paced loop still acknowledges the step. Capture the
// counters before the offer; one drain completion and one completed turn after
// it prove the product took the input before the clock can advance again.
struct SteppedTurnAck {
    bool armed;
    uint64_t drain_target,turn_target;
    explicit SteppedTurnAck(bool on):armed(on),
        drain_target(on?mx5dr_test_drains.load(std::memory_order_acquire)+1:0),
        turn_target(on?mx5dr_test_turns.load(std::memory_order_acquire)+1:0) {}
    ~SteppedTurnAck() { if(armed)stepped_wait_turn(drain_target,turn_target); }
};

#endif
