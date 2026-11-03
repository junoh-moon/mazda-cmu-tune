/*
 * cmu-tune meters daemon (CMU, ARMv7, glibc of firmware 74.00.324; also builds on a host for tests).
 *
 * Reads vehicle values from the stock SMDB shared memory "vdm_vdt_current_data" and serves them to
 * the dashboard page (Opera) over a WebSocket on 127.0.0.1.
 *
 * Battery voltage is not in the SMDB: it is listened to on the service D-Bus (see "battery voltage").
 *
 * Safety rules (see PHASE2_KO.md):
 *   - The SMDB is only mapped read-only. Its POSIX semaphore is never opened or taken: a reader that
 *     dies while holding it blocks the VDT writer and the Service Manager resets the unit (mazda-aa-dr
 *     field trial 2026-10-04). Aligned 32-bit reads cannot tear on ARM; values from one tick are not
 *     guaranteed to come from one writer update, which is fine for a display.
 *   - No fork/exec, no other process is signalled, nothing is written outside our own log and state.
 *   - For the first 60 s after start (the boot) the daemon reads nothing without a page. After that it
 *     samples the SMDB without a page too (TRACE history, learning); frames, D-Bus and flash writes
 *     stay page-only, apart from the 2-minute log and a changed state file.
 *
 * SMDB layout (checked in the firmware VM with the stock smdb-write, PHASE2_KO.md):
 *   u32 total_size, u32 entry_count, u32, u32, then entry_count records of
 *   { u32 name_offset, u32 size, u32 type (1 = int, 3 = binary), u32 data_offset }.
 * Entries are looked up by name; nothing depends on fixed offsets.
 *
 * Usage: cmumetersd [--shm PATH] [--port N] [--log PATH] [--state PATH] [--pid PATH] [--dbus SOCKET] [--idle-after-ms N]
 *                   [--period-ms N]
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS 3
#define RX_MAX 2048
#define TX_MAX 8192        /* fits the TRACE history message (about 2.5 KB) and frames behind it */
#define LOG_MAX_BYTES 65536

/* ---------- small utilities ---------- */

static const char *g_log_path = "/data_persist/cmu-tune/logs/meters.txt";
static const char *g_pid_path = "/tmp/cmumetersd.pid";
static const char *g_state_path = "/data_persist/cmu-tune/meters-state.txt";   /* outside meters/, which an update replaces */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

/* mkdir -p of the folder that holds path (our own files only) */
static void mkdir_parent(const char *path)
{
    char d[512];
    size_t i, n = strlen(path);
    if (n >= sizeof d) return;
    memcpy(d, path, n + 1);
    for (i = n; i > 0 && d[i] != '/'; i--) ;
    if (i == 0) return;
    d[i] = 0;
    for (i = 1; d[i]; i++)
        if (d[i] == '/') { d[i] = 0; mkdir(d, 0755); d[i] = '/'; }
    mkdir(d, 0755);
}

static void logf_(const char *fmt, ...)
{
    struct stat st;
    FILE *f;
    va_list ap;
    if (stat(g_log_path, &st) == 0 && st.st_size > LOG_MAX_BYTES) {
        char old[512];
        snprintf(old, sizeof old, "%s.1", g_log_path);
        rename(g_log_path, old);   /* keep one previous file */
    }
    f = fopen(g_log_path, "a");
    if (!f) return;
    fprintf(f, "%llu ", (unsigned long long)now_ms());
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* ---------- SHA-1 and base64 (WebSocket handshake only) ---------- */

typedef struct { uint32_t h[5]; uint64_t len; unsigned char buf[64]; unsigned n; } sha1_t;

static uint32_t rol(uint32_t v, int s) { return (v << s) | (v >> (32 - s)); }

static void sha1_block(sha1_t *c, const unsigned char *p)
{
    uint32_t w[80], a, b, d, e, f, k, t, cc;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4];
    for (i = 0; i < 80; i++) {
        if (i < 20) { f = (b & cc) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ cc ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDC; }
        else { f = b ^ cc ^ d; k = 0xCA62C1D6; }
        t = rol(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = rol(b, 30); b = a; a = t;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}

static void sha1(const unsigned char *data, size_t len, unsigned char out[20])
{
    sha1_t c = {{0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0}, 0, {0}, 0};
    size_t i;
    uint64_t bits = (uint64_t)len * 8;
    for (i = 0; i < len; i++) {
        c.buf[c.n++] = data[i];
        if (c.n == 64) { sha1_block(&c, c.buf); c.n = 0; }
    }
    c.buf[c.n++] = 0x80;
    if (c.n > 56) { while (c.n < 64) c.buf[c.n++] = 0; sha1_block(&c, c.buf); c.n = 0; }
    while (c.n < 56) c.buf[c.n++] = 0;
    for (i = 0; i < 8; i++) c.buf[56 + i] = (unsigned char)(bits >> (56 - 8 * i));
    sha1_block(&c, c.buf);
    for (i = 0; i < 5; i++) {
        out[4 * i] = (unsigned char)(c.h[i] >> 24); out[4 * i + 1] = (unsigned char)(c.h[i] >> 16);
        out[4 * i + 2] = (unsigned char)(c.h[i] >> 8); out[4 * i + 3] = (unsigned char)c.h[i];
    }
}

static void base64(const unsigned char *in, size_t len, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i, o = 0;
    for (i = 0; i + 2 < len; i += 3) {
        out[o++] = t[in[i] >> 2]; out[o++] = t[((in[i] & 3) << 4) | (in[i + 1] >> 4)];
        out[o++] = t[((in[i + 1] & 15) << 2) | (in[i + 2] >> 6)]; out[o++] = t[in[i + 2] & 63];
    }
    if (i < len) {
        out[o++] = t[in[i] >> 2];
        if (i + 1 < len) { out[o++] = t[((in[i] & 3) << 4) | (in[i + 1] >> 4)]; out[o++] = t[(in[i + 1] & 15) << 2]; }
        else { out[o++] = t[(in[i] & 3) << 4]; out[o++] = '='; }
        out[o++] = '=';
    }
    out[o] = 0;
}

/* ---------- SMDB (read-only, lock-free) ---------- */

enum { F_SPEED, F_RPM, F_YAW, F_THR, F_BRK, F_LONG, F_COOL, F_INTAKE, F_OUTSIDE, F_LAT, F_LONG_QF, F_LAT_QF,
       F_STEER, F_FUEL, F_CLUTCH, F_NEUTRAL, F_LOAD, F_COUNT };   /* from F_STEER on: probe only (logged, not shown) */
static const char *const FIELD_NAMES[F_COUNT] = {
    "VehicleSpeed", "EngineSpeed", "YawRate", "AccelPedalPosition", "BrakePressure",
    "LongitudinalAccelerometer", "EngClnt_Te_Actl", "DR_IntakeAirTemp", "Out-CarTemperature",
    "LateralAcceleration", "LongitudinalAccelerometer_Qf", "LateralAccelaration_Qf",   /* sic: the stock name */
    "SteeringWheel", "FuelGaugePosition", "DR_ClutchSW", "DR_NeutralSW", "EngineLoad"
};

static const char *g_shm_path = "/dev/shm/smdb_vdm_vdt_current_data";
static const unsigned char *g_map;
static size_t g_map_len;
static int32_t g_off[F_COUNT];      /* data offset, -1 = not in this database */
static uint64_t g_next_map_try, g_next_inode_check;
static ino_t g_map_ino;

/* A mapping whose file shrank faults with SIGBUS on access: reads run under this guard and a
 * fault drops the mapping instead of ending the daemon. */
static sigjmp_buf g_bus_jmp;
static volatile sig_atomic_t g_bus_armed;
static void on_bus(int s)
{
    (void)s;
    if (g_bus_armed) siglongjmp(g_bus_jmp, 1);
    signal(SIGBUS, SIG_DFL);
    raise(SIGBUS);
}

static void motion_reset(void);

static void reset_baseline(void);

static void smdb_unmap(void)
{
    motion_reset();   /* another database (or none): speed history from the old one is meaningless */
    reset_baseline(); /* and its first values are a new baseline, not changes */
    if (g_map) munmap((void *)g_map, g_map_len);
    g_map = NULL; g_map_len = 0;
}

static uint32_t rd32(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* Fill in the data offset of every field still unknown (-1). Called while the SIGBUS guard is armed. */
static void discover(const unsigned char *m, uint32_t total, uint32_t count)
{
    uint32_t e;
    int i;
    if (count == 0 || count > 4096 || 16u + 16u * count > total) return;   /* table must fit the mapping */
    for (e = 0; e < count; e++) {
        const unsigned char *r = m + 16 + 16 * e;
        uint32_t no = rd32(r), sz = rd32(r + 4), ty = rd32(r + 8), dof = rd32(r + 12);
        if (no >= total || dof > total || sz > total - dof) continue;
        /* values live after the entry table; while the writer is still building the table a
         * data offset is 0 (filled in last), which would read the header as a value */
        if (dof < 16u + 16u * count) continue;
        if (!memchr(m + no, 0, total - no)) continue;
        if (ty != 1 || sz != 4 || (dof & 3)) continue;
        for (i = 0; i < F_COUNT; i++)
            if (g_off[i] < 0 && strcmp((const char *)(m + no), FIELD_NAMES[i]) == 0) g_off[i] = (int32_t)dof;
    }
}

/* Map and validate the database; on any doubt leave it unmapped (the page then shows --). */
static int smdb_map(void)
{
    struct stat st;
    int fd, i;
    uint32_t total, count;
    const unsigned char *m;
    fd = open(g_shm_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    if (fstat(fd, &st) != 0 || st.st_size < 16 || st.st_size > (1 << 20)) { close(fd); return -1; }
    m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return -1;
    g_bus_armed = 1;
    if (sigsetjmp(g_bus_jmp, 1)) {
        g_bus_armed = 0;
        munmap((void *)m, (size_t)st.st_size);
        return -1;
    }
    total = rd32(m); count = rd32(m + 4);
    if (total != (uint32_t)st.st_size || count == 0 || count > 4096 || 16u + 16u * count > total) {
        g_bus_armed = 0;
        munmap((void *)m, (size_t)st.st_size);
        return -1;
    }
    for (i = 0; i < F_COUNT; i++) g_off[i] = -1;
    discover(m, total, count);
    g_bus_armed = 0;
    /* a database still being filled (or another layout) has no speed or rpm entry yet: retry */
    if (g_off[F_SPEED] < 0 || g_off[F_RPM] < 0) {
        munmap((void *)m, (size_t)st.st_size);
        return -1;
    }
    g_map = m; g_map_len = (size_t)st.st_size; g_map_ino = st.st_ino;
    logf_("smdb mapped size=%u entries=%u speed@%d rpm@%d", total, count, g_off[F_SPEED], g_off[F_RPM]);
    return 0;
}

/* 1 and *v set when the field is present. A database that was removed or re-created (another
 * inode at the path) is dropped and mapped again, so stale memory is never read for long. */
static int smdb_read(int f, int32_t *v)
{
    struct stat st;
    uint64_t t0 = now_ms();
    if (g_map && t0 >= g_next_inode_check) {
        g_next_inode_check = t0 + 2000;
        if (stat(g_shm_path, &st) != 0 || st.st_ino != g_map_ino || (size_t)st.st_size != g_map_len) {
            logf_("smdb changed or gone; re-mapping");
            smdb_unmap();
        } else {
            int i, missing = 0;
            for (i = 0; i < F_COUNT; i++) if (g_off[i] < 0) missing = 1;
            if (missing) {   /* entries written after we mapped: look again */
                g_bus_armed = 1;
                if (sigsetjmp(g_bus_jmp, 1)) { g_bus_armed = 0; smdb_unmap(); }
                else { discover(g_map, (uint32_t)g_map_len, rd32(g_map + 4)); g_bus_armed = 0; }
            }
        }
    }
    if (!g_map) {
        uint64_t t = now_ms();
        if (t < g_next_map_try) return 0;
        g_next_map_try = t + 1000;
        if (smdb_map() != 0) return 0;
    }
    if (g_off[f] < 0) return 0;
    g_bus_armed = 1;
    if (sigsetjmp(g_bus_jmp, 1)) {
        g_bus_armed = 0;
        logf_("smdb read fault (file shrank); re-mapping");
        smdb_unmap();
        return 0;
    }
    *v = *(volatile const int32_t *)(g_map + g_off[f]);
    g_bus_armed = 0;
    return 1;
}

/* ---------- battery voltage from the stock VBS (minimal D-Bus client) ----------
 * The voltage is not in the SMDB. The stock settings service gets it from VBS as
 * com.jci.vbs.settings GCCConfigMgmtID1 type 8 (raw x 0.25 V; this car: about 50 with the engine
 * off, 43 while cranking, 54-56 running). VBS broadcasts the signal GCCConfigMgmtID1Notification
 * (y type, u value): the stock subscription is only a match rule, so listening is enough. The
 * method GetGCCConfigMgmtID1(y type, u userInfo) -> (u, u value, y type) gives the current value;
 * it is asked once after connecting and every 5 s while a page is open. Only what is needed of
 * the D-Bus wire protocol is implemented (EXTERNAL auth, Hello, AddMatch, one call, two message
 * shapes); anything unexpected drops the connection and it is tried again later. Nothing here
 * waits on another process. */
#define VOLT_PER_COUNT 0.25
#define VOLT_TYPE 8
#define VOLT_STALE_MS 15000
#define DB_RX_MAX 65536

static const char *g_dbus_path = "/tmp/dbus_service_socket";
static int g_db_fd = -1, g_db_running;       /* running: authenticated, Hello sent */
static unsigned char g_db_rx[DB_RX_MAX];
static size_t g_db_rxn;
static uint32_t g_db_serial = 1, g_get_serial;
static uint64_t g_db_next_try, g_db_next_get, g_volt_at;
static double g_volt;
static int g_volt_logged, g_get_err_logged;

/* ---------- probe: values that may be worth a display, recorded only ----------
 * Listened to while a page is open (D-Bus) or sampled (SMDB); count, interval and range go to the
 * log every 2 min. Nothing is shown and nothing is sent anywhere but the two getters below, asked
 * once per connection like the voltage:
 *   com.jci.vbs.bcm WheelSpeedNotification (qqqqqqt) / GetWheelSpeed: frame counter, 0, FL, FR, RL, RR
 *     (raw 0.01 km/h, 10000 = 0, from VIM 0x100 about every 100 ms), VIM 0x33 time stamp
 *   com.jci.vbs.bcm GearPosNotification (y) / GetGearPos: GearPos_D_TrgMt from VIM 0x103, sent on change
 *     (stock PASCD mapping for an MT: 0 neutral, 1-8 gear, 14 reverse)
 *   com.jci.vbs.vdt SteWhlComp_An_Est (q): steering angle estimate
 *   com.jci.vbs.vwm DrvSlipCtlLamp_D_Rq (y), DrvAntiLckLamp_D_Rq (y), BrkLamp_B_Rq (b): lamp requests
 *     from CAN 0x415 via VIM 0x104; the slip lamp flashes while TCS/DSC intervenes. Sent on change.
 *   com.jci.vbs.bcm BrakePedalDepressedStatus (y): CAN 0x165 via VIM 0x103, sent on change
 *   SMDB SteeringWheel, FuelGaugePosition, DR_ClutchSW, DR_NeutralSW, EngineLoad (CAN 0x4FA via VIM 0x11A)
 * chg counts value changes (a switch toggling, a lamp flashing). */
typedef struct { long n, chg; int32_t lo, hi, last; uint64_t first, at; } probe_t;
enum { PR_W0, PR_W1, PR_W2, PR_W3, PR_W4, PR_W5, PR_GEAR, PR_STEER_SIG, PR_STEER, PR_FUEL,
       PR_CLUTCH, PR_NEUTRAL, PR_LOAD, PR_SLIP, PR_ABS, PR_BRKLAMP, PR_PEDAL, PR_COUNT };
/* the one-byte (or boolean) D-Bus probes: member, interface, signature, probe */
static const struct { const char *member, *iface, *sig; int pr; } g_dbprobe[] = {
    {"DrvSlipCtlLamp_D_Rq", "com.jci.vbs.vwm", "y", PR_SLIP},
    {"DrvAntiLckLamp_D_Rq", "com.jci.vbs.vwm", "y", PR_ABS},
    {"BrkLamp_B_Rq", "com.jci.vbs.vwm", "b", PR_BRKLAMP},
    {"BrakePedalDepressedStatus", "com.jci.vbs.bcm", "y", PR_PEDAL},
};
static probe_t g_pr[PR_COUNT];
static long g_gear_hist[256];   /* every raw byte value: the encoding is unknown */
static uint64_t g_wheel_t;      /* the u64 of the last wheel message */
static uint32_t g_wheel_serial, g_gear_serial;
static int g_probe_first;       /* bit per source: first value already logged */
static int32_t g_prev[PR_COUNT];  /* the last value ever seen, kept across reports: chg must count a */
static unsigned char g_prev_ok[PR_COUNT];   /* change that falls between two report windows */
static void probe_put(int i, int32_t v, uint64_t t)
{
    probe_t *p = &g_pr[i];
    if (!p->n) { p->lo = p->hi = v; p->first = t; }
    if (g_prev_ok[i] && v != g_prev[i]) p->chg++;
    g_prev[i] = v; g_prev_ok[i] = 1;
    if (v < p->lo) p->lo = v;
    if (v > p->hi) p->hi = v;
    p->last = v; p->at = t; p->n++;
}

static int dbprobe_match(const char *member, const char *iface, const char *sig)
{
    int k;
    for (k = 0; k < (int)(sizeof g_dbprobe / sizeof g_dbprobe[0]); k++)
        if (!strcmp(member, g_dbprobe[k].member) && !strcmp(iface, g_dbprobe[k].iface) && !strcmp(sig, g_dbprobe[k].sig)) return k;
    return -1;
}

static void db_close(const char *why)
{
    if (g_db_fd >= 0) { close(g_db_fd); logf_("dbus closed (%s)", why); }
    g_db_fd = -1; g_db_running = 0; g_db_rxn = 0;
    g_db_next_try = now_ms() + 5000;
}

/* --- marshalling (little endian) --- */
typedef struct { unsigned char b[1024]; size_t n; int bad; } mbuf_t;
static void mb_pad(mbuf_t *m, size_t a) { while (m->n % a) { if (m->n >= sizeof m->b) { m->bad = 1; return; } m->b[m->n++] = 0; } }
static void mb_put(mbuf_t *m, const void *p, size_t len)
{
    if (!len) return;
    if (m->n + len > sizeof m->b) { m->bad = 1; return; }
    memcpy(m->b + m->n, p, len); m->n += len;
}
static void mb_u32(mbuf_t *m, uint32_t v) { unsigned char x[4]; mb_pad(m, 4); x[0] = (unsigned char)v; x[1] = (unsigned char)(v >> 8); x[2] = (unsigned char)(v >> 16); x[3] = (unsigned char)(v >> 24); mb_put(m, x, 4); }
static void mb_str(mbuf_t *m, const char *s) { size_t l = strlen(s); mb_u32(m, (uint32_t)l); mb_put(m, s, l + 1); }
static void mb_sig(mbuf_t *m, const char *s) { unsigned char l = (unsigned char)strlen(s); mb_put(m, &l, 1); mb_put(m, s, (size_t)l + 1); }
static void mb_field(mbuf_t *m, unsigned char code, char type, const char *v)
{
    char sig[2] = {type, 0};
    mb_pad(m, 8); mb_put(m, &code, 1); mb_sig(m, sig);
    if (type == 'g') mb_sig(m, v); else mb_str(m, v);
}

/* method call; body (already marshalled, starting 8-aligned) of signature sig */
static uint32_t db_call(const char *dest, const char *path, const char *iface, const char *member,
                        const char *sig, const unsigned char *body, size_t blen)
{
    mbuf_t m;
    size_t fl_at, fl_start;
    uint32_t serial = g_db_serial++;
    m.n = 0; m.bad = 0;
    { unsigned char h[4] = {'l', 1 /* method call */, 0, 1}; mb_put(&m, h, 4); }
    mb_u32(&m, (uint32_t)blen);
    mb_u32(&m, serial);
    fl_at = m.n; mb_u32(&m, 0); fl_start = m.n;
    mb_field(&m, 1, 'o', path);
    if (iface) mb_field(&m, 2, 's', iface);
    mb_field(&m, 3, 's', member);
    mb_field(&m, 6, 's', dest);
    if (sig && *sig) mb_field(&m, 8, 'g', sig);
    {
        uint32_t fl = (uint32_t)(m.n - fl_start);
        m.b[fl_at] = (unsigned char)fl; m.b[fl_at + 1] = (unsigned char)(fl >> 8);
        m.b[fl_at + 2] = (unsigned char)(fl >> 16); m.b[fl_at + 3] = (unsigned char)(fl >> 24);
    }
    mb_pad(&m, 8);
    mb_put(&m, body, blen);
    if (m.bad || send(g_db_fd, m.b, m.n, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)m.n) { db_close("send"); return 0; }
    return serial;
}

static void db_ask_voltage(void)
{
    unsigned char body[8] = {VOLT_TYPE, 0, 0, 0, 0, 0, 0, 0};   /* y type, (pad), u userInfoIn = 0 */
    g_get_serial = db_call("com.jci.vbs.settings", "/com/jci/vbs/settings", "com.jci.vbs.settings",
                           "GetGCCConfigMgmtID1", "yu", body, sizeof body);
}

static void db_connect(void)
{
    struct sockaddr_un a;
    char auth[64], uid[24];
    size_t i, n;
    int fd;
    g_db_next_try = now_ms() + 5000;   /* every failure below waits before the next attempt */
    if (strlen(g_dbus_path) >= sizeof a.sun_path) return;
    /* nonblocking from the start: a full listen backlog makes connect() fail at once (EAGAIN) instead
     * of stalling the only event loop; it is simply tried again later */
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, g_dbus_path);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return; }
    snprintf(uid, sizeof uid, "%u", (unsigned)getuid());
    n = (size_t)snprintf(auth, sizeof auth, "%cAUTH EXTERNAL ", 0);
    for (i = 0; uid[i] && n + 3 < sizeof auth; i++) n += (size_t)snprintf(auth + n, sizeof auth - n, "%02x", (unsigned char)uid[i]);
    n += (size_t)snprintf(auth + n, sizeof auth - n, "\r\n");
    if (send(fd, auth, n, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)n) { close(fd); return; }
    g_db_fd = fd; g_db_running = 0; g_db_rxn = 0;
}

static uint32_t rd_u32e(const unsigned char *p, int be)
{
    return be ? ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3])
              : ((uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]);
}

static void set_volt(uint32_t raw, const char *via)
{
    if (raw == 0 || raw > 80) return;                /* 0.25 .. 20 V */
    g_volt = raw * VOLT_PER_COUNT; g_volt_at = now_ms();
    if (!g_volt_logged) { g_volt_logged = 1; logf_("voltage raw=%u via %s", raw, via); }
}

/* one complete message at g_db_rx; returns its length, 0 = incomplete, -1 = malformed */
static long db_message(void)
{
    const unsigned char *p = g_db_rx;
    int be, type;
    uint32_t blen, flen, hend, total, off, reply = 0;
    char member[64] = "", iface[64] = "", sig[16] = "";
    if (g_db_rxn < 16) return 0;
    if (p[0] != 'l' && p[0] != 'B') return -1;
    be = p[0] == 'B'; type = p[1];
    blen = rd_u32e(p + 4, be); flen = rd_u32e(p + 12, be);
    if (flen > 4096 || blen > 32768) return -1;
    hend = 16 + flen; hend = (hend + 7) & ~7u; total = hend + blen;
    if (g_db_rxn < total) return 0;
    for (off = 16; off < 16 + flen; ) {
        unsigned char code, sl;
        char ft;
        off = (off + 7) & ~7u;
        if (off + 4 > 16 + flen) break;
        code = p[off]; sl = p[off + 1];
        if (sl != 1) return -1;                       /* only single-type variants in headers */
        ft = (char)p[off + 2];
        off += 4;
        if (ft == 's' || ft == 'o') {
            uint32_t l;
            off = (off + 3) & ~3u;
            if (off + 4 > 16 + flen) return -1;
            l = rd_u32e(p + off, be); off += 4;
            if (off + l + 1 > 16 + flen) return -1;
            if (code == 3 && l < sizeof member) { memcpy(member, p + off, l); member[l] = 0; }
            if (code == 2 && l < sizeof iface) { memcpy(iface, p + off, l); iface[l] = 0; }
            off += l + 1;
        } else if (ft == 'g') {
            uint32_t l = p[off]; off += 1;
            if (off + l + 1 > 16 + flen) return -1;
            if (code == 8 && l < sizeof sig) { memcpy(sig, p + off, l); sig[l] = 0; }
            off += l + 1;
        } else if (ft == 'u') {
            off = (off + 3) & ~3u;
            if (off + 4 > 16 + flen) return -1;
            if (code == 5) reply = rd_u32e(p + off, be);
            off += 4;
        } else {
            return -1;
        }
    }
    if (type == 4 && !strcmp(member, "GCCConfigMgmtID1Notification") && !strcmp(iface, "com.jci.vbs.settings") &&
        !strcmp(sig, "yu") && blen >= 8) {
        if (p[hend] == VOLT_TYPE) set_volt(rd_u32e(p + hend + 4, be), "signal");
    } else if (type == 2 && reply && reply == g_get_serial && !strcmp(sig, "uuy") && blen >= 9) {
        if (p[hend + 8] == VOLT_TYPE) set_volt(rd_u32e(p + hend + 4, be), "get");
    } else if (type == 3 && reply && reply == g_get_serial && !g_get_err_logged) {
        g_get_err_logged = 1;
        logf_("voltage query refused (D-Bus error); listening to the signal only");
    } else if (((type == 4 && !strcmp(member, "WheelSpeedNotification") && !strcmp(iface, "com.jci.vbs.bcm")) ||
                (type == 2 && reply && reply == g_wheel_serial)) && !strcmp(sig, "(qqqqqqt)") && blen >= 24) {
        uint64_t t = now_ms();
        int i;
        for (i = 0; i < 6; i++) {
            const unsigned char *q = p + hend + 2 * i;
            probe_put(PR_W0 + i, be ? (q[0] << 8 | q[1]) : (q[1] << 8 | q[0]), t);
        }
        g_wheel_t = (uint64_t)rd_u32e(p + hend + (be ? 20 : 16), be) | (uint64_t)rd_u32e(p + hend + (be ? 16 : 20), be) << 32;
        if (!(g_probe_first & 1)) {
            g_probe_first |= 1;
            logf_("probe first wheel via %s: %d %d %d %d %d %d t=%llu", type == 4 ? "signal" : "get", g_pr[PR_W0].last,
                  g_pr[PR_W1].last, g_pr[PR_W2].last, g_pr[PR_W3].last, g_pr[PR_W4].last, g_pr[PR_W5].last,
                  (unsigned long long)g_wheel_t);
        }
    } else if (((type == 4 && !strcmp(member, "GearPosNotification") && !strcmp(iface, "com.jci.vbs.bcm")) ||
                (type == 2 && reply && reply == g_gear_serial)) && !strcmp(sig, "y") && blen >= 1) {
        probe_put(PR_GEAR, p[hend], now_ms());
        g_gear_hist[p[hend]]++;
        if (!(g_probe_first & 2)) { g_probe_first |= 2; logf_("probe first gear via %s: %d", type == 4 ? "signal" : "get", p[hend]); }
    } else if (type == 4 && !strcmp(member, "SteWhlComp_An_Est") && !strcmp(iface, "com.jci.vbs.vdt") && !strcmp(sig, "q") && blen >= 2) {
        probe_put(PR_STEER_SIG, be ? (p[hend] << 8 | p[hend + 1]) : (p[hend + 1] << 8 | p[hend]), now_ms());
        if (!(g_probe_first & 4)) { g_probe_first |= 4; logf_("probe first steering signal: %d", g_pr[PR_STEER_SIG].last); }
    } else if (type == 4 && dbprobe_match(member, iface, sig) >= 0 && blen >= (sig[0] == 'b' ? 4u : 1u)) {
        int k = dbprobe_match(member, iface, sig);
        int32_t v = sig[0] == 'b' ? (int32_t)rd_u32e(p + hend, be) : p[hend];
        probe_put(g_dbprobe[k].pr, v, now_ms());
        if (!(g_probe_first & (8 << k))) { g_probe_first |= 8 << k; logf_("probe first %s: %d", g_dbprobe[k].member, v); }
    } else if (type == 3 && reply && (reply == g_wheel_serial || reply == g_gear_serial)) {
        logf_("probe %s query refused (D-Bus error)", reply == g_wheel_serial ? "wheel" : "gear");
        if (reply == g_wheel_serial) g_wheel_serial = 0; else g_gear_serial = 0;
    }
    return (long)total;
}

static void db_read(void)
{
    ssize_t r;
    if (g_db_rxn >= DB_RX_MAX) { db_close("rx full"); return; }
    r = recv(g_db_fd, g_db_rx + g_db_rxn, DB_RX_MAX - g_db_rxn, MSG_DONTWAIT);
    if (r == 0) { db_close("eof"); return; }
    if (r < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) db_close("recv"); return; }
    g_db_rxn += (size_t)r;
    if (!g_db_running) {   /* SASL: "OK <guid>\r\n", then BEGIN and the first messages */
        unsigned char *nl = memchr(g_db_rx, '\n', g_db_rxn);
        static const char *const rules[] = {
            "type='signal',interface='com.jci.vbs.settings',member='GCCConfigMgmtID1Notification'",
            "type='signal',interface='com.jci.vbs.bcm',member='WheelSpeedNotification'",   /* probe */
            "type='signal',interface='com.jci.vbs.bcm',member='GearPosNotification'",
            "type='signal',interface='com.jci.vbs.vdt',member='SteWhlComp_An_Est'",
            "type='signal',interface='com.jci.vbs.vwm',member='DrvSlipCtlLamp_D_Rq'",
            "type='signal',interface='com.jci.vbs.vwm',member='DrvAntiLckLamp_D_Rq'",
            "type='signal',interface='com.jci.vbs.vwm',member='BrkLamp_B_Rq'",
            "type='signal',interface='com.jci.vbs.bcm',member='BrakePedalDepressedStatus'"
        };
        unsigned char body[256];
        size_t used, l, k;
        if (!nl) return;
        if (g_db_rxn < 3 || memcmp(g_db_rx, "OK ", 3) != 0) { db_close("auth refused"); return; }
        used = (size_t)(nl - g_db_rx) + 1;
        if (send(g_db_fd, "BEGIN\r\n", 7, MSG_NOSIGNAL) != 7) { db_close("send"); return; }
        memmove(g_db_rx, g_db_rx + used, g_db_rxn - used); g_db_rxn -= used;
        g_db_running = 1;
        db_call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "Hello", "", NULL, 0);
        for (k = 0; k < sizeof rules / sizeof rules[0] && g_db_fd >= 0; k++) {
            l = strlen(rules[k]);
            body[0] = (unsigned char)l; body[1] = (unsigned char)(l >> 8); body[2] = 0; body[3] = 0;
            memcpy(body + 4, rules[k], l + 1);
            db_call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "AddMatch", "s", body, 4 + l + 1);
        }
        if (g_db_fd >= 0) { db_ask_voltage(); g_db_next_get = now_ms() + 5000; logf_("dbus connected"); }
        if (g_db_fd >= 0) g_wheel_serial = db_call("com.jci.vbs.bcm", "/com/jci/vbs/bcm", "com.jci.vbs.bcm", "GetWheelSpeed", "", NULL, 0);
        if (g_db_fd >= 0) g_gear_serial = db_call("com.jci.vbs.bcm", "/com/jci/vbs/bcm", "com.jci.vbs.bcm", "GetGearPos", "", NULL, 0);
        if (g_db_fd < 0) return;
    }
    for (;;) {
        long n = db_message();
        if (n < 0) { db_close("malformed message"); return; }
        if (n == 0) return;
        memmove(g_db_rx, g_db_rx + n, g_db_rxn - (size_t)n);
        g_db_rxn -= (size_t)n;
    }
}

/* ---------- derived values ---------- */

/* Scales (PHASE2_KO.md):
 *   VehicleSpeed raw/100 km/h (checked on this car against the wheel average, ratio 1.000)
 *   EngineSpeed raw*2 rpm (CAN 0x202 13-bit field; community MZD-AIO uses the same)
 *   YawRate 12-bit, centre 2047, 26.5 counts per deg/s, count increases in a left turn; 4094/4095 invalid
 *   temperatures raw-40 degC, raw 0 = no value (community MZD-AIO convention)
 *   BrakePressure 13-bit (CAN 0x078); bar = raw * 0.32768 - 50, the stock firmware's conversion
 *     (VDM_UpdateCVD_BrkLevel, MPa); released about 152 = 0 bar; this car, firm press at a stop 532 = 124 bar
 *   AccelPedalPosition 0.1 %/count, 0..1023: the top 10 bits of CAN 0x202 bytes 4-5 (the VIP
 *     sends (b4 << 2) | (b5 >> 6) in the 0x15B group; VDM writes it unscaled and rejects values
 *     above 0x3FF). The 16-bit CAN field is 1/640 %/count (public ND DBC), so 64/640 = 0.1 %.
 *     This car at idle: light blips 205 and 275 (20.5 / 27.5 %). Full pedal (about 1000) is not
 *     yet seen; the maximum stays in the log. */
#define G0 9.80665
#define YAW_CENTRE 2047.0
#define YAW_COUNTS_PER_DPS 26.5
#define THR_PCT_PER_COUNT 0.1
#define BRK_BAR_PER_COUNT 0.32768   /* 0.032768 MPa */
#define BRK_BAR_OFFSET 50.0        /* 5.0 MPa */
#define K_MIN 15.0                     /* plausible range of the learned factors; the state file */
#define K_MAX 40.0                     /* is read with the same limits */

/* ND2 6MT gear ratios; the overall factor (final drive and tyre) is learned, default 2.866 x 16.667 / 1.90 m */
static const double GEAR_RATIO[6] = {5.087, 2.991, 2.035, 1.594, 1.286, 1.000};
static double g_k_rpm_per_kmh = 25.1;   /* rpm per km/h in a gear with ratio 1.000 */

typedef struct {
    int have;
    int seen;           /* a value was read before (since start) */
    int32_t raw;
    uint64_t changed;   /* monotonic ms of the last change */
} field_t;

static field_t g_fld[F_COUNT];
static int32_t g_thr_max, g_brk_max;
static uint64_t g_last_live;   /* last tick at which the fast fields were still changing */
static uint64_t g_last_stats_log;

/* speed history for the longitudinal acceleration (the slope of the speed, not the sensor: its
 * scale and zero are not verified, the speed is) */
#define HIST 24   /* >= 500 ms at the shortest period that keeps several samples */
static double g_vh_t[HIST], g_vh_v[HIST];
static int g_vh_n;
static double g_ax_filt;
static int g_ax_ok;

/* measured accelerations (the car's own sensors, written to SMDB with yaw and brake at ~10 Hz):
 * 13-bit, 4000 = 0, 0.01 m/s^2 per count (public ND DBC; two sensors agree in the public log).
 * Used when the quality flag is 3 and its sign is known. The sign comes from the correlation, over
 * 1 s windows, between the sensor (delayed by the lag of the computed value) and the computed
 * value (speed slope: about 0.4 s behind; speed x yaw: about one sample). Correlation, not levels,
 * so a slope or road camber (an offset in the sensor) cannot teach a wrong sign; only windows with
 * clear movement and |r| >= 0.7 vote, so a timing mismatch gives no vote rather than a wrong one.
 * The score keeps running: a sign that stops agreeing is dropped and the computed value is shown. */
#define ACC_ZERO 4000
#define ACC_MS2_PER_COUNT 0.01
#define ACC_QF_OK 3
#define ACC_SCORE_ON 20     /* this many more agreeing than disagreeing changes: sign known */
#define ACC_SCORE_OFF 10    /* below this again: not known */
#define ACC_SCORE_MAX 40
#define ACC_WINDOW_MS 1000
#define ACC_FILTER_MS 150
#define ACC_STALE_MS 1500   /* a sensor that has not changed for this long is not used */
#define ACC_DELAY_MAX 32    /* ticks: 400 ms at the shortest period, 20 ms */
#define ACC_MIN_R 0.7
typedef struct {
    double filt; int ok; int sign; int score;
    int delay_ms;                           /* how far the computed value lags the sensor */
    int32_t last_raw; uint64_t raw_changed; /* to notice a sensor that stopped moving */
    double hist[ACC_DELAY_MAX]; int hn, hi; /* recent sensor values, for the delay */
    int n; double sx, sy, sxx, syy, sxy;    /* the current window */
    /* diagnostics for meters.txt, since the last report: ticks with a usable sample / bad quality
     * flag or no value / a stopped sensor; windows compared, of which the computed value did not
     * move, the sensor did not move, |r| was too small, and the votes; r and the window means of
     * the moving windows; the last quality flag seen */
    int d_ok, d_qf, d_stale, d_win, d_still, d_flat, d_weak, d_pos, d_neg, d_rn, d_qf_last;
    double d_rsum, d_rbest, d_ms, d_mr;
} accel_t;
static accel_t g_acc_lon = { .delay_ms = 400 }, g_acc_lat = { .delay_ms = 50 };
static int g_period_ms = 50;   /* the sampling period (--period-ms) */
static int g_src_logged = -1;

static void reset_baseline(void)
{
    int f;
    for (f = 0; f < F_COUNT; f++) { g_fld[f].seen = 0; g_fld[f].changed = 0; }   /* a change must be seen again */
    g_last_live = 0;
}

static void acc_window_reset(accel_t *a)
{
    a->n = 0; a->sx = a->sy = a->sxx = a->syy = a->sxy = 0;
}

static void acc_vote(accel_t *a, double meas, double ref, double min_sd)
{
    double x, n, vx, vy, r;
    int delay = (a->delay_ms + g_period_ms / 2) / g_period_ms;   /* in ticks */
    int window = (ACC_WINDOW_MS + g_period_ms / 2) / g_period_ms;
    if (delay >= ACC_DELAY_MAX) delay = ACC_DELAY_MAX - 1;
    /* the sensor value from `delay` ticks ago lines up with the computed value now */
    a->hist[a->hi] = meas; a->hi = (a->hi + 1) % ACC_DELAY_MAX;
    if (a->hn < ACC_DELAY_MAX) a->hn++;
    if (a->hn <= delay) return;
    x = a->hist[(a->hi - 1 - delay + 2 * ACC_DELAY_MAX) % ACC_DELAY_MAX];
    a->sx += x; a->sy += ref; a->sxx += x * x; a->syy += ref * ref; a->sxy += x * ref;
    if (++a->n < window) return;
    n = a->n;
    vx = a->sxx / n - (a->sx / n) * (a->sx / n);
    vy = a->syy / n - (a->sy / n) * (a->sy / n);
    r = (vx > 0 && vy > 0) ? (a->sxy / n - (a->sx / n) * (a->sy / n)) / sqrt(vx * vy) : 0;
    a->d_win++;
    if (vy >= min_sd * min_sd) {
        a->d_rn++; a->d_rsum += r; a->d_ms += a->sx / n; a->d_mr += a->sy / n;
        if (fabs(r) > fabs(a->d_rbest)) a->d_rbest = r;
    }
    acc_window_reset(a);
    if (vy < min_sd * min_sd) { a->d_still++; return; }   /* the computed value did not move: nothing to compare */
    if (vx < min_sd * min_sd / 4) {     /* it moved and the sensor did not: lose trust */
        a->d_flat++;
        if (a->score > 0) a->score -= a->score > 1 ? 2 : 1;
        else if (a->score < 0) a->score += a->score < -1 ? 2 : 1;
        if (a->score > -ACC_SCORE_OFF && a->score < ACC_SCORE_OFF) a->sign = 0;
        return;
    }
    if (fabs(r) < ACC_MIN_R) { a->d_weak++; return; }   /* timing or noise: no clear vote */
    if (r > 0) a->d_pos++; else a->d_neg++;
    a->score += r > 0 ? 1 : -1;
    if (a->score > ACC_SCORE_MAX) a->score = ACC_SCORE_MAX;
    if (a->score < -ACC_SCORE_MAX) a->score = -ACC_SCORE_MAX;
    if (a->score >= ACC_SCORE_ON) a->sign = 1;
    else if (a->score <= -ACC_SCORE_ON) a->sign = -1;
    else if (a->score > -ACC_SCORE_OFF && a->score < ACC_SCORE_OFF) a->sign = 0;
}

/* one sensor sample per tick: filtered (about 150 ms), ok only with a good quality flag */
static void acc_step(accel_t *a, int fv, int fq, double ref, int ref_ok, double min_ref)
{
    double g;
    if (g_fld[fq].have) a->d_qf_last = g_fld[fq].raw;
    if (!g_fld[fv].have || g_fld[fv].raw <= 0 || g_fld[fv].raw >= 8192 || !g_fld[fq].have || g_fld[fq].raw != ACC_QF_OK) {
        a->d_qf++;
        a->ok = 0; a->hn = 0;
        acc_window_reset(a);   /* a window never spans a gap */
        return;
    }
    {
        uint64_t t = now_ms();
        if (!a->raw_changed || g_fld[fv].raw != a->last_raw) { a->last_raw = g_fld[fv].raw; a->raw_changed = t; }
        if (t - a->raw_changed > ACC_STALE_MS) {   /* a live sensor always jitters: this one stopped */
            a->d_stale++;
            a->ok = 0; a->hn = 0;
            acc_window_reset(a);
            return;
        }
    }
    g = (g_fld[fv].raw - ACC_ZERO) * ACC_MS2_PER_COUNT / G0;
    a->d_ok++;
    if (ref_ok) acc_vote(a, g, ref, min_ref); else { a->hn = 0; acc_window_reset(a); }
    if (!a->ok) a->filt = g;
    a->filt += (g - a->filt) * (1.0 - exp(-(double)g_period_ms / ACC_FILTER_MS));
    a->ok = 1;
}

/* one line per sensor for meters.txt, then the counters start again (only when something happened) */
static void acc_report(const char *name, accel_t *a)
{
    if (!a->d_ok && !a->d_qf && !a->d_stale) return;
    logf_("g learn %s score=%d sign=%d qf=%d ticks ok=%d badqf=%d stale=%d windows=%d still=%d flat=%d weak=%d "
          "votes +%d -%d r_avg=%.2f r_best=%.2f sensor_avg=%.3f ref_avg=%.3f",
          name, a->score, a->sign, a->d_qf_last, a->d_ok, a->d_qf, a->d_stale, a->d_win, a->d_still, a->d_flat,
          a->d_weak, a->d_pos, a->d_neg, a->d_rn ? a->d_rsum / a->d_rn : 0.0, a->d_rbest,
          a->d_rn ? a->d_ms / a->d_rn : 0.0, a->d_rn ? a->d_mr / a->d_rn : 0.0);
    a->d_ok = a->d_qf = a->d_stale = a->d_win = a->d_still = a->d_flat = a->d_weak = a->d_pos = a->d_neg = a->d_rn = 0;
    a->d_rsum = a->d_rbest = a->d_ms = a->d_mr = 0;
}

static void motion_reset(void)
{
    g_vh_n = 0; g_ax_ok = 0; g_ax_filt = 0;
    g_acc_lon.ok = 0; g_acc_lat.ok = 0; g_acc_lon.hn = 0; g_acc_lat.hn = 0;
    acc_window_reset(&g_acc_lon); acc_window_reset(&g_acc_lat);
}

/* shift alert, set on the page (the page beeps; the daemon only keeps the setting) */
#define SHIFT_MIN 2000
#define SHIFT_MAX 7500
static int g_shift_rpm = 7000, g_shift_on = 1, g_beep_on = 1;
static int g_scale = 0;   /* ENGINE rpm scale: 0 auto (TRACK from a 5,000 shift point), 1 linear, 2 track */

static int shift_clamp(long r)
{
    r = (r + 50) / 100 * 100;
    return r < SHIFT_MIN ? SHIFT_MIN : r > SHIFT_MAX ? SHIFT_MAX : (int)r;
}

static void load_state(void)
{
    FILE *f = fopen(g_state_path, "r");
    double k, b;
    int r, on, bp, sc;
    if (!f) return;
    /* brk_g_per_count is from versions that learned the brake scale; read and ignored */
    if (fscanf(f, "k_rpm_per_kmh %lf brk_g_per_count %lf ", &k, &b) == 2) {
        if (k >= K_MIN && k <= K_MAX) g_k_rpm_per_kmh = k;
        if (fscanf(f, "shift %d on %d beep %d", &r, &on, &bp) == 3) {   /* absent in older files */
            g_shift_rpm = shift_clamp(r); g_shift_on = on != 0; g_beep_on = bp != 0;
            if (fscanf(f, " scale %d", &sc) == 1 && sc >= 0 && sc <= 2) g_scale = sc;   /* absent before */
        }
    }
    fclose(f);
}

static void save_state(void)
{
    static char last[256];   /* what is on flash: the same content is not written again */
    char tmp[512], text[256];
    FILE *f;
    snprintf(text, sizeof text, "k_rpm_per_kmh %.4f brk_g_per_count 0\nshift %d on %d beep %d scale %d\n", g_k_rpm_per_kmh,
             g_shift_rpm, g_shift_on, g_beep_on, g_scale);
    if (!strcmp(text, last)) return;
    snprintf(tmp, sizeof tmp, "%s.new", g_state_path);
    f = fopen(tmp, "w");
    if (!f) return;
    fputs(text, f);
    if (fclose(f) == 0 && rename(tmp, g_state_path) == 0) snprintf(last, sizeof last, "%s", text);
}

static void push_speed(double t, double v)
{
    if (g_vh_n == HIST) {
        memmove(g_vh_t, g_vh_t + 1, sizeof(double) * (HIST - 1));
        memmove(g_vh_v, g_vh_v + 1, sizeof(double) * (HIST - 1));
        g_vh_n--;
    }
    g_vh_t[g_vh_n] = t; g_vh_v[g_vh_n] = v; g_vh_n++;
}

/* least-squares slope (km/h per s) of the speed samples (one per tick, changed or not) in the
 * last 500 ms */
static int speed_slope(double tnow, double *slope)
{
    double st = 0, sv = 0, stt = 0, stv = 0;
    int n = 0, i;
    for (i = 0; i < g_vh_n; i++) {
        double dt;
        if (tnow - g_vh_t[i] > 500.0) continue;
        dt = (g_vh_t[i] - tnow) / 1000.0;
        st += dt; sv += g_vh_v[i]; stt += dt * dt; stv += dt * g_vh_v[i]; n++;
    }
    if (n < 3) return 0;
    {
        double den = n * stt - st * st;
        if (den < 1e-6) return 0;
        *slope = (n * stv - st * sv) / den;
    }
    return 1;
}

static int gear_from(double kmh, double rpm, int learn)
{
    double ratio, best = 1e9;
    int g, gi = 0;
    if (kmh < 5.0 || rpm < 600.0) return 0;
    ratio = rpm / kmh / g_k_rpm_per_kmh;
    for (g = 0; g < 6; g++) {
        double d = fabs(log(ratio / GEAR_RATIO[g]));
        if (d < best) { best = d; gi = g + 1; }
    }
    if (best > 0.08) return 0;                 /* clutch pressed, neutral or wheel slip */
    if (learn && best < 0.04) {                 /* slowly follow the real final drive and tyre */
        double obs = rpm / kmh / GEAR_RATIO[gi - 1];
        g_k_rpm_per_kmh += (obs - g_k_rpm_per_kmh) * 0.002;
        if (g_k_rpm_per_kmh < K_MIN) g_k_rpm_per_kmh = K_MIN;
        if (g_k_rpm_per_kmh > K_MAX) g_k_rpm_per_kmh = K_MAX;
    }
    return gi;
}

/* Build the JSON for one tick into buf; returns its length. */
/* ---------- pedal history for the TRACE page ----------
 * The last TR_N slots of 100 ms (60 s) of throttle (0-100 %) and brake (0-254 bar, whole units),
 * kept in memory while the daemon runs so the graph survives page changes and reopening Meters.
 * Sampled while a page is open and, after the boot delay (--idle-after-ms), without one; TR_NONE
 * marks slots without a value. A new page gets the whole history once, right after its handshake. */
#define TR_N 600
#define TR_SLOT_MS 100
#define TR_NONE 255
#define TR_FILL_MS 300            /* skipped slots up to this gap take the new value, longer gaps stay empty */
static unsigned char g_tr_thr[TR_N], g_tr_brk[TR_N];
static uint64_t g_tr_slot;        /* newest slot written (t / TR_SLOT_MS); 0 = none yet */

static void tr_init(void) { memset(g_tr_thr, TR_NONE, sizeof g_tr_thr); memset(g_tr_brk, TR_NONE, sizeof g_tr_brk); g_tr_slot = 0; }

static void tr_put(uint64_t t, int have_thr, double thr, int have_brk, double brk)
{
    uint64_t slot = t / TR_SLOT_MS, k;
    unsigned char a = TR_NONE, b = TR_NONE;
    if (have_thr) a = (unsigned char)(thr < 0 ? 0 : thr > 100 ? 100 : (int)(thr + 0.5));
    if (have_brk) b = (unsigned char)(brk < 0 ? 0 : brk > 254 ? 254 : (int)(brk + 0.5));
    if (g_tr_slot && slot < g_tr_slot) return;   /* the clock is monotonic; never rewrite the past */
    if (g_tr_slot && slot > g_tr_slot + 1) {
        int fill = (slot - g_tr_slot) * TR_SLOT_MS <= TR_FILL_MS;
        for (k = g_tr_slot + 1; k < slot && k < g_tr_slot + 1 + TR_N; k++) {
            g_tr_thr[k % TR_N] = fill ? a : TR_NONE;
            g_tr_brk[k % TR_N] = fill ? b : TR_NONE;
        }
        if (slot - g_tr_slot > TR_N) { memset(g_tr_thr, TR_NONE, sizeof g_tr_thr); memset(g_tr_brk, TR_NONE, sizeof g_tr_brk); }
    }
    g_tr_thr[slot % TR_N] = a;
    g_tr_brk[slot % TR_N] = b;
    g_tr_slot = slot;
}

/* {"hist":1,"slot":S,"thr":"..","brk":".."}: two hex digits per slot, oldest first, ff = none */
static int tr_message(char *buf, size_t cap)
{
    static const char hx[] = "0123456789abcdef";
    size_t n, i;
    int w;
    if (!g_tr_slot) return 0;
    w = snprintf(buf, cap, "{\"hist\":1,\"slot\":%llu,\"ms\":%d,\"thr\":\"", (unsigned long long)g_tr_slot, TR_SLOT_MS);
    if (w <= 0 || (size_t)w >= cap) return 0;
    n = (size_t)w;
    if (n + 4 * TR_N + 16 >= cap) return 0;
    for (i = 0; i < TR_N; i++) { unsigned char v = g_tr_thr[(g_tr_slot + 1 + i) % TR_N]; buf[n++] = hx[v >> 4]; buf[n++] = hx[v & 15]; }
    memcpy(buf + n, "\",\"brk\":\"", 9); n += 9;
    for (i = 0; i < TR_N; i++) { unsigned char v = g_tr_brk[(g_tr_slot + 1 + i) % TR_N]; buf[n++] = hx[v >> 4]; buf[n++] = hx[v & 15]; }
    memcpy(buf + n, "\"}", 2); n += 2;
    return (int)n;
}

static double cpu_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) return 0;
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* one line per source that delivered something (count, average interval, range, last) */
static void probe_report(void)
{
    /* struct order from the stock introspection annotation: id (frame counter), len, FL, FR, RL, RR, TimeStamp */
    static const char *const name[PR_COUNT] = {"wheel_id", "wheel_len", "wheel_fl", "wheel_fr", "wheel_rl", "wheel_rr",
                                               "gear", "steer_sig", "steer_smdb", "fuel_smdb",
                                               "clutch_sw", "neutral_sw", "engine_load", "slip_lamp", "abs_lamp",
                                               "brake_lamp", "brake_pedal"};
    int i;
    for (i = 0; i < PR_COUNT; i++) {
        probe_t *p = &g_pr[i];
        if (!p->n) continue;
        logf_("probe %s n=%ld every=%.0fms lo=%d hi=%d last=%d chg=%ld", name[i], p->n,
              p->n > 1 ? (double)(p->at - p->first) / (double)(p->n - 1) : 0.0, p->lo, p->hi, p->last, p->chg);
    }
    if (g_pr[PR_GEAR].n) {
        char h[480];
        size_t n = 0;
        for (i = 0; i < 256; i++)
            if (g_gear_hist[i] && n < sizeof h - 24) n += (size_t)snprintf(h + n, sizeof h - n, " %d:%ld", i, g_gear_hist[i]);
        logf_("probe gear values%s", n ? h : " none");
    }
    if (g_pr[PR_W0].n) logf_("probe wheel last t=%llu", (unsigned long long)g_wheel_t);
    memset(g_pr, 0, sizeof g_pr); memset(g_gear_hist, 0, sizeof g_gear_hist);
}

/* every 2 min (power-off sends no signal): maxima, G learning, own CPU use; the state file only
 * when it changed. Without a page only intervals in which the car was live are logged. */
static void stats_tick(uint64_t t, int page)
{
    static double cpu0;
    static int any_live;
    double c;
    if (g_last_live && t - g_last_live < 1000) any_live = 1;
    if (g_last_stats_log == 0) { g_last_stats_log = t; cpu0 = cpu_ms(); return; }
    if (t - g_last_stats_log <= 120000) return;
    c = cpu_ms();
    if (page || any_live) {
        logf_("stats thr_raw_max=%d brk_raw_max=%d brk_bar_max=%.1f k_rpm_per_kmh=%.3f cpu=%.2f%% page=%d",
              g_thr_max, g_brk_max, g_brk_max * BRK_BAR_PER_COUNT - BRK_BAR_OFFSET, g_k_rpm_per_kmh,
              (c - cpu0) * 100.0 / (double)(t - g_last_stats_log), page);
        acc_report("lon", &g_acc_lon); acc_report("lat", &g_acc_lat);
        probe_report();
        save_state();
    }
    else { memset(g_pr, 0, sizeof g_pr); memset(g_gear_hist, 0, sizeof g_gear_hist); }   /* a quiet interval */
    g_last_stats_log = t; cpu0 = c; any_live = 0;
}

static int build_frame(char *buf, size_t cap, uint64_t t)
{
    int32_t raw;
    int f, live, gear = 0, n, temps_ok;
    double kmh = 0, rpm = 0, yaw_dps = 0, ay = 0, ax_out = 0, thr = 0, brk = 0;
    int have_kmh, have_rpm, have_yaw, have_thr, have_brk, have_ax = 0, have_ay = 0;
    char sct[16] = "null", sit[16] = "null", sot[16] = "null";

    for (f = 0; f < F_COUNT; f++) {
        if (smdb_read(f, &raw)) {
            /* only a real change counts: a field that just became readable again (start-up, a
             * re-created database) with a frozen value must not look live */
            if (g_fld[f].seen && raw != g_fld[f].raw) g_fld[f].changed = t;
            g_fld[f].have = 1; g_fld[f].seen = 1; g_fld[f].raw = raw;
        } else {
            g_fld[f].have = 0;
        }
    }
    if (g_fld[F_STEER].have) probe_put(PR_STEER, g_fld[F_STEER].raw, t);
    if (g_fld[F_FUEL].have) probe_put(PR_FUEL, g_fld[F_FUEL].raw, t);
    if (g_fld[F_CLUTCH].have) probe_put(PR_CLUTCH, g_fld[F_CLUTCH].raw, t);
    if (g_fld[F_NEUTRAL].have) probe_put(PR_NEUTRAL, g_fld[F_NEUTRAL].raw, t);
    if (g_fld[F_LOAD].have) probe_put(PR_LOAD, g_fld[F_LOAD].raw, t);
    /* motion values are live while any fast field keeps changing (they jitter even at a standstill
     * with the engine running); frozen values, e.g. engine off, show as no value */
    live = 0;
    {
        static const int fast[] = {F_RPM, F_YAW, F_SPEED, F_BRK, F_LONG};
        unsigned i;
        for (i = 0; i < sizeof fast / sizeof fast[0]; i++)
            if (g_fld[fast[i]].have && t - g_fld[fast[i]].changed < 1500) live = 1;
    }
    if (live) g_last_live = t;
    temps_ok = g_last_live && t - g_last_live < 5000;   /* temperatures expire 5 s after the feed stops */
    have_kmh = live && g_fld[F_SPEED].have && g_fld[F_SPEED].raw >= 0 && g_fld[F_SPEED].raw < 40000;
    have_rpm = live && g_fld[F_RPM].have && g_fld[F_RPM].raw >= 0 && g_fld[F_RPM].raw < 6000;
    have_yaw = live && g_fld[F_YAW].have && g_fld[F_YAW].raw > 0 && g_fld[F_YAW].raw < 4094;
    have_thr = live && g_fld[F_THR].have && g_fld[F_THR].raw >= 0 && g_fld[F_THR].raw <= 1023;
    have_brk = live && g_fld[F_BRK].have && g_fld[F_BRK].raw >= 0 && g_fld[F_BRK].raw < 8192;
    if (have_kmh) kmh = g_fld[F_SPEED].raw / 100.0;
    if (have_rpm) rpm = g_fld[F_RPM].raw * 2.0;
    if (have_yaw) yaw_dps = (g_fld[F_YAW].raw - YAW_CENTRE) / YAW_COUNTS_PER_DPS;   /* + = left */
    if (have_thr) {
        if (g_fld[F_THR].raw > g_thr_max) g_thr_max = g_fld[F_THR].raw;
        thr = g_fld[F_THR].raw * THR_PCT_PER_COUNT;
        if (thr > 100) thr = 100;
    }

    /* longitudinal: slope of the speed, low-passed (about 3 Hz) */
    if (have_kmh) {
        double slope;
        push_speed((double)t, kmh);
        if (speed_slope((double)t, &slope)) {
            double ax = slope / 3.6 / G0;
            if (!g_ax_ok) g_ax_filt = ax;   /* start the filter from the first good slope */
            g_ax_filt += (ax - g_ax_filt) * 0.35;
            g_ax_ok = 1;
        } else {
            g_ax_ok = 0; g_ax_filt = 0;     /* too few samples in the window (e.g. after a stall) */
        }
    } else {
        g_vh_n = 0; g_ax_ok = 0; g_ax_filt = 0;
    }
    /* lateral: centripetal from speed and yaw rate (+ = toward the left) */
    if (have_kmh && have_yaw) ay = (kmh / 3.6) * (yaw_dps * M_PI / 180.0) / G0;

    /* the car's accelerometers replace the computed values once they are known to be good */
    {
        int lon_s, lat_s, src;
        acc_step(&g_acc_lon, F_LONG, F_LONG_QF, g_ax_filt, live && have_kmh && g_ax_ok && kmh > 10, 0.04);
        acc_step(&g_acc_lat, F_LAT, F_LAT_QF, ay, live && have_kmh && have_yaw && kmh > 20, 0.04);
        lon_s = live && g_acc_lon.ok && g_acc_lon.sign;
        lat_s = live && g_acc_lat.ok && g_acc_lat.sign;
        if (lon_s) { ax_out = g_acc_lon.sign * g_acc_lon.filt; have_ax = 1; }
        else { ax_out = g_ax_filt; have_ax = have_kmh && g_ax_ok; }
        if (lat_s) { ay = g_acc_lat.sign * g_acc_lat.filt; have_ay = 1; }
        else have_ay = have_kmh && have_yaw;
        src = lon_s * 2 + lat_s;
        if (src != g_src_logged) {
            g_src_logged = src;
            logf_("g source lon=%s lat=%s", lon_s ? (g_acc_lon.sign > 0 ? "sensor+" : "sensor-") : "speed",
                  lat_s ? (g_acc_lat.sign > 0 ? "sensor+" : "sensor-") : "yaw");
        }
    }

    /* brake: master cylinder pressure in bar, with the stock firmware's own conversion
     * (libjcivdm VDM_UpdateCVD_BrkLevel: raw * 0.032768 - 5.0 MPa; released about 152 = 0) */
    if (have_brk) {
        if (g_fld[F_BRK].raw > g_brk_max) g_brk_max = g_fld[F_BRK].raw;
        brk = g_fld[F_BRK].raw * BRK_BAR_PER_COUNT - BRK_BAR_OFFSET;
        if (brk < 0) brk = 0;
    }
    if (have_kmh && have_rpm) gear = gear_from(kmh, rpm, g_ax_ok && fabs(g_ax_filt) < 0.05);
    tr_put(t, have_thr, thr, have_brk, brk);

    if (!buf) { stats_tick(t, 0); return 0; }   /* no page: sampled for the history and learning only */

    if (temps_ok && g_fld[F_COOL].have && g_fld[F_COOL].raw > 0 && g_fld[F_COOL].raw < 256) snprintf(sct, sizeof sct, "%d", g_fld[F_COOL].raw - 40);
    if (temps_ok && g_fld[F_INTAKE].have && g_fld[F_INTAKE].raw > 0 && g_fld[F_INTAKE].raw < 256) snprintf(sit, sizeof sit, "%d", g_fld[F_INTAKE].raw - 40);
    if (temps_ok && g_fld[F_OUTSIDE].have && g_fld[F_OUTSIDE].raw > 0 && g_fld[F_OUTSIDE].raw < 256) snprintf(sot, sizeof sot, "%d", g_fld[F_OUTSIDE].raw - 40);

#define NUM(have, fmt, v, s) do { if (have) snprintf(s, sizeof s, fmt, v); else strcpy(s, "null"); } while (0)
    {
        char sv[24], sr[24], sg[16], say[24], sax[24], sth[24], sbr[24];
        NUM(have_kmh, "%.2f", kmh, sv);
        NUM(have_rpm, "%.0f", rpm, sr);
        NUM(gear > 0, "%d", gear, sg);
        NUM(have_ay, "%.3f", ay, say);
        NUM(have_ax, "%.3f", ax_out, sax);
        NUM(have_thr, "%.1f", thr, sth);
        NUM(have_brk, "%.1f", brk, sbr);
        char svo[24];
        NUM(g_volt_at && t - g_volt_at < VOLT_STALE_MS, "%.2f", g_volt, svo);   /* from VBS over D-Bus */
        n = snprintf(buf, cap,
                     "{\"t\":%llu,\"smdb\":%d,\"live\":%d,\"v\":%s,\"rpm\":%s,\"gear\":%s,\"ay\":%s,\"ax\":%s,"
                     "\"thr\":%s,\"brk\":%s,\"ct\":%s,\"it\":%s,\"ot\":%s,\"volt\":%s,\"shift\":%d,\"shon\":%d,\"beep\":%d,\"scale\":%d}",
                     (unsigned long long)t, g_map != NULL, live, sv, sr, sg, say, sax, sth, sbr, sct, sit, sot, svo,
                     g_shift_rpm, g_shift_on, g_beep_on, g_scale);
    }
#undef NUM
    stats_tick(t, buf != NULL);
    return (n > 0 && (size_t)n < cap) ? n : 0;
}

/* ---------- WebSocket server (RFC 6455, text frames, one direction of data) ---------- */

#define HANDSHAKE_MS 3000

typedef struct {
    int fd;
    int open;                  /* handshake done */
    uint64_t since;            /* accept time; a handshake must finish within HANDSHAKE_MS */
    unsigned char rx[RX_MAX];
    size_t rxn;
    unsigned char tx[TX_MAX];
    size_t txn;
} client_t;

static client_t g_cl[MAX_CLIENTS];

static void cl_close(client_t *c, const char *why)
{
    if (c->fd >= 0) {
        close(c->fd);
        logf_("client closed (%s)", why);
    }
    c->fd = -1; c->open = 0; c->rxn = 0; c->txn = 0;
}

static void cl_flush(client_t *c)
{
    while (c->txn > 0) {
        ssize_t w = send(c->fd, c->tx, c->txn, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            cl_close(c, "send");
            return;
        }
        memmove(c->tx, c->tx + w, c->txn - (size_t)w);
        c->txn -= (size_t)w;
    }
}

/* Queue one frame; a page that does not keep up loses frames rather than growing a buffer. */
static void cl_send_frame(client_t *c, int opcode, const char *payload, size_t len)
{
    unsigned char hdr[4];
    size_t hl;
    if (c->fd < 0 || len > 65535) return;
    hdr[0] = (unsigned char)(0x80 | opcode);
    if (len < 126) { hdr[1] = (unsigned char)len; hl = 2; }
    else { hdr[1] = 126; hdr[2] = (unsigned char)(len >> 8); hdr[3] = (unsigned char)len; hl = 4; }
    if (c->txn + hl + len > TX_MAX) return;
    memcpy(c->tx + c->txn, hdr, hl);
    memcpy(c->tx + c->txn + hl, payload, len);
    c->txn += hl + len;
    cl_flush(c);
}

static char g_page_report[256];
static uint64_t g_last_page_log;
static int json_int(const char *s, size_t n, const char *key, long *out)   /* "key":<int> in a short flat object */
{
    char buf[256], *p, *e;
    size_t m = n < sizeof buf - 1 ? n : sizeof buf - 1;
    memcpy(buf, s, m); buf[m] = 0;
    p = strstr(buf, key);
    if (!p) return 0;
    p += strlen(key);
    *out = strtol(p, &e, 10);
    return e != p;
}

static void handle_text(const char *s, size_t n)
{
    long v;
    /* settings from the page: {"set":1,"shift":7200,"shon":1,"beep":0} (any subset) */
    if (n >= 8 && !memcmp(s, "{\"set\":1", 8)) {
        if (json_int(s, n, "\"shift\":", &v)) g_shift_rpm = shift_clamp(v);
        if (json_int(s, n, "\"shon\":", &v)) g_shift_on = v != 0;
        if (json_int(s, n, "\"beep\":", &v)) g_beep_on = v != 0;
        if (json_int(s, n, "\"scale\":", &v) && v >= 0 && v <= 2) g_scale = (int)v;
        save_state();
        logf_("shift %d on %d beep %d scale %d", g_shift_rpm, g_shift_on, g_beep_on, g_scale);
        return;
    }
    /* the page reports its drawing rate every 10 s ({"fps":x,"page":"DRIVE",...}). The latest
     * report is kept; it reaches the (flash) log at most every 5 minutes, and the first one at once */
    size_t i, m = n < sizeof g_page_report - 1 ? n : sizeof g_page_report - 1;
    uint64_t t = now_ms();
    for (i = 0; i < m; i++) g_page_report[i] = (s[i] >= 32 && s[i] < 127) ? s[i] : '?';
    g_page_report[m] = 0;
    if (g_last_page_log == 0 || t - g_last_page_log >= 300000) {
        g_last_page_log = t;
        logf_("page %s", g_page_report);
    }
}

static int handshake(client_t *c)
{
    char *req = (char *)c->rx, *k, *e, *end, accept[64], resp[256];
    unsigned char dig[20];
    char src[128];
    static const char GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    int n;
    c->rx[c->rxn] = 0;
    end = strstr(req, "\r\n\r\n");
    if (!end) return c->rxn >= RX_MAX - 1 ? -1 : 0;
    k = strcasestr(req, "\nSec-WebSocket-Key:");
    if (strncmp(req, "GET ", 4) != 0 || !k) return -1;
    k += 19;
    while (*k == ' ') k++;
    e = strstr(k, "\r\n");
    if (!e || e - k > 64 || e - k < 16) return -1;
    n = snprintf(src, sizeof src, "%.*s%s", (int)(e - k), k, GUID);
    sha1((unsigned char *)src, (size_t)n, dig);
    base64(dig, 20, accept);
    n = snprintf(resp, sizeof resp,
                 "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: %s\r\n\r\n", accept);
    if (send(c->fd, resp, (size_t)n, MSG_NOSIGNAL) != n) return -1;
    c->open = 1;
    {   /* bytes after the request (a frame sent at once) stay for the frame parser */
        size_t used = (size_t)(end + 4 - req);
        memmove(c->rx, c->rx + used, c->rxn - used);
        c->rxn -= used;
    }
    logf_("client open");
    {
        static char hist[4 * TR_N + 128];
        int hn = tr_message(hist, sizeof hist);
        if (hn > 0) cl_send_frame(c, 1, hist, (size_t)hn);
    }
    return 1;
}

/* Parse client frames (always masked); text is logged, ping answered, close closes. */
static void parse_frames(client_t *c)
{
    for (;;) {
        unsigned char *p = c->rx;
        size_t need = 2, len, i;
        int op, masked;
        if (c->rxn < 2) return;
        op = p[0] & 0x0f; masked = p[1] & 0x80; len = p[1] & 0x7f;
        if (len == 126) { need = 4; if (c->rxn < 4) return; len = (size_t)p[2] << 8 | p[3]; }
        else if (len == 127) { cl_close(c, "frame too large"); return; }
        if (!masked) { cl_close(c, "unmasked frame"); return; }
        if (len > RX_MAX - 8) { cl_close(c, "frame too large"); return; }
        if (c->rxn < need + 4 + len) return;
        for (i = 0; i < len; i++) p[need + 4 + i] ^= p[need + (i & 3)];
        if (op == 8) { cl_send_frame(c, 8, "", 0); cl_close(c, "close frame"); return; }
        if (op == 9) {
            cl_send_frame(c, 10, (const char *)p + need + 4, len);
            if (c->fd < 0) return;           /* the send closed the connection: buffers are reset */
        }
        if (op == 1) handle_text((const char *)p + need + 4, len);
        memmove(c->rx, c->rx + need + 4 + len, c->rxn - (need + 4 + len));
        c->rxn -= need + 4 + len;
    }
}

static void cl_read(client_t *c)
{
    ssize_t r;
    if (c->rxn >= RX_MAX - 1) { cl_close(c, "rx full"); return; }
    r = recv(c->fd, c->rx + c->rxn, RX_MAX - 1 - c->rxn, MSG_DONTWAIT);
    if (r == 0) { cl_close(c, "eof"); return; }
    if (r < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) cl_close(c, "recv"); return; }
    c->rxn += (size_t)r;
    if (!c->open) {
        int h = handshake(c);
        if (h < 0) { cl_close(c, "bad handshake"); return; }
        if (h == 0) return;
    }
    if (c->rxn) parse_frames(c);
}

static volatile sig_atomic_t g_stop;
static int g_wake[2] = {-1, -1};   /* self-pipe: a signal between the g_stop check and poll() still wakes it */
static void on_term(int s)
{
    int e = errno;
    (void)s;
    g_stop = 1;
    if (g_wake[1] >= 0) { ssize_t w = write(g_wake[1], "x", 1); (void)w; }
    errno = e;
}

int main(int argc, char **argv)
{
    int port = 52764, period = 50, ls, i, one = 1, was_open = 0;
    long idle_after = 60000;   /* ms after start: from then on sampled without a page too (boot first) */
    struct sockaddr_in a;
    uint64_t next_tick = 0, started;
    for (i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--shm")) g_shm_path = argv[i + 1];
        else if (!strcmp(argv[i], "--port")) port = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--log")) g_log_path = argv[i + 1];
        else if (!strcmp(argv[i], "--state")) g_state_path = argv[i + 1];
        else if (!strcmp(argv[i], "--pid")) g_pid_path = argv[i + 1];
        else if (!strcmp(argv[i], "--dbus")) g_dbus_path = argv[i + 1];
        else if (!strcmp(argv[i], "--period-ms")) period = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--idle-after-ms")) idle_after = atol(argv[i + 1]);   /* < 0: only with a page */
        else { fprintf(stderr, "unknown argument %s\n", argv[i]); return 2; }
    }
    /* the speed slope needs several samples inside its 500 ms window */
    if (strlen(g_dbus_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) { fprintf(stderr, "--dbus path too long\n"); return 2; }
    if (period < 20 || period > 200 || port < 1024 || port > 65535) { fprintf(stderr, "bad arguments\n"); return 2; }
    if (pipe2(g_wake, O_NONBLOCK | O_CLOEXEC) != 0) { fprintf(stderr, "pipe failed\n"); return 1; }
    mkdir_parent(g_log_path);
    mkdir_parent(g_state_path);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGBUS, on_bus);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    for (i = 0; i < MAX_CLIENTS; i++) g_cl[i].fd = -1;
    tr_init();
    load_state();

    ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ls < 0) { logf_("socket failed errno=%d", errno); return 1; }
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 4) != 0) {
        logf_("bind/listen 127.0.0.1:%d failed errno=%d", port, errno);
        return 1;
    }
    g_period_ms = period;
    started = now_ms();
    logf_("start port=%d period=%dms idle_after=%ldms shm=%s", port, period, idle_after, g_shm_path);
    {   /* for "meters off" (car/lib.sh meters_stop) */
        FILE *pf = fopen(g_pid_path, "w");
        if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }
    }

    while (!g_stop) {
        struct pollfd pf[3 + MAX_CLIENTS];
        int np = 0, any_open = 0, timeout = -1, sampling;
        uint64_t t;
        pf[np].fd = ls; pf[np].events = POLLIN; np++;
        pf[np].fd = g_wake[0]; pf[np].events = POLLIN; np++;
        pf[np].fd = g_db_fd; pf[np].events = POLLIN; np++;   /* -1 while not connected: ignored by poll */
        for (i = 0; i < MAX_CLIENTS; i++) {
            if (g_cl[i].fd < 0) continue;
            pf[np].fd = g_cl[i].fd;
            pf[np].events = (short)(POLLIN | (g_cl[i].txn ? POLLOUT : 0));
            np++;
            if (g_cl[i].open) any_open = 1;
        }
        t = now_ms();
        for (i = 0; i < MAX_CLIENTS; i++) {   /* handshake deadlines also bound the wait */
            if (g_cl[i].fd < 0 || g_cl[i].open) continue;
            if (t >= g_cl[i].since + HANDSHAKE_MS) timeout = 0;
            else if (timeout < 0 || (int)(g_cl[i].since + HANDSHAKE_MS - t) < timeout) timeout = (int)(g_cl[i].since + HANDSHAKE_MS - t);
        }
        /* voltage: connect while a page is open (retry every 5 s); ask again every 5 s */
        if (any_open && g_db_fd < 0 && t >= g_db_next_try) db_connect();
        if (any_open && g_db_running && t >= g_db_next_get) { db_ask_voltage(); g_db_next_get = t + 5000; }
        if (any_open && g_db_fd < 0) {
            int w = (int)(g_db_next_try > t ? g_db_next_try - t : 0);
            if (timeout < 0 || w < timeout) timeout = w;
        }
        if (was_open && !any_open) {   /* the last page left */
            if (g_db_fd >= 0) { db_close("no page"); g_db_next_try = 0; }   /* idle again: no bus traffic */
            save_state();
            if (g_page_report[0]) logf_("page last %s", g_page_report);
            acc_report("lon", &g_acc_lon); acc_report("lat", &g_acc_lat);   /* what the drive taught */
            probe_report();
        }
        was_open = any_open;
        /* sampled while a page is open, and without one once the boot is over: the TRACE history and
         * the learning then cover the whole drive (shared memory reads only, no bus, no flash) */
        sampling = any_open || (idle_after >= 0 && t >= started + (uint64_t)idle_after);
        if (sampling) {
            int tick_wait;
            if (next_tick == 0 || next_tick < t) next_tick = t;
            tick_wait = (int)(next_tick - t);
            if (timeout < 0 || tick_wait < timeout) timeout = tick_wait;
        } else {
            if (next_tick) {   /* sampling stopped (before the end of the boot delay) */
                motion_reset();   /* what follows a gap must not use old history */
                /* values that changed while nobody looked are not "fresh changes" when a page
                 * comes back: the first sample after the gap is only a new baseline */
                reset_baseline();
            }
            next_tick = 0;
            if (idle_after >= 0) {   /* wake up when the boot delay ends */
                int w = (int)(started + (uint64_t)idle_after - t);
                if (timeout < 0 || w < timeout) timeout = w;
            }
        }
        if (poll(pf, (nfds_t)np, timeout) < 0 && errno != EINTR) { logf_("poll errno=%d", errno); break; }
        if (g_stop) break;
        if (g_db_fd >= 0 && (pf[2].revents & (POLLIN | POLLERR | POLLHUP))) db_read();

        if (pf[0].revents & POLLIN) {
            int fd = accept4(ls, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd >= 0) {
                int slot = -1;
                for (i = 0; i < MAX_CLIENTS; i++) if (g_cl[i].fd < 0) { slot = i; break; }
                if (slot < 0) {   /* full: drop the oldest unfinished handshake, else the oldest page
                                   * (one dashboard at a time is expected; a left-over socket must not
                                   * lock the newest one out) */
                    for (i = 0; i < MAX_CLIENTS; i++)
                        if (!g_cl[i].open && (slot < 0 || g_cl[i].since < g_cl[slot].since)) slot = i;
                    if (slot < 0)
                        for (i = 0; i < MAX_CLIENTS; i++)
                            if (slot < 0 || g_cl[i].since < g_cl[slot].since) slot = i;
                    if (slot >= 0) cl_close(&g_cl[slot], "replaced by a newer connection");
                }
                if (slot < 0) close(fd);
                else {
                    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    g_cl[slot].fd = fd; g_cl[slot].open = 0; g_cl[slot].rxn = 0; g_cl[slot].txn = 0;
                    g_cl[slot].since = now_ms();
                }
            }
        }
        for (i = 0; i < MAX_CLIENTS; i++) {
            int j;
            if (g_cl[i].fd < 0) continue;
            for (j = 3; j < np; j++) {
                if (pf[j].fd != g_cl[i].fd) continue;
                if (pf[j].revents & (POLLERR | POLLHUP | POLLNVAL)) { cl_close(&g_cl[i], "hangup"); break; }
                if (pf[j].revents & POLLOUT) cl_flush(&g_cl[i]);
                if (g_cl[i].fd >= 0 && (pf[j].revents & POLLIN)) cl_read(&g_cl[i]);
                break;
            }
        }
        t = now_ms();
        for (i = 0; i < MAX_CLIENTS; i++)
            if (g_cl[i].fd >= 0 && !g_cl[i].open && t >= g_cl[i].since + HANDSHAKE_MS) cl_close(&g_cl[i], "handshake timeout");
        if (sampling && next_tick && t >= next_tick) {
            char frame[512];
            int n = build_frame(any_open ? frame : NULL, sizeof frame, t);
            for (i = 0; i < MAX_CLIENTS; i++)
                if (g_cl[i].fd >= 0 && g_cl[i].open && n > 0) cl_send_frame(&g_cl[i], 1, frame, (size_t)n);
            next_tick += (uint64_t)period;
            if (next_tick < t) next_tick = t + (uint64_t)period;
        }
    }
    for (i = 0; i < MAX_CLIENTS; i++) if (g_cl[i].fd >= 0) cl_close(&g_cl[i], "stop");
    save_state();
    unlink(g_pid_path);
    logf_("stop");
    smdb_unmap();
    return 0;
}
