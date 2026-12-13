// Runtime-level BETA wiring test (validation/ASSIST_BETA_DESIGN_2026-10-05.md
// decisions 5, 6, 8, 9). Runs the REAL journal/MODEL worker, motion socket,
// adapter POSITION/SEND logic and the product runtime Options (provenance,
// sink, counted session reader, beta_event, allow_beta) with config mode 5,
// an installed hook and session observation knowingly declined (libpatch case:
// session hooks never prepared, so every session read is UNOBSERVED).
// Authored parts: the OEM send endpoint, the bus/request originals
// (model_bus_fixture.h) and the request reader, which fills the request trace
// the real OEM request hooks would observe. Synthetic receipt-time streams
// only: this is not vehicle, phone or DHU evidence.
#define MX5DR_TEST_G3_HELD_FSYNC
#include "../../src/runtime/runtime.cpp"
#include "runtime/wheel_scale_store.h"
#include <assert.h>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <map>
#include <string>
#include <vector>
#include "model_bus_fixture.h"
#include "motion_sender_fixture.h"
#include "stepped_clock_fixture.h"
#include "physical_timing_fixture.h"

namespace S=mx5::runtime::session_trace;
// The stepped-clock state has one definition, in stepped_clock_fixture.cpp,
// shared with the other test that compiles the runtime with the same seam.
static char motion_channel[80];
namespace PT=physical_timing;
static bool measure_stop, hold_fsync;
static PT::ThreadClock stop_clock(PT::lane_enabled()), stop_driver_clock(PT::lane_enabled());
static PT::ThreadClock::Stamp stop_finished, stop_driver_finished;
namespace {
PT::ThreadClock stop_writer_clock(PT::lane_enabled());
PT::ThreadClock::Stamp stop_writer_finished;
std::atomic<bool> stop_writer_ready(false);

void test_g3_stop_writer_begin() {
    if(!measure_stop)return;
    stop_writer_clock.bind(true);
    stop_writer_ready.store(true,std::memory_order_release);
}
void test_g3_stop_writer_end() {
    if(measure_stop)stop_writer_finished=stop_writer_clock.counters(true);
}
}
static void* run(void* root) {
    stepped_bind_worker();
    if(measure_stop)stop_clock.bind(true);
    void* result=worker_at(static_cast<const char*>(root),motion_channel);
    if(measure_stop) {
        stop_finished=stop_clock.finish();
        stop_driver_finished=stop_driver_clock.counters(false);
    }
    return result;
}
static void until(uint64_t ns) {
    struct timespec t={static_cast<time_t>(ns/1000000000ULL),static_cast<long>(ns%1000000000ULL)};
    int result;do { result=clock_nanosleep(CLOCK_MONOTONIC,TIMER_ABSTIME,&t,0); } while(result==EINTR);
    assert(!result);
}

static void send_token_motion(N::MotionSender& sender,uint64_t& sequence,unsigned ms,
        const std::string& scenario,const FixtureMotionRetryObserver* observer=0) {
    for(unsigned kind=1;kind<=2 && scenario!="g3_blind";++kind) {
        if(kind==N::YAW && ms%100)continue;
        // Every excluded event costs two journal rows (its batch and
        // the exclusion): at 50 Hz the journal writer of the emulated
        // ARM run stays more than G3_WRITER_IDLE_LAG_NS behind and the
        // store idle rule holds the token back. 10 Hz wheels still
        // integrate the same 8 m (gaps below G3_SPEED_GAP_MAX_NS).
        if(scenario=="g3_unadmitted" && ms%100)continue;
        N::RawEvent r=N::RawEvent();r.kind=static_cast<N::SensorKind>(kind);
        r.epoch=1;r.receive_seq=++sequence;r.received_ns=clock_ns(0);r.count=1;r.reverse=0;
        for(unsigned i=0;i<4;++i)r.raw[i]=kind==N::WHEELS?uint16_t(10000):2048;   // exactly 0 km/h
        if(scenario=="g3_unadmitted") {
            r.source_mono_ms=1;   // before the session: excluded from the MODEL
            if(kind==N::WHEELS && ms<4000)for(unsigned i=0;i<4;++i)r.raw[i]=uint16_t(10720);   // 7.2 km/h
        }
        if(scenario=="g3_token_dir" && kind==N::WHEELS && ms<4000)
            for(unsigned i=0;i<4;++i)r.raw[i]=uint16_t(10720);   // 7.2 km/h, admitted
        assert(send_fixture_motion(sender,r,observer));
    }
}

static const unsigned BETA_MOTION_YAW_PERIOD_MS=100;
static void send_beta_motion(N::MotionSender& sender,uint64_t& sequence,unsigned ms,uint64_t now,
        unsigned pre_ms,double wheel_kmh,bool send_reverse,bool reverse,
        const FixtureMotionRetryObserver* observer=0,bool skip_wheels=false) {
    for(unsigned kind=1;kind<=3;++kind) {
        if(skip_wheels && kind==N::WHEELS)continue;
        if(kind==N::YAW && ms%BETA_MOTION_YAW_PERIOD_MS)continue;
        // Before the session: 10 Hz, every event excluded.
        if(ms<pre_ms && ms%100)continue;
        if(kind==N::REVERSE && !send_reverse)continue;
        N::RawEvent r=N::RawEvent();r.kind=static_cast<N::SensorKind>(kind);
        r.epoch=1;r.receive_seq=++sequence;r.received_ns=now;r.count=1;r.reverse=reverse?1:0;
        if(ms<pre_ms)r.source_mono_ms=1;
        // The BETA yaw zero is 2048 (straight); the MODEL keeps its own.
        for(unsigned i=0;i<4;++i)r.raw[i]=kind==N::WHEELS?uint16_t(lround(wheel_kmh*100+10000)):2048;
        if(!send_fixture_motion(sender,r,observer)) { fprintf(stderr,"motion send failed at %u errno=%d\n",ms,errno);assert(0); }
    }
}

enum DrainPhase { WAITING_FOR_EAGAIN, QUEUE_FULL, TWO_SLOTS_FREE };

struct MotionBackpressure {
    N::MotionReceiver& receiver;
    std::atomic<DrainPhase> phase;
    N::RawEvent blocked;
    uint64_t fill_ns;
};

static void wait_for_phase(const MotionBackpressure& probe,DrainPhase expected) {
    const uint64_t deadline=clock_ns(0)+1000000000ULL;
    while(probe.phase.load()<expected) {
        assert(clock_ns(0)<deadline);
        until(clock_ns(0)+1000000ULL);
    }
}

static void motion_backpressure(bool token_case) {
    const char* path=token_case?"token":"beta";
    char name[80];
    snprintf(name,sizeof name,"mx5dr.worker.beta.backpressure.%s.%ld",path,long(getpid()));
    N::MotionReceiver receiver;
    N::MotionSender sender;
    assert(receiver.open_channel(name) && sender.open_channel(name));

    N::RawEvent filler=N::RawEvent();
    filler.kind=N::WHEELS;filler.epoch=1;filler.count=1;filler.raw[0]=12000;
    filler.received_ns=clock_ns(0);
    for(filler.receive_seq=1;filler.receive_seq<=10000 && sender.send_event(filler);++filler.receive_seq) {}
    assert(filler.receive_seq>2 && filler.receive_seq<=10000 && errno==EAGAIN);
    printf("motion fixture %s queue full: queued=%llu errno=%d\n",
           path,(unsigned long long)(filler.receive_seq-1),errno);

    MotionBackpressure probe{receiver,ATOMIC_VAR_INIT(WAITING_FOR_EAGAIN),N::RawEvent(),filler.received_ns};
    pthread_t drainer;
    assert(!pthread_create(&drainer,0,[](void* context)->void* {
        MotionBackpressure& p=*static_cast<MotionBackpressure*>(context);
        wait_for_phase(p,QUEUE_FULL);
        for(uint64_t seq=1;seq<=2;++seq) {
            N::RawEvent first;
            assert(p.receiver.receive(&first)==N::CHANNEL_EVENT);
            assert(first.receive_seq==seq && first.received_ns==p.fill_ns && first.raw[0]==12000);
        }
        p.phase.store(TWO_SLOTS_FREE);
        return 0;
    },&probe));
    const FixtureMotionRetryObserver observer{[](const N::RawEvent& raw,void* context) {
        MotionBackpressure& p=*static_cast<MotionBackpressure*>(context);
        if(p.phase.load()!=WAITING_FOR_EAGAIN)return;
        p.blocked=raw;
        p.phase.store(QUEUE_FULL);
        // Free both slots before retry, so a duplicate can reach the queue.
        wait_for_phase(p,TWO_SLOTS_FREE);
    },&probe};
    uint64_t seq=filler.receive_seq-1;
    if(token_case)send_token_motion(sender,seq,20,"g3_idle",&observer);
    else send_beta_motion(sender,seq,20,clock_ns(0),0,36,false,false,&observer);
    assert(!pthread_join(drainer,0));
    assert(seq==filler.receive_seq && probe.blocked.receive_seq==seq);
    for(uint64_t queued=3;queued<=seq;++queued) {
        const bool last=queued==seq;
        N::RawEvent received;
        assert(receiver.receive(&received)==N::CHANNEL_EVENT);
        assert(received.receive_seq==queued &&
               received.received_ns==(last?probe.blocked.received_ns:filler.received_ns) &&
               received.raw[0]==(last?(token_case?10000:13600):12000));
    }
    N::RawEvent extra;
    assert(receiver.receive(&extra)==N::CHANNEL_EMPTY);
    printf("motion fixture %s delivered the original datagram exactly once\n",path);
}

// ---- authored OEM endpoint ------------------------------------------------
static uint8_t sent[48];
static uint32_t sent_type,sent_calls;
static int32_t fail_next_replaced; // result for the next replaced send (0 = success)
static bool replaced_payload(const uint8_t* p);
static uint8_t current_original[48];
static int32_t next_send(void*,A::VehicleData* d) {
    ++sent_calls;sent_type=d?d->type:0;
    if(d && d->payload && d->length==48)memcpy(sent,d->payload,48);
    if(d && d->type==1 && fail_next_replaced && memcmp(sent,current_original,48)) {
        const int32_t r=fail_next_replaced;fail_next_replaced=0;errno=EIO;return r;
    }
    return 0;
}
static uint64_t request_id;
// Stands in for the OEM request/reply observation of this POSITION (the
// product request reader needs the real OEM request hooks).
static mx5::runtime::request_trace::Result authored_request(const void*,
        mx5::runtime::request_trace::Trace* t,void*) {
    *t=mx5::runtime::request_trace::Trace();
    const bus_fixture::B::Snapshot bus=A::read_bus_connection(&bus_fixture::handles[0]);
    t->request.id=++request_id;t->request.epoch=1;t->worker=t->request;
    t->issue.session_context=A::read_issue_session();
    t->issue.observed_ns=t->reply.observed_ns=clock_ns(0);
    t->issue.connection=t->reply.connection=bus;
    if(bus.result==bus_fixture::B::CONNECTED)t->issue.known=mx5::runtime::request_trace::ISSUE_BUS_LIFETIME;
    t->issue.bus_lifetime=bus.lifetime;
    return mx5::runtime::request_trace::OK;
}

static void put32(uint8_t* p,uint32_t v) { for(unsigned i=0;i<4;++i)p[i]=uint8_t(v>>(8*i)); }
static void put64(uint8_t* p,uint64_t v) { put32(p,uint32_t(v));put32(p+4,uint32_t(v>>32)); }
static void putd(uint8_t* p,double v) { uint64_t b;memcpy(&b,&v,8);put64(p,b); }
static uint32_t get32(const uint8_t* p) { return p[0]|(p[1]<<8)|(p[2]<<16)|(uint32_t(p[3])<<24); }

struct Call { unsigned ms;int mode;bool replaced,overlay;int32_t result;uint32_t accuracy_e3,speed_e3;bool bearing;uint32_t bearing_e6;
              uint64_t sent_ns;uint8_t sent_bytes[48];
              // Stale speed check (validation/STALE_SPEED_2026-11-25.md): a
              // speed-only send of a mode-0 (choice 8) or FIX (choice 7) call.
              bool loss_speed,stale_speed;
              // GPS lag shift: how far north the coordinates left from the
              // stock ones (0: not moved); sent_bytes holds what left.
              double shift_m; };
static std::vector<Call> calls;
// GPS lag shift (validation/GPS_LAG_SHIFT_2026-12-11.md). Only the scenario
// gps_lag runs with it (the product default); every other scenario runs with
// the owner marker gpslag-off.
static bool lag_shift_on=false;
static int manager;
static double kmh=36;
static void* storage_a=&manager;
static int storage_b_object;
static void* storage=storage_a;
// g3_park: the car parks; fixes keep this latitude (and report 0 km/h).
static int frozen_ms=-1;
// g3_send scenarios (validation/G3_SEND_2026-10-13.md): parked until
// drive_from_ms, then the wheels and the fixes report kmh and every fix
// reports fix_course, while the fix position stays where the car parked (a
// held GPS position): BETA's policy M (a 3 m chord) never accepts a course,
// so the window must end by its own stock trust/conflict rule.
static int drive_from_ms=-1;
static double fix_course=0.0;
static double latitude(unsigned ms) {
    if(drive_from_ms>=0)return 35.0;
    return 35+kmh/3.6*((frozen_ms>=0?unsigned(frozen_ms):ms)/1000.0)/111320;
}
static double fix_kmh(unsigned ms) {
    if(drive_from_ms>=0)return ms>=unsigned(drive_from_ms)?kmh:0.0;
    return frozen_ms>=0?0.0:kmh;
}
// G3 store latency injection: the store thread's fsync step blocks 3 s
// (g3_fsync_hook runs inside the step, between its gates).
// Only the fsync write of a stop of >= 60 s runs the hook (a 15-60 s stop is
// written without fsync, third review).
static std::atomic<int> hook_active(0);
static std::atomic<int> hook_calls(0);
static thread_local bool expect_store_fsync;
static void slow_fsync() {
    hook_calls.fetch_add(1);hook_active.store(1);
    struct timespec t={3,0};nanosleep(&t,0);
    expect_store_fsync=true;
    hook_active.store(0);
}
// Hold the real fsync step until the worker handles stop or audit fault.
// The driver advances the authored clock while this hold is in place.
static pthread_mutex_t fsync_mutex=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fsync_released=PTHREAD_COND_INITIALIZER;
static bool release_fsync;
static std::atomic<unsigned> completed_store_fsyncs(0);
extern "C" int __real_fsync(int);
// g3_after_save_fault: every fsync fails once the capture stop closed the
// observation queue, so the journal cannot be closed durably.
static std::atomic<int> fail_closed_fsync(0);
extern "C" int __wrap_fsync(int fd) {
    if(fail_closed_fsync.load() && queue.closed()) { errno=EIO;return -1; }
    const int result=__real_fsync(fd);
    if(expect_store_fsync) {
        expect_store_fsync=false;
        if(!result)++completed_store_fsyncs;
    }
    return result;
}
static void hold_g3_fsync() {
    assert(!pthread_mutex_lock(&fsync_mutex));
    hook_calls.fetch_add(1);
    hook_active.store(1);
    while(!release_fsync)assert(!pthread_cond_wait(&fsync_released,&fsync_mutex));
    expect_store_fsync=true;
    hook_active.store(0);
    assert(!pthread_mutex_unlock(&fsync_mutex));
}
static void release_g3_fsync() {
    assert(!pthread_mutex_lock(&fsync_mutex));
    release_fsync=true;
    assert(!pthread_cond_signal(&fsync_released));
    assert(!pthread_mutex_unlock(&fsync_mutex));
}
static void wait_g3_store(bool allow_held) {
    const uint64_t start=fixture_sender_clock_ns();
    while(g3_mailbox.pending.load() && (!allow_held || !hook_active.load())) {
        assert(fixture_sender_clock_ns()-start<15000000000ULL &&
               "stepped G3 store did not complete or enter the held fsync");
        usleep(1000);
    }
}
// S125k (test-side): when a hold_fsync drive misses the held fsync, print its
// own G3 journal rows plus the RAW window rows (the strict
// idle-rule gates the tick evaluates) to stderr so the failure names the event
// that did not happen and the authored step it was late for.
static void dump_g3_rows(const std::string& logs) {
    for(int k=0;k<3;++k) {
        std::ifstream f(logs+"/trace."+char('0'+k)+".jsonl");
        if(!f)continue;
        std::string l;
        while(std::getline(f,l))
            if(l.find("\"kind\":\"g3_")!=std::string::npos ||
               l.find("\"kind\":\"raw_window\"")!=std::string::npos)
                fprintf(stderr,"g3row trace.%d %s\n",k,l.c_str());
    }
}

// Measure each request only from its own authored bound until its deadline.
// The 600 ms margin is conservative: the longest scheduler wait in 80
// archived healthy runs was 194.3 ms over the entire parked-to-end window.
struct G3RequestDeadline {
    const unsigned open_ms;
    const char* const name;
    PT::ProcessScheduler begin;
    bool late=false;

    G3RequestDeadline(unsigned open,const char* label):open_ms(open),name(label) {}
    void start(unsigned ms) {
        if(PT::lane_enabled() && ms==open_ms)begin.sample();
    }
    bool interrupted(const char* what) const {
        PT::ProcessScheduler end;
        end.sample();
        const uint64_t queued=end.wait_since(begin);
        const bool suspended=begin.continued!=end.continued;
        const bool missing=!begin.readable || !end.readable;
        const bool disturbed=suspended || missing || queued>600000000ULL;
        fprintf(stderr,"PHYSICAL %s g3 %s runq_ms=%.1f limit_ms=600 suspended=%d schedstat_missing=%d\n",
                disturbed?"interrupted":"judged",what,queued/1e6,suspended,missing);
        return disturbed;
    }
    void check(unsigned ms,bool seen,const char* block) {
        // Healthy requests were observed within 180 authored ms in 80 runs.
        if(ms!=open_ms+2000 || seen)return;
        late=true;
        fprintf(stderr,"%s ms=%u blk=%s\n",name,ms,block?block:"-");
        if(PT::lane_enabled())
            assert(interrupted(name) && "G3 store request missed its lane bound");
    }
};

static bool g3_scenario(const std::string& s) {
    return s=="g3_park" || s=="g3_cancel" || s=="g3_move" || s=="g3_stop" || s=="g3_fault" || s=="g3_garage";
}
// Lazy previous-product-boot token (validation/G3_GARAGE_EXIT_FIX_2026-10-17.md
// "fourth fix"), garage carry on, no POSITION at all (no AA, no GPS):
// g3_idle: wheels exactly zero for 8 s: the token of the earlier boot stays
// (and its S record is carried) until the capture stop, which swaps it
// synchronously; g3_restart: the worker-boot file already names this boot (a
// second worker start): swapped at start, the earlier boot's record refused;
// g3_blind: no motion event at all: swapped through the store thread after
// G3_TOKEN_SILENT_NS; g3_unadmitted: the car rolls 2 m/s for 4 s but every
// wheel event carries a transport time before the session (excluded from the
// MODEL, so the pipeline and the departure mark see no motion): the raw watch
// still swaps the token ("moved"). g3_token_dir (fifth fix, review P3/P5):
// logs/g3-last-start is a directory, so every token write fails (rename
// EISDIR); the car drives 2 m/s for 4 s (admitted) and parks: the three token
// failures no longer turn the store off, the one synchronous attempt fails
// too, and the boot's own S record still lands (the next boot refuses it:
// prev unread).
// Observation end (validation/G3_OBSERVATION_END_2026-11-15.md): after the
// capture stop the worker keeps watching the wheels. g3_idle: they stay at
// zero, nothing is written and the earlier boot's token stays; g3_stop_moved:
// the car rolls 2 m/s after the stop: the observation-end token
// ("mx5g3end 1 <boot> stop_moved") replaces it.
static bool token_scenario(const std::string& s) {
    return s=="g3_idle" || s=="g3_restart" || s=="g3_blind" || s=="g3_unadmitted" || s=="g3_token_dir" ||
           s=="g3_stop_moved";
}
// Moved before the session (a late, e.g. wireless, AA session): for the
// first PRE_SESSION_MS every motion event carries a transport time before
// the session (excluded from the MODEL, as before a late session/bus
// admission) at 10 Hz and no POSITION/SEND happens; then the g3_send
// timeline follows, shifted by PRE_SESSION_MS. g3_send_premove: the car
// rolls 7.2 km/h for 1.5 s (3 m) in that time and stands at the session
// start: the carried heading is refused (moved_before_session), no bearing
// is overlaid. g3_send_prestill: it stands throughout: the window opens as
// in g3_send.
static bool pre_session_scenario(const std::string& s) { return s=="g3_send_premove" || s=="g3_send_prestill"; }
static const unsigned PRE_SESSION_MS=3000;
static bool g3_nofix_scenario(const std::string& s) {
    return s=="g3_send_nofix" || s=="g3_send_nofix_abort" || s=="g3_send_nofix_late" ||
           s=="g3_send_nofix_stale";
}
static bool g3_send_scenario(const std::string& s) {
    return s=="g3_send" || s=="g3_send_conflict" || s=="g3_send_off" || s=="g3_send_abort" ||
           s=="g3_send_fence" || g3_nofix_scenario(s) || pre_session_scenario(s);
}
static bool replaced_overlay(const uint8_t* original);
// One OEM position callback: POSITION enter, one LOCATION send, leave.
// stored: the boot-time no-fix value (mode 1, utc 0, fixed coordinates,
// 335 deg, 4 km/h, HDOP 4.4 -> accuracy 8.8 m), as observed on 2026-10-05.
static bool oem_call(unsigned ms,int mode,bool stored=false,bool mismatched_location=false) {
    uint8_t position[72];memset(position,0,sizeof position);
    const double lat=stored?35.0:latitude(ms);
    put32(position,uint32_t(mode));put64(position+8,stored?0:1700000000ULL+ms/1000);
    putd(position+16,lat);putd(position+24,135.0);put32(position+32,30);
    putd(position+40,stored?335.0:fix_course);putd(position+48,stored?4.0:fix_kmh(ms));
    putd(position+56,stored?4.4:mode?1.0:99.0);putd(position+64,stored?9.7:mode?1.0:99.0);
    uint8_t original[48];
    for(unsigned i=0;i<48;++i)original[i]=uint8_t(0xA0+i);
    original[16]=0;original[32]=1;original[40]=1;put64(original,1700000000000ULL+ms);
    // The LOCATION carries this POSITION's coordinates (MakeLocation).
    put32(original+8,uint32_t(int32_t(lround(lat*1e7))));put32(original+12,1350000000u);
    if(stored) { original[16]=1;put32(original+20,8800);put32(original+36,1111);put32(original+44,335000000); }
    if(mismatched_location)put32(original+8,get32(original+8)+5);
    memcpy(current_original,original,48);
    A::VehicleData data={1,original,48};
    A::position_enter(&manager,position);
    const int32_t result=A::send_vehicle_data(storage,&data);
    A::position_leave();
    assert(sent_type==1);
    // GPS lag shift: a stock position may leave with only its coordinates
    // (8..15) moved to where the car is now. That move is judged on its own
    // (Call::shift_m); the stock coordinates are put back here so that the
    // checks below, written before the shift, judge the rest of the send. A
    // dead-reckoned replacement (it sets hasAccuracy, 16) is not such a send.
    uint8_t left[48];memcpy(left,sent,48);
    double shift_m=0;
    if(memcmp(sent+8,original+8,8) && sent[16]==original[16] && !memcmp(sent+20,original+20,4)) {
        assert(lag_shift_on && !stored);
        // The fixes head north: the move is along the meridian (a few cm of
        // yaw noise aside).
        assert(abs(int32_t(get32(sent+12))-int32_t(get32(original+12)))<=20);
        shift_m=(int32_t(get32(sent+8))-int32_t(get32(original+8)))/1e7*111320.0;
        memcpy(sent+8,original+8,8);
    }
    bool replaced=memcmp(sent,original,48)!=0;
    const bool overlay=replaced && stored;
    // Only hasSpeed (32) and speed (36..39) changed on a non-stored call: the
    // first mode-0 speed (choice 8) or the stale FIX speed (choice 7).
    bool speed_only=replaced && !stored;
    for(unsigned i=0;i<48 && speed_only;++i)if(i!=32 && !(i>=36 && i<40) && sent[i]!=original[i])speed_only=false;
    if(speed_only)assert(sent[32]==1);
    const bool loss_speed=speed_only && mode==0, stale_speed=speed_only && mode!=0;
    if(speed_only)replaced=false;
    // Bearing (40, 44..47); a stored LOCATION can also carry wheel speed.
    const bool stored_bearing=overlay && (sent[40]!=original[40] || memcmp(sent+44,original+44,4)!=0);
    bool bearing=replaced && !stored && mode!=0;
    for(unsigned i=0;i<48 && bearing;++i)if(i!=40 && !(i>=44 && i<48) && sent[i]!=original[i])bearing=false;
    if(replaced && !stored && mode!=0)assert(bearing && sent[40]==1);
    Call c={ms,mode,replaced && !overlay && !bearing,overlay,result,get32(sent+20),get32(sent+36),bearing || stored_bearing,get32(sent+44),
            clock_ns(0),{0},loss_speed,stale_speed,shift_m};
    memcpy(c.sent_bytes,left,48);
    calls.push_back(c);
    if(speed_only)return false;   // not a DR replacement (counted through calls[].loss_speed)
    if(bearing)return true;
    if(stored_bearing) {
        assert(sent[32]==1 && sent[40]==1);
        for(unsigned i=0;i<48;++i)
            if(i!=32 && i!=40 && !(i>=36 && i<40) && !(i>=44 && i<48))assert(sent[i]==original[i]);
    } else if(overlay)assert(replaced_overlay(original));
    else if(replaced) {
        // Never on a non-mode-0 call; copy-then-overwrite keeps 0..7, 24..31.
        assert(mode==0);
        assert(replaced_payload(original));
    }
    return replaced;
}
// Speed overlay: only hasSpeed (32) and speed (36..39) differ.
static bool replaced_overlay(const uint8_t* original) {
    for(unsigned i=0;i<48;++i)if(i!=32 && !(i>=36 && i<40) && sent[i]!=original[i])return false;
    return sent[32]==1;
}
static bool replaced_payload(const uint8_t* original) {
    for(unsigned i=0;i<8;++i)if(sent[i]!=original[i])return false;
    for(unsigned i=24;i<32;++i)if(sent[i]!=original[i])return false;
    const uint32_t accuracy=get32(sent+20);
    return sent[16]==1 && accuracy>=1 && accuracy<=40000 && sent[32]==1;
}

struct Rows {
    std::vector<std::string> lines;
    std::vector<std::string> transitions; // "FROM>TO:reason"
    unsigned hold_set,hold_cleared,storage_rows,summaries,boot_beta_ok,replaced_rows,replaced_bad_mode;
    unsigned overlay_rows,overlay_summary;
    unsigned loss_rows,loss_first_rows;   // choice-8 send rows; send rows with "loss_first"
};
static std::string field(const std::string& line,const char* name) {
    const std::string key=std::string("\"")+name+"\":\"";
    const size_t at=line.find(key);if(at==std::string::npos)return "";
    const size_t end=line.find('"',at+key.size());return line.substr(at+key.size(),end-at-key.size());
}
static Rows read_rows(const std::string& logs) {
    Rows r=Rows();
    std::ifstream f((logs+"/trace.0.jsonl").c_str());std::string line;
    while(std::getline(f,line)) {
        r.lines.push_back(line);
        if(line.find("\"kind\":\"beta_state\"")!=std::string::npos) {
            assert(line.find("\"assist_ready\":false")!=std::string::npos);
            r.transitions.push_back(field(line,"from")+">"+field(line,"to")+":"+field(line,"reason"));
        }
        if(line.find("\"kind\":\"beta_hold\"")!=std::string::npos) {
            if(field(line,"event")=="hold_set")++r.hold_set;else ++r.hold_cleared;
        }
        if(line.find("\"kind\":\"beta_session_storage\"")!=std::string::npos)++r.storage_rows;
        if(line.find("\"kind\":\"beta_summary\"")!=std::string::npos) {
            ++r.summaries;
            if(line.find("\"speed_overlay_sends\":0,")==std::string::npos &&
               line.find("\"speed_overlay_sends\":")!=std::string::npos)++r.overlay_summary;
        }
        if(line.find("\"kind\":\"send\"")!=std::string::npos && line.find("\"choice\":4,")!=std::string::npos)
            ++r.overlay_rows;
        if(line.find("\"kind\":\"send\"")!=std::string::npos && line.find("\"choice\":8,")!=std::string::npos)
            ++r.loss_rows;
        if(line.find("\"kind\":\"send\"")!=std::string::npos && line.find("\"loss_first\":true")!=std::string::npos)
            ++r.loss_first_rows;
        if(line.find("\"kind\":\"boot\"")!=std::string::npos &&
           line.find("\"beta\":{\"mode\":\"BETA\",\"enabled\":true,\"reason\":\"adapter_opt_in\","
                     "\"session_fence\":\"declined_send_storage_counter\"}")!=std::string::npos &&
           line.find("\"session_hooks\":\"declined_third_party_interposer\"")!=std::string::npos &&
           line.find("\"assist_ready\":false")!=std::string::npos)++r.boot_beta_ok;
        if(line.find("\"kind\":\"send\"")!=std::string::npos && line.find("\"choice\":3,")!=std::string::npos) {
            ++r.replaced_rows;
            if(line.find("\"mode\":0,")==std::string::npos)++r.replaced_bad_mode;
        }
    }
    return r;
}
static bool has_text(const std::string& s,const char* t) { return s.find(t)!=std::string::npos; }
// The mailbox publishes completion before the worker collects and journals it.
static bool park_rewrite_written(const std::string& logs,uint64_t parked_at) {
    std::ifstream trace((logs+"/trace.0.jsonl").c_str());
    std::string line;
    while(std::getline(trace,line)) {
        if(trace.eof())break; // Retry a partial last row on the next fix.
        if(!has_text(line,"\"kind\":\"g3_store\"") || !has_text(line,"\"event\":\"written\",\"seq\":2,"))continue;
        const size_t at=line.find("\"start_ns\":");
        assert(at!=std::string::npos);
        const uint64_t began=strtoull(line.c_str()+at+11,0,10);
        const bool off=has_text(line,"\"off\":1"),sync=has_text(line,"\"sync\":1,");
        fprintf(stderr,"g3_park: seq=2 sync=%d ignition_off=%d parked_ms=%.1f\n",
                int(sync),int(off),(double(began)-double(parked_at))/1e6);
        assert(sync && !off && began>=parked_at+60000000000ULL && "expected the 60 s parked rewrite");
        return true;
    }
    return false;
}
// A wheel scale store line (validation/WHEEL_SCALE_2026-12-11.md 2.3),
// built here without the product encoder: the body, then its g3_crc32 in hex8.
static std::string ws_store_line(const char* body) {
    char crc[16];
    snprintf(crc,sizeof crc," %08lx\n",(unsigned long)mx5::runtime::g3_crc32(body,strlen(body)));
    return std::string(body)+crc;
}
static std::string read_file(const std::string& path) {
    std::ifstream f(path.c_str(),std::ios::binary);std::stringstream s;s<<f.rdbuf();return s.str();
}
static bool has(const Rows& r,const char* t) {
    for(size_t i=0;i<r.transitions.size();++i)if(r.transitions[i]==t)return true;
    return false;
}
static bool ordered(const Rows& r,const std::vector<std::string>& expected) {
    size_t at=0;
    for(size_t i=0;i<r.transitions.size() && at<expected.size();++i)
        if(r.transitions[i]==expected[at])++at;
    return at==expected.size();
}
static bool wait_worker_ready(const std::string& logs) {
    // The worker records ARMED before its first MODEL session update.
    const uint64_t deadline=fixture_sender_clock_ns()+30000000000ULL;
    while(fixture_sender_clock_ns()<deadline) {
        std::ifstream f((logs+"/trace.0.jsonl").c_str());
        std::string line;
        bool boot=false,armed=false,session=false;
        while(std::getline(f,line)) {
            if(has_text(line,"\"kind\":\"shadow_boot\",\"active\":true"))boot=true;
            if(has_text(line,"\"kind\":\"beta_state\",\"mono_ns\"") &&
               has_text(line,"\"to\":\"ARMED\",\"reason\":\"enabled\""))armed=true;
            if(has_text(line,"\"kind\":\"shadow_session\"") &&
               has_text(line,"\"input_available\":true") &&
               has_text(line,"\"result\":\"unobserved\""))session=true;
            if(boot && armed && session)return true;
        }
        usleep(10000);
    }
    return false;
}

// g3_cancel / g3_garage (validation/G3_GARAGE_EXIT_FIX_2026-10-17.md, third
// fix round): the worker's beta_summary rows came at most 1.6 s apart. This is a
// wall-clock assertion about the journal writer and worker threads getting
// CPU; each scenario failed it once in a heavily loaded host run (5 of 5
// passed on a quiet host). The threshold is unchanged; a failure here alone
// is reported with the host load and the run exits 77 at the end (after
// every logic assertion of the scenario passed), and
// tests/runtime/run_worker_beta_timing.sh retries it at most 2 more times
// and logs each retry (as tests/run_arm_timing.sh does on ARM).
static bool lag_check(const std::string& scenario,uint64_t max_summary_gap) {
    if(max_summary_gap<1600000000ULL)return false;
    char load[64]="-";
    FILE* f=fopen("/proc/loadavg","r");
    if(f) { if(!fgets(load,sizeof load,f))strcpy(load,"-");fclose(f); }
    load[strcspn(load,"\n")]=0;
    printf("%s: timing check failed: max_summary_gap_ms=%llu (limit 1600) loadavg=%s\n",scenario.c_str(),
           (unsigned long long)(max_summary_gap/1000000ULL),load);
    return true;
}
static bool timing_inconclusive=false;
int main(int argc,char** argv) {
    setvbuf(stdout,0,_IOLBF,0);   // a failing assert must not lose the scenario's result line
    assert(argc==2);
    if(!strcmp(argv[1],"motion_backpressure")) {
        motion_backpressure(false);motion_backpressure(true);return 0;
    }
    // main_no_reverse (rule F, validation/REVERSE_GATE_ASSUMED_FORWARD_2026-10-11.md):
    // the main scenario without any REVERSE message; BETA seeds from the
    // assumed forward state and journals the assumption before the seed.
    const bool no_reverse=std::string(argv[1])=="main_no_reverse";
    // budget_cap_off (validation/TUNNEL_REPORT_CAP_2026-10-12.md): the budget
    // scenario with the owner marker acc-cap-off (beta.12 numbers, 40 m).
    const bool cap_off=std::string(argv[1])=="budget_cap_off";
    // budget_stale_diag (validation/V1_A_PRODUCT_HARDENING_2026-10-18.md): the
    // budget scenario with a stale menu 9 marker 'diag' holding exactly "on\n"
    // (the old ON value). The diagnostic arms are removed: the runtime ignores
    // the file silently (no diag_boot/diag_episode row, no "diag" send field,
    // the product 25 m ceiling on every replaced send).
    const bool stale_diag=std::string(argv[1])=="budget_stale_diag";
    // gps_lag (validation/GPS_LAG_SHIFT_2026-12-11.md): the main drive at the
    // product default, the GPS lag shift on. Every check of main holds (the
    // stock coordinates are put back in oem_call), and the moved sends, their
    // journal rows and the counters are checked on top. Every other scenario
    // runs with the owner marker gpslag-off and must see no moved send, so
    // the marker gives the sends of the time before the shift.
    // This fixture has no LDS, so nothing marks its course as present, and a
    // course of exactly 0 is then no course to the shift (an empty course
    // reads 0): the drive of gps_lag reports a course a hair off north.
    const bool lag_on=std::string(argv[1])=="gps_lag";
    lag_shift_on=lag_on;
    if(lag_on)fix_course=0.01;
    // wheel_scale (validation/WHEEL_SCALE_2026-12-11.md): the main drive with
    // the wheel scale learner on (the product default) and the store of an
    // earlier boot (k 1.004, 3 writes). The drive closes no block and never
    // stops: every BETA speed is the wheel speed times 1.004 and the store
    // stays as it was. ws_park: the g3_park drive with the owner marker g3-off
    // (only the wheel scale store writes) and a learned state not stored yet
    // (test seam MX5DR_TEST_WHEEL_SCALE_DIRTY): the first write once the
    // wheels are 0 for 5 s and BETA no longer replaces, without fsync, and
    // the fsync rewrite when the stop reaches 60 s. ws_g3 (ruling T4-b): the
    // same with G3 on, so both stores want writes in the same windows of the
    // one-slot mailbox; every write ends with its own owner's result row.
    // Every other scenario except gps_lag (the product default) runs with the
    // owner marker wheelscale-off: factor 1, no wheel_scale row.
    const bool ws_drive=std::string(argv[1])=="wheel_scale";
    const bool ws_park=std::string(argv[1])=="ws_park",ws_g3=std::string(argv[1])=="ws_g3";
    const bool ws_on=ws_drive || ws_park || ws_g3 || lag_on;
    // g3_after_save (validation/G3_AFTER_SAVE_LOGS_2026-12-11.md): the
    // g3_garage drive, whose capture stop comes 5 s after the car drove off
    // its parked record (departure mark on disk, this boot's token: the next
    // boot would refuse the record as moving_at_end). Every check of
    // g3_garage up to the stop holds. After the stop the car drives on for
    // 2.5 s through a turn and then stands: the worker follows the heading
    // in the raw yaw stream and stores it once the car stood for 5 s and the
    // standstill gave G3_STOP_ZERO_MIN_SAMPLES yaw samples (10 s here: this
    // fixture's yaw stream has 10 samples a second).
    // g3_after_save_fault (review P1): the same drive, but the journal fails
    // while the capture closes (no capture.done). The observation must end
    // with the end token and the watch must store nothing afterwards, though
    // the car turns and parks exactly as in g3_after_save.
    const bool after_save_fault=std::string(argv[1])=="g3_after_save_fault";
    const bool after_save=std::string(argv[1])=="g3_after_save" || after_save_fault;
    if(after_save_fault)fail_closed_fsync.store(1);
    // tunnel_row (2026-12-13): the product's persistent profile with a tunnel
    // of the map on the road. The drive of silence up to its GPS loss (the
    // loss call is the last POSITION/SEND), 180 ms of motion, then SAVE LOGS:
    // the map check ran after the worker's last copy of the outage, and its
    // tunnel_map row must still be in the trace before capture_end.
    const bool tunnel_row=std::string(argv[1])=="tunnel_row";
    const std::string scenario=tunnel_row?std::string("silence"):
                               (no_reverse||lag_on||ws_drive)?std::string("main"):
                               (ws_park||ws_g3)?std::string("g3_park"):
                               (cap_off||stale_diag)?std::string("budget"):
                               after_save?std::string("g3_garage"):std::string(argv[1]);
    assert(scenario=="main"||scenario=="silence"||scenario=="disable"||scenario=="budget"||
           scenario=="fault"||scenario=="no_anchor"||scenario=="nofix"||scenario=="withdrawn_class"||
           scenario=="nofix_rearm"||scenario=="cadence_gap"||scenario=="cadence_gap_speed"||
           scenario=="cadence_gap_resume"||scenario=="cadence_gap_resume_storage"||
           scenario=="contradict"||scenario=="reverse_reset"||scenario=="reverse_reset_nogap"||
           g3_scenario(scenario)||g3_send_scenario(scenario)||token_scenario(scenario));
    // reverse_reset / reverse_reset_nogap (study codex-20261126/s116 and
    // s116b, reviews v116s/v116h): the car reports REVERSE and keeps
    // reversing with GPS good. reverse_reset authors a 520 ms motion gap
    // (26 empty steps): the pipeline must reset with MISSING_SENSOR inside
    // that gap and, after the inputs resume without a new REVERSE message,
    // must not fall back to an assumed-forward seed (no assumed_forward row,
    // no rev_assumed anchor, the gate keeps refusing every fix). The nogap
    // control drives the same timeline without the gap and must see no
    // reset row at all, so a gap that stops producing the reset fails the
    // reset-row assertion instead of passing silently.
    const bool reset_scenario=scenario=="reverse_reset"||scenario=="reverse_reset_nogap";
    // contradict (rule F v3): no REVERSE message at boot (the BETA seed comes
    // from the assumed forward state), GPS lost from t 3.2 s (ENGAGED), then a
    // real reverse 1 at t 4.4 s: the episode is withdrawn for the contradiction
    // (journal: contradicted row, then the transition) and no replaced send
    // may use the old seed after the contradicted row.
    const bool contradict=scenario=="contradict";
    // G3 (validation/G3_RECORD_ONLY_2026-10-11.md): the parked store write
    // takes 3 s inside its fsync step on its own thread. g3_cancel: the GPS
    // is lost during it (cancel before the rename); g3_stop: the capture
    // stops during it (stop flag before the rename, no wait).
    measure_stop=scenario=="g3_stop";
    hold_fsync=measure_stop || scenario=="g3_fault";
    if(!token_scenario(scenario) && (!g3_scenario(scenario) || hold_fsync))PT::observe_suspension();
    if(measure_stop)stop_driver_clock.bind(true);
    if(hold_fsync)g3_fsync_hook=hold_g3_fsync;
    else if(g3_scenario(scenario))g3_fsync_hook=slow_fsync;
    // The post-stop wheel watch ends with the test (the product: power-off).
    // (g3_after_save: after the standstill record is due.)
    g3_after_stop_limit_ns=after_save?20000000000ULL:2500000000ULL;
    alarm(after_save?200:measure_stop?300:scenario=="budget"?80:(scenario=="main"||reset_scenario)?80:
          g3_scenario(scenario)?150:60);
    if(scenario=="budget")kmh=59;
    char root[]="/tmp/mx5dr-worker-beta-XXXXXX";assert(mkdtemp(root));
    const std::string logs=std::string(root)+"/logs";
    assert(!mkdir(logs.c_str(),0700));
    if(cap_off) { const int fd=open((std::string(root)+"/acc-cap-off").c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);assert(fd>=0);close(fd); }
    // The tunnel map of this boot as the shadow_boot row records it: no file
    // (every other scenario), the owner marker, an unusable file, and a usable
    // one (one 800 m chain at 0 N 0 E, far from every drive here: no lock;
    // tunnel_row: the chain runs north from 100 m into the drive, so the last
    // fix before the loss, 110 m in, is 10 m past its portal).
    const char* tunnel_want=",\"tunnel_map\":\"missing\",\"vim_side_channel\":";
    if(cap_off) {
        const int fd=open((std::string(root)+"/"+mx5::runtime::TUNNEL_MAP_OFF_NAME).c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
        assert(fd>=0);close(fd);
        tunnel_want=",\"tunnel_map\":\"off\",\"vim_side_channel\":";
    } else if(scenario=="nofix" || scenario=="silence") {
        const bool usable=scenario=="silence";
        const float length=800.0f;
        const uint32_t head[4]={2,1,2,0},first=0,reserved=0;
        const uint16_t count_flags[2]={2,1};
        const int32_t lat0=tunnel_row?350008983:0,lon0=tunnel_row?1350000000:0;
        const int32_t bounds[4]={lat0,lat0+72350,lon0,lon0},points[4]={lat0,lon0,lat0+72350,lon0};
        std::string image(usable?"MX5TUN02":"MX5TUN01");
        image.append(reinterpret_cast<const char*>(head),sizeof head);
        image.append(reinterpret_cast<const char*>(&first),4);
        image.append(reinterpret_cast<const char*>(count_flags),4);
        image.append(reinterpret_cast<const char*>(&length),4);
        image.append(reinterpret_cast<const char*>(bounds),sizeof bounds);
        image.append(reinterpret_cast<const char*>(&reserved),4);
        image.append(reinterpret_cast<const char*>(points),sizeof points);
        const int fd=open((std::string(root)+"/tunnels-v1.bin").c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
        assert(fd>=0 && write(fd,image.data(),image.size())==ssize_t(image.size()));close(fd);
        tunnel_want=usable?",\"tunnel_map\":\"loaded\",\"tunnel_chains\":1,\"tunnel_min_m\":800,\"vim_side_channel\":"
                          :",\"tunnel_map\":\"invalid\",\"vim_side_channel\":";
    }
    const std::string lag_marker=std::string(root)+"/"+mx5::runtime::GPS_LAG_OFF_NAME;
    if(!lag_on) { const int fd=open(lag_marker.c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);assert(fd>=0);close(fd); }
    const std::string ws_marker=std::string(root)+"/"+mx5::runtime::WHEEL_SCALE_OFF_NAME;
    if(!ws_on) { const int fd=open(ws_marker.c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);assert(fd>=0);close(fd); }
    const std::string ws_store=logs+"/"+mx5::runtime::WHEEL_SCALE_STORE_NAME;
    // k 1.004, S_G 10040.0 m, S_W 10000.0 m, 3 writes.
    const std::string ws_seed=ws_store_line("MX5WS 1 1004000 100400 100000 3");
    if(ws_drive) {
        const int fd=open(ws_store.c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
        assert(fd>=0 && write(fd,ws_seed.data(),ws_seed.size())==ssize_t(ws_seed.size()));close(fd);
    }
    if(ws_park || ws_g3)assert(!setenv("MX5DR_TEST_WHEEL_SCALE_DIRTY","10050 10000 1.005",1));
    if(ws_park) {
        const int fd=open((std::string(root)+"/"+mx5::runtime::G3_OFF_NAME).c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
        assert(fd>=0);close(fd);
    }
    if(stale_diag) {
        const int fd=open((std::string(root)+"/diag").c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
        assert(fd>=0 && write(fd,"on\n",3)==3);close(fd);
    }
    // The beta.16 store scenarios run with the garage carry switched off
    // (g3-garage-off); g3_garage runs the product default (garage on).
    const bool garage_off=g3_scenario(scenario) && scenario!="g3_garage";
    if(garage_off) {
        const int fd=open((std::string(root)+"/"+mx5::runtime::G3_GARAGE_OFF_NAME).c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
        assert(fd>=0);close(fd);
    }
    // Review P1: the previous-product-boot token of an earlier boot; the
    // worker reads it before the record (g3_store "prev") and replaces it.
    static const char PREV_TOKEN[]="mx5g3start 1 cccccccc-1111-2222-3333-444444444444\n";
    if(scenario=="g3_garage") {
        const int fd=open((logs+"/"+mx5::runtime::G3_LAST_START_NAME).c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
        assert(fd>=0 && write(fd,PREV_TOKEN,sizeof PREV_TOKEN-1)==ssize_t(sizeof PREV_TOKEN-1));close(fd);
    }
    const bool token_case=token_scenario(scenario);
    char own_boot[37];mx5::runtime::read_boot_id(own_boot);
    const bool real_boot=strlen(own_boot)==36;
    static const char EARLIER[]="cccccccc-1111-2222-3333-444444444444";
    if(token_case) {
        // The earlier boot (cccc...) drove, parked and swapped the token: its
        // garage S record (flag 7) and its token are on disk.
        mx5::runtime::G3Record r=mx5::runtime::g3_record();
        r.seq=9;strcpy(r.boot_id,EARLIER);r.state='S';
        r.flags=mx5::runtime::G3_FLAG_HEADING|mx5::runtime::G3_FLAG_POSITION|mx5::runtime::G3_FLAG_DEPART;
        r.heading_cdeg=16360;r.unc_cdeg=790;r.lat_e7=350000000;r.lon_e7=1350000000;r.pos_err_dm=50;strcpy(r.chain,"none");
        char line[mx5::runtime::G3_RECORD_MAX];const size_t n=mx5::runtime::g3_encode(r,line,sizeof line);assert(n);
        int fd=open((logs+"/"+mx5::runtime::G3_STORE_NAME).c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
        assert(fd>=0 && write(fd,line,n)==ssize_t(n));close(fd);
        if(scenario=="g3_token_dir")assert(!mkdir((logs+"/"+mx5::runtime::G3_LAST_START_NAME).c_str(),0700));
        else {
            fd=open((logs+"/"+mx5::runtime::G3_LAST_START_NAME).c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
            assert(fd>=0 && write(fd,PREV_TOKEN,sizeof PREV_TOKEN-1)==ssize_t(sizeof PREV_TOKEN-1));close(fd);
        }
        if(scenario=="g3_restart" && real_boot) {
            const std::string w=std::string("mx5g3worker 1 ")+own_boot+"\n";
            fd=open((logs+"/"+mx5::runtime::G3_WORKER_BOOT_NAME).c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
            assert(fd>=0 && write(fd,w.data(),w.size())==ssize_t(w.size()));close(fd);
        }
    }
    const bool g3_send_case=g3_send_scenario(scenario);
    const bool garage_nofix=g3_nofix_scenario(scenario);
    const bool garage_abort=scenario=="g3_send_nofix_abort";
    const unsigned garage_fix_ms=13000;
    if(g3_send_case) {
        // A parked record of an earlier boot at the start position: the
        // worker restores it CARRIED (chain none = none, wall-clock age 10 min).
        mx5::runtime::G3Record r=mx5::runtime::g3_record();
        r.seq=4;strcpy(r.boot_id,"aaaaaaaa-1111-2222-3333-444444444444");r.state='S';
        r.flags=mx5::runtime::G3_FLAG_HEADING|mx5::runtime::G3_FLAG_POSITION;
        r.heading_cdeg=scenario=="g3_send_conflict"?9000:200;r.unc_cdeg=450;
        r.lat_e7=350000000;r.lon_e7=1350000000;r.pos_err_dm=50;
        r.rt_s=mx5::runtime::g3_realtime_s()-600;strcpy(r.chain,"none");
        if(garage_nofix) {
            r.flags|=mx5::runtime::G3_FLAG_DEPART;
            r.unc_cdeg=5960;r.rt_s=0;
            const std::string token=std::string("mx5g3start 1 ")+r.boot_id+"\n";
            const int fd=open((logs+"/"+mx5::runtime::G3_LAST_START_NAME).c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
            assert(fd>=0 && write(fd,token.data(),token.size())==ssize_t(token.size()));close(fd);
        }
        char line[mx5::runtime::G3_RECORD_MAX];const size_t n=mx5::runtime::g3_encode(r,line,sizeof line);assert(n);
        const int fd=open((logs+"/"+mx5::runtime::G3_STORE_NAME).c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
        assert(fd>=0 && write(fd,line,n)==ssize_t(n));close(fd);
        if(scenario=="g3_send_off") {
            const int m=open((std::string(root)+"/"+mx5::runtime::G3_OFF_NAME).c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);
            assert(m>=0);close(m);
        }
        drive_from_ms=6000+(pre_session_scenario(scenario)?PRE_SESSION_MS:0);fix_course=0.0;
    }
    // Startup-only fixture injection, as loader_enabled()/bootstrap set them.
    config.mode=5;config.valid=true;config.max_log_bytes=41943040;config.max_log_files=1;
    // g3_send scenarios: the product's persistent profile (writer thread, quiet filter).
    if(g3_send_case || tunnel_row)config.log_profile=mx5::runtime::LOG_PROFILE_PERSISTENT;
    hook_installed=true;boot_result="ok";
    install_report.sessions_declined=true;install_report.declined_stage=3;
    A::Options options=product_options();
    // The product options for mode 5: counted send-session reader, BETA
    // opt-in with its event hook, qualified ASSIST closed.
    assert(options.allow_beta && !options.allow_assist && options.beta_event==beta_event);
    // The installer accepts only the product session reader; the BETA storage
    // fence is a separate send hook (the v74 installer rejected a wrapper).
    assert(options.session_reader==A::read_send_session && options.provenance==provenance);
    assert(options.send_storage==observe_send_storage_beta);
    assert(options.sink==sink && options.clock==clock_ns && options.max_snapshot_age_ns==500000000ULL);
    // BETA_DECISIONS 3.7 regression: the v74 installer (observe_requests)
    // accepts these product options in both SHADOW and BETA.
    assert(A::install_readers_supported(options));
    config.mode=4;
    { const A::Options shadow=product_options();
      assert(A::install_readers_supported(shadow) && !shadow.allow_beta && !shadow.send_storage); }
    config.mode=5;
    options.request_reader=authored_request;
    assert(!A::install_readers_supported(options));
    // install_v74 sets this from its own decline decision (stage 3, known shim).
    assert(!options.sessions_declined);options.sessions_declined=true;
    assert(A::configure(next_send,options));
    assert(A::set_mode(A::OBSERVE));
    // Declined case: session hooks are never prepared, the reader is UNOBSERVED.
    assert(A::read_issue_session().result==S::UNOBSERVED);
    bus_fixture::prepare();
    snprintf(motion_channel,sizeof motion_channel,"mx5dr.worker.beta.%ld",(long)getpid());
    pthread_t worker_thread;assert(!pthread_create(&worker_thread,0,run,root));
    assert(wait_worker_ready(logs)); // The declined fence admits MODEL input.
    {
        // The full profile binds no VIM side channel (log-only, persistent profile only).
        std::ifstream g((logs+"/trace.0.jsonl").c_str());std::string line;bool side=false,cap=false,tunnel=false;
        while(std::getline(g,line))
            if(line.find("\"kind\":\"shadow_boot\"")!=std::string::npos) {
                if(line.find(tunnel_want)!=std::string::npos)tunnel=true;
                // (The g3_send scenarios run the persistent profile, which binds it.)
                if(line.find(",\"vim_side_channel\":\"not_persistent\"}")!=std::string::npos || g3_send_case || tunnel_row)side=true;
                // The tunnel reporting ceiling of this boot (0: acc-cap-off).
                if(line.find(cap_off?",\"acc_cap_m\":0,":",\"acc_cap_m\":25,")!=std::string::npos)cap=true;
            }
        assert(side && cap && tunnel);
    }
    assert(A::mode()==A::BETA);
    N::MotionSender sender;assert(sender.open_channel(motion_channel));uint64_t sequence=0;
    if(token_case) {
        const std::string token_file=logs+"/"+mx5::runtime::G3_LAST_START_NAME;
        const std::string earlier_token(PREV_TOKEN),own_token=std::string("mx5g3start 1 ")+own_boot+"\n";
        const unsigned end_ms=scenario=="g3_blind"?32000:scenario=="g3_token_dir"?26000:8000;
        const uint64_t start=clock_ns(0);
        std::string token_mid;
        for(unsigned ms=0;ms<=end_ms;ms+=20) {
            until(start+uint64_t(ms)*1000000ULL);
            send_token_motion(sender,sequence,ms,scenario);
        }
        { std::ifstream tf(token_file.c_str());std::stringstream b;b<<tf.rdbuf();token_mid=b.str(); }
        assert(!mkdir((logs+"/capture.stop").c_str(),0700));
        // After the stop: the wheel stream goes on (still, or 2 m/s for
        // g3_stop_moved) while the worker finishes and then watches it.
        if(scenario=="g3_idle" || scenario=="g3_stop_moved") {
            const uint64_t after=clock_ns(0);
            for(unsigned ms=0;ms<=3400;ms+=20) {
                until(after+uint64_t(ms)*1000000ULL);
                N::RawEvent r=N::RawEvent();r.kind=N::WHEELS;
                r.epoch=1;r.receive_seq=++sequence;r.received_ns=clock_ns(0);r.count=1;r.reverse=0;
                for(unsigned i=0;i<4;++i)r.raw[i]=scenario=="g3_stop_moved" && ms>=1500?uint16_t(10720):uint16_t(10000);
                if(!send_fixture_motion(sender,r)) {
                    // The observation window can close while the wheel fixture is still running.
                    assert(errno==ECONNREFUSED);
                    break;
                }
            }
        }
        assert(!pthread_join(worker_thread,0));
        std::string token_end;
        { std::ifstream tf(token_file.c_str());std::stringstream b;b<<tf.rdbuf();token_end=b.str(); }
        std::string worker_file;
        { std::ifstream wf((logs+"/"+mx5::runtime::G3_WORKER_BOOT_NAME).c_str());std::stringstream b;b<<wf.rdbuf();worker_file=b.str(); }
        std::string loaded,token_rows,observation;unsigned tokens=0,written=0,written_s=0,disabled=0;
        std::ifstream f((logs+"/trace.0.jsonl").c_str());std::string line;
        while(std::getline(f,line)) {
            if(line.find("{\"kind\":\"g3_store\"")!=0)continue;
            if(line.find("\"event\":\"loaded\"")!=std::string::npos || line.find("\"event\":\"rejected\"")!=std::string::npos)loaded=line;
            if(line.find("\"event\":\"token\"")!=std::string::npos) { ++tokens;token_rows+=line+"\n"; }
            if(line.find("\"event\":\"observation_end\"")!=std::string::npos)observation+=line+"\n";
            if(line.find("\"event\":\"written\"")!=std::string::npos) {
                ++written;if(line.find("\"st\":\"S\"")!=std::string::npos)++written_s;
            }
            if(line.find("\"disabled\":true")!=std::string::npos)++disabled;
        }
        printf("%s: loaded=%s\n%s: token rows=%u\n%s%s: token_mid=%s%s: token_end=%s",scenario.c_str(),loaded.c_str(),
               scenario.c_str(),tokens,token_rows.c_str(),scenario.c_str(),token_mid.c_str(),scenario.c_str(),token_end.c_str());
        assert((scenario=="g3_token_dir" || !written) && A::mode()==A::OBSERVE);
        if(real_boot) {
            if(scenario=="g3_idle") {
                // The defect fix: an ignition-on boot without motion keeps the
                // earlier boot's token (HEAD swapped it at start), so the next
                // boot still carries the earlier drive's record ...
                assert(has_text(loaded,"\"reason\":\"chain_depart\"") &&
                       has_text(loaded,"\"prev\":\"cccccccc\",\"swap\":\"lazy\""));
                assert(token_mid==earlier_token && worker_file==std::string("mx5g3worker 1 ")+own_boot+"\n");
                // ... and the capture stop (SAVE LOGS) no longer swaps it: the
                // worker watches the wheels after the stop; they stay at zero,
                // so the earlier record stays carryable.
                assert(tokens==0 && token_end==earlier_token);
                assert(has_text(observation,"\"reason\":\"capture_stop\",\"result\":\"watch_wheels\""));
            } else if(scenario=="g3_stop_moved") {
                // The car rolled after the stop: the observation-end token.
                assert(token_mid==earlier_token &&
                       token_end==std::string("mx5g3end 1 ")+own_boot+" stop_moved\n");
                assert(has_text(observation,"\"result\":\"watch_wheels\""));
                char prev[37];mx5::runtime::g3_last_start_read(logs.c_str(),prev);
                assert(!strcmp(prev,mx5::runtime::G3_LAST_ENDED));
            } else if(scenario=="g3_restart") {
                assert(has_text(loaded,"\"reason\":\"not_prev_boot\"") &&
                       has_text(loaded,(std::string("\"prev\":\"")+std::string(own_boot,8)+"\",\"swap\":\"eager_restart\"").c_str()) &&
                       !tokens && token_mid==own_token && token_end==own_token);
            } else if(scenario=="g3_token_dir") {
                // The earlier boot's record is refused (the token is unreadable);
                // three failed token writes, one failed synchronous attempt, the
                // store stays on and this boot's own S record lands.
                assert(has_text(loaded,"\"reason\":\"not_prev_boot\"") &&
                       has_text(loaded,"\"prev\":\"unread\",\"swap\":\"lazy\""));
                size_t failed=0;for(size_t p=0;(p=token_rows.find("\"result\":\"failed\"",p))!=std::string::npos;++p)++failed;
                assert(tokens==4 && failed==3 && has_text(token_rows,"\"reason\":\"moved\",\"result\":\"sync_failed\"") &&
                       !disabled && written_s>=1);
            } else if(scenario=="g3_unadmitted") {
                assert(has_text(loaded,"\"reason\":\"chain_depart\""));
                assert(tokens==1 && has_text(token_rows,"\"reason\":\"moved\",\"result\":\"written\"") &&
                       token_mid==own_token);
                // The 8 m the MODEL never admitted moved the car off the
                // earlier S record (raw watch): the capture stop ends the
                // observation at once (G3_OBSERVATION_END, second review).
                assert(token_end==std::string("mx5g3end 1 ")+own_boot+" capture_stop\n" &&
                       has_text(observation,"\"reason\":\"capture_stop\",\"result\":\"written\""));
            } else {
                assert(has_text(loaded,"\"reason\":\"chain_depart\""));
                assert(tokens==1 && has_text(token_rows,"\"reason\":\"blind_silent\",\"result\":\"written\"") &&
                       token_mid==own_token && token_end==own_token);
            }
        }
        unlink((logs+"/capture.done").c_str());rmdir((logs+"/capture.stop").c_str());
        for(unsigned i=0;i<3;++i)unlink((logs+"/trace."+char('0'+i)+".jsonl").c_str());
        unlink((logs+"/"+mx5::runtime::G3_STORE_NAME).c_str());
        if(scenario=="g3_token_dir")rmdir(token_file.c_str());else unlink(token_file.c_str());
        unlink((logs+"/"+mx5::runtime::G3_WORKER_BOOT_NAME).c_str());
        unlink(lag_marker.c_str());unlink(ws_marker.c_str());
        assert(!rmdir(logs.c_str())&&!rmdir(root));alarm(0);
        puts("BETA runtime wiring checks passed");
        return 0;
    }
    // BETA_DECISIONS 3.2: an anchor needs 10 s of consecutive increasing
    // fixes after the first fix and after every GPS return. The scenario
    // timelines below (t) are the former ones with a mode-1 prelude of
    // PRELUDE ms inserted before t=0 and, for main, a second one after the
    // GPS return at t=7500 (the former 3 s / 2.5 s fix phases are too short).
    const unsigned PRELUDE=8000,PRELUDE2=10000; // >= 1 s margin over the 10 s rule
    const bool nofix=scenario=="nofix" || scenario=="nofix_rearm" || scenario=="cadence_gap_speed";
    // cadence_gap: an 11 s POSITION/SEND gap in a LOST episode (longer than
    // BETA_CADENCE_RESUME_NS: no resume); cadence_gap_resume: 6.5 s, then the
    // GPS is still lost (validation/TUNNEL_MAP_STEER_2026-11-14.md, "Cadence
    // resume"); cadence_gap_resume_storage: the same 6.5 s with a session
    // storage change during it (no resume).
    const bool resume_case=scenario=="cadence_gap_resume" || scenario=="cadence_gap_resume_storage";
    const bool lost_gap=scenario=="cadence_gap" || resume_case;
    const unsigned gap_end=scenario=="cadence_gap"?23000:18500;
    const bool cadence=lost_gap || scenario=="cadence_gap_speed";
    const bool shifted=!nofix && !cadence && scenario!="no_anchor" && !g3_send_case;
    const bool g3_park=scenario=="g3_park";
    // A later park makes the capture-stop test depend on the actual fsync.
    const unsigned park_at_ms=scenario=="g3_stop"?6000:2000;
    const unsigned fsync_watch_ms=mx5::runtime::G3_FSYNC_MIN_STOP_NS/1000000ULL;
    // For g3_park the end is a watchdog: 30 s after the rewrite becomes eligible.
    const unsigned park_watchdog_ms=park_at_ms+fsync_watch_ms+30000;
    const unsigned scenario_end=scenario=="budget"?20000:scenario=="main"?9600:
                                (scenario=="reverse_reset"||scenario=="reverse_reset_nogap")?9600:
                                scenario=="nofix_rearm"?17000:lost_gap?gap_end+14400:
                                scenario=="cadence_gap_speed"?16000:g3_park?park_watchdog_ms:scenario=="g3_garage"?72000:scenario=="g3_cancel" || scenario=="g3_move"?70000:scenario=="g3_stop"?125000:scenario=="g3_fault"?66000:g3_send_case?14000:tunnel_row?3380:6400;
    const unsigned pre_ms=pre_session_scenario(scenario)?PRE_SESSION_MS:0;
    const unsigned end_ms=scenario_end+(shifted?PRELUDE:0)+(scenario=="main"?PRELUDE2:0)+pre_ms;
    // The product sees an authored 20 ms step after each offer and worker
    // acknowledgement. A delayed offer cannot age the product's input.
    // The legacy store drives still compare real I/O timestamps to drive rows.
    const bool paced=!g3_scenario(scenario) || hold_fsync;
    const uint64_t start=fixture_sender_clock_ns();
    if(hold_fsync) {
        // The store thread uses its own real clock. These cases exercise
        // stop and fault delivery during fsync. test_g3 covers expiry.
        // Publish this setting before the first authored turn can post a write.
        g3_mailbox.stale_ns=UINT64_MAX;
    }
    if(paced)stepped_begin(start);
    const bool g3_move=scenario=="g3_move";
    uint64_t last_move_yaw_ns=0,move_yaw_gap_ns=0,move_yaw_gap_start=0;
    // reverse_reset: the stamp of the last yaw offered before the authored
    // gap (motion resumes at 5920). The reset-window assertion requires the
    // drain watermark to be strictly later than this stamp plus the sensor
    // budget, so a shortened sensor timeout cannot clear direction evidence
    // while the budget still covers the gap.
    uint64_t reset_gap_yaw_ns=0;
    bool motion=true;
    int g3_inject_t=-1;
    bool g3_stimulus_ready=false;
    uint64_t abort_ns=0,abort_closed_ns=0;
    unsigned first_outage_replaced=0,second_outage_replaced=0,after_hold_replaced=0,after_storage_replaced=0;
    unsigned replaced_after_silence=0,replaced_after_disable=0,replaced_after_stop=0;
    bool failed_once=false,storage_changed=false;
    unsigned double_send_replaced=0;
    unsigned last_replaced_ms=0;
    // nofix_rearm: overlays per phase (before the hold, held/cooldown,
    // re-armed, storage settle, re-armed after the storage change).
    unsigned rearm_phase[5]={0,0,0,0,0};unsigned overlay_failed=0;
    // cadence_gap: replaced sends right after the 4 s gap (must be none) and
    // after a new 11.5 s fix phase (re-qualified); overlays per phase for
    // cadence_gap_speed (before, right after, after the 5 s settle).
    unsigned cadence_before=0,cadence_after_gap=0,cadence_requalified=0;
    // The last replaced send before the gap and the first after it (ms, lat).
    unsigned resume_a_ms=0,resume_b_ms=0;double resume_a_lat=0,resume_b_lat=0;
    unsigned cadence_phase[3]={0,0,0};
    // S125k: the fsync rewrite of a stop this long is requested at the G3
    // tick only when the strict idle rule allows it; under load the rule
    // (measured: journal_draining, a row still queued at the tick) can hold
    // the request for authored seconds, and the drive's authored tail after
    // the 60 s bound is only 4 s. The drive therefore may not end before its
    // fault chain (the store reached the held fsync, the fault was injected
    // 300 ms later, the mailbox stopped and the fsync was released) has
    // completed: it keeps stepping past its authored end until the release
    // plus a 2 s tail (g3_stop: until the hook is seen and injected),
    // bounded by an authored budget whose exhaustion ends in the named miss
    // dump. The authored clock keeps running, so the worker re-evaluates the
    // idle rule each turn and posts when it allows; no wall-time wait is
    // added and the probe rule is untouched.
    // The extension exists for the shared runs only: a physical-lane drive
    // keeps the authored endpoint, and a delivery it misses there is judged
    // by the lane's own policy at the miss dumps below, not by a longer run.
    const unsigned g3_hold_budget_ms=PT::lane_enabled()?end_ms:end_ms+40000;
    unsigned g3_hold_release_ms=0;
    unsigned g3_hold_last_ms=0;
    // S125m: the clear-tick checks. A write is demanded at the first
    // completed turn whose raw idle rule is clear at or past its bound: the
    // parked write when the stop is 15 s old, the fsync rewrite when it is
    // 60 s old. The bound turn itself is judged at the next step (its seam
    // value and mailbox state are final); the demand keeps waiting while the
    // judged ticks inside an alignment grace are clear but unsatisfied,
    // because the newest processed wheel event trails the authored park step
    // by the reorder window, and the decision falls on the next G3 tick
    // (healthy parked post at bound + 140..260 ms, q-1201-190917-1373733). Past the grace a clear idle rule with still no
    // request names the failure at once: at that point the product's own
    // eligibility has long passed, so a clear tick it does not act on is a
    // lied gate. Any faked gate delays the post by whole seconds, so the
    // grace does not weaken the catch (a mutant that passes a clear
    // evaluation through is caught at the next judged tick past the grace).
    // The rewrite is demanded only once the earlier parked write was picked
    // up, the product's own 5 s request spacing has passed, and two further
    // turns have run: the worker's pump collects a finished write the turn
    // after the store thread can complete it, and the following turn's tick
    // hands the next request over, so two turns after the mailbox is seen
    // free the product has had its whole handover chain (measured from the
    // step the pickup was seen at). The windows open late, never early, and
    // the demand follows the product's own gates, so a clear rule past the
    // window without a pending request names the failure at once.
    const unsigned g3_parked_open_ms=park_at_ms+
        (unsigned)(mx5::runtime::G3_PARKED_NS/1000000ULL)+PRELUDE+20;
    const unsigned g3_rewrite_open_ms=park_at_ms+fsync_watch_ms+PRELUDE+20;
    const unsigned g3_park_grace_ms=400,g3_rewrite_grace_ms=400;
    unsigned g3_parked_post_ms=0,g3_parked_done_ms=0;
    unsigned long long g3_runs0=g3_mailbox.runs.load(std::memory_order_acquire),
        g3_rewrite_runs0=0;
    bool g3_parked_seen=false,g3_parked_done=false,g3_rewrite_seen=false;
    G3RequestDeadline parked_deadline(g3_parked_open_ms,"g3park_lane_late");
    G3RequestDeadline rewrite_deadline(g3_rewrite_open_ms,"g3rewrite_lane_late");
    for(unsigned ms=0;
        ms<=end_ms ||
        (hold_fsync && ms<=g3_hold_budget_ms &&
         (measure_stop ? (g3_inject_t<0 || (int)ms<g3_inject_t+300+(int)PRELUDE) :
          scenario=="g3_fault" &&
          (!release_fsync || (g3_hold_release_ms && ms<g3_hold_release_ms+2000))));
        ms+=20) {
        const uint64_t due=start+uint64_t(ms)*1000000ULL;
        if(!paced || g3_send_case || tunnel_row)until(due);
        // S125k diagnostics (test-side only): the store thread's state at each
        // authored step; printed only when it changes.
        if(hold_fsync) {
            g3_hold_last_ms=ms;
            parked_deadline.start(ms);
            rewrite_deadline.start(ms);
            const char* blk=mx5dr_test_g3_block.load(std::memory_order_acquire);
            const unsigned w_key=(unsigned)g3_mailbox.pending.load()|
                ((unsigned)hook_active.load()<<1)|((unsigned)hook_calls.load()<<2)|
                ((unsigned)g3_mailbox.stop.load()<<10)|
                (((unsigned)g3_mailbox.done_stage.load()+1)<<11)|
                ((unsigned)g3_mailbox.done_seq.load()<<15);
            static unsigned w_last=~0u;
            if(w_key!=w_last) {
                w_last=w_key;
                fprintf(stderr,
                        "g3watch ms=%u t=%d wall_ms=%.1f pending=%u hook=%d calls=%u stop=%u runs=%llu stage=%d seq=%u blk=%s\n",
                        ms,int(ms)-(shifted?int(PRELUDE):0),(fixture_sender_clock_ns()-start)/1e6,
                        g3_mailbox.pending.load(),hook_active.load(),hook_calls.load(),
                        g3_mailbox.stop.load(),(unsigned long long)g3_mailbox.runs.load(),
                        g3_mailbox.done_stage.load(),g3_mailbox.done_seq.load(),
                        blk?blk:"-");
            }
            // S125m: the turn being judged is the one that acknowledged the
            // previous step: its seam value and mailbox state are final
            // here, and the seam holds the raw rule the tick itself handed
            // to the store gate. Reading pending first and runs second
            // cannot miss a pickup (the store thread adds to runs before it
            // clears pending, and the acquire on pending orders it).
            const unsigned prev=ms>=20?ms-20:0;
            if(prev) {
                const unsigned pend=g3_mailbox.pending.load(std::memory_order_acquire);
                const unsigned long long runs_now=g3_mailbox.runs.load(std::memory_order_acquire);
                if(!g3_parked_seen) {
                    if(prev>=g3_parked_open_ms) {
                        if(pend!=0 || runs_now>g3_runs0) {
                            g3_parked_seen=true;
                            g3_parked_post_ms=prev;
                        } else if(blk==0 &&
                                  prev>g3_parked_open_ms+g3_park_grace_ms) {
                            fprintf(stderr,"g3park_late ms=%u pend=%u runs=%llu base=%llu\n",
                                    prev,pend,(unsigned long long)runs_now,(unsigned long long)g3_runs0);
                            assert(!"G3 parked store request missing at the first clear idle-rule tick past its bound");
                        }
                    }
                } else if(!g3_parked_done && pend==0) {
                    g3_parked_done=true;
                    g3_parked_done_ms=prev;
                    g3_rewrite_runs0=runs_now;
                }
                if(g3_parked_done && !g3_rewrite_seen &&
                   prev>=g3_rewrite_open_ms && prev>=g3_parked_post_ms+5000 &&
                   prev>=g3_parked_done_ms+40) {
                    if(pend!=0 || runs_now>g3_rewrite_runs0) {
                        g3_rewrite_seen=true;
                    } else if(blk==0 &&
                              prev>g3_rewrite_open_ms+g3_rewrite_grace_ms) {
                        fprintf(stderr,
                                "g3rewrite_late ms=%u pend=%u runs=%llu base=%llu parked_post_ms=%u\n",
                                prev,pend,(unsigned long long)runs_now,
                                (unsigned long long)g3_rewrite_runs0,g3_parked_post_ms);
                        assert(!"G3 60 s rewrite request missing at the first clear idle-rule tick past its bound");
                    }
                }
            }
            parked_deadline.check(prev,g3_parked_seen,blk);
            rewrite_deadline.check(prev,g3_rewrite_seen,blk);
        }
        // Time must stay at the posting step while the real store completes
        // the short write or enters the held fsync step of the long write.
        if(hold_fsync) {
            if(!measure_stop && !release_fsync && hook_active.load() &&
               g3_mailbox.stop.load())release_g3_fsync();
            wait_g3_store(!release_fsync);
            if(scenario=="g3_fault" && release_fsync && !g3_hold_release_ms)
                g3_hold_release_ms=ms;
        }
        SteppedTurnAck ack(paced,ms,&sequence,sender);
        if(paced) {
            if(scenario=="g3_send_nofix_late" && ms==5500) {
                // Deliberate host stall: the fixture offers the next input
                // 360 ms late in wall time. Stepped time must not age.
                until(due+360000000ULL);
                fprintf(stderr,"paced_wall_late ms=%u lateness_ns=%llu\n",ms,
                        (unsigned long long)(fixture_sender_clock_ns()-due));
                fflush(stderr);
            }
            // The previous step's acknowledgement must cover every input it
            // offered before this step is allowed to advance the clock.
            const uint64_t consumed=mx5dr_test_ack_seq.load(std::memory_order_acquire);
            if(sequence>consumed) {
                fprintf(stderr,
                    "stepped_premature_advance ms=%u offered_seq=%llu ack_seq=%llu\n",
                    ms,(unsigned long long)sequence,(unsigned long long)consumed);
                fflush(stderr);
                std::abort();
            }
            stepped_set(due);
        }
        const uint64_t now=clock_ns(0);
        // Scenario time t; prelude: forced 2 Hz mode-1 fixes, no scenario event.
        bool prelude=false;unsigned t=ms;
        if(shifted) {
            if(ms<PRELUDE) { prelude=true;t=0; } else t=ms-PRELUDE;
            if(scenario=="main" && t>7500) { if(t<=7500+PRELUDE2) { prelude=true;t=7500; } else t-=PRELUDE2; }
        }
        // G3 cancel scenarios inject their stimulus when the 60 s write is really
        // inside its blocked fsync step (hook_active), not at a fixed simulated
        // time: under load the write can start late and a fixed 63 s injection
        // then missed it (the intermittent aborts of g3_cancel/g3_move).
        if(g3_inject_t<0 && !prelude && t>=fsync_watch_ms && hook_active.load())g3_inject_t=int(t);
        // 300 ms after the write is seen inside its blocked step (it blocks 3 s):
        // the begin row must precede the injected state change with a margin.
        const bool g3_injected=g3_inject_t>=0 && int(t)>=g3_inject_t+300;
        // Leave a bounded deadline for a restarted stop to qualify. Shutdown
        // tests the worker while its store is inside the fsync hook.
        if(scenario=="g3_stop" && g3_injected) {
            g3_stimulus_ready=true;
            break;
        }
        if(scenario=="silence" && !prelude && t==4000)motion=false;
        // reverse_reset: the authored sensor gap. Nothing is offered for
        // t in (5400, 5900] (26 empty steps); motion resumes at 5920 with no
        // new REVERSE message. The MISSING_SENSOR drain reset must land
        // inside this window. The nogap control offers motion throughout.
        const bool reset_gap=scenario=="reverse_reset" && !prelude && t>5400 && t<=5900;
        // The stale-side control withholds wheels only for 320 authored ms;
        // yaw keeps flowing through send_beta_motion's skip_wheels filter. The
        // window must close on the first eligible tick (t=5.7 s) with the
        // newest drained wheel 360 ms old and yaw 40 ms old, i.e. past the
        // 250 ms wheel gap plus the 100 ms reorder allowance. A 400 ms cutoff
        // would close one tick later (t=5.8 s) and must fail this control.
        // The fresh side is the ordinary stepped drive: first_fix must still
        // end it after a 360 ms wall pause. The exact 350 ms and 250 ms
        // boundaries have their own pure decision tests.
        const bool motion_gap=scenario=="g3_send_nofix_stale" && ms>=5400 && ms<5720;
        // nofix: the car drives, then stands still, all before the first fix.
        const double wheel_kmh=g3_send_case?(ms>=6000+pre_ms?kmh:
                                            scenario=="g3_send_premove" && ms>=500 && ms<2000?7.2:0.0):(scenario=="nofix" && ms>=2500) || (g3_scenario(scenario) && !prelude && t>=park_at_ms &&
                                  !(g3_move && g3_injected) && !(scenario=="g3_garage" && t>=67000))?0.0:kmh;
        // Change-only producer: reverse at boot, then forward (a 1->0
        // transition, BETA_DECISIONS 3.4), nothing else. The pre-session
        // scenarios send them when the session starts (admitted).
        // g3_fault (rule F v5): every G3 heading derives from the assumption.
        const bool send_reverse=contradict ? ms==8000+4400 :
            // The reset scenarios author the ordinary order of the car: a
            // FORWARD report 100 ms into the drive, then the shift to
            // REVERSE at 200 ms. The gap and the gear silence after the
            // reset stay as authored. The product rejects a literal zero
            // stamp at ingress, so the offsets do not defend against one;
            // they only order the two direction reports.
            reset_scenario ? (ms==pre_ms+100 || ms==pre_ms+200) :
            !no_reverse && scenario!="g3_fault" && (ms==pre_ms || ms==pre_ms+(garage_nofix?2000:100));
        // No outer gap guard: the sender always runs, and skip_wheels is the
        // only filter. Suppressing all motion used to drop the yaw samples
        // too, so substituting yaw age for wheel age still ended wheel_stale.
        if(motion && !reset_gap) {
            // The last yaw before the gap (yaw goes out at ms%100==0): the
            // stamp is frozen at the gap start, so yaws offered after motion
            // resumes do not move the lower bound.
            if(scenario=="reverse_reset" && !prelude && t<=5400 && ms%100==0)
                reset_gap_yaw_ns=now;
            if(g3_move && !g3_injected && ms%BETA_MOTION_YAW_PERIOD_MS==0) {
                if(last_move_yaw_ns && now-last_move_yaw_ns>move_yaw_gap_ns) {
                    move_yaw_gap_ns=now-last_move_yaw_ns;
                    move_yaw_gap_start=last_move_yaw_ns;
                }
                last_move_yaw_ns=now;
            }
            // Gap cases withhold wheels only: yaw continues, so a yaw break
            // cannot end the window before the wheel-staleness decision.
            // g3_park authors uninterrupted parked motion. A late feeder wake
            // must not timestamp its queued samples as a yaw hole (ignition off).
            // The worker, store and journal still run on the real clock.
            send_beta_motion(sender,sequence,ms,g3_park?due:now,pre_ms,wheel_kmh,send_reverse,
                             contradict || (reset_scenario?ms==pre_ms+200:ms==pre_ms),0,motion_gap);
        }
        if(prelude) {
            if(ms%500==0) {
                const bool replaced=oem_call(ms,1);
                assert(!replaced);
            }
            continue;
        }
        // g3_fault (rule F v5): at 63 s, inside the blocked fsync step of the
        // 60 s write (a tainted heading), a permanent audit fault resets the
        // pipeline (ending the assumed origin) and stops MODEL/G3 computation.
        if(scenario=="g3_fault" && !prelude && g3_injected) {
            audit_fault=1;
            g3_stimulus_ready=true;
        }
        if(g3_send_case) {
            // Parked fixes (0 km/h, course 0) until 6 s, then kmh (position held).
            // g3_send_abort: a permanent audit fault at 3 s, inside the window.
            if(scenario=="g3_send_abort" && t==3000) { abort_ns=clock_ns(0);audit_fault=1; }
            if(scenario=="g3_send_abort" && abort_ns && !abort_closed_ns && !A::bearing_overlay())abort_closed_ns=clock_ns(0);
            // g3_send_fence: no POSITION/SEND for 4 s (a dongle reconnect) at 2.5-6.5 s.
            if(scenario=="g3_send_fence" && t>=2500 && t<6500)continue;
            if(garage_abort && t==9000)audit_fault=1;
            // An unmatched LOCATION in the open garage window keeps stock speed and bearing.
            if(ms>=pre_ms && t%500==0)
                oem_call(ms,1,garage_nofix && (garage_abort || t<garage_fix_ms),garage_nofix && t==8000);
            continue;
        }
        if(scenario=="g3_cancel" || scenario=="g3_move" || scenario=="g3_stop" || scenario=="g3_fault") {
            // Real fixes while parked (ARMED): the 15 s write has no fsync.
            // The 60 s write blocks 3 s in its fsync step. During that step
            // inject GPS loss, drive-off or capture stop, as selected.
            if(t==park_at_ms)frozen_ms=int(ms);
            const bool lost=scenario=="g3_cancel" && g3_injected;
            if(lost ? t%200==0 : t%500==0)oem_call(ms,lost?0:1);
            continue;
        }
        if(g3_park || scenario=="g3_garage") {
            // g3_garage (garage carry on): the same POSITION schedule; the car
            // drives off again at 67 s (departure mark while moving).
            // Moving fixes until 2 s, then parked: the stored no-fix value
            // (NO_FIX: BETA overlays speed 0, so the store must wait) until
            // 19 s, then real fixes at the parked place (ARMED: the parked
            // record is written, slowly, on the store thread).
            if(t==2000)frozen_ms=int(ms);
            if(t%500==0) {
                const bool stored=t>=2000 && t<19000;
                const bool replaced=oem_call(ms,1,stored);
                if(!stored)assert(!replaced);
                // ws_park/ws_g3 run the whole park (90 s): every write a
                // stop that long asks for, and no other, is then on record.
                if(g3_park && !ws_park && !ws_g3 && g3_mailbox.done_seq.load()>=2 &&
                   park_rewrite_written(logs,start+uint64_t(PRELUDE+park_at_ms)*1000000ULL))break;
            }
            if(g3_park && !ws_park && !ws_g3 && ms==end_ms) {
                fprintf(stderr,"g3_park: missing written seq=2 sync=1 at %u ms; pending=%u done_seq=%u fsyncs=%u\n",
                        ms,g3_mailbox.pending.load(),g3_mailbox.done_seq.load(),completed_store_fsyncs.load());
                assert(!"G3 parked rewrite was not journaled before the watchdog");
            }
            continue;
        }
        if(scenario=="main" && t==1000) {
            // Decision G: a short non-LOCATION send (AA GEAR shape) is journaled with its bytes.
            uint8_t gear[4]={0x0a,0x00,0x00,0x07};A::VehicleData g={8,gear,4};
            assert(A::send_vehicle_data(storage,&g)==0 && sent_type==8);
        }
        if(scenario=="disable" && t==4000) {
            const std::string marker=logs+"/disable-next-start";
            const int fd=open(marker.c_str(),O_WRONLY|O_CREAT|O_EXCL,0600);assert(fd>=0);close(fd);
        }
        // GPS mode per scenario.
        int mode=-1;
        if(lost_gap) {
            // 2 Hz fixes for 11 s (a gated anchor), GPS lost at 11.2 s
            // (replaced), then no POSITION and no SEND until gap_end (motion
            // continues), GPS still lost after it. Fixes again for 11.5 s,
            // then lost: replaced.
            unsigned period=0;int m=-1;
            if(ms<=11000) { period=500;m=1; }
            else if(ms<12000) { period=200;m=0; }
            else if(ms<gap_end) {                           // the gap
                if(scenario=="cadence_gap_resume_storage" && ms==15000)storage=&storage_b_object;
                continue;
            }
            else if(ms<gap_end+2000) { period=200;m=0; }
            else if(ms<=gap_end+13500) { period=500;m=1; }
            else if(ms<gap_end+14200) { period=200;m=0; }
            else { period=200;m=1; }                        // a fix ends the outage
            if(ms%period)continue;
            const bool replaced=oem_call(ms,m);
            if(replaced) {
                last_replaced_ms=ms;
                assert(m==0);
                const double lat=int32_t(get32(calls.back().sent_bytes+8))/1e7;
                if(ms<12000) { ++cadence_before;resume_a_ms=ms;resume_a_lat=lat; }
                else if(ms<gap_end+2000) { if(!cadence_after_gap++) { resume_b_ms=ms;resume_b_lat=lat; } }
                else ++cadence_requalified;
            }
            continue;
        }
        if(scenario=="cadence_gap_speed") {
            // The stored no-fix value (speed overlay) with a 4 s POSITION/SEND
            // gap at 3-7 s: overlays stop, re-arm after the 5 s settle.
            if(ms>=3000 && ms<7000)continue;
            if(ms%200==0) {
                const bool replaced=oem_call(ms,1,ms<15600);   // a real fix at the end
                if(replaced) { last_replaced_ms=ms;++cadence_phase[ms<3000?0:ms<10800?1:2]; }
            }
            continue;
        }
        if(scenario=="nofix_rearm") {
            // BETA_DECISIONS F2: NO_FIX withdrawals re-arm. A failed overlay
            // at 2 s (hold: the next ORIGINAL 0 clears it, + 2 s), a session
            // storage change at 7 s (phone/dongle reconnect, 5 s settle),
            // a real fix at 16 s. The car keeps moving throughout.
            if(ms%200==0) {
                if(ms==2000)fail_next_replaced=-7;
                if(ms==7000)storage=&storage_b_object;
                const bool replaced=oem_call(ms,1,ms<16000);
                if(replaced && calls.back().result==-7)++overlay_failed;
                else if(replaced) {
                    last_replaced_ms=ms;
                    ++rearm_phase[ms<2000?0:ms<4200?1:ms<7000?2:ms<12000?3:4];
                }
                if(ms>=16000)assert(!replaced);
            }
            continue;
        }
        if(scenario=="nofix") {
            // Stored no-fix value until 4 s, then a real fix.
            if(ms%200==0) {
                const bool replaced=oem_call(ms,1,ms<4000);
                if(ms<4000 && replaced)last_replaced_ms=ms;
                if(ms>=4000)assert(!replaced);
            }
            continue;
        }
        if(scenario=="no_anchor") {
            // GPS lost before a strictly increasing UTC pair: both callbacks
            // are in the same second. No heading/position seed, never replaced.
            if(t<1000) { if(t%500==0)mode=1; } else if(t%200==0)mode=0;
        }
        else if(t<=3000) { if(t%500==0)mode=1; }
        else if(scenario=="withdrawn_class") {
            // LOST outage, a failed replaced send (hold -> WITHDRAWN), then an
            // UNDECODED callback (mode 5; the class a concurrent
            // classification also gets) inside the same outage, then a fix.
            if(t>=3200 && t<6000 && t%200==0)mode=t==4800?5:0;
            else if(t>=6000 && t%200==0)mode=1;
        }
        else if(scenario=="main") {
            if(t>=3200 && t<5000 && t%200==0)mode=0;
            else if(t>=5000 && t<=7500 && t%500==0)mode=1;
            else if(t>=7700 && t<9000 && t%200==0)mode=0;
            else if(t>=9000 && t%500==0)mode=1;
        } else if(reset_scenario) {
            // GPS good for the whole drive (the 10 s anchor streak of the
            // prelude carries it): a fix every 500 ms through the gap.
            if(t%500==0)mode=1;
        } else if(t>=3200 && t%200==0)mode=0;
        if(mode<0)continue;
        if((scenario=="main" || scenario=="withdrawn_class") && t==4400)fail_next_replaced=-7;
        if(scenario=="main" && t==8600 && !storage_changed) { storage=&storage_b_object;storage_changed=true; }
        if(scenario=="fault" && t==4600) {
            // A second LOCATION inside one POSITION is an adapter contract
            // fault: sticky, OBSERVE, and BETA goes to FAULT.
            uint8_t position[72];memset(position,0,sizeof position);
            putd(position+16,latitude(ms));putd(position+24,135.0);
            uint8_t a[48],b[48];memset(a,1,48);memset(b,2,48);
            A::VehicleData first={1,a,48},second={1,b,48};
            A::position_enter(&manager,position);
            // The first LOCATION cannot know a second will follow (existing
            // adapter contract); it may be replaced. The second never is.
            A::send_vehicle_data(storage,&first);
            if(memcmp(sent,a,48))++double_send_replaced;
            A::send_vehicle_data(storage,&second);assert(!memcmp(sent,b,48));
            A::position_leave();
            assert(A::faulted());
            continue;
        }
        const bool replaced=oem_call(ms,mode);
        if(reset_scenario)assert(!replaced);   // GPS good throughout: never replaced
        if(scenario=="fault" && t>4600 && replaced)++replaced_after_disable;
        if(replaced)last_replaced_ms=ms;
        if(scenario=="main") {
            if(t>=3200 && t<5000 && replaced) {
                ++first_outage_replaced;
                if(failed_once)++after_hold_replaced;
                if(calls.back().result==-7)failed_once=true;
            }
            if(t==5000)assert(!replaced); // GPS return: the very next send is ORIGINAL.
            if(t>=7700 && t<9000 && replaced) {
                if(storage_changed)++after_storage_replaced;else ++second_outage_replaced;
            }
            if(t>=9000)assert(!replaced);
        }
        if(scenario=="silence" && replaced && t>=4400)++replaced_after_silence;
        if(scenario=="withdrawn_class" && t>=3200 && t<6000 && replaced) {
            if(failed_once)++after_hold_replaced;else ++first_outage_replaced;
            if(calls.back().result==-7)failed_once=true;
        }
        if(scenario=="withdrawn_class" && t>=6000)assert(!replaced);
        if(scenario=="disable" && replaced && t>=5200)++replaced_after_disable;
    }
    const bool g3_extended=g3_hold_last_ms>end_ms;
    if(g3_extended)
        fprintf(stderr,"g3hold_ext authored_end=%u extension_used_ms=%u\n",
                end_ms,g3_hold_last_ms-end_ms);
    // Every published turn was acknowledged, including the last. Once the
    // audit fault was issued the worker had to stop the mailbox. The feeder
    // normally releases the hold at the next step; do it here if the fault
    // landed on the final step and the worker has just acknowledged it.
    if(scenario=="g3_fault" && g3_stimulus_ready) {
        assert(g3_mailbox.stop.load() && "G3 fault did not stop the store and release its fsync");
        if(!release_fsync) {
            assert(hook_active.load() && "G3 fault lost its held fsync");
            release_g3_fsync();
        }
    }
    if(measure_stop && g3_inject_t>=0)
        assert(hook_active.load() && "G3 stop lost its held fsync before capture.stop");
    const bool g3_late=parked_deadline.late || rewrite_deadline.late;
    if(hold_fsync && !g3_stimulus_ready) {
        // A completed rewrite that bypassed the hook is a functional failure.
        if(g3_rewrite_seen && !g3_mailbox.pending.load())
            assert(g3_inject_t>=0 && "G3 rewrite completed without reaching the held fsync");
        const char* blk=mx5dr_test_g3_block.load(std::memory_order_acquire);
        fprintf(stderr,"%s inject_t=%d calls=%u active=%d blk=%s\n",
                measure_stop?"g3stop_miss":"g3fault_miss",g3_inject_t,hook_calls.load(),
                hook_active.load(),blk?blk:"-");
        dump_g3_rows(logs);
        if(PT::lane_enabled() && (rewrite_deadline.late || rewrite_deadline.interrupted("store delivery"))) {
            std::fflush(0);
            _Exit(77); // The remaining checks require the stimulus.
        }
        assert(!"G3 drive did not reach the held fsync and its 300 ms stimulus");
    }
    if(hold_fsync) {
        if(!PT::lane_enabled() && (g3_extended || g3_late))
            puts("PHYSICAL not-judged g3 store delivery (shared mode; the physical lane judges)");
        else if(!g3_late)
            puts("PHYSICAL ok g3 store delivery");
    }
    // The stop check is once per second of the product clock. Let that clock
    // run in real time again before asking the worker to stop, or a frozen
    // stepped clock would keep the join waiting forever.
    if(paced && scenario=="g3_send_nofix_late") {
        // The healthy delayed drive spends 360 ms in wall time before its
        // 5.5 s offer. Ingress must read the authored clock: no record may
        // take the late-arrival path or be rejected as stale. A build with
        // checked_time() back on wall time records nine late arrivals and
        // still ends first_fix, so this is a separate verdict.
        const uint64_t late=mx5dr_test_late_ingress.load(std::memory_order_acquire);
        const uint64_t rejected=mx5dr_test_rejected_ingress.load(std::memory_order_acquire);
        fprintf(stderr,"paced_ingress late=%llu rejected=%llu\n",
                (unsigned long long)late,(unsigned long long)rejected);
        assert(late==0 && rejected==0 &&
               "healthy delayed drive must have no late or rejected motion");
    }
    if(g3_send_case || tunnel_row)stepped_end();
    // capture.stop takes precedence: the adapter returns to OBSERVE.
    const uint64_t stop_begin=clock_ns(0);
    PT::ThreadClock::Stamp stop_started=PT::ThreadClock::Stamp();
    PT::ThreadClock::Stamp stop_driver_started=PT::ThreadClock::Stamp();
    PT::ThreadClock::Stamp stop_writer_started=PT::ThreadClock::Stamp();
    if(measure_stop) {
        assert(stop_writer_ready.load(std::memory_order_acquire));
        stop_writer_started=stop_writer_clock.counters(false);
        stop_driver_started=stop_driver_clock.counters(false);
        stop_started=stop_clock.start(false);
    }
    assert(!mkdir((logs+"/capture.stop").c_str(),0700));
    // g3_after_save: the motion stream goes on while the worker finishes and
    // then watches it. The car drives straight on until capture.done shows
    // that the capture is finished (the heading was handed over before
    // that), then 2.4 s through a turn (yaw 100 counts off its zero), then
    // it stands. Authored stamps as for g3_park: a late feeder wake is no yaw
    // hole. The feed ends when the worker closed its channel.
    const unsigned after_turn_ms=2400;
    if(after_save) {
        const std::string saved=logs+"/capture.done";
        bool turning=false;unsigned turn_at=0;
        for(unsigned ms=0;ms<=40000;ms+=20) {
            const uint64_t due=stop_begin+uint64_t(ms)*1000000ULL;
            until(due);
            // g3_after_save_fault: capture.done never comes; the turn begins 3 s after the stop.
            if(!turning && ms%BETA_MOTION_YAW_PERIOD_MS==0 &&
               (after_save_fault?ms>=3000:access(saved.c_str(),F_OK)==0)) { turning=true;turn_at=ms; }
            const bool moving=!turning || ms<=turn_at+after_turn_ms;
            const bool turn=turning && ms>turn_at && ms<=turn_at+after_turn_ms;   // 24 yaw windows
            bool open=true;
            for(unsigned kind=1;kind<=2 && open;++kind) {
                if(kind==N::YAW && ms%BETA_MOTION_YAW_PERIOD_MS)continue;
                N::RawEvent r=N::RawEvent();r.kind=static_cast<N::SensorKind>(kind);
                r.epoch=1;r.receive_seq=++sequence;r.received_ns=due;r.count=1;r.reverse=0;
                for(unsigned i=0;i<4;++i)r.raw[i]=kind==N::WHEELS?uint16_t(moving?lround(kmh*100+10000):10000):
                                                  uint16_t(turn?2148:2048);
                open=send_fixture_motion(sender,r);
            }
            if(!open) { assert(errno==ECONNREFUSED);break; }
        }
    }
    if(measure_stop) {
        stepped_set(stop_begin+1000000000ULL);
        timespec exit_watchdog;
        assert(!clock_gettime(CLOCK_REALTIME,&exit_watchdog));
        exit_watchdog.tv_sec+=30;
        assert(!pthread_timedjoin_np(worker_thread,0,&exit_watchdog) &&
               "G3 worker must exit while fsync is held");
    } else if(paced && !g3_send_case && !tunnel_row) {
        const uint64_t cutoff=stop_begin+1000000000ULL;
        stepped_set(cutoff);
        // Once capture.done is durable, advance from cutoff at wall-clock
        // speed for the optional wheel watch. No input is offered there.
        const std::string saved=logs+"/capture.done";
        uint64_t watch_begin=0;
        for(;;) {
            const int joined=pthread_tryjoin_np(worker_thread,0);
            if(joined==0)break;
            assert(joined==EBUSY);
            const uint64_t wall=fixture_sender_clock_ns();
            if(!watch_begin && access(saved.c_str(),F_OK)==0)watch_begin=wall;
            if(watch_begin)stepped_set(cutoff+wall-watch_begin);
            usleep(1000);
        }
        stepped_end();
    } else assert(!pthread_join(worker_thread,0));
    if(scenario=="g3_stop") {
        // Join-free exit: when the worker had stopped and been joined, the
        // store thread was still inside the blocked fsync step of the 60 s
        // write (hook active, that write not yet counted: runs equals the one
        // earlier 15 s write). The worker never waits for the store thread.
        const int active=hook_active.load();const unsigned long long runs=g3_mailbox.runs.load();
        PT::Sample stop_sample(stop_started,stop_finished);
        stop_sample.include_scheduler(stop_driver_started,stop_driver_finished);
        stop_sample.include_scheduler(stop_writer_started,stop_writer_finished);
        printf("g3_stop: worker stopped in %.3f ms, store write in progress at join=%d, store runs at join=%llu\n",
               stop_sample.wall/1e6,active,runs);
        assert(active==1 && hook_calls.load()==1 && runs==1 && g3_mailbox.stop.load());
        stepped_end();
        release_g3_fsync();
        // The write ends after its real fsync without a rename. Observe
        // pending (released after all result fields), not the run counter.
        wait_g3_store(false);
        assert(completed_store_fsyncs.load()==1 && "G3 store must complete its real fsync");
        assert(g3_mailbox.runs.load()==2 && g3_mailbox.done_stage.load()==mx5::runtime::G3_IO_STOPPED &&
               g3_mailbox.done_step.load()==mx5::runtime::G3_STEP_RENAME);
        // Only the earlier 15 s record (seq 1, no fsync) is on disk.
        mx5::runtime::G3Record one;
        assert(mx5::runtime::g3_load(logs.c_str(),&one)==mx5::runtime::G3_LOAD_OK && one.seq==1);
        assert(access((logs+"/"+mx5::runtime::G3_STORE_TEMP).c_str(),F_OK)!=0);
        const PT::Verdict verdict=stop_sample.verdict("G3 worker exit during fsync",3000000000ULL);
        assert(verdict!=PT::FAIL && "G3 worker exit during fsync exceeded 3 s");
        timing_inconclusive=verdict==PT::INCONCLUSIVE;
    }
    assert(A::mode()==A::OBSERVE);
    if(tunnel_row) {
        // One check row of outage 1, a lock on the 800 m chain, although no
        // POSITION or SEND followed the loss call before the stop.
        unsigned checks=0;std::string row;
        for(int k=2;k>=0;--k) {
            std::ifstream f((logs+"/trace."+char('0'+k)+".jsonl").c_str());std::string l;
            while(std::getline(f,l))if(l.find("{\"kind\":\"tunnel_map\"")==0) { ++checks;row=l; }
        }
        printf("tunnel_row: %u tunnel_map rows; last: %s\n",checks,row.c_str());
        assert(checks==1 && row.find(",\"ev\":\"lock\",\"out\":1,")!=std::string::npos &&
               row.find(",\"cand\":1,\"why\":\"match\",\"len\":800,")!=std::string::npos &&
               "the tunnel map check of the last GPS loss must reach the trace at SAVE LOGS");
        // Cleanup: every file the worker wrote below logs, then the tree.
        DIR* d=opendir(logs.c_str());assert(d);
        for(struct dirent* e;(e=readdir(d));) {
            const std::string name=e->d_name;if(name=="." || name=="..")continue;
            const std::string path=logs+"/"+name;
            if(rmdir(path.c_str()))unlink(path.c_str());
        }
        closedir(d);
        unlink((std::string(root)+"/tunnels-v1.bin").c_str());
        unlink(lag_marker.c_str());unlink(ws_marker.c_str());
        assert(!rmdir(logs.c_str())&&!rmdir(root));alarm(0);
        if(stepped_motion_result(sequence))return 77;
        puts("tunnel_map row at SAVE LOGS runtime check passed");
        return 0;
    }
    if(g3_send_case) {
        // The bearing gate never outlives the worker.
        assert(!A::bearing_overlay());
        std::vector<std::string> lines;
        for(int k=2;k>=0;--k) {
            std::ifstream f((logs+"/trace."+char('0'+k)+".jsonl").c_str());std::string l;
            while(std::getline(f,l))lines.push_back(l);
        }
        unsigned bearing=0,first_ms=0,last_ms=0,choice6=0,starts=0,ends=0,conflicts=0;
        unsigned garage_rows=0,garage_rows_at_end=0;uint32_t e6=0;
        std::string start_row,end_row,restore;
        for(size_t i=0;i<calls.size();++i)if(calls[i].bearing) {
            if(!bearing++)first_ms=calls[i].ms;
            last_ms=calls[i].ms;e6=calls[i].bearing_e6;
            assert(calls[i].mode==1 && !calls[i].replaced && calls[i].overlay==garage_nofix);
        }
        uint64_t end_ns=0;
        for(size_t i=0;i<lines.size();++i) {
            const std::string& l=lines[i];
            if(l.find("{\"kind\":\"send\"")==0 && l.find("\"choice\":6,")!=std::string::npos)++choice6;
            if(l.find("{\"kind\":\"send\"")==0 && l.find("\"choice\":4,")!=std::string::npos &&
               has_text(l,"\"g3_bearing\":true"))++garage_rows;
            if(l.find("{\"kind\":\"send\"")==0 && l.find("\"choice\":3,")!=std::string::npos)assert(0);
            if(l.find("{\"kind\":\"g3_send\"")==0 && l.find("\"event\":\"start\"")!=std::string::npos) { ++starts;start_row=l; }
            if(l.find("{\"kind\":\"g3_send\"")==0 && l.find("\"event\":\"end\"")!=std::string::npos) {
                ++ends;end_row=l;end_ns=strtoull(l.c_str()+l.find("\"mono_ns\":")+10,0,10);
                garage_rows_at_end=garage_rows;
            }
            if(l.find("{\"kind\":\"g3_send_conflict\"")==0)++conflicts;
            if(l.find("{\"kind\":\"g3_store\"")==0 && restore.empty())restore=l;
        }
        printf("%s: calls=%zu bearing_overlays=%u (%u..%u ms, e6 %u) choice6_rows=%u starts=%u ends=%u conflicts=%u\n  %s\n  %s\n",
               scenario.c_str(),calls.size(),bearing,first_ms,last_ms,unsigned(e6),choice6,starts,ends,conflicts,
               start_row.c_str(),end_row.c_str());
        if(garage_nofix) {
            // The stale-side control ends the window on the wheel gap, not on
            // the first real fix; both sides use the same stepped drive.
            const bool want_stale=scenario=="g3_send_nofix_stale";
            assert(has_text(restore,"\"reason\":\"chain_depart\""));
            assert(starts==1 && ends==1 && !choice6);
            assert(has_text(end_row,garage_abort?"\"reason\":\"fault\"":
                   want_stale?"\"why\":\"wheel_stale\"":"\"why\":\"first_fix\""));
            if(want_stale) {
                // Closing ages, not just the end reason. The last wheel before
                // the wheel-only gap was offered at 5.38 s and yaw keeps
                // flowing through 5.7 s. The close must be past the 250 ms
                // wheel gap + 100 ms reorder, and no later than a healthy close
                // at exactly 400 ms: scheduling can put the close on that
                // boundary. A 400 ms cutoff mutant treats 400 as fresh and
                // closes at 420 ms, one tick later, so it still fails.
                const uint64_t close_ns=end_ns-start;
                fprintf(stderr,"paced_stale_close wheel_age_ms=%.1f yaw_age_ms=%.1f\n",
                        (close_ns-5380000000ULL)/1e6,(close_ns-5700000000ULL)/1e6);
                assert(close_ns>5730000000ULL && close_ns<=5780000000ULL &&
                       "wheel_stale must close between the 350 and 400 ms cutoffs");
                assert(close_ns>=5700000000ULL && close_ns-5700000000ULL<100000000ULL &&
                       "yaw must still be fresh at the close");
            }
            assert(bearing>=2 && "NO_FIX speed sends must carry the restored G3 bearing");
            assert(garage_rows==bearing);
            assert(first_ms>2000 && first_ms<6000 &&
                   last_ms<(want_stale?6000u:(garage_abort?9500u:garage_fix_ms)));
            assert(e6==2000000);
            printf("  combined NO_FIX journal rows=%u\n",garage_rows);
            const size_t sent_at=end_row.find("\"sent\":");
            assert(sent_at!=std::string::npos && strtoul(end_row.c_str()+sent_at+7,0,10)==garage_rows_at_end);
            // At 9 s the fault and the OEM call coincide. An overlay already selected
            // by that call can reach the worker after it wrote the end row.
            assert(garage_rows==garage_rows_at_end ||
                   (garage_abort && last_ms==9000 && garage_rows==garage_rows_at_end+1));
            const size_t stock_at=end_row.find("\"stock\":");
            assert(stock_at!=std::string::npos);
            const unsigned stock_rows=strtoul(end_row.c_str()+stock_at+8,0,10);
            // The stale window ends before the first real FIX, so it never
            // sends stock while active; the healthy window ends on that FIX.
            assert(want_stale?stock_rows==0:stock_rows>=1);
            for(const Call& c:calls) {
                if(want_stale) { if(c.ms>6000)assert(!c.bearing);continue; }
                if(c.ms==8000)assert(!c.overlay && !c.bearing && c.speed_e3==1111);
                if(c.bearing && c.ms<6000)assert(c.speed_e3==0);
                if(c.bearing && c.ms>6500)assert(c.speed_e3==10000);
                if(c.ms>=11000 && c.ms<garage_fix_ms) {
                    assert(c.bearing==!garage_abort);
                    assert(c.bearing_e6==(garage_abort?335000000u:2000000u));
                    if(!garage_abort)assert(c.overlay && c.speed_e3==10000 && c.sent_ns<end_ns);
                }
                if(c.ms>=garage_fix_ms)assert(!c.bearing);
            }
        } else if(scenario=="g3_send_off") {
            // Owner switch: no restore, no window, no overlaid send, no g3_send row.
            assert(!bearing && !choice6 && !starts && !ends && !conflicts);
            assert(restore.find("\"event\":\"off\",\"reason\":\"marker\"")!=std::string::npos);
            // Review P1: the token is swapped with the g3-off marker too.
            { char boot[37];mx5::runtime::read_boot_id(boot);
              std::ifstream tf((logs+"/"+mx5::runtime::G3_LAST_START_NAME).c_str());std::string token;std::getline(tf,token);
              assert(strlen(boot)!=36 || token==std::string("mx5g3start 1 ")+boot); }
            unlink((std::string(root)+"/"+mx5::runtime::G3_OFF_NAME).c_str());
        } else if(scenario=="g3_send_premove") {
            // The car moved 3 m before the session (never admitted to the
            // MODEL): the restored heading is not sent; the raw wheel watch's
            // pre-session distance is journaled (checked row, g3_first start).
            assert(restore.find("\"event\":\"loaded\",\"reason\":\"chain_ok\",\"g3\":\"CARRIED\"")!=std::string::npos);
            assert(!bearing && !choice6 && !starts && !ends && !conflicts);
            std::string checked,first;
            for(size_t i=0;i<lines.size();++i) {
                if(lines[i].find("{\"kind\":\"g3_store\"")==0 &&
                   lines[i].find("\"event\":\"checked\",\"reason\":\"moved_before_session\"")!=std::string::npos)
                    checked+=lines[i]+"\n";
                if(lines[i].find("{\"kind\":\"g3_first\"")==0 && lines[i].find("\"event\":\"start\"")!=std::string::npos)
                    first=lines[i];
            }
            printf("  %s  %s\n",checked.c_str(),first.c_str());
            const size_t at=checked.find("\"m_pre\":");
            assert(at!=std::string::npos && checked.find('\n')==checked.size()-1);
            const double m_pre=strtod(checked.c_str()+at+8,0);
            assert(m_pre>=2.0 && m_pre<4.0 && has_text(checked,"\"why\":\"moved\""));
            assert(has_text(first,"\"g3\":\"REJECTED\",\"reason\":\"moved_before_session\"") &&
                   has_text(first,"\"m_pre\":"));
        } else {
            assert(restore.find("\"event\":\"loaded\",\"reason\":\"chain_ok\",\"g3\":\"CARRIED\"")!=std::string::npos);
            assert(starts==1 && ends==1 && bearing>=3 && choice6==bearing);
            // Overlaid while parked (the first send precedes the window).
            assert(first_ms<=2000+pre_ms);
            // g3_send_prestill: the watch saw the car stand before the session.
            if(scenario=="g3_send_prestill") {
                std::string first;
                for(size_t i=0;i<lines.size();++i)
                    if(lines[i].find("{\"kind\":\"g3_first\"")==0 && lines[i].find("\"event\":\"start\"")!=std::string::npos)
                        first=lines[i];
                printf("  %s\n",first.c_str());
                assert(has_text(first,"\"g3\":\"CARRIED\",\"reason\":\"chain_ok\"") && has_text(first,"\"m_pre\":0.0,"));
            }
            // Generation gate (G3Send::publish, last_generation_ == generation):
            // a candidate is published only after the worker processed a FIX
            // POSITION of the current generation, so the send of the FIRST FIX
            // call after the window opened (whose POSITION the worker had not
            // yet seen when that send was decided) always leaves as the stock
            // LOCATION: stock >= 1 in the end row and the first overlaid call
            // comes later. Without the term that first send was overlaid too.
            { const size_t sat=start_row.find("\"mono_ns\":");assert(sat!=std::string::npos);
              const uint64_t start_ns=strtoull(start_row.c_str()+sat+10,0,10);
              size_t first_fix=calls.size(),first_overlay=calls.size();
              for(size_t i=0;i<calls.size();++i) {
                  if(first_fix==calls.size() && calls[i].mode==1 && calls[i].sent_ns>start_ns)first_fix=i;
                  if(first_overlay==calls.size() && calls[i].bearing)first_overlay=i;
              }
              assert(first_fix<calls.size() && !calls[first_fix].bearing && !calls[first_fix].overlay);
              assert(first_overlay<calls.size() && first_overlay>first_fix);
              const size_t at=end_row.find("\"stock\":");assert(at!=std::string::npos);
              assert(strtoull(end_row.c_str()+at+8,0,10)>=1); }
            if(scenario=="g3_send" || scenario=="g3_send_prestill") {
                // The stock trust rule itself (4 gated fixes at 2 Hz after 6 s).
                assert(e6==2000000 && start_row.find("\"h\":20,")!=std::string::npos && !conflicts);
                assert(end_row.find("\"reason\":\"trusted\",\"why\":\"stock_course\",\"by\":\"fix\"")!=std::string::npos);
            } else if(scenario=="g3_send_conflict") {
                // The conflict rule itself (8 gated fixes disagreeing by 90 deg).
                assert(e6==90000000 && conflicts==1);
                assert(end_row.find("\"reason\":\"conflict\",\"why\":\"stock_course\",\"by\":\"fix\"")!=std::string::npos);
            } else if(scenario=="g3_send_fence") {
                // The cadence fence (a send/position gap > 3 s) ends the window
                // (never re-published with the new session evidence).
                assert(end_row.find("\"reason\":\"session\",\"why\":\"cadence_fence\"")!=std::string::npos);
            } else {
                // MODEL tick abort: the window ends at once (fault), the gate closes.
                printf("g3_send_abort: gate closed %.1f ms after the fault\n",(abort_closed_ns-abort_ns)/1e6);
                assert(abort_ns && abort_closed_ns && abort_closed_ns-abort_ns<1000000000ULL);
                assert(end_row.find("\"reason\":\"fault\",\"why\":\"model_disabled\"")!=std::string::npos ||
                       end_row.find("\"reason\":\"fault\",\"why\":\"audit_fault\"")!=std::string::npos);
            }
            // Real send times: every overlaid send happened before the end row
            // (the worker writes it after the deciding call returned), and the
            // first call that started after the end row is not overlaid. One
            // exception, as g3_send.h states it: after a TICK decision the call
            // in progress read the gate open just before it closed and may be
            // overlaid once; its send can then be stamped after the end row
            // (the abort scenario, when the tick wins the race with the call
            // at 3 s). Only the first call after the row, and only once.
            const bool by_tick=end_row.find("\"by\":\"tick\"")!=std::string::npos;
            unsigned before=0,after=0,in_progress=0;
            for(size_t i=0;i<calls.size();++i) {
                if(calls[i].sent_ns<=end_ns) { before+=calls[i].bearing;continue; }
                if(calls[i].bearing) { assert(by_tick && !after);++in_progress; }
                ++after;
            }
            printf("  overlaid before the end row %u, calls after it %u (%s)\n",before,after,
                   in_progress?"the call in progress at the tick's end overlaid":"none overlaid");
            assert(in_progress<=1);
            assert(before+in_progress>=(scenario=="g3_send_abort" || scenario=="g3_send_fence"?3u:5u) && after>=3);
        }
        // Feature on/off identity (with g3_send_off): every OEM-bound payload,
        // in call order, for tests/runtime/g3_send_identity.py.
        if(const char* dump=getenv("MX5DR_G3_SENT_DUMP")) {
            FILE* out=fopen(dump,"w");assert(out);
            for(size_t i=0;i<calls.size();++i) {
                fprintf(out,"%u %d ",calls[i].ms,int(calls[i].bearing));
                for(unsigned b=0;b<48;++b)fprintf(out,"%02x",calls[i].sent_bytes[b]);
                fprintf(out,"\n");
            }
            assert(!fclose(out));
        }
        // Cleanup: every file the worker wrote below logs, then the tree.
        DIR* d=opendir(logs.c_str());assert(d);
        for(struct dirent* e;(e=readdir(d));) {
            const std::string name=e->d_name;if(name=="." || name=="..")continue;
            const std::string path=logs+"/"+name;
            if(rmdir(path.c_str()))unlink(path.c_str());
        }
        closedir(d);
        unlink(lag_marker.c_str());unlink(ws_marker.c_str());
        assert(!rmdir(logs.c_str())&&!rmdir(root));alarm(0);
        if(stepped_motion_result(sequence))return 77;
        puts("G3 bearing send runtime checks passed");
        return 0;
    }
    for(unsigned i=0;i<3;++i) if(oem_call(end_ms+200+i*200,0))++replaced_after_stop;
    const Rows rows=read_rows(logs);
    unsigned replaced_total=0;
    unsigned overlay_moving=0,overlay_stopped=0,overlay_total=0;
    for(size_t i=0;i<calls.size();++i)if(calls[i].overlay) {
        ++overlay_total;
        if(fabs(double(calls[i].speed_e3)/1000.0-kmh/3.6)<0.05*kmh/3.6)++overlay_moving;
        else if(calls[i].speed_e3==0) { ++overlay_stopped;assert(calls[i].ms>=2500); }
        else assert(calls[i].ms>=2500 && calls[i].ms<3200); // braking transition only
        assert(calls[i].accuracy_e3==8800); // original accuracy untouched
    }
    for(size_t i=0;i<calls.size();++i)if(calls[i].replaced) {
        ++replaced_total;assert(calls[i].mode==0);
        // speed is the DR wheel speed (unscaled BETA): within 5% of the stream
        // (g3_cancel replaces while parked: 0).
        if(scenario=="g3_cancel")assert(calls[i].speed_e3==0);
        else assert(fabs(double(calls[i].speed_e3)/1000.0-kmh/3.6)<0.05*kmh/3.6);
    }
    // The first mode-0 send of each loss after a FIX carries the wheel speed
    // (choice 8, validation/STALE_SPEED_2026-11-25.md); never a later one.
    unsigned loss_total=0;
    for(size_t i=0;i<calls.size();++i)if(calls[i].loss_speed) {
        ++loss_total;assert(calls[i].mode==0 && i>0 && calls[i-1].mode!=0);
        assert(calls[i].speed_e3==0 || fabs(double(calls[i].speed_e3)/1000.0-kmh/3.6)<0.05*kmh/3.6);
    }
    for(size_t i=0;i<calls.size();++i)assert(!calls[i].stale_speed);   // the fixture's stock speed is negative: no claim
    assert(rows.loss_rows==loss_total && rows.loss_first_rows>=loss_total);
    // The main drive's outages follow a fix with fresh wheels: each first
    // mode-0 send carries the wheel speed.
    if(scenario=="main")assert(loss_total>=1);
    printf("%s: loss_speed=%u loss_first_rows=%u\n",scenario.c_str(),loss_total,rows.loss_first_rows);
    printf("%s: calls=%zu replaced=%u rows_replaced=%u transitions=%zu hold=%u/%u storage_rows=%u summaries=%u last_replaced_ms=%u\n",
           scenario.c_str(),calls.size(),replaced_total,rows.replaced_rows,rows.transitions.size(),
           rows.hold_set,rows.hold_cleared,rows.storage_rows,rows.summaries,last_replaced_ms);
    for(size_t i=0;i<rows.transitions.size();++i)printf("  %s\n",rows.transitions[i].c_str());
    fflush(stdout);
    assert(rows.boot_beta_ok==1);
    {
        // GPS lag shift. The boot row says whether it is on; a moved send
        // whose only change is the coordinates is choice 9; every LOCATION
        // the shift considered says what moved it and how old the fix was
        // ("ps":[source, age ms, why]); the summary counts them.
        unsigned moved_calls=0,moved_only=0,rows9=0,rows_ps=0,rows_moved=0,boot_on=0,boot_off=0,summary_rows=0;
        unsigned long long summary_first=0;
        for(size_t i=0;i<calls.size();++i)if(calls[i].shift_m!=0) {
            ++moved_calls;
            assert(!calls[i].replaced && !calls[i].overlay);
            if(!calls[i].loss_speed && !calls[i].stale_speed && !calls[i].bearing)++moved_only;
            // Forward, and never further than the car goes in the 2.6 s a
            // fix can be old at the hook (0.60 s + at most 2 s of wait).
            assert(calls[i].shift_m>0 && calls[i].shift_m<kmh/3.6*2.6+1.0);
        }
        for(size_t i=0;i<rows.lines.size();++i) {
            const std::string& l=rows.lines[i];
            if(has_text(l,"\"gps_lag_shift\":true"))++boot_on;
            if(has_text(l,"\"gps_lag_shift\":false"))++boot_off;
            const size_t at=l.find("\"position_shift\":[");
            if(has_text(l,"\"kind\":\"beta_summary\"") && at!=std::string::npos) {
                ++summary_rows;summary_first=strtoull(l.c_str()+at+18,0,10);
            }
            if(!has_text(l,"\"kind\":\"send\""))continue;
            const size_t ps=l.find("\"ps\":[");
            if(ps!=std::string::npos) {
                ++rows_ps;
                unsigned source=9,age=0,why=99;
                assert(sscanf(l.c_str()+ps,"\"ps\":[%u,%u,%u]",&source,&age,&why)==3 && source<=4 && why<=10);
                if(source>=1 && source<=3)++rows_moved;
                // A fix is 0.60 s old at the least; an estimate at most 1 s.
                if(source==1 || source==2)assert(age>=600 && age<=3500);
                if(source==4)assert(has_text(l,"\"choice\":3,") && age<=1000);
            }
            if(has_text(l,"\"choice\":9,")) {
                ++rows9;
                assert(ps!=std::string::npos && has_text(l,"\"reason\":0,") && has_text(l,"\"mode\":1,"));
                assert(field(l,"original_hex")!=field(l,"outgoing_hex"));
                // Only the coordinates (hex 16..31) differ from the stock bytes.
                const std::string a=field(l,"original_hex"),b=field(l,"outgoing_hex");
                assert(a.size()==96 && b.size()==96 && a.substr(0,16)==b.substr(0,16) && a.substr(32)==b.substr(32));
            }
        }
        printf("%s: gps lag shift %s: moved calls=%u (coordinates only %u) rows choice9=%u ps=%u summary rows=%u first=%llu\n",
               argv[1],lag_on?"on":"off (marker)",moved_calls,moved_only,rows9,rows_ps,summary_rows,summary_first);
        if(lag_on) {
            assert(boot_on==1 && !boot_off);
            // Every FIX send of the drive at 36 km/h is moved: more than ten.
            assert(moved_only>10 && rows9==moved_only && rows_moved>=moved_calls && rows_ps>=rows_moved);
            assert(summary_rows>=1 && summary_first>=1 && summary_first<=rows9);
        } else {
            assert(boot_off==1 && !boot_on);
            assert(!moved_calls && !rows9 && !rows_ps && !summary_rows);
        }
    }
    {
        // Wheel scale (validation/WHEEL_SCALE_2026-12-11.md). The boot row says
        // whether the learner runs; on, one start row with the carried state;
        // a store row for every write of logs/wheel-scale.v1. No drive here
        // closes a 1000 m block (no block row).
        unsigned learn_on=0,learn_off=0,starts=0,blocks=0,other=0,ws_bytes=0,g3_written=0;
        std::string start_row,g3_sync_row;std::vector<std::string> stores;
        uint64_t armed_ns=0;
        for(size_t i=0;i<rows.lines.size();++i) {
            const std::string& l=rows.lines[i];
            if(has_text(l,"\"kind\":\"shadow_boot\"")) {
                if(has_text(l,",\"wheel_scale_learn\":true,"))++learn_on;
                if(has_text(l,",\"wheel_scale_learn\":false,"))++learn_off;
            }
            if(!armed_ns && l.find("{\"kind\":\"beta_state\"")==0 && field(l,"to")=="ARMED" &&
               (field(l,"from")=="SPEED_ENGAGED" || field(l,"from")=="NO_FIX"))
                armed_ns=strtoull(l.c_str()+l.find("\"mono_ns\":")+10,0,10);
            if(l.find("{\"kind\":\"g3_store\"")==0 && has_text(l,"\"event\":\"written\"")) {
                ++g3_written;
                if(has_text(l,"\"sync\":1,"))g3_sync_row=l;
            }
            if(l.find("{\"kind\":\"wheel_scale\",")!=0)continue;
            ws_bytes+=unsigned(l.size()+1);
            if(has_text(l,"\"event\":\"start\"")) { ++starts;start_row=l; }
            else if(has_text(l,"\"event\":\"block\""))++blocks;
            else if(has_text(l,"\"event\":\"store\""))stores.push_back(l);
            else ++other;
        }
        // The first DR replacement (choice 3): its speed (bytes 36..39, mm/s)
        // is the wheel speed times the k in use.
        uint32_t first_speed=0;
        for(size_t i=0;i<calls.size() && !first_speed;++i)if(calls[i].replaced)first_speed=calls[i].speed_e3;
        const double drive_s=end_ms/1000.0;
        printf("%s: wheel scale %s: boot learn on=%u off=%u start=%u block=%u store=%zu other=%u "
               "first replaced speed_e3=%u; wheel_scale rows %u B in %.1f s (%.2f B/s)\n",
               argv[1],ws_on?"on":"off (marker)",learn_on,learn_off,starts,blocks,stores.size(),other,first_speed,
               ws_bytes,drive_s,ws_bytes/drive_s);
        if(!start_row.empty())puts(start_row.c_str());
        if(ws_on)assert(learn_on==1 && !learn_off && starts==1 && !blocks && !other);
        else assert(learn_off==1 && !learn_on && !starts && !blocks && stores.empty() && !other);
        if(scenario=="main") {
            // Unscaled with the marker and with no store (k 1.000); k 1.004
            // from the carried store, within one count.
            const long expect=lround(kmh/3.6*1000.0*(ws_drive?1.004:1.0));
            assert(first_speed && labs(long(first_speed)-expect)<=1);
        }
        if(ws_drive) {
            assert(has_text(start_row,"\"event\":\"start\",\"on\":true,\"load\":\"ok\",\"k\":1.004000,"
                                      "\"sg_m\":10040.0,\"sw_m\":10000.0,\"writes\":3}"));
            // No stop and nothing learned: no write, the store as it was.
            assert(stores.empty() && read_file(ws_store)==ws_seed);
        }
        if(lag_on)assert(stores.empty() && has_text(start_row,"\"on\":true,\"load\":\"missing\",\"k\":1.000000,"
                                                               "\"sg_m\":0.0,\"sw_m\":0.0,\"writes\":0}"));
        if(ws_park || ws_g3) {
            assert(has_text(start_row,"\"load\":\"missing\",\"k\":1.000000,\"sg_m\":0.0,\"sw_m\":0.0,\"writes\":0}"));
            // The wheels are 0 from t=2000 to the end of the drive; BETA
            // overlays NO_FIX until 19 s (ARMED). A 90 s park asks for the
            // first write and the 60 s fsync rewrite, nothing else.
            const uint64_t parked_ns=start+uint64_t(PRELUDE+park_at_ms)*1000000ULL;
            const unsigned park_ms=end_ms-(PRELUDE+park_at_ms);
            assert(park_ms>=fsync_watch_ms+20000);
            const size_t expect=2;
            for(size_t i=0;i<stores.size();++i) {
                const std::string& l=stores[i];
                puts(l.c_str());
                assert(has_text(l,"\"result\":\"written\",\"stage\":\"ok\",\"step\":\"none\",\"errno\":0,"));
                assert(has_text(l,i==0?"\"sync\":0,\"k\":1.005000,\"sw_m\":10000.0,\"writes\":1}":
                                       "\"sync\":1,\"k\":1.005000,\"sw_m\":10000.0,\"writes\":2}"));
                const uint64_t t=strtoull(l.c_str()+l.find("\"t_ns\":")+7,0,10);
                assert(t>=parked_ns+5000000000ULL && armed_ns && t>=armed_ns);
                if(i)assert(t>=parked_ns+uint64_t(fsync_watch_ms)*1000000ULL);
            }
            assert(stores.size()==expect);
            mx5::navigation::WheelScaleState s;uint32_t writes=0;
            const std::string line=read_file(ws_store);
            assert(mx5::runtime::wheel_scale_decode(line.data(),line.size(),&s,&writes)==mx5::runtime::WS_LOAD_OK);
            assert(llround(s.k*1e6)==1005000 && llround(s.sg_m*10)==100500 && llround(s.sw_m*10)==100000 &&
                   writes==expect);
            assert(access((logs+"/"+mx5::runtime::WHEEL_SCALE_STORE_TEMP).c_str(),F_OK)!=0);
            // Ruling T4-b: the one-slot mailbox ran exactly the writes whose
            // results their own owners journaled. A result lost to the other
            // owner would leave its owner in flight for the rest of the drive
            // (a missing row and a missing later write).
            printf("%s: mailbox runs=%llu g3 written=%u wheel scale written=%zu\n",argv[1],
                   (unsigned long long)g3_mailbox.runs.load(),g3_written,stores.size());
            assert(g3_written==(ws_g3?2u:0u) && g3_mailbox.runs.load()==g3_written+stores.size());
            if(ws_g3) {
                // Both 60 s fsync rewrites (3 s each in this drive) fall due
                // in the same seconds: one waits for the other's result and
                // the two never overlap. Lower bounds only (no wall-clock
                // limit); the printed times show the wait.
                assert(!g3_sync_row.empty());
                const uint64_t ws_t=strtoull(stores[1].c_str()+stores[1].find("\"t_ns\":")+7,0,10);
                const uint64_t g3_start=strtoull(g3_sync_row.c_str()+g3_sync_row.find("\"start_ns\":")+11,0,10);
                const uint64_t g3_end=strtoull(g3_sync_row.c_str()+g3_sync_row.find("\"end_ns\":")+9,0,10);
                const bool ws_first=ws_t<=g3_start;
                printf("ws_g3: fsync rewrites: %s first; wheel scale result %.3f s, G3 write %.3f..%.3f s after the park\n",
                       ws_first?"wheel scale":"G3",(ws_t-parked_ns)/1e9,(g3_start-parked_ns)/1e9,(g3_end-parked_ns)/1e9);
                assert(g3_end>g3_start);
                if(!ws_first)assert(ws_t>=g3_end+2900000000ULL);
            }
        }
    }
    assert(rows.replaced_rows==replaced_total+double_send_replaced && !rows.replaced_bad_mode);
    assert(rows.overlay_rows==overlay_total);
    if(scenario=="main") {
        bool gear=false;
        for(size_t i=0;i<rows.lines.size();++i)
            if(rows.lines[i].find("\"kind\":\"send\"")!=std::string::npos &&
               rows.lines[i].find("\"type\":8,\"length\":4,")!=std::string::npos &&
               rows.lines[i].find("\"payload_hex\":\"0a000007\"}")!=std::string::npos)gear=true;
        assert(gear);
    }
    // BETA_DECISIONS 3.2: every gate evaluation is journaled.
    unsigned anchor_accepted=0,anchor_settling=0,anchor_bad_fix=0,anchor_rev_assumed=0,anchor_evaluated=0;
    for(size_t i=0;i<rows.lines.size();++i) if(rows.lines[i].find("\"kind\":\"beta_anchor\"")!=std::string::npos) {
        ++anchor_evaluated;
        if(rows.lines[i].find("\"gate\":\"ACCEPTED\"")!=std::string::npos)++anchor_accepted;
        if(rows.lines[i].find("\"gate\":\"SETTLING\"")!=std::string::npos)++anchor_settling;
        if(rows.lines[i].find("\"gate\":\"BAD_FIX\"")!=std::string::npos)++anchor_bad_fix;
        if(rows.lines[i].find("\"rev_assumed\":true")!=std::string::npos)++anchor_rev_assumed;
    }
    printf("anchor rows: evaluated=%u accepted=%u settling=%u bad_fix=%u rev_assumed=%u\n",anchor_evaluated,
           anchor_accepted,anchor_settling,anchor_bad_fix,anchor_rev_assumed);
    // Rule F: one assumption row (only without a REVERSE message), before the first seed row.
    size_t assumed_at=rows.lines.size(),seed_at=rows.lines.size();unsigned assumed_rows=0;
    for(size_t i=0;i<rows.lines.size();++i) {
        const std::string& l=rows.lines[i];
        if(l.find("\"kind\":\"beta_reverse_latch\"")!=std::string::npos &&
           l.find("\"event\":\"assumed_forward\",\"reason\":\"reverse_assumed_forward\"")!=std::string::npos) {
            assert(l.find("\"domain\":\"beta\"")!=std::string::npos && l.find("\"fixes\":[[")!=std::string::npos);
            if(!assumed_rows++)assumed_at=i;
        }
        if(seed_at==rows.lines.size() && l.find("\"kind\":\"beta_anchor\"")!=std::string::npos &&
           l.find("\"gate\":\"ACCEPTED\"")!=std::string::npos && l.find("\"h\":[1,")!=std::string::npos)seed_at=i;
    }
    printf("reverse assumed rows: %u\n",assumed_rows);
    if(no_reverse || contradict)assert(assumed_rows==1 && assumed_at<seed_at && seed_at<rows.lines.size());
    else if(scenario=="g3_fault")assert(assumed_rows==1 && assumed_at<seed_at);   // the G3 headings are tainted
    else assert(!assumed_rows);
    if(contradict) {
        size_t row_at=rows.lines.size(),withdraw_at=rows.lines.size();unsigned long long row_ns=0;
        for(size_t i=0;i<rows.lines.size();++i) {
            const std::string& l=rows.lines[i];
            if(row_at==rows.lines.size() && l.find("\"event\":\"contradicted\"")!=std::string::npos) {
                assert(l.find("\"cause\":\"reverse_message\"")!=std::string::npos &&
                       l.find("\"discarded\":true")!=std::string::npos);
                row_at=i;assert(sscanf(l.c_str()+l.find("\"mono_ns\":")+10,"%llu",&row_ns)==1);
            }
            if(l.find("\"kind\":\"beta_state\"")!=std::string::npos &&
               l.find("\"to\":\"WITHDRAWN\",\"reason\":\"assumed_forward_contradicted\"")!=std::string::npos)withdraw_at=i;
        }
        printf("contradicted row %zu, withdrawal row %zu\n",row_at,withdraw_at);
        assert(row_at<withdraw_at && withdraw_at<rows.lines.size());
        assert(has(rows,"ENGAGED>WITHDRAWN:assumed_forward_contradicted"));
        unsigned before=0,after=0;
        for(size_t i=0;i<calls.size();++i) if(calls[i].replaced) {
            if(start+uint64_t(calls[i].ms)*1000000ULL>row_ns)++after;else ++before;
        }
        printf("replaced sends before/after the contradicted row: %u/%u\n",before,after);
        assert(before>=2 && !after);
    }
    if(nofix)assert(anchor_bad_fix>=5 && !anchor_accepted);
    else if(cadence)assert(anchor_accepted>=2);
    else if(scenario=="no_anchor")assert(!anchor_accepted);
    else if(reset_scenario)
        // Forward only: the tracking gate refuses every fix while the
        // reverse latch holds (REVERSE / REVERSE_UNPROVEN), before and after
        // the reset; the rev_assumed marker must never appear (a forward
        // assumption would enable it).
        assert(anchor_evaluated>0 && !anchor_accepted && !anchor_rev_assumed);
    // Continuous position/heading maintenance needs a fresh pair, not the
    // historical 10 s settling period. Keep checking actual accepted rows.
    else assert(anchor_accepted>=1 && anchor_settling==0);
    if(!nofix && scenario!="g3_park" && scenario!="g3_garage")assert(!overlay_total);
    unsigned fence_position=0,fence_send=0;
    for(size_t i=0;i<rows.lines.size();++i) if(rows.lines[i].find("\"kind\":\"beta_cadence_fence\"")!=std::string::npos) {
        assert(rows.lines[i].find("\"assist_ready\":false")!=std::string::npos &&
               rows.lines[i].find("\"limit_ms\":3000,")!=std::string::npos);
        if(rows.lines[i].find("\"stream\":\"position\"")!=std::string::npos)++fence_position;
        if(rows.lines[i].find("\"stream\":\"send\"")!=std::string::npos)++fence_send;
    }
    printf("cadence fence rows: position=%u send=%u\n",fence_position,fence_send);
    // Only the cadence scenarios have a POSITION/SEND gap above 3 s.
    if(!cadence)assert(!fence_position && !fence_send);
    else assert(fence_position==1 && fence_send==1);
    assert(!replaced_after_stop);
    assert(rows.storage_rows>=1 && rows.summaries>=2);
    if(scenario=="main") {
        assert(first_outage_replaced>=2 && !after_hold_replaced && failed_once);
        assert(second_outage_replaced>=1 && !after_storage_replaced && storage_changed);
        assert(rows.hold_set==1 && rows.hold_cleared==1 && rows.storage_rows>=2);
        std::vector<std::string> expected;
        expected.push_back("DISABLED>ARMED:enabled");
        expected.push_back("ARMED>GPS_LOST:gps_lost");
        expected.push_back("GPS_LOST>ENGAGED:published");
        expected.push_back("ENGAGED>WITHDRAWN:send_result_hold");
        expected.push_back("WITHDRAWN>ARMED:gps_returned");
        expected.push_back("ARMED>GPS_LOST:gps_lost");
        expected.push_back("GPS_LOST>ENGAGED:published");
        expected.push_back("ENGAGED>WITHDRAWN:session_storage_changed");
        expected.push_back("WITHDRAWN>ARMED:gps_returned");
        expected.push_back("ARMED>DISABLED:capture_stop");
        assert(ordered(rows,expected) && rows.transitions.size()==expected.size());
    } else if(reset_scenario) {
        // GPS good throughout: BETA never leaves ARMED (the forward-only
        // gate refuses every fix while the reverse latch holds), so the
        // pipeline reset around the authored gap adds no transition.
        assert(!replaced_total);
        std::vector<std::string> expected;
        expected.push_back("DISABLED>ARMED:enabled");
        expected.push_back("ARMED>DISABLED:capture_stop");
        assert(ordered(rows,expected) && rows.transitions.size()==expected.size());
    } else if(scenario=="silence") {
        assert(replaced_total>=2 && !replaced_after_silence);
        assert(has(rows,"ENGAGED>WITHDRAWN:sensor_silence") && has(rows,"WITHDRAWN>DISABLED:capture_stop"));
    } else if(scenario=="disable") {
        assert(replaced_total>=2 && !replaced_after_disable);
        assert(has(rows,"ENGAGED>DISABLED:disable_next_start"));
        assert(!has(rows,"DISABLED>DISABLED:capture_stop")); // disabled once, stays disabled
        unlink((logs+"/disable-next-start").c_str());
    } else if(scenario=="fault") {
        assert(replaced_total>=2 && !replaced_after_disable);
        bool fault=false;
        for(size_t i=0;i<rows.transitions.size();++i)
            if(rows.transitions[i].compare(0,13,"ENGAGED>FAULT")==0)fault=true;
        assert(fault && rows.transitions.back().compare(0,13,"ENGAGED>FAULT")==0); // sticky
    } else if(scenario=="nofix") {
        // BETA_DECISIONS 2: the stored no-fix value receives only the wheel
        // speed (0 when stopped); no DR replacement; a real fix ends it.
        assert(!replaced_total && overlay_moving>=5 && overlay_stopped>=3 && rows.overlay_summary>=1);
        std::vector<std::string> expected;
        expected.push_back("DISABLED>ARMED:enabled");
        expected.push_back("ARMED>NO_FIX:no_fix");
        expected.push_back("NO_FIX>SPEED_ENGAGED:speed_published");
        expected.push_back("SPEED_ENGAGED>ARMED:gps_returned");
        expected.push_back("ARMED>DISABLED:capture_stop");
        assert(ordered(rows,expected) && rows.transitions.size()==expected.size());
        bool position_class=false;
        for(size_t i=0;i<rows.lines.size();++i)
            if(rows.lines[i].find("\"to\":\"SPEED_ENGAGED\"")!=std::string::npos &&
               rows.lines[i].find("\"position_class\":\"NO_FIX\",\"payload\":\"speed_only\",\"original_utc_s\":0,"
                                  "\"original_accuracy_m\":8.8")!=std::string::npos)position_class=true;
        assert(position_class);
    } else if(scenario=="nofix_rearm") {
        // A NO_FIX withdrawal is not whole-episode: overlays resume after the
        // hold cleared + 2 s and after the 5 s storage settle; the hold and
        // settle windows carry none. A real fix still ends the episode.
        printf("rearm phases: %u %u %u %u %u failed=%u\n",rearm_phase[0],rearm_phase[1],rearm_phase[2],
               rearm_phase[3],rearm_phase[4],overlay_failed);
        assert(!replaced_total && overlay_failed==1);
        assert(rearm_phase[0]>=3 && !rearm_phase[1] && rearm_phase[2]>=3 && !rearm_phase[3] && rearm_phase[4]>=3);
        assert(rows.hold_set==1 && rows.hold_cleared==1 && rows.storage_rows>=2);
        std::vector<std::string> expected;
        expected.push_back("DISABLED>ARMED:enabled");
        expected.push_back("ARMED>NO_FIX:no_fix");
        expected.push_back("NO_FIX>SPEED_ENGAGED:speed_published");
        expected.push_back("SPEED_ENGAGED>WITHDRAWN:send_result_hold");
        expected.push_back("WITHDRAWN>ARMED:rearm_after_hold");
        expected.push_back("ARMED>NO_FIX:no_fix");
        expected.push_back("NO_FIX>SPEED_ENGAGED:speed_published");
        expected.push_back("SPEED_ENGAGED>WITHDRAWN:session_storage_changed");
        expected.push_back("WITHDRAWN>ARMED:rearm_after_storage");
        expected.push_back("ARMED>NO_FIX:no_fix");
        expected.push_back("NO_FIX>SPEED_ENGAGED:speed_published");
        expected.push_back("SPEED_ENGAGED>ARMED:gps_returned");
        expected.push_back("ARMED>DISABLED:capture_stop");
        assert(ordered(rows,expected) && rows.transitions.size()==expected.size());
        // The re-arm rows are journaled with their time: hold clear + 2 s and
        // storage change + 5 s at the earliest.
        uint64_t cleared_ns=0,rearm_hold_ns=0,storage_ns=0,rearm_storage_ns=0;
        for(size_t i=0;i<rows.lines.size();++i) {
            const std::string& l=rows.lines[i];
            const size_t at=l.find("\"mono_ns\":");if(at==std::string::npos)continue;
            const uint64_t t=strtoull(l.c_str()+at+10,0,10);
            if(l.find("\"event\":\"hold_cleared\"")!=std::string::npos)cleared_ns=t;
            if(l.find("\"kind\":\"beta_state\"")==std::string::npos)continue; // not the 1 Hz summaries
            if(l.find("\"reason\":\"rearm_after_hold\"")!=std::string::npos)rearm_hold_ns=t;
            if(l.find("\"reason\":\"session_storage_changed\"")!=std::string::npos)storage_ns=t;
            if(l.find("\"reason\":\"rearm_after_storage\"")!=std::string::npos)rearm_storage_ns=t;
        }
        assert(cleared_ns && rearm_hold_ns>=cleared_ns+2000000000ULL);
        assert(storage_ns && rearm_storage_ns>=storage_ns+5000000000ULL);
    } else if(scenario=="cadence_gap_resume") {
        // The first POSITION after the 6.5 s gap is LOST and the storage is
        // unchanged: the episode resumes and the replaced position continues
        // the dead reckoning (no reset to the anchor).
        const double advance=(resume_b_lat-resume_a_lat)*111320.0,expect=kmh/3.6*(resume_b_ms-resume_a_ms)/1000.0;
        printf("cadence resume: before=%u after_gap=%u requalified=%u first after %u ms, advance %.1f m "
               "(expected %.1f m)\n",cadence_before,cadence_after_gap,cadence_requalified,resume_b_ms,advance,expect);
        assert(cadence_before>=2 && cadence_after_gap>=5 && cadence_requalified>=2);
        assert(resume_b_ms>=gap_end && std::fabs(advance-expect)<=3.0+0.01*expect);
        assert(rows.storage_rows==1);
        std::vector<std::string> expected;
        expected.push_back("DISABLED>ARMED:enabled");
        expected.push_back("ARMED>GPS_LOST:gps_lost");
        expected.push_back("GPS_LOST>ENGAGED:published");
        expected.push_back("ENGAGED>WITHDRAWN:cadence_gap");
        expected.push_back("WITHDRAWN>GPS_LOST:cadence_resumed");
        expected.push_back("GPS_LOST>ENGAGED:published");
        expected.push_back("ENGAGED>ARMED:gps_returned");
        expected.push_back("ARMED>GPS_LOST:gps_lost");
        expected.push_back("GPS_LOST>ENGAGED:published");
        expected.push_back("ENGAGED>ARMED:gps_returned");
        expected.push_back("ARMED>DISABLED:capture_stop");
        assert(ordered(rows,expected) && rows.transitions.size()==expected.size());
    } else if(scenario=="cadence_gap" || scenario=="cadence_gap_resume_storage") {
        // cadence_gap: the storage pointer did not change (as on the drive);
        // the 11 s gap passes the resume deadline, so the anchor is reset:
        // no replacement after the gap until a new gated anchor. The storage
        // variant: a reconnect during a short gap never resumes.
        printf("cadence: before=%u after_gap=%u requalified=%u\n",cadence_before,cadence_after_gap,
               cadence_requalified);
        assert(cadence_before>=2 && !cadence_after_gap && cadence_requalified>=2);
        assert(rows.storage_rows==(scenario=="cadence_gap"?1u:2u));
        std::vector<std::string> expected;
        expected.push_back("DISABLED>ARMED:enabled");
        expected.push_back("ARMED>GPS_LOST:gps_lost");
        expected.push_back("GPS_LOST>ENGAGED:published");
        expected.push_back("ENGAGED>WITHDRAWN:cadence_gap");
        expected.push_back("WITHDRAWN>ARMED:gps_returned");
        expected.push_back("ARMED>GPS_LOST:gps_lost");
        expected.push_back("GPS_LOST>ENGAGED:published");
        expected.push_back("ENGAGED>ARMED:gps_returned");
        expected.push_back("ARMED>DISABLED:capture_stop");
        assert(ordered(rows,expected) && rows.transitions.size()==expected.size());
    } else if(scenario=="cadence_gap_speed") {
        printf("cadence speed phases: %u %u %u\n",cadence_phase[0],cadence_phase[1],cadence_phase[2]);
        assert(!replaced_total && cadence_phase[0]>=3 && !cadence_phase[1] && cadence_phase[2]>=3);
        std::vector<std::string> expected;
        expected.push_back("DISABLED>ARMED:enabled");
        expected.push_back("ARMED>NO_FIX:no_fix");
        expected.push_back("NO_FIX>SPEED_ENGAGED:speed_published");
        expected.push_back("SPEED_ENGAGED>WITHDRAWN:cadence_gap");
        expected.push_back("WITHDRAWN>ARMED:rearm_after_cadence_gap");
        expected.push_back("ARMED>NO_FIX:no_fix");
        expected.push_back("NO_FIX>SPEED_ENGAGED:speed_published");
        expected.push_back("SPEED_ENGAGED>ARMED:gps_returned");
        expected.push_back("ARMED>DISABLED:capture_stop");
        assert(ordered(rows,expected) && rows.transitions.size()==expected.size());
    } else if(scenario=="withdrawn_class") {
        // BETA_DECISIONS F2: WITHDRAWN ends only with FIX or NATIVE_DR. The
        // UNDECODED callback (its ORIGINAL 0 also clears the adapter hold)
        // must not re-arm the outage, so the following mode-0 sends of the
        // same outage stay original.
        assert(first_outage_replaced>=2 && failed_once && !after_hold_replaced);
        assert(rows.hold_set==1 && rows.hold_cleared==1);
        std::vector<std::string> expected;
        expected.push_back("DISABLED>ARMED:enabled");
        expected.push_back("ARMED>GPS_LOST:gps_lost");
        expected.push_back("GPS_LOST>ENGAGED:published");
        expected.push_back("ENGAGED>WITHDRAWN:send_result_hold");
        expected.push_back("WITHDRAWN>ARMED:gps_returned");
        expected.push_back("ARMED>DISABLED:capture_stop");
        assert(ordered(rows,expected) && rows.transitions.size()==expected.size());
    } else if(scenario=="g3_park" || scenario=="g3_garage") {
        assert(!replaced_total && overlay_total>=10 && has(rows,"SPEED_ENGAGED>ARMED:gps_returned"));
    } else if(scenario=="g3_cancel") {
        assert(has(rows,"ARMED>GPS_LOST:gps_lost"));
    } else if(scenario=="g3_move") {
        assert(!replaced_total);
    } else if(scenario=="g3_stop" || scenario=="g3_fault") {
        assert(!replaced_total);
    } else if(contradict) {
        // Checked above (contradicted row, withdrawal, no replaced send after it).
        assert(has(rows,"GPS_LOST>ENGAGED:published") && has(rows,"WITHDRAWN>DISABLED:capture_stop"));
    } else if(scenario=="no_anchor") {
        assert(!replaced_total && has(rows,"ARMED>GPS_LOST:gps_lost") && !has(rows,"GPS_LOST>ENGAGED:published"));
        assert(has(rows,"GPS_LOST>DISABLED:capture_stop"));
    } else {
        // Tunnel mode (v1.0.0-beta.6, owner decision 2026-10-09): the honest
        // budget passing 40 m no longer withdraws the outage; the replacement
        // continues and the REPORTED accuracy is clamped (the honest budget is
        // journaled as accuracy_honest_m): at the 25 m tunnel reporting ceiling
        // (2026-10-12), or at 40 m with the owner marker acc-cap-off.
        assert(replaced_total>=5 && !has(rows,"ENGAGED>WITHDRAWN:budget_limit"));
        const uint32_t ceiling=cap_off?40000:25000;
        uint32_t previous=0;
        for(size_t i=0;i<calls.size();++i)if(calls[i].replaced) {
            assert(calls[i].accuracy_e3<=ceiling && calls[i].accuracy_e3+500>=previous);
            previous=calls[i].accuracy_e3;
        }
        assert(previous==ceiling);
        if(stale_diag) {
            for(unsigned k=0;k<3;++k) {
                std::ifstream tf((logs+"/trace."+char('0'+k)+".jsonl").c_str());std::string line;
                while(std::getline(tf,line))
                    assert(line.find("diag_boot")==std::string::npos && line.find("diag_episode")==std::string::npos &&
                           line.find("\"diag\":")==std::string::npos);
            }
            printf("budget_stale_diag: stale diag marker ignored, %u replaced sends at <= 25 m\n",unsigned(replaced_total));
        }
    }
    {
        // G3 record-only (validation/G3_RECORD_ONLY_2026-10-11.md). Every
        // scenario: the boot decision is journaled and nothing was stored
        // before; the sends above are checked by the unchanged assertions.
        // g3_park: the short parked write and its synced rewrite follow the
        // return from NO_FIX. The writer and worker keep up through the fsync.
        std::ifstream f((logs+"/trace.0.jsonl").c_str());std::string line;
        bool boot_field=false,missing=false,failed=false,armed_after_nofix=false,written_while_replacing=false;
        bool prev_row=false;
        unsigned written=0,written_sync=0,cancelled=0,cancelled_rename=0;double latency_ms=0,cancel_latency_ms=0;
        std::vector<std::string> garage_rows;
        std::string cancel_why,early_off_write,missing_sensor_reset;
        // reverse_reset: the reset evidence. reset_rows keeps every
        // shadow_pipeline_reset row (any reason); reset_cleared keeps the
        // beta_reverse_latch "cleared" rows the controller journals for a
        // latch clear (reason "reset" for this path).
        std::string reset_rows,reset_cleared;
        uint64_t off_begin=0,missing_sensor_ns=0;
        uint64_t lost_ns=0,cancel_end=0;
        uint64_t armed_ns=0,state_ns=0;
        uint64_t last_summary=0,max_summary_gap=0;
        std::string state="DISABLED";
        while(std::getline(f,line)) {
            if(line.find("\"kind\":\"shadow_boot\"")!=std::string::npos &&
               line.find(ws_park?",\"g3\":{\"state\":\"OFF\",\"reason\":\"marker\"}":
                         garage_off?",\"g3\":{\"state\":\"UNKNOWN\",\"reason\":\"missing\"}":
                                    ",\"g3\":{\"state\":\"UNKNOWN\",\"reason\":\"missing\",\"garage\":1}")!=std::string::npos)
                boot_field=true;
            if(line.find("{\"kind\":\"beta_state\"")==0) {
                const std::string from=field(line,"from"),to=field(line,"to");
                state_ns=strtoull(line.c_str()+line.find("\"mono_ns\":")+10,0,10);
                if(to=="GPS_LOST" && !lost_ns)lost_ns=state_ns;
                if(to=="ARMED" && (from=="SPEED_ENGAGED" || from=="NO_FIX") && !armed_after_nofix) {
                    armed_after_nofix=true;armed_ns=state_ns;
                }
                state=to;
            }
            if(line.find("{\"kind\":\"beta_summary\"")==0) {
                const size_t at=line.find("\"mono_ns\":");
                const uint64_t t=strtoull(line.c_str()+at+10,0,10);
                if(last_summary && t-last_summary>max_summary_gap)max_summary_gap=t-last_summary;
                last_summary=t;
            }
            if(g3_move && missing_sensor_reset.empty() && line.find("{\"kind\":\"shadow_pipeline_reset\"")==0 &&
               line.find("\"reason\":\"MISSING_SENSOR\"")!=std::string::npos) {
                const uint64_t reset=strtoull(line.c_str()+line.find("\"mono_ns\":")+10,0,10);
                if(reset>=move_yaw_gap_start) { missing_sensor_ns=reset;missing_sensor_reset=line; }
            }
            if(reset_scenario && line.find("{\"kind\":\"shadow_pipeline_reset\"")==0)reset_rows+=line+"\n";
            if(reset_scenario && line.find("{\"kind\":\"beta_reverse_latch\"")==0 &&
               line.find("\"event\":\"cleared\"")!=std::string::npos)reset_cleared+=line+"\n";
            if(line.find("{\"kind\":\"g3_store\"")!=0)continue;
            if(line.find("\"event\":\"missing\"")!=std::string::npos &&
               line.find(garage_off?"\"seq\":0}":"\"seq\":0,\"prev\":\"cccccccc\",\"swap\":\"lazy\"}")!=std::string::npos)prev_row=true;
            if(line.find("\"event\":\"missing\"")!=std::string::npos)missing=true;
            // ws_park: the owner marker g3-off (no G3 store at all).
            if(ws_park && line.find("\"event\":\"off\",\"reason\":\"marker\"")!=std::string::npos)missing=true;
            if(line.find("\"event\":\"token\"")!=std::string::npos) {
                if(scenario=="g3_garage")garage_rows.push_back(line+"|"+state);
                continue;
            }
            if(line.find("\"event\":\"failed\"")!=std::string::npos)failed=true;
            if(line.find("\"event\":\"cancelled\"")!=std::string::npos) {
                ++cancelled;
                if(line.find("\"reason\":\"cancelled\",\"at\":\"rename\"")!=std::string::npos) {
                    ++cancelled_rename;
                    cancel_why=field(line,"why");
                    cancel_end=strtoull(line.c_str()+line.find("\"mono_ns\":")+10,0,10);
                    cancel_latency_ms=atof(line.c_str()+line.find("\"lat_ms\":")+9);
                }
            }
            if(line.find("\"event\":\"written\"")!=std::string::npos) {
                ++written;
                if(g3_move && line.find("\"off\":1")!=std::string::npos &&
                   line.find("\"sync\":1")!=std::string::npos) {
                    const size_t at=line.find("\"start_ns\":");
                    assert(at!=std::string::npos);
                    const uint64_t began=strtoull(line.c_str()+at+11,0,10);
                    if(began>=start && began-start<uint64_t(PRELUDE+fsync_watch_ms)*1000000ULL) {
                        off_begin=began;early_off_write=line;
                    }
                }
                if(scenario=="g3_garage") {
                    // Garage carry: the first record is written while BETA
                    // overlays NO_FIX (no fsync), the departure mark while moving.
                    garage_rows.push_back(line+"|"+state);
                    continue;
                }
                if(line.find("\"sync\":1")!=std::string::npos)++written_sync;
                const size_t at=line.find("\"lat_ms\":");
                if(at!=std::string::npos)latency_ms=atof(line.c_str()+at+9);
                // The write began at least lat_ms before its result row: it
                // must have started after BETA left the replacing states.
                const uint64_t end=strtoull(line.c_str()+line.find("\"mono_ns\":")+10,0,10);
                const uint64_t begun=end-uint64_t(latency_ms*1e6);
                if(state=="GPS_LOST" || state=="ENGAGED" || state=="NO_FIX" || state=="SPEED_ENGAGED" ||
                   (scenario!="g3_cancel" && scenario!="g3_move" && scenario!="g3_stop" && scenario!="g3_fault" &&
                    (!armed_after_nofix || begun<armed_ns)))
                    written_while_replacing=true;
            }
        }
        assert(boot_field && missing && !failed && !written_while_replacing);
        mx5::runtime::G3Record stored;
        const mx5::runtime::G3Load load=mx5::runtime::g3_load(logs.c_str(),&stored);
        if(scenario=="g3_cancel") {
            // The write was in flight when the GPS was lost and was cancelled
            // before its rename; nothing was stored; writer and worker kept up.
            const uint64_t begun=cancel_end-uint64_t(cancel_latency_ms*1e6);
            printf("g3_cancel: cancelled_at_rename=%u why=%s latency_ms=%.0f begun_before_loss=%d short_writes=%u max_summary_gap_ms=%llu\n",
                   cancelled_rename,cancel_why.c_str(),cancel_latency_ms,int(begun<lost_ns),written,
                   (unsigned long long)(max_summary_gap/1000000ULL));
            // The cancel reason is the condition injected: BETA replacing.
            assert(cancelled_rename==1 && cancel_why=="beta_replacing" && cancel_latency_ms>=2900 && lost_ns &&
                   begun<lost_ns);
            // Tail retry (validation/G3_CANCEL_FLAKE_2026-10-16.md): the cancelled
            // fsync write may be requested again by this stop. After the loop
            // the motion feed ends, BETA withdraws (sensor_silence, 250-300 ms)
            // while the wheel stream is still fresh (G3_WHEEL_GAP_NS + reorder,
            // 350 ms), so the worker can post the retry in that window. The
            // store thread is never joined: the retry may still be inside its
            // 3 s fsync hook (temporary file present) when the worker has been
            // joined, and its result row is never journaled (worker gone).
            // The capture stop set the stop flag before the join, so it ends
            // at the rename gate (stopped) and removes its temporary file.
            // Wait for the store thread to finish (bounded) instead of racing it.
            for(unsigned k=0;k<80 && g3_mailbox.pending.load();++k) { struct timespec p={0,100000000};nanosleep(&p,0); }
            const bool store_idle=!g3_mailbox.pending.load();
            const int hooks=hook_calls.load();
            mx5::runtime::G3Record now_stored;
            const mx5::runtime::G3Load now_load=mx5::runtime::g3_load(logs.c_str(),&now_stored);
            const bool temp_absent=access((logs+"/"+mx5::runtime::G3_STORE_TEMP).c_str(),F_OK)!=0;
            printf("g3_cancel terms: written=%u written_sync=%u load_at_join=%d seq_at_join=%u store_idle=%d hook_calls=%d "
                   "tail_retry=%d last_stage=%s last_step=%s load=%d seq=%u temp_absent=%d\n",
                   written,written_sync,int(load),unsigned(stored.seq),int(store_idle),hooks,int(hooks>=2),
                   mx5::runtime::g3_io_stage_name(g3_mailbox.done_stage.load()),
                   mx5::runtime::g3_step_name(g3_mailbox.done_step.load()),int(now_load),unsigned(now_stored.seq),
                   int(temp_absent));
            // Only the 15 s record (no fsync) is stored; the 60 s fsync write was not renamed.
            assert(written==1 && !written_sync && load==mx5::runtime::G3_LOAD_OK && stored.seq==1);
            // A tail retry (at most one) never replaced the record: it ended at
            // the rename gate without renaming, and no temporary file is left.
            assert(store_idle && hooks>=1 && hooks<=2 &&
                   (hooks==1 || ((g3_mailbox.done_stage.load()==mx5::runtime::G3_IO_STOPPED ||
                                  g3_mailbox.done_stage.load()==mx5::runtime::G3_IO_CANCELLED) &&
                                 g3_mailbox.done_step.load()==mx5::runtime::G3_STEP_RENAME)));
            assert(now_load==mx5::runtime::G3_LOAD_OK && now_stored.seq==1 && temp_absent);
            timing_inconclusive=lag_check(scenario,max_summary_gap);
        } else if(g3_move) {
            // The car drove off (a wheel above zero) during the blocked fsync
            // step: cancelled before the rename, nothing stored.
            printf("g3_move input: yaw_gap_ms=%.1f gap_start_ms=%.1f hook_calls=%d hook_seen_ms=%d "
                   "capture_stop_ms=%.1f\n",move_yaw_gap_ns/1e6,(move_yaw_gap_start-start)/1e6,
                   hook_calls.load(),g3_inject_t<0?-1:g3_inject_t+int(PRELUDE),(stop_begin-start)/1e6);
            printf("g3_move: cancelled_at_rename=%u why=%s latency_ms=%.0f\n",cancelled_rename,cancel_why.c_str(),
                   cancel_latency_ms);
            const bool temp_absent=access((logs+"/"+mx5::runtime::G3_STORE_TEMP).c_str(),F_OK)!=0;
            if(!early_off_write.empty()) {
                if(!missing_sensor_reset.empty())puts(missing_sensor_reset.c_str());
                puts(early_off_write.c_str());
            }
            if(move_yaw_gap_ns>N::G3_YAW_HOLE_NS && missing_sensor_ns && off_begin>=missing_sensor_ns && g3_inject_t<0 &&
               hook_calls.load()==1 && !cancelled) {
                // The authored stream broke the yaw chain while parked. The early ignition-off
                // write synced the record, so the 60 s rewrite and drive-off were never exercised.
                assert(written==2 && written_sync==1 && load==mx5::runtime::G3_LOAD_OK && stored.seq==2 && temp_absent);
                puts("g3_move: inconclusive sender gap led to an early ignition-off write");
                timing_inconclusive=true;
            } else {
                assert(cancelled_rename==1 && cancel_why=="wheels_moving" && cancel_latency_ms>=2900);
                assert(written==1 && !written_sync && load==mx5::runtime::G3_LOAD_OK && stored.seq==1 && temp_absent);
            }
            assert(max_summary_gap<1600000000ULL);
        } else if(scenario=="g3_stop") {
            assert(written==1 && !written_sync && load==mx5::runtime::G3_LOAD_OK && stored.seq==1);
        } else if(scenario=="g3_fault") {
            // The tainted 60 s write was stopped before its rename by the
            // fault delivery; only the earlier 15 s record (written before the
            // taint end) is on disk, no temporary file is left.
            printf("g3_fault: runs=%llu stage=%d step=%d stored seq=%u flags=%u\n",
                   (unsigned long long)g3_mailbox.runs.load(),g3_mailbox.done_stage.load(),g3_mailbox.done_step.load(),
                   unsigned(stored.seq),unsigned(stored.flags));
            assert(g3_mailbox.runs.load()==2 && hook_calls.load()==1 &&
                   (g3_mailbox.done_stage.load()==mx5::runtime::G3_IO_STOPPED ||
                    g3_mailbox.done_stage.load()==mx5::runtime::G3_IO_CANCELLED) &&
                   g3_mailbox.done_step.load()==mx5::runtime::G3_STEP_RENAME);
            mx5::runtime::G3Record now_stored;
            assert(mx5::runtime::g3_load(logs.c_str(),&now_stored)==mx5::runtime::G3_LOAD_OK && now_stored.seq==1 &&
                   access((logs+"/"+mx5::runtime::G3_STORE_TEMP).c_str(),F_OK)!=0);
        } else if(scenario=="g3_garage") {
            for(size_t i=0;i<garage_rows.size();++i)printf("g3_garage: %s\n",garage_rows[i].c_str());
            // 0: the lazy token (this boot drove from the start: "moved"),
            //    through the store thread, before any record of this boot;
            // 1: the parked record at >= 5 s, while BETA overlays NO_FIX, no fsync;
            // 2: the same stop at 60 s with the fsync (BETA ARMED again);
            // 3: the departure mark while driving off (not cancelled by the wheels).
            assert(garage_rows.size()==4 && hook_calls.load()==1);
            assert(has_text(garage_rows[0],"\"event\":\"token\",\"reason\":\"moved\",\"result\":\"written\"") &&
                   has_text(garage_rows[0],"\"prev\":\"cccccccc\""));
            garage_rows.erase(garage_rows.begin());
            assert(has_text(garage_rows[0],"\"st\":\"S\",\"hv\":") && has_text(garage_rows[0],"\"sync\":0") &&
                   (has_text(garage_rows[0],"|SPEED_ENGAGED") || has_text(garage_rows[0],"|NO_FIX")));
            assert(has_text(garage_rows[1],"\"st\":\"S\"") && has_text(garage_rows[1],"\"sync\":1") &&
                   has_text(garage_rows[1],"|ARMED"));
            assert(has_text(garage_rows[2],"\"st\":\"M\",\"hv\":0") && has_text(garage_rows[2],"\"sync\":0"));
            // What the next boot makes of the three files this worker left.
            mx5::runtime::G3Tracker next;
            { char prev[37]="unread",chain[9]="unread";
              mx5::runtime::g3_last_start_read(logs.c_str(),prev);
              mx5::runtime::g3_chain_token(root,chain);
              next.start(clock_ns(0),true,0,"dddddddd-1111-2222-3333-444444444444",chain,mx5::runtime::g3_realtime_s(),
                         load,stored,true,prev,"lazy");
              printf("%s: next boot %s/%s prev=%.8s\n",argv[1],mx5::runtime::g3_state_name(next.state()),next.reason(),prev); }
            if(after_save_fault) {
                // The journal could not be closed: no capture.done, the end
                // token names the fault, and the departure mark of the drive
                // is still the record (the watch stored no standstill).
                std::ifstream tf((logs+"/"+mx5::runtime::G3_LAST_START_NAME).c_str());std::stringstream b;b<<tf.rdbuf();
                printf("g3_after_save_fault: stored st=%c seq=%u token=%s",stored.state,unsigned(stored.seq),b.str().c_str());
                assert(access((logs+"/capture.done").c_str(),F_OK)!=0);
                assert(!real_boot || (next.state()!=mx5::runtime::G3_CARRIED && !strcmp(next.reason(),"moving_at_end")));
                assert(load==mx5::runtime::G3_LOAD_OK && stored.state=='M' && stored.seq==3);
                assert(!real_boot || b.str()==std::string("mx5g3end 1 ")+own_boot+" journal_failed\n");
            } else if(!after_save) {
                assert(load==mx5::runtime::G3_LOAD_OK && stored.state=='M' && stored.flags==mx5::runtime::G3_FLAG_DEPART &&
                       stored.seq==3);
                assert(!real_boot || (next.state()!=mx5::runtime::G3_CARRIED && !strcmp(next.reason(),"moving_at_end")));
            } else {
                // The stop handed the heading over ("head":[deg,unc,yaw end ms])
                // and the watch stored it at the standstill: an S record of
                // this boot with the heading turned by the yaw stream after
                // the stop (-0.000658615 rad/s per count, 100 counts, 2.4 s).
                std::string end_row;
                { std::ifstream tf((logs+"/trace.0.jsonl").c_str());std::string l;
                  while(std::getline(tf,l))if(l.find("\"event\":\"observation_end\"")!=std::string::npos)end_row=l; }
                char own[37],prev[37];mx5::runtime::read_boot_id(own);
                mx5::runtime::g3_last_start_read(logs.c_str(),prev);
                printf("g3_after_save: %s\ng3_after_save: stored st=%c flags=%u seq=%u h=%d unc=%d pos_err_dm=%u prev=%.8s\n",
                       end_row.c_str(),stored.state,unsigned(stored.flags),unsigned(stored.seq),int(stored.heading_cdeg),
                       int(stored.unc_cdeg),unsigned(stored.pos_err_dm),prev);
                const unsigned heading_flags=mx5::runtime::G3_FLAG_HEADING|mx5::runtime::G3_FLAG_DEPART;
                assert(load==mx5::runtime::G3_LOAD_OK && stored.state=='S' && (stored.flags&heading_flags)==heading_flags &&
                       stored.seq==4);
                // The next boot's view: this boot is the previous product
                // boot and its record is a parked one with a heading.
                assert(strlen(own)!=36 || (!strcmp(stored.boot_id,own) && !strcmp(prev,own)));
                assert(!real_boot || (next.state()==mx5::runtime::G3_CARRIED && !strcmp(next.reason(),"chain_ok")));
                const size_t at=end_row.find("\"head\":[");
                assert(has_text(end_row,"\"reason\":\"capture_stop\",\"result\":\"watch_wheels\"") && at!=std::string::npos);
                double head_deg=0,head_unc=0;
                assert(sscanf(end_row.c_str()+at+8,"%lf,%lf,",&head_deg,&head_unc)==2);
                const double turned=-0.000658615*100*180/mx5::runtime::G3_PI*after_turn_ms/1000;
                double miss=fmod(stored.heading_cdeg/100.0-head_deg-turned,360.0);
                if(miss>180)miss-=360;
                if(miss<-180)miss+=360;
                printf("g3_after_save: turn after the stop %.2f deg, stored-expected %.2f deg\n",turned,miss);
                assert(fabs(miss)<=0.3);
                assert(stored.unc_cdeg>=int(head_unc*100)-5 && stored.unc_cdeg<=int(head_unc*100)+100);
            }
            // Review P1: the token read at start is the earlier boot's, the
            // token left on disk is this boot's.
            char boot[37];mx5::runtime::read_boot_id(boot);
            std::ifstream tf((logs+"/"+mx5::runtime::G3_LAST_START_NAME).c_str());std::string token;std::getline(tf,token);
            printf("g3_garage: prev_row=%d token=%s\n",int(prev_row),token.c_str());
            assert(prev_row && (strlen(boot)!=36 || after_save_fault || token==std::string("mx5g3start 1 ")+boot));
            Journal plain(root);
            assert(!strcmp(g3_io_block(plain,mx5::runtime::BETA_ENGAGED,clock_ns(0),true,true),"no_writer"));
            assert(!strcmp(g3_io_block(plain,mx5::runtime::BETA_SPEED_ENGAGED,clock_ns(0),false,true),"no_writer"));
            assert(!strcmp(g3_io_block(plain,mx5::runtime::BETA_ENGAGED,clock_ns(0),true,false),"beta_replacing"));
            timing_inconclusive=lag_check(scenario,max_summary_gap);   // last: every logic check above ran
        } else if(scenario=="g3_park") {
            printf("g3_park: written=%u with_fsync=%u hook_calls=%d last_latency_ms=%.0f max_summary_gap_ms=%llu fsyncs=%u\n",
                   written,written_sync,hook_calls.load(),latency_ms,(unsigned long long)(max_summary_gap/1000000ULL),
                   completed_store_fsyncs.load());
            // Review P1: the previous-product-boot token is swapped also with
            // the g3-garage-off marker (this scenario runs with it).
            { char boot[37];mx5::runtime::read_boot_id(boot);
              std::ifstream tf((logs+"/"+mx5::runtime::G3_LAST_START_NAME).c_str());std::string token;std::getline(tf,token);
              assert(garage_off && (strlen(boot)!=36 || token==std::string("mx5g3start 1 ")+boot)); }
            // The 15 s write ran no fsync (no hook call), the 60 s write did;
            // ws_park/ws_g3: the wheel scale 60 s rewrite too (the same hook).
            const unsigned fsyncs=(ws_park?0u:1u)+(ws_park || ws_g3?1u:0u);
            assert(completed_store_fsyncs.load()==fsyncs && hook_calls.load()==int(fsyncs) &&
                   "every parked rewrite must complete its real fsync");
            if(ws_park)assert(!written && !written_sync && load==mx5::runtime::G3_LOAD_MISSING);
            else assert(written==2 && written_sync==1 && latency_ms>=2900 &&
                   load==mx5::runtime::G3_LOAD_OK && stored.state=='S' &&
                   stored.seq==2 && stored.flags==(mx5::runtime::G3_FLAG_HEADING|mx5::runtime::G3_FLAG_POSITION));
            assert(max_summary_gap<1600000000ULL);
            // The idle rule as the worker evaluates it (store thread running).
            Journal plain(root);
            assert(!strcmp(g3_io_block(plain,mx5::runtime::BETA_ENGAGED,clock_ns(0)),"beta_replacing"));
            assert(!strcmp(g3_io_block(plain,mx5::runtime::BETA_GPS_LOST,clock_ns(0)),"beta_replacing"));
            assert(!strcmp(g3_io_block(plain,mx5::runtime::BETA_SPEED_ENGAGED,clock_ns(0)),"beta_replacing"));
            assert(!strcmp(g3_io_block(plain,mx5::runtime::BETA_NO_FIX,clock_ns(0)),"beta_replacing"));
            assert(!strcmp(g3_io_block(plain,mx5::runtime::BETA_ARMED,clock_ns(0)),"no_writer"));
        } else if(reset_scenario) {
            // No stop of >= 15 s: nothing is stored.
            assert(!written && !written_sync && load==mx5::runtime::G3_LOAD_MISSING);
            if(scenario=="reverse_reset") {
                // The reset evidence. Exactly one pipeline reset, the
                // MISSING_SENSOR drain reset, and its input stamp (the drain
                // watermark) must fall inside the authored gap, which offered
                // nothing for t in (5400, 5900] and resumed motion at 5920.
                printf("reverse_reset reset rows:\n%s",reset_rows.c_str());
                printf("reverse_reset latch rows:\n%s",reset_cleared.c_str());
                assert(!reset_cleared.empty());
                assert(reset_rows.find('\n')!=std::string::npos &&
                       reset_rows.find('\n',reset_rows.find('\n')+1)==std::string::npos &&
                       "exactly one shadow_pipeline_reset row");
                assert(reset_rows.find("\"reason\":\"MISSING_SENSOR\"")!=std::string::npos &&
                       reset_rows.find("\"operation\":\"drain\"")!=std::string::npos);
                const size_t input_at=reset_rows.find("\"input_ns\":");
                assert(input_at!=std::string::npos);
                const uint64_t input_ns=strtoull(reset_rows.c_str()+input_at+11,0,10);
                // Lower bound: the drain must not clear direction evidence
                // while the sensor budget still covers the last yaw offered
                // before the gap. A shortened sensor timeout would fire
                // MISSING_SENSOR inside the budget; the drain watermark must
                // be strictly later than its stamp plus the budget.
                assert(input_ns>reset_gap_yaw_ns+mx5_dr_default_config().sample_age_max_ns &&
                       "the drain watermark must be strictly later than the last pre-gap yaw plus the sensor budget");
                printf("reverse_reset: drain watermark is %.0f ms after the last pre-gap yaw (budget %u ms)\n",
                       double(input_ns-reset_gap_yaw_ns)/1e6,
                       unsigned(mx5_dr_default_config().sample_age_max_ns/1000000ULL));
                // Scenario time t is offset by the 8 s prelude: the gap
                // (5400, 5920] sits at drive +13.400..13.920 s.
                const uint64_t gap_from=start+(PRELUDE+5400)*1000000ULL;
                const uint64_t gap_to=start+(PRELUDE+5920)*1000000ULL;
                printf("reverse_reset: reset input stamp at +%.3f s of the drive (gap window 13.400..13.920)\n",
                       double(input_ns-start)/1e9);
                assert(input_ns>=gap_from && input_ns<gap_to &&
                       "the reset input stamp must fall inside the authored gap");
                // The controller journals the latch clear (reason "reset")
                // after the runtime reset row: the reverse state was really
                // dropped, and rule F stays off from the block, not from luck.
                assert(reset_cleared.find("\"reason\":\"reset\"")!=std::string::npos &&
                       reset_cleared.find('\n',reset_cleared.find('\n')+1)==std::string::npos);
            } else {
                // Control: without the authored gap the same drive must not
                // reset at all (a gap that stops producing the reset would
                // fail the reset-row assertion above instead of this).
                printf("reverse_reset_nogap reset rows:\n%s latch rows:\n%s",
                       reset_rows.c_str(),reset_cleared.c_str());
                assert(reset_rows.empty() && reset_cleared.empty());
            }
        } else assert(!written && load==mx5::runtime::G3_LOAD_MISSING);
        unlink((logs+"/"+mx5::runtime::G3_STORE_NAME).c_str());
    }
    unlink((logs+"/capture.done").c_str());rmdir((logs+"/capture.stop").c_str());
    for(unsigned i=0;i<3;++i)unlink((logs+"/trace."+char('0'+i)+".jsonl").c_str());
    // Review P1: every BETA worker start leaves its previous-boot token.
    unlink((logs+"/"+mx5::runtime::G3_LAST_START_NAME).c_str());
    unlink((logs+"/"+mx5::runtime::G3_LAST_START_TEMP).c_str());
    // Lazy token (garage carry on): every garage-on worker start marks its boot.
    unlink((logs+"/"+mx5::runtime::G3_WORKER_BOOT_NAME).c_str());
    unlink(ws_store.c_str());
    if(ws_park)unlink((std::string(root)+"/"+mx5::runtime::G3_OFF_NAME).c_str());
    if(cap_off)unlink((std::string(root)+"/acc-cap-off").c_str());
    if(cap_off)unlink((std::string(root)+"/"+mx5::runtime::TUNNEL_MAP_OFF_NAME).c_str());
    unlink((std::string(root)+"/tunnels-v1.bin").c_str());
    unlink(lag_marker.c_str());unlink(ws_marker.c_str());
    if(stale_diag)unlink((std::string(root)+"/diag").c_str());
    if(garage_off)unlink((std::string(root)+"/"+mx5::runtime::G3_GARAGE_OFF_NAME).c_str());
    assert(!rmdir(logs.c_str())&&!rmdir(root));alarm(0);
    if(paced && stepped_motion_result(sequence))timing_inconclusive=true;
    // The store arrived late under disturbance. All delivered-data checks ran.
    if(PT::lane_enabled() && g3_late)timing_inconclusive=true;
    if(timing_inconclusive) {
        // The scenario explained which timing prerequisite failed. Exit 77
        // for the bounded, logged retry of tests/runtime/run_worker_beta_timing.sh.
        printf("inconclusive host timing: %s (exit 77 for a bounded retry)\n",scenario.c_str());
        return 77;
    }
    puts("BETA runtime wiring checks passed");
    return 0;
}
