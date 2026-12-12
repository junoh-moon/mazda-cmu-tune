// Wheel scale store (validation/WHEEL_SCALE_2026-12-11.md): the store line
// codec and its strict loader, the atomic write, the G3 store thread's
// mailbox target and the keeper (when a write is asked for, and the
// wheel_scale journal rows). Synthetic inputs only; not vehicle evidence.
//   test_wheel_scale_store          every scenario
//   test_wheel_scale_store NAME...  the named scenarios, in the given order
//   test_wheel_scale_store --dump   each row kind with its largest values on
//                                   stdout, one JSON object per line (a
//                                   failed scenario is reported on stderr)
#include "runtime/wheel_scale_store.h"
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <string>
#include <vector>

namespace N = mx5::navigation;
namespace R = mx5::runtime;

namespace {
const uint64_t MS = 1000000ULL, S = 1000000000ULL;
const double PI = 3.14159265358979323846;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
int failures, reported;
bool dump;            // --dump: the largest rows on stdout, FAIL lines only, on stderr
FILE* results = stdout;
// One line per scenario: PASS only when none of its checks failed.
#define RESULT(...) do { if (!dump || failures != reported) { fprintf(results, failures == reported ? "PASS " : "FAIL "); \
                             fprintf(results, __VA_ARGS__); } reported = failures; } while (0)
struct Journal {
    std::vector<std::string> lines; bool failed;
    Journal() : failed(false) {}
    void line(const char* s) { lines.push_back(s); }
    void fail() { failed = true; }
    size_t count(const char* needle) const {
        size_t n = 0;
        for (size_t i = 0; i < lines.size(); ++i) n += lines[i].find(needle) != std::string::npos;
        return n;
    }
};

N::WheelScaleState state(double sg, double sw, double k) { N::WheelScaleState s = {sg, sw, k}; return s; }
bool same(const N::WheelScaleState& a, const N::WheelScaleState& b) { return a.sg_m == b.sg_m && a.sw_m == b.sw_m && a.k == b.k; }
bool initial(const N::WheelScaleState& s) { return same(s, N::wheel_scale_initial()); }
std::string encode(const N::WheelScaleState& s, uint32_t writes) {
    char line[R::WHEEL_SCALE_LINE_MAX];
    const size_t n = R::wheel_scale_encode(s, writes, line, sizeof line);
    return std::string(line, n);
}
// body + " " + its CRC32 (lowercase hex8) + "\n".
std::string with_crc(const std::string& body) {
    char crc[16];
    snprintf(crc, sizeof crc, " %08lx\n", (unsigned long)R::g3_crc32(body.data(), body.size()));
    return body + crc;
}
R::WheelScaleLoad decode(const std::string& s, N::WheelScaleState* out = 0, uint32_t* writes = 0) {
    N::WheelScaleState d; uint32_t w;
    return R::wheel_scale_decode(s.data(), s.size(), out ? out : &d, writes ? writes : &w);
}

std::string temp_dir() {
    const char* base = getenv("TMPDIR");
    std::string t = std::string(base && *base ? base : "/tmp") + "/mx5dr-ws-store-XXXXXX";
    std::vector<char> v(t.begin(), t.end()); v.push_back(0);
    if (!mkdtemp(&v[0])) { perror("mkdtemp"); exit(2); }
    return std::string(&v[0]);
}
void write_file(const std::string& path, const std::string& data) {
    FILE* f = fopen(path.c_str(), "wb");
    CHECK(f && fwrite(data.data(), 1, data.size(), f) == data.size());
    if (f) CHECK(!fclose(f));
}
std::string read_file(const std::string& path) {
    std::string s; char buf[512]; size_t n;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return "<none>";
    while ((n = fread(buf, 1, sizeof buf, f))) s.append(buf, n);
    fclose(f);
    return s;
}
std::vector<std::string> names(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    while (const dirent* e = readdir(d))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) out.push_back(e->d_name);
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}
bool only_store(const std::string& dir) {
    const std::vector<std::string> n = names(dir);
    return n.size() == 1 && n[0] == R::WHEEL_SCALE_STORE_NAME;
}
// Removes the entries of dir (files and empty directories), then dir.
void remove_dir(const std::string& dir) {
    const std::vector<std::string> n = names(dir);
    for (size_t i = 0; i < n.size(); ++i) {
        const std::string p = dir + "/" + n[i];
        if (unlink(p.c_str())) remove_dir(p);
    }
    CHECK(!rmdir(dir.c_str()));
}

void encode_decode_roundtrip() {
    const N::WheelScaleState s = state(10040.0, 10000.0, 1.004);
    const std::string line = encode(s, 3);
    // The CRC covers every byte before the space that precedes it, as in the
    // G3 record (python3: zlib.crc32(b"MX5WS 1 1004000 100400 100000 3")).
    CHECK(line == "MX5WS 1 1004000 100400 100000 3 1ef1fae5\n");
    CHECK(R::g3_crc32(line.data(), 31) == 0x1ef1fae5u);
    N::WheelScaleState d = state(-1, -1, -1); uint32_t w = 99;
    CHECK(decode(line, &d, &w) == R::WS_LOAD_OK && same(d, s) && w == 3);
    // The learner's first state, and the largest a learner can carry.
    CHECK(encode(N::wheel_scale_initial(), 0) == with_crc("MX5WS 1 1000000 0 0 0"));
    CHECK(decode(encode(N::wheel_scale_initial(), 0), &d, &w) == R::WS_LOAD_OK && initial(d) && w == 0);
    const std::string big = encode(state(262500.0, 250000.0, 1.03), 0xFFFFFFFFu);
    CHECK(big == with_crc("MX5WS 1 1030000 2625000 2500000 4294967295"));
    CHECK(big.size() <= R::WHEEL_SCALE_LINE_MAX && decode(big, &d, &w) == R::WS_LOAD_OK && w == 0xFFFFFFFFu);
    // Rounding: k to 1e-6, the sums to 0.1 m.
    CHECK(encode(state(10040.04, 10000.06, 1.0040004), 1) == with_crc("MX5WS 1 1004000 100400 100001 1"));
    // Nothing for a buffer without room for the line and its NUL, or for a
    // state the learner would refuse.
    char out[R::WHEEL_SCALE_LINE_MAX];
    CHECK(R::wheel_scale_encode(s, 3, out, line.size()) == 0);
    CHECK(R::wheel_scale_encode(s, 3, out, line.size() + 1) == line.size());
    CHECK(R::wheel_scale_encode(s, 3, 0, sizeof out) == 0);
    CHECK(encode(state(10040, 10000, 1.04), 3).empty());
    CHECK(encode(state(10600, 10000, 1.0), 3).empty());
    CHECK(encode(state(10040, 10000, NAN), 3).empty());
    CHECK(encode(state(-1, -1, 1.0), 3).empty());
    // Strict: anything malformed is corrupt (each variant below carries a
    // valid CRC unless the variant is the CRC itself).
    const std::string body = "MX5WS 1 1004000 100400 100000 3";
    const char* const bodies[] = {
        "MX5WS 1  1004000 100400 100000 3", " MX5WS 1 1004000 100400 100000 3", "MX5WS 1 1004000 100400 100000",
        "MX5WS 1 1004000 100400 100000 3 7", "mx5ws 1 1004000 100400 100000 3", "MX5WS 2 1004000 100400 100000 3",
        "MX5WS 01 1004000 100400 100000 3", "MX5WS 1 +1004000 100400 100000 3", "MX5WS 1 01004000 100400 100000 3",
        "MX5WS 1 1004000 -100400 100000 3", "MX5WS 1 1004000 100400 1e5 3", "MX5WS 1 1004000 100400 100000 4294967296",
        "MX5WS 1 1004000 100400 100000 3\r", "MX5WS"};
    for (size_t i = 0; i < sizeof bodies / sizeof bodies[0]; ++i) {
        if (decode(with_crc(bodies[i])) != R::WS_LOAD_CORRUPT) fprintf(stderr, "  accepted: %s\n", bodies[i]);
        CHECK(decode(with_crc(bodies[i])) == R::WS_LOAD_CORRUPT);
    }
    CHECK(decode(body + " 1EF1FAE5\n") == R::WS_LOAD_CORRUPT);          // uppercase hex
    CHECK(decode(body + "  1ef1fae5\n") == R::WS_LOAD_CORRUPT);         // two spaces before the CRC
    CHECK(decode(body + " 1ef1fae5 \n") == R::WS_LOAD_CORRUPT);         // trailing space
    CHECK(decode(body + " 1ef1fae6\n") == R::WS_LOAD_CORRUPT);          // wrong CRC
    CHECK(decode(body + " 1ef1fae5") == R::WS_LOAD_CORRUPT);            // no newline
    CHECK(decode(line + line) == R::WS_LOAD_CORRUPT);                   // two lines
    CHECK(decode(std::string()) == R::WS_LOAD_CORRUPT);
    CHECK(decode(std::string("\n")) == R::WS_LOAD_CORRUPT);
    std::string nul = line; nul[7] = '\0';
    CHECK(decode(nul) == R::WS_LOAD_CORRUPT);
    CHECK(decode(std::string(R::WHEEL_SCALE_LINE_MAX, ' ') + line) == R::WS_LOAD_CORRUPT);   // over the size limit
    // Range: k_ppm in [970000, 1030000] and a state the learner accepts.
    CHECK(decode(with_crc("MX5WS 1 1031000 100000 100000 0")) == R::WS_LOAD_RANGE);
    CHECK(decode(with_crc("MX5WS 1 969999 100000 100000 0")) == R::WS_LOAD_RANGE);
    CHECK(decode(with_crc("MX5WS 1 1030000 100000 100000 0")) == R::WS_LOAD_OK);
    CHECK(decode(with_crc("MX5WS 1 970000 100000 100000 0")) == R::WS_LOAD_OK);
    CHECK(decode(with_crc("MX5WS 1 1000000 106000 100000 0")) == R::WS_LOAD_RANGE);   // sg/sw 1.06
    CHECK(decode(with_crc("MX5WS 1 1000000 94000 100000 0")) == R::WS_LOAD_RANGE);    // sg/sw 0.94
    CHECK(decode(with_crc("MX5WS 1 1000000 2500010 2500010 0")) == R::WS_LOAD_RANGE); // S_W over 250 km
    CHECK(decode(with_crc("MX5WS 1 1000000 10 0 0")) == R::WS_LOAD_RANGE);            // S_G without S_W
    CHECK(decode(with_crc("MX5WS 1 1000000 99999999999999999999 100000 0")) == R::WS_LOAD_CORRUPT);
    // Failure leaves the outputs as they were.
    d = state(5, 6, 7); w = 8;
    CHECK(decode(with_crc("MX5WS 1 1031000 100000 100000 0"), &d, &w) == R::WS_LOAD_RANGE && same(d, state(5, 6, 7)) && w == 8);
    RESULT("encode_decode_roundtrip\n");
}

// load_at with a fresh state that would show if it were left unset.
R::WheelScaleLoad load_at(const std::string& dir, N::WheelScaleState* s, uint32_t* w) {
    *s = state(-1, -1, -1); *w = 77;
    return R::wheel_scale_load_at(dir.c_str(), s, w);
}

void load_cases() {
    const std::string root = temp_dir(), dir = root + "/logs", path = dir + "/" + R::WHEEL_SCALE_STORE_NAME;
    CHECK(!mkdir(dir.c_str(), 0700));
    const std::string good = "MX5WS 1 1004000 100400 100000 3 1ef1fae5\n";
    N::WheelScaleState s; uint32_t w;
    CHECK(load_at(dir, &s, &w) == R::WS_LOAD_MISSING && initial(s) && w == 0);
    CHECK(!mkdir(path.c_str(), 0700));
    CHECK(load_at(dir, &s, &w) == R::WS_LOAD_UNREADABLE && initial(s) && w == 0);
    CHECK(!rmdir(path.c_str()));
    // Never followed: a link to a good store.
    write_file(root + "/elsewhere", good);
    CHECK(!symlink((root + "/elsewhere").c_str(), path.c_str()));
    CHECK(load_at(dir, &s, &w) == R::WS_LOAD_UNREADABLE && initial(s) && w == 0);
    CHECK(!unlink(path.c_str()) && !unlink((root + "/elsewhere").c_str()));
    std::string flipped = good; flipped[12] = '5';                      // k_ppm 1004000 -> 1004500
    struct Case { std::string data; R::WheelScaleLoad load; } cases[] = {
        {flipped, R::WS_LOAD_CORRUPT},
        {"MX5WS 1 1031000 100000 100000 0 d46ac2dc\n", R::WS_LOAD_RANGE},   // a valid CRC (python3 zlib.crc32)
        {"MX5WS 1 1000000 106000 100000 0 6af6a4a4\n", R::WS_LOAD_RANGE},   // sg/sw 1.06
        {good + good, R::WS_LOAD_CORRUPT},
        {std::string(), R::WS_LOAD_CORRUPT},
        {std::string(4096, 'x'), R::WS_LOAD_CORRUPT}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        write_file(path, cases[i].data);
        const R::WheelScaleLoad got = load_at(dir, &s, &w);
        if (got != cases[i].load) fprintf(stderr, "  case %u: %s\n", unsigned(i), R::wheel_scale_load_name(got));
        CHECK(got == cases[i].load && initial(s) && w == 0);
    }
    write_file(path, good);
    CHECK(load_at(dir, &s, &w) == R::WS_LOAD_OK && same(s, state(10040, 10000, 1.004)) && w == 3);
    // wheel_scale_load reads <root>/logs.
    s = state(-1, -1, -1); w = 0;
    CHECK(R::wheel_scale_load(root.c_str(), &s, &w) == R::WS_LOAD_OK && same(s, state(10040, 10000, 1.004)) && w == 3);
    CHECK(R::wheel_scale_load((root + "/none").c_str(), &s, &w) == R::WS_LOAD_MISSING && initial(s) && w == 0);
    const std::string long_root(600, 'r');
    CHECK(R::wheel_scale_load(long_root.c_str(), &s, &w) == R::WS_LOAD_UNREADABLE && initial(s) && w == 0);
    CHECK(R::wheel_scale_load_at(0, &s, &w) == R::WS_LOAD_UNREADABLE && initial(s) && w == 0);
    CHECK(!strcmp(R::wheel_scale_load_name(R::WS_LOAD_OK), "ok"));
    CHECK(!strcmp(R::wheel_scale_load_name(R::WS_LOAD_MISSING), "missing"));
    CHECK(!strcmp(R::wheel_scale_load_name(R::WS_LOAD_UNREADABLE), "unreadable"));
    CHECK(!strcmp(R::wheel_scale_load_name(R::WS_LOAD_CORRUPT), "corrupt"));
    CHECK(!strcmp(R::wheel_scale_load_name(R::WS_LOAD_RANGE), "range"));
    CHECK(!strcmp(R::wheel_scale_load_name(R::WheelScaleLoad(7)), "unknown"));
    remove_dir(root);
    RESULT("load_cases\n");
}

int refuse_rename(void*, int step) { return step == R::G3_STEP_RENAME ? R::G3_IO_CANCELLED : R::G3_IO_OK; }

void atomic_write() {
    const std::string dir = temp_dir(), path = dir + "/" + R::WHEEL_SCALE_STORE_NAME;
    const std::string a = encode(state(10040, 10000, 1.004), 3), b = encode(state(10050, 10000, 1.005), 4);
    R::G3IoResult r = R::wheel_scale_write_io(dir.c_str(), a.data(), a.size(), false);
    CHECK(r.stage == R::G3_IO_OK && read_file(path) == a && only_store(dir));
    r = R::wheel_scale_write_io(dir.c_str(), b.data(), b.size(), true);
    CHECK(r.stage == R::G3_IO_OK && read_file(path) == b && only_store(dir));
    // A step gate that refuses the rename: the old file byte for byte, no temporary file.
    const std::string c = encode(state(10060, 10000, 1.006), 5);
    r = R::g3_write_atomic_at(dir.c_str(), R::WHEEL_SCALE_STORE_NAME, R::WHEEL_SCALE_STORE_TEMP, c.data(), c.size(),
                              refuse_rename, 0, 0, true);
    CHECK(r.stage == R::G3_IO_CANCELLED && r.step == R::G3_STEP_RENAME && read_file(path) == b && only_store(dir));
    CHECK(R::wheel_scale_write_io(0, a.data(), a.size(), false).stage == R::G3_IO_PATH);
    CHECK(R::wheel_scale_write_io(dir.c_str(), a.data(), 0, false).stage == R::G3_IO_PATH);
    CHECK(read_file(path) == b && only_store(dir));
    remove_dir(dir);
    RESULT("atomic_write\n");
}

unsigned fsyncs;
void count_fsync() { ++fsyncs; }

void mailbox_target() {
    const std::string dir = temp_dir(), path = dir + "/" + R::WHEEL_SCALE_STORE_NAME;
    static R::G3Mailbox m;
    CHECK(R::g3_mailbox_init(m, dir.c_str(), count_fsync));
    const std::string a = encode(state(10040, 10000, 1.004), 3), b = encode(state(10050, 10000, 1.005), 4);
    const uint32_t seq = R::WHEEL_SCALE_SEQ_BIT | 1;
    // The keeper's seqs stay apart from the G3 ones in the shared result slot:
    // G3 records count up from 1, its tokens up from G3_TOKEN_SEQ_BASE.
    CHECK(R::WHEEL_SCALE_SEQ_BIT > R::G3_TOKEN_SEQ_BASE && R::WHEEL_SCALE_SEQ_BIT - R::G3_TOKEN_SEQ_BASE >= 0x40000000u);
    // Target 3 does not exist: refused, the mailbox stays idle.
    CHECK(!R::g3_mailbox_post(m, a.data(), a.size(), seq, 1, 10 * S, false, 3) && R::g3_mailbox_idle(m));
    CHECK(R::g3_mailbox_post(m, a.data(), a.size(), seq, 1, 10 * S, false, R::G3_TARGET_WHEEL_SCALE));
    CHECK(!R::g3_mailbox_idle(m) && R::g3_mailbox_run_once(m, 10 * S) && R::g3_mailbox_idle(m));
    R::G3IoResult r;
    CHECK(R::g3_mailbox_result(m, seq, 1, &r) && r.stage == R::G3_IO_OK);
    // wheel-scale.v1 written, g3-heading.v1 not; without the fsync step.
    CHECK(read_file(path) == a && only_store(dir) && fsyncs == 0);
    // sync: the fsync step runs (the test hook sits inside it).
    CHECK(R::g3_mailbox_post(m, b.data(), b.size(), seq + 1, 1, 20 * S, true, R::G3_TARGET_WHEEL_SCALE));
    CHECK(R::g3_mailbox_run_once(m, 20 * S));
    CHECK(R::g3_mailbox_result(m, seq + 1, 1, &r) && r.stage == R::G3_IO_OK);
    CHECK(read_file(path) == b && only_store(dir) && fsyncs == 1);
    remove_dir(dir);
    RESULT("mailbox_target\n");
}

// Review round 1 (Task 13): a request in flight is cancelled when its own
// rule fails before the store thread writes it. The worker calls cancel()
// every turn a request is in flight; the store thread's gate then refuses
// the write, and the value stays dirty for the next qualifying stop.
void cancel_on_move() {
    const std::string dir = temp_dir(), path = dir + "/" + R::WHEEL_SCALE_STORE_NAME;
    static R::G3Mailbox m;
    CHECK(R::g3_mailbox_init(m, dir.c_str(), 0));
    const N::WheelScaleState A = state(10040, 10000, 1.004), B = state(10050, 10000, 1.005);
    Journal j; N::WheelScale ws; R::WheelScaleKeeper keeper;
    ws.begin(A); ws.adopt(B);
    keeper.begin(j, true, R::WS_LOAD_OK, A, 3);
    char line[R::WHEEL_SCALE_LINE_MAX]; size_t n = 0; uint32_t seq = 0, stored = 0; bool sync = false;
    R::G3IoResult r;
    // Stopped from 1 s; at 6 s (5 s stopped) the request, posted.
    for (uint64_t t = S; t <= 6 * S; t += 50 * MS) ws.wheel(t, 0, 0, 0, 1);
    CHECK(keeper.take_request(6 * S, ws, R::g3_mailbox_idle(m), false, 0, line, sizeof line, &n, &seq, &sync) && !sync);
    CHECK(R::g3_mailbox_post(m, line, n, seq, 1, 6 * S, sync, R::G3_TARGET_WHEEL_SCALE));
    // Still standing: no cancel.
    const uint32_t gen = m.cancel_gen.load();
    CHECK(!keeper.cancel(6 * S, ws, 0, m) && m.cancel_gen.load() == gen);
    // 1 m/s 50 ms later: cancelled, before the store thread runs 40 ms after that.
    ws.wheel(6050 * MS, 1, 1, 1, 1);
    const char* why = keeper.cancel(6050 * MS, ws, 0, m);
    CHECK(why && !strcmp(why, "not_still") && m.cancel_gen.load() != gen);
    CHECK(R::g3_mailbox_run_once(m, 6090 * MS) && R::g3_mailbox_result(m, seq, 1, &r));
    CHECK(r.stage == R::G3_IO_CANCELLED && r.step == R::G3_STEP_OPEN && names(dir).empty());
    CHECK(!keeper.result(j, 6100 * MS, seq, r, &stored) && ws.dirty() && keeper.failures() == 0 && keeper.writes() == 3);
    CHECK(j.lines.back().find("\"stage\":\"cancelled\",\"step\":\"open\"") != std::string::npos &&
          j.lines.back().find("\"why\":\"not_still\"}") != std::string::npos);
    // Driving: no request.
    uint64_t t = 6100 * MS;
    unsigned got = 0;
    for (; t <= 20 * S; t += 50 * MS) {
        ws.wheel(t, 10, 10, 10, 1);
        got += keeper.take_request(t, ws, R::g3_mailbox_idle(m), false, 0, line, sizeof line, &n, &seq, &sync);
    }
    CHECK(got == 0);
    // The next stop: written 5 s after it began, the worker's cancel() at every turn.
    const uint64_t stop = t;
    bool posted = false;
    for (; t <= stop + 10 * S && !posted; t += 50 * MS) {
        ws.wheel(t, 0, 0, 0, 1);
        posted = keeper.take_request(t, ws, R::g3_mailbox_idle(m), false, 0, line, sizeof line, &n, &seq, &sync);
        if (posted) CHECK(R::g3_mailbox_post(m, line, n, seq, 1, t, sync, R::G3_TARGET_WHEEL_SCALE));
    }
    t -= 50 * MS;
    CHECK(posted && !sync && t == stop + 5 * S);
    CHECK(!keeper.cancel(t, ws, 0, m) && R::g3_mailbox_run_once(m, t) && R::g3_mailbox_result(m, seq, 1, &r));
    CHECK(r.stage == R::G3_IO_OK && keeper.result(j, t, seq, r, &stored));
    ws.stored(stored);
    CHECK(read_file(path) == encode(B, 4) && only_store(dir) && !ws.dirty() && keeper.writes() == 4);
    // The fsync rewrite at 60 s of the same stop; the G3 I/O block (not
    // strict, as the G3 cancel) cancels it too, and its reason is the row's.
    posted = false;
    for (t += 50 * MS; t <= stop + 70 * S && !posted; t += 50 * MS) {
        ws.wheel(t, 0, 0, 0, 1);
        CHECK(!keeper.cancel(t, ws, 0, m));
        posted = keeper.take_request(t, ws, R::g3_mailbox_idle(m), false, 0, line, sizeof line, &n, &seq, &sync);
        if (posted) CHECK(R::g3_mailbox_post(m, line, n, seq, 1, t, sync, R::G3_TARGET_WHEEL_SCALE));
    }
    t -= 50 * MS;
    CHECK(posted && sync && t == stop + 60 * S);
    why = keeper.cancel(t, ws, "journal_draining", m);
    CHECK(why && !strcmp(why, "journal_draining"));
    CHECK(R::g3_mailbox_run_once(m, t) && R::g3_mailbox_result(m, seq, 1, &r) && r.stage == R::G3_IO_CANCELLED);
    CHECK(!keeper.result(j, t, seq, r, &stored) && keeper.failures() == 0);
    CHECK(read_file(path) == encode(B, 4) && only_store(dir));
    CHECK(j.lines.back().find("\"why\":\"journal_draining\"}") != std::string::npos);
    CHECK(keeper.dropped_rows() == 0);
    remove_dir(dir);
    RESULT("cancel_on_move\n");
}

// A scripted WheelScale and the worker's keeper calls: one 10 Hz wheel
// sample per tick, then take_request at the same time.
struct Bench {
    N::WheelScale ws; R::WheelScaleKeeper keeper; Journal j;
    uint64_t t; unsigned k;   // k: ticks at zero since the stop began (k * 100 ms stopped)
    char line[R::WHEEL_SCALE_LINE_MAX]; size_t n; uint32_t seq; bool sync;
    bool idle, g3; const char* block;
    explicit Bench(bool on = true, const N::WheelScaleState& s = N::wheel_scale_initial(), uint32_t writes = 0)
        : t(100 * S), k(0), n(0), seq(0), sync(false), idle(true), g3(false), block(0) {
        ws.begin(s);
        keeper.begin(j, on, R::WS_LOAD_OK, s, writes);
    }
    bool tick(double v) {
        ws.wheel(t, v, v, v, 1);
        k = v == 0 ? k + 1 : 0;
        const bool got = keeper.take_request(t, ws, idle, g3, block, line, sizeof line, &n, &seq, &sync);
        t += 100 * MS;
        return got;
    }
    std::string request() const { return std::string(line, n); }
    // Moving at 20 m/s for d; the requests taken.
    unsigned moving(uint64_t d) { unsigned got = 0; for (uint64_t end = t + d; t < end;) got += tick(20.0); return got; }
    // Stopped for d more (ticks at t .. t + d - 100 ms); the requests taken.
    unsigned still_for(uint64_t d) { unsigned got = 0; for (uint64_t end = t + d; t < end;) got += tick(0.0); return got; }
    // Stopped until the next tick would be the one at stop_ns; the requests taken.
    unsigned stopped_until(uint64_t stop_ns) { unsigned got = 0; while (k * 100 * MS < stop_ns) got += tick(0.0); return got; }
    // The store thread's answer to the request in flight (the worker then calls stored()).
    bool answer(int stage, int err = 0, int step = R::G3_STEP_NONE, uint64_t at = 0) {
        const R::G3IoResult r = {stage, err, 1000, step, t, t};
        uint32_t stored = 0xFFFFFFFFu;
        const bool ok = keeper.result(j, at ? at : t, seq, r, &stored);
        if (ok) ws.stored(stored);
        return ok;
    }
};

void keeper_policy() {
    const N::WheelScaleState A = state(10040, 10000, 1.004), B = state(10050, 10000, 1.005),
                             C = state(10060, 10000, 1.006), D = state(10030, 10000, 1.003);
    const uint32_t BIT = R::WHEEL_SCALE_SEQ_BIT;
    Bench b; uint32_t s = 0;
    CHECK(b.j.lines.size() == 1);   // the start row
    // Dirty, but moving: nothing.
    b.ws.adopt(A);
    CHECK(b.ws.dirty() && b.moving(30 * S) == 0);
    // Stopped 4.9 s: nothing; at 5.0 s one request, without the fsync.
    CHECK(b.stopped_until(5 * S) == 0);
    CHECK(b.tick(0) && !b.sync && b.seq == (BIT | 1) && b.request() == encode(A, 1));
    CHECK(b.keeper.in_flight(&s) && s == b.seq);
    CHECK(b.stopped_until(6 * S) == 0);   // one in flight: nothing more
    CHECK(b.answer(R::G3_IO_OK) && b.keeper.writes() == 1 && !b.ws.dirty() && !b.keeper.in_flight(&s));
    // The rest of the stop: nothing, even when there is something new ...
    b.ws.adopt(B);
    CHECK(b.stopped_until(60 * S) == 0);
    // ... until the stop reaches 60 s: one rewrite, with the fsync, of the current state.
    CHECK(b.tick(0) && b.sync && b.seq == (BIT | 2) && b.request() == encode(B, 2));
    CHECK(b.answer(R::G3_IO_OK) && b.keeper.writes() == 2 && !b.ws.dirty());
    CHECK(b.stopped_until(300 * S) == 0);   // synced: nothing more
    // Not dirty: a new stop writes nothing, also past 60 s.
    CHECK(b.moving(10 * S) == 0 && b.stopped_until(70 * S) == 0);
    // A write without the fsync, then the car leaves before 60 s: the fsync
    // rewrite belongs to that stop only.
    b.ws.adopt(D);
    CHECK(b.moving(10 * S) == 0 && b.stopped_until(5 * S) == 0);
    CHECK(b.tick(0) && !b.sync && b.answer(R::G3_IO_OK) && b.keeper.writes() == 3);
    CHECK(b.stopped_until(30 * S) == 0 && b.moving(10 * S) == 0 && b.stopped_until(300 * S) == 0);
    // A new stop with something new: a new first write, without the fsync.
    b.ws.adopt(C);
    CHECK(b.moving(10 * S) == 0 && b.stopped_until(5 * S) == 0);
    b.g3 = true; CHECK(!b.tick(0)); b.g3 = false;                 // a G3 write in flight
    b.block = "writer_lag"; CHECK(!b.tick(0)); b.block = 0;       // the G3 I/O block
    b.idle = false; CHECK(!b.tick(0)); b.idle = true;             // the mailbox busy
    CHECK(b.tick(0) && !b.sync && b.seq == (BIT | 4) && b.request() == encode(C, 4));
    // The mailbox refused it: nothing in flight, asked again at the next turn.
    b.keeper.post_failed();
    CHECK(!b.keeper.in_flight(&s) && b.keeper.failures() == 0);
    CHECK(b.tick(0) && !b.sync && b.seq == (BIT | 5) && b.request() == encode(C, 4));
    // A result for another request changes nothing.
    const R::G3IoResult ok = {R::G3_IO_OK, 0, 0, R::G3_STEP_NONE, 0, 0};
    uint32_t stored = 0;
    CHECK(!b.keeper.result(b.j, b.t, 7, ok, &stored) && b.keeper.in_flight(&s) && s == (BIT | 5));
    CHECK(b.answer(R::G3_IO_OK) && b.keeper.writes() == 4 && !b.ws.dirty());
    CHECK(b.j.count("\"result\":\"written\"") == 4);
    // Three failed writes in this worker, not necessarily in a row: one
    // store_off row, then no request ever again. A stale or cancelled write
    // is not a failure: the stop asks again. After any result that is not a
    // success the next request waits G3_WRITE_MIN_NS (5 s) from that result.
    b.ws.adopt(D);
    CHECK(b.moving(10 * S) == 0 && b.stopped_until(5 * S) == 0);
    CHECK(b.tick(0) && !b.answer(R::G3_IO_OPEN, EACCES) && b.keeper.failures() == 1);
    const uint64_t failed_at = b.t;   // answer() reports at b.t
    CHECK(b.still_for(4900 * MS) == 0 && b.t == failed_at + 4900 * MS);
    CHECK(!b.tick(0));                                                    // +4.9 s: nothing
    CHECK(b.t == failed_at + 5 * S && b.ws.dirty() && b.tick(0) && !b.sync && b.request() == encode(D, 5));   // +5.0 s
    CHECK(!b.answer(R::G3_IO_STALE) && b.keeper.failures() == 1);
    CHECK(b.still_for(R::G3_WRITE_MIN_NS) == 0 && b.tick(0));
    CHECK(!b.answer(R::G3_IO_CANCELLED, 0, R::G3_STEP_FSYNC) && b.keeper.failures() == 1);
    CHECK(b.still_for(R::G3_WRITE_MIN_NS) == 0);
    CHECK(b.tick(0) && b.request() == encode(D, 5) && b.answer(R::G3_IO_OK) && b.keeper.writes() == 5);
    CHECK(b.keeper.failures() == 1);
    b.ws.adopt(A);
    CHECK(b.moving(10 * S) == 0 && b.stopped_until(5 * S) == 0);
    for (unsigned f = 2; f <= R::WHEEL_SCALE_FAILURES_MAX; ++f) {
        if (f > 2) CHECK(b.still_for(R::G3_WRITE_MIN_NS) == 0);           // 5 s after the last failure
        CHECK(b.tick(0) && !b.sync && b.request() == encode(A, 6));
        CHECK(!b.answer(R::G3_IO_RENAME, EXDEV) && b.keeper.failures() == f && b.keeper.writes() == 5);
        CHECK(b.j.count("\"event\":\"store_off\"") == (f == R::WHEEL_SCALE_FAILURES_MAX ? 1u : 0u));
    }
    CHECK(b.ws.dirty() && b.stopped_until(300 * S) == 0);
    b.ws.adopt(B);
    CHECK(b.moving(10 * S) == 0 && b.stopped_until(300 * S) == 0);
    CHECK(b.j.count("\"result\":\"failed\"") == 5 && b.j.count("\"result\":\"written\"") == 5);
    CHECK(b.j.lines.back() == "{\"kind\":\"wheel_scale\",\"event\":\"store_off\",\"failures\":3}");
    CHECK(b.keeper.dropped_rows() == 0 && !b.j.failed);
    // Stopped (capture stop or worker exit): no request again, no failure counted.
    Bench st;
    st.ws.adopt(A);
    CHECK(st.moving(S) == 0 && st.stopped_until(5 * S) == 0 && st.tick(0));
    CHECK(!st.answer(R::G3_IO_STOPPED) && st.keeper.failures() == 0 && st.stopped_until(300 * S) == 0);
    CHECK(st.j.count("\"event\":\"store_off\"") == 0 && st.j.count("\"stage\":\"stopped\"") == 1);
    // Off: no request and no row at all.
    Bench off(false);
    off.ws.adopt(A);
    CHECK(off.moving(10 * S) == 0 && off.stopped_until(300 * S) == 0 && off.j.lines.empty());
    RESULT("keeper_policy\n");
}

// A straight road north at 20 m/s: 10 Hz wheels and a timed fix each
// second, so every pair is accepted and 1 km blocks close (r = 1).
struct Road {
    N::WheelScale& ws; uint64_t t, utc; double lat;
    explicit Road(N::WheelScale& w) : ws(w), t(100 * S), utc(1765400000), lat(37.5) { second(); }
    void second() {
        for (int i = 0; i < 10; ++i) { t += 100 * MS; ws.wheel(t, 20.0, 20.0, 20.0, 1); }
        const double a = 6378137.0, f = 1 / 298.257223563, e2 = f * (2 - f), sp = sin(lat * PI / 180);
        lat += 20.0 / (a * (1 - e2) / pow(1 - e2 * sp * sp, 1.5)) * 180 / PI;
        const N::WheelScaleFix fix = {t, ++utc, true, true, true, true, 2, lat, 127.0, 0.0, 72.0, 0.8};
        ws.fix(fix, [](uint64_t, uint64_t, double* deg) { *deg = 0; return true; });
    }
    void blocks(uint32_t n) { for (const uint32_t end = ws.report_seq() + n; ws.report_seq() < end;) second(); }
};

void block_rows() {
    N::WheelScale ws; Road road(ws);
    Journal j; R::WheelScaleKeeper keeper;
    keeper.begin(j, true, R::WS_LOAD_MISSING, N::wheel_scale_initial(), 0);
    j.lines.clear();
    keeper.block_rows(j, ws);
    CHECK(j.lines.empty());
    road.blocks(1);
    keeper.block_rows(j, ws);
    N::WheelScaleReport rep = N::WheelScaleReport();
    CHECK(ws.report(1, &rep) && rep.result == N::WS_MERGED && j.lines.size() == 1);
    Journal one; R::WheelScaleKeeper other;
    other.block_row(one, rep, 0);
    CHECK(one.lines.size() == 1 && j.lines.size() == 1 && j.lines[0] == one.lines[0] &&
          j.lines[0].find("\"seq\":1,") != std::string::npos);
    keeper.block_rows(j, ws);
    CHECK(j.lines.size() == 1);   // written once
    // Six more blocks before the next call: the ring keeps the last four; the
    // first row written says how many were lost before it.
    road.blocks(6);
    keeper.block_rows(j, ws);
    CHECK(j.lines.size() == 5);
    j.lines.resize(5);   // a failed count above stays failed; the indexing below stays in bounds
    for (uint32_t seq = 4; seq <= 7; ++seq) {
        Journal e; CHECK(ws.report(seq, &rep)); other.block_row(e, rep, seq == 4 ? 2 : 0);
        CHECK(j.lines[seq - 3] == e.lines[0]);
    }
    CHECK(j.lines[1].find("\"lost\":2}") != std::string::npos && j.lines[2].find("\"lost\":0}") != std::string::npos);
    keeper.block_rows(j, ws);
    CHECK(j.lines.size() == 5);
    // Off: no rows.
    Journal none; R::WheelScaleKeeper off;
    off.begin(none, false, R::WS_LOAD_MISSING, N::wheel_scale_initial(), 0);
    off.block_rows(none, ws);
    CHECK(none.lines.empty() && keeper.dropped_rows() == 0);
    RESULT("block_rows\n");
}

std::string ns_text(uint64_t t) { char s[32]; snprintf(s, sizeof s, "%llu", (unsigned long long)t); return s; }

void rows() {
    // start, byte for byte.
    {
        Journal j; R::WheelScaleKeeper k;
        k.begin(j, true, R::WS_LOAD_OK, state(10040, 10000, 1.004), 3);
        CHECK(j.lines.size() == 1 && j.lines[0] == "{\"kind\":\"wheel_scale\",\"event\":\"start\",\"on\":true,\"load\":\"ok\","
                                                  "\"k\":1.004000,\"sg_m\":10040.0,\"sw_m\":10000.0,\"writes\":3}");
        Journal off; k.begin(off, false, R::WS_LOAD_OK, state(10040, 10000, 1.004), 3);
        CHECK(off.lines.empty());
    }
    // block.
    N::WheelScaleReport rep;
    memset(&rep, 0, sizeof rep);
    rep.seq = 1; rep.result = N::WS_MERGED; rep.r = 1.00512; rep.g_m = 1005.12; rep.w_m = 1000.0;
    rep.state = state(10045.62, 10004.93, 1.00412); rep.boot_g_m = 5025.6; rep.boot_w_m = 5000.0;
    rep.counts.accepted = 50; rep.counts.untimed = 2;
    for (unsigned g = 0; g < N::WS_GATE_COUNT; ++g) rep.counts.gate[g] = g + 1;
    rep.counts.accepted_w_m = 5000.04; rep.t_ns = 123456789;
    {
        Journal j; R::WheelScaleKeeper k;
        k.block_row(j, rep, 0);
        CHECK(j.lines.size() == 1 && j.lines[0] ==
              "{\"kind\":\"wheel_scale\",\"event\":\"block\",\"seq\":1,\"t_ns\":123456789,\"result\":\"merged\","
              "\"r\":1.00512,\"g_m\":1005.1,\"w_m\":1000.0,\"k\":1.004120,\"sg_m\":10045.6,\"sw_m\":10004.9,"
              "\"boot_m\":[5025.6,5000.0],\"pairs\":[50,2,1,2,3,4,5,6,7,8,9,10],\"acc_m\":5000.0,\"lost\":0}");
    }
    // store: written, then a refused rename.
    {
        Bench b(true, state(10040, 10000, 1.004), 3);
        b.ws.adopt(state(10050, 10000, 1.005));
        CHECK(b.moving(S) == 0 && b.stopped_until(5 * S) == 0 && b.tick(0));
        CHECK(b.answer(R::G3_IO_OK));
        CHECK(b.j.lines.back() == "{\"kind\":\"wheel_scale\",\"event\":\"store\",\"t_ns\":" + ns_text(b.t) +
                                  ",\"result\":\"written\",\"stage\":\"ok\",\"step\":\"none\",\"errno\":0,\"sync\":0,"
                                  "\"k\":1.005000,\"sw_m\":10000.0,\"writes\":4}");
        CHECK(b.stopped_until(60 * S) == 0 && b.tick(0) && b.sync);
        CHECK(!b.answer(R::G3_IO_CANCELLED, 0, R::G3_STEP_RENAME));
        CHECK(b.j.lines.back() == "{\"kind\":\"wheel_scale\",\"event\":\"store\",\"t_ns\":" + ns_text(b.t) +
                                  ",\"result\":\"failed\",\"stage\":\"cancelled\",\"step\":\"rename\",\"errno\":0,\"sync\":1,"
                                  "\"k\":1.005000,\"sw_m\":10000.0,\"writes\":4,\"why\":\"unknown\"}");
    }
    // The largest values: every row fits its 512-byte buffer (none dropped).
    std::vector<std::string> largest;
    {
        Journal j; R::WheelScaleKeeper k;
        k.begin(j, true, R::WS_LOAD_UNREADABLE, state(262500, 250000, 1.03), 0xFFFFFFFFu);
        N::WheelScaleReport big = rep;
        big.seq = 0xFFFFFFFFu; big.result = N::WS_DROPPED_SCREEN; big.r = 1.05; big.t_ns = UINT64_MAX;
        big.g_m = big.w_m = big.boot_g_m = big.boot_w_m = big.counts.accepted_w_m = 999999999.9;
        big.state = state(262500, 250000, 1.03);
        big.counts.accepted = big.counts.untimed = 0xFFFFFFFFu;
        for (unsigned g = 0; g < N::WS_GATE_COUNT; ++g) big.counts.gate[g] = 0xFFFFFFFFu;
        k.block_row(j, big, 0xFFFFFFFFu);
        CHECK(k.dropped_rows() == 0 && j.lines.size() == 2);
        largest.insert(largest.end(), j.lines.begin(), j.lines.end());
        Bench b(true, state(262500, 250000, 1.03), 0xFFFFFFFEu);
        b.ws.adopt(state(262500, 250000, 1.03));
        CHECK(b.moving(S) == 0 && b.stopped_until(5 * S) == 0 && b.tick(0));
        CHECK(b.answer(R::G3_IO_OK, 0, R::G3_STEP_NONE, UINT64_MAX));
        b.ws.adopt(state(262500, 250000, 1.03));
        CHECK(b.moving(S) == 0);
        b.stopped_until(5 * S);
        for (unsigned f = 1; f <= R::WHEEL_SCALE_FAILURES_MAX; ++f) {
            if (f > 1) CHECK(b.still_for(R::G3_WRITE_MIN_NS) == 0);
            CHECK(b.tick(0) && !b.answer(99, INT_MIN, 99, f == R::WHEEL_SCALE_FAILURES_MAX ? UINT64_MAX : 0));
        }
        CHECK(b.keeper.dropped_rows() == 0 && b.j.lines.size() == 6);
        b.j.lines.resize(6);   // as in block_rows: the indexing below stays in bounds
        largest.push_back(b.j.lines[1]);      // written
        largest.push_back(b.j.lines[4]);      // failed (the last of three)
        largest.push_back(b.j.lines[5]);      // store_off
        CHECK(b.j.lines[1].find("\"writes\":4294967295}") != std::string::npos);
        CHECK(b.j.lines[4].find("\"stage\":\"unknown\",\"step\":\"unknown\",\"errno\":-2147483648") != std::string::npos);
    }
    // An oversized row (g_m 1e300 prints 301 digits) is dropped and counted;
    // the journal is not failed.
    {
        Journal j; R::WheelScaleKeeper k;
        N::WheelScaleReport huge = rep; huge.g_m = 1e300;
        k.block_row(j, huge, 0);
        CHECK(k.dropped_rows() == 1 && j.lines.empty() && !j.failed);
    }
    CHECK(largest.size() == 5);
    for (size_t i = 0; i < largest.size(); ++i) {
        if (largest[i].size() >= 512) fprintf(stderr, "  %u bytes: %s\n", unsigned(largest[i].size()), largest[i].c_str());
        CHECK(largest[i].size() < 512);
        if (dump) printf("%s\n", largest[i].c_str());
    }
    RESULT("rows\n");
}
}  // namespace

int main(int argc, char** argv) {
    static const struct { const char* name; void (*run)(); } all[] = {
        {"encode_decode_roundtrip", encode_decode_roundtrip}, {"load_cases", load_cases},
        {"atomic_write", atomic_write}, {"mailbox_target", mailbox_target}, {"cancel_on_move", cancel_on_move},
        {"keeper_policy", keeper_policy},
        {"block_rows", block_rows}, {"rows", rows}};
    if (argc == 2 && !strcmp(argv[1], "--dump")) {
        dump = true; results = stderr;
        rows();
    } else {
        // No argument: every scenario; otherwise the named ones, in the given order.
        for (int a = 1; a < argc || a == 1; ++a)
            for (size_t k = 0; k < sizeof all / sizeof all[0]; ++k)
                if (argc == 1 || !strcmp(argv[a], all[k].name)) all[k].run();
    }
    if (failures) { fprintf(stderr, "%d check(s) failed\n", failures); return 1; }
    return 0;
}
