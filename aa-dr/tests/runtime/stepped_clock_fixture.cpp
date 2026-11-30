// The shared state is linked only by the BETA and SHADOW worker test builds.
#include "stepped_clock_fixture.h"
#include "physical_timing_fixture.h"
#include <mutex>

namespace PT=physical_timing;
namespace {
const uint64_t motion_limit_ns=200000000ULL;
const uint64_t probe_sequence=UINT64_MAX;
// One stepped offer contains at most three authored datagrams. The driver
// waits for their drain and for its single outstanding probe before offering
// the next step. That leaves room in the 10-slot socket queue.
const unsigned motion_slots=16;
struct Stamp {
    PT::ThreadClock::Stamp worker,feeder;
    uint64_t wall;
};
struct Offer {
    uint64_t seq;
    Stamp sent;
};
std::mutex motion_mutex;
PT::ThreadClock worker_clock(PT::lane_enabled()),feeder_clock(PT::lane_enabled());
Offer offers[motion_slots],probe_offer;
std::atomic<bool> probe_read(false);
// The journal checkpoint, off the worker: the worker only marks the ring
// sequence its completed turn reached (and whether a flush is due); the
// writer thread publishes its progress here and the feeder thread waits
// for it before the authored clock advances. The worker never waits, so a
// worker blocked on the writer is charged in full to the input ages.
std::atomic<uint64_t> journal_target(0),journal_flush_target(0);
std::atomic<uint64_t> journal_written(0),journal_flushed(0);
std::atomic<bool> journal_unavailable(false);
PT::MaxSample input_age(motion_limit_ns);
uint64_t measured=0,probes=0;

bool journal_ready() {
    return journal_unavailable.load(std::memory_order_acquire) ||
        (journal_written.load(std::memory_order_acquire)>=journal_target.load(std::memory_order_acquire) &&
         journal_flushed.load(std::memory_order_acquire)>=journal_flush_target.load(std::memory_order_acquire));
}

Stamp motion_stamp(bool on_worker) {
    Stamp stamp;
    stamp.worker=worker_clock.counters(on_worker);
    stamp.feeder=feeder_clock.counters(!on_worker);
    stamp.wall=fixture_sender_clock_ns();
    return stamp;
}
}

void stepped_bind_worker() { worker_clock.bind(true); }
void stepped_bind_feeder() { feeder_clock.bind(true); }

int stepped_motion_result(uint64_t offered) {
    assert(measured==offered && measured && "each motion input must have a socket read stamp");
    assert(!probe_offer.seq && "motion age probe must be read before the drive finishes");
    printf("stepped motion inputs=%llu probes=%llu\n",
           (unsigned long long)measured,(unsigned long long)probes);
    const PT::Verdict verdict=input_age.verdict("motion input age");
    assert(verdict!=PT::FAIL && "motion input age exceeded 200 ms");
    return verdict==PT::INCONCLUSIVE?77:0;
}

void stepped_wait_ack(uint64_t step,uint64_t need_seq,mx5::navigation::MotionSender& sender) {
    const uint64_t started=fixture_sender_clock_ns();
    uint64_t idle_since=started;
    bool offered_probe=false,reported=false;
    for(;;) {
        const uint64_t ack_step=mx5dr_test_ack_step.load(std::memory_order_acquire);
        const uint64_t ack_seq=mx5dr_test_ack_seq.load(std::memory_order_acquire);
        const bool acknowledged=ack_step>=step && ack_seq>=need_seq;
        const uint64_t now=fixture_sender_clock_ns();
        if(offered_probe && probe_read.load(std::memory_order_acquire)) {
            offered_probe=false;
            idle_since=now;
        }
        if(acknowledged && !offered_probe && journal_ready())return;
        const uint64_t elapsed=now-started;
        // Fixture waits run only on fixture threads; no interval of a product
        // thread is ever subtracted from a physical score; while the worker
        // owes an acknowledgement, a probe datagram is always in flight.
        // Offer/re-arm after one 20 ms wheel period. Keep probing during the
        // feeder's journal checkpoint to also expose a blocked worker there.
        if(!offered_probe && now-idle_since>=20000000ULL) {
            mx5::navigation::RawEvent probe=mx5::navigation::RawEvent();
            probe.kind=mx5::navigation::WHEELS;
            probe.epoch=1;probe.receive_seq=probe_sequence;probe.count=1;
            probe.received_ns=mx5dr_test_clock_ns.load(std::memory_order_acquire);
            probe_read.store(false,std::memory_order_release);
            assert(send_fixture_motion(sender,probe));
            offered_probe=true;
        }
        const bool expired=elapsed>=15000000000ULL;
        if(expired || (!reported && elapsed>=2000000000ULL)) {
            fprintf(stderr,
                "%s awaited_step=%llu need_seq=%llu ack_step=%llu ack_seq=%llu "
                "drained_seq=%llu published_step=%llu probe_pending=%d elapsed_ns=%llu\n",
                expired?"fixture_step_stall":"fixture_step_waiting",
                (unsigned long long)step,(unsigned long long)need_seq,
                (unsigned long long)ack_step,(unsigned long long)ack_seq,
                (unsigned long long)mx5dr_test_drained_seq.load(std::memory_order_acquire),
                (unsigned long long)mx5dr_test_step_id.load(std::memory_order_acquire),
                offered_probe && !probe_read.load(std::memory_order_acquire),(unsigned long long)elapsed);
            if(expired)std::abort();
            reported=true;
        }
        const timespec pause={0,1000000};
        nanosleep(&pause,0);
    }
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

void mx5dr_test_motion_send(uint64_t seq) {
    const std::lock_guard<std::mutex> lock(motion_mutex);
    Offer& offer=seq==probe_sequence?probe_offer:offers[seq%motion_slots];
    assert(!offer.seq || offer.seq==seq);
    offer=Offer();
    offer.seq=seq;
    offer.sent=motion_stamp(false);
}

bool mx5dr_test_motion_read(uint64_t seq) {
    const uint64_t read_wall=fixture_sender_clock_ns();
    const std::lock_guard<std::mutex> lock(motion_mutex);
    const bool probe=seq==probe_sequence;
    Offer& offer=probe?probe_offer:offers[seq%motion_slots];
    assert(offer.seq==seq && (probe || seq==measured+1));
    Stamp end=motion_stamp(true);
    offer.sent.worker.wall=offer.sent.wall;
    end.worker.wall=read_wall;
    PT::Sample age(offer.sent.worker,end.worker);
    age.include_scheduler(offer.sent.feeder,end.feeder);
    offer.seq=0;
    if(probe)++probes;else ++measured;
    input_age.add(age);
    if(age.classify(motion_limit_ns)==PT::FAIL) {
        input_age.verdict("motion input age");
        assert(false && "motion input age exceeded 200 ms");
    }
    if(probe)probe_read.store(true,std::memory_order_release);
    return probe;
}

void mx5dr_test_journal_target(uint64_t next,bool flush) {
    journal_target.store(next,std::memory_order_release);
    if(flush)journal_flush_target.store(next,std::memory_order_release);
}

void mx5dr_test_journal_progress(uint64_t next,bool flushed) {
    (flushed?journal_flushed:journal_written).store(next,std::memory_order_release);
}

void mx5dr_test_journal_unavailable() {
    journal_unavailable.store(true,std::memory_order_release);
}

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
