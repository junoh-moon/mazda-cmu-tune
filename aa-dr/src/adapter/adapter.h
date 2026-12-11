#ifndef MX5_AA_DR_ADAPTER_H
#define MX5_AA_DR_ADAPTER_H

#include <cmath>
#include <stddef.h>
#include <stdint.h>
#include "runtime/request_trace.h"
#include "runtime/lds_association.h"

namespace mx5 { namespace adapter {

// BETA is the explicit opt-in MODEL-domain replacement. It is never the
// qualified ASSIST gate and ASSIST stays unreachable without allow_assist.
enum Mode { OFF = 0, OBSERVE = 1, SCRUB_STALE = 2, ASSIST = 3, BETA = 4 };
// BETA_SPEED_OVERLAY (BETA_DECISIONS_2026-10-05.md 2, NO_FIX only): the
// original 48 bytes with hasSpeed (32) and speed_e3 (36..39) replaced.
// An open G3 garage window can also replace hasBearing (40) and bearing_e6
// (44..47) in this choice (Observation::g3_bearing).
// Choice 5 (DIAG_SATELLITE) was the beta.12 S5 satellite rewrite
// (validation/DIAG_BUILD_A20_S5_2026-10-12.md). Retired by the diagnostic
// version 2 (validation/TUNNEL_REPORT_CAP_2026-10-12.md): never produced; the
// value stays reserved so old journals keep their meaning.
// BETA_BEARING_OVERLAY (validation/G3_SEND_2026-10-13.md, FIX only, while the
// worker armed it): the original 48 bytes with only hasBearing (40) and
// bearing_e6 (44..47) replaced by the carried G3 heading.
// BETA_STALE_SPEED (validation/STALE_SPEED_2026-11-25.md, FIX only, owner
// approved 2026-11-25): the original 48 bytes with only hasSpeed (32) and
// speed_e3 (36..39) replaced by the wheel speed, because the stock speed lies
// outside what the wheels did during the receiver's lag (speed_check band).
// BETA_LOSS_SPEED (same record): the first mode-0 LOCATION of a loss (FIX ->
// LOST), which no dead-reckoned candidate can reach yet; only hasSpeed (32)
// and speed_e3 (36..39) take the wheel speed of the speed_check candidate
// that was current when the loss was reported.
// BETA_POSITION_SHIFT (validation/GPS_LAG_SHIFT_2026-12-11.md, owner approved
// 2026-12-11): the original 48 bytes with only latitude and longitude (8..15)
// moved from where the receiver measured the fix to where the car is at the
// send (the way it went in between). A send that another choice already
// changed (4, 6, 7, 8) keeps that choice and takes the same shift; a full
// replacement (3) is advanced by its own age. Observation::shift_source says
// which. Speed and bearing bytes are never touched by the shift.
enum Choice { ORIGINAL = 0, SCRUBBED = 1, DR_REPLACEMENT = 2, BETA_REPLACEMENT = 3,
              BETA_SPEED_OVERLAY = 4, DIAG_SATELLITE_RETIRED = 5, BETA_BEARING_OVERLAY = 6,
              BETA_STALE_SPEED = 7, BETA_LOSS_SPEED = 8, BETA_POSITION_SHIFT = 9 };
// GPS lag shift. A fix reaches the POSITION hook late: the receiver needs
// about 0.60 s to produce it (fit over the stored drives) and it then waits in
// the LDS cache, 0.14 to 1.13 s, for the next request. The wait of each fix is
// the time from the LDS latitude assignment (lds_association) to the hook;
// without that time (no association, or a wait outside 0..2 s) the mean lag
// 1.25 s stands in.
static const uint64_t GPS_LAG_RECEIVER_NS = 600000000ULL;
static const uint64_t GPS_LAG_DEFAULT_NS = 1250000000ULL;
static const uint64_t GPS_LAG_WAIT_MAX_NS = 2000000000ULL;
// Age of a fix at its POSITION hook (hook_ns: that observation's mono_ns).
// *from_write: the age comes from the LDS write time, not from the stand-in.
// A fix polled again keeps the age from its write time once one was seen.
inline uint64_t gps_fix_age_ns(uint64_t hook_ns, const runtime::lds_association::Owned& a, bool* from_write = 0) {
    const uint64_t written = a.fields[sensors::lds_lineage::LATITUDE].observed_ns;
    const bool known = written && written <= hook_ns && hook_ns - written <= GPS_LAG_WAIT_MAX_NS;
    if (from_write) *from_write = known;
    return known ? GPS_LAG_RECEIVER_NS + (hook_ns - written) : GPS_LAG_DEFAULT_NS;
}
// The GPS course of a fix as a direction of travel (deg), or -1: none. A
// receiver without a course (an empty RMC field) reports the number 0, so 0
// is north only when the LDS says the field was there (heading_presence).
inline double gps_fix_course_deg(double heading_deg, const runtime::lds_association::Owned& a) {
    using sensors::nmea_course_token::Presence;
    if (!(heading_deg >= 0 && heading_deg < 360) || a.heading_presence == Presence::EMPTY) return -1;
    return heading_deg == 0 && a.heading_presence != Presence::PRESENT ? -1 : heading_deg;
}
// Share of the shift by speed: none at a standstill or a crawl (GPS course
// and speed are noise there), all of it from 10 km/h. The send hook takes the
// larger of the fix's GPS speed and the wheel speed of a live motion table: a
// receiver that holds its position reports the speed 0 while the car drives.
inline double gps_lag_ramp(double kmh) {
    return !(kmh > 5.0) ? 0.0 : kmh >= 10.0 ? 1.0 : (kmh - 5.0) / 5.0;
}
// The motion table of a speed_check candidate: slot k (1..MOTION_SLOTS) is the
// way the car went over the last k * MOTION_STEP_NS before motion_ns, in the
// frame of its heading at motion_ns (along: forward, cross: to the right, m),
// and how far it turned over that time (rad, clockwise positive like a
// bearing). Slot 0 is zero. Wheel speeds and yaw rate only: no position.
enum { MOTION_SLOTS = 14 };
static const uint64_t MOTION_STEP_NS = 250000000ULL;
// The send hook uses a table for at most this long after motion_ns (the time
// since then is covered by the wheel speed at motion_ns); older: the fix's own
// GPS speed times its age. Either way only for a fix at most
// GPS_LAG_SPEED_AGE_MAX_NS old (the frozen fix of an outage is not carried
// further than that); else the last shift of that fix is kept. A shift is
// never larger than GPS_LAG_MAX_SHIFT_M per axis.
static const uint64_t MOTION_TABLE_MAX_AGE_NS = 3000000000ULL;
static const uint64_t GPS_LAG_SPEED_AGE_MAX_NS = 3500000000ULL;
static const double GPS_LAG_MAX_SHIFT_M = 250.0;
// What moved the coordinates of a send (Observation::shift_source).
enum ShiftSource { SHIFT_NONE = 0, SHIFT_TABLE = 1, SHIFT_GPS_SPEED = 2, SHIFT_HELD = 3,
                   SHIFT_ESTIMATE_AGE = 4 };
// Why the motion table was not used, or nothing was done (Observation::shift_why).
enum ShiftWhy { SHIFT_OK = 0, SHIFT_WHY_HOLD = 1, SHIFT_WHY_PROVENANCE = 2, SHIFT_WHY_SESSION = 3,
                SHIFT_WHY_BUSY = 4, SHIFT_WHY_NOT_A_FIX = 5, SHIFT_WHY_TIME = 6, SHIFT_WHY_NO_COURSE = 7,
                SHIFT_WHY_TABLE_SHORT = 8, SHIFT_WHY_NO_TABLE = 9, SHIFT_WHY_RANGE = 10 };
// The stale speed band margin: the stock speed is stale when it lies below
// lo - (ABS + REL * lo) or above hi + (ABS + REL * hi) (m/s; lo/hi the
// speed_check band) and also outside now +- (ABS + REL * now) of the wheel
// speed at the publication (band_now_mps): a stock speed that agrees with
// the wheels is never replaced. Decided by the replay of the stored drives.
static const double STALE_SPEED_MARGIN_ABS_MPS = 3.0 / 3.6;
static const double STALE_SPEED_MARGIN_REL = 0.03;
inline bool speed_in_wheel_band(double v,double lo,double hi,double now) {
    return (v>=lo-(STALE_SPEED_MARGIN_ABS_MPS+STALE_SPEED_MARGIN_REL*lo) &&
            v<=hi+(STALE_SPEED_MARGIN_ABS_MPS+STALE_SPEED_MARGIN_REL*hi)) ||
        std::fabs(v-now)<=STALE_SPEED_MARGIN_ABS_MPS+STALE_SPEED_MARGIN_REL*now;
}
// Outcome of the stale speed check of one FIX LOCATION (Observation.speed_check).
// NO_STOCK: the original has no speed or a negative one (left alone).
enum SpeedCheck { SPEED_CHECK_NONE = 0, SPEED_CHECK_IN_BAND = 1, SPEED_CHECK_STALE = 2,
                  SPEED_CHECK_NO_STOCK = 3 };
// Diagnostic arms (one per GPS-lost episode, runtime/diag_arms.h). NONE: the
// diagnostic marker is absent or no episode is open. Values 2 (A20) and 3
// (S5) were the beta.12 arms; retired, never assigned (journal names only).
enum DiagArm { DIAG_ARM_NONE = 0, DIAG_ARM_CONTROL = 1, DIAG_ARM_CAP = 4 };
// Outcome of one type-21 send while the diagnostic is on (journal only).
// Observation only: every outcome forwards the original wrapper and payload
// untouched. Values 1 and 7..14 were beta.12 S5 rewrite outcomes (retired,
// never produced; names kept for old journals).
enum DiagSatOutcome { DIAG_SAT_NONE = 0, DIAG_SAT_ARM_CONTROL = 2, DIAG_SAT_NO_REPLACEMENT = 4,
                      DIAG_SAT_NO_CONTEXT = 5, DIAG_SAT_NESTED = 6, DIAG_SAT_ARM_CAP = 15 };
const char* diag_sat_outcome_name(DiagSatOutcome);
const char* diag_arm_name(DiagArm);
// GPS_SATELLITE (AA sensor type 21) as RequestSendPosition sends it on the
// v74 BLM (verified statically, validation/DIAG_BUILD_A20_S5_2026-10-12.md):
// an 864-byte structure; bytes 0..3 number_in_use (int32), bytes 4..7 the
// number_in_view presence flag (only byte 4 is read), then number_in_view and
// the satellite arrays. For mode 0 the BLM zeroes all 864 bytes and writes
// number_in_use 0; for mode 1 it writes 5. Observed (read) only.
enum { DIAG_SAT_TYPE = 21, DIAG_SAT_LENGTH = 864 };
enum Reason { PASS = 0, NO_CONTEXT, NESTED_CALL, EXTRA_LOCATION,
              BAD_LENGTH, DISABLED, LOCK_BUSY, NOT_UNKNOWN, NOT_READY,
              EPOCH_MISMATCH, EXPIRED, BAD_ENCODING, BAD_PROVENANCE,
              CONTEXT_UNAVAILABLE,
              HELD, // BETA: a replaced send returned non-zero; awaiting an ORIGINAL 0.
              // BETA overlay: the LOCATION does not carry this POSITION's
              // coordinates, or neither the original nor the wheels show speed.
              OVERLAY_MISMATCH, OVERLAY_NOT_NEEDED };
// Send-time position class (BETA_DECISIONS_2026-10-05.md 1), computed right
// after decode_position from mode and GetPosition utc_s only (HDOP is not a
// key). NO_FIX_STALE: mode 1/2 with utc 0 (stored value, unknown age).
// FIX: mode 1/2, utc > 0, increased (or unchanged for at most 3 s).
// LOST: mode 0. NATIVE_DR: mode 3. UTC_STALL: mode 1/2 whose utc went
// backwards or did not increase for more than 3 s. UNDECODED: anything else,
// including a concurrent classification. Only NO_FIX_STALE and LOST can ever
// be replaced in Mode::BETA; everything else passes the original.
enum PositionClass { POSITION_UNDECODED = 0, POSITION_NO_FIX_STALE = 1, POSITION_FIX = 2,
                     POSITION_LOST = 3, POSITION_NATIVE_DR = 4, POSITION_UTC_STALL = 5 };
const char* position_class_name(PositionClass);

// Native OEM wrapper. Exactly 12 bytes only on the ARM32 target.
struct VehicleData { uint32_t type; void* payload; uint32_t length; };
// A 32-bit ABI return-register carrier; preserves the OEM status bit pattern.
typedef int32_t (*SendFunction)(void* session_storage, VehicleData* data);

struct PositionInput {
    int32_t mode;
    uint64_t utc_seconds;
    double latitude_deg, longitude_deg;
    int32_t altitude_m;
    double heading_deg, velocity_kmh, horizontal, vertical;
};

struct Provenance {
    uint32_t source_epoch, session_epoch;
    // Must describe THIS request before the OEM callback/worker boundary.
    // A freshly polled global owner is not sufficient.
    bool exact_request, verified_lds, legacy_receiver;
    // Which evidence domain a snapshot for this request may come from. Zero
    // (value-initialized) is NONE. QUALIFIED/NONE may only feed ASSIST and BETA
    // may only feed Mode::BETA. No member initializer: C++11 aggregate
    // initialization and the trivially constructed context pool rely on it.
    enum class Domain { NONE, QUALIFIED, BETA } domain;
};

struct DrSnapshot {
    uint32_t source_epoch, session_epoch, prediction_generation;
    uint64_t frontier_mono_ns, valid_until_mono_ns, derived_utc_ns;
    double latitude_deg, longitude_deg, speed_mps, travel_bearing_deg;
    bool ready, profile_verified, input_quality_verified, limits_ok, stopped;
    // BETA only (Mode::BETA): reported radius and the MODEL-domain marker. No
    // member initializers: value-initialize (DrSnapshot()) like the rest; the
    // adapter static_asserts trivial default construction.
    double accuracy_m;
    bool beta;
    // BETA speed overlay candidate: only speed_mps/stopped and the identity,
    // lease fields are meaningful. choose_dr/choose_beta reject it and the
    // overlay accepts nothing else. No accuracy is claimed.
    bool speed_only;
    // Diagnostic build only: the DiagArm of the GPS-lost episode this BETA
    // candidate belongs to (0 when the diagnostic marker is absent). Read by
    // send_vehicle_data only while set_diag(true) is in effect.
    uint8_t diag_arm;
    // G3 bearing overlay candidate: only travel_bearing_deg
    // and the identity/lease fields are meaningful. Every other chooser
    // rejects it; the bearing overlay accepts nothing else.
    bool bearing_only;
    // Extended NO_FIX garage budget: compare with this LOCATION's stock bearing at send time.
    bool require_distant_stock;
    // Stale speed check candidate (FIX class, and the first mode-0 send of a
    // loss): speed_mps/stopped (the wheel speed to send), the band
    // band_lo_mps..band_hi_mps (wheel mean over the receiver's lag window,
    // scaled to GPS units) and the identity/lease fields. Every other chooser
    // rejects it.
    bool speed_check;
    double band_lo_mps, band_hi_mps, band_now_mps;
    // GPS lag shift: the motion table of a speed_check candidate (see
    // MOTION_SLOTS). motion_slots 0: no table (the shift is off, or no wheel
    // history); otherwise slots 1..motion_slots are valid.
    uint64_t motion_ns;
    uint8_t motion_slots;
    float motion_along_m[MOTION_SLOTS + 1], motion_cross_m[MOTION_SLOTS + 1], motion_turn_rad[MOTION_SLOTS + 1];
};

struct Observation {
    enum Kind { POSITION = 1, SEND = 2 } kind;
    uint32_t call_sequence, prediction_generation, type, length;
    int32_t original_mode, result;
    Choice choice;
    Reason reason;
    uint64_t mono_ns;
    PositionClass position_class; // POSITION and its SEND (UNDECODED without context)
    PositionInput position;
    Provenance provenance;
    // Observation only; successful association grants no ASSIST qualification.
    runtime::request_trace::Result request_result;
    runtime::request_trace::Trace request_trace;
    runtime::lds_association::Owned lds_association;
    runtime::session_trace::Snapshot send_session; // Actual send storage lookup.
    bool has_payload;
    uint8_t original[48], outgoing[48];
    // AA GEAR shape only (type 8, length 4) and only with
    // Options.journal_gear_payload: a copy of the bytes passed to next() for
    // the journal (decision G). Observation only; never used as evidence.
    uint8_t small_length;
    uint8_t small_payload[16];
    // Diagnostic build only (set_diag(true)); all zero otherwise, so the
    // journal row stays byte-identical. diag_arm: the arm latched by this
    // call's BETA LOCATION replacement (DiagArm). diag_sat: a type-21 send
    // with its outcome, number_in_use before/after (always equal since the
    // diagnostic version 2: nothing is rewritten) and the 32-bit word at
    // offset 4 (presence flag of number_in_view); values are 0 when the
    // payload is shorter than 8 bytes (diag_sat_short).
    uint8_t diag_arm;
    bool diag_sat, diag_sat_short;
    uint8_t diag_sat_outcome;
    uint32_t diag_sat_before, diag_sat_after, diag_sat_presence;
    // Stale speed check (validation/STALE_SPEED_2026-11-25.md). SEND of a
    // FIX LOCATION that read a speed_check candidate: speed_check is its
    // SpeedCheck outcome (NONE: no candidate read), band_lo_e3/band_hi_e3 the
    // band and wheel_e3 the wheel speed of that candidate (mm/s).
    // loss_first: the first LOCATION of a loss (this POSITION was LOST after
    // a non-LOST class), whatever was sent.
    uint8_t speed_check;
    bool loss_first;
    bool g3_bearing; // Choice 4 also carried the G3 heading.
    int32_t band_lo_e3, band_hi_e3, wheel_e3;
    // GPS lag shift (SEND of a LOCATION while set_position_shift(true)):
    // shift_ran: the shift was considered for this send; shift_source what
    // moved the coordinates (ShiftSource; NONE: unchanged), shift_why why the
    // motion table was not used or nothing was done (ShiftWhy), shift_age_ms
    // the age of the fix (of the estimate for SHIFT_ESTIMATE_AGE) at the send.
    bool shift_ran;
    uint8_t shift_source, shift_why;
    uint32_t shift_age_ms;
};

// All callbacks run in an OEM call. They MUST be bounded, nonblocking,
// allocation-free, noexcept, and never retain borrowed input pointers.
typedef void (*ObservationSink)(const Observation*, void* user);
typedef uint64_t (*MonotonicClock)(void* user);
// Borrowed only for this provenance callback. The adapter has already consumed
// the one-shot request reader and captured this call's post-mode-change
// generation. Do not repeat that lookup, retain these references, or replace
// them with a later global/session/sideband observation. Nested calls have
// separate frames. A non-OK request_result always accompanies an empty trace.
// These are observation identities, not provider/receiver or sensor evidence.
struct PositionContext {
    const PositionInput& position;
    runtime::request_trace::Result request_result;
    const runtime::request_trace::Trace& request_trace;
    uint32_t call_sequence,prediction_generation;
    // Borrowed only while the provenance reader runs. No mapped/OEM pointer is
    // retained; POSITION and this frame's SEND own the same value.
    const runtime::lds_association::Owned* lds_association;
};
typedef bool (*AssociationReader)(const PositionContext&,
                                  runtime::lds_association::Owned*,void* user);
typedef bool (*ProvenanceReader)(void* manager, const PositionContext&,
                                 Provenance*, void* user);
typedef runtime::request_trace::Result (*RequestReader)(const void* oem_position,
                                  runtime::request_trace::Trace*, void* user);
typedef void (*SessionReader)(const void* storage,runtime::session_trace::Snapshot*,void* user);
struct Options {
    ObservationSink sink;
    MonotonicClock clock;
    ProvenanceReader provenance;
    void* user;
    uint64_t max_snapshot_age_ns;
    bool allow_assist; // Explicit verified deployment gate, false by default.
    RequestReader request_reader; // Optional live raw-pointer association.
    SessionReader session_reader; // Optional actual send argument observation.
    AssociationReader association_reader; // Optional memory-only before-reply lookup.
    bool allow_beta; // Explicit MODEL-domain BETA opt-in, false by default.
    // BETA hold transition hook (required when allow_beta) ("hold_set"/"hold_cleared", static
    // strings). Runs inside the OEM send after next() returned; it MUST be
    // bounded, nonblocking, allocation-free and noexcept. errno is restored.
    void (*beta_event)(void* user, const char* what);
    // Optional BETA send-storage fence. Runs inside every OEM send right after
    // session_reader and before the replacement decision, with the actual
    // session_storage argument as an identity only (never dereferenced). Same
    // constraints as beta_event. Kept separate from session_reader because the
    // production installer accepts only the product session reader
    // (validation/BETA_DECISIONS_2026-10-05.md 3.7).
    void (*send_storage)(void* user, const void* session_storage);
    // BETA: the installation explicitly declined session observation because a
    // known third-party shim owns the session slots. Only then may choose_beta
    // accept an UNOBSERVED send session. install_v74 overwrites this from its
    // own decision; a direct configure() caller asserts the same fact.
    bool sessions_declined;
    // Decision G: copy the 4 bytes of a type-8 length-4 send (AA GEAR shape)
    // into its observation. Only the journaling SHADOW/BETA configurations
    // set it; otherwise (and in Mode OFF) the send path does no extra work.
    bool journal_gear_payload;
};

// Initialization only: before installation / before OEM producers start.
bool configure(SendFunction next, const Options& options);
bool set_mode(Mode mode);
// Diagnostic BETA build (owner marker <root>/diag, read once by the worker
// before BETA is enabled). false (default): no diagnostic work on the send
// path. true: a BETA LOCATION replacement records its episode arm and
// type-21 sends are observed (diag_sat). No payload is ever rewritten: every
// non-LOCATION send forwards the original wrapper and payload.
void set_diag(bool on);
bool diag();
// G3 first-connection bearing overlay (validation/G3_SEND_2026-10-13.md).
// Worker only. false (default, and after the overlay ended): a FIX LOCATION
// takes exactly the beta.14 path (NOT_UNKNOWN, original). true: a FIX
// LOCATION or an eligible garage NO_FIX speed overlay may carry the G3 bearing.
void set_bearing_overlay(bool on);
bool bearing_overlay();
// GPS lag shift (validation/GPS_LAG_SHIFT_2026-12-11.md). Worker only, before
// BETA is enabled. false (default, and with the owner marker gpslag-off):
// every send takes exactly the earlier paths, byte for byte. true: in
// Mode::BETA a LOCATION of class FIX (and one of class LOST, NO_FIX_STALE or
// UTC_STALL that still carries a remembered fix) has its coordinates moved to where the
// car is at the send, and a full BETA replacement is advanced by its age.
// Turning it on forgets the remembered fixes and the motion table.
void set_position_shift(bool on);
bool position_shift();
// The remembered fixes, the motion table and the last shift end here: the
// next sends carry the stock coordinates until a new fix is reported. Called
// where a BETA episode ends for good: the session storage changed
// (beta_observe_storage, inside the send hook, before that send is chosen)
// and the worker withdrew the episode (BetaController::withdraw_episode).
// Not at an ordinary revocation (invalidate): every FIX <-> LOST transition
// revokes, and the fix sent across it must stay where the car is.
void forget_position_shift();
Mode mode();
uint32_t invalidate(); // Bounded atomic revocation; no waits.
// Retire one owned generation only if it is still current. A newer adapter
// generation has already made that candidate unselectable.
uint32_t invalidate_if_generation(uint32_t owned);
uint32_t generation();
bool faulted(); // Sticky observation/contract failure; never qualifies input.
// BETA send-result hold: set when a BETA-replaced send returned non-zero,
// cleared only after an ORIGINAL LOCATION send returned 0.
bool beta_held();
// Worker-side only; copies values, never borrowed OEM pointers.
bool publish_snapshot(const DrSnapshot& snapshot);
// A bearing-only candidate for NO_FIX has its own lease alongside wheel speed.
bool publish_nofix_bearing(const DrSnapshot& snapshot);

// Testable logic shared by the real ARM veneer and host fake OEM tests.
void position_enter(void* manager, const void* oem_position);
void position_aborted(); // OEM callback did not return; capture cannot qualify.
void position_leave();
int32_t send_vehicle_data(void* session_storage, VehicleData* data);
bool decode_position(const void* oem_position, PositionInput* out);
bool encode_location(const DrSnapshot& in, uint8_t out[48]);
// BETA: copy the original 48 bytes, then overwrite only lat/lon (8..15),
// accuracy (16, 20..23), speed (32, 36..39) and bearing (40, 44..47). The
// timestamp (0..7), altitude (24..31) and padding stay original. Rejects
// rather than clamps out-of-range values (accuracy must be in (0, 40] m).
bool encode_beta_location(const DrSnapshot& in, const uint8_t original[48], uint8_t out[48]);
// BETA speed overlay: copy the original 48 bytes, then set only hasSpeed
// (32) = 1 and speed_e3 (36..39); 0 when stopped. Everything else, including
// the original accuracy, stays byte-identical. Rejects non-finite, negative
// or > 100 m/s speeds.
bool encode_speed_overlay(const DrSnapshot& in, const uint8_t original[48], uint8_t out[48]);
// G3 bearing overlay: copy the original 48 bytes, then set only hasBearing
// (40) = 1 and bearing_e6 (44..47). Bytes 41..43 (padding) and everything
// else stay byte-identical. The bearing is normalised to (0.01, 359.99]:
// never exactly 0 (Naver: a bad course) and never a value that float32
// rounding turns into 360 = 0 (validation/ANDROID_AUTO_BEARING_HEURISTICS_2026-10-13.md).
// Rejects a non-finite bearing.
bool encode_bearing_overlay(const DrSnapshot& in, const uint8_t original[48], uint8_t out[48]);

enum InstallResult {
    INSTALL_OK = 0, ALREADY_INSTALLED, UNSUPPORTED_ARCH,
    INVALID_INSTALL_ARGUMENT, FILE_IDENTITY_MISMATCH, MODULE_MISMATCH,
    ORIGINAL_BYTES_MISMATCH, NEXT_CHAIN_MISMATCH, MEMORY_PROTECTION_FAILED,
    TRAMPOLINE_ALLOCATION_FAILED, CONFIGURATION_FAILED, RESTORE_FAILED_FATAL, COLD_START_LOST
};
typedef bool (*VerifyFileHash)(const char* path, const char* expected_sha256);
// FM hold (fm_hold.h, validation/FM_HOLD_2026-12-12.md): install_v74 also writes the stock AA
// service's own code words that keep Android Auto selected when a guidance voice ends after the
// driver paused the music. A transaction of its own under the same lease: a refusal there never
// stops the hooks, and refused hooks never stop it.
enum FmHold { FM_HOLD_NOT_ATTEMPTED = 0, FM_HOLD_APPLIED, FM_HOLD_OFF, FM_HOLD_DECLINED };
// Diagnostic output of install_v74; never influences the decision. Records the
// first slot comparison that failed and which loaded module owns the value found
// there (the BLM's own PLT stub = lazy binding, a preload = interposition),
// as module-relative offsets so no absolute address is exposed.
struct InstallReport {
    unsigned declined_stage;       // 0 none; 1 send slot; 2 request/bus/JCIDBUS slot; 3 session slot
    uintptr_t slot_offset;         // mismatching slot, relative to the BLM load bias
    uintptr_t slot_expected_offset;// expected target, relative to the interface load bias
    uintptr_t observed_offset;     // value found, relative to its owner's load base
    char owner[96];                // dladdr path of the owner of the value found (sanitized)
    char symbol[48];               // dladdr symbol name, if any (sanitized)
    bool sessions_declined;        // session observation skipped: third-party shim owns the session slots
    FmHold fm_hold;                // the FM hold words: applied, off (not requested) or declined
    InstallResult fm_hold_reason;  // why declined; INSTALL_OK otherwise
};
struct InstallOptions {
    uintptr_t blm_load_bias, interface_load_bias;
    const char* blm_path;
    const char* interface_path;
    VerifyFileHash verify_file_hash;
    Options runtime;
    // Bootstrap must establish this before GetServiceInterfaces initializes
    // objects/producer threads. This is not an arbitrary hot-patch API.
    bool verified_cold_start;
    // Optional pair for loader-coordinated cold installation. Acquired only
    // after all dynamic-loader/hash queries; released after the final patch.
    // end(false) requires the caller to stop the process on fatal RX failure.
    bool (*begin_patch)();
    void (*end_patch)(bool executable_restored);
    // Production includes request/worker observation in this SAME transaction.
    // The existing BLM handle supplies its dependency scope during preflight.
    bool observe_requests;
    void* blm_handle;
    // Write the FM hold words. False = the owner's fmhold-off marker (or its state unreadable).
    bool fm_hold;
    InstallReport* report; // optional, may be null
};
// The observe_requests installation accepts only the product request/session
// readers (host-testable part of install_v74's argument check).
bool install_readers_supported(const Options&);
InstallResult install_v74(const InstallOptions&);
const char* install_result_name(InstallResult);

} }

extern "C" void mx5_position_enter(void* manager, const void* position);
extern "C" void mx5_position_leave();
extern "C" int32_t mx5_send_vehicle_data(void*, mx5::adapter::VehicleData*);

#endif
