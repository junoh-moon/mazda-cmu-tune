#include "adapter.h"
#include "bus_hooks.h"
#include "runtime/lds_association_protocol.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <limits>
#include <pthread.h>

namespace mx5 { namespace adapter {
namespace {
static_assert(ATOMIC_INT_LOCK_FREE == 2, "Adapter requires lock-free 32-bit control atomics");
#if defined(__arm__)
static_assert(sizeof(VehicleData) == 12, "OEM wrapper is ARM32 only");
static_assert(offsetof(VehicleData, payload) == 4, "OEM payload offset");
static_assert(offsetof(VehicleData, length) == 8, "OEM length offset");
#endif
static_assert(sizeof(double) == 8, "OEM double width");
// Copied by value under a trylock and value-initialized everywhere; never a
// constructor call in or near the OEM path.
static_assert(__has_trivial_constructor(DrSnapshot) && __has_trivial_copy(DrSnapshot),
              "DrSnapshot must stay trivially constructible");

struct Context {
    uint32_t sequence, generation, location_count;
    int32_t original_mode;
    Provenance provenance;
    runtime::request_trace::Result request_result;
    runtime::request_trace::Trace request_trace;
    runtime::lds_association::Owned lds_association;
    bool decoded;
    PositionClass position_class;
    // This POSITION's coordinates in LOCATION units (BETA overlay match).
    int32_t latitude_e7, longitude_e7;
    bool coordinates_e7;
    // Diagnostic build (set_diag(true)) only. diag_arm: the arm of the BETA
    // candidate that replaced this call's LOCATION.
    uint8_t diag_arm;
    // First LOST POSITION after a non-LOST class (loss_first), and for a
    // FIX -> LOST transition the speed_check candidate that was current
    // right before this POSITION revoked it (handover; BETA_LOSS_SPEED).
    bool loss_first, handover_ok;
    DrSnapshot handover;
};
// Each active POSITION owns exactly one slot. A flat pool preserves the full
// request trace across the OEM call without allocating it on a small OEM stack
// or reserving eight large frames in every thread's initial-exec TLS image.
enum { CONTEXT_DEPTH_LIMIT = 8, CONTEXT_SLOT_COUNT = 64 };
struct ContextSlot { uint32_t occupied; Context frame; };
static ContextSlot context_slots[CONTEXT_SLOT_COUNT];
struct FailureContext { uint32_t sequence, generation; int32_t mode; };
struct ThreadState {
    uint32_t depth, send_depth;
    ContextSlot* slots[CONTEXT_DEPTH_LIMIT];
    // Retain the first overflow frame's identity for its corresponding SEND.
    FailureContext failures[CONTEXT_DEPTH_LIMIT+1];
    bool unavailable[CONTEXT_DEPTH_LIMIT];
};
static_assert(__has_trivial_constructor(ContextSlot) &&
              __has_trivial_constructor(ThreadState),"Context storage must be BSS/TBSS initialized");
// The shim must be loaded at process startup; only bounded slot references
// and counters live in initial-exec TLS. No dynamic allocation occurs in hooks.
static __thread ThreadState tls __attribute__((tls_model("initial-exec")));
void context_after_fork() {
    // fork copies the process pool, but only the calling thread survives.
    // Keep its live frames and reclaim orphan slots in the child's private
    // copy. This is pool bookkeeping, not general post-fork OEM readiness.
    const unsigned depth=tls.depth<CONTEXT_DEPTH_LIMIT?tls.depth:unsigned(CONTEXT_DEPTH_LIMIT);
    for(unsigned i=0;i<CONTEXT_SLOT_COUNT;++i) {
        bool retained=false;
        for(unsigned n=0;n<depth;++n)
            if(tls.slots[n]==&context_slots[i])retained=true;
        if(!retained)__atomic_store_n(&context_slots[i].occupied,0,__ATOMIC_RELEASE);
    }
    // A copied parent prediction is not a child-process candidate. Keep the
    // captured raw frame for forwarding, but revoke its selection generation.
    invalidate();
}
ContextSlot* acquire_context_slot() {
    // One bounded pass: if every claim loses, retain OEM forwarding and report
    // unavailable observation instead of waiting inside an OEM callback.
    for (unsigned i=0;i<CONTEXT_SLOT_COUNT;++i) {
        uint32_t expected=0;
        if (__atomic_compare_exchange_n(&context_slots[i].occupied,&expected,1,
                false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))
            return &context_slots[i];
    }
    return 0;
}
struct SendScope {
    SendScope() { ++tls.send_depth; }
    ~SendScope() { --tls.send_depth; }
};
static SendFunction next_send = 0;
static Options options = Options();
static bool configured = false; // Written before producers start, then immutable.
static std::atomic<unsigned> run_mode(OBSERVE), prediction_generation(1), sequence(0);
static std::atomic<int> previous_mode(-1), previous_class(-1);
// Position classification state (BETA_DECISIONS 1). Guarded by a one-shot
// try flag: a concurrent POSITION is classified UNDECODED (original), never
// waits. utc fits 32 bits until 2106; a larger value is UNDECODED.
static std::atomic<unsigned> class_busy(0);
static bool class_have_utc = false;
static uint32_t class_last_utc = 0;
static uint64_t class_last_increase_ns = 0;
static const uint64_t UTC_STALL_NS = 3000000000ULL;
static std::atomic<unsigned> fault(0);
// BETA send-result hold (design S4). Not a fault: only the BETA path reads it.
static std::atomic<unsigned> beta_hold(0);
// Upper bound for a plausible road vehicle speed in a BETA replacement.
static const double BETA_MAX_SPEED_MPS = 100.0;
static const double BETA_MAX_ACCURACY_M = 40.0;
static pthread_mutex_t snapshot_mutex = PTHREAD_MUTEX_INITIALIZER;
static DrSnapshot candidate = DrSnapshot();
static DrSnapshot nofix_bearing_candidate = DrSnapshot();
// Diagnostic build (validation/TUNNEL_REPORT_CAP_2026-10-12.md). diag_on is
// written by the worker before BETA is enabled.
static std::atomic<unsigned> diag_on(0);
// G3 bearing overlay (validation/G3_SEND_2026-10-13.md). Written by the worker
// only; 0 keeps every FIX LOCATION on the beta.14 path.
static std::atomic<unsigned> bearing_on(0);
// GPS lag shift (validation/GPS_LAG_SHIFT_2026-12-11.md). shift_on is
// written by the worker only; shift_epoch counts up where everything
// remembered must be forgotten (set_position_shift, forget_position_shift).
// The remembered fixes and the last motion table are read and written inside
// OEM calls only, under the one-shot try flag shift_busy: a concurrent call
// does not shift, never waits.
static std::atomic<unsigned> shift_on(0), shift_epoch(0), shift_busy(0);
struct ShiftFix {
    bool valid, have_last;
    bool from_write;                // measured_ns comes from the LDS write time (gps_fix_age_ns)
    int32_t latitude_e7, longitude_e7;
    double course_deg, speed_mps;   // the fix's own GPS course (-1: none) and speed
    uint64_t measured_ns;           // when the receiver measured it (hook - gps_fix_age_ns)
    uint64_t utc_seconds;           // its GPS time: the same second and place again is the same fix
    double last_north_m, last_east_m; // the last shift a send of this fix carried
};
static unsigned shift_seen_epoch = 0;
static ShiftFix shift_fix[2];       // the two newest fixes, newest first
static DrSnapshot shift_table = DrSnapshot();
static bool shift_table_ok = false;
// The newest shift any send carried and when: what a fix without a usable
// course takes while the car is still moving.
static double shift_last_north_m = 0, shift_last_east_m = 0;
static uint64_t shift_last_ns = 0;
// encode_bearing_overlay range in bearing_e6 units: (0.01, 359.99] deg.
static const int32_t BEARING_OVERLAY_MIN_E6 = 10000;
static const int32_t BEARING_OVERLAY_MAX_E6 = 359990000;

uint32_t get32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint64_t get64(const uint8_t* p) {
    return uint64_t(get32(p)) | (uint64_t(get32(p + 4)) << 32);
}
double get_double(const uint8_t* p) {
    const uint64_t bits = get64(p); double value;
    std::memcpy(&value, &bits, sizeof value); return value;
}
void put32(uint8_t* p, uint32_t v) {
    for (unsigned i = 0; i != 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
void put64(uint8_t* p, uint64_t v) {
    for (unsigned i = 0; i != 8; ++i) p[i] = uint8_t(v >> (8 * i));
}
bool scaled(double v, double scale, int32_t* out) {
    if (!std::isfinite(v)) return false;
    const double rounded = ::round(v * scale);
    if (!std::isfinite(rounded) || rounded < -2147483648.0 || rounded > 2147483647.0)
        return false;
    *out = static_cast<int32_t>(rounded); return true;
}
uint64_t now() { return options.clock ? options.clock(options.user) : 0; }
PositionClass classify(bool decoded, const PositionInput& p, uint64_t time) {
    if (!decoded) return POSITION_UNDECODED;
    if (p.mode == 0) return POSITION_LOST;
    if (p.mode == 3) return POSITION_NATIVE_DR;
    if (p.mode != 1 && p.mode != 2) return POSITION_UNDECODED;
    if (!p.utc_seconds) return POSITION_NO_FIX_STALE;
    if (p.utc_seconds > 0xffffffffULL) return POSITION_UNDECODED;
    if (class_busy.exchange(1, std::memory_order_acquire)) return POSITION_UNDECODED;
    const uint32_t utc = static_cast<uint32_t>(p.utc_seconds);
    PositionClass result;
    if (!class_have_utc || utc > class_last_utc) {
        class_have_utc = true; class_last_utc = utc; class_last_increase_ns = time;
        result = POSITION_FIX;
    } else if (utc == class_last_utc && time && class_last_increase_ns &&
               time >= class_last_increase_ns && time - class_last_increase_ns <= UTC_STALL_NS) {
        result = POSITION_FIX; // same second, not yet stalled
    } else {
        // Backwards or stalled: a new baseline, never a FIX until it increases.
        if (utc < class_last_utc) { class_last_utc = utc; class_last_increase_ns = 0; }
        result = POSITION_UTC_STALL;
    }
    class_busy.store(0, std::memory_order_release);
    return result;
}
// Revoke on every class change and (as before) every raw mode change.
// Returns the class of the previous POSITION (-1: none).
int revoke_on_transition(int mode, PositionClass cls) {
    const int before_mode = previous_mode.exchange(mode, std::memory_order_acq_rel);
    const int before_class = previous_class.exchange(int(cls), std::memory_order_acq_rel);
    if (before_mode != mode || before_class != int(cls)) invalidate();
    return before_class;
}
void emit(const Observation& event) {
    if (options.sink) options.sink(&event, options.user);
}
struct ObservationCompletion {
    bool complete;
    ObservationCompletion():complete(false) {}
    ~ObservationCompletion() {
        // A thrown callback or cancelled OEM send cannot yield a journal row.
        // Leave a sticky failure even though the veneer still frees its slot.
        if(!complete) {
            fault.store(1,std::memory_order_release);
            invalidate();
        }
    }
};
void unavailable_position(const void* input) {
    fault.store(1,std::memory_order_release);
    invalidate();
    Observation event=Observation();
    event.kind=Observation::POSITION;event.choice=ORIGINAL;
    event.reason=CONTEXT_UNAVAILABLE;
    event.request_result=runtime::request_trace::NOT_FOUND;
    if(options.request_reader)
        event.request_result=options.request_reader(input,&event.request_trace,options.user);
    if(event.request_result!=runtime::request_trace::OK)
        event.request_trace=runtime::request_trace::Trace();
    event.call_sequence=sequence.fetch_add(1,std::memory_order_relaxed)+1;
    const bool decoded=decode_position(input,&event.position);
    event.original_mode=decoded?event.position.mode:-1;
    event.mono_ns=now();
    event.position_class=classify(decoded,event.position,event.mono_ns);
    previous_mode.exchange(event.original_mode,std::memory_order_acq_rel);
    previous_class.exchange(int(event.position_class),std::memory_order_acq_rel);
    event.prediction_generation=generation();
    if(tls.depth<=CONTEXT_DEPTH_LIMIT+1)
        tls.failures[tls.depth-1]={event.call_sequence,event.prediction_generation,event.original_mode};
    if(mode()!=OFF)emit(event);
}
Context* context() {
    if (!tls.depth || tls.depth>CONTEXT_DEPTH_LIMIT) return 0;
    ContextSlot* slot=tls.slots[tls.depth-1];
    return slot?&slot->frame:0;
}
bool association_matches(const PositionContext& c,const runtime::lds_association::Owned& value) {
    namespace L=runtime::lds_association;
    return c.request_result==runtime::request_trace::OK &&
        value.result==L::MATCHED_LOCKED_FOR_SEND && value.stage==L::LOCKED_FOR_SEND &&
        value.call_sequence==c.call_sequence && value.prediction_generation==c.prediction_generation &&
        value.view_revision && value.layout_version==L::protocol::VERSION && value.source_instance && value.record_sequence &&
        value.heading_presence<=sensors::nmea_course_token::PRESENT &&
        (value.heading_presence==sensors::nmea_course_token::UNKNOWN ||
         value.fields[sensors::lds_lineage::HEADING].write_sequence) &&
        value.heading_rmc_status<=sensors::nmea_course_token::RMC_OTHER &&
        (value.heading_rmc_status==sensors::nmea_course_token::RMC_UNKNOWN ||
         value.fields[sensors::lds_lineage::HEADING].write_sequence) &&
        value.locked_observed_ns && value.request_id && value.request_epoch && value.worker_id && value.worker_epoch &&
        value.request_id==c.request_trace.request.id && value.request_epoch==c.request_trace.request.epoch &&
        value.worker_id==c.request_trace.worker.id && value.worker_epoch==c.request_trace.worker.epoch;
}
Reason choose_dr(Context& ctx, uint64_t time,
                 const runtime::session_trace::Snapshot& session, uint8_t bytes[48]) {
    if (!options.allow_assist || !options.clock || !ctx.provenance.exact_request ||
        !ctx.provenance.verified_lds || !ctx.provenance.legacy_receiver ||
        ctx.provenance.domain == Provenance::Domain::BETA)
        return BAD_PROVENANCE;
    // Negative lifecycle guard only: an observed handle grants no provenance.
    // A candidate published inside a lifecycle call must not become selectable
    // just because it carries the newly revoked generation.
    if (options.session_reader && session.result != runtime::session_trace::OBSERVED)
        return EPOCH_MISMATCH;
    if (pthread_mutex_trylock(&snapshot_mutex) != 0) return LOCK_BUSY;
    const DrSnapshot s = candidate;
    pthread_mutex_unlock(&snapshot_mutex);
    const uint32_t live_generation = prediction_generation.load(std::memory_order_acquire);
    if (ctx.generation != live_generation || s.prediction_generation != live_generation ||
        s.source_epoch != ctx.provenance.source_epoch ||
        s.session_epoch != ctx.provenance.session_epoch) return EPOCH_MISMATCH;
    // A BETA (MODEL-domain) snapshot never satisfies the qualified gate.
    if (!s.ready || !s.profile_verified || !s.input_quality_verified || !s.limits_ok || s.beta ||
        s.speed_only || s.bearing_only || s.speed_check)
        return NOT_READY;
    if (time < s.frontier_mono_ns || time > s.valid_until_mono_ns ||
        time - s.frontier_mono_ns > options.max_snapshot_age_ns) return EXPIRED;
    if (!encode_location(s, bytes)) return BAD_ENCODING;
    // This is the selection linearization check. It does not synchronize OEM teardown.
    if (prediction_generation.load(std::memory_order_acquire) != live_generation)
        return EPOCH_MISMATCH;
    return PASS;
}
// Mode::BETA send-time decision (validation/ASSIST_BETA_DESIGN_2026-10-05.md
// decision 5). The caller has already required original mode 0, a single
// non-nested LOCATION and no fault. Anything not matching passes the original.
Reason choose_beta(Context& ctx, uint64_t time,
                   const runtime::session_trace::Snapshot& session,
                   const uint8_t original[48], uint8_t bytes[48], uint8_t* arm, uint64_t* frontier_ns) {
    // Only class LOST may receive a DR position. classify() maps every
    // decoded mode 0 to LOST today; this keeps the replacement bound to the
    // class even if classification ever changes (BETA_DECISIONS 1).
    if (ctx.position_class != POSITION_LOST) return NOT_UNKNOWN;
    if (beta_hold.load(std::memory_order_acquire)) return HELD;
    if (!options.allow_beta || !options.clock ||
        ctx.provenance.domain != Provenance::Domain::BETA) return BAD_PROVENANCE;
    // Session observation is diagnostic for BETA (it may be explicitly
    // declined next to a third-party shim), but a lifecycle transition,
    // ambiguity, fault or a closed handle still passes the original.
    // UNOBSERVED is acceptable only when the installation explicitly declined
    // session observation (known third-party shim); otherwise it means the
    // fence is missing and the original passes.
    if (session.result != runtime::session_trace::OBSERVED &&
        !(session.result == runtime::session_trace::UNOBSERVED && options.sessions_declined))
        return EPOCH_MISMATCH;
    if (pthread_mutex_trylock(&snapshot_mutex) != 0) return LOCK_BUSY;
    const DrSnapshot s = candidate;
    pthread_mutex_unlock(&snapshot_mutex);
    const uint32_t live_generation = prediction_generation.load(std::memory_order_acquire);
    if (ctx.generation != live_generation || s.prediction_generation != live_generation ||
        s.source_epoch != ctx.provenance.source_epoch ||
        s.session_epoch != ctx.provenance.session_epoch) return EPOCH_MISMATCH;
    if (!s.ready || !s.beta || s.speed_only || s.bearing_only || s.speed_check) return NOT_READY;
    if (time < s.frontier_mono_ns || time > s.valid_until_mono_ns ||
        time - s.frontier_mono_ns > options.max_snapshot_age_ns) return EXPIRED;
    // Never clamp here: above the limit the original passes. Any reduced
    // report (stopped rule, tunnel reporting ceiling) is decided and
    // journaled by the worker before publication; it is always <= this limit.
    if (!(s.accuracy_m <= BETA_MAX_ACCURACY_M)) return NOT_READY;
    if (!encode_beta_location(s, original, bytes)) return BAD_ENCODING;
    if (prediction_generation.load(std::memory_order_acquire) != live_generation)
        return EPOCH_MISMATCH;
    *arm = s.diag_arm;
    *frontier_ns = s.frontier_mono_ns;
    return PASS;
}
Reason check_bearing_snapshot(const DrSnapshot& s, const Context& ctx, uint32_t generation, uint64_t time) {
    if (ctx.generation != generation || s.prediction_generation != generation ||
        s.source_epoch != ctx.provenance.source_epoch ||
        s.session_epoch != ctx.provenance.session_epoch) return EPOCH_MISMATCH;
    if (!s.ready || !s.beta || !s.bearing_only || s.speed_only || s.speed_check) return NOT_READY;
    if (time < s.frontier_mono_ns || time > s.valid_until_mono_ns ||
        time - s.frontier_mono_ns > options.max_snapshot_age_ns) return EXPIRED;
    return PASS;
}
// NO_FIX (BETA_DECISIONS 2): match this POSITION's coordinates and overlay
// wheel speed. An eligible G3 garage bearing can accompany that speed.
Reason choose_beta_speed(Context& ctx, uint64_t time,
                         const runtime::session_trace::Snapshot& session,
                         const uint8_t original[48], uint8_t bytes[48], bool* g3_bearing) {
    if (beta_hold.load(std::memory_order_acquire)) return HELD;
    if (!options.allow_beta || !options.clock ||
        ctx.provenance.domain != Provenance::Domain::BETA) return BAD_PROVENANCE;
    if (session.result != runtime::session_trace::OBSERVED &&
        !(session.result == runtime::session_trace::UNOBSERVED && options.sessions_declined))
        return EPOCH_MISMATCH;
    // The LOCATION must be the one built from this POSITION (e7 rounding or
    // truncation: one unit, about 1 cm).
    if (!ctx.coordinates_e7) return OVERLAY_MISMATCH;
    const int64_t dlat = int64_t(int32_t(get32(original + 8))) - ctx.latitude_e7;
    const int64_t dlon = int64_t(int32_t(get32(original + 12))) - ctx.longitude_e7;
    if (dlat < -1 || dlat > 1 || dlon < -1 || dlon > 1) return OVERLAY_MISMATCH;
    if (pthread_mutex_trylock(&snapshot_mutex) != 0) return LOCK_BUSY;
    const DrSnapshot s = candidate;
    const bool g3_open = bearing_on.load(std::memory_order_acquire) != 0;
    DrSnapshot bearing;
    if (g3_open) bearing = nofix_bearing_candidate;
    pthread_mutex_unlock(&snapshot_mutex);
    const uint32_t live_generation = prediction_generation.load(std::memory_order_acquire);
    if (ctx.generation != live_generation || s.prediction_generation != live_generation ||
        s.source_epoch != ctx.provenance.source_epoch ||
        s.session_epoch != ctx.provenance.session_epoch) return EPOCH_MISMATCH;
    if (!s.ready || !s.beta || !s.speed_only || s.bearing_only || s.speed_check) return NOT_READY;
    if (time < s.frontier_mono_ns || time > s.valid_until_mono_ns ||
        time - s.frontier_mono_ns > options.max_snapshot_age_ns) return EXPIRED;
    // Nothing to correct: the original shows no speed and the wheels stand.
    const bool original_speed = original[32] != 0 && int32_t(get32(original + 36)) > 0;
    if (!original_speed && (s.stopped || !(s.speed_mps > 0))) return OVERLAY_NOT_NEEDED;
    if (!encode_speed_overlay(s, original, bytes)) return BAD_ENCODING;
    const bool combined = g3_open && check_bearing_snapshot(bearing, ctx, live_generation, time) == PASS &&
                          encode_bearing_overlay(bearing, bytes, bytes);
    if (prediction_generation.load(std::memory_order_acquire) != live_generation)
        return EPOCH_MISMATCH;
    *g3_bearing = combined;
    return PASS;
}
// Mode::BETA, class FIX, only while the worker armed the G3 bearing overlay
// (validation/G3_SEND_2026-10-13.md). The original position, accuracy, speed
// and timestamps stay; only hasBearing/bearing take the carried heading, and
// only when this LOCATION carries this POSITION's coordinates.
Reason choose_beta_bearing(Context& ctx, uint64_t time,
                           const runtime::session_trace::Snapshot& session,
                           const uint8_t original[48], uint8_t bytes[48]) {
    if (ctx.position_class != POSITION_FIX) return NOT_UNKNOWN;
    if (beta_hold.load(std::memory_order_acquire)) return HELD;
    if (!options.allow_beta || !options.clock ||
        ctx.provenance.domain != Provenance::Domain::BETA) return BAD_PROVENANCE;
    if (session.result != runtime::session_trace::OBSERVED &&
        !(session.result == runtime::session_trace::UNOBSERVED && options.sessions_declined))
        return EPOCH_MISMATCH;
    if (!ctx.coordinates_e7) return OVERLAY_MISMATCH;
    const int64_t dlat = int64_t(int32_t(get32(original + 8))) - ctx.latitude_e7;
    const int64_t dlon = int64_t(int32_t(get32(original + 12))) - ctx.longitude_e7;
    if (dlat < -1 || dlat > 1 || dlon < -1 || dlon > 1) return OVERLAY_MISMATCH;
    if (pthread_mutex_trylock(&snapshot_mutex) != 0) return LOCK_BUSY;
    const DrSnapshot s = candidate;
    pthread_mutex_unlock(&snapshot_mutex);
    const uint32_t live_generation = prediction_generation.load(std::memory_order_acquire);
    const Reason reason = check_bearing_snapshot(s, ctx, live_generation, time);
    if (reason != PASS) return reason;
    if (!encode_bearing_overlay(s, original, bytes)) return BAD_ENCODING;
    if (prediction_generation.load(std::memory_order_acquire) != live_generation)
        return EPOCH_MISMATCH;
    return PASS;
}
bool stock_speed_e3(const uint8_t original[48], int32_t* out) {
    *out = int32_t(get32(original + 36));
    return original[32] != 0 && *out >= 0;
}
int32_t e3(double mps) {
    int32_t v;
    return scaled(mps, 1000, &v) ? v : -1;
}
// Mode::BETA, class FIX, no G3 bearing window (validation/STALE_SPEED_2026-11-25.md,
// owner approved 2026-11-25). The original position, accuracy, bearing and
// timestamps stay; only hasSpeed/speed take the wheel speed, and only when
// the stock speed lies outside the speed_check band by more than the margin
// and this LOCATION carries this POSITION's coordinates.
Reason choose_stale_speed(Context& ctx, uint64_t time,
                          const runtime::session_trace::Snapshot& session,
                          const uint8_t original[48], uint8_t bytes[48], Observation* event) {
    if (beta_hold.load(std::memory_order_acquire)) return HELD;
    if (!options.allow_beta || !options.clock ||
        ctx.provenance.domain != Provenance::Domain::BETA) return BAD_PROVENANCE;
    if (session.result != runtime::session_trace::OBSERVED &&
        !(session.result == runtime::session_trace::UNOBSERVED && options.sessions_declined))
        return EPOCH_MISMATCH;
    if (!ctx.coordinates_e7) return OVERLAY_MISMATCH;
    const int64_t dlat = int64_t(int32_t(get32(original + 8))) - ctx.latitude_e7;
    const int64_t dlon = int64_t(int32_t(get32(original + 12))) - ctx.longitude_e7;
    if (dlat < -1 || dlat > 1 || dlon < -1 || dlon > 1) return OVERLAY_MISMATCH;
    if (pthread_mutex_trylock(&snapshot_mutex) != 0) return LOCK_BUSY;
    const DrSnapshot s = candidate;
    pthread_mutex_unlock(&snapshot_mutex);
    const uint32_t live_generation = prediction_generation.load(std::memory_order_acquire);
    if (ctx.generation != live_generation || s.prediction_generation != live_generation ||
        s.source_epoch != ctx.provenance.source_epoch ||
        s.session_epoch != ctx.provenance.session_epoch) return EPOCH_MISMATCH;
    if (!s.ready || !s.beta || !s.speed_check || s.speed_only || s.bearing_only) return NOT_READY;
    if (time < s.frontier_mono_ns || time > s.valid_until_mono_ns ||
        time - s.frontier_mono_ns > options.max_snapshot_age_ns) return EXPIRED;
    if (!std::isfinite(s.band_lo_mps) || !std::isfinite(s.band_hi_mps) || s.band_lo_mps < 0 ||
        s.band_hi_mps < s.band_lo_mps || !std::isfinite(s.band_now_mps) || s.band_now_mps < 0) return NOT_READY;
    event->band_lo_e3 = e3(s.band_lo_mps); event->band_hi_e3 = e3(s.band_hi_mps);
    event->wheel_e3 = e3(s.stopped ? 0.0 : s.speed_mps);
    int32_t stock;
    if (!stock_speed_e3(original, &stock)) {
        event->speed_check = SPEED_CHECK_NO_STOCK; return OVERLAY_NOT_NEEDED;
    }
    const double v = stock / 1000.0;
    if (speed_in_wheel_band(v,s.band_lo_mps,s.band_hi_mps,s.band_now_mps)) {
        event->speed_check = SPEED_CHECK_IN_BAND; return OVERLAY_NOT_NEEDED;
    }
    event->speed_check = SPEED_CHECK_STALE;
    if (!encode_speed_overlay(s, original, bytes)) return BAD_ENCODING;
    if (prediction_generation.load(std::memory_order_acquire) != live_generation)
        return EPOCH_MISMATCH;
    return PASS;
}
// Mode::BETA, the first LOST LOCATION of a loss when choose_beta cannot
// replace it (validation/STALE_SPEED_2026-11-25.md, owner approved
// 2026-11-25): the speed_check candidate handed over by this POSITION's
// FIX -> LOST transition gives only hasSpeed/speed, as the NO_FIX overlay
// does; position, accuracy, bearing and timestamps stay the stock's. Like
// choose_beta (and unlike the FIX/NO_FIX overlays) the mode-0 LOCATION is
// tied to its POSITION by the call context only: in 9 of 96 stored first
// mode-0 sends its frozen coordinates were not the POSITION's.
Reason choose_loss_speed(Context& ctx, uint64_t time,
                         const runtime::session_trace::Snapshot& session,
                         const uint8_t original[48], uint8_t bytes[48]) {
    if (!ctx.handover_ok) return NOT_READY;
    if (beta_hold.load(std::memory_order_acquire)) return HELD;
    if (!options.allow_beta || !options.clock ||
        ctx.provenance.domain != Provenance::Domain::BETA) return BAD_PROVENANCE;
    if (session.result != runtime::session_trace::OBSERVED &&
        !(session.result == runtime::session_trace::UNOBSERVED && options.sessions_declined))
        return EPOCH_MISMATCH;
    const DrSnapshot& s = ctx.handover;
    // Nothing revoked since this POSITION (hold, storage change, fence).
    const uint32_t live_generation = prediction_generation.load(std::memory_order_acquire);
    if (ctx.generation != live_generation || s.source_epoch != ctx.provenance.source_epoch ||
        s.session_epoch != ctx.provenance.session_epoch) return EPOCH_MISMATCH;
    if (!s.ready || !s.beta || !s.speed_check || s.speed_only || s.bearing_only) return NOT_READY;
    if (time < s.frontier_mono_ns || time > s.valid_until_mono_ns ||
        time - s.frontier_mono_ns > options.max_snapshot_age_ns) return EXPIRED;
    const bool original_speed = original[32] != 0 && int32_t(get32(original + 36)) > 0;
    if (!original_speed && (s.stopped || !(s.speed_mps > 0))) return OVERLAY_NOT_NEEDED;
    if (!encode_speed_overlay(s, original, bytes)) return BAD_ENCODING;
    if (prediction_generation.load(std::memory_order_acquire) != live_generation)
        return EPOCH_MISMATCH;
    return PASS;
}
// Diagnostic observation of one type-21 send while set_diag(true): records
// the original number_in_use, the presence word and the arm of this call's
// BETA LOCATION replacement. Never changes the send (the beta.12 S5 rewrite
// is retired, validation/TUNNEL_REPORT_CAP_2026-10-12.md).
void diag_satellite(const Context* ctx, bool reentrant, const VehicleData* data, Observation* event) {
    event->diag_sat = true;
    const uint8_t* p = static_cast<const uint8_t*>(data->payload);
    if (p && data->length >= 8) {
        event->diag_sat_before = event->diag_sat_after = get32(p);
        event->diag_sat_presence = get32(p + 4);
    } else event->diag_sat_short = true;
    if (ctx) event->diag_arm = ctx->diag_arm;
    DiagSatOutcome outcome;
    if (!ctx) outcome = DIAG_SAT_NO_CONTEXT;
    else if (reentrant || tls.depth != 1) outcome = DIAG_SAT_NESTED;
    else outcome = ctx->diag_arm == DIAG_ARM_CONTROL ? DIAG_SAT_ARM_CONTROL :
        ctx->diag_arm == DIAG_ARM_CAP ? DIAG_SAT_ARM_CAP : DIAG_SAT_NO_REPLACEMENT;
    event->diag_sat_outcome = uint8_t(outcome);
}
void beta_signal(const char* what) {
    if (options.beta_event) options.beta_event(options.user, what);
}
}

bool configure(SendFunction next, const Options& opt) {
    if (configured || !next || next == &send_vehicle_data ||
        next == &mx5_send_vehicle_data) return false;
    if (opt.allow_assist && (!opt.clock || !opt.provenance || !opt.max_snapshot_age_ns))
        return false;
    if (opt.allow_beta && (!opt.clock || !opt.provenance || !opt.max_snapshot_age_ns ||
                           !opt.beta_event))
        return false;
    const int saved_errno=errno;
    // Best effort at initialization, outside OEM hooks. If libc cannot
    // register the handler, a fork child may retain orphan slots; exhaustion
    // still records CONTEXT_UNAVAILABLE and forwards the OEM call unchanged.
    (void)pthread_atfork(0,0,context_after_fork);
    errno=saved_errno;
    next_send = next; options = opt; configured = true; return true;
}
bool prepare_bus_hooks(const BusBindings& bindings) {
    return prepare_bus_hooks(bindings,&invalidate);
}
bool set_mode(Mode requested) {
    if (requested < OFF || requested > BETA ||
        (requested == ASSIST && !options.allow_assist) ||
        (requested == BETA && !options.allow_beta)) return false;
    invalidate();
    run_mode.store(static_cast<unsigned>(requested), std::memory_order_release);
    return true;
}
Mode mode() { return static_cast<Mode>(run_mode.load(std::memory_order_acquire)); }
void set_diag(bool on) { diag_on.store(on ? 1u : 0u, std::memory_order_release); }
bool diag() { return diag_on.load(std::memory_order_acquire) != 0; }
void set_bearing_overlay(bool on) { bearing_on.store(on ? 1u : 0u, std::memory_order_release); }
void set_position_shift(bool on) {
    // The hooks forget the remembered fixes and the table at their next call.
    if (on) shift_epoch.fetch_add(1, std::memory_order_acq_rel);
    shift_on.store(on ? 1u : 0u, std::memory_order_release);
}
bool position_shift() { return shift_on.load(std::memory_order_acquire) != 0; }
void forget_position_shift() { shift_epoch.fetch_add(1, std::memory_order_acq_rel); }
bool bearing_overlay() { return bearing_on.load(std::memory_order_acquire) != 0; }
const char* diag_arm_name(DiagArm a) {
    // A20 and S5: beta.12 values, retired (never assigned).
    static const char* const names[]={"NONE","CONTROL","A20","S5","CAP"};
    return unsigned(a)<sizeof names/sizeof names[0]?names[a]:"UNKNOWN";
}
const char* diag_sat_outcome_name(DiagSatOutcome o) {
    static const char* const names[]={"none","applied","arm_control","arm_a20","no_replacement",
        "no_context","nested","exhausted","context_mismatch","bad_length","bad_presence",
        "unexpected_value","location_failed","busy","disabled","arm_cap"};
    return unsigned(o)<sizeof names/sizeof names[0]?names[o]:"unknown";
}
uint32_t invalidate() {
    unsigned old = prediction_generation.fetch_add(1, std::memory_order_acq_rel);
    // Never allow wraparound to revive a previous generation.
    if (old == std::numeric_limits<unsigned>::max()) fault.store(1, std::memory_order_release);
    return old + 1;
}
uint32_t invalidate_if_generation(uint32_t owned) {
    if (!owned || owned == std::numeric_limits<unsigned>::max()) {
        fault.store(1, std::memory_order_release);return 0;
    }
    unsigned current=prediction_generation.load(std::memory_order_acquire);
    for (;;) {
        if (current>owned) return current;
        if (current<owned) return 0;
        if (prediction_generation.compare_exchange_weak(current,owned+1,
                std::memory_order_acq_rel,std::memory_order_acquire)) return owned+1;
    }
}
uint32_t generation() { return prediction_generation.load(std::memory_order_acquire); }
bool faulted() { return fault.load(std::memory_order_acquire)!=0; }
bool beta_held() { return beta_hold.load(std::memory_order_acquire)!=0; }
#ifdef MX5DR_TEST_ASSIST_REVOKE
extern "C" void mx5dr_test_assist_published_empty();
#endif
static bool publish_candidate(const DrSnapshot& snapshot, DrSnapshot& slot) {
    if (!configured || snapshot.prediction_generation != generation() ||
        fault.load(std::memory_order_acquire)) return false;
    pthread_mutex_lock(&snapshot_mutex); // Worker API, never used by the hook.
    const bool current = snapshot.prediction_generation == generation();
    if (current) slot = snapshot;
    pthread_mutex_unlock(&snapshot_mutex);
#ifdef MX5DR_TEST_ASSIST_REVOKE
    if(current && &slot==&candidate && !snapshot.ready)mx5dr_test_assist_published_empty();
#endif
    return current;
}
bool publish_snapshot(const DrSnapshot& snapshot) {
    return publish_candidate(snapshot, candidate);
}
bool publish_nofix_bearing(const DrSnapshot& snapshot) {
    return publish_candidate(snapshot, nofix_bearing_candidate);
}
bool decode_position(const void* raw, PositionInput* out) {
    if (!raw || !out) return false;
    const uint8_t* p = static_cast<const uint8_t*>(raw);
    // Borrowed OEM input: exact verified call ABI, not arbitrary-pointer probing.
    out->mode = static_cast<int32_t>(get32(p)); out->utc_seconds = get64(p + 8);
    out->latitude_deg = get_double(p + 16); out->longitude_deg = get_double(p + 24);
    out->altitude_m = static_cast<int32_t>(get32(p + 32));
    out->heading_deg = get_double(p + 40); out->velocity_kmh = get_double(p + 48);
    out->horizontal = get_double(p + 56); out->vertical = get_double(p + 64);
    return true;
}
bool encode_location(const DrSnapshot& in, uint8_t out[48]) {
    if (!out || !std::isfinite(in.latitude_deg) || in.latitude_deg < -90 ||
        in.latitude_deg > 90 || !std::isfinite(in.longitude_deg) ||
        !std::isfinite(in.speed_mps) || in.speed_mps < 0 || !in.derived_utc_ns)
        return false;
    double lon = std::fmod(in.longitude_deg + 180.0, 360.0);
    if (lon < 0) lon += 360.0;
    lon -= 180.0;
    int32_t lat_e7, lon_e7, speed_e3, bearing_e6 = 0;
    if (!scaled(in.latitude_deg, 1e7, &lat_e7) || !scaled(lon, 1e7, &lon_e7) ||
        !scaled(in.stopped ? 0.0 : in.speed_mps, 1000, &speed_e3)) return false;
    if (!in.stopped) {
        if (!std::isfinite(in.travel_bearing_deg)) return false;
        double bearing = std::fmod(in.travel_bearing_deg, 360.0);
        if (bearing < 0) bearing += 360.0;
        if (!scaled(bearing, 1e6, &bearing_e6)) return false;
        if (bearing_e6 == 360000000) bearing_e6 = 0;
    }
    if (lon_e7 == 1800000000) lon_e7 = -1800000000;
    std::memset(out, 0, 48);
    put64(out, in.derived_utc_ns); put32(out + 8, uint32_t(lat_e7));
    put32(out + 12, uint32_t(lon_e7)); out[32] = 1;
    put32(out + 36, uint32_t(speed_e3)); out[40] = in.stopped ? 0 : 1;
    put32(out + 44, uint32_t(bearing_e6));
    return true;
}
bool encode_speed_overlay(const DrSnapshot& in, const uint8_t original[48], uint8_t out[48]) {
    if (!out || !original || !std::isfinite(in.speed_mps) || in.speed_mps < 0 ||
        in.speed_mps > BETA_MAX_SPEED_MPS) return false;
    int32_t speed_e3;
    if (!scaled(in.stopped ? 0.0 : in.speed_mps, 1000, &speed_e3)) return false;
    std::memcpy(out, original, 48);
    out[32] = 1; put32(out + 36, uint32_t(speed_e3));
    return true;
}
bool encode_bearing_overlay(const DrSnapshot& in, const uint8_t original[48], uint8_t out[48]) {
    if (!out || !original || !std::isfinite(in.travel_bearing_deg)) return false;
    double b = std::fmod(in.travel_bearing_deg, 360.0);
    if (b < 0) b += 360.0;
    int32_t bearing_e6;
    if (!scaled(b, 1e6, &bearing_e6)) return false;
    // North within 0.01 deg on either side (including exactly 0 and a value
    // that rounds to 360) is sent as 359.99.
    if (bearing_e6 <= BEARING_OVERLAY_MIN_E6 || bearing_e6 > BEARING_OVERLAY_MAX_E6)
        bearing_e6 = BEARING_OVERLAY_MAX_E6;
    if (in.require_distant_stock) {
        // The speed overlay preserves the original bearing bytes. Compare the
        // two wire values on the circle before changing either bearing field.
        const uint32_t stock = get32(original + 44);
        if (!original[40] || stock > 360000000) return false;
        const int32_t delta = std::abs(int32_t(stock) - bearing_e6);
        if (delta <= 120000000 || delta >= 240000000) return false;
    }
    if (out != original) std::memcpy(out, original, 48);
    out[40] = 1; put32(out + 44, uint32_t(bearing_e6));
    return true;
}
const char* position_class_name(PositionClass c) {
    static const char* const names[]={"UNDECODED","NO_FIX","FIX","LOST","NATIVE_DR","UTC_STALL"};
    return unsigned(c)<sizeof names/sizeof names[0]?names[c]:"UNKNOWN";
}
bool encode_beta_location(const DrSnapshot& in, const uint8_t original[48], uint8_t out[48]) {
    if (!out || !original || !std::isfinite(in.latitude_deg) || in.latitude_deg < -90 ||
        in.latitude_deg > 90 || !std::isfinite(in.longitude_deg) ||
        in.longitude_deg < -180 || in.longitude_deg > 180 ||
        !std::isfinite(in.accuracy_m) || !(in.accuracy_m > 0) ||
        in.accuracy_m > BETA_MAX_ACCURACY_M || !std::isfinite(in.speed_mps) ||
        in.speed_mps < 0 || in.speed_mps > BETA_MAX_SPEED_MPS) return false;
    int32_t lat_e7, lon_e7, speed_e3, bearing_e6 = 0;
    if (!scaled(in.latitude_deg, 1e7, &lat_e7) || !scaled(in.longitude_deg, 1e7, &lon_e7) ||
        !scaled(in.stopped ? 0.0 : in.speed_mps, 1000, &speed_e3)) return false;
    if (!in.stopped) {
        const double b = in.travel_bearing_deg;
        if (!std::isfinite(b) || b < 0 || b >= 360) return false;
        if (!scaled(b, 1e6, &bearing_e6)) return false;
        // Same range as encode_bearing_overlay, (0.01, 359.99] deg: never
        // exactly 0 or 360 (validation/V1_A_PRODUCT_HARDENING_2026-10-18.md).
        if (bearing_e6 <= BEARING_OVERLAY_MIN_E6 || bearing_e6 > BEARING_OVERLAY_MAX_E6)
            bearing_e6 = BEARING_OVERLAY_MAX_E6;
    }
    if (lon_e7 == 1800000000) lon_e7 = -1800000000;
    // ceil keeps the reported radius at or above the calibrated budget.
    const double accuracy_e3 = std::ceil(in.accuracy_m * 1000.0);
    if (!(accuracy_e3 >= 1) || accuracy_e3 > BETA_MAX_ACCURACY_M * 1000.0) return false;
    std::memcpy(out, original, 48);
    put32(out + 8, uint32_t(lat_e7)); put32(out + 12, uint32_t(lon_e7));
    out[16] = 1; put32(out + 20, uint32_t(accuracy_e3));
    out[32] = 1; put32(out + 36, uint32_t(speed_e3));
    out[40] = in.stopped ? 0 : 1; put32(out + 44, uint32_t(bearing_e6));
    return true;
}
// ---- GPS lag shift (validation/GPS_LAG_SHIFT_2026-12-11.md) ----
struct ShiftGuard {
    bool held;
    ShiftGuard() : held(!shift_busy.exchange(1, std::memory_order_acq_rel)) {
        const unsigned epoch = shift_epoch.load(std::memory_order_acquire);
        if (held && shift_seen_epoch != epoch) {
            shift_fix[0] = shift_fix[1] = ShiftFix(); shift_table_ok = false; shift_last_ns = 0;
            shift_seen_epoch = epoch;
        }
    }
    ~ShiftGuard() { if (held) shift_busy.store(0, std::memory_order_release); }
};
// Under the guard. A motion table stays usable for MOTION_TABLE_MAX_AGE_NS
// whatever happens to its candidate afterwards: it says how the car moved, it
// claims no position.
static void shift_keep_table(const DrSnapshot& s, uint32_t generation) {
    if (s.ready && s.beta && s.speed_check && s.motion_slots > 0 && s.motion_slots <= MOTION_SLOTS &&
        s.prediction_generation == generation) { shift_table = s; shift_table_ok = true; }
}
// Under the guard, POSITION hook: remember a fix and when it was measured.
static void shift_remember(const Context& ctx, const Observation& event) {
    if (ctx.position_class != POSITION_FIX || !ctx.decoded || !ctx.coordinates_e7) return;
    ShiftFix f = ShiftFix();
    const uint64_t age = gps_fix_age_ns(event.mono_ns, ctx.lds_association, &f.from_write);
    if (event.mono_ns <= age) return;
    const PositionInput& p = event.position;
    f.valid = true; f.latitude_e7 = ctx.latitude_e7; f.longitude_e7 = ctx.longitude_e7;
    f.course_deg = gps_fix_course_deg(p.heading_deg, ctx.lds_association);
    f.speed_mps = (std::isfinite(p.velocity_kmh) && p.velocity_kmh > 0) ? p.velocity_kmh / 3.6 : 0;
    f.measured_ns = event.mono_ns - age; f.utc_seconds = p.utc_seconds;
    if (shift_fix[0].valid && shift_fix[0].latitude_e7 == f.latitude_e7 && shift_fix[0].longitude_e7 == f.longitude_e7) {
        if (shift_fix[0].utc_seconds == f.utc_seconds) {
            // The same fix polled again: it was measured when it was first
            // seen, and a time from its LDS write stands over the stand-in.
            if (shift_fix[0].from_write != f.from_write ? shift_fix[0].from_write
                                                        : shift_fix[0].measured_ns <= f.measured_ns) return;
            f.have_last = shift_fix[0].have_last;
            f.last_north_m = shift_fix[0].last_north_m; f.last_east_m = shift_fix[0].last_east_m;
        }
        // A later fix at the same place (standing, or a receiver that stopped
        // moving its position) is a measurement of its own, with its own speed.
    } else shift_fix[1] = shift_fix[0];
    shift_fix[0] = f;
}
static void shift_put(uint8_t bytes[48], double north_m, double east_m) {
    static const double RAD = 3.14159265358979323846 / 180;
    double lat = int32_t(get32(bytes + 8)) / 1e7, lon = int32_t(get32(bytes + 12)) / 1e7;
    lat += north_m / 111320.0; lon += east_m / (111320.0 * std::cos(lat * RAD));
    put32(bytes + 8, uint32_t(int32_t(::lround(lat * 1e7))));
    put32(bytes + 12, uint32_t(int32_t(::lround(lon * 1e7))));
}
// Under the guard, send hook: move the coordinates in bytes (a remembered fix)
// by the way the car went since that fix was measured. Returns the source.
// heading_deg: the bearing this send carries in place of the stock one
// (BETA_BEARING_OVERLAY), or -1. Such a send moves along that bearing,
// whatever course the fix reports: the overlay is there because the stock
// course is not trusted yet (a number from before the car parked).
static ShiftSource shift_location(uint64_t time, uint8_t bytes[48], double heading_deg, uint32_t* age_ms,
                                  uint8_t* why) {
    static const double RAD = 3.14159265358979323846 / 180;
    const int32_t la = int32_t(get32(bytes + 8)), lo = int32_t(get32(bytes + 12));
    ShiftFix* f = 0;
    for (int k = 0; k < 2 && !f; ++k) if (shift_fix[k].valid) {
        const int64_t dla = int64_t(la) - shift_fix[k].latitude_e7, dlo = int64_t(lo) - shift_fix[k].longitude_e7;
        if (dla >= -1 && dla <= 1 && dlo >= -1 && dlo <= 1) f = &shift_fix[k];
    }
    if (!f) { *why = SHIFT_WHY_NOT_A_FIX; return SHIFT_NONE; }
    if (time <= f->measured_ns) { *why = SHIFT_WHY_TIME; return SHIFT_NONE; }
    const uint64_t age_ns = time - f->measured_ns;
    const double age = double(age_ns) / 1e9;
    *age_ms = age_ns / 1000000ULL > UINT32_MAX ? UINT32_MAX : uint32_t(age_ns / 1000000ULL);
    if (pthread_mutex_trylock(&snapshot_mutex) == 0) {
        const DrSnapshot s = candidate;
        pthread_mutex_unlock(&snapshot_mutex);
        shift_keep_table(s, prediction_generation.load(std::memory_order_acquire));
    }
    double north = 0, east = 0;
    ShiftSource source = SHIFT_NONE;
    const DrSnapshot& t = shift_table;
    const bool table = shift_table_ok && time >= t.motion_ns && time - t.motion_ns <= MOTION_TABLE_MAX_AGE_NS;
    // A receiver that holds its position reports the speed 0 while the wheels turn.
    const double wheel_kmh = table && std::isfinite(t.band_now_mps) ? t.band_now_mps * 3.6 : 0.0;
    const double ramp = gps_lag_ramp(std::max(f->speed_mps * 3.6, wheel_kmh));
    const bool sent_heading = heading_deg >= 0;
    if (!sent_heading && f->course_deg < 0) *why = SHIFT_WHY_NO_COURSE;
    else if (age_ns > GPS_LAG_SPEED_AGE_MAX_NS) *why = SHIFT_WHY_TABLE_SHORT;
    else {
        const double c = (sent_heading ? heading_deg : f->course_deg) * RAD;
        if (table) {
            // The table ends at motion_ns: read it at the part of the age
            // before that, and cover the time since with the wheel speed.
            const double since = double(time - t.motion_ns) / 1e9;
            const double u = (age > since ? age - since : 0.0) / (double(MOTION_STEP_NS) / 1e9);
            const int i = int(u), top = int(t.motion_slots);
            const double w = u - i;
            if (i < top || (i == top && w < 1e-6)) {
                const int j = i < top ? i + 1 : i;
                double along = t.motion_along_m[i] + (t.motion_along_m[j] - t.motion_along_m[i]) * w;
                const double cross = t.motion_cross_m[i] + (t.motion_cross_m[j] - t.motion_cross_m[i]) * w;
                // The fix's course is the direction at its measurement; a sent bearing is the one now.
                const double h = sent_heading ? c
                    : c + t.motion_turn_rad[i] + (t.motion_turn_rad[j] - t.motion_turn_rad[i]) * w;
                if (std::isfinite(t.band_now_mps) && t.band_now_mps > 0) along += t.band_now_mps * (age > since ? since : age);
                north = along * std::cos(h) - cross * std::sin(h); east = along * std::sin(h) + cross * std::cos(h);
                source = SHIFT_TABLE;
            } else *why = SHIFT_WHY_TABLE_SHORT;
        } else *why = SHIFT_WHY_NO_TABLE;
        if (source == SHIFT_NONE) {
            const double d = f->speed_mps * age;
            north = d * std::cos(c); east = d * std::sin(c); source = SHIFT_GPS_SPEED;
        }
    }
    if (source != SHIFT_NONE) {
        north *= ramp; east *= ramp;
        if (!std::isfinite(north) || !std::isfinite(east) || std::fabs(north) > GPS_LAG_MAX_SHIFT_M ||
            std::fabs(east) > GPS_LAG_MAX_SHIFT_M) { source = SHIFT_NONE; *why = SHIFT_WHY_RANGE; }
        else { f->have_last = true; f->last_north_m = north; f->last_east_m = east; }
    }
    // Never back to the measured place while the car moves: the last shift
    // of this fix, or (a new fix without a usable course) the shift of the
    // send before it, by this fix's share.
    if (source == SHIFT_NONE && f->have_last) { north = f->last_north_m; east = f->last_east_m; source = SHIFT_HELD; }
    else if (source == SHIFT_NONE && shift_last_ns && time >= shift_last_ns &&
             time - shift_last_ns <= MOTION_TABLE_MAX_AGE_NS) {
        north = shift_last_north_m * ramp; east = shift_last_east_m * ramp; source = SHIFT_HELD;
        f->have_last = true; f->last_north_m = north; f->last_east_m = east;
    }
    if (source != SHIFT_NONE) {
        shift_last_north_m = north; shift_last_east_m = east; shift_last_ns = time;
        shift_put(bytes, north, east);
    }
    return source;
}
// A full BETA replacement is as old as its estimate: advance it along its own
// bearing by its own speed times that age (at most max_snapshot_age_ns).
static bool shift_replacement(uint8_t bytes[48], uint64_t time, uint64_t frontier_ns, uint32_t* age_ms) {
    static const double RAD = 3.14159265358979323846 / 180;
    if (time < frontier_ns) return false;
    const uint64_t age_ns = time - frontier_ns;
    *age_ms = uint32_t(age_ns / 1000000ULL);
    if (!bytes[32] || !bytes[40]) return false;
    const double d = int32_t(get32(bytes + 36)) / 1000.0 * (double(age_ns) / 1e9);
    const double b = int32_t(get32(bytes + 44)) / 1e6 * RAD;
    if (!std::isfinite(d) || !(d >= 0) || d > GPS_LAG_MAX_SHIFT_M) return false;
    shift_put(bytes, d * std::cos(b), d * std::sin(b));
    return true;
}
// The same boundary as the other BETA changes of a stock LOCATION
// (choose_stale_speed): not while held, outside the BETA domain or across a
// session boundary.
static ShiftWhy shift_gate(const Context& ctx, const runtime::session_trace::Snapshot& session) {
    if (beta_hold.load(std::memory_order_acquire)) return SHIFT_WHY_HOLD;
    if (!options.allow_beta || !options.clock || ctx.provenance.domain != Provenance::Domain::BETA)
        return SHIFT_WHY_PROVENANCE;
    if (session.result != runtime::session_trace::OBSERVED &&
        !(session.result == runtime::session_trace::UNOBSERVED && options.sessions_declined))
        return SHIFT_WHY_SESSION;
    return SHIFT_OK;
}
void position_enter(void* manager, const void* input) {
    const int saved_errno = errno;
    ++tls.depth;
    if (tls.depth<=CONTEXT_DEPTH_LIMIT) {
        tls.slots[tls.depth-1]=0;
        tls.failures[tls.depth-1]=FailureContext();
        tls.unavailable[tls.depth-1]=false;
    }
    if (!configured) { errno = saved_errno; return; }
    if (tls.depth>CONTEXT_DEPTH_LIMIT) {
        if(tls.depth==CONTEXT_DEPTH_LIMIT+1)
            tls.failures[tls.depth-1]=FailureContext();
        unavailable_position(input);errno=saved_errno;return;
    }
    ContextSlot* slot=acquire_context_slot();
    if (!slot) {
        tls.unavailable[tls.depth-1]=true;
        unavailable_position(input);
        errno=saved_errno;return;
    }
    tls.slots[tls.depth-1]=slot;
    ObservationCompletion completion_guard;
    Context& ctx = slot->frame;
    std::memset(&ctx, 0, sizeof ctx);
    Observation event = Observation();
    event.kind = Observation::POSITION;
    ctx.request_result = runtime::request_trace::NOT_FOUND;
    if (options.request_reader)
        ctx.request_result = options.request_reader(input, &ctx.request_trace, options.user);
    if (ctx.request_result != runtime::request_trace::OK)
        ctx.request_trace = runtime::request_trace::Trace();
    event.request_result = ctx.request_result;
    event.request_trace = ctx.request_trace;
    ctx.sequence = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    ctx.decoded = decode_position(input, &event.position);
    ctx.original_mode = ctx.decoded ? event.position.mode : -1;
    ctx.position_class = classify(ctx.decoded, event.position, now());
    ctx.coordinates_e7 = ctx.decoded &&
        scaled(event.position.latitude_deg, 1e7, &ctx.latitude_e7) &&
        scaled(event.position.longitude_deg, 1e7, &ctx.longitude_e7);
    // A loss reported after a FIX: keep a copy of the speed_check candidate
    // that is current right now, before the revocation below makes it
    // unselectable (BETA_LOSS_SPEED; used only by this POSITION's send).
    const uint32_t before_revoke = generation();
    bool handover = false, handover_read = false;
    if (ctx.position_class == POSITION_LOST && mode() == BETA &&
        previous_class.load(std::memory_order_acquire) == int(POSITION_FIX) &&
        pthread_mutex_trylock(&snapshot_mutex) == 0) {
        ctx.handover = candidate;
        pthread_mutex_unlock(&snapshot_mutex);
        handover_read = true;
        handover = ctx.handover.speed_check && ctx.handover.prediction_generation == before_revoke;
    }
    // Revoke before queuing the observation: async estimator cannot preserve an
    // old DR_ACTIVE candidate across GPS/native-DR return and another outage,
    // nor a speed overlay candidate across NO_FIX -> FIX (class change).
    const int before_class = revoke_on_transition(ctx.original_mode, ctx.position_class);
    ctx.generation = generation();
    ctx.loss_first = ctx.position_class == POSITION_LOST && before_class != int(POSITION_LOST);
    // Exactly the revocation of this transition happened in between.
    ctx.handover_ok = handover && before_class == int(POSITION_FIX) && ctx.generation == before_revoke + 1;
    if (ctx.decoded) {
        const PositionContext input_context={event.position,ctx.request_result,
            ctx.request_trace,ctx.sequence,ctx.generation,0};
        if (options.association_reader) {
            const bool matched=options.association_reader(input_context,&ctx.lds_association,options.user);
            if (!matched || !association_matches(input_context,ctx.lds_association)) {
                namespace L=runtime::lds_association;
                const L::Result result=matched?L::CONFLICT:ctx.lds_association.result;
                ctx.lds_association=L::Owned();
                if(result==L::CONFLICT || result==L::PAYLOAD_MISMATCH)ctx.lds_association.result=result;
            }
        }
        if (options.provenance) {
            const PositionContext qualified_context={event.position,ctx.request_result,
                ctx.request_trace,ctx.sequence,ctx.generation,&ctx.lds_association};
            if (!options.provenance(manager,qualified_context,&ctx.provenance,options.user))
                ctx.provenance = Provenance();
        }
    }
    event.call_sequence = ctx.sequence; event.prediction_generation = ctx.generation;
    event.original_mode = ctx.original_mode; event.provenance = ctx.provenance;
    event.lds_association = ctx.lds_association;
    event.position_class = ctx.position_class;
    event.mono_ns = now();
    if (shift_on.load(std::memory_order_acquire)) {
        const ShiftGuard guard;
        if (guard.held) {
            // The table of the candidate this POSITION is about to lose.
            if (handover_read) shift_keep_table(ctx.handover, before_revoke);
            shift_remember(ctx, event);
        }
    }
    if (mode() != OFF) emit(event);
    completion_guard.complete=true;
    errno = saved_errno;
}
void position_aborted() {
    const int saved_errno=errno;
    fault.store(1,std::memory_order_release);
    invalidate();
    errno=saved_errno;
}
void position_leave() {
    const int saved_errno = errno;
    if (!tls.depth) {
        fault.store(1,std::memory_order_release);invalidate();
    } else if (tls.depth>CONTEXT_DEPTH_LIMIT) {
        if(tls.depth==CONTEXT_DEPTH_LIMIT+1)
            tls.failures[tls.depth-1]=FailureContext();
        --tls.depth;
    } else {
        const unsigned index=tls.depth-1;
        ContextSlot* slot=tls.slots[index];
        tls.slots[index]=0;tls.failures[index]=FailureContext();tls.unavailable[index]=false;
        --tls.depth;
        // TLS no longer references the frame before another thread may claim
        // it. The acquire CAS above observes this release after our last read.
        if(slot)__atomic_store_n(&slot->occupied,0,__ATOMIC_RELEASE);
    }
    errno = saved_errno;
}
int32_t send_vehicle_data(void* session_storage, VehicleData* data) {
    const int entry_errno = errno;
    // configure() is an installation precondition, not a fallback-return policy.
    // An unconfigured hook is never installed by install_v74().
    SendFunction next = next_send;
    if (!next) __builtin_trap();
    const SendScope send_scope;
    ObservationCompletion completion_guard;
    const bool reentrant = tls.send_depth > 1;
    Observation event = Observation();
    event.kind = Observation::SEND; event.original_mode = -1;
    if(options.session_reader)
        options.session_reader(session_storage,&event.send_session,options.user);
    if(options.send_storage)
        options.send_storage(options.user,session_storage);
    event.request_result = runtime::request_trace::NOT_FOUND;
    event.choice = ORIGINAL;
    const bool pool_unavailable=tls.depth && (tls.depth>CONTEXT_DEPTH_LIMIT ||
        tls.unavailable[tls.depth-1]);
    event.reason = pool_unavailable?CONTEXT_UNAVAILABLE:NO_CONTEXT;
    if(pool_unavailable && tls.depth<=CONTEXT_DEPTH_LIMIT+1) {
        const FailureContext& failed=tls.failures[tls.depth-1];
        event.call_sequence=failed.sequence;
        event.prediction_generation=failed.generation;
        event.original_mode=failed.mode;
    }
    Context* ctx = context();
    if (ctx) {
        event.call_sequence = ctx->sequence; event.original_mode = ctx->original_mode;
        event.prediction_generation = ctx->generation; event.provenance = ctx->provenance;
        event.request_result = ctx->request_result; event.request_trace = ctx->request_trace;
        event.lds_association = ctx->lds_association; event.position_class = ctx->position_class;
        event.loss_first = ctx->loss_first && data && data->type == 1;
    }
    uint8_t replacement[48];
    VehicleData local = VehicleData();
    VehicleData* selected = data;
    const Mode current = mode();
    // Read once: the diagnostic path below runs only when the owner marker
    // enabled it; it only records (arm, type-21 observation).
    const bool diagnostic = diag_on.load(std::memory_order_acquire) != 0;
    const bool shifting = shift_on.load(std::memory_order_acquire) != 0;
    if (data) {
        event.type = data->type; event.length = data->length;
        // Decision G: the AA GEAR shape only (type 8, exactly 4 bytes), only
        // when the journaling configuration asked for it and the observation
        // will be emitted. Bounded copy before next(); no other type copies.
        if (options.journal_gear_payload && current != OFF && data->type == 8 &&
            data->length == 4 && data->payload) {
            std::memcpy(event.small_payload, data->payload, 4);
            event.small_length = 4;
        }
        if (data->type == 1 && ctx) {
            ++ctx->location_count;
            if (ctx->location_count > 1) {
                fault.store(1, std::memory_order_release); invalidate();
                event.reason = EXTRA_LOCATION;
            }
        }
        if (data->type == 1 && data->length == 48 && data->payload) {
            event.has_payload = true;
            std::memcpy(event.original, data->payload, 48);
            std::memcpy(event.outgoing, data->payload, 48);
            if (!ctx || !ctx->decoded)
                event.reason = pool_unavailable?CONTEXT_UNAVAILABLE:NO_CONTEXT;
            else if (ctx->location_count > 1) event.reason = EXTRA_LOCATION;
            else if (reentrant || tls.depth != 1) event.reason = NESTED_CALL;
            else if (current == BETA && ctx->position_class == POSITION_NO_FIX_STALE) {
                if (fault.load(std::memory_order_acquire)) event.reason = DISABLED;
                else {
                    event.mono_ns = now();
                    event.reason = choose_beta_speed(*ctx, event.mono_ns, event.send_session,
                                                     event.original, replacement, &event.g3_bearing);
                    if (event.reason == PASS) event.choice = BETA_SPEED_OVERLAY;
                }
            }
            else if (current == BETA && ctx->position_class == POSITION_FIX &&
                     bearing_on.load(std::memory_order_acquire)) {
                if (fault.load(std::memory_order_acquire)) event.reason = DISABLED;
                else {
                    event.mono_ns = now();
                    event.reason = choose_beta_bearing(*ctx, event.mono_ns, event.send_session,
                                                       event.original, replacement);
                    if (event.reason == PASS) event.choice = BETA_BEARING_OVERLAY;
                }
            }
            else if (current == BETA && ctx->position_class == POSITION_FIX &&
                     !fault.load(std::memory_order_acquire)) {
                // An unchanged FIX keeps its reason (NOT_UNKNOWN); the check's
                // outcome is in speed_check.
                event.mono_ns = now();
                if (choose_stale_speed(*ctx, event.mono_ns, event.send_session, event.original,
                                       replacement, &event) == PASS) {
                    event.choice = BETA_STALE_SPEED; event.reason = PASS;
                } else event.reason = NOT_UNKNOWN;
            }
            else if (ctx->original_mode != 0) event.reason = NOT_UNKNOWN;
            else if (fault.load(std::memory_order_acquire) || current < SCRUB_STALE)
                event.reason = DISABLED;
            else if (current == BETA) {
                // Mode 0: choose_beta also requires class LOST.
                event.mono_ns = now();
                uint8_t arm = DIAG_ARM_NONE;
                uint64_t frontier_ns = 0;
                event.reason = choose_beta(*ctx, event.mono_ns, event.send_session,
                                           event.original, replacement, &arm, &frontier_ns);
                if (event.reason == PASS) {
                    event.choice = BETA_REPLACEMENT;
                    if (diagnostic) { ctx->diag_arm = arm; event.diag_arm = arm; }
                    if (shifting) {
                        event.shift_ran = true;
                        if (shift_replacement(replacement, event.mono_ns, frontier_ns, &event.shift_age_ms))
                            event.shift_source = SHIFT_ESTIMATE_AGE;
                    }
                } else if (ctx->handover_ok) {
                    // The reason now says why the speed was not replaced.
                    event.reason = choose_loss_speed(*ctx, event.mono_ns, event.send_session,
                                                     event.original, replacement);
                    if (event.reason == PASS) event.choice = BETA_LOSS_SPEED;
                }
            }
            else if (current == SCRUB_STALE) {
                std::memcpy(replacement, data->payload, 48);
                replacement[32] = 0; replacement[40] = 0;
                std::memset(replacement + 36, 0, 4);
                std::memset(replacement + 44, 0, 4);
                event.choice = SCRUBBED; event.reason = PASS;
            } else {
                event.mono_ns = now();
                event.reason = choose_dr(*ctx, event.mono_ns, event.send_session, replacement);
                if (event.reason == PASS) event.choice = DR_REPLACEMENT;
            }
            // GPS lag shift: a stock position (class FIX, or the frozen fix
            // of a LOST / NO_FIX_STALE / UTC_STALL send), whatever else this
            // send changed.
            if (shifting && current == BETA && ctx && ctx->decoded && ctx->location_count == 1 && !reentrant &&
                tls.depth == 1 && event.choice != BETA_REPLACEMENT && !fault.load(std::memory_order_acquire) &&
                (ctx->position_class == POSITION_FIX || ctx->position_class == POSITION_LOST ||
                 ctx->position_class == POSITION_NO_FIX_STALE || ctx->position_class == POSITION_UTC_STALL)) {
                if (!event.mono_ns) event.mono_ns = now();
                event.shift_ran = true;
                event.shift_why = uint8_t(shift_gate(*ctx, event.send_session));
                if (event.shift_why == SHIFT_OK) {
                    const ShiftGuard guard;
                    if (!guard.held) event.shift_why = SHIFT_WHY_BUSY;
                    else {
                        uint8_t moved[48];
                        std::memcpy(moved, event.choice == ORIGINAL ? event.original : replacement, 48);
                        const double sent_heading = event.choice == BETA_BEARING_OVERLAY && moved[40]
                            ? get32(moved + 44) / 1e6 : -1.0;
                        event.shift_source = uint8_t(shift_location(event.mono_ns, moved, sent_heading,
                                                                    &event.shift_age_ms, &event.shift_why));
                        // Below the ramp the bytes stay the stock's: an ORIGINAL send.
                        if (event.shift_source != SHIFT_NONE &&
                            (event.choice != ORIGINAL || std::memcmp(moved, event.original, 48))) {
                            std::memcpy(replacement, moved, 48);
                            if (event.choice == ORIGINAL) { event.choice = BETA_POSITION_SHIFT; event.reason = PASS; }
                        }
                    }
                }
            }
            if (event.choice != ORIGINAL) {
                local = *data; local.payload = replacement; selected = &local;
                std::memcpy(event.outgoing, replacement, 48);
            }
        } else if (data->type == 1)
            event.reason = pool_unavailable?CONTEXT_UNAVAILABLE:BAD_LENGTH;
        else if (diagnostic && data->type == DIAG_SAT_TYPE)
            diag_satellite(ctx, reentrant, data, &event);
    }
    errno = entry_errno;
    const int32_t result = next(session_storage, selected); // Exactly one call.
    const int result_errno = errno;
    event.result = result;
    if (!event.mono_ns) event.mono_ns = now();
    if (current != OFF && !reentrant) emit(event);
    // BETA hold (design S4): a failed replaced send withdraws BETA until the
    // OEM path itself is seen succeeding again with its own payload.
    if ((event.choice == BETA_REPLACEMENT || event.choice == BETA_SPEED_OVERLAY ||
         event.choice == BETA_BEARING_OVERLAY || event.choice == BETA_STALE_SPEED ||
         event.choice == BETA_LOSS_SPEED || event.choice == BETA_POSITION_SHIFT) && result != 0) {
        // Revoke first: the failed candidate is unselectable even after a
        // later ORIGINAL 0 clears the hold (BETA_DECISIONS 3.6).
        invalidate();
        if (!beta_hold.exchange(1, std::memory_order_acq_rel)) beta_signal("hold_set");
    } else if (event.choice == ORIGINAL && result == 0 && !reentrant && event.has_payload &&
               beta_hold.load(std::memory_order_acquire)) {
        if (beta_hold.exchange(0, std::memory_order_acq_rel)) beta_signal("hold_cleared");
    }
    completion_guard.complete=true;
    errno = result_errno;
    return result;
}

} }

extern "C" void mx5_position_enter(void* m, const void* p) { mx5::adapter::position_enter(m, p); }
extern "C" void mx5_position_leave() { mx5::adapter::position_leave(); }
extern "C" int32_t mx5_send_vehicle_data(void* s, mx5::adapter::VehicleData* d) {
    return mx5::adapter::send_vehicle_data(s, d);
}
