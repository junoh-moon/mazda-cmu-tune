/*
 * cmu-tune meters daemon (CMU, ARMv7, glibc of firmware 74.00.324; also builds on a host for tests).
 *
 * Reads vehicle values from the stock SMDB shared memory "vdm_vdt_current_data" and serves them to
 * the dashboard page (Opera) over a WebSocket on 127.0.0.1.
 *
 * Battery voltage is not in the SMDB: it is listened to on the service D-Bus (see "battery voltage").
 * FUEL reads two more stock databases the same way (vdm_history_data, vdm; see "FUEL page").
 *
 * Safety rules (see PHASE2_KO.md):
 *   - The SMDB is only mapped read-only. Its POSIX semaphore is never opened or taken: a reader that
 *     dies while holding it blocks the VDT writer and the Service Manager resets the unit (mazda-aa-dr
 *     field trial 2026-10-04). Aligned 32-bit reads cannot tear on ARM; values from one tick are not
 *     guaranteed to come from one writer update, which is fine for a display.
 *   - The only child is the log gzip (sh + busybox gzip, nice 19; see "log files"); no other process is
 *     signalled; nothing is written outside our own logs and state.
 *   - Without a page the daemon samples the SMDB (TRACE history, learning, FUEL) as soon as the
 *     database is mapped and valid (looked for every 2 s); frames and D-Bus stay page-only. Flash
 *     writes of the state file wait until 60 s after start (--idle-after-ms, the boot); the log gets
 *     the 2-minute report, the moment the SMDB became ready and a few rate-limited event lines.
 *
 * SMDB layout (checked in the firmware VM with the stock smdb-write, PHASE2_KO.md):
 *   u32 total_size, u32 entry_count, u32, u32, then entry_count records of
 *   { u32 name_offset, u32 size, u32 type (1 = int, 3 = binary), u32 data_offset }.
 * Entries are looked up by name; nothing depends on fixed offsets.
 *
 * Usage: cmumetersd [--shm PATH] [--port N] [--log PATH] [--state PATH] [--pid PATH] [--dbus SOCKET] [--idle-after-ms N]
 *                   [--period-ms N] [--report-ms N] [--shm-history PATH] [--shm-vdm PATH] [--minute-ms N]
 *   --idle-after-ms N: < 0 = sample only while a page is open; >= 0 = also without a page from the
 *                      moment the SMDB is ready, with no state-file writes before start + N ms
 *   --report-ms N:     the period of the meters.txt report (default 120000; shorter for tests)
 *   --shm-history, --shm-vdm: the stock EEM databases read for FUEL (TOTAL AVG; per-drive values, log only)
 *   --minute-ms N:     the length of a FUEL chart minute (default 60000; shorter for tests)
 *   --ds-replay FILE:  tests only: the downshift rules over recorded samples, then exit (see ds_replay)
 *   --log-segment N, --log-budget N (bytes, every log), --log-floor-mb N, --log-mark-ms N: tests only (see "log files")
 *   --proc DIR:        tests only: a stand-in for /proc where the browser's CPU use is read (see "browser's CPU use")
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/file.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS 3
#define RX_MAX 2048
#define TX_MAX 8192        /* fits the TRACE history message (about 3.7 KB), the FUEL message and frames behind it */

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

/* ---------- log files ----------
 * meters.txt, meters.txt.slip and meters.txt.ds are each appended to a live file. Past its segment
 * size the live file is renamed to a closed segment <log>.NNNNNN (6 digits, counting up; the
 * highest is the newest). Closed segments are gzipped one at a time by a child (sh and the
 * firmware's busybox gzip at nice 19, idle I/O class; the 20 Hz loop only reaps it with WNOHANG):
 * the copy goes to <seg>.gz.tmp.PID, is tested, read back and compared with the segment, synced,
 * renamed to <seg>.gz and synced; only then is the plain segment removed. A power cut at any step
 * leaves the plain segment (gzipped again) and at most stray temp files (removed at start).
 * When a log's closed segments (plain and .gz) exceed its budget, the oldest are deleted.
 * SAVE LOGS (car/menu) creates <dir>/.saving: while it is there (at most LOG_MARK_MS) nothing
 * is rotated, gzipped or deleted. Each rotation, gzip and pruning first creates a *.busy.PID file,
 * then looks for the mark (stops if it is there) and removes the busy file only when done:
 * SAVE LOGS makes its mark first, then waits until no busy file of a live process is left.
 * Below LOG_FLOOR_MB free on the log partition (data_persist, shared with the stock system and
 * mazda-aa-dr) lines are counted and dropped instead of written, until LOG_RESUME_MB is free.
 * Budgets (closed segments, .gz): meters.txt 1.5 MB, .slip 5 MB, .ds 10 MB (PHASE2_KO.md, logs). */
enum { LG_MAIN, LG_SLIP, LG_DS, LG_N };
typedef struct { char path[600]; long long seg, budget; unsigned last; } lg_t;   /* last: the newest number given */
static lg_t g_lg[LG_N] = {
    {"", 65536, 1536LL * 1024, 0}, {"", 131072, 5LL * 1024 * 1024, 0}, {"", 262144, 10LL * 1024 * 1024, 0}
};
#define LOG_FLOOR_MB 64
#define LOG_RESUME_MB 72
#define LOG_MARK_MS 600000        /* a SAVE LOGS mark older than this is left over from a cut-off run */
#define LOG_MAINT_MS 30000        /* budget and gzip look at the folder this often (and after a rotation) */
#define LOG_GZ_MAX_MS 300000      /* a gzip child running longer is stopped (the segment stays plain) */
#define LOG_GZ_HOLD_MS 600000     /* after a failed gzip */
static char g_log_dir[600], g_mark_path[640];
static long long g_floor = (long long)LOG_FLOOR_MB << 20, g_resume = (long long)LOG_RESUME_MB << 20;
static uint64_t g_mark_ms = LOG_MARK_MS, g_mark_seen, g_space_t, g_maint_next, g_gz_t0, g_gz_hold;
static int g_low, g_maint_now, g_mark_stale;
static long g_low_dropped;
static pid_t g_gz_pid;
static char g_gz_seg[640];

static const char *base_name(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }

static void lg_write(int k, const char *fmt, va_list ap);
static void lg_line(int k, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    lg_write(k, fmt, ap);
    va_end(ap);
}

/* SAVE LOGS is copying: its mark is there (a mark seen for LOG_MARK_MS is a left-over: removed) */
static int log_saving(void)
{
    struct stat st;
    uint64_t t = now_ms();
    if (stat(g_mark_path, &st) != 0) { g_mark_seen = 0; return 0; }
    if (!g_mark_seen) { g_mark_seen = t ? t : 1; return 1; }
    if (t - g_mark_seen < g_mark_ms) return 1;
    unlink(g_mark_path);
    g_mark_seen = 0; g_mark_stale = 1;   /* logged by log_maint */
    return 0;
}

/* enough room on the log partition (looked at every 10 s); the pause and the resume are logged */
static int log_space_ok(void)
{
    struct statvfs v;
    uint64_t t = now_ms();
    if (g_space_t && t - g_space_t < 10000) return !g_low;
    g_space_t = t ? t : 1;
    if (statvfs(g_log_dir, &v) == 0) {
        long long fr = (long long)v.f_bavail * (long long)v.f_frsize;
        if (!g_low && fr < g_floor) {
            g_low = 1; g_low_dropped = 0;
            lg_line(LG_MAIN, "logs paused: %lld MB free on the log partition (below %lld MB)", fr >> 20, g_floor >> 20);
        } else if (g_low && fr >= g_resume) {
            g_low = 0;
            lg_line(LG_MAIN, "logs resumed: %lld MB free; %ld lines were dropped", fr >> 20, g_low_dropped);
        }
    }
    return !g_low;
}

typedef struct { unsigned seq; long long plain, gz; unsigned char has_plain, has_gz; } seg_t;   /* plain, gz: bytes */
static int seg_cmp(const void *a, const void *b)
{
    unsigned x = ((const seg_t *)a)->seq, y = ((const seg_t *)b)->seq;
    return x < y ? -1 : x > y;
}

/* the closed segments of log k by number (oldest first): *out is malloc'd (NULL when none).
 * clean: also remove gzip temp files a stopped child left (at start only). -1 when unreadable. */
static int seg_list(int k, seg_t **out, int clean)
{
    const char *base = base_name(g_lg[k].path);
    size_t bl = strlen(base);
    DIR *d;
    struct dirent *e;
    seg_t *v = NULL;
    int n = 0, cap = 0, i, j;
    *out = NULL;
    if (!(d = opendir(g_log_dir))) return -1;
    while ((e = readdir(d))) {
        const char *p = e->d_name, *q;
        char full[1300];
        struct stat st;
        int gz;
        if (strncmp(p, base, bl) || p[bl] != '.') continue;
        q = p + bl + 1;
        if (clean && (!strncmp(q, "prune.busy.", 11) || !strncmp(q, "rotate.busy.", 12))) {   /* cut off */
            snprintf(full, sizeof full, "%s/%s", g_log_dir, p);
            unlink(full);
            continue;
        }
        for (i = 0; i < 6 && q[i] >= '0' && q[i] <= '9'; i++) ;
        if (i < 6) continue;
        snprintf(full, sizeof full, "%s/%s", g_log_dir, p);
        if (!strncmp(q + 6, ".gz.tmp.", 8) || !strncmp(q + 6, ".gz.busy.", 9)) { if (clean) unlink(full); continue; }
        if (q[6] == 0) gz = 0;
        else if (!strcmp(q + 6, ".gz")) gz = 1;
        else continue;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (n == cap) {
            seg_t *nv = realloc(v, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *v);
            if (!nv) break;
            v = nv;
        }
        memset(&v[n], 0, sizeof v[n]);
        v[n].seq = (unsigned)strtoul(q, NULL, 10);
        if (gz) { v[n].gz = (long long)st.st_size; v[n].has_gz = 1; }
        else { v[n].plain = (long long)st.st_size; v[n].has_plain = 1; }
        n++;
    }
    closedir(d);
    if (!n) { free(v); return 0; }
    qsort(v, (size_t)n, sizeof *v, seg_cmp);
    for (i = 0, j = 0; i < n; i++) {   /* a plain segment and its .gz (a cut-off gzip): one entry */
        if (j && v[j - 1].seq == v[i].seq) {
            v[j - 1].plain += v[i].plain; v[j - 1].gz += v[i].gz;
            v[j - 1].has_plain |= v[i].has_plain; v[j - 1].has_gz |= v[i].has_gz;
        }
        else v[j++] = v[i];
    }
    *out = v;
    return j;
}

/* the live file of log k becomes the next closed segment (never over an existing one) */
static void lg_rotate(int k)
{
    seg_t *s;
    int n = seg_list(k, &s, 0), tries;
    unsigned seq = n > 0 ? s[n - 1].seq + 1 : 1;
    char seg[640], gz[650];
    if (seq <= g_lg[k].last) seq = g_lg[k].last + 1;   /* never a number again after SAVE LOGS took them all */
    struct stat st;
    free(s);
    if (n < 0) return;
    for (tries = 0; tries < 100; tries++, seq++) {
        if (seq > 999999) return;   /* numbers used up: the live file just grows (and is still exported) */
        snprintf(seg, sizeof seg, "%.600s.%06u", g_lg[k].path, seq);
        snprintf(gz, sizeof gz, "%s.gz", seg);
        if (stat(seg, &st) != 0 && stat(gz, &st) != 0) break;
    }
    if (tries < 100 && rename(g_lg[k].path, seg) == 0) { g_lg[k].last = seq; g_maint_now = 1; }
}

static void lg_write(int k, const char *fmt, va_list ap)
{
    struct stat st;
    FILE *f;
    if (!g_lg[k].path[0]) return;
    if (stat(g_lg[k].path, &st) == 0 && st.st_size >= g_lg[k].seg && !log_saving()) {   /* busy file, then the mark again */
        char busy[700];
        FILE *bf;
        snprintf(busy, sizeof busy, "%s.rotate.busy.%d", g_lg[LG_MAIN].path, (int)getpid());
        if ((bf = fopen(busy, "w"))) fclose(bf);
        if (!log_saving()) lg_rotate(k);
        unlink(busy);
    }
    f = fopen(g_lg[k].path, "a");
    if (!f) return;
    fprintf(f, "%llu ", (unsigned long long)now_ms());
    vfprintf(f, fmt, ap);
    fputc('\n', f);
    fclose(f);
}

static void vlog_to(int k, const char *fmt, va_list ap)
{
    if (!log_space_ok()) { g_low_dropped++; return; }
    lg_write(k, fmt, ap);
}

static void logf_(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog_to(LG_MAIN, fmt, ap);
    va_end(ap);
}

/* the paths of the three logs, from --log */
static void log_init(const char *log)
{
    static const char *const ext[LG_N] = {"", ".slip", ".ds"};
    const char *sl = strrchr(log, '/');
    int k;
    if (!sl) snprintf(g_log_dir, sizeof g_log_dir, ".");
    else if (sl == log) snprintf(g_log_dir, sizeof g_log_dir, "/");
    else snprintf(g_log_dir, sizeof g_log_dir, "%.*s", (int)(sl - log), log);
    snprintf(g_mark_path, sizeof g_mark_path, "%s/.saving", g_log_dir);
    for (k = 0; k < LG_N; k++) snprintf(g_lg[k].path, sizeof g_lg[k].path, "%s%s", log, ext[k]);
}

/* once the pid file is ours: the old single previous file (<log>.1, up to 0.7.6) becomes a closed
 * segment; temp files of a stopped gzip go; then the folder is looked at */
static void log_start(void)
{
    int k;
    for (k = 0; k < LG_N; k++) {
        char old[620], seg[640];
        struct stat st;
        seg_t *s;
        int n = seg_list(k, &s, 1), i;
        unsigned seq = 1;
        snprintf(old, sizeof old, "%.600s.1", g_lg[k].path);
        if (n >= 0 && stat(old, &st) == 0 && S_ISREG(st.st_mode)) {
            for (i = 0; i < n; i++) if (s[i].seq == seq) seq++;   /* the first free number (they are sorted) */
            snprintf(seg, sizeof seg, "%.600s.%06u", g_lg[k].path, seq);
            if (stat(seg, &st) != 0) rename(old, seg);
        }
        free(s);
    }
    g_maint_now = 1;
}

/* the gzip child (see "log files"): $1 the segment, $2 the SAVE LOGS mark. Exit 3: SAVE LOGS runs. */
static const char GZ_SH[] =
    "PATH=/bin:/usr/bin:/sbin:/usr/sbin:$PATH\n"
    "f=$1; t=$f.gz.tmp.$$; b=$f.gz.busy.$$\n"
    ": > \"$b\" || exit 1\n"
    "if [ -e \"$2\" ]; then rm -f \"$b\"; exit 3; fi\n"
    "rc=1\n"
    "if gzip -c \"$f\" > \"$t\" && gzip -t \"$t\" && gzip -dc \"$t\" | cmp -s - \"$f\" &&\n"
    "    { fsync \"$t\" 2>/dev/null || sync; } && mv -f \"$t\" \"$f.gz\" && sync; then\n"
    "    rm -f \"$f\" && rc=0\n"
    "fi\n"
    "rm -f \"$t\" \"$b\"; exit $rc\n";

static void gz_start(const char *seg)
{
    pid_t p = fork();
    if (p < 0) { g_gz_hold = now_ms() + 60000; return; }
    if (p == 0) {   /* only async-signal-safe calls until exec */
        int fd;
        setpgid(0, 0);   /* sh and its gzip: stopped together if they hang */
        setpriority(PRIO_PROCESS, 0, 19);
#ifdef SYS_ioprio_set
        syscall(SYS_ioprio_set, 1, 0, 3 << 13);   /* IOPRIO_WHO_PROCESS, this process: IOPRIO_CLASS_IDLE */
#endif
        fd = open("/dev/null", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
        for (fd = 3; fd < 1024; fd++) close(fd);
        signal(SIGPIPE, SIG_DFL); signal(SIGTERM, SIG_DFL); signal(SIGINT, SIG_DFL); signal(SIGBUS, SIG_DFL);
        execl("/bin/sh", "sh", "-c", GZ_SH, "cmutune-gz", seg, g_mark_path, (char *)NULL);
        _exit(127);
    }
    g_gz_pid = p; g_gz_t0 = now_ms();
    snprintf(g_gz_seg, sizeof g_gz_seg, "%s", seg);
}

/* the child's temp file (sh's $$ is the child's pid): gone with it, also when it was killed */
static void gz_reaped(void)
{
    char t[700];
    snprintf(t, sizeof t, "%s.gz.tmp.%d", g_gz_seg, (int)g_gz_pid);
    unlink(t);
    snprintf(t, sizeof t, "%s.gz.busy.%d", g_gz_seg, (int)g_gz_pid);
    unlink(t);
    g_gz_pid = 0;
}

/* at stop: the gzip child goes with the daemon (its segment stays plain), waited for up to 2 s */
static void gz_stop(void)
{
    int st, k;
    if (g_gz_pid <= 0) return;
    kill(-g_gz_pid, SIGKILL); kill(g_gz_pid, SIGKILL);   /* the group: sh and its gzip */
    for (k = 0; k < 100; k++) {
        pid_t r = waitpid(g_gz_pid, &st, WNOHANG);
        if (r == g_gz_pid || r < 0) { gz_reaped(); return; }
        usleep(20000);
    }
}

/* from the main loop: reap the gzip child (never waits), keep the budgets, start the next gzip */
static void log_maint(uint64_t t)
{
    int k;
    if (g_gz_pid > 0) {
        int st;
        pid_t r = waitpid(g_gz_pid, &st, WNOHANG);
        if (r == 0) {
            if (t - g_gz_t0 < LOG_GZ_MAX_MS) return;
            kill(-g_gz_pid, SIGKILL); kill(g_gz_pid, SIGKILL);   /* hung: the segment stays plain; temp file removed when reaped */
            logf_("log gzip of %s stopped after %d s", base_name(g_gz_seg), LOG_GZ_MAX_MS / 1000);
            g_gz_hold = t + LOG_GZ_HOLD_MS;
            g_gz_t0 = t;   /* reaped by a later call */
            return;
        }
        if (r == g_gz_pid) {
            int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            if (rc != 0 && rc != 3 && rc != 128 + SIGKILL) {
                logf_("log gzip of %s failed (exit %d): kept plain, tried again in %d min", base_name(g_gz_seg), rc,
                      LOG_GZ_HOLD_MS / 60000);
                g_gz_hold = t + LOG_GZ_HOLD_MS;
            }
        }
        gz_reaped(); g_maint_now = 1;
    }
    if (g_mark_stale) {
        g_mark_stale = 0;
        logf_("log: a SAVE LOGS mark older than %llu s was removed", (unsigned long long)(g_mark_ms / 1000));
    }
    if (!g_maint_now && t < g_maint_next) return;
    g_maint_now = 0; g_maint_next = t + LOG_MAINT_MS;
    if (log_saving()) return;
    for (k = 0; k < LG_N; k++) {
        seg_t *s;
        int n = seg_list(k, &s, 0), i, first = 0;
        long long sum = 0, freed = 0, cost;
        /* a plain segment waiting for gzip counts as a quarter (what it becomes), unless gzip fails */
#define SEG_COST(x) ((x).gz + (!(x).has_gz && t >= g_gz_hold ? (x).plain / 4 : (x).plain))
        for (i = 0; i < n; i++) sum += SEG_COST(s[i]);
        if (n > 1 && sum > g_lg[k].budget) {   /* busy file, then the mark (see "log files") */
            char busy[700];
            snprintf(busy, sizeof busy, "%s.prune.busy.%d", g_lg[LG_MAIN].path, (int)getpid());
            FILE *bf = fopen(busy, "w");
            if (bf) fclose(bf);
            if (log_saving()) { unlink(busy); free(s); return; }
            while (first < n - 1 && sum > g_lg[k].budget) {   /* the oldest go; the newest closed one stays */
                char seg[640], gz[650];
                snprintf(seg, sizeof seg, "%.600s.%06u", g_lg[k].path, s[first].seq);
                snprintf(gz, sizeof gz, "%s.gz", seg);
                unlink(seg); unlink(gz);
                cost = SEG_COST(s[first]);
                sum -= cost; freed += s[first].plain + s[first].gz; first++;
            }
            unlink(busy);
        }
#undef SEG_COST
        if (first)
            logf_("log %s: %d oldest segments deleted (%lld bytes; budget %lld)", base_name(g_lg[k].path), first, freed,
                  g_lg[k].budget);
        if (!g_gz_pid && t >= g_gz_hold)
            for (i = first; i < n; i++)
                if (s[i].has_plain) {
                    char seg[640];
                    snprintf(seg, sizeof seg, "%.600s.%06u", g_lg[k].path, s[i].seq);
                    gz_start(seg);
                    break;
                }
        free(s);
    }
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
       F_FUEL, F_ODO, F_COUNT };
static const char *const FIELD_NAMES[F_COUNT] = {
    "VehicleSpeed", "EngineSpeed", "YawRate", "AccelPedalPosition", "BrakePressure",
    "LongitudinalAccelerometer", "EngClnt_Te_Actl", "DR_IntakeAirTemp", "Out-CarTemperature",
    "LateralAcceleration", "LongitudinalAccelerometer_Qf", "LateralAccelaration_Qf",   /* sic: the stock name */
    "FuelPulse", "Odocount"   /* 8-bit rolling counters, written by VDM_UpdateCVD_FuelPulse / _Odocount */
};
/* vdm_history_data (EEM, persisted on flash by the stock SMDB): the cluster's cumulative average as the
 * stock EEM service stores it on every valid CmltAvlFuelE_D_HEC (VDM_UpdateCurrCumAvgFuelEff) */
enum { H_TOTAL, H_COUNT };
static const char *const HIST_NAMES[H_COUNT] = { "HVD_CumAvgFuelEff_curr" };
/* vdm (EEM): the stock per-drive fuel and distance, logged for comparison only */
enum { V_FUEL, V_DIST, V_AVL, V_COUNT };
static const char *const VDM_NAMES[V_COUNT] = { "PID_Drv1AmntFuel_curr", "PID_Drv1Dstnc_curr", "Drv1AvlFuelE" };

#define DB_MAXF 16
typedef struct {
    const char *path, *tag;
    const char *const *names;
    int n, nreq;                       /* names; the first nreq must be present to map */
    void (*on_unmap)(void);
    const unsigned char *map;
    size_t len;
    ino_t ino;
    int32_t off[DB_MAXF];              /* data offset, -1 = not in this database */
    uint64_t next_map_try, next_inode_check;
} smdb_t;

static void main_unmapped(void);
static smdb_t g_cur = { "/dev/shm/smdb_vdm_vdt_current_data", "current", FIELD_NAMES, F_COUNT, 2, main_unmapped,
                        NULL, 0, 0, {0}, 0, 0 };
static smdb_t g_hist = { "/dev/shm/smdb_vdm_history_data", "history", HIST_NAMES, H_COUNT, 1, NULL,
                         NULL, 0, 0, {0}, 0, 0 };
static smdb_t g_vdm = { "/dev/shm/smdb_vdm", "vdm", VDM_NAMES, V_COUNT, 1, NULL, NULL, 0, 0, {0}, 0, 0 };
/* candidate signals for later pages, in the current database by name in the stock tables but never seen in
 * a stock log of this car: only watched, their min / max / change count in the 2-minute report. A name the
 * database does not have (or not as a 4-byte int) reads "-"; nothing else depends on them */
enum { C_COUNT = 7 };
static const char *const CAND_NAMES[C_COUNT] = { "DR_ClutchSW", "DR_NeutralSW", "SteeringWheel", "DR_Slope", "EngineLoad",
                                                 "FuelGaugePosition", "TransmissionGearPosition" };
static smdb_t g_cand = { "/dev/shm/smdb_vdm_vdt_current_data", "candidates", CAND_NAMES, C_COUNT, 0, NULL, NULL, 0, 0, {0}, 0, 0 };
static struct { int32_t min, max, last; int n, chg, seen; } g_cv[C_COUNT];

static int smdb_read(smdb_t *db, int f, int32_t *v);
/* every sampling tick */
static void cand_step(void)
{
    int k;
    int32_t v;
    for (k = 0; k < C_COUNT; k++) {
        if (!smdb_read(&g_cand, k, &v)) continue;
        if (!g_cv[k].n || v < g_cv[k].min) g_cv[k].min = v;
        if (!g_cv[k].n || v > g_cv[k].max) g_cv[k].max = v;
        if (g_cv[k].seen && v != g_cv[k].last) g_cv[k].chg++;
        g_cv[k].last = v; g_cv[k].seen = 1; g_cv[k].n++;
    }
}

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

static void smdb_unmap(smdb_t *db)
{
    if (db->on_unmap) db->on_unmap();
    if (db->map) munmap((void *)db->map, db->len);
    db->map = NULL; db->len = 0;
}

static uint32_t rd32(const unsigned char *p) { uint32_t v; memcpy(&v, p, 4); return v; }

/* Fill in the data offset of every field still unknown (-1). Called while the SIGBUS guard is armed. */
static void discover(smdb_t *db, const unsigned char *m, uint32_t total, uint32_t count)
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
        for (i = 0; i < db->n; i++)
            if (db->off[i] < 0 && strcmp((const char *)(m + no), db->names[i]) == 0) db->off[i] = (int32_t)dof;
    }
}

/* Map and validate the database; on any doubt leave it unmapped (the page then shows --). */
static int smdb_map(smdb_t *db)
{
    struct stat st;
    int fd, i;
    uint32_t total, count;
    const unsigned char *m;
    fd = open(db->path, O_RDONLY | O_CLOEXEC);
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
    for (i = 0; i < db->n; i++) db->off[i] = -1;
    discover(db, m, total, count);
    g_bus_armed = 0;
    /* a database still being filled (or another layout) has not got its key entries yet: retry */
    for (i = 0; i < db->nreq; i++) {
        if (db->off[i] < 0) {
            munmap((void *)m, (size_t)st.st_size);
            return -1;
        }
    }
    db->map = m; db->len = (size_t)st.st_size; db->ino = st.st_ino;
    if (db == &g_cur)
        logf_("smdb mapped size=%u entries=%u speed@%d rpm@%d fuel@%d odo@%d", total, count, db->off[F_SPEED], db->off[F_RPM],
              db->off[F_FUEL], db->off[F_ODO]);
    else
        logf_("smdb %s mapped size=%u entries=%u %s@%d", db->tag, total, count, db->names[0], db->off[0]);
    return 0;
}

/* 1 and *v set when the field is present. A database that was removed or re-created (another
 * inode at the path) is dropped and mapped again, so stale memory is never read for long. */
static int smdb_read(smdb_t *db, int f, int32_t *v)
{
    struct stat st;
    uint64_t t0 = now_ms();
    if (db->map && t0 >= db->next_inode_check) {
        db->next_inode_check = t0 + 2000;
        if (stat(db->path, &st) != 0 || st.st_ino != db->ino || (size_t)st.st_size != db->len) {
            logf_("smdb %s changed or gone; re-mapping", db->tag);
            smdb_unmap(db);
        } else {
            int i, missing = 0;
            for (i = 0; i < db->n; i++) if (db->off[i] < 0) missing = 1;
            if (missing) {   /* entries written after we mapped: look again */
                g_bus_armed = 1;
                if (sigsetjmp(g_bus_jmp, 1)) { g_bus_armed = 0; smdb_unmap(db); }
                else { discover(db, db->map, (uint32_t)db->len, rd32(db->map + 4)); g_bus_armed = 0; }
            }
        }
    }
    if (!db->map) {
        uint64_t t = now_ms();
        if (t < db->next_map_try) return 0;
        db->next_map_try = t + 1000;
        if (smdb_map(db) != 0) return 0;
    }
    if (db->off[f] < 0) return 0;
    g_bus_armed = 1;
    if (sigsetjmp(g_bus_jmp, 1)) {
        g_bus_armed = 0;
        logf_("smdb %s read fault (file shrank); re-mapping", db->tag);
        smdb_unmap(db);
        return 0;
    }
    *v = *(volatile const int32_t *)(db->map + db->off[f]);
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

/* ---------- slip study: recorded only, nothing shown (see slip_row below) ---------- */
static uint32_t g_gear_serial;
static int g_ecu_gear = -1;   /* GearPosNotification: this car 0 = neutral, 1-6, 14 = reverse; -1 unknown */
static void slip_wheels(const int raw[4]);
static void slip_lamp(int v);
static void slip_gap(void);
static void slip_lamp_unknown(void);
static void ds_gear(int eg, uint64_t t);
static void fuel_total_dbus(int raw);
static void fuel_dbus_closed(void);

static void db_close(const char *why)
{
    if (g_db_fd >= 0) { close(g_db_fd); logf_("dbus closed (%s)", why); }
    g_db_fd = -1; g_db_running = 0; g_db_rxn = 0;
    g_db_next_try = now_ms() + 5000;
    g_ecu_gear = -1;   /* sent on change only: unknown until the next connection asks */
    ds_gear(-1, now_ms());
    slip_gap();
    slip_lamp_unknown();
    fuel_dbus_closed();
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
        logf_("voltage query refused (D-Bus error); retrying while the page is open");
    } else if (type == 4 && !strcmp(member, "WheelSpeedNotification") && !strcmp(iface, "com.jci.vbs.bcm") &&
               !strcmp(sig, "(qqqqqqt)") && blen >= 24) {
        int w[4], i;   /* struct: frame counter, 0, FL, FR, RL, RR, time stamp */
        for (i = 0; i < 4; i++) {
            const unsigned char *q = p + hend + 4 + 2 * i;
            w[i] = be ? (q[0] << 8 | q[1]) : (q[1] << 8 | q[0]);
        }
        slip_wheels(w);
    } else if (((type == 4 && !strcmp(member, "GearPosNotification") && !strcmp(iface, "com.jci.vbs.bcm")) ||
                (type == 2 && reply && reply == g_gear_serial)) && !strcmp(sig, "y") && blen >= 1) {
        g_ecu_gear = p[hend];
        ds_gear(g_ecu_gear, now_ms());   /* every change on its own, not only the one a tick sees */
    } else if (type == 4 && !strcmp(member, "DrvSlipCtlLamp_D_Rq") && !strcmp(iface, "com.jci.vbs.vwm") && !strcmp(sig, "y") && blen >= 1) {
        slip_lamp(p[hend]);
    } else if (type == 3 && reply && reply == g_gear_serial) {
        logf_("gear query refused (D-Bus error)");
        g_gear_serial = 0;
    } else if (type == 4 && !strcmp(member, "CmltAvlFuelE_D_HEC") && !strcmp(iface, "com.jci.vbs.eem") && !strcmp(sig, "q") && blen >= 2) {
        fuel_total_dbus(be ? (p[hend] << 8 | p[hend + 1]) : (p[hend + 1] << 8 | p[hend]));   /* FUEL: TOTAL AVG */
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
            "type='signal',interface='com.jci.vbs.bcm',member='WheelSpeedNotification'",   /* slip study */
            "type='signal',interface='com.jci.vbs.bcm',member='GearPosNotification'",
            "type='signal',interface='com.jci.vbs.vwm',member='DrvSlipCtlLamp_D_Rq'",
            "type='signal',interface='com.jci.vbs.eem',member='CmltAvlFuelE_D_HEC'"   /* FUEL: TOTAL AVG */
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
static uint64_t g_report_ms = 120000;   /* --report-ms */
static uint64_t g_flash_after;          /* no state-file writes before this (start + --idle-after-ms) */
static int g_state_pending;             /* a change waits for g_flash_after */

/* speed history for the longitudinal acceleration (the slope of the speed, not the sensor: its
 * scale and zero are not verified, the speed is) */
#define HIST 24   /* >= 500 ms at the shortest period that keeps several samples */
static double g_vh_t[HIST], g_vh_v[HIST];
static int g_vh_n;
static double g_ax_filt;
static int g_ax_ok;

/* G: the car's own accelerometers (written to SMDB with yaw and brake at ~10 Hz), nothing else.
 * 13-bit, 4000 = 0, 0.01 m/s^2 per count (public ND DBC). Both count the way the display does
 * (+ = forward, + = toward the left): checked on this car against the speed slope and speed x yaw
 * (0.7.2 drive, 2026-11-03: every correlated 1 s window agreed, r up to 0.98, none against), so the
 * sign is fixed. A sample is used when its quality flag is 3 and the value still moves (a live
 * sensor always jitters); otherwise G shows no value. */
#define ACC_ZERO 4000
#define ACC_MS2_PER_COUNT 0.01
#define ACC_QF_OK 3
#define ACC_FILTER_MS 150
#define ACC_STALE_MS 1500   /* a sensor that has not changed for this long is not used */
typedef struct {
    double filt; int ok;
    int32_t last_raw; uint64_t raw_changed;   /* to notice a sensor that stopped moving */
    int d_ok, d_qf, d_stale, d_qf_last;       /* for meters.txt, since the last report */
} accel_t;
static accel_t g_acc_lon, g_acc_lat;
static int g_period_ms = 50;   /* the sampling period (--period-ms) */
static int g_src_logged = -1;

static void reset_baseline(void)
{
    int f;
    for (f = 0; f < F_COUNT; f++) { g_fld[f].seen = 0; g_fld[f].changed = 0; }   /* a change must be seen again */
    g_last_live = 0;
}

/* one sensor sample per tick: filtered (about 150 ms), ok only with a good quality flag */
static void acc_step(accel_t *a, int fv, int fq)
{
    uint64_t t;
    double g;
    if (g_fld[fq].have) a->d_qf_last = g_fld[fq].raw;
    if (!g_fld[fv].have || g_fld[fv].raw <= 0 || g_fld[fv].raw >= 8192 || !g_fld[fq].have || g_fld[fq].raw != ACC_QF_OK) {
        a->d_qf++; a->ok = 0;
        return;
    }
    t = now_ms();
    if (!a->raw_changed || g_fld[fv].raw != a->last_raw) { a->last_raw = g_fld[fv].raw; a->raw_changed = t; }
    if (t - a->raw_changed > ACC_STALE_MS) { a->d_stale++; a->ok = 0; return; }
    g = (g_fld[fv].raw - ACC_ZERO) * ACC_MS2_PER_COUNT / G0;
    a->d_ok++;
    if (!a->ok) a->filt = g;
    a->filt += (g - a->filt) * (1.0 - exp(-(double)g_period_ms / ACC_FILTER_MS));
    a->ok = 1;
}

/* one line per sensor for meters.txt, then the counters start again (only when something happened) */
static void acc_report(const char *name, accel_t *a)
{
    if (!a->d_ok && !a->d_qf && !a->d_stale) return;
    logf_("g sensor %s qf=%d ticks ok=%d badqf=%d stale=%d", name, a->d_qf_last, a->d_ok, a->d_qf, a->d_stale);
    a->d_ok = a->d_qf = a->d_stale = 0;
}

static void motion_reset(void)
{
    g_vh_n = 0; g_ax_ok = 0; g_ax_filt = 0;
    g_acc_lon.ok = 0; g_acc_lat.ok = 0;
}

/* shift alert, set on the page (the page beeps; the daemon only keeps the setting) */
#define SHIFT_MIN 2000
#define SHIFT_MAX 7500
static int g_shift_rpm = 7000, g_shift_on = 1, g_beep_on = 1;
static int g_scale = 0;   /* ENGINE rpm scale: 0 auto (TRACK from a 5,000 shift point), 1 linear, 2 track */
static int g_win = 10;    /* TRACE time window the page shows: 10, 20 or 60 s */

static int win_ok(long w) { return w == 10 || w == 20 || w == 60; }

static int shift_clamp(long r)
{
    r = (r + 50) / 100 * 100;
    return r < SHIFT_MIN ? SHIFT_MIN : r > SHIFT_MAX ? SHIFT_MAX : (int)r;
}

static void load_state(void)
{
    FILE *f = fopen(g_state_path, "r");
    double k, b;
    int r, on, bp, sc, w;
    if (!f) return;
    /* brk_g_per_count is from versions that learned the brake scale; read and ignored */
    if (fscanf(f, "k_rpm_per_kmh %lf brk_g_per_count %lf ", &k, &b) == 2) {
        if (k >= K_MIN && k <= K_MAX) g_k_rpm_per_kmh = k;
        if (fscanf(f, "shift %d on %d beep %d", &r, &on, &bp) == 3) {   /* absent in older files */
            g_shift_rpm = shift_clamp(r); g_shift_on = on != 0; g_beep_on = bp != 0;
            if (fscanf(f, " scale %d", &sc) == 1) {   /* absent before */
                if (sc >= 0 && sc <= 2) g_scale = sc;
                if (fscanf(f, " win %d", &w) == 1 && win_ok(w)) g_win = w;   /* absent before 1.2.3 */
            }
        }
    }
    fclose(f);
}

static void save_state(void)
{
    static char last[256];   /* what is on flash: the same content is not written again */
    char tmp[512], text[256];
    FILE *f;
    snprintf(text, sizeof text, "k_rpm_per_kmh %.4f brk_g_per_count 0\nshift %d on %d beep %d scale %d win %d\n", g_k_rpm_per_kmh,
             g_shift_rpm, g_shift_on, g_beep_on, g_scale, g_win);
    if (!strcmp(text, last)) return;
    snprintf(tmp, sizeof tmp, "%s.new", g_state_path);
    f = fopen(tmp, "w");
    if (!f) return;
    fputs(text, f);
    if (fclose(f) == 0 && rename(tmp, g_state_path) == 0) snprintf(last, sizeof last, "%s", text);
}

/* every state-file write goes through here: none during the boot (before g_flash_after); a change
 * made then is written once the boot delay is over, or lost if the unit stops before that */
static void save_state_when_allowed(void)
{
    if (now_ms() < g_flash_after) { g_state_pending = 1; return; }
    g_state_pending = 0;
    save_state();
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
/* ---------- history for the TRACE page ----------
 * The last TR_N slots of 100 ms (60 s) of throttle (0-100 %), brake (0-254 bar, whole units) and
 * rpm (the highest sample in the slot, so a short blip keeps its top; one byte = rpm / 50, up to
 * 12,700), kept in memory while the daemon runs so the graph survives page changes and reopening.
 * Sampled while a page is open and, after the boot delay (--idle-after-ms), without one; TR_NONE
 * marks slots without a value. A new page gets the whole history once, right after its handshake. */
#define TR_N 600
#define TR_SLOT_MS 100
#define TR_NONE 255
#define TR_FILL_MS 300            /* skipped slots up to this gap take the new value, longer gaps stay empty */
static unsigned char g_tr_thr[TR_N], g_tr_brk[TR_N], g_tr_rpm[TR_N];
static uint64_t g_tr_slot;        /* newest slot written (t / TR_SLOT_MS); 0 = none yet */

static void tr_init(void)
{
    memset(g_tr_thr, TR_NONE, sizeof g_tr_thr); memset(g_tr_brk, TR_NONE, sizeof g_tr_brk); memset(g_tr_rpm, TR_NONE, sizeof g_tr_rpm);
    g_tr_slot = 0;
}

static void tr_put(uint64_t t, int have_thr, double thr, int have_brk, double brk, int have_rpm, double rpm)
{
    uint64_t slot = t / TR_SLOT_MS, k;
    unsigned char a = TR_NONE, b = TR_NONE, r = TR_NONE;
    if (have_thr) a = (unsigned char)(thr < 0 ? 0 : thr > 100 ? 100 : (int)(thr + 0.5));
    if (have_brk) b = (unsigned char)(brk < 0 ? 0 : brk > 254 ? 254 : (int)(brk + 0.5));
    if (have_rpm) r = (unsigned char)(rpm < 0 ? 0 : rpm > 254 * 50 ? 254 : (int)(rpm / 50 + 0.5));
    if (g_tr_slot && slot < g_tr_slot) return;   /* the clock is monotonic; never rewrite the past */
    if (g_tr_slot && slot == g_tr_slot) {        /* a second sample in the slot: rpm keeps the highest */
        unsigned char o = g_tr_rpm[slot % TR_N];
        if (o != TR_NONE && (r == TR_NONE || o > r)) r = o;
    }
    if (g_tr_slot && slot > g_tr_slot + 1) {
        int fill = (slot - g_tr_slot) * TR_SLOT_MS <= TR_FILL_MS;
        for (k = g_tr_slot + 1; k < slot && k < g_tr_slot + 1 + TR_N; k++) {
            g_tr_thr[k % TR_N] = fill ? a : TR_NONE;
            g_tr_brk[k % TR_N] = fill ? b : TR_NONE;
            g_tr_rpm[k % TR_N] = fill ? r : TR_NONE;
        }
        if (slot - g_tr_slot > TR_N) tr_init();
    }
    g_tr_thr[slot % TR_N] = a;
    g_tr_brk[slot % TR_N] = b;
    g_tr_rpm[slot % TR_N] = r;
    g_tr_slot = slot;
}

/* ---------- downshifts for the TRACE page ----------
 * The car has no lever sensor: its gear (GearPosNotification, page open) follows the rpm / speed
 * ratio. It goes to 0 (N) while the clutch is down and moving, and shows the new gear only once the
 * clutch has brought the engine to the road speed of that gear.
 *
 * Recognition: gear a (1-6), an optional 0 (N), then gear b < a (skipped gears too). The window runs
 * from when a was left (the car's own signal leaving a; for a straight a -> b, where a stopped fitting:
 * ds_left) to DS_POST_MS after b appeared (or the next gear, if that comes first); the result is made
 * then. Rejected (logged and recorded, never shown) only:
 *   stop   - the speed went below DS_MIN_KMH between leaving a and b: stopping and pulling away again
 *   nodata - no rpm value at all from leaving a to DS_POST_MS after b, or no speed value at all
 * Every other downshift of the car's gear (a page is open) at DS_SHOW_KMH or more when b appeared is
 * shown, however long the clutch was down and whatever the grade. The same rules run on the rpm / speed
 * estimate when there is no car gear (gear_from: also 0 while the ratio fits no gear); those are logged
 * and recorded with src=est and never shown.
 *
 * Grading. The SMDB rpm and speed change about every 100 ms and are held between, so the
 * moment the clutch took up cannot be pinned: only the reading after it shows it. The page therefore
 * shows no number, only one of:
 *   OVER / UNDER (red) - a take-up reading T is found and, measured at the reading F before it, the
 *       engine was clearly above / below the need: the midpoint of what a free engine could have had
 *       between F and T is beyond DS_RED_RPM, and the pedal was closed (DS_PEDAL_PCT) from 100 ms
 *       before F to T (so the pedal did not make the step). Direction only: a 2 rpm margin on the fall
 *       threshold can move T one reading and the size by 200 rpm.
 *   OK (green) - no reading shows a clutch pull, every reading from DS_OK_FROM_MS to DS_POST_MS around
 *       b's arrival is within DS_OK_RPM of the need, and the pedal was closed from DS_OK_PEDAL_MS to
 *       DS_POST_MS. It means "within about 150 rpm around the shift", not a perfect match: a slow,
 *       slipping release that starts a few hundred rpm off can stay inside the free-engine envelope
 *       and read OK.
 *   ? (grey) - everything else: near idle, the pedal held, small but not clearly close.
 * A take-up reading (ds_finish) is the first one after a was left that a free engine cannot make and
 * that moves toward b's need:
 *   fall       - step < -(DS_FALL_X x free + DS_FALL_TOL), free = what a free engine loses with the
 *                pedal up: (1000 + 0.2 rpm) rpm/s (fit to the N / clutch-down data; measured free
 *                steps run at about 0.9 x this)
 *   rise       - step > DS_RISE_RPM + DS_PEDAL_GAIN x pedal, pedal the most over the last DS_PEDAL_MS
 *                (the engine keeps answering the pedal that long after it closes)
 *   rise-accel - pedal closed for the last 100 ms, step > DS_RISE_RPM and DS_RISE_RPM more than the
 *                step before
 * (per update: a step over n 100 ms updates gets n times the allowance). The need is the HELD speed
 * value at each reading (the newest speed value at or before it) x k_rpm_per_kmh x the ratio of b:
 * no interpolation between speed values and no lag shift, the same everywhere. The window starts at
 * the car's own leave signal; an earlier draft moved it to the last rpm reading still at a's ratio, but
 * with held speed a clutch-driven rise passing through a's ratio counted as "still in a" and moved the
 * window into the take-up (event 31 of the 2026-11-07 drive), so that step was dropped.
 * Rules and limits come from the 14 recorded page-open downshifts of that drive and a simulator; see
 * tests/meters_daemon_test.py (downshift_replay_test) for the 14 and their grades.
 *
 * The log line keeps the numbers: rule, F and T (ms from b's arrival), need and rpm at F, the midpoint
 * and range, or (no take-up found) the largest distance from the need around the arrival (near=), the
 * highest rpm in the window (peak=), ht=1 (heel-and-toe: the brake reached DS_HT_BAR in the window and
 * the throttle rose by DS_HT_THR_RISE over its value when a was left), paused=1 when sampling paused
 * inside the window, grade=over|under|ok|unknown. Every candidate is also written to <log>.ds: rows
 * from 1 s before a was left (at most DS_GAP_MS + 1 s before b) to 1 s after b appeared, at the sampling
 * period, with both gears (car, estimate), marked *leave, *F and *T. Upshifts are not marked. */
#define DS_MAX 16
#define DS_POST_MS 300            /* the window ends this long after b (the result is made then) */
#define DS_GAP_MS 3000            /* the record reaches back at most this far before b (and ds_left's search) */
#define DS_MIN_KMH 10.0           /* below this between a and b: a stop, not a downshift */
#define DS_SHOW_KMH 15.0
#define DS_HT_BAR 5.0
#define DS_HT_THR_RISE 5.0        /* % */
#define DS_ENG_PCT 2.0            /* ds_left: in gear a while rpm / speed is within this of a's ratio, */
#define DS_ENG_RPM 60.0           /* and at most this far from it */
#define DS_IN_GEAR_MS 300         /* a straight a -> b change: a was in gear while it fitted this long */
#define DS_RPM_UPDATE_MS 100      /* the SMDB rpm and speed change about every 100 ms and are held between */
#define DS_FALL_X 1.3             /* take-up: falls faster than this x the free decay ... */
#define DS_FALL_TOL 20.0          /* ... plus this */
#define DS_RISE_RPM 80.0          /* take-up: rises more than this per update (+ DS_PEDAL_GAIN x pedal %) */
#define DS_PEDAL_GAIN 12.0        /* rpm per update per % pedal (the owner's blips: 3-11) */
#define DS_PEDAL_MS 400           /* the engine answers the pedal this long after it closes */
#define DS_PEDAL_PCT 3.0          /* % throttle: at most this is "closed" */
#define DS_RED_RPM 250.0          /* OVER / UNDER: the midpoint beyond this */
#define DS_OK_RPM 150.0           /* OK: every reading around the arrival within this of the need */
#define DS_OK_FROM_MS 200         /* ... from this long before b */
#define DS_OK_PEDAL_MS 400        /* ... and the pedal closed from this long before b */
#define DS_IDLE_RPM 1300.0        /* below this the idle control holds a free engine up */
#define DS_IDLE_NEED_RPM 1000.0   /* a need below this is the idling engine coasting down through the ratios, not a shift */
#define DS_RING 320               /* samples: 1 s + DS_GAP_MS + 1 s + the result delay at the shortest period (20 ms) */
#define DS_REC_PRE_MS 1000
#define DS_REC_POST_MS 1000
#define DS_REC_PENDING 4
#define DS_REC_QUOTA 16           /* records per DS_REC_QUOTA_MS (one per 7.5 s: a winding road) */
#define DS_REC_QUOTA_MS 120000
#define DS_LOG_LINES 60           /* downshift lines per report period */
enum { DS_UNKNOWN = 0, DS_OVER = 1, DS_UNDER = 2, DS_OK = 3 };   /* the grade, as sent to the page */
typedef struct { uint64_t slot; int from, to, grade; } ds_t;
static ds_t g_ds[DS_MAX];
static int g_dss[10];   /* candidates of the report period: [grade] shown, 5 car below DS_SHOW_KMH, 6 estimated, 7-9 rejected idle/stop/nodata */
static int g_ds_n, g_ds_i, g_ds_unsent;   /* ring of the newest shown; g_ds_unsent: the newest not yet in a frame */
typedef struct {
    uint64_t t;
    float rpm, v, thr, brk;
    signed char car, est;                 /* the car's gear (-1 none) and the estimate at this sample */
    unsigned char has;                    /* 1 rpm, 2 speed, 4 throttle, 8 brake */
} ds_smp_t;
static ds_smp_t g_dsr[DS_RING];
static int g_dsr_n, g_dsr_i;              /* samples kept, next write index */
static int g_ds_src;                      /* 1 car, 2 estimate: the source the state below follows */
static int g_ds_gear, g_ds_prev = -1, g_ds_out, g_ds_pending, g_ds_from, g_ds_to, g_ds_id, g_ds_lines, g_ds_dropped;
static uint64_t g_ds_leave, g_ds_arr, g_ds_since;   /* since: when the current gear's signal came */
typedef struct { uint64_t t0, t1, f, tk, leave, arr; int id; char head[400]; } ds_rec_t;
static ds_rec_t g_ds_rec[DS_REC_PENDING];
static int g_ds_rec_n, g_ds_rec_quota, g_ds_rec_dropped;
static uint64_t g_ds_rec_quota_t0;
typedef struct { long long t; double rpm, d; } ds_up_t;   /* an rpm reading: when it appeared (ms from b), value, minus the need */
static ds_up_t g_ds_up[DS_RING];

static void dsf_(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog_to(LG_DS, fmt, ap);
    va_end(ap);
}

static const ds_smp_t *ds_smp(int k)   /* k = 0 the oldest kept */
{
    return &g_dsr[(g_dsr_i - g_dsr_n + k + DS_RING) % DS_RING];
}

/* the newest sample taken at or before t (-1: none) */
static int ds_before(uint64_t t)
{
    int k;
    for (k = g_dsr_n - 1; k >= 0; k--) if (ds_smp(k)->t <= t) return k;
    return -1;
}

/* the speed held at time t: the newest speed value seen at or before it */
static int ds_speed_at(uint64_t t, double *v)
{
    int k;
    for (k = ds_before(t); k >= 0; k--) if (ds_smp(k)->has & 2) { *v = ds_smp(k)->v; return 1; }
    return 0;
}

static void ds_rec_flush(uint64_t now, int all)
{
    int i = 0, k;
    while (i < g_ds_rec_n) {
        ds_rec_t *r = &g_ds_rec[i];
        if (!all && now < r->t1) { i++; continue; }
        dsf_("%s", r->head);
        for (k = 0; k < g_dsr_n; k++) {
            const ds_smp_t *s = ds_smp(k);
            char a[4][16];
            if (s->t < r->t0 || s->t > r->t1) continue;
            snprintf(a[0], 16, (s->has & 1) ? "%.0f" : "-", s->rpm); snprintf(a[1], 16, (s->has & 2) ? "%.2f" : "-", s->v);
            snprintf(a[2], 16, (s->has & 4) ? "%.1f" : "-", s->thr); snprintf(a[3], 16, (s->has & 8) ? "%.1f" : "-", s->brk);
            dsf_("ds %d %+lld g=%d e=%d rpm=%s v=%s thr=%s brk=%s%s%s%s", r->id, (long long)s->t - (long long)r->arr, s->car, s->est,
                 a[0], a[1], a[2], a[3], s->t >= r->leave && (k == 0 || ds_smp(k - 1)->t < r->leave) ? " *leave" : "",
                 r->f && s->t == r->f ? " *F" : "", r->tk && s->t == r->tk ? " *T" : "");
        }
        g_ds_rec[i] = g_ds_rec[--g_ds_rec_n];
    }
}

/* the moment the rpm value of sample k appeared: a value is held for up to one update, so it is looked
 * for less than DS_RPM_UPDATE_MS - half a period back (one sample at 50 ms, with room for a late tick) */
static uint64_t ds_rpm_time(int k)
{
    const ds_smp_t *s = ds_smp(k);
    int a;
    for (a = k; a > 0 && (ds_smp(a - 1)->has & 1) && ds_smp(a - 1)->rpm == s->rpm &&
                s->t - ds_smp(a - 1)->t < (uint64_t)(DS_RPM_UPDATE_MS - g_period_ms / 2); a--) ;
    return ds_smp(a)->t;
}

/* rpm / speed of sample k fits gear g (1-6): within DS_ENG_PCT (at most DS_ENG_RPM) of the need, the
 * speed held from one period before to one period after the moment the rpm value appeared */
static int ds_fits(int k, int g)
{
    const ds_smp_t *s = ds_smp(k);
    uint64_t tr;
    double v, v0, v2, lo, hi, band;
    if (!(s->has & 1) || s->rpm < 300) return 0;
    tr = ds_rpm_time(k);
    if (!ds_speed_at(tr, &v) || v < 5.0) return 0;
    if (tr < (uint64_t)g_period_ms || !ds_speed_at(tr - (uint64_t)g_period_ms, &v0)) v0 = v;
    if (!ds_speed_at(tr + (uint64_t)g_period_ms, &v2)) v2 = v;
    lo = fmin(v, fmin(v0, v2)) * g_k_rpm_per_kmh * GEAR_RATIO[g - 1];
    hi = fmax(v, fmax(v0, v2)) * g_k_rpm_per_kmh * GEAR_RATIO[g - 1];
    band = v * g_k_rpm_per_kmh * GEAR_RATIO[g - 1] * DS_ENG_PCT / 100.0;
    if (band > DS_ENG_RPM) band = DS_ENG_RPM;
    return s->rpm >= lo - band && s->rpm <= hi + band;
}

/* when gear a was left, for a change straight from a to b (no 0 in between): just after the newest run
 * of samples that fit a for DS_IN_GEAR_MS (a free engine can pass through a's band for a moment while the
 * car slows). Looked for back to when a's signal came (since) and at most DS_GAP_MS + DS_IN_GEAR_MS + one
 * period. Without such a run: a's signal time when that is within the search (a was only just set: a
 * quick 3 -> 2 -> 1), else the end of the search. */
static uint64_t ds_left(int a, uint64_t t, uint64_t since)
{
    uint64_t lim = DS_GAP_MS + DS_IN_GEAR_MS + (uint64_t)g_period_ms;
    int k = ds_before(t), end = -1;
    for (; k >= 0 && t - ds_smp(k)->t <= lim && ds_smp(k)->t >= since; k--) {
        if (!ds_fits(k, a)) { end = -1; continue; }
        if (end < 0) end = k;
        if (ds_smp(end)->t - ds_smp(k)->t >= DS_IN_GEAR_MS) return end + 1 < g_dsr_n && ds_smp(end + 1)->t <= t ? ds_smp(end + 1)->t : t;
    }
    if (t - since <= lim) return since;
    return t > lim ? t - lim : 0;
}

/* the most throttle on the samples from t0 to t1 (ms from b's arrival; lo_open: t0 itself left out);
 * a sample without a throttle value counts as open */
static double ds_pedal(long long t0, long long t1, int lo_open)
{
    double m = 0;
    int k;
    for (k = 0; k < g_dsr_n; k++) {
        const ds_smp_t *s = ds_smp(k);
        long long r = (long long)s->t - (long long)g_ds_arr;
        if (r < t0 || (lo_open && r == t0) || r > t1) continue;
        if (!(s->has & 4)) return 100.0;
        if (s->thr > m) m = s->thr;
    }
    return m;
}

/* what a free engine at rpm loses over n rpm updates with the pedal up */
static double ds_free(double rpm, int n) { return (1000.0 + 0.2 * rpm) * n * DS_RPM_UPDATE_MS / 1000.0; }

/* the result of a candidate (called DS_POST_MS after b appeared, or when the next gear comes first) */
static void ds_finish(void)
{
    int k, n = 0, i, T = -1, grade = DS_UNKNOWN, have_last = 0, have_rpm = 0, paused = 0, ht, shown = 0, kl = ds_before(g_ds_leave);
    double vmin = 1e9, brk_max = -1, thr_peak = -1, thr0 = -1, v_leave = -1, peak = -1, v_arr = 0, last = 0;
    double v_need = 0, need = 0, near = -1, mid = 0, lo = 0, hi = 0;
    long long lv = (long long)g_ds_leave - (long long)g_ds_arr;
    const char *rej = NULL, *rule = "none";
    char line[360], spk[16], sb[16], st[16], sdv[16];
    g_ds_pending = 0;
    /* the rpm readings (the sample where each new value appeared) from 100 ms before a was left to
     * DS_POST_MS after b, each against the need at the speed held then */
    for (k = 0; k < g_dsr_n; k++) {
        const ds_smp_t *s = ds_smp(k);
        long long r = (long long)s->t - (long long)g_ds_arr;
        double v;
        if (k > 0 && s->t >= g_ds_leave && ds_smp(k - 1)->t <= g_ds_arr + DS_POST_MS && s->t - ds_smp(k - 1)->t > 3 * (uint64_t)g_period_ms) paused = 1;
        if ((s->has & 1) && r >= lv && r <= DS_POST_MS) have_rpm = 1;   /* the rpm known in the window (held or new) */
        if (!(s->has & 1) || (have_last && s->rpm == last)) continue;
        have_last = 1; last = s->rpm;
        if (r < lv - DS_RPM_UPDATE_MS || r > DS_POST_MS || !ds_speed_at(s->t, &v)) continue;
        g_ds_up[n].t = r; g_ds_up[n].rpm = s->rpm; g_ds_up[n].d = s->rpm - v * g_k_rpm_per_kmh * GEAR_RATIO[g_ds_to - 1];
        n++;
    }
    /* the take-up reading T: the first a free engine cannot make, moving toward the need */
    for (i = 1; i < n && T < 0; i++) {
        const ds_up_t *p = &g_ds_up[i - 1], *c = &g_ds_up[i];
        int u = (int)floor((double)(c->t - p->t) / DS_RPM_UPDATE_MS + 0.5);
        double step = c->rpm - p->rpm, prev = i >= 2 ? p->rpm - g_ds_up[i - 2].rpm : 0, ped, fr;
        int toward = fabs(c->d) < fabs(p->d) || (c->d > 0) != (p->d > 0);
        const char *why = NULL;
        if (p->t < lv - DS_RPM_UPDATE_MS / 2) continue;
        if (u < 1) u = 1;
        fr = ds_free(p->rpm, u);
        ped = ds_pedal(c->t - DS_PEDAL_MS, c->t, 1);
        if (step < -DS_FALL_X * fr - DS_FALL_TOL) why = "fall";
        else if (step > (DS_RISE_RPM + (ped <= DS_PEDAL_PCT ? 0 : DS_PEDAL_GAIN * ped)) * u) why = "rise";
        else if (ds_pedal(c->t - 100, c->t, 1) <= DS_PEDAL_PCT && step > DS_RISE_RPM * u && step > prev + DS_RISE_RPM) why = "rise-accel";
        if (why && toward) { T = i; rule = why; }
    }
    if (T > 0) {   /* the free engine between F and T: from losing a free step to (pedal open) still rising as into F */
        const ds_up_t *f = &g_ds_up[T - 1], *t = &g_ds_up[T];
        int u = (int)floor((double)(t->t - f->t) / DS_RPM_UPDATE_MS + 0.5);
        double lo_r, hi_r, prev = T >= 2 ? f->rpm - g_ds_up[T - 2].rpm : 0;
        if (u < 1) u = 1;
        lo_r = -ds_free(f->rpm, u);
        hi_r = ds_pedal(f->t - DS_PEDAL_MS, f->t, 1) <= DS_PEDAL_PCT ? 0.0 : fmax(0.0, prev);
        if (f->rpm < DS_IDLE_RPM) { hi_r = fmax(hi_r, 40.0); lo_r = fmax(lo_r, 760.0 - f->rpm); }   /* the idle control */
        lo = f->d + lo_r; hi = f->d + hi_r; mid = (lo + hi) / 2;
        need = f->rpm - f->d;
        if (fabs(mid) > DS_RED_RPM && ds_pedal(f->t - 100, t->t, 0) <= DS_PEDAL_PCT) grade = mid > 0 ? DS_OVER : DS_UNDER;
    } else {
        int any = 0, ok = 1;
        for (i = 0; i < n; i++) {
            if (g_ds_up[i].t < -DS_OK_FROM_MS || g_ds_up[i].t > DS_POST_MS) continue;
            any = 1;
            if (fabs(g_ds_up[i].d) > near) near = fabs(g_ds_up[i].d);
            if (fabs(g_ds_up[i].d) > DS_OK_RPM) ok = 0;
        }
        if (any && ok && ds_pedal(-DS_OK_PEDAL_MS, DS_POST_MS, 0) <= DS_PEDAL_PCT) grade = DS_OK;
    }
    if (kl >= 0) {   /* the values held when a was left count too */
        const ds_smp_t *s = ds_smp(kl);
        if (s->has & 4) thr0 = s->thr;
        if (ds_speed_at(s->t, &v_leave)) vmin = v_leave; else v_leave = -1;
    }
    for (k = 0; k < g_dsr_n; k++) {   /* from leaving a to b (the stop check includes the arrival); the peak to DS_POST_MS after */
        const ds_smp_t *s = ds_smp(k);
        if (s->t < g_ds_leave) continue;
        if (s->t <= g_ds_arr + DS_POST_MS && (s->has & 1) && s->rpm > peak) peak = s->rpm;
        if (s->t > g_ds_arr) continue;
        if ((s->has & 2) && s->v < vmin) vmin = s->v;
        if ((s->has & 8) && s->brk > brk_max) brk_max = s->brk;
        if ((s->has & 4) && s->thr > thr_peak) thr_peak = s->thr;
    }
    if (!have_rpm || !ds_speed_at(g_ds_arr, &v_arr)) rej = "nodata";
    else if (vmin < DS_MIN_KMH) rej = "stop";
    if (T <= 0) need = v_arr * g_k_rpm_per_kmh * GEAR_RATIO[g_ds_to - 1];
    v_need = need / (g_k_rpm_per_kmh * GEAR_RATIO[g_ds_to - 1]);
    /* no take-up and b would turn the engine below 1,000 rpm: the idling engine coasting down while the gear (the
     * estimate, and the car's ratio-derived gear) walks down the ratios, not a shift (all 47 "ok" of the 2026-11-24
     * drive). A take-up found is a shift whatever the need (2026-11-07: a 6->5 OVER at need 947 and a 5->4 at 904,
     * page open, tests/meters_ds_14.txt) */
    if (!rej && T <= 0 && need < DS_IDLE_NEED_RPM) rej = "idle";
    if (rej) grade = DS_UNKNOWN;
    ht = brk_max >= DS_HT_BAR && thr0 >= 0 && thr_peak - thr0 >= DS_HT_THR_RISE;
    if (!rej && g_ds_src == 1 && v_arr >= DS_SHOW_KMH) {
        ds_t *e = &g_ds[g_ds_i];
        shown = 1;
        e->slot = g_ds_arr / TR_SLOT_MS; e->from = g_ds_from; e->to = g_ds_to; e->grade = grade;
        g_ds_i = (g_ds_i + 1) % DS_MAX;
        if (g_ds_n < DS_MAX) g_ds_n++;
        if (g_ds_unsent < DS_MAX) g_ds_unsent++;
    }
    /* the report's summary: shown (by grade), the car's below DS_SHOW_KMH, estimated, rejected (by reason) */
    if (rej) g_dss[!strcmp(rej, "idle") ? 7 : !strcmp(rej, "stop") ? 8 : 9]++;
    else if (shown) g_dss[grade]++;
    else g_dss[g_ds_src == 1 ? 5 : 6]++;
    g_ds_id++;
    snprintf(spk, sizeof spk, peak >= 0 ? "%.0f" : "-", peak);
    snprintf(sb, sizeof sb, brk_max >= 0 ? "%.0f" : "-", brk_max);
    snprintf(st, sizeof st, thr_peak >= 0 ? "%.0f" : "-", thr_peak);
    snprintf(sdv, sizeof sdv, v_leave >= 0 && have_rpm ? "%.1f" : "-", v_leave - v_arr);
    {
        static const char *gname[] = { "unknown", "over", "under", "ok" };
        char sg[128];
        if (T > 0)
            snprintf(sg, sizeof sg, "rule=%s f_ms=%+lld t_ms=%+lld rpm_f=%.0f mid=%+.0f lo=%+.0f hi=%+.0f", rule, g_ds_up[T - 1].t, g_ds_up[T].t,
                     g_ds_up[T - 1].rpm, mid, lo, hi);
        else snprintf(sg, sizeof sg, near >= 0 ? "rule=none near=%.0f" : "rule=none near=-", near);   /* near: no reading around b */
        if (have_rpm)
            snprintf(line, sizeof line, "downshift %d->%d v=%.1f need=%.0f grade=%s %s peak=%s ht=%d brk_max=%s thr_peak=%s dv=%s gap_ms=%llu "
                     "paused=%d shown=%d src=%s id=%d%s%s", g_ds_from, g_ds_to, v_need, need, gname[grade], sg, spk, ht, sb, st, sdv,
                     (unsigned long long)(g_ds_arr - g_ds_leave), paused, shown, g_ds_src == 1 ? "car" : "est", g_ds_id, rej ? " rej=" : "", rej ? rej : "");
        else
            snprintf(line, sizeof line, "downshift %d->%d no rpm grade=unknown gap_ms=%llu shown=0 src=%s id=%d rej=%s", g_ds_from, g_ds_to,
                     (unsigned long long)(g_ds_arr - g_ds_leave), g_ds_src == 1 ? "car" : "est", g_ds_id, rej);
    }
    if (g_ds_lines < DS_LOG_LINES) { g_ds_lines++; logf_("%s", line); } else g_ds_dropped++;
    /* the record (1 s before a was left to 1 s after b), written once the second after b has been sampled */
    if (!g_ds_rec_quota_t0 || g_ds_arr - g_ds_rec_quota_t0 >= DS_REC_QUOTA_MS) { g_ds_rec_quota_t0 = g_ds_arr; g_ds_rec_quota = 0; }
    if (g_ds_rec_quota < DS_REC_QUOTA && g_ds_rec_n < DS_REC_PENDING) {
        ds_rec_t *r = &g_ds_rec[g_ds_rec_n++];
        uint64_t t0 = g_ds_leave > DS_REC_PRE_MS ? g_ds_leave - DS_REC_PRE_MS : 0;
        uint64_t lim = g_ds_arr > DS_GAP_MS + DS_REC_PRE_MS ? g_ds_arr - DS_GAP_MS - DS_REC_PRE_MS : 0;
        g_ds_rec_quota++;
        r->t0 = t0 > lim ? t0 : lim; r->t1 = g_ds_arr + DS_REC_POST_MS;
        r->f = T > 0 ? (uint64_t)((long long)g_ds_arr + g_ds_up[T - 1].t) : 0;
        r->tk = T > 0 ? (uint64_t)((long long)g_ds_arr + g_ds_up[T].t) : 0;
        r->leave = g_ds_leave; r->arr = g_ds_arr; r->id = g_ds_id;
        snprintf(r->head, sizeof r->head, "%s t=%llu", line, (unsigned long long)g_ds_arr);
    } else g_ds_rec_dropped++;
}

/* the gear from the current source changed (the car's signal as it arrives, or the estimate per sample) */
static void ds_change(int eg, uint64_t t)
{
    if (eg == g_ds_prev) return;
    if (g_ds_pending) ds_finish();   /* the next change came within DS_POST_MS: the first one ends here */
    if (eg >= 1 && eg <= 6) {
        if (g_ds_gear && eg < g_ds_gear) {   /* a lower gear: a candidate */
            if (!g_ds_out) g_ds_leave = ds_left(g_ds_gear, t, g_ds_since);   /* straight from a to b: when a stopped fitting */
            g_ds_pending = 1; g_ds_arr = t; g_ds_from = g_ds_gear; g_ds_to = eg;
        }
        if (eg != g_ds_gear || g_ds_out) g_ds_since = t;
        g_ds_gear = eg; g_ds_out = 0;
    } else if (eg == 0) {
        if (g_ds_gear && !g_ds_out) { g_ds_out = 1; g_ds_leave = t; }   /* a was left */
    } else {   /* reverse or not known: start again */
        g_ds_gear = 0; g_ds_out = 0;
    }
    g_ds_prev = eg;
}

static void ds_source(int src)
{
    if (src == g_ds_src) return;
    if (g_ds_pending) ds_finish();
    g_ds_src = src; g_ds_gear = 0; g_ds_out = 0; g_ds_prev = -1;
}

/* the car's gear signal (D-Bus): -1 = the connection closed */
static void ds_gear(int eg, uint64_t t)
{
    if (eg < 0) { ds_source(0); return; }
    ds_source(1);
    ds_change(eg, t);
}

/* every sampling tick: the sample for the measurement and the record; without the car's gear the
 * estimate drives the same rules */
static void ds_step(uint64_t t, int have_rpm, double rpm, int have_kmh, double kmh, int have_thr, double thr, int have_brk, double brk,
                    int car, int est)
{
    ds_smp_t *s = &g_dsr[g_dsr_i];
    s->t = t; s->rpm = (float)rpm; s->v = (float)kmh; s->thr = (float)thr; s->brk = (float)brk;
    s->car = (signed char)(car >= -1 && car < 100 ? car : -1); s->est = (signed char)est;
    s->has = (unsigned char)((have_rpm ? 1 : 0) | (have_kmh ? 2 : 0) | (have_thr ? 4 : 0) | (have_brk ? 8 : 0));
    g_dsr_i = (g_dsr_i + 1) % DS_RING;
    if (g_dsr_n < DS_RING) g_dsr_n++;
    if (g_ds_src != 1) { ds_source(2); ds_change(est, t); }
    if (g_ds_pending && t >= g_ds_arr + DS_POST_MS) ds_finish();
    ds_rec_flush(t, 0);
}

/* every report: the candidates of the period, then what did not fit */
static void ds_report(void)
{
    int k, any = 0;
    for (k = 0; k < 10; k++) any |= g_dss[k];
    if (any)
        logf_("downshift summary shown=%d ok=%d over=%d under=%d unknown=%d car_slow=%d est=%d rej_idle=%d rej_stop=%d rej_nodata=%d",
              g_dss[0] + g_dss[1] + g_dss[2] + g_dss[3], g_dss[3], g_dss[1], g_dss[2], g_dss[0], g_dss[5], g_dss[6], g_dss[7], g_dss[8], g_dss[9]);
    memset(g_dss, 0, sizeof g_dss);
    if (g_ds_dropped || g_ds_rec_dropped) logf_("downshift dropped lines=%d records=%d", g_ds_dropped, g_ds_rec_dropped);
    g_ds_lines = 0; g_ds_dropped = 0; g_ds_rec_dropped = 0;
}

/* downshifts shown, oldest first: [slot,from,to,grade],... (grade: 1 over, 2 under, 3 ok, 0 unknown). The newest `newest` of them, or (newest < 0)
 * all still inside the history */
static size_t ds_list(char *buf, size_t cap, int newest)
{
    size_t n = 0;
    int k;
    for (k = 0; k < g_ds_n; k++) {
        int i = (g_ds_i - g_ds_n + k + DS_MAX) % DS_MAX, w;
        const ds_t *e = &g_ds[i];
        if (newest >= 0 && k < g_ds_n - newest) continue;
        if (newest == -1 && e->slot + TR_N <= g_tr_slot) continue;   /* -2: all kept */
        w = snprintf(buf + n, cap - n, "%s[%llu,%d,%d,%d]", n ? "," : "", (unsigned long long)e->slot, e->from, e->to, e->grade);
        if (w <= 0 || (size_t)w >= cap - n) break;
        n += (size_t)w;
    }
    buf[n] = 0;
    return n;
}

/* {"hist":1,"slot":S,"ms":100,"thr":"..","brk":"..","rpm":"..","ds":[[slot,from,to,grade],...]}:
 * two hex digits per slot, oldest first, ff = none; rpm digits are rpm / 50 */
static int tr_message(char *buf, size_t cap)
{
    static const char hx[] = "0123456789abcdef";
    size_t n, i;
    int w;
    if (!g_tr_slot) return 0;
    w = snprintf(buf, cap, "{\"hist\":1,\"slot\":%llu,\"ms\":%d,\"thr\":\"", (unsigned long long)g_tr_slot, TR_SLOT_MS);
    if (w <= 0 || (size_t)w >= cap) return 0;
    n = (size_t)w;
    if (n + 6 * TR_N + 64 + DS_MAX * 48 >= cap) return 0;
    for (i = 0; i < TR_N; i++) { unsigned char v = g_tr_thr[(g_tr_slot + 1 + i) % TR_N]; buf[n++] = hx[v >> 4]; buf[n++] = hx[v & 15]; }
    memcpy(buf + n, "\",\"brk\":\"", 9); n += 9;
    for (i = 0; i < TR_N; i++) { unsigned char v = g_tr_brk[(g_tr_slot + 1 + i) % TR_N]; buf[n++] = hx[v >> 4]; buf[n++] = hx[v & 15]; }
    memcpy(buf + n, "\",\"rpm\":\"", 9); n += 9;
    for (i = 0; i < TR_N; i++) { unsigned char v = g_tr_rpm[(g_tr_slot + 1 + i) % TR_N]; buf[n++] = hx[v >> 4]; buf[n++] = hx[v & 15]; }
    memcpy(buf + n, "\",\"ds\":[", 8); n += 8;
    n += ds_list(buf + n, cap - n - 4, -1);
    memcpy(buf + n, "]}", 2); n += 2;
    return (int)n;
}

static double cpu_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) return 0;
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* ---------- slip study (recorded only, nothing shown) ----------
 * While a page is open the daemon listens on D-Bus (no requests but GetGearPos once per connection):
 *   com.jci.vbs.bcm WheelSpeedNotification (qqqqqqt): frame counter, 0, FL, FR, RL, RR, time stamp;
 *     raw 0.01 km/h, 10000 = 0, from VIM 0x100 (the VIP's average of CAN 0x215). This car (0.7.2):
 *     every ~100 ms, the four wheels in this order; the time stamp is always 0.
 *   com.jci.vbs.bcm GearPosNotification (y) / GetGearPos: the car's gear, on change
 *     (this car, 0.7.2: 0 = neutral, 1-6, 14 = reverse)
 *   com.jci.vbs.vwm DrvSlipCtlLamp_D_Rq (y): slip-control lamp request (CAN 0x415 via VIM 0x104),
 *     expected to flash while TCS/DSC intervenes (not seen yet: TC was off on the 0.7.2 drive)
 * Each wheel message makes a row: the wheels with the latest SMDB values. A row starts an event when
 *   spin: the rears run ahead of the fronts by more than SLIP_SPIN_PCT (the rear axle taken onto the front
 *         axle's longer arc in a turn: sqrt(rear^2 + (yaw x wheelbase)^2) while yaw is known),
 *   lr:   under throttle the rear wheels differ by more than the turn explains (yaw x track):
 *         one inside wheel spinning (open differential) vs both together (limited slip),
 *   lock: under braking one wheel falls behind the four-wheel average by more than SLIP_LOCK_PCT,
 *   lamp: the slip-control lamp request changed.
 * An event (1 s before the first such row to 1 s after the last, at most SLIP_MAX_ROWS) goes to
 * <log>.slip. Every 2 min the log gets the same numbers while cruising: the noise to clear. */
#define YAW_CENTRE 2047.0
#define YAW_COUNTS_PER_DPS 26.5
#define TRACK_REAR_M 1.505
#define WHEELBASE_M 2.31          /* ND: 2,310 mm */
#define SLIP_PRE 10
#define SLIP_POST 10
#define SLIP_MAX_ROWS 60
#define SLIP_EVENTS_MAX 6        /* per SLIP_QUOTA_MS from the first event (page changes do not reset it) */
#define SLIP_ROWS_MAX 360         /* rows written per SLIP_QUOTA_MS (3 a second): a wheel that reads off for good
                                   * (spare tyre) makes one endless event; this bounds the file for the log budget */
#define SLIP_SPIN_PCT 5.0
#define SLIP_LR_PCT 5.0
#define SLIP_LOCK_PCT 8.0
#define SLIP_LAMP_LINES 30       /* lamp changes logged per window */
typedef struct {
    uint64_t t;
    double w[4], v, yaw, ay, ax, thr, brk, spin, lr, lock;
    unsigned char has_v, has_yaw, has_ay, has_ax, has_thr, has_brk, ok_spin, ok_lr, ok_lock;
    int gear, lamp, why;
} slip_row_t;
static slip_row_t g_pre[SLIP_PRE], g_ev[SLIP_MAX_ROWS];
static int g_pre_n, g_pre_i, g_ev_n, g_ev_post, g_ev_on, g_ev_why, g_ev_id, g_ev_count, g_ev_dropped, g_prev_why;
static int g_ev_quota;               /* events written in the quota window (not reset by reports) */
static int g_ev_part;                /* a long event is written in parts of SLIP_MAX_ROWS: 1, 2, ... */
static int g_rows_quota;             /* rows written in the rows window */
static long g_rows_cut;              /* rows not written for SLIP_ROWS_MAX (reported every 2 min) */
static uint64_t g_rows_quota_t0;
static uint64_t g_ev_t0;             /* the first triggering row (same clock as the log lines) */
static uint64_t g_ev_quota_t0, g_slip_last_t;   /* quota window start; the last wheel row */
#define SLIP_QUOTA_MS 120000
#define SLIP_GAP_MS 500           /* wheel rows come every ~100 ms: a longer pause is a gap */
static int g_lamp = -1, g_lamp_changed, g_lamp_lines;
static long g_slip_rows, g_nz_n[3];
static double g_nz_s[3], g_nz_ss[3], g_nz_ext[3];   /* spin, lr, lock while cruising: sum, squares, extreme */

static void slipf_(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog_to(LG_SLIP, fmt, ap);
    va_end(ap);
}

static const char *slip_num(char *b, size_t n, int has, const char *fmt, double v)
{
    if (has) snprintf(b, n, fmt, v); else snprintf(b, n, "-");
    return b;
}

static void slip_why(char *b, size_t n, int why)
{
    snprintf(b, n, "%s%s%s%s", why & 1 ? "spin," : "", why & 2 ? "lr," : "", why & 4 ? "lock," : "", why & 8 ? "lamp," : "");
    if (*b) b[strlen(b) - 1] = 0;
}

/* write the collected rows: the whole event (final) or one part of a long one that goes on */
static void slip_write(int final)
{
    char why[32], a[7][16];
    double pspin = 0, plr = 0, plock = 0;
    uint64_t t0 = g_ev_t0, t = now_ms();
    int i, n;
    if (!g_ev_on) return;
    if (!g_rows_quota_t0 || t - g_rows_quota_t0 >= SLIP_QUOTA_MS) { g_rows_quota_t0 = t; g_rows_quota = 0; }
    n = g_ev_n < SLIP_ROWS_MAX - g_rows_quota ? g_ev_n : SLIP_ROWS_MAX - g_rows_quota;   /* the first rows of the part */
    g_rows_cut += g_ev_n - n;
    g_rows_quota += n;
    for (i = 0; i < g_ev_n; i++) {
        const slip_row_t *r = &g_ev[i];
        if (r->ok_spin && r->spin > pspin) pspin = r->spin;
        if (r->ok_lr && fabs(r->lr) > fabs(plr)) plr = r->lr;
        if (r->ok_lock && r->lock < plock) plock = r->lock;
    }
    slip_why(why, sizeof why, g_ev_why);
    if (n > 0)
        slipf_("ev %d %s why=%s rows=%d t0=%llu peak spin=%.1f lr=%.1f lock=%.1f%s", g_ev_id, g_ev_part > 1 ? "cont" : "start", why,
               n, (unsigned long long)t0, pspin, plr, plock, n < g_ev_n ? " cut" : "");
    for (i = 0; i < n; i++) {
        const slip_row_t *r = &g_ev[i];
        slip_why(why, sizeof why, r->why);
        slipf_("ev %d %+lld v=%s w=%.2f,%.2f,%.2f,%.2f yaw=%s ay=%s ax=%s thr=%s brk=%s gear=%d lamp=%d spin=%.1f lr=%s lock=%.1f%s%s",
               g_ev_id, (long long)r->t - (long long)t0, slip_num(a[0], 16, r->has_v, "%.1f", r->v),
               r->w[0], r->w[1], r->w[2], r->w[3], slip_num(a[1], 16, r->has_yaw, "%.1f", r->yaw),
               slip_num(a[2], 16, r->has_ay, "%.2f", r->ay), slip_num(a[3], 16, r->has_ax, "%.2f", r->ax),
               slip_num(a[4], 16, r->has_thr, "%.0f", r->thr), slip_num(a[5], 16, r->has_brk, "%.0f", r->brk),
               r->gear, r->lamp, r->spin, slip_num(a[6], 16, r->ok_lr, "%.1f", r->lr), r->lock,
               r->why ? " *" : "", why);
    }
    g_ev_n = 0;
    if (final) g_ev_on = 0; else g_ev_part++;
}

static void slip_flush(void) { slip_write(1); }

/* the wheel messages stopped (page closed, bus gone): an event ends, the next one starts fresh */
static void slip_gap(void)
{
    slip_flush();
    g_pre_n = 0; g_prev_why = 0; g_slip_last_t = 0;
}

/* the lamp request is sent on change only: after a disconnection its value is not known */
static void slip_lamp_unknown(void)
{
    g_lamp = -1; g_lamp_changed = 0;
}

static void slip_lamp(int v)
{
    if (g_lamp < 0) {   /* change-only: a first value other than 0 is a change we did not see begin */
        logf_("slip lamp first %d", v);
        if (v != 0) g_lamp_changed = 1;
    }
    else if (v != g_lamp) {
        g_lamp_changed = 1;
        if (g_lamp_lines++ < SLIP_LAMP_LINES) logf_("slip lamp %d -> %d", g_lamp, v);
    }
    g_lamp = v;
}

static void slip_wheels(const int raw[4])
{
    slip_row_t r;
    double front, rear, avg, minw, exp_lr;
    int k;
    memset(&r, 0, sizeof r);
    r.t = now_ms();
    if (g_slip_last_t && r.t - g_slip_last_t > SLIP_GAP_MS) slip_gap();   /* no old context across a pause */
    g_slip_last_t = r.t;
    for (k = 0; k < 4; k++) r.w[k] = (raw[k] - 10000) / 100.0;
    r.has_v = g_fld[F_SPEED].have && g_fld[F_SPEED].raw >= 0 && g_fld[F_SPEED].raw < 40000;
    r.v = g_fld[F_SPEED].raw / 100.0;
    r.has_yaw = g_fld[F_YAW].have && g_fld[F_YAW].raw > 0 && g_fld[F_YAW].raw < 4094;
    r.yaw = (g_fld[F_YAW].raw - YAW_CENTRE) / YAW_COUNTS_PER_DPS;   /* + = left */
    r.has_ay = (unsigned char)g_acc_lat.ok; r.ay = g_acc_lat.filt;
    r.has_ax = (unsigned char)g_acc_lon.ok; r.ax = g_acc_lon.filt;
    r.has_thr = g_fld[F_THR].have && g_fld[F_THR].raw >= 0 && g_fld[F_THR].raw <= 1023;
    r.thr = g_fld[F_THR].raw * THR_PCT_PER_COUNT;
    r.has_brk = g_fld[F_BRK].have && g_fld[F_BRK].raw >= 0 && g_fld[F_BRK].raw < 8192;
    r.brk = g_fld[F_BRK].raw * BRK_BAR_PER_COUNT - BRK_BAR_OFFSET;
    if (r.brk < 0) r.brk = 0;
    r.gear = g_ecu_gear; r.lamp = g_lamp;
    front = (r.w[0] + r.w[1]) / 2; rear = (r.w[2] + r.w[3]) / 2; avg = (front + rear) / 2;
    minw = r.w[0];
    for (k = 1; k < 4; k++) if (r.w[k] < minw) minw = r.w[k];
    r.ok_spin = front > 10;
    {   /* in a turn the front axle runs the longer arc: the rear axle's speed on it is sqrt(rear^2 + (yaw x wheelbase)^2)
         * (the 2026-11-24 drive's garage ramp read down to -12 % without this term) */
        double wl = r.yaw * M_PI / 180.0 * WHEELBASE_M * 3.6, ra = r.has_yaw && rear > 0 ? sqrt(rear * rear + wl * wl) : rear;
        r.spin = (ra - front) / (front > 5 ? front : 5) * 100;
    }
    r.ok_lr = r.ok_spin && r.has_yaw;
    exp_lr = r.yaw * M_PI / 180.0 * TRACK_REAR_M * 3.6;   /* turning left: the right wheel is outside */
    r.lr = ((r.w[3] - r.w[2]) - exp_lr) / (rear > 5 ? rear : 5) * 100;
    r.ok_lock = avg > 15;
    r.lock = (minw - avg) / (avg > 5 ? avg : 5) * 100;
    if (r.ok_spin && r.spin > SLIP_SPIN_PCT) r.why |= 1;
    if (r.ok_lr && r.has_thr && r.thr >= 30 && fabs(r.lr) > SLIP_LR_PCT) r.why |= 2;
    if (r.ok_lock && r.has_brk && r.brk >= 10 && r.lock < -SLIP_LOCK_PCT) r.why |= 4;
    if (g_lamp_changed) { r.why |= 8; g_lamp_changed = 0; }
    g_slip_rows++;
    if (!r.why && front > 20 && r.has_thr && r.thr < 20 && r.has_brk && r.brk < 2) {   /* cruising: the noise */
        double x[3];
        x[0] = r.spin; x[1] = r.lr; x[2] = r.lock;
        for (k = 0; k < 3; k++) {
            if (k == 1 && !r.ok_lr) continue;
            g_nz_n[k]++; g_nz_s[k] += x[k]; g_nz_ss[k] += x[k] * x[k];
            if (fabs(x[k]) > fabs(g_nz_ext[k])) g_nz_ext[k] = x[k];
        }
    }
    if (g_ev_on) {
        if (g_ev_n < SLIP_MAX_ROWS) g_ev[g_ev_n++] = r;
        if (r.why) { g_ev_why |= r.why; g_ev_post = SLIP_POST; }
        else if (--g_ev_post <= 0) slip_flush();
        if (g_ev_on && g_ev_n >= SLIP_MAX_ROWS) slip_write(0);   /* still going: same event, next part */
    } else if (r.why) {
        if (!g_ev_quota_t0 || r.t - g_ev_quota_t0 >= SLIP_QUOTA_MS) { g_ev_quota_t0 = r.t; g_ev_quota = 0; }
        if (g_ev_quota < SLIP_EVENTS_MAX) {
            int i, start = (g_pre_i - g_pre_n + SLIP_PRE) % SLIP_PRE;
            g_ev_n = 0;
            for (i = 0; i < g_pre_n; i++) g_ev[g_ev_n++] = g_pre[(start + i) % SLIP_PRE];
            g_ev[g_ev_n++] = r;
            g_ev_on = 1; g_ev_why = r.why; g_ev_post = SLIP_POST; g_ev_id++; g_ev_count++; g_ev_quota++;
            g_ev_part = 1; g_ev_t0 = r.t;
        } else if (!g_prev_why) g_ev_dropped++;
    }
    g_prev_why = r.why;
    g_pre[g_pre_i] = r; g_pre_i = (g_pre_i + 1) % SLIP_PRE;
    if (g_pre_n < SLIP_PRE) g_pre_n++;
}

/* from the sampling loop: wheel messages that stopped end the event being collected */
static void slip_tick(uint64_t t)
{
    if (g_slip_last_t && t - g_slip_last_t > SLIP_GAP_MS) slip_gap();
}

/* every 2 min and when the last page closes: the cruising noise and the event count */
static void slip_report(int end)
{
    static const char *const nm[3] = {"spin", "lr", "lock"};
    char b[3][64];
    int k;
    if (end) slip_gap();
    if (!g_slip_rows) return;
    for (k = 0; k < 3; k++) {
        double n = (double)g_nz_n[k], m = n ? g_nz_s[k] / n : 0, v = n ? g_nz_ss[k] / n - m * m : 0;
        snprintf(b[k], sizeof b[k], "%s n=%ld avg=%.2f sd=%.2f ext=%.2f", nm[k], g_nz_n[k], m, v > 0 ? sqrt(v) : 0, g_nz_ext[k]);
    }
    logf_("slip noise %s %s %s", b[0], b[1], b[2]);
    logf_("slip rows=%ld events=%d dropped=%d rows_cut=%ld", g_slip_rows, g_ev_count, g_ev_dropped, g_rows_cut);
    g_slip_rows = 0; g_ev_count = 0; g_ev_dropped = 0; g_lamp_lines = 0; g_rows_cut = 0;
    memset(g_nz_n, 0, sizeof g_nz_n); memset(g_nz_s, 0, sizeof g_nz_s);
    memset(g_nz_ss, 0, sizeof g_nz_ss); memset(g_nz_ext, 0, sizeof g_nz_ext);
}

/* ---------- FUEL page (this drive = this CMU boot; nothing is kept on flash) ----------
 * Sources (PHASE2_KO.md, FUEL):
 *   SMDB FuelPulse and Odocount: rolling counters of the ECU (CAN 0x420 bytes 2 and 1, VIP group 0x107),
 *     written by VBS before it sends them on D-Bus; sent on change only. They run 0..254 and then 0 again:
 *     VDM drops a raw 0xff as invalid (VDM_UpdateCVD_FuelPulse/_Odocount) and the stock trip computer
 *     counts a wrap as + 255 (VDM_UpdatePID_Drv1AmntFuel, VDM_UpdatePID_Drv1Dstnc: new < old -> new - old
 *     + 255). The 0.7.5 car log agrees: 254 is the highest value read, 255 never; a count of 256 ran ahead
 *     of the stock PID_Drv1AmntFuel_curr by one per wrap (8309 against 8278 over about 32 wraps), and a
 *     change that wraps comes after the usual interval, not a doubled one. So one read gives
 *     delta = (new - old) mod 255; a raw 255, should it ever be read, is skipped (not a value).
 *   Scales: the stock per-drive average (VDM_UpdatePID_Drv1AvlFuelE) is 1000 x PID_Drv1Dstnc_curr /
 *     PID_Drv1AmntFuel_curr in 0.1 km/L, where Drv1Dstnc is the Odocount total / 100
 *     (VDM_UpdatePID_Drv1Dstnc) and Drv1AmntFuel the FuelPulse total: km/L = Odocount counts / FuelPulse
 *     counts. With ODO_M_PER_COUNT = 0.2 m (against the odometer; the 0.1992 used before was 0.2 x
 *     255/256, the wrap error taken into the scale) the same ratio means 0.2 mL per FuelPulse count:
 *     FUEL_COUNTS_PER_L = 5000, so DRIVE AVG agrees with the car's own trip average. (A public ND
 *     calibration from 5 fill-ups, 144 L, gave 4985 counts per litre: 0.3 % apart.)
 *   A counter is trusted from its first change after mapping (the first value may be the database
 *     default 0, and a jump from it would count hundreds of counts); a step above *_STEP_MAX in one
 *     read or a pause of more than CTR_GAP_MS starts it again without counting (logged as resync).
 *   TOTAL AVG: the cluster's cumulative average, raw 0.01 L/100km (km/L = 10000 / raw); 0xfffe =
 *     reset, 0xfffd = out of range, above 16100 invalid. From the stock EEM service's SMDB copy
 *     (vdm_history_data HVD_CumAvgFuelEff_curr, kept across boots) and, while a page is open, the
 *     VBS signal com.jci.vbs.eem CmltAvlFuelE_D_HEC; the newest of the two wins.
 * Values: DRIVE AVG = all odo counts / all fuel counts; INSTANT = the last 3 s, longer (up to 10 s, in
 * whole seconds) until the window holds INST_MIN_FUEL fuel counts, none while stopped; the 60-min
 * chart = per-minute buckets (minutes of uptime), each bar the distance over the fuel of its period.
 * Fuel cut (simple rule, logged for a better one): moving faster than CUT_MIN_KMH above CUT_MIN_RPM,
 * the Odocount still advancing, and no FuelPulse change for CUT_STALL_MS; it ends at the next fuel
 * count or when rpm or speed drop to the limits. Only the first cut in each FuelPulse pause is
 * logged and counted, while all qualifying distance is kept. A cut ended by the rpm limit while the
 * counter stays silent logs that tail when the counter resumes (or the car stops): "fuel cut_tail ms= rpm= end=", the rpm the fuel
 * came back at, so a drive gives the car's own resume rpm. */
#define FUEL_COUNTS_PER_L 5000.0     /* the stock trip average's ratio (see above) */
#define ODO_M_PER_COUNT 0.2
#define CTR_MOD 255                 /* the counters run 0..254 */
#define FUEL_STEP_MAX 60            /* per read; full load is about 4 counts per 100 ms */
#define ODO_STEP_MAX 160            /* per read; 250 km/h is about 35 counts per 100 ms */
#define CTR_GAP_MS 1000
#define CUT_MIN_KMH 15.0
#define CUT_MIN_RPM 900.0           /* 1,200 until v1.6.4: 34 of 123 cuts of the 2026-11-24 drive ended at it with the
                                     * counter still silent, which ran on to 750-794 rpm in gear (4 of 4 seen) */
#define CUT_STALL_MS 1500
#define ODO_ADVANCE_MS 600          /* "advancing": the Odocount changed this recently */
#define INST_MIN_S 3
#define INST_MAX_S 10
#define INST_MIN_FUEL 20
#define KML_MAX 99.9                /* DRIVE AVG and INSTANT are capped here */
#define BAR_KML_MAX 50.0            /* a chart bar (a coasting minute would stretch the scale) */
#define TOTAL_RAW_MAX 16100
#define TRIP_WRAP_HI 65000          /* above this a fall to below TRIP_WRAP_LO is taken as a 16-bit wrap */
#define TRIP_WRAP_LO 1000
#define TRIP_NEW_DROP 50            /* the car's per-drive fuel total fell by more: it started a new drive */
#define MIN_RING 64                 /* per-minute buckets: 60 minutes back and a little more */
#define SEC_RING 16
#define FUEL_EV_LINES 30            /* cut and stall lines per report period */
#define TOTAL_LINES 20              /* TOTAL AVG raw changes logged per report period */

typedef struct {
    int state;                      /* 0 nothing yet, 1 first value (not trusted), 2 counting */
    int32_t first, prev;
    uint64_t prev_t, chg_t;         /* the last read; the last change */
    uint64_t total;                 /* counts since counting started (this boot) */
    uint32_t r_counts, r_chg, r_int_min, r_int_max, r_wraps, r_resync, r_s254, r_s255;   /* for the report */
    uint64_t r_int_sum, r_wrap_int_sum;
    int32_t r_max;
    int gap_restart;                /* after a pause the time since the last change starts again (FuelPulse) */
} ctr_t;
static ctr_t g_cf, g_co;            /* FuelPulse, Odocount */
static int g_fuel_started;          /* both counters counted once: the drive values exist */
static uint64_t g_minute_ms = 60000;   /* --minute-ms (tests) */
typedef struct { int64_t min; uint32_t fuel, odo; int odo_ok; } minute_t;   /* odo_ok: the Odocount was readable */
static minute_t g_min[MIN_RING];
typedef struct { uint64_t sec, fuel, odo; int ok; } persec_t;
static persec_t g_ps[SEC_RING];
static uint64_t g_fuel_sec;         /* the second of the last 1 Hz step */
static int g_inst_ok;
static double g_inst;
static int g_cut;                   /* in a fuel cut now */
static uint64_t g_cut_odo;          /* odo counts driven in a cut */
static uint64_t g_cut_pause;        /* last FuelPulse change before the cut we record */
typedef struct { int on; uint64_t t0, since; double rpm, v, thr; int has_rpm, has_v, has_thr, gear, had_cut; } fev_t;
static fev_t g_fc, g_fs;            /* the cut and the stall (no fuel count while moving) being watched */
static int g_tail_on;               /* a cut ended at CUT_MIN_RPM and the counter is still silent */
static uint64_t g_tail_t0;
static int g_total_raw = -1, g_total_logged = -1, g_total_lines;   /* -1: no value */
static int32_t g_trip_fuel = -1;    /* the car's per-drive fuel total last read (PID_Drv1AmntFuel_curr) */
static uint64_t g_drive_t0;         /* when this drive began: the daemon's start, or the car's new drive */
static int32_t g_total_smdb = -1;   /* the last value read from the SMDB copy */
static int g_total_dbus;            /* a signal came on this D-Bus connection: it is the newer source */
static uint32_t g_r_cut, g_r_stall, g_r_lines, g_r_dropped, g_r_idle_counts;
static uint64_t g_r_idle_ms, g_fuel_last_t;

static void fuel_init(void)
{
    int i;
    for (i = 0; i < MIN_RING; i++) g_min[i].min = -1;
    g_cf.r_int_min = g_co.r_int_min = UINT32_MAX;
    g_cf.gap_restart = 1;
}

/* counts were missed (a pause, a jump, another database): INSTANT starts its window again */
static void fuel_window_clear(void)
{
    int i;
    for (i = 0; i < SEC_RING; i++) g_ps[i].ok = 0;
    g_inst_ok = 0;
}

/* the current database is gone: its counters are trusted again only after a new first change */
static void fuel_unmapped(void)
{
    g_cf.state = 0; g_co.state = 0;
    fuel_window_clear();   /* INSTANT does not reach across the gap */
}

static void main_unmapped(void)
{
    motion_reset();   /* another database (or none): speed history from the old one is meaningless */
    reset_baseline(); /* and its first values are a new baseline, not changes */
    fuel_unmapped();
}

/* one read of a counter; returns the counts it advanced (0 when not counted) */
static int ctr_step(ctr_t *c, int have, int32_t raw, uint64_t t, int step_max)
{
    int d, gap;
    uint64_t dt;
    if (!have || raw < 0 || raw > 255) return 0;
    if (raw == 255) { c->r_s255++; return 0; }   /* not a counter value (VDM never writes it): skipped */
    if (raw == 254) c->r_s254++;
    if (raw > c->r_max) c->r_max = raw;
    if (c->state == 0) { c->state = 1; c->first = c->prev = raw; c->prev_t = t; return 0; }
    if (c->state == 1) {
        if (raw != c->first) { c->state = 2; c->chg_t = t; }   /* the writer's own values from here on */
        c->prev = raw; c->prev_t = t;
        return 0;
    }
    gap = t - c->prev_t > CTR_GAP_MS;
    c->prev_t = t;
    if (gap) {   /* not watched for a while (no page, page-only mode): what happened meanwhile is unknown */
        if (raw != c->prev || c->gap_restart) c->chg_t = t;   /* no "no fuel for 1.5 s" from an unwatched time */
        if (raw != c->prev) c->r_resync++;
        c->prev = raw;
        fuel_window_clear();
        return 0;
    }
    if (raw == c->prev) return 0;
    d = raw - c->prev;
    if (d < 0) d += CTR_MOD;   /* through 254 -> 0 */
    dt = t - c->chg_t;
    if (d > step_max) { c->r_resync++; c->prev = raw; c->chg_t = t; fuel_window_clear(); return 0; }
    c->r_chg++; c->r_int_sum += dt;
    if (dt < c->r_int_min) c->r_int_min = (uint32_t)dt;
    if (dt > c->r_int_max) c->r_int_max = (uint32_t)dt;
    if (raw < c->prev) { c->r_wraps++; c->r_wrap_int_sum += dt; }
    c->prev = raw; c->chg_t = t; c->total += (uint64_t)d; c->r_counts += (uint32_t)d;
    return d;
}

static double fuel_kml(uint64_t odo, uint64_t fuel)
{
    return (odo * ODO_M_PER_COUNT / 1000.0) / (fuel / FUEL_COUNTS_PER_L);
}

static minute_t *fuel_minute(uint64_t t)
{
    int64_t m = (int64_t)(t / g_minute_ms);
    minute_t *b = &g_min[m % MIN_RING];
    if (b->min != m) { b->min = m; b->fuel = 0; b->odo = 0; b->odo_ok = 0; }
    return b;
}

static void fuel_total_set(int raw, const char *via)
{
    g_total_raw = (raw >= 1 && raw <= TOTAL_RAW_MAX) ? raw : -1;   /* 0xfffe reset, 0xfffd out of range */
    if (raw == g_total_logged) return;
    g_total_logged = raw;
    if (g_total_lines++ < TOTAL_LINES) logf_("fuel total raw=%d via %s", raw, via);
}

/* the D-Bus connection closed: the stock copy is the source again (from its next change) */
static void fuel_dbus_closed(void)
{
    g_total_dbus = 0;
}

/* the signal: the newest word while connected. The stock copy only echoes valid values (a reset is
 * never stored), so while signals come it is only followed, not used: a late echo of an older
 * average must not undo a newer reset. After the connection closes, its next change counts again. */
static void fuel_total_dbus(int raw)
{
    g_total_dbus = 1;
    fuel_total_set(raw, "dbus");
}

static void fev_start(fev_t *e, uint64_t t, uint64_t since, int has_rpm, double rpm, int has_v, double v, int has_thr, double thr, int gear)
{
    e->on = 1; e->t0 = t; e->since = since; e->had_cut = 0;
    e->has_rpm = has_rpm; e->rpm = rpm; e->has_v = has_v; e->v = v; e->has_thr = has_thr; e->thr = thr; e->gear = gear;
}

/* one line per episode: times (uptime ms), the time without fuel counts when it began, rpm, speed and
 * pedal at both ends, the gear at the start, why it ended */
static void fev_end(fev_t *e, const char *kind, uint64_t t, int has_rpm, double rpm, int has_v, double v, int has_thr, double thr, const char *why)
{
    char r0[16], r1[16], v0[16], v1[16], p0[16], p1[16];
    e->on = 0;
    if (g_r_lines >= FUEL_EV_LINES) { g_r_dropped++; return; }
    g_r_lines++;
    snprintf(r0, sizeof r0, e->has_rpm ? "%.0f" : "-", e->rpm); snprintf(r1, sizeof r1, has_rpm ? "%.0f" : "-", rpm);
    snprintf(v0, sizeof v0, e->has_v ? "%.1f" : "-", e->v); snprintf(v1, sizeof v1, has_v ? "%.1f" : "-", v);
    snprintf(p0, sizeof p0, e->has_thr ? "%.0f" : "-", e->thr); snprintf(p1, sizeof p1, has_thr ? "%.0f" : "-", thr);
    logf_("fuel %s t=%llu-%llu dur=%llu nofuel=%llu rpm=%s->%s v=%s->%s gear=%d pedal=%s->%s end=%s", kind,
          (unsigned long long)e->t0, (unsigned long long)t, (unsigned long long)(t - e->t0), (unsigned long long)e->since,
          r0, r1, v0, v1, e->gear, p0, p1, why);
}

/* every sampling tick: the counters, the minute buckets, the fuel cut */
static void fuel_tick(uint64_t t, int have_kmh, double kmh, int have_rpm, double rpm, int have_thr, double thr, int gear)
{
    int df = ctr_step(&g_cf, g_fld[F_FUEL].have, g_fld[F_FUEL].raw, t, FUEL_STEP_MAX);
    int dob = ctr_step(&g_co, g_fld[F_ODO].have, g_fld[F_ODO].raw, t, ODO_STEP_MAX);
    int counting = g_cf.state == 2 && g_co.state == 2, stalled, moving, cutc;
    const char *why;
    uint64_t dt = g_fuel_last_t ? t - g_fuel_last_t : 0;
    g_fuel_last_t = t;
    /* each counter counts on its own: parked at the start, the Odocount does not move (and is not
     * trusted yet) while the idling engine already uses fuel */
    if (g_cf.state == 2) {
        minute_t *b = fuel_minute(t);   /* a minute with the counters running, even without counts */
        g_fuel_started = 1;
        b->fuel += (uint32_t)df; b->odo += (uint32_t)dob;
        if (g_co.state > 0) b->odo_ok = 1;
        if (have_kmh && kmh < 0.5 && have_rpm && rpm > 300 && dt < 500) { g_r_idle_ms += dt; g_r_idle_counts += (uint32_t)df; }
    }
    if (!counting) {   /* no cut without both counters */
        if (g_fc.on) { g_r_cut++; fev_end(&g_fc, "cut", t, have_rpm, rpm, have_kmh, kmh, have_thr, thr, "gap"); }
        g_fs.on = 0; g_tail_on = 0;
        g_cut = 0; g_cut_pause = 0;
        return;
    }
    stalled = t - g_cf.chg_t >= CUT_STALL_MS;
    moving = have_kmh && kmh >= 1.0 && t - g_co.chg_t <= ODO_ADVANCE_MS;
    cutc = stalled && moving && kmh > CUT_MIN_KMH && have_rpm && rpm > CUT_MIN_RPM;
    why = df ? "fuel" : !moving ? "stop" : (!have_rpm || rpm <= CUT_MIN_RPM) ? "rpm" : "speed";
    if (g_fc.on && !cutc) {
        g_r_cut++;
        fev_end(&g_fc, "cut", t, have_rpm, rpm, have_kmh, kmh, have_thr, thr, why);
        if (!strcmp(why, "rpm") && g_fs.on) { g_tail_on = 1; g_tail_t0 = t; }
    }
    if ((g_tail_on && (!g_fs.on || !(stalled && moving))) || (g_tail_on && cutc)) {   /* the tail ends: fuel, a stop or a new cut */
        char r1[16];
        g_tail_on = 0;
        snprintf(r1, sizeof r1, have_rpm ? "%.0f" : "-", rpm);
        if (g_r_lines >= FUEL_EV_LINES) g_r_dropped++;
        else { g_r_lines++; logf_("fuel cut_tail ms=%llu rpm=%s end=%s", (unsigned long long)(t - g_tail_t0), r1, cutc ? "cut" : why); }
    }
    if (g_fs.on && !(stalled && moving)) {
        if (!g_fs.had_cut) { g_r_stall++; fev_end(&g_fs, "stall", t, have_rpm, rpm, have_kmh, kmh, have_thr, thr, why); }
        g_fs.on = 0;
    }
    if (!g_fs.on && stalled && moving) fev_start(&g_fs, t, t - g_cf.chg_t, have_rpm, rpm, have_kmh, kmh, have_thr, thr, gear);
    if (cutc && g_cut_pause != g_cf.chg_t) {
        g_cut_pause = g_cf.chg_t;
        fev_start(&g_fc, t, t - g_cf.chg_t, have_rpm, rpm, have_kmh, kmh, have_thr, thr, gear);
    }
    g_cut = cutc;
    if (g_cut) {
        g_fs.had_cut = 1;
        g_cut_odo += (uint64_t)dob;
    }
}

/* once a second: INSTANT and the TOTAL AVG from the SMDB copy */
static void fuel_second(uint64_t t, int have_kmh, double kmh)
{
    uint64_t sec = t / 1000;
    persec_t *now;
    int32_t raw;
    int k, counting = g_cf.state == 2 && g_co.state == 2;   /* INSTANT needs both */
    if (sec == g_fuel_sec) return;
    g_fuel_sec = sec;
    /* the engine restarted while the CMU stayed on: the car's own drive values (its Fuel Efficiency
     * Monitor) start again, so DRIVE AVG, USED, DISTANCE, CUT % and TIME do too */
    if (smdb_read(&g_vdm, V_FUEL, &raw)) {
        /* a fall from 65001..65535 to near 0 is the counter wrapping (should it be 16-bit; about 13 L), not a new drive;
         * from above 65535 the counter is wider and the fall is a new drive */
        if (g_trip_fuel >= 0 && raw + TRIP_NEW_DROP < g_trip_fuel && !(g_trip_fuel > TRIP_WRAP_HI && g_trip_fuel <= 65535 && raw < TRIP_WRAP_LO)) {
            logf_("fuel drive new: car trip fuel %d -> %d; drive values start again (were fuel=%llu odo=%llu)", g_trip_fuel, raw,
                  (unsigned long long)g_cf.total, (unsigned long long)g_co.total);
            g_cf.total = 0; g_co.total = 0; g_cut_odo = 0; g_drive_t0 = t;
            fuel_window_clear();
        }
        g_trip_fuel = raw;
    }
    now = &g_ps[sec % SEC_RING];
    now->sec = sec; now->fuel = g_cf.total; now->odo = g_co.total; now->ok = counting;
    g_inst_ok = 0;
    if (counting && have_kmh && kmh >= 1.0) {
        uint64_t f = 0, o = 0;
        int found = 0;
        for (k = 1; k <= INST_MAX_S; k++) {   /* every second of the window must have been counted */
            const persec_t *e = &g_ps[(sec - (uint64_t)k) % SEC_RING];
            if (sec < (uint64_t)k || e->sec != sec - (uint64_t)k || !e->ok) break;
            if (k < INST_MIN_S) continue;
            f = now->fuel - e->fuel; o = now->odo - e->odo; found = 1;
            if (f >= INST_MIN_FUEL) break;
        }
        if (found && (f || o)) {
            g_inst_ok = 1;
            g_inst = f ? fuel_kml(o, f) : KML_MAX;
            if (g_inst > KML_MAX) g_inst = KML_MAX;
        }
    }
    if (smdb_read(&g_hist, H_TOTAL, &raw) && raw != g_total_smdb) {   /* stored by the stock EEM service */
        g_total_smdb = raw;
        if (!g_total_dbus) fuel_total_set(raw, "smdb");
    }
}

static int fuel_bar(char *b, size_t n, uint64_t odo, uint64_t fuel, int seen)
{
    double v;
    if (!seen || (!odo && !fuel)) return snprintf(b, n, "null");
    v = fuel ? fuel_kml(odo, fuel) : BAR_KML_MAX;
    return snprintf(b, n, "%.1f", v > BAR_KML_MAX ? BAR_KML_MAX : v);
}

/* {"fuel":1,"up":s,"avg":..,"inst":..,"total":..,"used":L,"cutpct":%,"dist":km,"bars":[30],"coarse":[6]}
 * (null = no value). bars: the 30 minutes up to the current one (rightmost, still running); coarse:
 * the six 5-minute blocks before them, on 5-minute boundaries of the uptime (the newest of them can be
 * shorter: it ends where the 1-minute bars begin). */
static int fuel_message(char *buf, size_t cap, uint64_t t)
{
    char avg[16] = "null", inst[16] = "null", tot[16] = "null", used[16] = "null", cut[16] = "null", dist[16] = "null";
    int64_t m = (int64_t)(t / g_minute_ms), e = m - 30, lb = e >= 0 ? e - e % 5 : 0;
    size_t n;
    int i, w;
    if (g_fuel_started) snprintf(used, sizeof used, "%.4f", g_cf.total / FUEL_COUNTS_PER_L);
    if (g_fuel_started && g_co.state > 0) {   /* no Odocount in the database: nothing that needs the distance */
        if (g_cf.total) { double a = fuel_kml(g_co.total, g_cf.total); snprintf(avg, sizeof avg, "%.4f", a > KML_MAX ? KML_MAX : a); }   /* the GUI truncates to 0.1: no rounding here first */
        snprintf(dist, sizeof dist, "%.4f", g_co.total * ODO_M_PER_COUNT / 1000.0);
        if (g_co.total) snprintf(cut, sizeof cut, "%.1f", 100.0 * (double)g_cut_odo / (double)g_co.total);
    }
    if (g_inst_ok) snprintf(inst, sizeof inst, "%.2f", g_inst);
    if (g_total_raw > 0) snprintf(tot, sizeof tot, "%.2f", 10000.0 / g_total_raw);
    w = snprintf(buf, cap, "{\"fuel\":1,\"up\":%llu,\"avg\":%s,\"inst\":%s,\"total\":%s,\"used\":%s,\"cutpct\":%s,\"dist\":%s,\"bars\":[",
                 (unsigned long long)((t - g_drive_t0) / 1000), avg, inst, tot, used, cut, dist);
    if (w <= 0 || (size_t)w >= cap) return 0;
    n = (size_t)w;
    for (i = 0; i < 30; i++) {
        int64_t mm = m - 29 + i;
        const minute_t *b = mm >= 0 ? &g_min[mm % MIN_RING] : NULL;
        if (n + 16 >= cap) return 0;
        if (i) buf[n++] = ',';
        n += (size_t)fuel_bar(buf + n, cap - n, b ? b->odo : 0, b ? b->fuel : 0, b && b->min == mm && b->odo_ok);
    }
    memcpy(buf + n, "],\"coarse\":[", 12); n += 12;
    for (i = 0; i < 6; i++) {
        int64_t s = lb - 5 * (5 - i), end = i == 5 ? e : s + 4, mm;
        uint64_t fo = 0, od = 0;
        int seen = 0;
        for (mm = s < 0 ? 0 : s; e >= 0 && mm <= end; mm++) {
            const minute_t *b = &g_min[mm % MIN_RING];
            if (b->min == mm && b->odo_ok) { seen = 1; fo += b->fuel; od += b->odo; }
        }
        if (n + 16 >= cap) return 0;
        if (i) buf[n++] = ',';
        n += (size_t)fuel_bar(buf + n, cap - n, od, fo, seen);
    }
    if (n + 3 >= cap) return 0;
    memcpy(buf + n, "]}", 2); n += 2;
    buf[n] = 0;
    return (int)n;
}

static void ctr_report(const char *name, ctr_t *c)
{
    logf_("fuel ctr %s n=%u chg=%u int=%u/%u/%u max=%d s254=%u s255=%u wraps=%u wrap_int=%u resync=%u", name, c->r_counts, c->r_chg,
          c->r_chg ? c->r_int_min : 0, c->r_chg ? (unsigned)(c->r_int_sum / c->r_chg) : 0, c->r_int_max, c->r_max, c->r_s254,
          c->r_s255, c->r_wraps, c->r_wraps ? (unsigned)(c->r_wrap_int_sum / c->r_wraps) : 0, c->r_resync);
    c->r_counts = c->r_chg = c->r_int_max = c->r_wraps = c->r_resync = c->r_s254 = c->r_s255 = 0;
    c->r_int_sum = c->r_wrap_int_sum = 0; c->r_int_min = UINT32_MAX; c->r_max = 0;
}

/* every report: counter statistics (change intervals min/avg/max ms, the highest raw value, how often
 * 254 was read, raw 255 reads skipped as invalid, wraps (changes through 254 -> 0) and their mean interval:
 * about the usual one when the modulus is right), idle use, the drive so far and the stock per-drive
 * values from the vdm database (for comparison only, never shown) */
static void fuel_report(void)
{
    char sv[V_COUNT][16];
    int i;
    for (i = 0; i < V_COUNT; i++) {
        int32_t v;
        if (smdb_read(&g_vdm, i, &v)) snprintf(sv[i], sizeof sv[i], "%d", v); else snprintf(sv[i], sizeof sv[i], "-");
    }
    ctr_report("fuel", &g_cf); ctr_report("odo", &g_co);
    logf_("fuel idle ms=%llu counts=%u per_min=%.1f", (unsigned long long)g_r_idle_ms, g_r_idle_counts,
          g_r_idle_ms ? g_r_idle_counts * 60000.0 / (double)g_r_idle_ms : 0.0);
    logf_("fuel drive fuel=%llu odo=%llu L=%.3f km=%.3f cut_odo=%llu cuts=%u stalls=%u dropped=%u total_raw=%d stock fuel=%s dist=%s avl=%s",
          (unsigned long long)g_cf.total, (unsigned long long)g_co.total, g_cf.total / FUEL_COUNTS_PER_L,
          g_co.total * ODO_M_PER_COUNT / 1000.0, (unsigned long long)g_cut_odo, g_r_cut, g_r_stall, g_r_dropped, g_total_raw,
          sv[V_FUEL], sv[V_DIST], sv[V_AVL]);
    g_r_idle_ms = 0; g_r_idle_counts = 0; g_r_cut = g_r_stall = g_r_lines = g_r_dropped = 0; g_total_lines = 0;
}

/* ---------- the browser's CPU use (for the 2-minute report) ----------
 * The stock browser (/jci/opera/opera, comm "opera") is found once by name in /proc and then read once per
 * report from /proc/<pid>/stat (utime + stime). Its start time (field 22) tells a restarted browser or a
 * reused pid apart: then it is looked for again and that interval has no value ("-"). Nothing is polled. */
static const char *g_proc = "/proc";   /* --proc (tests) */
static struct { int pid; unsigned long long start, ticks; } g_br;

/* comm, utime + stime and start time of /proc/<pid>/stat; 0 when it cannot be read */
static int br_stat(int pid, char *comm, size_t cap, unsigned long long *ticks, unsigned long long *start)
{
    char path[160], buf[1024], *a, *b, *f;
    unsigned long long ut, st;
    int n, fd, k;
    snprintf(path, sizeof path, "%s/%d/stat", g_proc, pid);
    if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) return 0;
    n = (int)read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    a = strchr(buf, '('); b = strrchr(buf, ')');   /* comm may hold spaces and parentheses */
    if (!a || !b || b < a || b[1] != ' ') return 0;
    snprintf(comm, cap, "%.*s", (int)(b - a - 1), a + 1);
    f = b + 2;   /* field 3 (state) */
    for (k = 3; k < 14 && f; k++) { f = strchr(f, ' '); if (f) f++; }
    if (!f || sscanf(f, "%llu %llu", &ut, &st) != 2) return 0;   /* fields 14, 15 */
    for (; k < 22 && f; k++) { f = strchr(f, ' '); if (f) f++; }
    if (!f || sscanf(f, "%llu", start) != 1) return 0;            /* field 22 */
    *ticks = ut + st;
    return 1;
}

static int br_find(void)   /* the browser's pid (the lowest of that name), 0 = none */
{
    DIR *d = opendir(g_proc);
    struct dirent *e;
    int best = 0;
    if (!d) return 0;
    while ((e = readdir(d))) {
        char comm[64], *end;
        unsigned long long tk, sa;
        long pid = strtol(e->d_name, &end, 10);
        if (*end || pid <= 0 || (best && pid > best)) continue;
        if (br_stat((int)pid, comm, sizeof comm, &tk, &sa) && !strcmp(comm, "opera")) best = (int)pid;
    }
    closedir(d);
    return best;
}

/* the browser's CPU ms since the last call into *ms (-1: none this time: not found, gone or restarted).
 * Gone or another process: looked for again at once (a new baseline); not found: again a minute later at
 * the earliest (the daemon starts before the browser at boot) */
static void br_cpu(uint64_t t, double *ms)
{
    static uint64_t next_look;
    char comm[64];
    unsigned long long tk, sa;
    long hz = sysconf(_SC_CLK_TCK);
    *ms = -1;
    if (g_br.pid && br_stat(g_br.pid, comm, sizeof comm, &tk, &sa) && !strcmp(comm, "opera") && sa == g_br.start && tk >= g_br.ticks) {
        *ms = (double)(tk - g_br.ticks) * 1000.0 / (double)(hz > 0 ? hz : 100);
        g_br.ticks = tk;
        return;
    }
    if (!g_br.pid && t < next_look) return;
    g_br.pid = br_find();
    if (g_br.pid && !br_stat(g_br.pid, comm, sizeof comm, &g_br.ticks, &g_br.start)) g_br.pid = 0;
    if (!g_br.pid) next_look = t + 60000;
}

/* every report: the candidate signals since the last one, name=min/max/changes ("-": not read) */
static void cand_report(void)
{
    char b[512];
    size_t n;
    int k;
    n = (size_t)snprintf(b, sizeof b, "candidates");
    for (k = 0; k < C_COUNT && n < sizeof b; k++) {
        if (g_cv[k].n) n += (size_t)snprintf(b + n, sizeof b - n, " %s=%d/%d/%d", CAND_NAMES[k], g_cv[k].min, g_cv[k].max, g_cv[k].chg);
        else n += (size_t)snprintf(b + n, sizeof b - n, " %s=-", CAND_NAMES[k]);
        g_cv[k].n = 0; g_cv[k].chg = 0;
    }
    logf_("%s", b);
}

/* every 2 min (power-off sends no signal): maxima, G sensor use, slip study, own CPU use and the browser's;
 * the state file only when it changed, and not during the boot (g_flash_after). Without a page only
 * intervals in which the car was live are logged. */
static void stats_tick(uint64_t t, int page)
{
    static double cpu0;
    static int any_live;
    double c, br;
    char brs[24];
    if (g_last_live && t - g_last_live < 1000) any_live = 1;
    if (g_last_stats_log == 0) { g_last_stats_log = t; cpu0 = cpu_ms(); br_cpu(t, &br); return; }
    if (t - g_last_stats_log <= g_report_ms) return;
    c = cpu_ms();
    br_cpu(t, &br);
    if (br >= 0) snprintf(brs, sizeof brs, "%.2f%%", br * 100.0 / (double)(t - g_last_stats_log));
    else snprintf(brs, sizeof brs, "-");
    if (page || any_live) {
        /* opera_cpu: the browser's utime + stime in this interval, % of one core ("-": not found, or it was
         * started again in the interval); opera_pid: the process measured (0 = none) */
        logf_("stats thr_raw_max=%d brk_raw_max=%d brk_bar_max=%.1f k_rpm_per_kmh=%.3f cpu=%.2f%% page=%d opera_cpu=%s opera_pid=%d",
              g_thr_max, g_brk_max, g_brk_max * BRK_BAR_PER_COUNT - BRK_BAR_OFFSET, g_k_rpm_per_kmh,
              (c - cpu0) * 100.0 / (double)(t - g_last_stats_log), page, brs, g_br.pid);
        acc_report("lon", &g_acc_lon); acc_report("lat", &g_acc_lat);
        slip_report(0);
        ds_report();
        fuel_report();
        cand_report();
        save_state_when_allowed();
    }
    g_last_stats_log = t; cpu0 = c; any_live = 0;
}

static int build_frame(char *buf, size_t cap, uint64_t t)
{
    int32_t raw;
    int f, live, gear = 0, est = 0, n, temps_ok;
    double kmh = 0, rpm = 0, ay = 0, ax_out = 0, thr = 0, brk = 0;
    int have_kmh, have_rpm, have_thr, have_brk, have_ax = 0, have_ay = 0;
    char sct[16] = "null", sit[16] = "null", sot[16] = "null";

    for (f = 0; f < F_COUNT; f++) {
        if (smdb_read(&g_cur, f, &raw)) {
            /* only a real change counts: a field that just became readable again (start-up, a
             * re-created database) with a frozen value must not look live */
            if (g_fld[f].seen && raw != g_fld[f].raw) g_fld[f].changed = t;
            g_fld[f].have = 1; g_fld[f].seen = 1; g_fld[f].raw = raw;
        } else {
            g_fld[f].have = 0;
        }
    }
    slip_tick(t);
    cand_step();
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
    have_thr = live && g_fld[F_THR].have && g_fld[F_THR].raw >= 0 && g_fld[F_THR].raw <= 1023;
    have_brk = live && g_fld[F_BRK].have && g_fld[F_BRK].raw >= 0 && g_fld[F_BRK].raw < 8192;
    if (have_kmh) kmh = g_fld[F_SPEED].raw / 100.0;
    if (have_rpm) rpm = g_fld[F_RPM].raw * 2.0;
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
    /* G: the car's accelerometers only (see accel_t) */
    {
        int src;
        acc_step(&g_acc_lon, F_LONG, F_LONG_QF);
        acc_step(&g_acc_lat, F_LAT, F_LAT_QF);
        have_ax = live && g_acc_lon.ok; ax_out = g_acc_lon.filt;
        have_ay = live && g_acc_lat.ok; ay = g_acc_lat.filt;
        src = have_ax * 2 + have_ay;
        if (src != g_src_logged) {
            g_src_logged = src;
            logf_("g sensor in use lon=%d lat=%d", have_ax, have_ay);
        }
    }

    /* brake: master cylinder pressure in bar, with the stock firmware's own conversion
     * (libjcivdm VDM_UpdateCVD_BrkLevel: raw * 0.032768 - 5.0 MPa; released about 152 = 0) */
    if (have_brk) {
        if (g_fld[F_BRK].raw > g_brk_max) g_brk_max = g_fld[F_BRK].raw;
        brk = g_fld[F_BRK].raw * BRK_BAR_PER_COUNT - BRK_BAR_OFFSET;
        if (brk < 0) brk = 0;
    }
    if (have_kmh && have_rpm) gear = gear_from(kmh, rpm, g_ax_ok && fabs(g_ax_filt) < 0.05);   /* also learns k */
    est = gear;
    /* shown gear: the car's own signal while it is known (page open: D-Bus), else the estimate.
     * Frame: 1-6, 0 = N, -1 = R, null = none (the estimate never gives N or R) */
    {
        int eg = live ? g_ecu_gear : -1;   /* frozen feed: no gear either, like the other values */
        if (eg >= 0 && eg <= 6) gear = eg;
        else if (eg == 14) gear = -1;
        else if (gear == 0) gear = -2;   /* nothing known */
    }
    tr_put(t, have_thr, thr, have_brk, brk, have_rpm, rpm);
    ds_step(t, have_rpm, rpm, have_kmh, kmh, have_thr, thr, have_brk, brk, live ? g_ecu_gear : -1, est);
    fuel_tick(t, have_kmh, kmh, have_rpm, rpm, have_thr, thr, gear);
    fuel_second(t, have_kmh, kmh);

    if (!buf) { stats_tick(t, 0); return 0; }   /* no page: sampled for the history and learning only */

    if (temps_ok && g_fld[F_COOL].have && g_fld[F_COOL].raw > 0 && g_fld[F_COOL].raw < 256) snprintf(sct, sizeof sct, "%d", g_fld[F_COOL].raw - 40);
    if (temps_ok && g_fld[F_INTAKE].have && g_fld[F_INTAKE].raw > 0 && g_fld[F_INTAKE].raw < 256) snprintf(sit, sizeof sit, "%d", g_fld[F_INTAKE].raw - 40);
    if (temps_ok && g_fld[F_OUTSIDE].have && g_fld[F_OUTSIDE].raw > 0 && g_fld[F_OUTSIDE].raw < 256) snprintf(sot, sizeof sot, "%d", g_fld[F_OUTSIDE].raw - 40);

#define NUM(have, fmt, v, s) do { if (have) snprintf(s, sizeof s, fmt, v); else strcpy(s, "null"); } while (0)
    {
        char sv[24], sr[24], sg[16], say[24], sax[24], sth[24], sbr[24];
        NUM(have_kmh, "%.2f", kmh, sv);
        NUM(have_rpm, "%.0f", rpm, sr);
        NUM(gear >= -1, "%d", gear, sg);
        NUM(have_ay, "%.3f", ay, say);
        NUM(have_ax, "%.3f", ax_out, sax);
        NUM(have_thr, "%.1f", thr, sth);
        NUM(have_brk, "%.1f", brk, sbr);
        char svo[24];
        NUM(g_volt_at && t - g_volt_at < VOLT_STALE_MS, "%.2f", g_volt, svo);   /* from VBS over D-Bus */
        char sds[DS_MAX * 48 + 16] = "";
        if (g_ds_unsent > 0) {   /* downshifts finished since the last frame: announced once, then in the history */
            size_t m;
            memcpy(sds, ",\"ds\":[", 7);
            m = 7 + ds_list(sds + 7, sizeof sds - 9, g_ds_unsent);
            sds[m] = ']'; sds[m + 1] = 0;
            g_ds_unsent = 0;
        }
        n = snprintf(buf, cap,
                     "{\"t\":%llu,\"smdb\":%d,\"live\":%d,\"v\":%s,\"rpm\":%s,\"gear\":%s,\"ay\":%s,\"ax\":%s,"
                     "\"thr\":%s,\"brk\":%s,\"ct\":%s,\"it\":%s,\"ot\":%s,\"volt\":%s,\"shift\":%d,\"shon\":%d,\"beep\":%d,\"scale\":%d,\"win\":%d,\"cut\":%d%s}",
                     (unsigned long long)t, g_cur.map != NULL, live, sv, sr, sg, say, sax, sth, sbr, sct, sit, sot, svo,
                     g_shift_rpm, g_shift_on, g_beep_on, g_scale, g_win, live && g_cut, sds);
    }
#undef NUM
    stats_tick(t, buf != NULL);
    return (n > 0 && (size_t)n < cap) ? n : 0;
}

/* --ds-replay FILE (tests): the downshift rules over recorded samples, no SMDB, no clients. Lines:
 *   s T RPM KMH THR BRK   a sampling tick at T ms ("-" = no value; the estimate is made from rpm and speed)
 *   g T GEAR              the car's gear signal at T ms
 * The log and the .ds record are written as on the car; stdout gets the shown list as in the frames. */
static int ds_replay(const char *path)
{
    FILE *f = fopen(path, "r");
    char ln[256], b[DS_MAX * 48 + 8];
    unsigned long long rep = 0;   /* the report period, on the replay's clock (the line quota) */
    if (!f) { fprintf(stderr, "cannot open %s\n", path); return 2; }
    while (fgets(ln, sizeof ln, f)) {
        char k[4], v[5][32];
        unsigned long long t;
        int n = sscanf(ln, "%3s %llu %31s %31s %31s %31s %31s", k, &t, v[0], v[1], v[2], v[3], v[4]);
        if (n >= 2 && (!rep || t - rep > g_report_ms)) { if (rep) ds_report(); rep = t; }
        if (n >= 3 && k[0] == 'g') { g_ecu_gear = atoi(v[0]); ds_gear(g_ecu_gear, t); }
        else if (n >= 6 && k[0] == 's') {
            int hr = strcmp(v[0], "-") != 0, hv = strcmp(v[1], "-") != 0, ht = strcmp(v[2], "-") != 0, hb = strcmp(v[3], "-") != 0;
            double r = hr ? atof(v[0]) : 0, kmh = hv ? atof(v[1]) : 0;
            ds_step(t, hr, r, hv, kmh, ht, ht ? atof(v[2]) : 0, hb, hb ? atof(v[3]) : 0, g_ecu_gear, hr && hv ? gear_from(kmh, r, 0) : 0);
        }
    }
    fclose(f);
    if (g_ds_pending) ds_finish();
    ds_report();   /* the last period's summary */
    ds_rec_flush(0, 1);
    ds_list(b, sizeof b, -2);
    printf("shown [%s]\n", b);
    return 0;
}

/* ---------- WebSocket server (RFC 6455, text frames, one direction of data) ---------- */

#define HANDSHAKE_MS 10000        /* a page (3000 until v1.6.4: a loaded browser missed it on a first open, boot 70) */
#define NOTE_MS 3000              /* a note: closed this long after the accept whatever it did */

#define NOTE_MAX 10            /* "hook" lines of at most 400 bytes per NOTE_WINDOW_MS: at most 120 KB/h,
                                * so meters.txt keeps its 10 h in the worst case (PHASE2_KO.md) */
#define NOTE_WINDOW_MS 120000

typedef struct {
    int fd;
    int open;                  /* handshake done */
    int note;                  /* GET /hook: the Applications entry's diagnostics (cmumetersHook.js), not a
                                * page: no history, no frames, no bus; one text frame = one "hook" log
                                * line, then closed; closed anyway NOTE_MS after the accept */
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
        if (!c->note) logf_("client closed (%s)", why);
    }
    c->fd = -1; c->open = 0; c->note = 0; c->rxn = 0; c->txn = 0;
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
    /* settings from the page: {"set":1,"shift":7200,"shon":1,"beep":0,"scale":2,"win":20} (any subset) */
    if (n >= 8 && !memcmp(s, "{\"set\":1", 8)) {
        if (json_int(s, n, "\"shift\":", &v)) g_shift_rpm = shift_clamp(v);
        if (json_int(s, n, "\"shon\":", &v)) g_shift_on = v != 0;
        if (json_int(s, n, "\"beep\":", &v)) g_beep_on = v != 0;
        if (json_int(s, n, "\"scale\":", &v) && v >= 0 && v <= 2) g_scale = (int)v;
        if (json_int(s, n, "\"win\":", &v) && win_ok(v)) g_win = (int)v;
        save_state_when_allowed();
        logf_("shift %d on %d beep %d scale %d win %d", g_shift_rpm, g_shift_on, g_beep_on, g_scale, g_win);
        return;
    }
    /* the page's first painted frame: {"first_frame":ms,"ws_ms":ms} (from the screen's start), logged at once */
    if (n >= 15 && !memcmp(s, "{\"first_frame\":", 15)) {
        long w = -1;
        if (json_int(s, n, "\"first_frame\":", &v)) {
            if (!json_int(s, n, "\"ws_ms\":", &w)) w = -1;
            logf_("first_frame ms=%ld ws_ms=%ld", v, w);
        }
        return;
    }
    /* the page reports its drawing rate every 10 s ({"fps":x,"page":"DRIVE",...}; fields it does not
     * know are kept as they are). The latest report is kept; it reaches the (flash) log at most every
     * 5 minutes, and the first one at once. A report whose drawing path ("gfx") is a fallback
     * ("direct/<why>") not logged before is logged at once too */
    size_t i, m = n < sizeof g_page_report - 1 ? n : sizeof g_page_report - 1;
    uint64_t t = now_ms();
    static char gfx_logged[48];
    char gfx[48] = "";
    const char *g;
    for (i = 0; i < m; i++) g_page_report[i] = (s[i] >= 32 && s[i] < 127) ? s[i] : '?';
    g_page_report[m] = 0;
    if ((g = strstr(g_page_report, "\"gfx\":\"")) != NULL) {
        g += 7;
        for (i = 0; i < sizeof gfx - 1 && g[i] && g[i] != '"'; i++) gfx[i] = g[i];
        gfx[i] = 0;
    }
    if (g_last_page_log == 0 || t - g_last_page_log >= 300000 || (!strncmp(gfx, "direct", 6) && strcmp(gfx, gfx_logged))) {
        g_last_page_log = t;
        if (!strncmp(gfx, "direct", 6)) snprintf(gfx_logged, sizeof gfx_logged, "%s", gfx);
        logf_("page %s", g_page_report);
    }
}

/* a diagnostic line of the Applications entry: printable ASCII without quotes, capped per 2 min */
static void handle_note(const char *s, size_t n)
{
    static uint64_t win;
    static int count;
    char line[400];
    size_t i, m = n < sizeof line - 1 ? n : sizeof line - 1;
    uint64_t t = now_ms();
    if (win == 0 || t - win >= NOTE_WINDOW_MS) { win = t ? t : 1; count = 0; }
    if (count >= NOTE_MAX) return;
    count++;
    for (i = 0; i < m; i++) line[i] = (s[i] >= 32 && s[i] < 127 && s[i] != '"') ? s[i] : '?';
    line[m] = 0;
    logf_("hook %s", line);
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
    c->note = !strncmp(req + 4, "/hook ", 6);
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
    if (c->note) return 1;
    logf_("client open");
    {
        static char hist[6 * TR_N + 256 + DS_MAX * 48];
        int hn = tr_message(hist, sizeof hist);
        if (hn > 0) cl_send_frame(c, 1, hist, (size_t)hn);
        if (g_fuel_sec) {
            char fm[640];
            int fn = fuel_message(fm, sizeof fm, now_ms());
            if (fn > 0) cl_send_frame(c, 1, fm, (size_t)fn);
        }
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
        if (op == 1 && c->note) {
            handle_note((const char *)p + need + 4, len);
            cl_send_frame(c, 8, "", 0);
            cl_close(c, "note");
            return;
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

/* The port is inside Linux's ephemeral range (32768-60999): a stock process's own connection can
 * hold it at boot. Log every socket on it (state 0A = listening, 01 = connected), as /proc shows. */
static void port_holders(int port)
{
    static const char *const files[] = {"/proc/net/tcp", "/proc/net/tcp6"};
    char line[512], local[64], remote[64], st[8], uid[16], ino[24];
    unsigned k;
    int found = 0;
    for (k = 0; k < 2; k++) {
        FILE *f = fopen(files[k], "r");
        if (!f) continue;
        if (!fgets(line, sizeof line, f)) { fclose(f); continue; }   /* header */
        while (fgets(line, sizeof line, f)) {
            char *c;
            unsigned lp, rp;
            /* sl local rem st tx:rx tr:when retrnsmt uid timeout inode */
            if (sscanf(line, " %*s %63s %63s %7s %*s %*s %*s %15s %*s %23s", local, remote, st, uid, ino) != 5) continue;
            c = strrchr(local, ':');
            if (!c || sscanf(c + 1, "%x", &lp) != 1 || (int)lp != port) continue;
            *c = 0;
            /* /proc/net/tcp{,6} prints each 32-bit address word in host order on this ARM. */
            int loopback = !strcmp(local, "00000000000000000000000001000000") ||
                ((strlen(local) == 8 || (strlen(local) == 32 &&
                  !strncmp(local, "0000000000000000FFFF0000", 24))) && !strcmp(c - 2, "7F"));
            c = strrchr(remote, ':');
            if (!c || sscanf(c + 1, "%4x", &rp) != 1) continue;
            logf_("port %d held: %s state=%s uid=%s inode=%s loopback=%s rport=%04X",
                  port, k ? "tcp6" : "tcp", st, uid, ino, loopback ? "yes" : "no", rp);
            found++;
        }
        fclose(f);
    }
    if (!found) logf_("port %d held: no socket on it in /proc/net/tcp*", port);
}

/* bind and listen on 127.0.0.1:port; -1 (errno kept) when it fails */
static int open_listener(int port)
{
    struct sockaddr_in a;
    int one = 1, e, ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ls < 0) return -1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((uint16_t)port); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) == 0 && listen(ls, 4) == 0) return ls;
    e = errno; close(ls); errno = e;
    return -1;
}

int main(int argc, char **argv)
{
    int port = 52764, period = 50, ls, i, one = 1, was_open = 0, tries = 0;
    long idle_after = 60000;   /* < 0: page only; else no state-file writes before start + this (boot first) */
    long report_ms = 120000, minute_ms = 60000;
    const char *replay = NULL;   /* --ds-replay (tests) */
    long long log_seg = 0, log_budget = 0, log_floor = -1;   /* tests: --log-segment, --log-budget, --log-floor-mb */
    int smdb_ready = 0;        /* the SMDB was mapped and valid once: sampled without a page from then on */
    uint64_t next_tick = 0, started, fail_at = 0, next_ready_poll = 0, fuel_sent = 0;
    for (i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--shm")) g_cur.path = argv[i + 1];
        else if (!strcmp(argv[i], "--shm-history")) g_hist.path = argv[i + 1];
        else if (!strcmp(argv[i], "--shm-vdm")) g_vdm.path = argv[i + 1];
        else if (!strcmp(argv[i], "--minute-ms")) minute_ms = atol(argv[i + 1]);
        else if (!strcmp(argv[i], "--port")) port = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--log")) g_log_path = argv[i + 1];
        else if (!strcmp(argv[i], "--state")) g_state_path = argv[i + 1];
        else if (!strcmp(argv[i], "--pid")) g_pid_path = argv[i + 1];
        else if (!strcmp(argv[i], "--dbus")) g_dbus_path = argv[i + 1];
        else if (!strcmp(argv[i], "--period-ms")) period = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--idle-after-ms")) idle_after = atol(argv[i + 1]);   /* < 0: only with a page */
        else if (!strcmp(argv[i], "--report-ms")) report_ms = atol(argv[i + 1]);
        else if (!strcmp(argv[i], "--ds-replay")) replay = argv[i + 1];
        else if (!strcmp(argv[i], "--log-segment")) log_seg = atoll(argv[i + 1]);   /* tests: every log */
        else if (!strcmp(argv[i], "--log-budget")) log_budget = atoll(argv[i + 1]);
        else if (!strcmp(argv[i], "--log-floor-mb")) log_floor = atoll(argv[i + 1]);
        else if (!strcmp(argv[i], "--log-mark-ms")) g_mark_ms = (uint64_t)atoll(argv[i + 1]);
        else if (!strcmp(argv[i], "--proc")) g_proc = argv[i + 1];   /* tests: where the browser is looked for */
        else { fprintf(stderr, "unknown argument %s\n", argv[i]); return 2; }
    }
    /* normal priority: car/boot.sh starts us inside the nice 19 of stage_1.sh (root on the car may lower it;
     * elsewhere this does nothing). The core comes from boot.sh (core 1, beside the browser, our only client) */
    if (!replay && setpriority(PRIO_PROCESS, 0, 0) != 0) errno = 0;
    log_init(g_log_path);   /* meters.txt, .slip and .ds (exported together by car/menu) */
    for (i = 0; i < LG_N; i++) {
        if (log_seg > 0) g_lg[i].seg = log_seg;
        if (log_budget > 0) g_lg[i].budget = log_budget;
    }
    if (log_floor >= 0) { g_floor = log_floor << 20; g_resume = g_floor + ((long long)(LOG_RESUME_MB - LOG_FLOOR_MB) << 20); }
    /* the speed slope needs several samples inside its 500 ms window */
    if (strlen(g_dbus_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) { fprintf(stderr, "--dbus path too long\n"); return 2; }
    if (period < 20 || period > 200 || port < 1024 || port > 65535 || report_ms < 100 || minute_ms < 500) {
        fprintf(stderr, "bad arguments\n"); return 2;
    }
    g_period_ms = period;
    g_report_ms = (uint64_t)report_ms; g_minute_ms = (uint64_t)minute_ms;
    g_cand.path = g_cur.path;   /* the same database (--shm) */
    if (replay) { load_state(); return ds_replay(replay); }   /* the calibration the car would use */
    if (pipe2(g_wake, O_NONBLOCK | O_CLOEXEC) != 0) { fprintf(stderr, "pipe failed\n"); return 1; }
    mkdir_parent(g_log_path);
    mkdir_parent(g_state_path);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGBUS, on_bus);
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGCHLD, SIG_DFL);   /* the gzip child is reaped with waitpid (an inherited SIG_IGN would reap it) */
    for (i = 0; i < MAX_CLIENTS; i++) g_cl[i].fd = -1;
    tr_init();
    fuel_init();
    load_state();

    {   /* one daemon only: the pid file is locked for our lifetime (the fd stays open). A second start
         * leaves the running one and its pid file alone. Written before the port is bound, so a
         * daemon waiting for a busy port can be stopped too ("meters off", car/lib.sh meters_stop). */
        char pid[24];
        int pfd = -1, n, k;
        for (k = 0; k < 5; k++) {   /* a stopping daemon unlinks the file: lock the file the path names */
            struct stat sf, sp;
            pfd = open(g_pid_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
            if (pfd < 0) break;
            if (flock(pfd, LOCK_EX | LOCK_NB) != 0) {
                n = (int)read(pfd, pid, sizeof pid - 1);
                pid[n > 0 ? n : 0] = 0; pid[strcspn(pid, "\n")] = 0;
                logf_("already running (pid %s): not started", pid);
                return 0;
            }
            if (fstat(pfd, &sf) == 0 && stat(g_pid_path, &sp) == 0 && sf.st_dev == sp.st_dev && sf.st_ino == sp.st_ino) break;
            close(pfd); pfd = -1;   /* unlinked under us: open the new one */
        }
        if (pfd >= 0) {
            n = snprintf(pid, sizeof pid, "%d\n", (int)getpid());
            if (ftruncate(pfd, 0) != 0 || write(pfd, pid, (size_t)n) != n) logf_("pid file not written errno=%d", errno);
        }
    }
    log_start();   /* one daemon only from here: the old .1 files and stray gzip temp files */
    /* a busy port is waited for (every 5 s), not given up: the page keeps trying to connect */
    while ((ls = open_listener(port)) < 0) {
        uint64_t t = now_ms();
        struct pollfd w = { g_wake[0], POLLIN, 0 };
        if (errno != EADDRINUSE) { logf_("bind/listen 127.0.0.1:%d failed errno=%d", port, errno); return 1; }
        if (tries == 0 || t - fail_at >= 60000) {   /* the first failure, then once a minute */
            logf_("bind/listen 127.0.0.1:%d busy (errno=%d, try %d); retrying every 5 s", port, EADDRINUSE, tries + 1);
            port_holders(port);
            fail_at = t;
        }
        tries++;
        poll(&w, 1, 5000);
        if (g_stop) return 0;
    }
    g_period_ms = period;
    started = now_ms();
    g_flash_after = started + (uint64_t)(idle_after > 0 ? idle_after : 0);
    {   /* the start line marks the boot in all three logs (their times are ms since boot), with where it runs:
         * niceness, the core it last ran on (field 39 of its stat) and the cores it may use */
        char sline[800], cpus[64] = "", st[1024], *b;
        int cpu = -1, k, fd, n;
        cpu_set_t cs;
        if (sched_getaffinity(0, sizeof cs, &cs) == 0)
            for (k = 0; k < 32; k++) if (CPU_ISSET(k, &cs)) snprintf(cpus + strlen(cpus), sizeof cpus - strlen(cpus), "%s%d", cpus[0] ? "," : "", k);
        if ((fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC)) >= 0) {
            n = (int)read(fd, st, sizeof st - 1); close(fd);
            if (n > 0) {
                st[n] = 0; b = strrchr(st, ')');
                for (k = 2; b && k < 39; k++) { b = strchr(b + 1, ' '); }   /* field k + 1 follows the k-th space after ")" */
                if (b) cpu = atoi(b + 1);
            }
        }
        errno = 0; k = getpriority(PRIO_PROCESS, 0);
        snprintf(sline, sizeof sline, "start port=%d period=%dms idle_after=%ldms report=%ldms shm=%s nice=%d cpu=%d cpus=%s%s", port, period,
                 idle_after, report_ms, g_cur.path, k, cpu, cpus[0] ? cpus : "-", tries ? " (after a busy port)" : "");
        logf_("%s", sline); slipf_("%s", sline); dsf_("%s", sline);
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
            if (g_cl[i].open && !g_cl[i].note) any_open = 1;
        }
        t = now_ms();
        for (i = 0; i < MAX_CLIENTS; i++) {   /* handshake deadlines also bound the wait */
            uint64_t lim = g_cl[i].note ? NOTE_MS : HANDSHAKE_MS;
            if (g_cl[i].fd < 0 || (g_cl[i].open && !g_cl[i].note)) continue;
            if (t >= g_cl[i].since + lim) timeout = 0;
            else if (timeout < 0 || (int)(g_cl[i].since + lim - t) < timeout) timeout = (int)(g_cl[i].since + lim - t);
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
            save_state_when_allowed();
            if (g_page_report[0]) logf_("page last %s", g_page_report);
            acc_report("lon", &g_acc_lon); acc_report("lat", &g_acc_lat);
            slip_report(1);
        }
        was_open = any_open;
        /* without a page: sampled from the moment the SMDB is mapped and valid (looked for every 2 s),
         * so FUEL counts from the start of the drive; the TRACE history and the learning then cover the
         * whole drive (shared memory reads only, no bus; flash writes wait for g_flash_after) */
        if (!smdb_ready && idle_after >= 0) {
            if (!g_cur.map && !any_open && t >= next_ready_poll) {
                next_ready_poll = t + 2000;
                smdb_map(&g_cur);
            }
            if (g_cur.map) {
                smdb_ready = 1;
                logf_("smdb ready %llu ms after start: sampling without a page", (unsigned long long)(t - started));
            }
        }
        sampling = any_open || smdb_ready;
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
                fuel_window_clear();   /* and INSTANT has no value until it is sampled again */
            }
            next_tick = 0;
            if (idle_after >= 0) {   /* wake up for the next look at the SMDB */
                int w = (int)(next_ready_poll > t ? next_ready_poll - t : 0);
                if (timeout < 0 || w < timeout) timeout = w;
            }
        }
        if ((g_gz_pid > 0 || g_maint_now) && (timeout < 0 || timeout > 500)) timeout = 500;   /* reap / start gzip */
        if (g_state_pending) {   /* a change from the boot: written when the delay is over */
            int w = (int)(g_flash_after > t ? g_flash_after - t : 0);
            if (timeout < 0 || w < timeout) timeout = w;
        }
        if (poll(pf, (nfds_t)np, timeout) < 0 && errno != EINTR) { logf_("poll errno=%d", errno); break; }
        if (g_state_pending && now_ms() >= g_flash_after) save_state_when_allowed();
        if (g_stop) break;
        log_maint(now_ms());
        if (g_db_fd >= 0 && (pf[2].revents & (POLLIN | POLLERR | POLLHUP))) db_read();

        if (pf[0].revents & POLLIN) {
            int fd = accept4(ls, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd >= 0) {
                int slot = -1;
                for (i = 0; i < MAX_CLIENTS; i++) if (g_cl[i].fd < 0) { slot = i; break; }
                if (slot < 0) {   /* full: drop the oldest unfinished handshake or note, else the oldest page
                                   * (one dashboard at a time is expected; a left-over socket must not
                                   * lock the newest one out) */
                    for (i = 0; i < MAX_CLIENTS; i++)
                        if ((!g_cl[i].open || g_cl[i].note) && (slot < 0 || g_cl[i].since < g_cl[slot].since)) slot = i;
                    if (slot < 0)
                        for (i = 0; i < MAX_CLIENTS; i++)
                            if (slot < 0 || g_cl[i].since < g_cl[slot].since) slot = i;
                    if (slot >= 0) cl_close(&g_cl[slot], "replaced by a newer connection");
                }
                if (slot < 0) close(fd);
                else {
                    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
                    g_cl[slot].fd = fd; g_cl[slot].open = 0; g_cl[slot].note = 0; g_cl[slot].rxn = 0; g_cl[slot].txn = 0;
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
            if (g_cl[i].fd >= 0 && (!g_cl[i].open || g_cl[i].note) && t >= g_cl[i].since + (g_cl[i].note ? NOTE_MS : HANDSHAKE_MS))
                cl_close(&g_cl[i], g_cl[i].note ? "note timeout" : "handshake timeout");
        if (sampling && next_tick && t >= next_tick) {
            char frame[512 + DS_MAX * 48];
            int n = build_frame(any_open ? frame : NULL, sizeof frame, t);
            for (i = 0; i < MAX_CLIENTS; i++)
                if (g_cl[i].fd >= 0 && g_cl[i].open && !g_cl[i].note && n > 0) cl_send_frame(&g_cl[i], 1, frame, (size_t)n);
            if (any_open && g_fuel_sec != fuel_sent) {   /* the FUEL values, once a second */
                char fm[640];
                int fn = fuel_message(fm, sizeof fm, t);
                fuel_sent = g_fuel_sec;
                for (i = 0; i < MAX_CLIENTS; i++)
                    if (g_cl[i].fd >= 0 && g_cl[i].open && !g_cl[i].note && fn > 0) cl_send_frame(&g_cl[i], 1, fm, (size_t)fn);
            }
            next_tick += (uint64_t)period;
            if (next_tick < t) next_tick = t + (uint64_t)period;
        }
    }
    for (i = 0; i < MAX_CLIENTS; i++) if (g_cl[i].fd >= 0) cl_close(&g_cl[i], "stop");
    save_state_when_allowed();
    slip_report(1);   /* an event still being collected is written, not lost */
    if (g_ds_pending) ds_finish();   /* and a downshift and its record, with the samples there are */
    ds_rec_flush(0, 1);
    gz_stop();   /* before the pid file goes: a new daemon's start-up cleanup never meets a live gzip */
    unlink(g_pid_path);
    logf_("stop");
    smdb_unmap(&g_cur); smdb_unmap(&g_hist); smdb_unmap(&g_vdm);
    return 0;
}
