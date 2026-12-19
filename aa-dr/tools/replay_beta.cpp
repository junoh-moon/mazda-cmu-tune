// BETA replay harness (validation/ASSIST_BETA_DESIGN_2026-10-05.md task T6).
//
// Drives the REAL product BETA path from a vehicle-style journal directory:
//   motion_batch rows        -> navigation::Pipeline (MODEL + BETA core),
//   POSITION/LOCATION calls  -> adapter::position_enter/send_vehicle_data/
//                               position_leave with a FAKE OEM send,
//   50 ms worker ticks       -> Pipeline::drain + runtime::BetaController
//                               (map_model_publication, publish_snapshot).
// The runtime glue it reproduces (provenance, send-session counter, hold
// events) uses the same inline helpers as src/runtime/runtime.cpp. What is
// NOT reproduced: worker threads/queues, the journal writer, ModelSession and
// ModelBus fences (always admitted here), LDS association, real OEM timing.
//
// Positions come from adapter "position"/"send" rows when present (hook
// installed), else from collector "position_poll" rows of the same boot.
// PSEUDO-OUTAGE windows: from T0 for D seconds the recorded callbacks are
// suppressed and synthetic mode-0 callbacks (frozen last fix, accuracy
// cleared, 99/99) are issued every --cadence-ms while the recording still
// has GPS. Each replaced LOCATION is compared with the recorded GPS. Each
// window runs in a fork()ed copy of the replay state at T0, so windows are
// independent and a crash inside the product path is reported, not hidden.
// Recorded mode-0 callbacks (real outages) are replayed as recorded.
//
// --map FILE (validation/TUNNEL_MAP_STEER_2026-11-14.md): the tunnel database
// the worker loads from <root>/tunnels-v1.bin, read the same way (a
// tunnelmap-off marker next to FILE, or an invalid file: no map). Default: no
// map. The report's real_outage_list gives, per recorded outage, the return
// jump and cross-track computed like the exit_jump row, the lock, the release
// and the sensor-only jump.
//
// GPS is not ground truth and receipt time is not fix time. This is offline
// MODEL evidence only; it is not vehicle, phone or DHU validation.
#include "adapter/adapter.h"
#include "adapter/session_hooks.h"
#include "navigation/pipeline.h"
#include "runtime/beta_controller.h"
#include "runtime/beta_profile.h"
#include "runtime/core_bridge.h"
#include "runtime/drive_record_log.h"
#include "runtime/g3_heading.h"
#include "runtime/zlib_dyn.h"
#include "runtime/g3_send.h"
#include "runtime/motion_gap.h"
#include "runtime/tunnel_map_switch.h"
#include "runtime/wheel_scale_store.h"
#include "runtime/worker_tick.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace A = mx5::adapter;
namespace N = mx5::navigation;
namespace R = mx5::runtime;

namespace {

const double PI = 3.14159265358979323846;
const uint64_t TICK_NS = 50000000ULL;      // runtime WorkerTick cadence
const uint64_t NONE = UINT64_MAX;

// ---------------------------------------------------------------- input ----
struct Raw {
    uint64_t t;          // ordering time (received_ns, or reset time)
    bool reset;          // shadow_input_reset: runtime resets the pipeline
    N::RawEvent event;
    // The motion_rejected row before the reset (task E gap rule), if any.
    bool rejected_decoded;
    N::ReceiveFault rejected_reason;
    N::RawEvent rejected;
    bool rejected_values;   // the row carried raw, count and source_mono_ms
};
struct Fix {
    uint64_t t;
    int32_t mode;
    uint64_t utc;
    double lat, lon, heading, kmh, horizontal, vertical;
    int32_t altitude;
    bool has_send, has_original;
    uint8_t original[48];
    // The recorded LDS association of this POSITION (result UNAVAILABLE: the
    // row had none); call and generation are those of the recorded run.
    R::lds_association::Owned association;
    // For the outage scorer (real_outage_back) only: the recorded send-time
    // position class (-1: the row has none) and whether heading_presence is
    // none of empty/absent/invalid and heading_rmc_status none of
    // v/other/missing (motion.py references; a missing key reads "unknown").
    int32_t position_class;
    bool course_flags_ok;
};
struct Wheel { uint64_t t; double mps; };
// A WHEELS event as recorded, before --wheel-factor: the outage scorer's
// wheel distance (real_outage_back). v4: the four-wheel mean, m/s (0 when not
// ok); ok: all four raws within 10000..40000.
struct WheelRaw { uint64_t t, epoch; double v4; bool ok; };

// A recorded MODEL session/bus boundary row (runtime.cpp sync_model_session /
// sync_model_bus): the worker time, whether it is the bus fence, whether
// input is available after it, its raw_since_ns and whether it reset the
// pipeline (CHANGED).
struct Boundary { uint64_t t, since; bool bus, available, reset; };
struct GearObservation { uint64_t available; N::ParkGear gear; };
struct Input {
    std::vector<Raw> raws;
    std::vector<Fix> calls;   // OEM POSITION callbacks in time order
    std::vector<Fix> truth;   // recorded valid GPS (mode 1/2, utc, finite)
    std::vector<Wheel> wheels;
    std::vector<WheelRaw> wheel_raw;
    // shadow_session/shadow_bus rows for --reverse-fence runtime, sorted by
    // time across files (trace.1 then trace.0 are read in file order).
    std::vector<Boundary> boundaries;
    std::vector<GearObservation> gears;
    std::string boot_id, position_source;
    unsigned files, input_resets, motion_events;
};

// Flat key lookup for the product's compact JSONL rows (whitespace after the
// colon is tolerated). Callers bound the search before nested objects.
bool key_pos(const std::string& l, const char* key, size_t limit, size_t* at) {
    const std::string k = std::string("\"") + key + "\"";
    for (size_t p = l.find(k); p != std::string::npos && p < limit; p = l.find(k, p + 1)) {
        size_t q = p + k.size();
        while (q < l.size() && l[q] == ' ') ++q;
        if (q >= l.size() || l[q] != ':') continue;
        ++q;
        while (q < l.size() && l[q] == ' ') ++q;
        *at = q;
        return true;
    }
    return false;
}
bool str_field(const std::string& l, const char* key, std::string* out,
               size_t limit = std::string::npos) {
    size_t p;
    if (!key_pos(l, key, limit, &p) || p >= l.size() || l[p] != '"') return false;
    const size_t e = l.find('"', p + 1);
    if (e == std::string::npos) return false;
    *out = l.substr(p + 1, e - p - 1);
    return true;
}
bool num_field(const std::string& l, const char* key, double* out,
               size_t limit = std::string::npos) {
    size_t p;
    if (!key_pos(l, key, limit, &p)) return false;
    if (!l.compare(p, 4, "null")) { *out = NAN; return true; }
    char* end = 0;
    *out = strtod(l.c_str() + p, &end);
    return end != l.c_str() + p;
}
bool u64_field(const std::string& l, const char* key, uint64_t* out,
               size_t limit = std::string::npos) {
    size_t p;
    if (!key_pos(l, key, limit, &p)) return false;
    char* end = 0;
    *out = strtoull(l.c_str() + p, &end, 10);
    return end != l.c_str() + p;
}
bool i64_field(const std::string& l, const char* key, int64_t* out,
               size_t limit = std::string::npos) {
    size_t p;
    if (!key_pos(l, key, limit, &p)) return false;
    char* end = 0;
    *out = strtoll(l.c_str() + p, &end, 10);
    return end != l.c_str() + p;
}
// The "lds_association" object of a recorded position row (runtime.cpp
// format_association), every field the adapter checks before it keeps one.
bool pair_field(const std::string& l, const char* key, uint64_t* a, uint64_t* b) {
    const std::string k = std::string("\"") + key + "\":[";
    const size_t p = l.find(k);
    if (p == std::string::npos) return false;
    unsigned long long x = 0, y = 0;
    if (sscanf(l.c_str() + p + k.size(), "%llu,%llu]", &x, &y) != 2) return false;
    *a = x; *b = y;
    return true;
}
void parse_association(const std::string& row, R::lds_association::Owned* out) {
    namespace L = R::lds_association;
    namespace T = mx5::sensors::nmea_course_token;
    *out = L::Owned();
    const size_t at = row.find("\"lds_association\":{\"result\":\"matched_locked_for_send\"");
    if (at == std::string::npos) return;
    const std::string l = row.substr(at);
    L::Owned a = L::Owned();
    uint64_t revision = 0, layout = 0;
    if (!u64_field(l, "revision", &revision) || !u64_field(l, "layout", &layout) ||
        !u64_field(l, "source_instance", &a.source_instance) || !u64_field(l, "record_sequence", &a.record_sequence) ||
        !u64_field(l, "locked_observed_ns", &a.locked_observed_ns) ||
        !pair_field(l, "request", &a.request_id, &a.request_epoch) ||
        !pair_field(l, "worker", &a.worker_id, &a.worker_epoch) || revision > UINT32_MAX || layout > UINT32_MAX)
        return;
    u64_field(l, "map_loss_epoch", &a.map_loss_epoch);
    u64_field(l, "cache_lifetime", &a.cache_lifetime);
    u64_field(l, "write_sequence", &a.write_sequence);
    size_t p = l.find("\"fields\":[");
    if (p == std::string::npos) return;
    p += 10;
    for (unsigned i = 0; i < mx5::sensors::lds_lineage::FIELD_COUNT; ++i) {
        unsigned long long seq = 0, ns = 0;
        int used = 0;
        if (sscanf(l.c_str() + p, "[%llu,%llu]%n", &seq, &ns, &used) != 2 || !used) return;
        a.fields[i].write_sequence = seq; a.fields[i].observed_ns = ns;
        p += size_t(used);
        if (l[p] == ',') ++p;
    }
    std::string text;
    a.heading_presence = T::UNKNOWN;
    if (str_field(l, "heading_presence", &text))
        a.heading_presence = text == "empty" ? T::EMPTY : text == "present" ? T::PRESENT : T::UNKNOWN;
    a.heading_rmc_status = T::RMC_UNKNOWN;
    if (str_field(l, "heading_rmc_status", &text))
        a.heading_rmc_status = text == "empty" ? T::RMC_EMPTY : text == "a" ? T::RMC_A : text == "v" ? T::RMC_V :
                               text == "other" ? T::RMC_OTHER : T::RMC_UNKNOWN;
    a.result = L::MATCHED_LOCKED_FOR_SEND; a.stage = L::LOCKED_FOR_SEND;
    a.view_revision = uint32_t(revision); a.layout_version = uint32_t(layout);
    *out = a;
}
std::string kind_of(const std::string& l) {
    std::string k;
    str_field(l, "kind", &k);
    return k;
}
bool hex48(const std::string& s, uint8_t out[48]) {
    if (s.size() != 96) return false;
    for (unsigned i = 0; i < 48; ++i) {
        unsigned v;
        if (sscanf(s.c_str() + 2 * i, "%2x", &v) != 1) return false;
        out[i] = uint8_t(v);
    }
    return true;
}
void put32(uint8_t* p, uint32_t v) { for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
void put64(uint8_t* p, uint64_t v) { put32(p, uint32_t(v)); put32(p + 4, uint32_t(v >> 32)); }
void putd(uint8_t* p, double v) { uint64_t b; memcpy(&b, &v, 8); put64(p, b); }
uint32_t get32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
int32_t e(double v, double scale) { return int32_t(lround(v * scale)); }

// OEM-style LOCATION payload for a collector-poll recording (no original
// bytes were captured). Padding gets a fixed pattern so a changed padding
// byte is detectable.
void synth_original(const Fix& f, uint64_t mono, uint8_t out[48]) {
    memset(out, 0xA5, 48);
    put64(out, f.utc ? f.utc * 1000ULL + (mono / 1000000ULL) % 1000ULL : mono / 1000000ULL);
    put32(out + 8, uint32_t(e(f.lat, 1e7)));
    put32(out + 12, uint32_t(e(f.lon, 1e7)));
    out[16] = f.mode ? 1 : 0;
    put32(out + 20, f.mode ? 5000u : 0u);
    out[24] = 1;
    put32(out + 28, uint32_t(f.altitude * 1000));
    out[32] = 1;
    put32(out + 36, uint32_t(e(std::max(0.0, f.kmh / 3.6), 1000)));
    out[40] = 1;
    put32(out + 44, uint32_t(e(std::fmod(std::max(0.0, f.heading), 360.0), 1e6)));
}

long rotation_index(const std::string& path) {
    const size_t end = path.rfind(".jsonl"), dot = end == std::string::npos ? end : path.rfind('.', end - 1);
    if (dot == std::string::npos || dot + 1 >= end) return -1;
    char* stop = 0;
    const long n = strtol(path.c_str() + dot + 1, &stop, 10);
    return stop == path.c_str() + end ? n : -1;
}
// --journal-gz off: read only plain .jsonl rotations, as releases before
// 1.0.22 did (G11 compares a candidate with such a baseline on the same input).
bool g_journal_gz = true;
// --wheel-factor K: a synthetic wheel scale error, every WHEELS raw (0.01 km/h
// + 10000) read as (raw - 10000) * K + 10000; NAN: as recorded.
double g_wheel_factor = NAN;
std::vector<std::string> journal_files(const std::string& dir, const char* prefix) {
    DIR* d = opendir(dir.c_str());
    if (!d) return {};
    std::map<long, std::string> rotations;
    while (struct dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        const size_t ext = n.find(".jsonl", strlen(prefix));
        if (n.compare(0, strlen(prefix), prefix) != 0 || ext == std::string::npos ||
            (n.substr(ext) != ".jsonl" && (!g_journal_gz || n.substr(ext) != ".jsonl.gz"))) continue;
        const long index = rotation_index(n);
        // A manually expanded export can contain both names for one rotation.
        if (index >= 0 && (n.substr(ext) == ".jsonl" || !rotations.count(index)))
            rotations[index] = dir + "/" + n;
    }
    closedir(d);
    std::vector<std::string> files;
    for (const auto& rotation : rotations) files.push_back(rotation.second);
    return files;
}

// Detect a cut journal object, including cuts inside a string or a nested
// array/object. The journal writers terminate each record with LF.
bool complete_journal_row(const std::string& line, bool terminated) {
    if (!terminated || line.empty() || line[0] != '{') return false;
    std::string closing;
    bool quoted = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quoted) {
            if (c == '\\') ++i;
            else if (c == '"') quoted = false;
        } else if (c == '"') quoted = true;
        else if (c == '{' || c == '[') closing += c == '{' ? '}' : ']';
        else if (c == '}' || c == ']') {
            if (closing.back() != c) return false;
            closing.pop_back();
            if (closing.empty()) return line.find_first_not_of(" \t\r", i + 1) == std::string::npos;
        }
    }
    return false;
}
std::string incomplete_row(const std::string& file, size_t line_number) {
    return "incomplete JSONL record in " + file + ":" + std::to_string(line_number);
}

// Rows attributed to the latest boot row of their file. Rows before the first
// boot row of a file continue the boot that was current at the end of the
// next older rotation (<prefix>.N+1.jsonl, when present: a long boot spans
// rotated files). Rows before any boot row are otherwise accepted only when a
// single boot is present.
struct Row { std::string boot; std::string line; };
// On the PC, expand each archived trace/collector file once with the same
// member and checksum validation as SAVE LOGS. The anonymous file is closed
// before the next rotation; private inputs stay out of the export directory.
FILE* open_journal(const std::string& file, bool compressed) {
    FILE* input = fopen(file.c_str(), "rb");
    if (!input || !compressed) return input;
    static mx5::zlibdyn::Api z;
    static const bool loaded = mx5::zlibdyn::load(z);
    FILE* expanded = loaded ? tmpfile() : nullptr;
    if (expanded && (!mx5::zlibdyn::gunzip_fd(z, fileno(input), fileno(expanded)) ||
                     fseek(expanded, 0, SEEK_SET))) {
        fclose(expanded);
        expanded = nullptr;
    }
    fclose(input);
    return expanded;
}

std::vector<Row> read_rows(const std::vector<std::string>& files, const char* boot_kind,
                           std::vector<std::string>* boots, bool strict, std::string* error,
                           std::string* newest_boot = nullptr) {
    std::vector<std::vector<Row> > rotations(files.size());
    std::string boot;
    long previous = -1;
    for (size_t pos = files.size(); pos > 0; --pos) {
        const size_t i = pos - 1;
        const std::string& file = files[i];
        const long n = rotation_index(file);
        if (previous != n + 1) boot.clear();
        previous = n;
        const bool compressed = file.compare(file.size() - 3, 3, ".gz") == 0;
        FILE* f = open_journal(file, compressed);
        if (!f) {
            if (compressed || strict) {
                *error = "cannot read " + file + (compressed ? " (invalid or unreadable gzip journal)" : "");
                return {};
            }
            boot.clear();
            continue;
        }
        char* buffer = nullptr;
        size_t capacity = 0, line_number = 0;
        ssize_t size;
        while ((size = getline(&buffer, &capacity, f)) >= 0) {
            ++line_number;
            const bool terminated = buffer[size - 1] == '\n';
            std::string line(buffer, size_t(size) - (terminated ? 1 : 0));
            if (strict && !complete_journal_row(line, terminated)) {
                *error = incomplete_row(file, line_number);
                break;
            }
            if (line.empty() || line[0] != '{') continue;
            if (kind_of(line) == boot_kind && str_field(line, "boot_id", &boot)) {
                if (std::find(boots->begin(), boots->end(), boot) == boots->end())
                    boots->push_back(boot);
                if (newest_boot) *newest_boot = boot;
            }
            rotations[i].push_back({boot, std::move(line)});
        }
        if (strict && ferror(f)) *error = "cannot read " + file;
        free(buffer);
        fclose(f);
        if (!error->empty()) return {};
    }
    // The replay has always applied the newest file first. Keep that order
    // after finding the boot for each row from its older neighbour.
    std::vector<Row> rows;
    for (auto& rotation : rotations)
        rows.insert(rows.end(), std::make_move_iterator(rotation.begin()), std::make_move_iterator(rotation.end()));
    return rows;
}
// RAW stream files (src/runtime/raw_hold.h, validation/TUNNEL_RAW_HOLD_2026-11-15.md):
// logs/raw.<N>.jsonl.gz, oldest first, concatenated gzip members of trace-format
// rows; every member starts with a raw_block row naming its boot. A member that
// does not end (a cut file) is skipped by default. Exports before 2026-11-15 have none.
std::vector<Row> read_raw_rows(const std::string& dir, unsigned* files_read, std::string* error) {
    std::vector<Row> rows;
    std::vector<std::pair<unsigned long, std::string> > files;
    if (DIR* d = opendir(dir.c_str())) {
        while (struct dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.compare(0, 4, "raw.") != 0 || n.size() < 14 || n.compare(n.size() - 9, 9, ".jsonl.gz") != 0) continue;
            files.push_back(std::make_pair(strtoul(n.c_str() + 4, 0, 10), dir + "/" + n));
        }
        closedir(d);
    }
    if (files.empty()) return rows;
    std::sort(files.begin(), files.end());
    static mx5::zlibdyn::Api z;
    static int loaded = 0;
    if (!loaded) loaded = mx5::zlibdyn::load(z) ? 1 : -1;
    if (loaded < 0) {
        if (error) *error = "no zlib, raw.*.jsonl.gz not read";
        else fprintf(stderr, "replay_beta: no zlib, raw.*.jsonl.gz not read\n");
        return rows;
    }
    for (size_t i = 0; i < files.size(); ++i) {
        const std::string& file = files[i].second;
        std::ifstream f(file.c_str(), std::ios::binary);
        if (error && !f) { *error = "cannot read " + file; return {}; }
        std::string bytes;
        try {
            bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        } catch (const std::ios_base::failure&) {
            if (!error) throw;
            *error = "cannot read " + file;
            return {};
        }
        ++*files_read;
        size_t at = 0, line_number = 0;
        while (at < bytes.size()) {
            z_stream s;
            memset(&s, 0, sizeof s);
            if (z.inflate_init2(&s, 15 + 16, ZLIB_VERSION, int(sizeof s)) != Z_OK) {
                if (error) { *error = "cannot decompress " + file; return {}; }
                break;
            }
            s.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(bytes.data() + at));
            s.avail_in = uInt(bytes.size() - at);
            std::string text;
            char out[65536];
            int rc;
            do {
                s.next_out = reinterpret_cast<Bytef*>(out);
                s.avail_out = sizeof out;
                rc = z.inflate_step(&s, Z_NO_FLUSH);
                text.append(out, sizeof out - s.avail_out);
            } while (rc == Z_OK && (s.avail_in || s.avail_out == 0));
            const size_t used = bytes.size() - at - s.avail_in;
            z.inflate_end(&s);
            if (rc != Z_STREAM_END) {
                if (error) { *error = "invalid or incomplete gzip member in " + file; return {}; }
                break;  // default recovery: the rest of the file is lost
            }
            at += used;
            std::string boot;
            size_t p = 0;
            while (p < text.size()) {
                size_t e = text.find('\n', p);
                if (e == std::string::npos) e = text.size();
                const std::string line = text.substr(p, e - p);
                p = e + 1;
                ++line_number;
                if (error && !complete_journal_row(line, e < text.size())) {
                    *error = incomplete_row(file, line_number);
                    return {};
                }
                if (line.empty() || line[0] != '{') continue;
                if (kind_of(line) == "raw_block") { str_field(line, "boot_id", &boot); continue; }
                Row r; r.boot = boot; r.line = line; rows.push_back(r);
            }
        }
    }
    return rows;
}
bool same_boot(const std::string& row_boot, const std::string& want, size_t boots) {
    if (row_boot.empty()) return boots <= 1;
    return want.empty() || row_boot == want;
}

bool valid_truth(const Fix& f) {
    return (f.mode == 1 || f.mode == 2) && f.utc && std::isfinite(f.lat) && std::isfinite(f.lon) &&
           std::fabs(f.lat) < 85 && std::fabs(f.lon) <= 180 && std::isfinite(f.kmh) && f.kmh >= 0;
}

// source: "auto" (adapter rows when present, else collector polls),
// "adapter" or "poll". Polls also cover time without an AA session.
bool load(const std::string& dir, const std::string& want_boot, double poll_hdop,
          const std::string& source, bool strict_journal, Input* in, std::string* error) {
    *in = Input();
    const std::vector<std::string> trace = journal_files(dir, "trace.");
    const std::vector<std::string> collector = journal_files(dir, "collector.");
    in->files = unsigned(trace.size() + collector.size());
    if (trace.empty()) { *error = "no trace.*.jsonl in " + dir; return false; }
    std::vector<std::string> trace_boots, collector_boots;
    std::string newest_boot;
    std::string* journal_error = strict_journal ? error : nullptr;
    std::vector<Row> rows = read_rows(trace, "boot", &trace_boots, strict_journal, error, &newest_boot);
    if (!error->empty()) return false;
    // Raw rows of the RAW stream (motion batches, ORIGINAL sends, FIX
    // POSITION rows) are read with the trace; every row is in one of them.
    unsigned raw_files = 0;
    const std::vector<Row> raw = read_raw_rows(dir, &raw_files, journal_error);
    if (!error->empty()) return false;
    rows.insert(rows.end(), raw.begin(), raw.end());
    in->files += raw_files;
    // A short boot can append to an existing rotation. With no requested
    // boot, use the last boot header across the numbered trace files.
    const std::string boot = want_boot.empty() ? newest_boot : want_boot;
    in->boot_id = boot;
    std::map<uint64_t, Fix> positions;     // adapter POSITION rows by call
    Raw pending_rejected = Raw();          // last motion_rejected row
    std::map<uint64_t, std::string> sends; // LOCATION original_hex by call
    for (size_t i = 0; i < rows.size(); ++i) {
        if (!same_boot(rows[i].boot, boot, trace_boots.size())) continue;
        const std::string& l = rows[i].line;
        const std::string k = kind_of(l);
        if (k == "g3_gear") {
            uint64_t t, gen, src, value;
            if (u64_field(l,"mono_ns",&t) && u64_field(l,"gen",&gen) && gen<=UINT32_MAX &&
                u64_field(l,"src",&src) && src<=2 && u64_field(l,"gear",&value) && value<=255) {
                uint64_t at=t;
                u64_field(l,"at_ns",&at);
                in->gears.push_back({std::max(t,at),{t,uint32_t(gen),uint16_t(src),uint16_t(value)}});
            }
        } else if (k == "motion_batch") {
            uint64_t epoch = 0;
            u64_field(l, "epoch", &epoch);
            size_t p = l.find("\"events\":[");
            if (p == std::string::npos) continue;
            p += 10;
            while (p < l.size() && l[p] == '[') {
                long long v[10];
                const char* s = l.c_str() + p + 1;
                char* end = 0;
                unsigned n = 0;
                for (; n < 10; ++n) {
                    v[n] = strtoll(s, &end, 10);
                    if (end == s) break;
                    s = end;
                    if (*s == ',') ++s;
                }
                if (n != 10) { *error = "malformed motion_batch row"; return false; }
                Raw r = Raw();
                r.event.kind = N::SensorKind(v[0]);
                r.event.epoch = epoch;
                r.event.receive_seq = uint64_t(v[1]);
                r.event.received_ns = uint64_t(v[2]);
                r.event.source_mono_ms = v[3];
                for (unsigned j = 0; j < 4; ++j) r.event.raw[j] = uint16_t(v[4 + j]);
                if (r.event.kind == N::WHEELS && !std::isnan(g_wheel_factor))
                    for (unsigned j = 0; j < 4; ++j)
                        if (r.event.raw[j] >= 10000)
                            r.event.raw[j] = uint16_t(std::min(65535LL,
                                llround((r.event.raw[j] - 10000) * g_wheel_factor + 10000)));
                r.event.count = uint16_t(v[8]);
                r.event.reverse = int(v[9]);
                r.t = r.event.received_ns;
                in->raws.push_back(r);
                ++in->motion_events;
                if (r.event.kind == N::WHEELS) {
                    double kmh = 0;
                    for (unsigned j = 0; j < 4; ++j) kmh += (r.event.raw[j] * 0.01 - 100.0) * 0.25;
                    Wheel w = {r.t, kmh / 3.6};
                    in->wheels.push_back(w);
                    const long long lo = std::min(std::min(v[4], v[5]), std::min(v[6], v[7]));
                    const long long hi = std::max(std::max(v[4], v[5]), std::max(v[6], v[7]));
                    const bool ok = 10000 <= lo && hi <= 40000;
                    const WheelRaw raw = {r.t, epoch, ok ? (v[4] + v[5] + v[6] + v[7] - 40000) / 1440.0 : 0.0, ok};
                    in->wheel_raw.push_back(raw);
                }
                const size_t close = l.find(']', p);
                if (close == std::string::npos) break;
                p = close + 1;
                if (p < l.size() && l[p] == ',') ++p;
            }
        } else if (k == "motion_rejected") {
            // Kept for the following shadow_input_reset (runtime order).
            std::string why;
            uint64_t sensor = 0, seq = 0, rec = 0, ep = 0;
            pending_rejected = Raw();
            if (str_field(l, "reason", &why) && u64_field(l, "sensor", &sensor) &&
                u64_field(l, "epoch", &ep) && u64_field(l, "receive_seq", &seq) &&
                u64_field(l, "received_ns", &rec) && l.find("\"authenticated_decoded\":true") != std::string::npos) {
                pending_rejected.rejected_decoded = true;
                pending_rejected.rejected_reason = why == "stale" ? N::RECEIVE_STALE :
                    why == "sequence_discontinuity" ? N::RECEIVE_SEQUENCE : N::RECEIVE_DECODE;
                pending_rejected.rejected.kind = N::SensorKind(sensor);
                pending_rejected.rejected.epoch = ep;
                pending_rejected.rejected.receive_seq = seq;
                pending_rejected.rejected.received_ns = rec;
                // The measured values (runtime.cpp format_motion_rejected):
                // the post-stop watch reads them (G3AfterStop::rejected).
                int64_t src = 0;
                uint64_t count = 0;
                unsigned v[4];
                const size_t raw = l.find("\"raw\":[");
                if (i64_field(l, "source_mono_ms", &src) && u64_field(l, "count", &count) &&
                    raw != std::string::npos &&
                    sscanf(l.c_str() + raw + 7, "%u,%u,%u,%u", &v[0], &v[1], &v[2], &v[3]) == 4) {
                    pending_rejected.rejected.source_mono_ms = src;
                    pending_rejected.rejected.count = uint16_t(count);
                    for (unsigned i = 0; i < 4; ++i) pending_rejected.rejected.raw[i] = uint16_t(v[i]);
                    pending_rejected.rejected_values = true;
                }
            }
        } else if (k == "shadow_bus" || k == "shadow_session") {
            Boundary b = Boundary();
            b.bus = k == "shadow_bus";
            if (!u64_field(l, "mono_ns", &b.t)) continue;
            if (!u64_field(l, "raw_since_ns", &b.since)) b.since = b.t;
            b.available = l.find("\"input_available\":true") != std::string::npos;
            b.reset = l.find("\"reset\":true") != std::string::npos;
            in->boundaries.push_back(b);
        } else if (k == "shadow_input_reset") {
            Raw r = pending_rejected;
            pending_rejected = Raw();
            if (!u64_field(l, "mono_ns", &r.t)) continue;
            // The runtime reads the rejected datagram in stream order, before
            // the events received after it: order the reset at its receipt.
            if (r.rejected_decoded && r.rejected.received_ns && r.rejected.received_ns < r.t)
                r.t = r.rejected.received_ns;
            r.reset = true;
            in->raws.push_back(r);
            ++in->input_resets;
        } else if (k == "position") {
            const size_t limit = l.find("\"request\":");
            Fix f = Fix();
            uint64_t call = 0, utc = 0;
            int64_t mode = -1, alt = 0;
            if (!u64_field(l, "call", &call, limit) || !u64_field(l, "mono_ns", &f.t, limit) ||
                !i64_field(l, "mode", &mode, limit))
                continue;
            u64_field(l, "utc_s", &utc, limit);
            num_field(l, "lat", &f.lat, limit); num_field(l, "lon", &f.lon, limit);
            num_field(l, "heading", &f.heading, limit); num_field(l, "kmh", &f.kmh, limit);
            num_field(l, "horizontal", &f.horizontal, limit);
            num_field(l, "vertical", &f.vertical, limit);
            i64_field(l, "altitude_m", &alt, limit);
            f.mode = int32_t(mode); f.utc = utc; f.altitude = int32_t(alt);
            parse_association(l, &f.association);
            // "class" is the row's last key (runtime.cpp format_observation).
            f.position_class = -1;
            const size_t cls = l.rfind("\"class\":");
            if (cls != std::string::npos) f.position_class = int32_t(strtol(l.c_str() + cls + 8, 0, 10));
            std::string presence = "unknown", rmc = "unknown";
            str_field(l, "heading_presence", &presence);
            str_field(l, "heading_rmc_status", &rmc);
            f.course_flags_ok = presence != "empty" && presence != "absent" && presence != "invalid" &&
                                rmc != "v" && rmc != "other" && rmc != "missing";
            positions[call] = f;
        } else if (k == "send") {
            const size_t limit = l.find("\"request\":");
            uint64_t call = 0, type = 0, length = 0;
            std::string hex;
            if (!u64_field(l, "call", &call, limit) || !u64_field(l, "type", &type, limit) ||
                !u64_field(l, "length", &length, limit) || type != 1 || length != 48 ||
                !str_field(l, "original_hex", &hex, limit))
                continue;
            sends[call] = hex;
        }
    }
    const bool use_adapter = source == "adapter" || (source == "auto" && !positions.empty());
    std::vector<Row> crow;
    if (strict_journal || !use_adapter) {
        crow = read_rows(collector, "collector_boot", &collector_boots, strict_journal, error);
        if (!error->empty()) return false;
    }
    if (use_adapter) {
        in->position_source = "adapter_position";
        for (std::map<uint64_t, Fix>::iterator i = positions.begin(); i != positions.end(); ++i) {
            Fix f = i->second;
            const std::map<uint64_t, std::string>::const_iterator s = sends.find(i->first);
            f.has_send = s != sends.end();
            f.has_original = f.has_send && hex48(s->second, f.original);
            if (f.has_send && !f.has_original) { *error = "bad original_hex"; return false; }
            in->calls.push_back(f);
        }
    } else {
        in->position_source = "collector_position_poll";
        for (size_t i = 0; i < crow.size(); ++i) {
            if (!same_boot(crow[i].boot, boot, collector_boots.size())) continue;
            const std::string& l = crow[i].line;
            if (kind_of(l) != "position_poll") continue;
            Fix f = Fix();
            int64_t mode = -1;
            uint64_t utc = 0;
            if (!u64_field(l, "receipt_ns", &f.t) || !i64_field(l, "mode", &mode)) continue;
            u64_field(l, "utc_s", &utc);
            num_field(l, "lat", &f.lat); num_field(l, "lon", &f.lon);
            num_field(l, "heading", &f.heading); num_field(l, "kmh", &f.kmh);
            f.mode = int32_t(mode); f.utc = utc;
            // position_poll has no HDOP; --poll-hdop states the assumption
            // (a stricter anchor gate with an HDOP limit reads this value).
            f.horizontal = f.vertical = mode ? poll_hdop : 99.0;
            f.has_send = true;
            in->calls.push_back(f);
        }
    }
    std::stable_sort(in->boundaries.begin(), in->boundaries.end(),
                     [](const Boundary& a, const Boundary& b) { return a.t < b.t; });
    std::stable_sort(in->gears.begin(),in->gears.end(),
        [](const GearObservation& a,const GearObservation& b) { return a.available<b.available; });
    std::stable_sort(in->raws.begin(), in->raws.end(),
                     [](const Raw& a, const Raw& b) { return a.t < b.t; });
    std::stable_sort(in->calls.begin(), in->calls.end(),
                     [](const Fix& a, const Fix& b) { return a.t < b.t; });
    std::stable_sort(in->wheels.begin(), in->wheels.end(),
                     [](const Wheel& a, const Wheel& b) { return a.t < b.t; });
    std::stable_sort(in->wheel_raw.begin(), in->wheel_raw.end(),
                     [](const WheelRaw& a, const WheelRaw& b) { return a.t < b.t; });
    for (size_t i = 0; i < in->calls.size(); ++i)
        if (valid_truth(in->calls[i])) in->truth.push_back(in->calls[i]);
    if (in->raws.empty()) { *error = "no motion_batch events"; return false; }
    if (in->calls.empty()) { *error = "no position rows for this boot"; return false; }
    return true;
}

// ------------------------------------------------------------ options ----
struct Options {
    std::string trip, report, csv, boot_id, corrupt, journal, position_source, engagement;
    bool strict_journal, pre_cap_budget, park_heading, garage_reference;
    // G3 record-only tracker (validation/G3_RECORD_ONLY_2026-10-11.md): off,
    // on (store results at once) or slow (each store write completes 3 s of
    // replay time later). g3_store: a directory holding the real store file
    // (read at start, written by the parent run); g3_out: its rows.
    std::string g3, g3_store, g3_out;
    // G3 first-connection bearing send (validation/G3_SEND_2026-10-13.md):
    // --g3-send on runs the product's G3Send next to the tracker (needs --g3
    // on|slow); off (default) leaves every output byte-identical to beta.14.
    // --g3-send-out FILE: one JSON line per LOCATION send of the recorded run
    // (stock and sent bearing, the POSITION's course and speed, the G3 motion
    // integral and the window state) for the acceptance analysis.
    bool g3_send;
    // --g3-garage on|off: the garage carry rules (validation/
    // G3_GARAGE_EXIT_FIX_2026-10-17.md). Default off here so that existing
    // replays stay byte-identical; the product default is on (marker absent).
    bool g3_garage;
    // --writer-lag-ms N: the journal writer lag (oldest unwritten row) the
    // G3 tracker sees at every turn, constant over the run (default 0: the
    // replay's journal is always current, unchanged output). It feeds the
    // garage departure-mark rule while BETA replaces (> 100 ms holds the
    // mark) and the runtime idle rule (> 300 ms: "writer_busy" for every
    // store request), so the third-review C1 case can be replayed.
    uint64_t writer_lag_ns;
    std::string g3_send_out;
    std::string payload_out;   // --payload-out: every LOCATION send, outgoing bytes in hex
    // --g3-rt S: the CLOCK_REALTIME seconds the tracker sees at worker start
    // (the product reads it; default 0 = unknown, the record-only replays).
    uint64_t g3_rt;
    // --g3-stop-at NS (with --g3-garage on): the runtime's capture stop at
    // that time on recorded data (validation/G3_AFTER_SAVE_LOGS_2026-12-11.md).
    // The tracker's heading is handed to the post-stop watch, which follows
    // it in the recorded raw events while the replay's pipeline and tracker
    // run on unchanged. The handover applies the product's own condition
    // (runtime.cpp: no heading that still rests on the assumed forward
    // state); the product's stop_needs_end branch (the end token at the
    // stop) is not replayed. g3_stop_replay rows in --g3-out: the handover
    // (or "refused"), then "parked" at every standstill (the watch would
    // store), "left" at every departure from it (the mark), and "broke" or
    // "data_end", each with the tracker's own heading at that time (which GPS
    // may have corrected since), zero: the newest stored standstill's yaw
    // reading minus the zero in counts and the standstill corrections so far
    // in degrees (G3AfterStop::stand_zero), and pipe: the watch's turn since
    // the handover (without those corrections)
    // minus the pipeline's own yaw integral over the same time (0 when both
    // integrate alike; the pipeline lags by its reorder wait while the car
    // turns) and the pipeline's chain breaks since. forced 1: the tracker's
    // S record was on disk at the stop, where the product writes nothing
    // until the car leaves it; the replay still gives the first standstill
    // its "parked" row, as a computation experiment (what the watch would
    // hold there), not as a write the product makes. Nothing is written to
    // the store; every other output is unchanged.
    uint64_t g3_stop_at;
    // --g3-stop-busy MS (with --g3-stop-at): the worker closes the capture
    // for MS after the stop and reads no motion datagram meanwhile
    // (runtime.cpp: finish_capture before g3_after_stop; boot 21 of the
    // 2026-12-19 upload: at least 574 ms). Only the post-stop watch sees the
    // effect: the datagrams received in that time wait in the socket queue,
    // which holds 11 (net.unix.max_dgram_qlen 10 on the CMU,
    // validation/SHADOW_RUNTIME_2026-09-30.md; Linux 3.0 unix_recvq_full()
    // refuses only above that length), the producer's nonblocking send drops
    // every later one (channel.cpp MotionSender::send_event), and the first
    // datagram after the close is rejected as a sequence discontinuity
    // (MotionCursor::check). At most 2000 ms (beyond, the queued ones would
    // be stale too).
    uint64_t g3_stop_busy_ns;
    std::vector<double> t0s, durations;
    double sweep_from, sweep_to, sweep_step;
    bool sweep, check, real_only;
    // Rule F (validation/REVERSE_GATE_ASSUMED_FORWARD_2026-10-11.md):
    // assume_forward=false is the replay-only beta.10 counterfactual;
    // seed_report adds the "beta_seed" object (default reports unchanged).
    bool assume_forward, seed_report;
    // reverse_fence (--reverse-fence runtime): reproduces the runtime's MODEL
    // session/bus fence for REVERSE messages only (runtime.cpp drain_motion):
    // a REVERSE message is handed to the pipeline only while both recorded
    // fences admit input (the newest shadow_session and shadow_bus rows at
    // the worker turn say input_available; a missing kind counts as admitted),
    // with a receipt time and a positive transport time not before the newer
    // raw_since_ns; otherwise exclude_reverse(). A recorded CHANGED boundary
    // (reset:true) resets the pipeline with a new source (bus) or session
    // epoch. NOT reproduced: POSITION callbacks (the request-level checks of
    // ModelSession/ModelBus::reject), the worker's turn timing of the
    // boundary reads, audit faults. Feed (default): every recorded REVERSE
    // message is fed, no boundary resets.
    // motion_fence (--motion-fence runtime): the same fence for wheel and yaw
    // events: one the fence does not admit never reaches the pipeline (the
    // runtime does not compute it; the raw wheel watch still sees it), and
    // the recorded boundaries (with their resets) are applied as above. A
    // late AA session after unobserved driving (2026-11-22 upload, boot 68)
    // replays as on the car only with it. Feed (default): every recorded
    // wheel/yaw event is fed.
    bool reverse_fence, motion_fence;
    uint64_t cadence_ns, grace_ns, truth_lag_ns, truth_gap_ns;
    double course_min_kmh, coverage_min, poll_hdop;
    // Stopped accuracy (validation/STOPPED_ACCURACY_2026-10-10.md); NAN keeps
    // the product default of beta_profile_tunnel().
    double stopped_accuracy_m, stopped_honest_max_m, crawl_speed_mps;
    // --acc-cap off: the owner marker acc-cap-off (beta.12 numbers: no tunnel
    // reporting ceiling). Default on: the product profile.
    bool acc_cap_off;
    // --stale-speed off (validation/STALE_SPEED_2026-11-25.md): no
    // speed_check candidate (neither the FIX nor the first mode-0 speed is
    // replaced: the behaviour before the stale speed check). --speed-out
    // FILE: one JSON line per LOCATION send of the recorded run with the
    // check's values (private output).
    bool stale_speed;
    std::string speed_out;
    // --position-shift off: the owner marker gpslag-off
    // (validation/GPS_LAG_SHIFT_2026-12-11.md): every send as before the GPS
    // lag shift. On (default, like the product): the recorded LDS association
    // of each POSITION reaches the adapter through the same two readers as on
    // the car, so the shift gets the latitude write time the product way.
    // --shift-out FILE: one line per LOCATION send of the recorded run:
    // receipt time, mode, class, choice, what moved the coordinates
    // (adapter::ShiftSource), the age in ms, adapter::ShiftWhy (private output).
    bool position_shift;
    std::string shift_out;
    // --wheel-scale off: the owner marker wheelscale-off
    // (validation/WHEEL_SCALE_2026-12-11.md). On (default, like the product):
    // the learner runs (wheel_scale journal rows) and the outage dead
    // reckoning uses its k. --wheel-scale-store DIR: wheel-scale.v1 in DIR is
    // read at the start and written at stops (parent run only, as the G3
    // store). --wheel-factor K: see g_wheel_factor.
    bool wheel_scale;
    std::string wheel_scale_store;
    // G11 against 1.0.16: wheel-confirmed GPS evidence and garage bearing on NO_FIX sends.
    bool wheel_evidence, nofix_bearing, garage_exit_budget, garage_exit_hold;
    // --summary-names old: the beta_summary/beta_state field names before
    // 2026-11-25 (BetaController::set_old_names), for the G11 comparison with
    // 1.0.15; the values are the same.
    bool old_names;
    // --t30-pre off: the g3_first t30 row without m_pre (G3Tracker::set_t30_pre),
    // for the G11 comparison with 1.0.15 with the garage carry on.
    bool t30_pre;
    // --low-gyro off: the owner marker low-gyro-off
    // (validation/ENTRY_HEADING_LOWSPEED_GYRO_2026-11-14.md).
    bool low_gyro;
    // Yaw rail (validation/YAW_SATURATION_FIX_2026-10-12.md): --yaw-rail off
    // is the replay-only beta.12 counterfactual (BetaProfile::yaw_rail_policy
    // 0). --heading-trace FROM:TO:FILE writes one line per worker tick with
    // FROM <= t <= TO (journal monotonic seconds): BETA seed state, body
    // heading and honest heading/position budgets, the G3 yaw integral and
    // breaks, pipeline resets and the rail counters, and (v1.0.7) whether a
    // GPS outage is open, its gyro shadow heading and the eps learner state.
    // Default reports unchanged.
    bool yaw_rail;
    double trace_from, trace_to;
    std::string trace_out;
    // --record-out FILE: the record-only drive data rows (fix1, exit_jump,
    // yaw_learn, rec_drop; runtime/drive_record_log.h) of the recorded run,
    // fed like the runtime's PersistentLog. Every other output is the same
    // with or without it.
    std::string record_out;
    std::string map_file;   // --map FILE (default: no map)
    bool stopped_rule_set() const {
        return !std::isnan(stopped_accuracy_m) || !std::isnan(stopped_honest_max_m) || !std::isnan(crawl_speed_mps);
    }
};
Options opt;
R::BetaProfile bridge_profile() {
    R::BetaProfile p = R::beta_profile_tunnel();
    if (!std::isnan(opt.stopped_accuracy_m)) p.stopped_accuracy_m = opt.stopped_accuracy_m;
    if (!std::isnan(opt.stopped_honest_max_m)) p.stopped_honest_max_m = opt.stopped_honest_max_m;
    if (!std::isnan(opt.crawl_speed_mps)) p.crawl_speed_mps = opt.crawl_speed_mps;
    if (opt.acc_cap_off) p.tunnel_report_cap_m = 0.0;
    return p;
}

// --------------------------------------------------- product replay ----
Input in;
uint64_t g_now;
std::vector<A::Observation> pending;   // sink queue, popped by the worker turn
R::BetaShared shared;                  // zero-initialized like runtime.cpp
N::Pipeline nav;
int manager_object, storage_object;
uint32_t fake_calls;
uint8_t fake_sent[48];
bool fake_sent_valid;

uint64_t clock_fn(void*) { return g_now; }
void sink_fn(const A::Observation* o, void*) { pending.push_back(*o); }
// runtime.cpp provenance(): BETA first; the LDS association path cannot
// claim anything (returns false) and no association reader is configured.
bool provenance_fn(void*, const A::PositionContext&, A::Provenance* out, void*) {
    if (R::beta_provenance(shared, out)) return true;
    memset(out, 0, sizeof *out);
    return false;
}
// runtime.cpp observe_send_storage_beta(): the stock session reader stays
// configured (BETA_DECISIONS 3.7); the storage fence is Options.send_storage.
void send_storage_fn(void*, const void* storage) { R::beta_observe_storage(shared, storage); }
void beta_event_fn(void*, const char* what) { R::beta_count_event(shared, what); }
int32_t fake_send(void*, A::VehicleData* d) {
    ++fake_calls;
    fake_sent_valid = d && d->type == 1 && d->length == 48 && d->payload;
    if (fake_sent_valid) memcpy(fake_sent, d->payload, 48);
    return 0;
}

struct Journal {
    std::vector<std::string> lines;
    bool failed;
    Journal() : failed(false) {}
    void line(const char* s) { lines.push_back(s); }
    void fail() { failed = true; }
};
Journal journal;
R::BetaController* beta;
R::WorkerTick model_tick;

struct SendRecord {
    uint64_t t, utc;
    int32_t mode, choice, reason, result;
    bool synthetic, one_call;
    uint8_t original[48], outgoing[48];
    // Stale speed check of this send (adapter Observation).
    int32_t position_class, speed_check, band_lo_e3, band_hi_e3, wheel_e3;
    bool loss_first, g3_bearing;
    // GPS lag shift of this send (adapter Observation).
    bool shift_ran;
    int32_t shift_source, shift_why;
    uint32_t shift_age_ms;
    // The pipeline's wheel speed at the send (speed_publication, mm/s, -1 none):
    // the reference of --speed-out, whatever the check decided.
    int32_t ref_e3;
    // The POSITION of this call and the pipeline's newest outage when it
    // came (real_outage_list).
    double lat, lon, heading, kmh;
    N::WheelEpisode episode;
    double pre_cap_radius_m;
};
std::vector<SendRecord> sends;
// --position-shift on: the recorded association of the POSITION being
// replayed, handed over the way runtime.cpp does (request reader, then the
// association reader; the adapter itself decides whether it matches). The
// call and generation are those of this run: the recorded ones named the
// recorded run's calls.
const R::lds_association::Owned* replay_association;
R::request_trace::Result request_fn(const void*, R::request_trace::Trace* out, void*) {
    *out = R::request_trace::Trace();
    if (!replay_association || replay_association->result != R::lds_association::MATCHED_LOCKED_FOR_SEND)
        return R::request_trace::NOT_FOUND;
    out->request.id = replay_association->request_id; out->request.epoch = replay_association->request_epoch;
    out->worker.id = replay_association->worker_id; out->worker.epoch = replay_association->worker_epoch;
    return R::request_trace::OK;
}
bool association_fn(const A::PositionContext& c, R::lds_association::Owned* out, void*) {
    if (!replay_association || replay_association->result != R::lds_association::MATCHED_LOCKED_FOR_SEND)
        return false;
    *out = *replay_association;
    out->call_sequence = c.call_sequence; out->prediction_generation = c.prediction_generation;
    return true;
}

void g3_send_record(const Fix& f, uint64_t t, const SendRecord& r);
// One OEM POSITION callback with at most one LOCATION send.
void oem_call(const Fix& f, bool synthetic, uint64_t t, const uint8_t* original_or_null) {
    g_now = t;
    uint8_t position[72];
    memset(position, 0, sizeof position);
    put32(position, uint32_t(f.mode));
    put64(position + 8, f.utc);
    putd(position + 16, f.lat); putd(position + 24, f.lon);
    put32(position + 32, uint32_t(f.altitude));
    putd(position + 40, f.heading); putd(position + 48, f.kmh);
    putd(position + 56, f.horizontal); putd(position + 64, f.vertical);
    const N::SpeedPublication ref = nav.speed_publication(t);
    replay_association = synthetic ? 0 : &f.association;
    A::position_enter(&manager_object, position);
    replay_association = 0;
    if (f.has_send) {
        uint8_t original[48];
        if (original_or_null) memcpy(original, original_or_null, 48);
        else if (f.has_original) memcpy(original, f.original, 48);
        else synth_original(f, t, original);
        uint8_t payload[48];
        memcpy(payload, original, 48);
        A::VehicleData data = {1, payload, 48};
        fake_calls = 0; fake_sent_valid = false;
        const size_t before = pending.size();
        const int32_t result = A::send_vehicle_data(&storage_object, &data);
        SendRecord r = SendRecord();
        r.t = t; r.utc = f.utc; r.mode = f.mode; r.synthetic = synthetic; r.result = result;
        r.one_call = fake_calls == 1 && fake_sent_valid && result == 0 &&
                     !memcmp(payload, original, 48); // caller buffer untouched
        memcpy(r.original, original, 48);
        memcpy(r.outgoing, fake_sent_valid ? fake_sent : original, 48);
        r.choice = -1; r.reason = -1;
        r.lat = f.lat; r.lon = f.lon; r.heading = f.heading; r.kmh = f.kmh;
        r.ref_e3 = ref.ok ? int32_t(lround(ref.speed_mps * 1000)) : -1;
        r.episode = nav.wheel_episode();
        for (size_t i = before; i < pending.size(); ++i)
            if (pending[i].kind == A::Observation::SEND) {
                r.choice = int32_t(pending[i].choice); r.reason = int32_t(pending[i].reason);
                r.position_class = int32_t(pending[i].position_class);
                r.speed_check = pending[i].speed_check; r.band_lo_e3 = pending[i].band_lo_e3;
                r.band_hi_e3 = pending[i].band_hi_e3; r.wheel_e3 = pending[i].wheel_e3;
                r.loss_first = pending[i].loss_first;
                r.g3_bearing = pending[i].g3_bearing;
                r.shift_ran = pending[i].shift_ran; r.shift_source = pending[i].shift_source;
                r.shift_why = pending[i].shift_why; r.shift_age_ms = pending[i].shift_age_ms;
            }
        // The controller saves this alongside the last successfully published
        // snapshot. A replacement is the send that consumed that snapshot.
        if (opt.pre_cap_budget && r.choice == A::BETA_REPLACEMENT)
            r.pre_cap_radius_m = beta->last_honest_accuracy();
        sends.push_back(r);
        if (!opt.g3_send_out.empty()) g3_send_record(f, t, r);
    }
    A::position_leave();
}

size_t raw_index, gear_index;
// --reverse-fence runtime: the newest recorded session/bus boundary state.
struct FenceState { bool session_available, bus_available; uint64_t session_since, bus_since; };
FenceState fence = {true, true, 0, 0};
size_t boundary_index;
R::MotionGapTracker motion_gap;
// Recorded-replay exposure of the MODEL reverse latch (design decision 7):
// BETA cannot seed or keep a DR anchor while it is unknown.
struct LatchExposure { uint64_t moving_ticks, moving_latched_ticks; };
// --seed-report: moving time with a seeded BETA core and the first seed.
struct SeedExposure { uint64_t moving_seeded_ticks, first_seed_ns, seeded_ticks; };
SeedExposure seed_exposure;
LatchExposure latch_exposure;
bool count_latch = true;  // parent only; window children stop counting
// G3 record-only tracker: rows in their own journal, so every BETA output
// (journal, report, CSV) is the same with it off, on or slow.
R::G3Tracker g3;
Journal g3_journal;
uint64_t g3_anchor_seen;
struct G3Job { bool active, sync; unsigned target; uint32_t seq; uint64_t due; char line[R::G3_RECORD_MAX]; size_t n; } g3_job;
// --g3-garage on: the runtime's lazy previous-product-boot token watch
// (fed with every recorded wheel event; persistent recordings keep raw rows
// only inside trigger windows, so the first window gap ends as blind_gap).
R::G3TokenWatch g3_watch;
// --g3-stop-at: 0 before the stop, 1 while the watch follows, 2 ended.
R::G3AfterStop g3_after;
int g3_after_state;
std::string g3_after_end;   // the "data_end" row of the newest turn
N::G3Motion g3_after_from;  // the pipeline's motion at the handover
double g3_after_deg;        // the heading handed over
double g3_after_zero, g3_after_fix;   // stand_zero(): the newest standstill's reading minus the zero (counts), the corrections so far (deg)
bool g3_after_forced;       // the tracker's S record was on disk at the stop (see --g3-stop-at)
uint64_t g3_after_stop_ns;  // the replayed stop (--g3-stop-busy)
unsigned g3_busy_queued, g3_busy_dropped;   // --g3-stop-busy: datagrams queued and dropped while busy
bool g3_busy_rejected;      // --g3-stop-busy: the first datagram after the close was rejected
// --g3-stop-busy: what becomes of a recorded datagram received at t while
// the worker closes the capture: 0 read (in time or from the queue), 1
// dropped by the producer, 2 rejected by the receiver.
int g3_busy_fate(uint64_t t) {
    if (!opt.g3_stop_busy_ns || t <= g3_after_stop_ns) return 0;
    if (t <= g3_after_stop_ns + opt.g3_stop_busy_ns) {
        if (g3_busy_queued < 11) { ++g3_busy_queued; return 0; }
        ++g3_busy_dropped; return 1;
    }
    if (g3_busy_dropped && !g3_busy_rejected) { g3_busy_rejected = true; return 2; }
    return 0;
}
std::string g3_stop_row(const char* event, uint64_t now, const R::G3StopHeading& t, const N::G3Motion& m) {
    const R::G3StopHeading& a = g3_after.h;
    char line[400];
    snprintf(line, sizeof line,
        "{\"kind\":\"g3_stop_replay\",\"mono_ns\":%llu,\"event\":\"%s\",\"why\":\"%s\","
        "\"after\":[%d,%.2f,%.2f],\"tracker\":[%d,%.2f,%.2f],\"diff_deg\":%.2f,\"pipe\":[%.2f,%u],\"m\":%.1f,"
        "\"zero\":[%.2f,%.2f],\"forced\":%d}",
        (unsigned long long)now, event, g3_after.why, int(a.on), a.deg, a.unc, int(t.on), t.deg, t.unc,
        a.on && t.on ? R::g3_wrap180(a.deg - t.deg) : 0.0,
        a.on ? R::g3_wrap180(a.deg - g3_after_fix - g3_after_deg - (m.turn_rad - g3_after_from.turn_rad) * 180.0 / R::G3_PI) : 0.0,
        m.breaks - g3_after_from.breaks, g3_after.watch.distance_m, g3_after_zero, g3_after_fix, int(g3_after_forced));
    return line;
}
void g3_stop_replay(uint64_t now, const R::G3Sample& sample) {
    R::G3StopHeading t;
    g3.stop_heading(sample, nav.beta_profile_in_use().yaw_zero, nav.yaw_rad_per_count(), &t);
    const char* event = 0;
    if (!g3_after_state) {
        // runtime.cpp: not from a BETA heading that still rests on the
        // assumed forward state.
        if (nav.seed_from_assumption()) t = R::G3StopHeading();
        // runtime.cpp g3_after_stop; parked=false: the row of the first
        // standstill after the stop is wanted whatever the store holds
        // (forced: a computation experiment, see --g3-stop-at).
        g3_after_forced = t.parked;
        t.parked = false;
        t.watch_m = g3_watch.distance_m; t.watch_faults = g3_watch.faults;
        g3_after.start(now, g3_watch.kmh_per_count, g3_watch.zero_kmh, &g3_watch, now);
        g3_after.follow(t, g3_watch);
        g3_after_state = g3_after.h.on ? 1 : 2;
        g3_after_from = sample.motion; g3_after_deg = t.deg; g3_after_stop_ns = now;
        event = g3_after.h.on ? "handover" : "refused";
    } else if (g3_after.check(now)) { event = "broke"; g3_after_state = 2; }
    else if (g3_after.departed()) { event = "left"; g3_after.h.parked = false; }   // g3_after_stop_io
    else if (g3_after.park_due(now)) {
        g3_after_zero = g3_after.still_n ? g3_after.still_sum / g3_after.still_n - g3_after.h.zero : 0.0;
        g3_after_fix += g3_after.stand_zero();
        if (g3_after.check(now)) { event = "broke"; g3_after_state = 2; }   // the uncertainty limit: nothing stored
        else {
            event = "parked";
            g3_after.h.parked = true; g3_after.park_m = g3_after.watch.distance_m; g3_after.park_deg = g3_after.h.deg;
        }
    }
    if (event) g3_journal.line(g3_stop_row(event, now, t, sample.motion).c_str());
    g3_after_end = g3_after_state == 1 ? g3_stop_row("data_end", now, t, sample.motion) : "";
}
// --g3-send on: the bearing send window (rows into g3_journal).
R::G3Send g3send;
std::vector<std::string> g3_send_lines;   // --g3-send-out
// --g3-send-out: one line per LOCATION send of the recorded run (parent only).
void g3_send_record(const Fix& f, uint64_t t, const SendRecord& r) {
    if (!count_latch) return;
    const N::G3Motion& m = nav.g3_motion();
    char line[640];
    snprintf(line, sizeof line,
        "{\"t_ns\":%llu,\"mode\":%d,\"utc\":%llu,\"kmh\":%.3f,\"course\":%.3f,\"choice\":%d,"
        "\"reason\":%d,\"result\":%d,\"orig\":[%d,%lld],\"sent\":[%d,%lld],\"wheel\":%.3f,"
        "\"turn\":%.6f,\"breaks\":%u,\"g3\":\"%s\",\"phase\":\"%s\",\"h\":%.3f%s}",
        (unsigned long long)t, f.mode, (unsigned long long)f.utc, f.kmh, f.heading, r.choice,
        r.reason, r.result, int(r.original[40]), (long long)int32_t(get32(r.original + 44)),
        int(r.outgoing[40]), (long long)int32_t(get32(r.outgoing + 44)),
        std::isfinite(m.speed_mps) ? m.speed_mps : -1.0, std::isfinite(m.turn_rad) ? m.turn_rad : 0.0,
        m.breaks, R::g3_state_name(g3.state()), R::g3_send_phase_name(g3send.phase()),
        g3send.heading(), r.g3_bearing ? ",\"g3_bearing\":true" : "");
    g3_send_lines.push_back(line);
}
// --record-out: the drive data rows in their own file (no gate: every row
// is written).
R::DriveRecordLog record;
bool record_on;
std::vector<std::string> record_lines;
unsigned record_sink(void*, const char* row) { record_lines.push_back(row); return R::DriveRecordLog::GATE_OPEN; }
bool g3_replacing(R::BetaState s) {
    return s == R::BETA_GPS_LOST || s == R::BETA_ENGAGED || s == R::BETA_NO_FIX || s == R::BETA_SPEED_ENGAGED;
}
// --wheel-scale on: the worker's keeper (journal rows, when to write) after the
// G3 tick, with the store write done at once (the G3 mailbox idle, as the G3
// job). Only the parent run writes DIR/wheel-scale.v1; the others succeed.
R::WheelScaleKeeper ws_keeper;
uint32_t ws_counted, ws_loaded_writes;
unsigned ws_blocks[5];  // closed blocks by WheelScaleResult (report)
void wheel_scale_turn(uint64_t now) {
    const N::WheelScale& ws = nav.wheel_scale();
    ws_keeper.block_rows(journal, ws);
    for (N::WheelScaleReport r; ws_counted < ws.report_seq();)
        if (ws.report(++ws_counted, &r)) ++ws_blocks[r.result];
    char line[R::WHEEL_SCALE_LINE_MAX];
    size_t n = 0;
    uint32_t seq = 0, g3_seq = 0;
    bool sync = false;
    if (!ws_keeper.take_request(now, ws, !g3_job.active, g3.in_flight(&g3_seq),
                                R::g3_io_block_reason(true, g3_replacing(beta->state()), true, false, opt.writer_lag_ns),
                                line, sizeof line, &n, &seq, &sync))
        return;
    R::G3IoResult r = {R::G3_IO_OK, 0, 0, R::G3_STEP_NONE, now, now};
    if (count_latch && !opt.wheel_scale_store.empty())
        r = R::wheel_scale_write_io(opt.wheel_scale_store.c_str(), line, n, sync);
    uint32_t stored = 0;
    if (ws_keeper.result(journal, now, seq, r, &stored)) nav.wheel_scale_stored(stored);
}
void g3_turn(uint64_t now) {
    R::G3Course course;
    const bool found = g3.wants_course() && R::g3_find_course(nav, &g3_anchor_seen, &course);
    // --g3-rt: the wall clock advances with the replay (stored records carry it).
    R::G3Sample sample = R::g3_sample(nav, now, opt.g3_rt ? opt.g3_rt + now / 1000000000ULL : 0);
    sample.beta_replacing = g3_replacing(beta->state());
    sample.writer_lag_ns = opt.writer_lag_ns;
    if (g3.token_wanted()) sample.token_why = g3_watch.check(now);
    R::g3_pre_session(sample, g3_watch);
    // --g3-garage on: the runtime's garage idle rule (a write without fsync
    // may run while BETA replaces; the tracker requests no fsync then).
    // The runtime's g3_io_block with a store thread, a writer and no
    // drain; only the replacing state and the lag vary.
    g3.tick(g3_journal, sample, found ? &course : 0,
            R::g3_io_block_reason(true, sample.beta_replacing && !opt.g3_garage, true, false,
                                  opt.writer_lag_ns));
    // runtime.cpp g3_pump: a rule F taint end cancels the in-flight write.
    if (g3_job.active) {
        const char* why = g3.discard_cancel(sample);
        if (why) {
            g3.note_cancel(why);
            R::G3IoResult c = {R::G3_IO_CANCELLED, 0, 0, R::G3_STEP_RENAME, now, now};
            g3.store_result(g3_journal, now, g3_job.seq, c);
            g3_job.active = false;
        }
    }
    if (g3_job.active && now >= g3_job.due) {
        const uint64_t began = g3_job.due - (opt.g3 == "slow" ? 3000000000ULL : 0);
        R::G3IoResult r = {R::G3_IO_OK, 0, now - began, R::G3_STEP_NONE, began, now};
        // Only the parent run writes the real store file (or the lazy token).
        if (count_latch && !opt.g3_store.empty())
            r = g3_job.target == R::G3_TARGET_TOKEN ?
                R::g3_write_atomic_at(opt.g3_store.c_str(), R::G3_LAST_START_NAME, R::G3_LAST_START_TEMP,
                                      g3_job.line, g3_job.n, 0, 0, 0, false) :
                R::g3_write_atomic(opt.g3_store.c_str(), g3_job.line, g3_job.n, 0, 0, 0, g3_job.sync);
        g3.store_result(g3_journal, now, g3_job.seq, r);
        g3_job.active = false;
    }
    // runtime.cpp (review P3): the token's synchronous attempt once the store
    // thread cannot write it, never while BETA replaces.
    if (const char* due = g3.token_sync_due(sample.beta_replacing)) {
        R::G3IoResult r = {R::G3_IO_OK, 0, 0, R::G3_STEP_NONE, now, now};
        if (count_latch && !opt.g3_store.empty())
            r = R::g3_last_start_write_io(opt.g3_store.c_str(), g3.boot_id(), R::G3_LAST_START_SYNC_TEMP);
        g3.token_sync(g3_journal, now, due, r);
    }
    if (!g3_job.active && g3.take_request(g3_job.line, sizeof g3_job.line, &g3_job.n, &g3_job.seq, &g3_job.sync,
                                          &g3_job.target)) {
        g3_job.active = true;
        g3_job.due = now + (opt.g3 == "slow" ? 3000000000ULL : 0);
    }
    // runtime.cpp: the bearing send after the tracker (journal always current here).
    if (opt.g3_send) {
        R::G3SendView v;
        v.now = now; v.journal_ok = !journal.failed;
        v.beta_live = beta->live(); v.beta_armed = beta->state() == R::BETA_ARMED;
        v.adapter_ok = !A::faulted() && A::mode() == A::BETA && !A::beta_held();
        v.source_epoch = shared.source_epoch.load(); v.session_epoch = shared.storage_epoch.load();
        v.cadence_fences = beta->cadence_fences();
        g3send.tick(g3_journal, g3, sample, v);
    }
    if (opt.g3_stop_at && g3_after_state < 2 && now >= opt.g3_stop_at) g3_stop_replay(now, sample);
}
// One worker turn at the tick grid, in runtime order: pop observations,
// receive motion, drain on the MODEL tick, then the BETA tick.
bool wheel_at(uint64_t t, double* mps);
void heading_trace(uint64_t now);
void worker_turn(uint64_t now) {
    g_now = now;
    for (size_t i = 0; i < pending.size(); ++i) {
        const A::Observation& o = pending[i];
        // runtime.cpp: the PersistentLog sees the observation before the
        // BETA controller (honest budget of its latest publication).
        if (record_on) {
            record.set_wheel_episode(nav.wheel_episode());
            if (o.kind == A::Observation::POSITION) record.set_withdrawal(beta->withdrawn_at(), beta->reason());
            record.observation(o, beta->last_honest_accuracy(), now, record_sink, 0);
        }
        if (o.kind == A::Observation::SEND) { beta->send(o); nav.note_send(o); }
        if (o.kind == A::Observation::SEND && g3.active()) g3.location(g3_journal,o,g3send.pending_or_active());
        if (o.kind == A::Observation::SEND && g3send.active()) g3send.send(g3_journal, o, now);
        if (o.kind == A::Observation::POSITION) {
            if (o.reason != A::CONTEXT_UNAVAILABLE) nav.enqueue_position(o);
            beta->position(journal, o, now);
            if (g3.active()) g3.position(g3_journal, o, nav.g3_motion());
            if (g3.active()) g3send.position(g3_journal, o, nav.g3_motion().speed_mps, now);
        }
    }
    pending.clear();
    // runtime.cpp: sync_model_boundaries() runs before drain_motion().
    while ((opt.reverse_fence || opt.motion_fence) && boundary_index < in.boundaries.size() &&
           in.boundaries[boundary_index].t <= now) {
        const Boundary& b = in.boundaries[boundary_index++];
        if (b.reset) {
            mx5_dr_context c = nav.context();
            if (b.bus) ++c.source_epoch; else ++c.session_epoch;
            ++c.generation;
            nav.reset(c);
        }
        if (b.bus) { fence.bus_available = b.available; fence.bus_since = b.since; }
        else { fence.session_available = b.available; fence.session_since = b.since; }
    }
    while (opt.park_heading && gear_index<in.gears.size() && in.gears[gear_index].available<=now) {
        const GearObservation& obs=in.gears[gear_index++];
        nav.park_gear(obs.gear);
        R::g3_log_gear(g3_journal,obs.gear,obs.available);
    }
    while (raw_index < in.raws.size() && in.raws[raw_index].t <= now) {
        const Raw& r = in.raws[raw_index++];
        if (r.reset) {
            mx5_dr_context c = nav.context();
            ++c.source_epoch; ++c.generation;
            // runtime.cpp drain_motion: a short same-producer gap keeps the
            // reverse latch (runtime/motion_gap.h), anything else clears it.
            uint64_t missing = 0, span = 0;
            if (motion_gap.reject(r.rejected_decoded, r.rejected_reason, r.rejected, &missing, &span))
                nav.reset_keep_reverse(c);
            else nav.reset(c);
            // runtime.cpp drain_motion: a rejected message (g3_after_stop:
            // whether it only says that datagrams were lost).
            g3_watch.fault();
            // A recorded rejected datagram took a queue slot like any other
            // (--g3-stop-busy); unless dropped there, the watch gets it with
            // its values as runtime.cpp passes d.rejected (a first datagram
            // after the close keeps its recorded reason: the receiver checks
            // it before the sequence).
            if (g3_after_state == 1 &&
                g3_busy_fate(r.rejected_decoded && r.rejected.received_ns ? r.rejected.received_ns : r.t) != 1)
                g3_after.rejected(r.rejected_decoded && N::receive_lost(r.rejected_reason),
                                  r.rejected_decoded && r.rejected_values ? &r.rejected : 0);
        } else {
            const int busy = g3_after_state == 1 ? g3_busy_fate(r.event.received_ns) : 0;
            // The receiver decodes the rejected datagram (MotionCursor::check
            // only refused its sequence number): runtime.cpp passes it on.
            if (busy == 2) g3_after.rejected(N::receive_lost(N::RECEIVE_SEQUENCE), &r.event);
            uint64_t missing = 0, span = 0;
            if (motion_gap.accept(r.event, &missing, &span) == R::MotionGapTracker::TOO_LARGE)
                nav.exclude_reverse(N::LATCH_CLEAR_INPUT_GAP);
            if (record_on) record.motion(r.event, N::research_model_profile());
            if (g3_watch.active)
                g3_watch.raw(g3_journal,r.event,nav.beta_profile_in_use().yaw_zero,
                             nav.yaw_rad_per_count(),opt.park_heading);
            if (g3_after_state == 1 && !busy) {   // runtime.cpp g3_after_stop
                if (r.event.kind == N::WHEELS) g3_after.wheel(r.event.received_ns, r.event.raw);
                g3_after.turn(r.event);
            }
            const bool reverse = r.event.kind == N::REVERSE;
            if (reverse ? opt.reverse_fence : opt.motion_fence) {
                const uint64_t since = fence.bus_since > fence.session_since ? fence.bus_since : fence.session_since;
                const bool old_transport = r.event.source_mono_ms > 0 &&
                    uint64_t(r.event.source_mono_ms) <= UINT64_MAX / 1000000ULL &&
                    uint64_t(r.event.source_mono_ms) * 1000000ULL < since;
                if (!fence.session_available || !fence.bus_available ||
                    r.event.received_ns < since || old_transport) {
                    if (reverse) nav.exclude_reverse_event(r.event);
                    continue;
                }
            }
            nav.enqueue_raw(r.event);
            // runtime.cpp drain_motion: the watch's pre-session view ends at
            // the first admitted wheel event.
            if (r.event.kind == N::WHEELS) g3_watch.admit();
        }
    }
    if (model_tick.due(now)) {
        if (now > nav.reorder_ns()) nav.drain(now - nav.reorder_ns());
        const char* fault = journal.failed ? "journal_failed" :
            A::faulted() ? "adapter_fault" :
            A::mode() != A::BETA ? "adapter_mode_changed" : 0;
        // runtime.cpp: the cadence fence (POSITION/SEND gap > 3 s) first; a
        // held LOST episode resets only when it does not resume.
        if (!fault && beta->cadence_fence(journal, now) == R::BETA_CADENCE_RESET) nav.fence_beta();
        if (beta->take_cadence_reset(now)) nav.fence_beta();
        beta->tick(journal, now, nav, true, nav.status().last_received_ns, 1, fault);
        if (g3.active()) g3_turn(now);
        if (opt.wheel_scale && !journal.failed) wheel_scale_turn(now);
        if (!opt.trace_out.empty()) heading_trace(now);
        if (record_on) record.poll(now, record_sink, 0);
        double w;
        if (count_latch && wheel_at(now, &w) && w > 1.0) {
            ++latch_exposure.moving_ticks;
            if (nav.reverse_latched()) ++latch_exposure.moving_latched_ticks;
            if (nav.beta_seeded()) ++seed_exposure.moving_seeded_ticks;
        }
        if (count_latch && nav.beta_seeded()) {
            ++seed_exposure.seeded_ticks;
            if (!seed_exposure.first_seed_ns) seed_exposure.first_seed_ns = now;
        }
    }
}

// --heading-trace: one line per worker tick inside the requested span.
void heading_trace(uint64_t now) {
    static FILE* out = 0;
    const double t = now / 1e9;
    if (t < opt.trace_from || t > opt.trace_to) return;
    if (!out && !(out = fopen(opt.trace_out.c_str(), "w"))) return;
    const mx5_dr_snapshot& e = nav.beta_estimate();
    const N::G3Motion& m = nav.g3_motion();
    const N::YawRailCounts& r = nav.yaw_rail();
    fprintf(out, "%.2f seeded=%d heading=%.1f hb=%.1f err=%.1f g3_turn=%.1f g3_breaks=%u resets=%llu "
            "latched=%d rail=%llu/%llu/%llu outage=%d shadow=%.3f eps=%.6f eps_blocks=%u\n", t, int(nav.beta_seeded()),
            nav.beta_seeded() ? e.body_heading_rad * 180 / PI : NAN,
            nav.beta_seeded() ? nav.beta_heading_budget_rad() * 180 / PI : NAN,
            nav.beta_seeded() ? e.error_budget_m + nav.beta_rotation_budget_m() : NAN,
            m.turn_rad * 180 / PI, m.breaks, (unsigned long long)nav.status().resets,
            int(nav.reverse_latched()), (unsigned long long)r.moving, (unsigned long long)r.parked,
            (unsigned long long)r.reset, int(nav.wheel_episode().active),
            nav.wheel_episode().active && nav.wheel_episode().shadow_ok ?
                nav.wheel_episode().gyro_heading_rad * 180 / PI : NAN,
            nav.wheel_eps().eps(), nav.wheel_eps().blocks());
    fflush(out);
}

bool start_product(uint64_t t) {
    A::Options o = A::Options();
    o.sink = sink_fn; o.clock = clock_fn; o.provenance = provenance_fn;
    o.max_snapshot_age_ns = 500000000ULL; o.allow_assist = false;
    o.session_reader = A::read_send_session; o.send_storage = send_storage_fn;
    o.allow_beta = true; o.beta_event = beta_event_fn;
    // The vehicle case: libpatch owns the session slots and install_v74
    // declined session observation, so every send session is UNOBSERVED.
    o.sessions_declined = true;
    if (opt.position_shift || opt.wheel_scale) { o.request_reader = request_fn; o.association_reader = association_fn; }
    if (!A::configure(fake_send, o) || !A::set_mode(A::OBSERVE)) return false;
    A::set_position_shift(opt.position_shift);
    const mx5_dr_context x = {1, 1, 1};
    R::BetaProfile profile=R::beta_profile_tunnel();
    profile.wheel_evidence=opt.wheel_evidence;
    // Counterfactuals are replay-only. Controller/bridge still use the same
    // tunnel budgets; only the pipeline's engagement policy changes.
    if (opt.engagement=="legacy") profile.continuous_anchor=false;
    if (!opt.assume_forward) profile.assume_forward=false;
    if (!opt.yaw_rail) profile.yaw_rail_policy=0;
    if (opt.engagement=="latest-course") {
        profile.course_weight_kmh=0.001;
        profile.course_innovation_rad=1e6;
        profile.course_correction_rad=PI;
        profile.wheel_gps_speed_max_diff_kmh=1e6;
    }
    if (!nav.init_model(N::research_model_profile(), mx5_dr_default_config(), x, true, true, true) ||
        !nav.enable_beta(profile))
        return false;
    nav.set_garage_reference(opt.garage_reference && opt.g3_garage);
    static R::BetaController controller(shared);
    beta = &controller;
    // Replay-only: the controller/bridge use the tunnel profile with the
    // given stopped-accuracy constants (the pipeline does not read them).
    if ((opt.stopped_rule_set() || opt.acc_cap_off) && !controller.set_profile(bridge_profile())) return false;
    if (!controller.set_stale_speed(opt.stale_speed)) return false;
    if (!controller.set_position_shift(opt.position_shift)) return false;
    if (!controller.set_old_names(opt.old_names)) return false;
    g_now = t;
    if (!beta->enable(journal, t, 0) || A::mode() != A::BETA) return false;
    if (opt.g3 == "on" || opt.g3 == "slow") {
        R::G3Record stored = R::g3_record();
        R::G3Load load = R::G3_LOAD_MISSING;
        const std::string boot = in.boot_id.size() == 36 ? in.boot_id : std::string("unknown");
        // runtime.cpp: the previous-product-boot token is read before the
        // record (it lives next to it): swapped at this start with the
        // marker (--g3-garage off), rewritten lazily with the garage carry
        // (worker-boot file in the same directory).
        char prev_boot[37] = "unread";
        const char* swap = 0;
        if (!opt.g3_store.empty() && opt.g3_garage) {
            R::g3_last_start_read(opt.g3_store.c_str(), prev_boot);
            const R::G3WorkerStart w = R::g3_worker_boot_mark(opt.g3_store.c_str(), boot.c_str());
            swap = R::g3_worker_start_name(w);
            if (w != R::G3_WORKER_FIRST) R::g3_last_start_write(opt.g3_store.c_str(), boot.c_str());
            if (w == R::G3_WORKER_RESTART) snprintf(prev_boot, sizeof prev_boot, "%s", boot.c_str());
        } else if (!opt.g3_store.empty()) R::g3_last_start_swap(opt.g3_store.c_str(), boot.c_str(), prev_boot);
        if (!opt.g3_store.empty()) load = R::g3_load(opt.g3_store.c_str(), &stored);
        g3.set_t30_pre(opt.t30_pre);
        g3.set_park_diagnostics(opt.park_heading);
        g3.set_mark_diagnostics(opt.garage_exit_hold);
        g3.set_garage_exit_budget(opt.garage_exit_budget && opt.nofix_bearing);
        g3.start(t, true, "replay", boot.c_str(), "none", opt.g3_rt, load, stored, opt.g3_garage, prev_boot, swap);
        // runtime.cpp: the watch runs for the lazy token and for every
        // garage-on tracker (moved_before_session reads it).
        if (g3.token_wanted() || (g3.active() && g3.garage())) {
            const N::ModelProfile p = N::research_model_profile();
            g3_watch.start(t, p.wheel_kmh_per_count, p.wheel_zero_kmh);
        }
        g3.journal_start(g3_journal, t);
    }
    g3send.start(opt.g3_send && g3.active(), g3.garage(), opt.nofix_bearing, opt.garage_exit_hold);
    return true;
}

// ----------------------------------------------------------- evaluation ----
// Send-time position classes (validation/BETA_DECISIONS_2026-10-05.md 1), from
// the original POSITION mode and GetPosition utc_s only:
//   LOST   mode 0 (lost after a fix: frozen fields, HDOP 99/99)
//   NO_FIX mode 1/2 with utc_s 0 (no fix since boot: stored stale fix)
//   FIX    mode 1/2 with utc_s > 0
//   OTHER  mode 3, undecodable, anything else
// The checker validates full LOST replacements and the field overlays
// authorized for each position class.
enum FixClass { CLASS_LOST = 0, CLASS_NO_FIX, CLASS_FIX, CLASS_OTHER, CLASS_COUNT };
const char* class_name(int c) {
    static const char* const names[] = {"LOST", "NO_FIX", "FIX", "OTHER"};
    return c >= 0 && c < CLASS_COUNT ? names[c] : "UNKNOWN";
}
int classify(int32_t mode, uint64_t utc) {
    if (mode == 0) return CLASS_LOST;
    if (mode == 1 || mode == 2) return utc ? CLASS_FIX : CLASS_NO_FIX;
    return CLASS_OTHER;
}
enum Change { CHANGE_NONE = 0, CHANGE_SPEED = 1, CHANGE_REPLACED = 2,
              CHANGE_BEARING = 3, CHANGE_SPEED_BEARING = 4 };
bool changes_speed(int change) { return change == CHANGE_SPEED || change == CHANGE_SPEED_BEARING; }
struct SendEval {
    int32_t window;
    double t_s, elapsed_s;
    int32_t mode, choice, reason, result, cls, change;
    uint8_t synthetic, replaced, payload_ok, accuracy_ok, contract_ok, after_return,
            has_truth, has_course, has_wheel, speed_ok;
    double accuracy_m, error_m, speed_mps, wheel_mps, gps_kmh, bearing_deg, course_deg,
           bearing_error_deg, lat, lon, pre_cap_radius_m;
};
struct WindowEval {
    int32_t id, exit_status;
    double t0_s, d_s, entry_kmh;
    int32_t sends, mode0_sends, replaced, with_truth, covered;
    double first_replaced_s, longest_engaged_s;
    char withdrawals[512], never[128];
};

double dist_m(double lat1, double lon1, double lat2, double lon2) {
    const double m = 111132.954 - 559.822 * cos(2 * lat1 * PI / 180);
    const double p = 111412.84 * cos(lat1 * PI / 180);
    const double dn = (lat2 - lat1) * m, de = (lon2 - lon1) * p;
    return sqrt(dn * dn + de * de);
}
double wrap180(double a) {
    a = std::fmod(a, 360.0);
    if (a > 180) a -= 360;
    if (a <= -180) a += 360;
    return a;
}
// The time each truth fix stands for. --position-shift off: when it reached
// the POSITION hook, as before. On: when the receiver measured it (hook time
// minus adapter::gps_fix_age_ns, the same age the product uses), because the
// sends are then meant to be where the car is at the send, not where the
// newest fix was measured. Never decreasing.
std::vector<uint64_t> truth_time;
void set_truth_time() {
    truth_time.resize(in.truth.size());
    for (size_t i = 0; i < in.truth.size(); ++i) {
        uint64_t t = in.truth[i].t;
        if (opt.position_shift) {
            const uint64_t age = A::gps_fix_age_ns(t, in.truth[i].association);
            t = t > age ? t - age : 0;
        }
        truth_time[i] = i && t < truth_time[i - 1] ? truth_time[i - 1] : t;
    }
}
bool truth_at(uint64_t t, double* lat, double* lon, double* kmh, double* course, bool* has_course) {
    const uint64_t q = t + opt.truth_lag_ns;
    const std::vector<Fix>& v = in.truth;
    size_t lo = 0, hi = v.size();
    while (lo < hi) { const size_t mid = (lo + hi) / 2; if (truth_time[mid] <= q) lo = mid + 1; else hi = mid; }
    if (!lo || lo >= v.size()) return false;
    const Fix& a = v[lo - 1]; const Fix& b = v[lo];
    const uint64_t ta = truth_time[lo - 1], tb = truth_time[lo];
    if (tb - ta > opt.truth_gap_ns) return false;
    const double w = tb > ta ? double(q - ta) / double(tb - ta) : 0;
    *lat = a.lat + (b.lat - a.lat) * w; *lon = a.lon + (b.lon - a.lon) * w;
    *kmh = a.kmh + (b.kmh - a.kmh) * w;
    const Fix& n = w < 0.5 ? a : b;
    *has_course = a.kmh >= opt.course_min_kmh && b.kmh >= opt.course_min_kmh &&
                  std::isfinite(n.heading);
    *course = n.heading;
    return true;
}
bool wheel_at(uint64_t t, double* mps) {
    const std::vector<Wheel>& v = in.wheels;
    size_t lo = 0, hi = v.size();
    while (lo < hi) { const size_t mid = (lo + hi) / 2; if (v[mid].t <= t) lo = mid + 1; else hi = mid; }
    if (!lo || t - v[lo - 1].t > 300000000ULL) return false;
    *mps = v[lo - 1].mps;
    return true;
}
// Only lat/lon (8..15), hasAccuracy (16), accuracy (20..23), hasSpeed (32),
// speed (36..39), hasBearing (40) and bearing (44..47) may change.
bool allowed_byte(unsigned i) {
    return (i >= 8 && i <= 16) || (i >= 20 && i <= 23) || i == 32 || (i >= 36 && i <= 40) ||
           (i >= 44 && i <= 47);
}

SendEval evaluate(const SendRecord& r, int window, uint64_t t0, uint64_t end_ns, uint64_t run_start) {
    SendEval s = SendEval();
    s.window = window; s.t_s = r.t / 1e9;
    s.elapsed_s = run_start != NONE && r.t >= run_start ? (r.t - run_start) / 1e9 : NAN;
    s.mode = r.mode; s.choice = r.choice; s.reason = r.reason; s.result = r.result;
    s.synthetic = r.synthetic;
    s.pre_cap_radius_m = r.pre_cap_radius_m;
    s.cls = classify(r.mode, r.utc);
    uint8_t out[48];
    memcpy(out, r.outgoing, 48);
    // GPS lag shift (validation/GPS_LAG_SHIFT_2026-12-11.md): a stock
    // position whose coordinates the hook moved is judged with the stock
    // coordinates (the change classes below are about the other fields); the
    // move has its own rule: only with the switch on, only bytes 8..15, and
    // choice 9 exactly when nothing else changed.
    const bool moved = r.shift_ran && r.shift_source >= int32_t(A::SHIFT_TABLE) &&
                       r.shift_source <= int32_t(A::SHIFT_HELD) && r.choice != int32_t(A::BETA_REPLACEMENT);
    const bool coordinates = memcmp(out + 8, r.original + 8, 8) != 0;
    if (moved) memcpy(out + 8, r.original + 8, 8);
    s.replaced = memcmp(out, r.original, 48) != 0;
    if (s.replaced && opt.corrupt == "payload") out[0] ^= 1;       // checker self-test only
    if (s.replaced && opt.corrupt == "accuracy") put32(out + 20, 41000);
    if (s.replaced && opt.corrupt == "mode") { s.mode = 1; s.cls = CLASS_FIX; }
    bool speed_only = s.replaced;
    for (unsigned i = 0; i < 48; ++i)
        if (out[i] != r.original[i] && (i < 32 || i > 39)) speed_only = false;
    bool bearing_only = s.replaced;
    for (unsigned i = 0; i < 48; ++i)
        if (out[i] != r.original[i] && i != 40 && (i < 44 || i > 47)) bearing_only = false;
    const bool combined = r.g3_bearing && s.cls == CLASS_NO_FIX && r.choice == A::BETA_SPEED_OVERLAY;
    s.change = combined ? CHANGE_SPEED_BEARING : !s.replaced ? CHANGE_NONE :
               speed_only ? CHANGE_SPEED : bearing_only ? CHANGE_BEARING : CHANGE_REPLACED;
    // Each change must report its own choice (BETA replacement / overlay).
    // A speed-only change is the overlay of its class: NO_FIX choice 4, FIX
    // choice 7 (stale stock speed), LOST choice 8 (the first mode-0 send of a
    // loss; validation/STALE_SPEED_2026-11-25.md).
    const int32_t speed_choice = s.cls == CLASS_NO_FIX ? int32_t(A::BETA_SPEED_OVERLAY) :
                                 s.cls == CLASS_FIX ? int32_t(A::BETA_STALE_SPEED) :
                                 s.cls == CLASS_LOST ? int32_t(A::BETA_LOSS_SPEED) : -1;
    const bool other_choice = r.choice == int32_t(A::BETA_SPEED_OVERLAY) || r.choice == int32_t(A::BETA_STALE_SPEED) ||
                              r.choice == int32_t(A::BETA_LOSS_SPEED) || r.choice == int32_t(A::BETA_BEARING_OVERLAY);
    const bool shift_ok = (!moved || opt.position_shift) && (r.choice != int32_t(A::BETA_POSITION_SHIFT) || !s.replaced) &&
                          ((r.choice == int32_t(A::BETA_POSITION_SHIFT)) == (moved && coordinates && !other_choice));
    s.contract_ok = r.one_call && shift_ok && (!r.g3_bearing || combined) &&
                    (s.change != CHANGE_REPLACED || r.choice == int32_t(A::BETA_REPLACEMENT)) &&
                    (s.change != CHANGE_SPEED || r.choice == speed_choice) &&
                    (s.change != CHANGE_BEARING || r.choice == int32_t(A::BETA_BEARING_OVERLAY)) &&
                    // A bearing overlay may equal the stock bearing byte for byte,
                    // and the first mode-0 speed the frozen stock speed (the
                    // wheels did what the receiver last reported).
                    (s.change != CHANGE_NONE || r.choice == int32_t(A::ORIGINAL) ||
                     r.choice == int32_t(A::BETA_POSITION_SHIFT) ||
                     r.choice == int32_t(A::BETA_BEARING_OVERLAY) ||
                     (r.choice == int32_t(A::BETA_LOSS_SPEED) && s.cls == CLASS_LOST));
    s.payload_ok = !combined || out[40] == 1;
    for (unsigned i = 0; i < 48; ++i) {
        if (out[i] == r.original[i]) continue;
        const bool speed = i == 32 || (i >= 36 && i <= 39);
        const bool bearing = i == 40 || (i >= 44 && i <= 47);
        const bool allowed = s.cls == CLASS_LOST ? allowed_byte(i) :
                             s.cls == CLASS_NO_FIX ? (speed || (combined && bearing)) :
                             s.cls == CLASS_FIX && r.choice == int32_t(A::BETA_BEARING_OVERLAY) ? bearing :
                             s.cls == CLASS_FIX && r.choice == int32_t(A::BETA_STALE_SPEED) ? speed : false;
        if (!allowed) s.payload_ok = 0;
    }
    s.speed_ok = 1;
    if (changes_speed(s.change)) {
        s.accuracy_ok = 1;
        s.accuracy_m = s.error_m = NAN;
        s.bearing_deg = combined ? int32_t(get32(out + 44)) / 1e6 : NAN;
        s.speed_mps = int32_t(get32(out + 36)) / 1000.0;
    } else if (!s.replaced || s.change == CHANGE_BEARING) {
        s.accuracy_ok = 1;
        s.accuracy_m = s.error_m = s.speed_mps = s.bearing_deg = NAN;
        if (s.change == CHANGE_BEARING) s.bearing_deg = int32_t(get32(out + 44)) / 1e6;
    } else {
        const uint32_t acc = get32(out + 20);
        s.accuracy_m = acc / 1000.0;
        s.accuracy_ok = out[16] == 1 && acc >= 1 && acc <= 40000;
        s.lat = int32_t(get32(out + 8)) / 1e7; s.lon = int32_t(get32(out + 12)) / 1e7;
        s.speed_mps = int32_t(get32(out + 36)) / 1000.0;
        s.bearing_deg = out[40] ? int32_t(get32(out + 44)) / 1e6 : NAN;
    }
    // After the pseudo return only recorded callbacks run. A recorded mode-0
    // run that starts inside the grace period is a real outage of its own;
    // any replacement of a GPS (mode != 0) callback after the return is not.
    s.after_return = s.replaced && window >= 0 && end_ns != NONE && r.t >= end_ns && s.cls != CLASS_LOST;
    (void)t0;
    double lat, lon, kmh, course;
    bool has_course = false;
    s.error_m = s.bearing_error_deg = s.course_deg = s.gps_kmh = s.wheel_mps = NAN;
    if (truth_at(r.t, &lat, &lon, &kmh, &course, &has_course)) {
        s.gps_kmh = kmh;
        if (s.change == CHANGE_REPLACED) {
            s.has_truth = 1;
            s.error_m = dist_m(lat, lon, s.lat, s.lon);
            if (has_course && std::isfinite(s.bearing_deg)) {
                s.has_course = 1; s.course_deg = course;
                s.bearing_error_deg = wrap180(s.bearing_deg - course);
            }
        }
    }
    double w;
    if (wheel_at(r.t, &w)) { s.has_wheel = 1; s.wheel_mps = w; }
    if (changes_speed(s.change))
        s.speed_ok = out[32] == 1 && s.has_wheel &&
                     std::fabs(s.speed_mps - s.wheel_mps) <= std::max(0.5, 0.05 * s.wheel_mps);
    return s;
}

struct Transition { uint64_t t; std::string from, to, reason; };
std::vector<Transition> transitions_since(size_t first) {
    std::vector<Transition> out;
    for (size_t i = first; i < journal.lines.size(); ++i) {
        const std::string& l = journal.lines[i];
        if (kind_of(l) != "beta_state") continue;
        Transition t;
        u64_field(l, "mono_ns", &t.t);
        str_field(l, "from", &t.from); str_field(l, "to", &t.to); str_field(l, "reason", &t.reason);
        out.push_back(t);
    }
    return out;
}
std::string last_summary_field(size_t first, const char* key) {
    for (size_t i = journal.lines.size(); i-- > first;) {
        std::string v;
        if (kind_of(journal.lines[i]) == "beta_summary" && str_field(journal.lines[i], key, &v)) return v;
    }
    return "none";
}
// Engaged spans and the reasons that ended them, from beta_state rows.
void engaged(const std::vector<Transition>& tr, uint64_t end, double* longest,
             std::map<std::string, int>* reasons) {
    uint64_t since = NONE;
    *longest = 0;
    for (size_t i = 0; i < tr.size(); ++i) {
        if (tr[i].to == "ENGAGED" && tr[i].from != "ENGAGED") since = tr[i].t;
        else if (tr[i].from == "ENGAGED" && since != NONE) {
            *longest = std::max(*longest, (tr[i].t - since) / 1e9);
            ++(*reasons)[tr[i].to + ":" + tr[i].reason];
            since = NONE;
        }
    }
    if (since != NONE && end > since) {
        *longest = std::max(*longest, (end - since) / 1e9);
        ++(*reasons)["ENGAGED:end_of_replay"];
    }
}

// --------------------------------------------------------- main loop ----
struct Outage { bool active; int id; uint64_t t0, end, stop, next_synth; Fix frozen; uint8_t original[48]; };
Outage outage;
struct Window { int id; uint64_t t0, d; };
std::vector<Window> windows;
std::vector<SendEval> results;
std::vector<WindowEval> window_results;
unsigned skipped_no_gps;

bool write_all(int fd, const void* p, size_t n) {
    const char* c = static_cast<const char*>(p);
    while (n) {
        const ssize_t w = write(fd, c, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        c += w; n -= size_t(w);
    }
    return true;
}

// never: why a window had no replacement, as "<last skip>/<bridge>" at the
// outage end and the BETA anchor gate result at T0.
void child_report(int fd, const Window& w, size_t send_first, size_t line_first, const std::string& never) {
    WindowEval we = WindowEval();
    we.id = w.id; we.t0_s = w.t0 / 1e9; we.d_s = w.d / 1e9; we.first_replaced_s = NAN;
    we.entry_kmh=outage.frozen.kmh; // last GPS known BEFORE T0, never held-out truth
    std::vector<SendEval> ev;
    for (size_t i = send_first; i < sends.size(); ++i) {
        const SendEval s = evaluate(sends[i], w.id, w.t0, w.t0 + w.d, w.t0);
        ev.push_back(s);
        if (sends[i].t >= w.t0 + w.d) continue; // grace period: checks only
        ++we.sends;
        if (s.mode == 0) ++we.mode0_sends;
        if (s.replaced) {
            ++we.replaced;
            if (!std::isfinite(we.first_replaced_s)) we.first_replaced_s = s.elapsed_s;
            if (s.has_truth) { ++we.with_truth; if (s.error_m <= s.accuracy_m) ++we.covered; }
        }
    }
    std::map<std::string, int> reasons;
    engaged(transitions_since(line_first), g_now, &we.longest_engaged_s, &reasons);
    std::string text;
    for (std::map<std::string, int>::iterator i = reasons.begin(); i != reasons.end(); ++i)
        text += i->first + "=" + std::to_string(i->second) + ";";
    snprintf(we.withdrawals, sizeof we.withdrawals, "%s", text.c_str());
    snprintf(we.never, sizeof we.never, "%s", never.c_str());
    const uint32_t n = uint32_t(ev.size());
    if (!write_all(fd, &we, sizeof we) || !write_all(fd, &n, sizeof n) ||
        (n && !write_all(fd, ev.data(), n * sizeof(SendEval))))
        _exit(3);
}

// Last recorded callback strictly before t (the OEM state the outage freezes).
bool last_fix_before(uint64_t t, Fix* out) {
    const Fix* best = 0;
    for (size_t i = 0; i < in.calls.size() && in.calls[i].t < t; ++i) best = &in.calls[i];
    if (!best || !valid_truth(*best) || t - best->t > opt.truth_gap_ns) return false;
    *out = *best;
    return true;
}

// Replays [now, until). In the parent, forks a child at each window start.
struct Cursor { size_t call; uint64_t tick; };
void replay(Cursor& c, uint64_t until, bool parent, size_t window_index) {
    size_t& call_index = c.call;
    uint64_t& next_tick = c.tick;
    for (;;) {
        // Recorded callbacks inside an active outage are suppressed.
        while (outage.active && call_index < in.calls.size() && in.calls[call_index].t >= outage.t0 &&
               in.calls[call_index].t < outage.end)
            ++call_index;
        const uint64_t t_call = call_index < in.calls.size() ? in.calls[call_index].t : NONE;
        const uint64_t t_synth = outage.active && outage.next_synth < outage.end ? outage.next_synth : NONE;
        const uint64_t t_window = parent && window_index < windows.size() ? windows[window_index].t0 : NONE;
        uint64_t t = std::min(std::min(t_call, t_synth), std::min(next_tick, t_window));
        if (t == NONE || t >= until) { g_now = std::min(until, std::max(g_now, next_tick)); return; }
        if (t == t_window) {
            const Window& w = windows[window_index++];
            Fix frozen;
            if (!last_fix_before(w.t0, &frozen)) { ++skipped_no_gps; continue; }
            fflush(stdout); fflush(stderr);
            int fds[2];
            if (pipe(fds)) { perror("pipe"); exit(2); }
            const pid_t pid = fork();
            if (pid < 0) { perror("fork"); exit(2); }
            if (!pid) {
                close(fds[0]);
                count_latch = false;
                outage = Outage();
                outage.active = true; outage.id = w.id; outage.t0 = w.t0; outage.end = w.t0 + w.d;
                outage.next_synth = w.t0; outage.frozen = frozen;
                outage.frozen.mode = 0; outage.frozen.horizontal = outage.frozen.vertical = 99.0;
                outage.frozen.has_send = true;
                // Frozen OEM LOCATION: last original with the accuracy cleared.
                const Fix* last = 0;
                for (size_t i = 0; i < in.calls.size() && in.calls[i].t < w.t0; ++i)
                    if (in.calls[i].has_send) last = &in.calls[i];
                if (last && last->has_original) memcpy(outage.original, last->original, 48);
                else synth_original(frozen, last ? last->t : w.t0, outage.original);
                outage.original[16] = 0; put32(outage.original + 20, 0);
                const size_t send_first = sends.size(), line_first = journal.lines.size();
                const std::string gate = N::beta_anchor_gate_name(nav.beta_gate());
                Cursor child = c;
                replay(child, w.t0 + w.d, false, 0);
                const std::string never = last_summary_field(line_first, "last_skip") + "/" +
                    last_summary_field(line_first, "bridge") + "/gate_at_t0:" + gate;
                replay(child, w.t0 + w.d + opt.grace_ns, false, 0);
                if (!opt.journal.empty()) {
                    // Per-window BetaController rows: FILE.<window id>.
                    FILE* f = fopen((opt.journal + "." + std::to_string(w.id)).c_str(), "w");
                    if (!f) _exit(6);
                    for (size_t i = line_first; i < journal.lines.size(); ++i)
                        fprintf(f, "%s\n", journal.lines[i].c_str());
                    if (fclose(f)) _exit(6);
                }
                child_report(fds[1], w, send_first, line_first, never);
                close(fds[1]);
                _exit(0);
            }
            close(fds[1]);
            std::vector<char> buffer;
            char chunk[65536];
            for (;;) {
                const ssize_t n = read(fds[0], chunk, sizeof chunk);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                buffer.insert(buffer.end(), chunk, chunk + n);
            }
            close(fds[0]);
            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            WindowEval we = WindowEval();
            we.id = w.id; we.t0_s = w.t0 / 1e9; we.d_s = w.d / 1e9;
            we.exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            uint32_t n = 0;
            if (!we.exit_status && buffer.size() >= sizeof we + sizeof n) {
                memcpy(&we, buffer.data(), sizeof we);
                memcpy(&n, buffer.data() + sizeof we, sizeof n);
                if (buffer.size() == sizeof we + sizeof n + n * sizeof(SendEval)) {
                    const size_t old = results.size();
                    results.resize(old + n);
                    if (n) memcpy(&results[old], buffer.data() + sizeof we + sizeof n, n * sizeof(SendEval));
                } else we.exit_status = 4;
            } else if (!we.exit_status) we.exit_status = 5;
            window_results.push_back(we);
            continue;
        }
        if (t == next_tick) { worker_turn(t); next_tick += TICK_NS; continue; }
        if (t == t_synth) {
            Fix f = outage.frozen;
            uint8_t original[48];
            memcpy(original, outage.original, 48);
            // The OEM time stamp keeps advancing; position stays frozen.
            const uint64_t ms = (t - outage.t0) / 1000000ULL;
            uint64_t stamp = 0;
            for (unsigned i = 0; i < 8; ++i) stamp |= uint64_t(original[i]) << (8 * i);
            put64(original, stamp + ms);
            oem_call(f, true, t, original);
            outage.next_synth += opt.cadence_ns;
            continue;
        }
        oem_call(in.calls[call_index], false, t, 0);
        ++call_index;
    }
}

// ---------------------------------------------------------------- report ----
struct Stat { size_t n; double min, median, p90, max; };
Stat stat(std::vector<double> v) {
    Stat s = {v.size(), NAN, NAN, NAN, NAN};
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    s.min = v.front();
    s.median = v.size() % 2 ? v[v.size() / 2] : 0.5 * (v[v.size() / 2 - 1] + v[v.size() / 2]);
    s.p90 = v[size_t(std::ceil(0.9 * v.size())) - 1];
    s.max = v.back();
    return s;
}
std::string num(double v) {
    if (!std::isfinite(v)) return "null";
    char b[48];
    snprintf(b, sizeof b, "%.3f", v);
    return b;
}
std::string stat_json(const Stat& s) {
    return "{\"n\":" + std::to_string(s.n) + ",\"median\":" + num(s.median) + ",\"p90\":" + num(s.p90) +
           ",\"max\":" + num(s.max) + "}";
}
std::string json_escape(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '"' || s[i] == '\\') o += '\\';
        if (static_cast<unsigned char>(s[i]) >= 0x20) o += s[i];
    }
    return o;
}
const char* reason_name(int r) {
    static const char* const names[] = {"PASS", "NO_CONTEXT", "NESTED_CALL", "EXTRA_LOCATION",
        "BAD_LENGTH", "DISABLED", "LOCK_BUSY", "NOT_UNKNOWN", "NOT_READY", "EPOCH_MISMATCH",
        "EXPIRED", "BAD_ENCODING", "BAD_PROVENANCE", "CONTEXT_UNAVAILABLE", "HELD"};
    return r >= 0 && unsigned(r) < sizeof names / sizeof names[0] ? names[r] : "UNKNOWN";
}

std::vector<double> parse_list(const char* s) {
    std::vector<double> v;
    const char* p = s;
    while (*p) {
        char* end = 0;
        const double x = strtod(p, &end);
        if (end == p) { fprintf(stderr, "bad number list: %s\n", s); exit(2); }
        v.push_back(x);
        p = end;
        if (*p == ',') ++p;
    }
    return v;
}
void usage() {
    fprintf(stderr,
        "usage: replay_beta --trip DIR [--t0 S,S..] [--sweep FROM:TO:STEP] [--durations S,S..]\n"
        "                   [--real-only] [--cadence-ms N] [--grace-s S] [--truth-lag-ms N]\n"
        "                   [--engagement continuous|legacy|latest-course]\n"
        "                   [--truth-gap-ms N] [--course-min-kmh K] [--coverage-min F]\n"
        "                   [--boot-id ID] [--poll-hdop H] [--position-source auto|adapter|poll] [--report FILE.json] [--csv FILE.csv] [--check]\n"
        "                   [--strict-journal] [--pre-cap-budget]\n"
        "                   [--journal FILE] [--self-test-corrupt payload|accuracy|mode]\n"
        "                   [--g3 off|on|slow] [--g3-store DIR] [--g3-out FILE]\n"
        "                   [--g3-send off|on] [--g3-send-out FILE] [--g3-rt S] [--g3-garage off|on]\n"
        "                   [--g3-stop-at NS] [--g3-stop-busy MS]\n"
        "                   [--writer-lag-ms N]\n"
        "                   [--stopped-accuracy-m A] [--stopped-honest-max-m H] [--crawl-speed-mps V]\n"
        "                   [--assume-forward on|off] [--seed-report] [--reverse-fence feed|runtime]\n"
        "                   [--motion-fence feed|runtime]\n"
        "                   [--acc-cap on|off]\n"
        "                   [--yaw-rail on|off] [--heading-trace FROM:TO:FILE] [--record-out FILE]\n"
        "                   [--payload-out FILE] [--low-gyro on|off]\n"
        "                   [--stale-speed on|off] [--speed-out FILE] [--summary-names old|new]\n"
        "                   [--position-shift on|off] [--shift-out FILE]\n"
        "                   [--wheel-scale on|off] [--wheel-scale-store DIR] [--wheel-factor K]\n"
        "                   [--t30-pre on|off] [--wheel-evidence on|off] [--nofix-bearing on|off]\n"
        "                   [--park-heading on|off] [--garage-exit-budget on|off] [--garage-exit-hold on|off]\n"
        "                   [--garage-reference on|off] [--journal-gz on|off] [--map tunnels-v1.bin]\n"
        "Times are journal monotonic seconds. Without --t0/--sweep only recorded\n"
        "(real) outages are replayed.\n");
    exit(2);
}
uint64_t ns(double s) { return uint64_t(llround(s * 1e9)); }

// ------------------------------------------ later GPS reference per outage ----
// real_outage_back (wheel-scale SPEC A3): per recorded outage, the along-track
// error of the last DR send against R_back, the median of the quality fixes
// 5-20 s after the first fix after the return, each carried back along the
// post-return GPS track by the wheel distance times kv(v); beside it the
// error against the first fixes (R4) and the screen return jump (R5). A
// line-for-line port of the study scorer (private/research/
// wheel-scale-20261211/impl/study-ws: ex2.py kv, med, Frame, sub/unit/comp,
// walk, Dist, track, outages, runs, decompose; scoreP.py Truth.at, vec;
// motion.py references). Report only: it reads the sends and the recording.
namespace outage_back {
// The scorer's own reference scale (ex2.py K0 and the speed-band deviations
// DEV): fixed numbers of the study, not the product's learned wheel scale k.
const double K0 = 1.005;
const double DEV[][2] = {{40, -0.094}, {50, -0.044}, {60, -0.063}, {70, 0.025}, {80, 0.012},
                         {90, 0.072}, {100, 0.172}, {110, 0.152}, {130, 0.207}, {1e9, 0.239}};
const double PI = 3.141592653589793238462643383279502884, RAD = PI / 180, DEG = 180 / PI;
double kv(double v) {
    const double kmh = v * 3.6 * K0;
    for (unsigned i = 0; i < sizeof DEV / sizeof DEV[0]; ++i)
        if (kmh < DEV[i][0]) return K0 + DEV[i][1] / 100.0;
    return K0;
}
// Python's a % b (the sign of b).
double pmod(double a, double b) {
    const double r = std::fmod(a, b);
    return r != 0 && (r < 0) != (b < 0) ? r + b : r;
}
double wrap(double h) { return pmod(h + 180, 360) - 180; }
// The median of the numbers (NAN: none); an even count averages the two middle ones.
double med(std::vector<double> xs) {
    xs.erase(std::remove_if(xs.begin(), xs.end(), [](double x) { return std::isnan(x); }), xs.end());
    if (xs.empty()) return NAN;
    std::sort(xs.begin(), xs.end());
    const size_t n = xs.size();
    return n % 2 ? xs[n / 2] : 0.5 * (xs[n / 2 - 1] + xs[n / 2]);
}
struct V { double x, y; };
// Local east/north metres with WGS84 radii at the origin.
struct Frame {
    double ky, kx, lat0, lon0;
    Frame(double lat, double lon) : lat0(lat), lon0(lon) {
        const double A_WGS = 6378137.0, E2 = 6.69437999014e-3;
        const double s = std::sin(lat * RAD), w = 1 - E2 * s * s;
        ky = RAD * A_WGS * (1 - E2) / std::pow(w, 1.5);
        kx = RAD * A_WGS / std::sqrt(w) * std::cos(lat * RAD);
    }
    V xy(double lat, double lon) const { return {(pmod(lon - lon0 + 180, 360) - 180) * kx, (lat - lat0) * ky}; }
};
V sub(V a, V b) { return {a.x - b.x, a.y - b.y}; }
bool unit(V v, V* u) {
    const double L = std::hypot(v.x, v.y);
    if (L <= 1e-9) return false;
    *u = {v.x / L, v.y / L};
    return true;
}
// (along, cross) of v in the frame of unit travel direction u (cross positive to the right).
V comp(V v, V u) { return {v.x * u.x + v.y * u.y, v.x * u.y - v.y * u.x}; }
// The point at path distance D from pts[j] along the polyline (towards index 0
// when back), straight along unit ext beyond the end; *fwd: the travel
// direction there.
V walk(const std::vector<V>& pts, long j, double D, V ext, bool back, V* fwd) {
    double x = pts[j].x, y = pts[j].y, rem = D;
    const long step = back ? -1 : 1;
    long k = j;
    bool has_last = false;
    V last = {0, 0}, p, d;
    for (;;) {
        const long k2 = k + step;
        if (k2 < 0 || k2 >= long(pts.size())) {
            p = {x + ext.x * rem, y + ext.y * rem};
            d = ext;
            break;
        }
        const double dx = pts[k2].x - x, dy = pts[k2].y - y, L = std::hypot(dx, dy);
        if (L >= rem) {
            const double f = L > 1e-9 ? rem / L : 0.0;
            p = {x + dx * f, y + dy * f};
            d = L > 1e-9 ? V{dx / L, dy / L} : has_last ? last : ext;
            break;
        }
        rem -= L;
        x = pts[k2].x; y = pts[k2].y;
        k = k2;
        if (L > 1e-9) { last = {dx / L, dy / L}; has_last = true; }
    }
    *fwd = back ? V{-d.x, -d.y} : d;
    return p;
}
// Unscaled and kv-weighted wheel distance with hold-forward (ex2.py Dist), and
// the seconds without counted wheel distance (drf.py Sig.wint "bad"): a step
// counts when it is at most 0.5 s, in the same epoch and from an ok sample.
struct Dist {
    std::vector<double> wt, v, c0, ck, bad;
    std::vector<char> ok;
    explicit Dist(const std::vector<WheelRaw>& w) {
        std::vector<uint64_t> ep;
        for (size_t i = 0; i < w.size(); ++i) {
            // One sample per receipt time, the later one (the study keys them by time).
            if (!wt.empty() && w[i].t == w[i - 1].t) { v.back() = w[i].v4; ok.back() = w[i].ok; ep.back() = w[i].epoch; continue; }
            wt.push_back(w[i].t * 1e-9); v.push_back(w[i].v4); ok.push_back(w[i].ok); ep.push_back(w[i].epoch);
        }
        double a = 0, b = 0, z = 0;
        for (size_t i = 0; i < wt.size(); ++i) {
            if (i) {
                const double dt = wt[i] - wt[i - 1];
                if (dt <= 0.5 && ep[i] == ep[i - 1] && ok[i - 1]) {
                    a += v[i - 1] * dt;
                    b += v[i - 1] * dt * kv(v[i - 1]);
                } else z += dt;
            }
            c0.push_back(a); ck.push_back(b); bad.push_back(z);
        }
    }
    long index(double t) const { return long(std::upper_bound(wt.begin(), wt.end(), t) - wt.begin()) - 1; }
    double at(double t, bool k) const {
        const long i = index(t);
        if (i < 0 || t > wt.back() + 0.5) return NAN;
        const double part = ok[i] ? std::min(t - wt[i], 0.5) : 0.0;
        return k ? ck[i] + v[i] * part * kv(v[i]) : c0[i] + v[i] * part;
    }
    double bad_at(double t) const {
        const long i = index(t);
        return i < 0 || t > wt.back() + 0.5 ? NAN : bad[i];
    }
    double speed(double t) const {
        const long i = index(t);
        return i >= 0 && ok[i] && t - wt[i] <= 0.5 ? v[i] : NAN;
    }
    double d(double t1, double t2, bool k) const { return at(t2, k) - at(t1, k); }
    // The wheel distance from t1 to t2 is not fully counted: a step left out
    // between them (over 0.5 s, an epoch change, from a sample out of range;
    // the R5 test), t2 past its sample's hold or on a sample out of range,
    // or no record at either end.
    bool lost(double t1, double t2) const {
        const double a = bad_at(t1), b = bad_at(t2);
        return std::isnan(a) || std::isnan(b) || b - a > 1e-9 || std::isnan(speed(t2));
    }
};
// A valid fix of the GPS track: fix time T, record time t, km/h v, heading h.
struct Row { double T, t, lat, lon, h, v; bool qa; };
// The valid fixes with their quality flag (motion.py references) and fix times
// (ex2.py track): the LDS latitude write time - 0.60 s when the POSITION came
// 0..2 s after it (adapter.h gps_fix_age_ns), else the record time - 1.25 s;
// a fix time that does not increase is dropped. Adapter POSITION rows only.
std::vector<Row> track(const Input& in, const Dist& wd) {
    struct Item { double t, h, v, hd, lat, lon; uint64_t wr; bool valid, qa; };
    std::vector<Item> items;
    // ex2 main skips a boot without POSITION rows; here its outages still count in n_all and r5_n.
    if (in.position_source != "adapter_position") return std::vector<Row>();
    bool seen = false;
    uint64_t last_utc = 0;
    for (size_t i = 0; i < in.calls.size(); ++i) {
        const Fix& f = in.calls[i];
        // A row without a recorded class (-1) holds no valid fix, as in the study.
        const bool fix_class = f.position_class == A::POSITION_FIX;
        const uint64_t u = f.utc;
        if (fix_class && u && seen && u == last_utc) continue;
        const bool is_new = u && (!seen || u > last_utc);
        if (u) { seen = true; last_utc = u; }
        const bool good = is_new && fix_class && (f.mode == 1 || f.mode == 2) && f.heading >= 0 && f.heading < 360 &&
                          std::isfinite(f.kmh) && f.horizontal > 0 && f.horizontal <= 3 && f.course_flags_ok;
        const Item it = {f.t * 1e-9, f.heading, f.kmh, f.horizontal, f.lat, f.lon,
                         f.association.fields[mx5::sensors::lds_lineage::LATITUDE].observed_ns, good, false};
        items.push_back(it);
    }
    struct Placed { bool operator()(const Item& x) const { return x.valid && std::isfinite(x.lat) && std::isfinite(x.lon); } } placed;
    for (size_t i = 1; i + 1 < items.size(); ++i) {
        const Item &a = items[i - 1], &c = items[i + 1];
        Item& b = items[i];
        if (!placed(a) || !placed(b) || !placed(c)) continue;
        if (!(0.25 < b.t - a.t && b.t - a.t <= 2.5 && 0.25 < c.t - b.t && c.t - b.t <= 2.5)) continue;
        const double east = wrap(c.lon - a.lon) * std::cos(b.lat * RAD), north = c.lat - a.lat;
        const double meters = 111195 * std::hypot(north, east);
        const double target = (c.t - a.t) * (a.v + 2 * b.v + c.v) / 4 / 3.6;
        if (target < 5 || std::fabs(meters / target - 1) > 0.3) continue;
        const double chord = std::atan2(east, north) * DEG;
        const double w = wd.speed(b.t - 1.2) * 3.6;
        b.qa = !std::isnan(w) && std::fabs(b.v - w) <= std::max(3.0, 0.10 * w) && std::fabs(wrap(chord - b.h)) <= 12;
    }
    std::vector<Row> rows;
    for (size_t i = 0; i < items.size(); ++i) {
        const Item& f = items[i];
        if (!std::isfinite(f.lat) || !f.valid) continue;
        const double T = f.wr && 0 <= f.t - f.wr * 1e-9 && f.t - f.wr * 1e-9 <= 2.0 ? f.wr * 1e-9 - 0.60 : f.t - 1.25;
        if (!rows.empty() && T <= rows.back().T) continue;
        const Row r = {T, f.t, f.lat, f.lon, f.h, f.v, f.qa};
        rows.push_back(r);
    }
    return rows;
}
// scoreP.py Truth.at over the track: (lat, lon, course) by linear
// interpolation, at most extra s of extrapolation beyond a pair.
bool reference_at(const std::vector<Row>& r, double t, double extra, double* lat, double* lon, double* h) {
    long i = long(std::upper_bound(r.begin(), r.end(), t, [](double x, const Row& a) { return x < a.T; }) - r.begin()) - 1;
    if (i < 0) {
        if (!extra || r.size() < 2 || r[0].T - t > extra) return false;
        i = 0;
    }
    const long n = long(r.size());
    if (i + 1 >= n) return false;
    if (r[i + 1].T - r[i].T > 1.5) {
        if (!extra) return false;
        // The first pair after an outage, for a short backward extrapolation.
        if (i + 2 < n && r[i + 2].T - r[i + 1].T <= 1.5 && r[i + 1].T - t <= extra) ++i;
        else return false;
    }
    const double f = (t - r[i].T) / (r[i + 1].T - r[i].T);
    const double dlon = pmod(r[i + 1].lon - r[i].lon + 180, 360) - 180;
    *lat = r[i].lat + f * (r[i + 1].lat - r[i].lat);
    *lon = r[i].lon + f * dlon;
    *h = r[f < 0.5 ? i : i + 1].h;
    return true;
}
// (along, cross) metres of point 1 from point 0 in the frame of course (deg).
V vec(double lat0, double lon0, double lat1, double lon1, double course) {
    const double no = (lat1 - lat0) * 111195.0;
    const double ea = (pmod(lon1 - lon0 + 180, 360) - 180) * 111195.0 * std::cos((lat0 + lat1) / 2 * RAD);
    const double c = course * RAD;
    return {no * std::cos(c) + ea * std::sin(c), -no * std::sin(c) + ea * std::cos(c)};
}
struct Send { double t; int mode, choice; double lat, lon, brg; };
struct Entry {
    double loss, dur, dloss, e_al, e_cr, spread, r5, r4, b;
    int nrep, src_n, src_gap;  // src_gap: source fixes dropped by Dist::lost (-1: not reached)
    bool long_, gap_unscored;  // gap_unscored: fewer than 3 left after that drop
};
Entry decompose(const std::vector<Send>& s, size_t i, size_t j, int nrep, const std::vector<Row>& rows, const Dist& wd) {
    size_t k3 = i;
    while (s[k3].choice != 3) ++k3;
    const double t_loss = s[i].t, t_last = s[j].t, t_ret = s[j + 1].t;
    Entry e = {t_loss, t_last - t_loss, wd.d(t_loss, t_last, false), NAN, NAN, NAN, NAN, NAN, NAN, nrep, -1, -1, false,
               false};
    e.long_ = (!std::isnan(e.dloss) && e.dloss >= 500) || e.dur >= 40;
    const Frame fr(s[k3].lat, s[k3].lon);
    const bool has_dr = s[j].choice == 3;
    const V dr_last = fr.xy(s[j].lat, s[j].lon);
    // runs(): the contiguous (gaps <= 2.5 s) fixes recorded after t_last, within 35 s.
    std::vector<Row> post;
    const size_t ib = size_t(std::upper_bound(rows.begin(), rows.end(), t_last,
                                              [](double x, const Row& a) { return x < a.t; }) - rows.begin());
    for (size_t k = ib; k < rows.size() && (post.empty() || rows[k].T - post.back().T <= 2.5) &&
                        rows[k].T - rows[ib].T <= 35; ++k)
        post.push_back(rows[k]);
    // R4: the first fixes (the scorer's reference, <= 1.5 s extrapolation).
    double plat = 0, plon = 0, ph = 0;
    const bool p = reference_at(rows, t_last, 1.5, &plat, &plon, &ph);
    if (p && has_dr) e.r4 = vec(plat, plon, s[j].lat, s[j].lon, ph).x;
    // R5: the screen jump to the first send after the return minus the
    // unscaled wheel distance, with every wheel step between counted.
    const double wa = wd.bad_at(t_last), wb = wd.bad_at(t_ret);
    if (!std::isnan(wa) && !std::isnan(wb) && wb - wa <= 1e-9 && has_dr) {
        const double course = !std::isnan(s[j].brg) ? s[j].brg : s[j + 1].brg;
        if (!std::isnan(course))
            e.r5 = vec(s[j].lat, s[j].lon, s[j + 1].lat, s[j + 1].lon, course).x - wd.d(t_last, t_ret, false);
    }
    if (post.empty() || !has_dr) return e;
    // R_back at t_last.
    std::vector<V> P;
    for (size_t k = 0; k < post.size(); ++k) P.push_back(fr.xy(post[k].lat, post[k].lon));
    const double T1 = post[0].T;
    size_t m3 = 0;
    while (m3 < post.size() && post[m3].T < T1 + 3) ++m3;
    V ext = {0, 0};
    const bool has_ext = m3 && m3 < post.size() && unit(sub(P[0], P[m3]), &ext);  // backward beyond the first fix
    std::vector<size_t> src;
    for (size_t k = 0; k < post.size(); ++k)
        if (post[k].qa && T1 + 5 <= post[k].T && post[k].T <= T1 + 20) src.push_back(k);
    e.src_n = int(src.size());
    // Review round 1 (Task 13): a source fix whose wheel distance from t_last
    // is not fully counted (Dist::lost) would walk back too short or too far;
    // it is dropped. With fewer than 3 left the outage is not scored.
    size_t kept = 0;
    for (size_t n = 0; n < src.size(); ++n)
        if (!wd.lost(t_last, post[src[n]].T)) src[kept++] = src[n];
    e.src_gap = int(src.size() - kept);
    e.gap_unscored = has_ext && src.size() >= 3 && kept < 3;
    src.resize(kept);
    if (!has_ext || src.size() < 3) return e;
    std::vector<double> alb, crb, qx, qy;
    std::vector<V> us;
    for (size_t n = 0; n < src.size(); ++n) {
        const double D = wd.d(t_last, post[src[n]].T, true);
        if (std::isnan(D)) continue;
        V u;
        const V q = walk(P, long(src[n]), D, ext, true, &u);
        const V c = comp(sub(dr_last, q), u);
        alb.push_back(c.x); crb.push_back(c.y); qx.push_back(q.x); qy.push_back(q.y); us.push_back(u);
    }
    if (alb.empty()) return e;
    e.e_al = med(alb);
    e.e_cr = med(crb);
    e.spread = *std::max_element(alb.begin(), alb.end()) - *std::min_element(alb.begin(), alb.end());
    const V qm = {med(qx), med(qy)}, um = us[us.size() / 2];
    // b_m: the geometric Bexit of ex2.py:429, R_first - R_back (+ = first fixes
    // ahead). Not the "B" of opus2/REPORT.md, which is an2.py:47's
    // e_back_al - r4_al; do not compare the two.
    if (p) e.b = comp(sub(fr.xy(plat, plon), qm), um).x;
    return e;
}
std::string text(size_t n) { return std::to_string(n); }
// The report keys "real_outage_back" and "real_outage_back_summary", each
// followed by a comma. Outages (ex2.py outages): a run of mode-0 sends with
// gaps < 2.5 s, at least 3 replaced (choice 3), between mode-1/2 sends at
// most 2.5 s away.
std::string report(const Input& in, const std::vector<SendRecord>& records) {
    std::vector<Send> s;
    for (size_t i = 0; i < records.size(); ++i) {
        const uint8_t* b = records[i].outgoing;
        const Send x = {records[i].t * 1e-9, records[i].mode, records[i].choice, int32_t(get32(b + 8)) / 1e7,
                        int32_t(get32(b + 12)) / 1e7, b[40] ? int32_t(get32(b + 44)) / 1e6 : NAN};
        s.push_back(x);
    }
    const Dist wd(in.wheel_raw);
    const std::vector<Row> rows = track(in, wd);
    std::vector<Entry> es;
    for (size_t i = 0; i < s.size();) {
        if (s[i].mode != 0) { ++i; continue; }
        size_t j = i;
        while (j + 1 < s.size() && s[j + 1].mode == 0 && s[j + 1].t - s[j].t < 2.5) ++j;
        int nrep = 0;
        for (size_t k = i; k <= j; ++k) nrep += s[k].choice == 3;
        if (nrep >= 3 && i > 0 && j + 1 < s.size() && (s[i - 1].mode == 1 || s[i - 1].mode == 2) &&
            (s[j + 1].mode == 1 || s[j + 1].mode == 2) && s[i].t - s[i - 1].t < 2.5 && s[j + 1].t - s[j].t < 2.5)
            es.push_back(decompose(s, i, j, nrep, rows, wd));
        i = j + 1;
    }
    std::string list;
    size_t n[2] = {0, 0}, rback[2] = {0, 0}, ahead[2] = {0, 0}, back5[2] = {0, 0}, r5_n = 0;
    size_t gap_src[2] = {0, 0}, gap_unscored[2] = {0, 0};
    std::vector<double> abs_al[2], abs_r4[2];
    for (size_t i = 0; i < es.size(); ++i) {
        const Entry& e = es[i];
        list += std::string(i ? "," : "") + "{\"loss_s\":" + num(e.loss) + ",\"dur_s\":" + num(e.dur) +
                ",\"nrep\":" + text(e.nrep) + ",\"long\":" + (e.long_ ? "1" : "0") + ",\"dloss_m\":" + num(e.dloss) +
                ",\"e_back_al_m\":" + num(e.e_al) + ",\"e_back_cr_m\":" + num(e.e_cr) +
                ",\"e_back_spread_m\":" + num(e.spread) + ",\"src_n\":" +
                (e.src_n >= 0 ? text(e.src_n) : std::string("null")) + ",\"r5_al_m\":" + num(e.r5) +
                ",\"r4_al_m\":" + num(e.r4) + ",\"b_m\":" + num(e.b) +
                ",\"src_gap_n\":" + (e.src_gap >= 0 ? text(e.src_gap) : std::string("null")) + "}";
        for (int g = 0; g < 2; ++g) {
            if (g && !e.long_) continue;
            ++n[g];
            if (!std::isnan(e.e_al)) { ++rback[g]; abs_al[g].push_back(std::fabs(e.e_al)); ahead[g] += e.e_al >= 5; }
            if (!std::isnan(e.r5)) back5[g] += e.r5 <= -5;
            if (!std::isnan(e.r4)) abs_r4[g].push_back(std::fabs(e.r4));
            if (e.src_gap > 0) gap_src[g] += size_t(e.src_gap);
            gap_unscored[g] += e.gap_unscored;
        }
        r5_n += !std::isnan(e.r5);
    }
    return "\"real_outage_back\":[" + list + "],\"real_outage_back_summary\":{\"n_all\":" + text(n[0]) +
           ",\"n_long\":" + text(n[1]) + ",\"rback_n_all\":" + text(rback[0]) + ",\"rback_n_long\":" +
           text(rback[1]) + ",\"rback_median_abs_al_m_all\":" + num(med(abs_al[0])) +
           ",\"rback_median_abs_al_m_long\":" + num(med(abs_al[1])) + ",\"ahead5_all\":" + text(ahead[0]) +
           ",\"ahead5_long\":" + text(ahead[1]) + ",\"r5_n\":" + text(r5_n) + ",\"r5_backward5_all\":" +
           text(back5[0]) + ",\"r5_backward5_long\":" + text(back5[1]) + ",\"first_fix_median_abs_al_m_all\":" +
           num(med(abs_r4[0])) + ",\"first_fix_median_abs_al_m_long\":" + num(med(abs_r4[1])) +
           ",\"src_gap_n_all\":" + text(gap_src[0]) + ",\"src_gap_n_long\":" + text(gap_src[1]) +
           ",\"rback_gap_unscored_all\":" + text(gap_unscored[0]) + ",\"rback_gap_unscored_long\":" +
           text(gap_unscored[1]) + "},";
}
} // namespace outage_back

} // namespace

int main(int argc, char** argv) {
    opt.cadence_ns = 1000000000ULL; opt.grace_ns = 10000000000ULL; opt.truth_lag_ns = 0;
    opt.truth_gap_ns = 3000000000ULL; opt.course_min_kmh = 15; opt.coverage_min = 0.95;
    opt.poll_hdop = 1.0; opt.position_source = "auto";
    opt.engagement = "continuous";
    opt.g3 = "off"; opt.g3_send = false; opt.g3_rt = 0; opt.g3_stop_at = 0; opt.g3_stop_busy_ns = 0; opt.g3_garage = false; opt.writer_lag_ns = 0;
    opt.assume_forward = true; opt.seed_report = false; opt.reverse_fence = false; opt.motion_fence = false;
    opt.acc_cap_off = false;
    opt.low_gyro = true;
    opt.stale_speed = true;
    opt.position_shift = true;
    opt.wheel_evidence = true;
    opt.nofix_bearing = true;
    opt.garage_exit_budget = true;
    opt.garage_exit_hold = true;
    opt.park_heading = true;
    opt.garage_reference = true;
    opt.old_names = false;
    opt.t30_pre = true;
    opt.wheel_scale = true;
    opt.yaw_rail = true; opt.trace_from = opt.trace_to = 0;
    opt.stopped_accuracy_m = opt.stopped_honest_max_m = opt.crawl_speed_mps = NAN;
    opt.durations = parse_list("10,20,30,45,60");
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool more = i + 1 < argc;
        if (a == "--trip" && more) opt.trip = argv[++i];
        else if (a == "--report" && more) opt.report = argv[++i];
        else if (a == "--csv" && more) opt.csv = argv[++i];
        else if (a == "--boot-id" && more) opt.boot_id = argv[++i];
        else if (a == "--t0" && more) opt.t0s = parse_list(argv[++i]);
        else if (a == "--durations" && more) opt.durations = parse_list(argv[++i]);
        else if (a == "--sweep" && more) {
            if (sscanf(argv[++i], "%lf:%lf:%lf", &opt.sweep_from, &opt.sweep_to, &opt.sweep_step) != 3 ||
                !(opt.sweep_step > 0))
                usage();
            opt.sweep = true;
        } else if (a == "--cadence-ms" && more) opt.cadence_ns = uint64_t(atof(argv[++i]) * 1e6);
        else if (a == "--grace-s" && more) opt.grace_ns = ns(atof(argv[++i]));
        else if (a == "--truth-lag-ms" && more) opt.truth_lag_ns = uint64_t(atof(argv[++i]) * 1e6);
        else if (a == "--truth-gap-ms" && more) opt.truth_gap_ns = uint64_t(atof(argv[++i]) * 1e6);
        else if (a == "--engagement" && more) {
            opt.engagement=argv[++i];
            if(opt.engagement!="continuous"&&opt.engagement!="legacy"&&opt.engagement!="latest-course") usage();
        }
        else if (a == "--course-min-kmh" && more) opt.course_min_kmh = atof(argv[++i]);
        else if (a == "--coverage-min" && more) opt.coverage_min = atof(argv[++i]);
        else if (a == "--poll-hdop" && more) opt.poll_hdop = atof(argv[++i]);
        else if (a == "--position-source" && more) {
            opt.position_source = argv[++i];
            if (opt.position_source != "auto" && opt.position_source != "adapter" &&
                opt.position_source != "poll") usage();
        }
        else if (a == "--self-test-corrupt" && more) opt.corrupt = argv[++i];
        else if (a == "--journal" && more) opt.journal = argv[++i];
        else if (a == "--g3" && more) {
            opt.g3 = argv[++i];
            if (opt.g3 != "off" && opt.g3 != "on" && opt.g3 != "slow") { usage(); return 2; }
        }
        else if (a == "--park-heading" && more) {
            const std::string v = argv[++i];
            if (v!="off" && v!="on") { usage(); return 2; }
            opt.park_heading = v=="on";
        }
        else if (a == "--garage-reference" && more) {
            const std::string v = argv[++i];
            if (v!="off" && v!="on") { usage(); return 2; }
            opt.garage_reference = v=="on";
        }
        else if (a == "--g3-store" && more) opt.g3_store = argv[++i];
        else if (a == "--g3-out" && more) opt.g3_out = argv[++i];
        else if (a == "--g3-send" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") usage();
            opt.g3_send = v == "on";
        }
        else if (a == "--g3-send-out" && more) opt.g3_send_out = argv[++i];
        else if (a == "--g3-garage" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") { usage(); return 2; }
            opt.g3_garage = v == "on";
        }
        else if (a == "--g3-rt" && more) opt.g3_rt = strtoull(argv[++i], 0, 10);
        else if (a == "--g3-stop-at" && more) opt.g3_stop_at = strtoull(argv[++i], 0, 10);
        else if (a == "--g3-stop-busy" && more) {
            const double v = atof(argv[++i]);
            if (!(v > 0 && v <= 2000)) { usage(); return 2; }
            opt.g3_stop_busy_ns = uint64_t(llround(v * 1e6));
        }
        else if (a == "--writer-lag-ms" && more) {
            const double v = atof(argv[++i]);
            if (!(v >= 0 && v <= 60000)) { usage(); return 2; }
            opt.writer_lag_ns = uint64_t(llround(v * 1e6));
        }
        else if (a == "--stopped-accuracy-m" && more) opt.stopped_accuracy_m = atof(argv[++i]);
        else if (a == "--stopped-honest-max-m" && more) opt.stopped_honest_max_m = atof(argv[++i]);
        else if (a == "--crawl-speed-mps" && more) opt.crawl_speed_mps = atof(argv[++i]);
        else if (a == "--assume-forward" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") usage();
            opt.assume_forward = v == "on";
        } else if (a == "--seed-report") opt.seed_report = true;
        else if (a == "--yaw-rail" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") usage();
            opt.yaw_rail = v == "on";
        } else if (a == "--heading-trace" && more) {
            char file[512] = "";
            if (sscanf(argv[++i], "%lf:%lf:%511s", &opt.trace_from, &opt.trace_to, file) != 3) usage();
            opt.trace_out = file;
        }
        else if (a == "--reverse-fence" && more) {
            const std::string v = argv[++i];
            if (v != "feed" && v != "runtime") usage();
            opt.reverse_fence = v == "runtime";
        }
        else if (a == "--motion-fence" && more) {
            const std::string v = argv[++i];
            if (v != "feed" && v != "runtime") usage();
            opt.motion_fence = v == "runtime";
        }
        else if (a == "--acc-cap" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") { usage(); return 2; }
            opt.acc_cap_off = v == "off";
        }
        else if (a == "--record-out" && more) opt.record_out = argv[++i];
        else if (a == "--payload-out" && more) opt.payload_out = argv[++i];
        else if (a == "--low-gyro" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") { usage(); return 2; }
            opt.low_gyro = v == "on";
        }
        else if (a == "--stale-speed" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") { usage(); return 2; }
            opt.stale_speed = v == "on";
        }
        else if (a == "--speed-out" && more) opt.speed_out = argv[++i];
        else if (a == "--position-shift" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") { usage(); return 2; }
            opt.position_shift = v == "on";
        }
        else if (a == "--shift-out" && more) opt.shift_out = argv[++i];
        else if (a == "--wheel-scale" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") { usage(); return 2; }
            opt.wheel_scale = v == "on";
        }
        else if (a == "--wheel-scale-store" && more) opt.wheel_scale_store = argv[++i];
        else if (a == "--wheel-factor" && more) {
            char* end = 0;
            g_wheel_factor = strtod(argv[++i], &end);
            if (end == argv[i] || *end || !(g_wheel_factor >= 0.9 && g_wheel_factor <= 1.1)) { usage(); return 2; }
        }
        else if (a == "--wheel-evidence" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") usage();
            opt.wheel_evidence = v == "on";
        }
        else if (a == "--nofix-bearing" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") usage();
            opt.nofix_bearing = v == "on";
        }
        else if (a == "--garage-exit-budget" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") usage();
            opt.garage_exit_budget = v == "on";
        }
        else if (a == "--garage-exit-hold" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") usage();
            opt.garage_exit_hold = v == "on";
        }
        else if (a == "--journal-gz" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") { usage(); return 2; }
            g_journal_gz = v == "on";
        }
        else if (a == "--summary-names" && more) {
            const std::string v = argv[++i];
            if (v != "old" && v != "new") { usage(); return 2; }
            opt.old_names = v == "old";
        }
        else if (a == "--t30-pre" && more) {
            const std::string v = argv[++i];
            if (v != "on" && v != "off") { usage(); return 2; }
            opt.t30_pre = v == "on";
        }
        else if (a == "--map" && more) opt.map_file = argv[++i];
        else if (a == "--strict-journal") opt.strict_journal = true;
        else if (a == "--pre-cap-budget") opt.pre_cap_budget = true;
        else if (a == "--check") opt.check = true;
        else if (a == "--real-only") opt.real_only = true;
        else usage();
    }
    if (opt.trip.empty() || !opt.cadence_ns) usage();
    for (size_t i = 0; i < opt.durations.size(); ++i)
        if (!(opt.durations[i] > 0)) usage();
    std::string error;
    if (!load(opt.trip, opt.boot_id, opt.poll_hdop, opt.position_source, opt.strict_journal, &in, &error)) {
        fprintf(stderr, "replay_beta: %s\n", error.c_str());
        return 2;
    }
    set_truth_time();

    // --reverse-fence/--motion-fence runtime: before the first recorded row of a fence kind
    // the runtime has no input; a kind never recorded (older builds) admits.
    for (size_t i = 0; i < in.boundaries.size(); ++i) {
        if (in.boundaries[i].bus) fence.bus_available = false; else fence.session_available = false;
    }
    // Window list: every (T0, D) pair, ordered by T0.
    std::vector<double> t0s = opt.t0s;
    if (opt.sweep) {
        // A sweep is clamped to the recorded callbacks.
        const double from = std::max(opt.sweep_from, std::ceil(in.calls.front().t / 1e9));
        const double to = std::min(opt.sweep_to, in.calls.back().t / 1e9);
        for (double t = from; t <= to + 1e-9; t += opt.sweep_step) t0s.push_back(t);
    }
    if (opt.real_only) t0s.clear();
    std::sort(t0s.begin(), t0s.end());
    for (size_t i = 0; i < t0s.size(); ++i)
        for (size_t j = 0; j < opt.durations.size(); ++j) {
            Window w = {int(windows.size()), ns(t0s[i]), ns(opt.durations[j])};
            windows.push_back(w);
        }

    const uint64_t start = std::min(in.raws.front().t, in.calls.front().t);
    const uint64_t first_tick = (start / TICK_NS) * TICK_NS;
    if (!start_product(first_tick)) { fprintf(stderr, "replay_beta: product start failed\n"); return 2; }
    // --map: runtime.cpp's worker-start load (marker next to the file).
    N::TunnelMap* tunnel_map = 0;
    if (!opt.map_file.empty()) {
        const size_t slash = opt.map_file.rfind('/');
        const std::string root = slash == std::string::npos ? "." : opt.map_file.substr(0, slash ? slash : 1);
        if (!R::tunnel_map_off_marker(root.c_str())) tunnel_map = N::tunnel_map_load(opt.map_file.c_str());
        fprintf(stderr, "replay_beta: map %s\n", tunnel_map ? "loaded" : "none (missing, invalid or tunnelmap-off)");
        nav.set_tunnel_map(tunnel_map);
    }
    nav.set_low_speed_gyro(opt.low_gyro);
    nav.set_position_shift(opt.position_shift);
    // runtime.cpp: the wheel scale store is read once at the worker start,
    // before the first enqueue; no store: a car without one.
    N::WheelScaleState ws_state = N::wheel_scale_initial();
    R::WheelScaleLoad ws_load = R::WS_LOAD_MISSING;
    if (opt.wheel_scale && !opt.wheel_scale_store.empty())
        ws_load = R::wheel_scale_load_at(opt.wheel_scale_store.c_str(), &ws_state, &ws_loaded_writes);
    nav.wheel_scale_begin(opt.wheel_scale, ws_state);
    ws_keeper.begin(journal, opt.wheel_scale, ws_load, ws_state, ws_loaded_writes);
    if (!opt.record_out.empty()) {
        record_on = true;
        record.set_model(N::research_model_profile());
        record.set_zero_in_use(R::beta_profile_tunnel().yaw_zero);
    }
    const uint64_t last = std::max(in.raws.back().t, in.calls.back().t) + TICK_NS;
    Cursor cursor = {0, first_tick + TICK_NS};
    replay(cursor, last, true, 0);
    worker_turn(last);
    if (record_on) record.flush(last, record_sink, 0);
    const size_t windows_unreached = windows.size() - window_results.size() - skipped_no_gps;

    // Baseline (recorded modes): elapsed is measured from the first mode-0
    // callback of each recorded mode-0 run.
    std::vector<SendEval> baseline;
    uint64_t run_start = NONE;
    unsigned real_runs = 0;
    for (size_t i = 0; i < sends.size(); ++i) {
        if (sends[i].mode == 0) { if (run_start == NONE) { run_start = sends[i].t; ++real_runs; } }
        else run_start = NONE;
        baseline.push_back(evaluate(sends[i], -1, 0, NONE, run_start));
    }
    double baseline_longest = 0;
    std::map<std::string, int> baseline_reasons;
    engaged(transitions_since(0), g_now, &baseline_longest, &baseline_reasons);

    // ------------------------------------------------------- aggregate ----
    std::vector<std::string> violations;
    std::map<std::string, int> withdrawals = baseline_reasons, never, reasons_mode0;
    std::map<double, std::vector<double> > err_by_d, err_by_bucket, bearing_by_bucket;
    std::vector<double> first_latency;
    std::map<double, std::pair<int, int> > cov_by_d;
    std::vector<double> err_all, speed_err, bearing_all, bearing30, bearing60, gps_speed_err;
    size_t replaced = 0, with_truth = 0, covered = 0, engaged_windows = 0, crashed = 0;
    std::vector<double> pre_cap_radii;
    size_t pre_cap_covered = 0;
    double longest = baseline_longest;
    struct Worst { double err, acc, t0, d, elapsed; };
    std::vector<Worst> worst;
    std::map<int, const WindowEval*> by_id;
    for (size_t i = 0; i < window_results.size(); ++i) {
        const WindowEval& w = window_results[i];
        by_id[w.id] = &w;
        if (w.exit_status) {
            ++crashed;
            violations.push_back("window t0=" + num(w.t0_s) + " d=" + num(w.d_s) +
                                 " replay child exit " + std::to_string(w.exit_status));
            continue;
        }
        longest = std::max(longest, w.longest_engaged_s);
        if (w.replaced) { ++engaged_windows; first_latency.push_back(w.first_replaced_s); }
        else ++never[w.never];
        std::string text = w.withdrawals;
        size_t p = 0;
        while (p < text.size()) {
            const size_t semi = text.find(';', p), eq = text.find('=', p);
            if (semi == std::string::npos || eq == std::string::npos || eq > semi) break;
            withdrawals[text.substr(p, eq - p)] += atoi(text.substr(eq + 1, semi - eq - 1).c_str());
            p = semi + 1;
        }
    }
    struct ClassCount { size_t sends, speed_only, replaced; };
    ClassCount classes[CLASS_COUNT] = {};
    std::vector<double> no_fix_speed_err;
    std::vector<SendEval> all = baseline;
    all.insert(all.end(), results.begin(), results.end());
    for (size_t i = 0; i < all.size(); ++i) {
        const SendEval& s = all[i];
        char where[96];
        if (s.window >= 0 && by_id.count(s.window))
            snprintf(where, sizeof where, "window t0=%.3f d=%.0f t=%.3f", by_id[s.window]->t0_s,
                     by_id[s.window]->d_s, s.t_s);
        else snprintf(where, sizeof where, "recorded t=%.3f", s.t_s);
        if (!s.contract_ok) violations.push_back(std::string(where) + ": OEM send contract (one call, result, choice) broken");
        if (s.window < 0) {
            ClassCount& c = classes[s.cls];
            ++c.sends;
            if (s.change == CHANGE_SPEED) ++c.speed_only;
            else if (s.change == CHANGE_REPLACED) ++c.replaced;
            if (s.cls == CLASS_NO_FIX && changes_speed(s.change) && s.has_wheel)
                no_fix_speed_err.push_back(std::fabs(s.speed_mps - s.wheel_mps));
        }
        if (s.change == CHANGE_REPLACED && s.cls != CLASS_LOST)
            violations.push_back(std::string(where) + ": position replaced on a " + class_name(s.cls) +
                                 " send (original mode " + std::to_string(s.mode) + ")");
        else if (!s.payload_ok)
            violations.push_back(std::string(where) + ": " + class_name(s.cls) +
                                 " send: bytes outside the fields allowed for this class differ");
        if (!s.speed_ok) violations.push_back(std::string(where) + ": speed-only change does not follow the wheel speed");
        if (s.mode == 0 && !s.replaced) ++reasons_mode0[reason_name(s.reason)];
        if (s.change != CHANGE_REPLACED) continue;
        ++replaced;
        if (!s.accuracy_ok) violations.push_back(std::string(where) + ": reported accuracy " + num(s.accuracy_m) + " m outside (0,40]");
        if (s.after_return) violations.push_back(std::string(where) + ": replaced after the (pseudo) GPS return");
        if (s.has_wheel) speed_err.push_back(std::fabs(s.speed_mps - s.wheel_mps));
        if (s.window < 0 || !by_id.count(s.window)) continue;
        const WindowEval& w = *by_id[s.window];
        // Statistics cover the pseudo outage only; a recorded outage inside
        // the grace period is evaluated with the recorded (baseline) runs.
        if (s.t_s >= w.t0_s + w.d_s) continue;
        if (std::isfinite(s.gps_kmh)) gps_speed_err.push_back(std::fabs(s.speed_mps * 3.6 - s.gps_kmh));
        if (s.has_truth) {
            ++with_truth;
            const bool ok = s.error_m <= s.accuracy_m;
            if (ok) ++covered;
            if (opt.pre_cap_budget && std::isfinite(s.pre_cap_radius_m) && s.pre_cap_radius_m > 0) {
                pre_cap_radii.push_back(s.pre_cap_radius_m);
                if (s.error_m <= s.pre_cap_radius_m) ++pre_cap_covered;
            }
            err_all.push_back(s.error_m);
            err_by_d[w.d_s].push_back(s.error_m);
            err_by_bucket[std::floor(s.elapsed_s / 10) * 10].push_back(s.error_m);
            cov_by_d[w.d_s].first += ok; cov_by_d[w.d_s].second += 1;
            Worst x = {s.error_m, s.accuracy_m, w.t0_s, w.d_s, s.elapsed_s};
            worst.push_back(x);
        }
        if (s.has_course) {
            bearing_all.push_back(std::fabs(s.bearing_error_deg));
            bearing_by_bucket[std::floor(s.elapsed_s / 10) * 10].push_back(std::fabs(s.bearing_error_deg));
            if (std::fabs(s.elapsed_s - 30) <= 0.5 + opt.cadence_ns / 2e9 && w.d_s > 30)
                bearing30.push_back(std::fabs(s.bearing_error_deg));
            if (std::fabs(s.elapsed_s - 59) <= 0.5 + opt.cadence_ns / 2e9 && w.d_s >= 60)
                bearing60.push_back(std::fabs(s.bearing_error_deg));
        }
    }
    const double coverage = with_truth ? double(covered) / with_truth : NAN;
    if (with_truth && coverage < opt.coverage_min)
        violations.push_back("coverage of reported accuracy " + num(coverage) + " < " + num(opt.coverage_min) +
                             " over " + std::to_string(with_truth) + " replaced sends with GPS");
    std::sort(worst.begin(), worst.end(), [](const Worst& a, const Worst& b) {
        return a.err - a.acc > b.err - b.acc; });

    // Real (recorded) outages.
    size_t real_mode0 = 0, real_replaced = 0;
    for (size_t i = 0; i < baseline.size(); ++i)
        if (baseline[i].mode == 0) { ++real_mode0; if (baseline[i].replaced) ++real_replaced; }
    // Only a DR replacement carries a position; a speed-only overlay keeps the
    // original coordinates (its lat/lon fields are not set), so it has no
    // return jump. No replacement at all: the statistics are null.
    // return_track: the last replaced send against the recorded GPS track at
    // the time of the send after it. It moves with the track's timing and
    // needs fixes after that send; it says nothing about what was sent next.
    // Reported as return_track_error_m and, with the same numbers, under its
    // old name return_jump_m (G11 compares the report with the previous
    // release key by key). return_sent: between the coordinates of the two
    // sends, as the phone sees it (jump_m of real_outage_list below).
    std::vector<double> return_track, return_sent;
    for (size_t i = 0; i + 1 < baseline.size(); ++i)
        if (baseline[i].change == CHANGE_REPLACED && baseline[i + 1].mode != 0) {
            double lat, lon, kmh, course; bool hc;
            if (truth_at(uint64_t(llround(baseline[i + 1].t_s * 1e9)), &lat, &lon, &kmh, &course, &hc))
                return_track.push_back(dist_m(lat, lon, baseline[i].lat, baseline[i].lon));
        }

    // Per recorded outage (a run of mode-0 sends): the jump from the last
    // LOCATION sent to the first fix after it, split like the exit_jump row
    // (drive_record_log.h), and the tunnel lock of that outage.
    std::string outage_list;
    for (size_t i = 0; i < sends.size();) {
        if (sends[i].mode != 0) { ++i; continue; }
        size_t k = i;
        while (k < sends.size() && sends[k].mode == 0) ++k;
        const SendRecord& lost = sends[i];
        const SendRecord& last = sends[k - 1];
        std::string e = "{\"loss_s\":" + num(lost.t / 1e9);
        if (k < sends.size() && classify(sends[k].mode, sends[k].utc) == CLASS_FIX) {
            const SendRecord& fx = sends[k];
            const uint8_t* b = last.outgoing;
            const double lat = int32_t(get32(b + 8)) / 1e7, lon = int32_t(get32(b + 12)) / 1e7;
            const double acc = b[16] ? get32(b + 20) / 1000.0 : -1, mps = b[32] ? int32_t(get32(b + 36)) / 1000.0 : -1;
            const bool has_brg = b[40] != 0;
            const double brg = get32(b + 44) / 1e6;
            const double dt_ms = fx.t > last.t ? double((fx.t - last.t) / 1000000ULL) : 0;
            const double fix_mps = std::isfinite(fx.kmh) && fx.kmh > 0 ? fx.kmh / 3.6 : 0;
            // GPS lag shift: the fix where it was sent (drive_record_log.h
            // write_exit); the distance to its stock coordinates beside it.
            const bool moved = memcmp(fx.outgoing + 8, fx.original + 8, 8) != 0;
            const double fix_lat = moved ? int32_t(get32(fx.outgoing + 8)) / 1e7 : fx.lat;
            const double fix_lon = moved ? int32_t(get32(fx.outgoing + 12)) / 1e7 : fx.lon;
            const R::DriveRecordLog::Jump jp = R::DriveRecordLog::jump(lat, lon, fix_lat, fix_lon, has_brg, brg, fx.heading,
                                                                       acc, mps > 0 ? mps : 0, fix_mps, dt_ms);
            if (baseline[k - 1].change == CHANGE_REPLACED) return_sent.push_back(jp.jump_m);
            const N::WheelEpisode& w = fx.episode;
            const bool locked = w.start_ns && w.start_ns >= lost.t && w.start_ns <= fx.t && w.map;
            static const char* const rel[] = {"none", "yaw", "end", "rev"};
            e += ",\"duration_s\":" + num((fx.t - lost.t) / 1e9) + ",\"jump_m\":" + num(jp.jump_m) +
                 ",\"cross_m\":" + (jp.has_brg ? num(jp.cross_m) : std::string("null")) +
                 ",\"map\":" + (locked ? "1" : "0");
            // Low-speed gyro (validation/ENTRY_HEADING_LOWSPEED_GYRO_2026-11-14.md).
            if (w.start_ns && w.start_ns >= lost.t && w.start_ns <= fx.t)
                e += ",\"wheel_steps\":" + std::to_string(w.wheel_steps) + ",\"gyro_steps\":" +
                     std::to_string(w.gyro_steps) + ",\"tight_steps\":" + std::to_string(w.tight_steps);
            if (locked) {
                bool ok = false;
                const R::DriveRecordLog::Jump js = R::DriveRecordLog::sensor_jump(
                    w, lat, lon, has_brg, brg, fix_lat, fix_lon, fx.heading, acc, mps > 0 ? mps : 0, fix_mps, dt_ms, &ok);
                e += ",\"release\":\"" + std::string(rel[w.map_rel < 4 ? w.map_rel : 0]) + "\",\"release_s\":" +
                     (w.map_rel_ns > lost.t ? num((w.map_rel_ns - lost.t) / 1e9) : std::string("null")) +
                     ",\"map_len_m\":" + num(w.map_len_m) + ",\"map_dev_deg\":" + num(w.map_dev_deg) +
                     ",\"sens_jump_m\":" + (ok ? num(js.jump_m) : std::string("null")) +
                     ",\"sens_cross_m\":" + (ok && js.has_brg ? num(js.cross_m) : std::string("null"));
            }
            if (moved)
                e += ",\"stock_jump_m\":" + num(R::DriveRecordLog::jump(lat, lon, fx.lat, fx.lon, false, 0, fx.heading, acc,
                                                                        mps > 0 ? mps : 0, fix_mps, dt_ms).jump_m);
        } else e += ",\"duration_s\":null,\"jump_m\":null,\"cross_m\":null,\"map\":0";
        outage_list += std::string(outage_list.empty() ? "" : ",") + e + "}";
        i = k;
    }

    std::string j = "{\"tool\":\"replay_beta\",\"schema\":1,\"domain\":\"beta_model_replay\","
        "\"note\":\"GPS is not ground truth; offline MODEL replay, not vehicle evidence\",";
    j += "\"input\":{\"boot_id\":\"" + json_escape(in.boot_id) + "\",\"files\":" + std::to_string(in.files) +
         ",\"position_source\":\"" + in.position_source + "\",\"motion_events\":" + std::to_string(in.motion_events) +
         ",\"input_resets\":" + std::to_string(in.input_resets) + ",\"callbacks\":" + std::to_string(in.calls.size()) +
         ",\"valid_gps_fixes\":" + std::to_string(in.truth.size()) + "},";
    j += "\"config\":{\"engagement\":\""+opt.engagement+"\",\"durations_s\":[";
    for (size_t i = 0; i < opt.durations.size(); ++i) j += (i ? "," : "") + num(opt.durations[i]);
    j += "],\"cadence_ms\":" + num(opt.cadence_ns / 1e6) + ",\"grace_s\":" + num(opt.grace_ns / 1e9) +
         ",\"truth_lag_ms\":" + num(opt.truth_lag_ns / 1e6) + ",\"course_min_kmh\":" + num(opt.course_min_kmh) +
         ",\"coverage_min\":" + num(opt.coverage_min) + ",\"poll_hdop_assumed\":" + num(opt.poll_hdop);
    // Present only when a stopped-accuracy constant was given (default
    // reports stay byte-identical).
    if (opt.stopped_rule_set()) {
        const R::BetaProfile bp = bridge_profile();
        j += ",\"stopped_accuracy\":{\"stopped_accuracy_m\":" + num(bp.stopped_accuracy_m) +
             ",\"stopped_honest_max_m\":" + (std::isfinite(bp.stopped_honest_max_m) ? num(bp.stopped_honest_max_m) : std::string("null")) +
             ",\"crawl_speed_mps\":" + num(bp.crawl_speed_mps) + "}";
    }
    j += "},";
    j += "\"windows\":{\"requested\":" + std::to_string(windows.size()) + ",\"skipped_no_gps\":" +
         std::to_string(skipped_no_gps) + ",\"beyond_recording\":" + std::to_string(windows_unreached) +
         ",\"evaluated\":" + std::to_string(window_results.size() - crashed) + ",\"engaged\":" +
         std::to_string(engaged_windows) + ",\"crashed\":" + std::to_string(crashed) + "},";
    j += "\"replaced_sends\":" + std::to_string(replaced) + ",\"replaced_with_gps\":" + std::to_string(with_truth) +
         ",\"coverage\":" + num(coverage) + ",";
    if (opt.pre_cap_budget) {
        const Stat budget = stat(std::move(pre_cap_radii));
        j += "\"pre_cap_budget\":{\"n\":" + std::to_string(budget.n) +
             ",\"coverage\":" + num(budget.n ? double(pre_cap_covered) / budget.n : NAN) +
             ",\"radius_m\":{\"min\":" + num(budget.min) + ",\"median\":" + num(budget.median) +
             ",\"max\":" + num(budget.max) + "}},";
    }
    j += "\"position_error_m\":{\"all\":" + stat_json(stat(err_all)) + ",\"by_duration\":{";
    bool first = true;
    for (std::map<double, std::vector<double> >::iterator i = err_by_d.begin(); i != err_by_d.end(); ++i) {
        Stat s = stat(i->second);
        const std::pair<int, int> c = cov_by_d[i->first];
        std::string st = stat_json(s);
        st.insert(st.size() - 1, ",\"coverage\":" + num(c.second ? double(c.first) / c.second : NAN));
        j += std::string(first ? "" : ",") + "\"" + num(i->first) + "\":" + st;
        first = false;
    }
    j += "},\"by_elapsed_s\":{";
    first = true;
    for (std::map<double, std::vector<double> >::iterator i = err_by_bucket.begin(); i != err_by_bucket.end(); ++i) {
        j += std::string(first ? "" : ",") + "\"" + std::to_string(int(i->first)) + "-" +
             std::to_string(int(i->first) + 10) + "\":" + stat_json(stat(i->second));
        first = false;
    }
    j += "}},";
    j += "\"speed_error_vs_wheel_mps\":" + stat_json(stat(speed_err)) + ",";
    j += "\"speed_error_vs_gps_kmh\":" + stat_json(stat(gps_speed_err)) + ",";
    j += "\"bearing_error_deg\":{\"all\":" + stat_json(stat(bearing_all)) + ",\"at_30s\":" +
         stat_json(stat(bearing30)) + ",\"at_60s\":" + stat_json(stat(bearing60)) + ",\"by_elapsed_s\":{";
    first = true;
    for (std::map<double, std::vector<double> >::iterator i = bearing_by_bucket.begin(); i != bearing_by_bucket.end(); ++i) {
        j += std::string(first ? "" : ",") + "\"" + std::to_string(int(i->first)) + "-" +
             std::to_string(int(i->first) + 10) + "\":" + stat_json(stat(i->second));
        first = false;
    }
    j += "}},\"first_replacement_after_outage_start_s\":" + stat_json(stat(first_latency)) + ",";
    j += "\"longest_engaged_s\":" + num(longest) + ",\"engaged_exits\":{";
    first = true;
    for (std::map<std::string, int>::iterator i = withdrawals.begin(); i != withdrawals.end(); ++i) {
        j += std::string(first ? "" : ",") + "\"" + json_escape(i->first) + "\":" + std::to_string(i->second);
        first = false;
    }
    j += "},\"never_engaged\":{";
    first = true;
    for (std::map<std::string, int>::iterator i = never.begin(); i != never.end(); ++i) {
        j += std::string(first ? "" : ",") + "\"" + json_escape(i->first) + "\":" + std::to_string(i->second);
        first = false;
    }
    j += "},\"mode0_original_reasons\":{";
    first = true;
    for (std::map<std::string, int>::iterator i = reasons_mode0.begin(); i != reasons_mode0.end(); ++i) {
        j += std::string(first ? "" : ",") + "\"" + i->first + "\":" + std::to_string(i->second);
        first = false;
    }
    j += "},\"recorded_classes\":{";
    for (int c = 0; c < CLASS_COUNT; ++c)
        j += std::string(c ? "," : "") + "\"" + class_name(c) + "\":{\"sends\":" + std::to_string(classes[c].sends) +
             ",\"speed_only\":" + std::to_string(classes[c].speed_only) + ",\"replaced\":" +
             std::to_string(classes[c].replaced) + "}";
    j += "},\"no_fix_speed_error_vs_wheel_mps\":" + stat_json(stat(no_fix_speed_err));
    j += ",\"beta_transitions\":[";
    {
        const std::vector<Transition> tr = transitions_since(0);
        for (size_t i = 0; i < tr.size() && i < 200; ++i)
            j += std::string(i ? "," : "") + "{\"t_s\":" + num(tr[i].t / 1e9) + ",\"from\":\"" + tr[i].from +
                 "\",\"to\":\"" + tr[i].to + "\",\"reason\":\"" + json_escape(tr[i].reason) + "\"}";
    }
    j += "],\"reverse_latch\":{\"moving_s\":" + num(latch_exposure.moving_ticks * TICK_NS / 1e9) +
         ",\"moving_latched_s\":" + num(latch_exposure.moving_latched_ticks * TICK_NS / 1e9) + "}";
    if (opt.seed_report)
        j += ",\"beta_seed\":{\"assume_forward\":" + std::string(opt.assume_forward ? "true" : "false") +
             ",\"first_seed_s\":" + (seed_exposure.first_seed_ns ? num(seed_exposure.first_seed_ns / 1e9) : std::string("null")) +
             ",\"seeded_s\":" + num(seed_exposure.seeded_ticks * TICK_NS / 1e9) +
             ",\"moving_seeded_s\":" + num(seed_exposure.moving_seeded_ticks * TICK_NS / 1e9) +
             ",\"reverse_assumptions\":" + std::to_string(nav.reverse_assumptions()) + "}";
    const std::string track_error = return_track.empty() ? std::string("null") : stat_json(stat(return_track));
    j += ",\"real_outages\":{\"runs\":" + std::to_string(real_runs) + ",\"mode0_sends\":" +
         std::to_string(real_mode0) + ",\"replaced\":" + std::to_string(real_replaced) +
         ",\"longest_engaged_s\":" + num(baseline_longest) + ",\"return_jump_m\":" + track_error +
         ",\"return_track_error_m\":" + track_error + ",\"return_sent_jump_m\":" +
         (return_sent.empty() ? std::string("null") : stat_json(stat(return_sent))) + "},";
    j += "\"real_outage_list\":[" + outage_list + "],";
    j += outage_back::report(in, sends);
    if (opt.wheel_scale) {
        const N::WheelScaleCounts& c = nav.wheel_scale().counts();
        char text[512];
        snprintf(text, sizeof text, "\"wheel_scale\":{\"load\":\"%s\",\"k_start\":%.6f,\"k_end\":%.6f,"
                 "\"accepted_m\":%.1f,\"pairs\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu],"
                 "\"blocks\":{\"merged\":%u,\"held\":%u,\"dropped_range\":%u,\"dropped_screen\":%u,"
                 "\"fired\":%u},\"writes\":%lu,\"store_failed\":%u},",
                 R::wheel_scale_load_name(ws_load), ws_state.k, nav.wheel_scale().k(), c.accepted_w_m,
                 (unsigned long)c.accepted, (unsigned long)c.untimed, (unsigned long)c.gate[0],
                 (unsigned long)c.gate[1], (unsigned long)c.gate[2], (unsigned long)c.gate[3],
                 (unsigned long)c.gate[4], (unsigned long)c.gate[5], (unsigned long)c.gate[6],
                 (unsigned long)c.gate[7], (unsigned long)c.gate[8], (unsigned long)c.gate[9],
                 ws_blocks[N::WS_MERGED], ws_blocks[N::WS_HELD], ws_blocks[N::WS_DROPPED_RANGE],
                 ws_blocks[N::WS_DROPPED_SCREEN], ws_blocks[N::WS_FIRED],
                 (unsigned long)(ws_keeper.writes() - ws_loaded_writes), ws_keeper.failures());
        j += text;
    }
    j += "\"worst_margin\":[";
    for (size_t i = 0; i < worst.size() && i < 5; ++i)
        j += std::string(i ? "," : "") + "{\"t0_s\":" + num(worst[i].t0) + ",\"d_s\":" + num(worst[i].d) +
             ",\"elapsed_s\":" + num(worst[i].elapsed) + ",\"error_m\":" + num(worst[i].err) +
             ",\"accuracy_m\":" + num(worst[i].acc) + "}";
    j += "],\"violations\":[";
    for (size_t i = 0; i < violations.size() && i < 50; ++i)
        j += std::string(i ? "," : "") + "\"" + json_escape(violations[i]) + "\"";
    j += "],\"violation_count\":" + std::to_string(violations.size()) + ",\"check\":\"" +
         (opt.check ? (violations.empty() ? "pass" : "fail") : "not_requested") + "\"}\n";
    if (!opt.report.empty()) {
        FILE* f = fopen(opt.report.c_str(), "w");
        if (!f || fputs(j.c_str(), f) < 0 || fclose(f)) { perror(opt.report.c_str()); return 2; }
    } else fputs(j.c_str(), stdout);
    if (!opt.csv.empty()) {
        FILE* f = fopen(opt.csv.c_str(), "w");
        if (!f) { perror(opt.csv.c_str()); return 2; }
        fprintf(f, "window,t0_s,duration_s,t_s,elapsed_s,mode,synthetic,choice,reason,result,accuracy_m,"
                   "error_m,speed_mps,wheel_mps,gps_kmh,bearing_deg,course_deg,bearing_error_deg,payload_ok,entry_kmh\n");
        for (size_t i = 0; i < all.size(); ++i) {
            const SendEval& s = all[i];
            const WindowEval* w = s.window >= 0 && by_id.count(s.window) ? by_id[s.window] : 0;
            fprintf(f, "%d,%s,%s,%.3f,%s,%d,%u,%d,%s,%d,%s,%s,%s,%s,%s,%s,%s,%s,%u,%s\n", s.window,
                    w ? num(w->t0_s).c_str() : "", w ? num(w->d_s).c_str() : "", s.t_s, num(s.elapsed_s).c_str(),
                    s.mode, unsigned(s.synthetic), s.choice, reason_name(s.reason), s.result,
                    num(s.accuracy_m).c_str(), num(s.error_m).c_str(), num(s.speed_mps).c_str(),
                    num(s.wheel_mps).c_str(), num(s.gps_kmh).c_str(), num(s.bearing_deg).c_str(),
                    num(s.course_deg).c_str(), num(s.bearing_error_deg).c_str(), unsigned(s.payload_ok),
                    w?num(w->entry_kmh).c_str():"");
        }
        if (fclose(f)) { perror(opt.csv.c_str()); return 2; }
    }
    if (!opt.journal.empty()) {
        // Baseline BetaController rows (beta_state/beta_hold/beta_summary).
        FILE* f = fopen(opt.journal.c_str(), "w");
        if (!f) { perror(opt.journal.c_str()); return 2; }
        for (size_t i = 0; i < journal.lines.size(); ++i) fprintf(f, "%s\n", journal.lines[i].c_str());
        if (fclose(f)) { perror(opt.journal.c_str()); return 2; }
    }
    if (!opt.g3_out.empty()) {
        FILE* f = fopen(opt.g3_out.c_str(), "w");
        if (!f) { perror(opt.g3_out.c_str()); return 2; }
        for (size_t i = 0; i < g3_journal.lines.size(); ++i) fprintf(f, "%s\n", g3_journal.lines[i].c_str());
        if (!g3_after_end.empty()) fprintf(f, "%s\n", g3_after_end.c_str());
        if (fclose(f)) { perror(opt.g3_out.c_str()); return 2; }
    }
    if (!opt.g3_send_out.empty()) {
        FILE* f = fopen(opt.g3_send_out.c_str(), "w");
        if (!f) { perror(opt.g3_send_out.c_str()); return 2; }
        for (size_t i = 0; i < g3_send_lines.size(); ++i) fprintf(f, "%s\n", g3_send_lines[i].c_str());
        if (fclose(f)) { perror(opt.g3_send_out.c_str()); return 2; }
    }
    if (!opt.payload_out.empty()) {
        // One line per LOCATION send of the replayed recording (pseudo-outage
        // windows run in forked copies and are not included): receipt time,
        // mode, choice and the 48 outgoing bytes. Private output.
        FILE* f = fopen(opt.payload_out.c_str(), "w");
        if (!f) { perror(opt.payload_out.c_str()); return 2; }
        for (size_t i = 0; i < sends.size(); ++i) {
            fprintf(f, "%llu %d %d ", (unsigned long long)sends[i].t, sends[i].mode, sends[i].choice);
            for (unsigned k = 0; k < 48; ++k) fprintf(f, "%02x", sends[i].outgoing[k]);
            fprintf(f, "\n");
        }
        if (fclose(f)) { perror(opt.payload_out.c_str()); return 2; }
    }
    if (!opt.shift_out.empty()) {
        FILE* f = fopen(opt.shift_out.c_str(), "w");
        if (!f) { perror(opt.shift_out.c_str()); return 2; }
        for (size_t i = 0; i < sends.size(); ++i)
            fprintf(f, "%llu %d %d %d %d %u %d\n", (unsigned long long)sends[i].t, sends[i].mode,
                    sends[i].position_class, sends[i].choice, sends[i].shift_ran ? sends[i].shift_source : -1,
                    sends[i].shift_age_ms, sends[i].shift_why);
        if (fclose(f)) { perror(opt.shift_out.c_str()); return 2; }
    }
    if (!opt.speed_out.empty()) {
        // t_ns, mode, class, choice, reason, sc (adapter SpeedCheck), stock and
        // sent speed (mm/s, -1 without hasSpeed), band and wheel (mm/s),
        // loss_first, the POSITION km/h, ref (the pipeline's wheel speed at
        // the send, mm/s, -1 none) and "other": the byte offsets outside 32 and 36..39
        // that differ between the original and the outgoing bytes.
        FILE* f = fopen(opt.speed_out.c_str(), "w");
        if (!f) { perror(opt.speed_out.c_str()); return 2; }
        for (size_t i = 0; i < sends.size(); ++i) {
            const SendRecord& r = sends[i];
            const long long stock = r.original[32] ? (long long)int32_t(get32(r.original + 36)) : -1;
            const long long sent = r.outgoing[32] ? (long long)int32_t(get32(r.outgoing + 36)) : -1;
            std::string other;
            for (unsigned k = 0; k < 48; ++k)
                if (k != 32 && !(k >= 36 && k < 40) && r.original[k] != r.outgoing[k])
                    other += (other.empty() ? "" : ",") + std::to_string(k);
            fprintf(f, "{\"t_ns\":%llu,\"mode\":%d,\"class\":%d,\"choice\":%d,\"reason\":%d,\"sc\":%d,"
                    "\"stock\":%lld,\"sent\":%lld,\"lo\":%d,\"hi\":%d,\"wheel\":%d,\"loss_first\":%s,"
                    "\"kmh\":%.3f,\"ref\":%d,\"other\":[%s]}\n",
                    (unsigned long long)r.t, r.mode, r.position_class, r.choice, r.reason, r.speed_check, stock, sent,
                    r.band_lo_e3, r.band_hi_e3, r.wheel_e3, r.loss_first ? "true" : "false", r.kmh, r.ref_e3,
                    other.c_str());
        }
        if (fclose(f)) { perror(opt.speed_out.c_str()); return 2; }
    }
    if (!opt.record_out.empty()) {
        FILE* f = fopen(opt.record_out.c_str(), "w");
        if (!f) { perror(opt.record_out.c_str()); return 2; }
        for (size_t i = 0; i < record_lines.size(); ++i) fprintf(f, "%s\n", record_lines[i].c_str());
        if (fclose(f)) { perror(opt.record_out.c_str()); return 2; }
    }
    N::tunnel_map_free(tunnel_map);
    if (opt.check && !violations.empty()) {
        fprintf(stderr, "replay_beta --check failed: %zu violation(s)\n", violations.size());
        for (size_t i = 0; i < violations.size() && i < 20; ++i) fprintf(stderr, "  %s\n", violations[i].c_str());
        return 1;
    }
    return 0;
}
