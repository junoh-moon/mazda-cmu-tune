/* The daemon's reader of the diagnostic wl12xx.ko (daemon/fwread.c) against a fake nl80211 peer and a
   fake debugfs tree, the kernel fixture's way (kernel_fixture.c): socket/bind/sendto/recvfrom/klogctl of
   the daemon's code land here. The peer answers like the stock 3.0.35 nl80211 + the copy's testmode
   (family "nl80211" with its "mlme" group; command 45 answered by nested TESTDATA child 3 of 576 bytes:
   command 10, status 1, address, width, value), or misbehaves as a case asks: a netlink error, another
   sequence, another family, a short message, a wrong echo, a duplicated attribute, no answer, a slow
   answer. The worker is the real one (forked by fwr_session_start); the clock is the test's.
   Build: cc -std=c99 -I../../daemon -I../../wpp fwread_test.c ../../daemon/fwread.c */
#define _GNU_SOURCE
#include "../../daemon/fwread.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <linux/netlink.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>

static int passed, failed;
#define CHECK(name, cond) do { if (cond) { passed++; printf("ok   %s\n", name); } \
    else { failed++; printf("FAIL %s (line %d)\n", name, __LINE__); } } while (0)

/* ---- the daemon's services fwread.c uses (storage.c, daemon.c, wpp) */
static char rows[64][400];
static int nrows;
int note(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (nrows < 64)
        vsnprintf(rows[nrows++], sizeof rows[0], fmt, ap);
    va_end(ap);
    return 1;
}
const char *setting(const char *name, const char *fallback)
{
    const char *v = getenv(name);
    return v && *v ? v : fallback;
}
int read_text(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, cap);
    close(fd);
    if (n < 0 || (size_t)n >= cap)
        return -1;
    buf[n] = 0;
    return (int)n;
}
static long long now_ms;
/* The worker is forked. Only the fixture clock and observations of its real socket traffic are shared. */
static volatile struct {
    long long now, last_gate, gate_reads, gate_messages, id_attempts[2];
    uint32_t reply_seq;
    int release_error, ptx_reads;
    long long hold_until;
    /* "maxtx*" modes: the AP failure block at 0x20009104 (+0 role, +2 limit, +10 registered peers) and the
       configure commands the stock driver received (wl1271_tm_cmd 0x1bcac -> wl1271_cmd_configure 0x9240) */
    unsigned role, limit, peers, configures, recoveries;
    uint8_t body[12];
} *worker;
static long long gate_at;
static pid_t fixture_pid;
int64_t wpp_now_ms(void)
{
    return getpid() == fixture_pid || !worker ? now_ms : worker->now;
}
static const char *row_with(const char *prefix)
{
    for (int i = nrows - 1; i >= 0; i--)
        if (!strncmp(rows[i], prefix, strlen(prefix)))
            return rows[i];
    return NULL;
}

/* ---- the fake nl80211 peer: one socketpair stands for the worker's netlink socket */
enum { FAMILY = 0x1c, MLME = 3 };
static int nl_fd = -1, nl_peer = -1;
static const char *mode = "ok"; /* set before fwr_session_start: the forked worker keeps it */
static unsigned value = 0x1800;
static pid_t worker_pid;
static long long read_cost_us;
static int wait_budget_ms, fail_socketpair, recv_timeout;
static int file_reply_watchdog;
static uint32_t sent_seq;

/* Only the forked reader's measured netlink cost is synthetic. The parent's
 * watchdog still runs against the real monotonic clock. */
int clock_gettime(clockid_t clock, struct timespec *ts)
{
    static int (*real)(clockid_t, struct timespec *);
    if (clock == CLOCK_MONOTONIC && fixture_pid && getpid() != fixture_pid) {
        ts->tv_sec = read_cost_us / 1000000;
        ts->tv_nsec = read_cost_us % 1000000 * 1000;
        return 0;
    }
    if (!real)
        real = dlsym(RTLD_NEXT, "clock_gettime");
    return real(clock, ts);
}

int poll(struct pollfd *fds, nfds_t count, int ms)
{
    static int (*real)(struct pollfd *, nfds_t, int);
    if (!real)
        real = dlsym(RTLD_NEXT, "poll");
    if (getpid() != fixture_pid && worker && count == 1 && ms > 0)
        ms = 1; /* poll the fixture's virtual clock without real half-second waits */
    if (count == 1 && ms > 0 && ms <= FWR_WAIT_MS)
        wait_budget_ms += ms;
    /* File-content checks use a hang watchdog for the worker's reply. The
       blocked-driver case below still measures the production wait. */
    if (file_reply_watchdog && getpid() == fixture_pid && count == 1 && ms > 0 && ms <= FWR_WAIT_MS)
        ms = 120000;
    return real(fds, count, ms);
}
static const unsigned *field_values; /* "rows": a car-like value per field instead of one value */
static void p16(uint8_t *p, unsigned v) { p[0] = v & 255; p[1] = v >> 8; }
static void p32(uint8_t *p, uint32_t v) { p16(p, v & 0xffff); p16(p + 2, v >> 16); }
static unsigned g16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t g32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* Observe the worker socket after the real send. Two autonomous reads must write just two replies. */
ssize_t send(int fd, const void *buf, size_t n, int flags)
{
    static ssize_t (*real)(int, const void *, size_t, int);
    if (!real)
        real = dlsym(RTLD_NEXT, "send");
    ssize_t sent = real(fd, buf, n, flags);
    const unsigned char *msg = buf;
    if (sent >= 8) {
        uint32_t seq = g32(msg + 4);
        if (getpid() == fixture_pid) {
            if (seq)
                sent_seq = seq;
        } else if (seq) {
            worker->reply_seq = seq;
        } else {
            ++worker->gate_messages;
            if (g32(msg) == FWR_GATE)
                worker->last_gate = gate_at;
        }
    }
    return sent;
}

int socketpair(int family, int type, int protocol, int pair[2])
{
    int (*real)(int, int, int, int[2]) = dlsym(RTLD_NEXT, "socketpair");
    if (fail_socketpair) {
        fail_socketpair = 0;
        errno = EMFILE;
        return -1;
    }
    return real(family, type, protocol, pair);
}

int socket(int family, int type, int protocol)
{
    static int (*real)(int, int, int);
    if (!real)
        real = dlsym(RTLD_NEXT, "socket");
    if (family == AF_NETLINK && protocol == 16) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_DGRAM | (type & SOCK_CLOEXEC), 0, sv))
            return -1;
        nl_fd = sv[0];
        nl_peer = sv[1];
        return sv[0];
    }
    return real(family, type, protocol);
}
int bind(int fd, const struct sockaddr *a, socklen_t n)
{
    static int (*real)(int, const struct sockaddr *, socklen_t);
    if (!real)
        real = dlsym(RTLD_NEXT, "bind");
    return fd == nl_fd ? 0 : real(fd, a, n);
}
/* an answer for the request in q (the kernel's: synchronous, before sendto returns) */
static size_t answer(const uint8_t *q, size_t n, uint8_t *out)
{
    if (n < 20)
        return 0;
    uint32_t seq = g32(q + 8);
    if (g16(q + 4) == 0x10) { /* CTRL_CMD_GETFAMILY */
        /* Wire request from chsw_test.c at cceadd1d: controller v1, sequence 1, family name. */
        static const uint8_t getfamily[] = {32, 0, 0, 0, 0x10, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0,
                                            3, 1, 0, 0, 12, 0, 2, 0, 'n', 'l', '8', '0', '2', '1', '1', 0};
        if (n != sizeof getfamily || memcmp(q, getfamily, sizeof getfamily)) {
            recv_timeout = 1;
            return 0;
        }
        memset(out, 0, 64);
        p16(out + 4, 0x10), p32(out + 8, seq), out[16] = 1 /* NEWFAMILY */, out[17] = 2;
        p16(out + 20, 6), p16(out + 22, 1), p16(out + 24, FAMILY);              /* CTRL_ATTR_FAMILY_ID */
        p16(out + 28, 28), p16(out + 30, 7 | 0x8000);                           /* CTRL_ATTR_MCAST_GROUPS */
        p16(out + 32, 24), p16(out + 34, 1);                                    /* group 1 */
        p16(out + 36, 9), p16(out + 38, 1), memcpy(out + 40, "mlme", 5);        /* its name */
        p16(out + 48, 8), p16(out + 50, 2), p32(out + 52, MLME);                /* its id */
        p32(out, 56);
        return 56;
    }
    if (n == 64 && g16(q + 4) == FAMILY && q[16] == 45 && g32(q + 36) == 3) {
        /* TI testmode command 3 (configure) as the car's stock wl12xx.ko takes it (md5 9fa74b60, wl1271_tm_cmd
           0x1bcac): the IE id is the first byte of WL1271_TM_ATTR_IE_ID (u32 in wl1271_tm_policy .data 0x908),
           WL1271_TM_ATTR_DATA (binary, at most 576 bytes) goes whole to wl1271_cmd_configure 0x9240 under the driver
           mutex. The chip (7.3.10.0.142, 0x2cac0) looks the role up and answers 0xe when there is none, and the
           driver then queues a recovery (wl1271_cmd_send 0x7cc4); an AP role's command 58 copies body bytes 8..11
           to 0x20009104 (0x25cc0). Without NLM_F_ACK a success has no answer. */
        if (g16(q + 6) != 5 || g32(q + 20) != 0x10008 || g32(q + 24) != 0 || g16(q + 28) != 36 ||
            g16(q + 30) != (69 | 0x8000) || g32(q + 32) != 0x10008 || g32(q + 40) != 0x40008 || q[44] != 58 ||
            g32(q + 48) != 0x30010)
            abort(); /* not the request the stock parser takes as the daemon means it */
        if (getpid() != fixture_pid)
            worker->configures++;
        memcpy((void *)worker->body, q + 52, 12);
        int err = 0;
        if (!strcmp(mode, "maxtx-lost") || !strcmp(mode, "maxtx-silent")) {
            /* the chip took it, the acknowledgement never came: the worker's SO_RCVTIMEO; "maxtx-lost" holds the
               worker past the coordinator's 1 s on the test clock (as "late-timeout"), "maxtx-silent" does not */
            worker->limit = g16(q + 52 + 10);
            recv_timeout = 1;
            return 0;
        }
        if (!strcmp(mode, "maxtx-nack"))
            err = -EBUSY;
        else if (q[52 + 8] != worker->role)
            err = -EIO, worker->recoveries++;
        else if (strcmp(mode, "maxtx-ignore"))
            worker->limit = g16(q + 52 + 10);
        if (!err && !strcmp(mode, "maxtx-rolemove")) /* the block's role differs at the read back */
            worker->role = q[52 + 8] + 1;
        memset(out, 0, 36);
        p32(out, 36), p16(out + 4, 2), p32(out + 8, seq), p32(out + 16, (uint32_t)err);
        memcpy(out + 20, q, 16);
        return 36;
    }
    if (n != 48 || g16(q + 4) != FAMILY || q[16] != 45 || g32(q + 24) != 0 /* phy0 */ || g32(q + 36) != 2)
        return 0;
    unsigned sel = g32(q + 44) - 0xf0;
    if (sel > 10 || (sel == 10 && getpid() != fixture_pid && strcmp(mode, "stall")))
        abort();
    unsigned attempt = sel == 7 || sel == 8 ? (unsigned)++worker->id_attempts[sel - 7] : 0;
    int no_id = (attempt == 1 && !strcmp(mode, "transient")) ||
                (sel == 7 && (!strcmp(mode, "missing-first") || !strcmp(mode, "psi-ambiguous"))) || (sel >= 7 && !strcmp(mode, "no-fwid")) ||
                (sel == 8 && (!strcmp(mode, "only-psi") || !strcmp(mode, "late-psi"))) ||
                (sel == 7 && !strcmp(mode, "only-tim"));
    if (sel == FWR_GATE && !strcmp(mode, "overdue")) {
        ++worker->gate_reads;
        usleep(100000);
        worker->now += 650;
        read_cost_us += 650000;
    }
    if (sel == FWR_GATE)
        gate_at = worker->now;
    int delayed_error = !strcmp(mode, "delayed-error");
    if ((sel == FWR_GATE && !strcmp(mode, "timeout-gate")) ||
        (sel == FWR_CLOCK && !strcmp(mode, "late-timeout"))) {
        recv_timeout = 1;
        return 0;
    }
    if (sel == FWR_GATE && (delayed_error || !strcmp(mode, "two-replies"))) {
        /* Two autonomous gate answers queued on one coordinator wake: the first is a soft breach, the
           second is hard. The worker's virtual clock jumps a gate interval between them. */
        ++worker->gate_reads;
        if (worker->gate_reads == 1) {
            read_cost_us += 25000;
            worker->now += 500;
        } else if (worker->gate_reads == 2) {
            while (delayed_error && !worker->release_error)
                usleep(1000);
            read_cost_us += 150000;
        } else
            return 0; /* no further answers while the coordinator is still busy */
    }
    if (!strcmp(mode, "error") || no_id || (delayed_error && sel == FWR_GATE && worker->gate_reads == 2)) {
        memset(out, 0, 36);
        p32(out, 36), p16(out + 4, 2), p32(out + 8, seq), p32(out + 16, (uint32_t)(no_id ? -EOPNOTSUPP : -ENODEV));
        memcpy(out + 20, q, 16);
        return 36;
    }
    if (sel == FWR_ID_PSI && !strcmp(mode, "late-psi"))
        usleep(240000); /* beyond the coordinator's stepped 1 s deadline */
    read_cost_us += !strcmp(mode, "slow") ? 6000 : !strcmp(mode, "slow-soft") ? 15000 :
                    !strcmp(mode, "rows-slow") ? 9000 :
                    !strcmp(mode, "rows") && (worker->now - 100000) / 60000 == 3 ? 6364 :
                    !strcmp(mode, "rows") ? 2000 :
                    (delayed_error || !strcmp(mode, "two-replies")) ? 0 : 100;
    if (!strcmp(mode, "hold-field")) {
        usleep(300000);
        return 0;
    }
    size_t len = 20 + 4 + 4 + 576;
    memset(out, 0, len + 8);
    p32(out, (uint32_t)len), p16(out + 4, !strcmp(mode, "family") ? FAMILY + 1 : FAMILY);
    p32(out + 8, !strcmp(mode, "seq") ? seq + 1 : seq);
    out[16] = 45;
    p16(out + 20, 4 + 4 + 576), p16(out + 22, 69 | 0x8000);
    p16(out + 24, 4 + 576), p16(out + 26, 3);
    uint8_t *d = out + 28;
    /* Installer fixed_row table (dcd8bf8f): 0xf7 and 0xf8. The public
       signatures (git show 98b3038b:PHASE1_KO.md, line 174) identify the simulated image. */
    uint32_t addr = sel == 7 ? 0x0000de5c : sel == 8 ? 0x00019318 : sel == 9 ? 0x20009104 :
                    sel == 10 ? 0x20007b28 : fwr_addr[sel];
    unsigned width = sel == 10 ? 24 : sel == 9 ? 64 : sel >= 7 ? 4 : fwr_width[sel];
    p16(d, 10), p16(d + 2, 1), p32(d + 4, addr + !strcmp(mode, "echo")), p32(d + 8, width);
    uint32_t word = field_values ? field_values[sel] : value;
    if (sel == FWR_GATE && !strcmp(mode, "rows-changes"))
        word = ((worker->now - 100000) / 60000) % 2 ? 0x800 : 0;
    if (sel == 7)
        word = 0x80caf080; /* the published TIM image signature */
    if (sel == 8)
        word = !strcmp(mode, "psi-ambiguous") || !strcmp(mode, "stock") ||
               (!strncmp(mode, "maxtx", 5) && strcmp(mode, "maxtx-tim")) ? 0xd0582801 : 0x800ea909;
    p32(d + 12, word);
    /* Stock AP (0x25cd0, 0xe71e). A single peer in slot 3 with no failure
       timer and its power-save permit clear. */
    if (sel == 9 && !strncmp(mode, "maxtx", 5)) {
        memset(d + 12, 0, 64);
        d[12] = (uint8_t)worker->role;
        p16(d + 14, worker->limit);
        d[22] = (uint8_t)worker->peers;
    } else if (sel == 9 && !strcmp(mode, "stall")) {
        while (worker->now < worker->hold_until)
            usleep(500);
        p16(d + 14, 100);
        d[22] = 1;
    } else if (sel == 10 && !strcmp(mode, "stall")) {
        p32(d + 12, 0);
        p32(d + 32, 8);
        worker->ptx_reads++;
    }
    if (!strcmp(mode, "short"))
        return 40;
    return len;
}
ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t tl)
{
    static ssize_t (*real)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
    if (!real)
        real = dlsym(RTLD_NEXT, "sendto");
    if (fd != nl_fd)
        return real(fd, buf, n, flags, to, tl);
    uint8_t out[1024];
    size_t m = answer(buf, n, out);
    if (m && write(nl_peer, out, m) != (ssize_t)m)
        return -1;
    return (ssize_t)n;
}
ssize_t recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *fl)
{
    static ssize_t (*real)(int, void *, size_t, int, struct sockaddr *, socklen_t *);
    if (!real)
        real = dlsym(RTLD_NEXT, "recvfrom");
    if (fd != nl_fd)
        return real(fd, buf, n, flags, from, fl);
    if (recv_timeout) {
        recv_timeout = 0;
        if (!strcmp(mode, "late-timeout") || !strcmp(mode, "maxtx-lost")) {
            long long release = worker->now + FWR_TIMEOUT_MS + 100;
            while (worker->now < release)
                usleep(1000);
        }
        read_cost_us += 1010000;
        errno = EAGAIN; /* worker SO_RCVTIMEO */
        return -1;
    }
    ssize_t got = real(fd, buf, n, flags, NULL, NULL);
    if (from && fl && *fl >= sizeof(struct sockaddr_nl)) {
        struct sockaddr_nl k = {.nl_family = AF_NETLINK, .nl_pid = !strcmp(mode, "sender") ? 4242 : 0};
        memcpy(from, &k, sizeof k);
        *fl = sizeof k;
    }
    return got;
}
ssize_t recv(int fd, void *buf, size_t n, int flags) { return recvfrom(fd, buf, n, flags, NULL, NULL); }
/* the workers forked, and a worker that does not die at once: SIGKILL reaches a process waiting in the kernel
   for the driver's mutex (mutex_lock: uninterruptible) only when the kernel returns, so waitpid keeps
   answering 0 while held is set */
static int forks, held, fail_fork;
pid_t fork(void)
{
    static pid_t (*real)(void);
    if (!real)
        real = dlsym(RTLD_NEXT, "fork");
    if (fail_fork) {
        fail_fork = 0;
        errno = EAGAIN;
        return -1;
    }
    pid_t p = real();
    if (p > 0) {
        forks++;
        worker_pid = p;
    }
    return p;
}
pid_t waitpid(pid_t pid, int *status, int options)
{
    static pid_t (*real)(pid_t, int *, int);
    if (!real)
        real = dlsym(RTLD_NEXT, "waitpid");
    if (held && pid > 0 && options == WNOHANG)
        return 0;
    return real(pid, status, options);
}
static const char *klog = "";
int klogctl(int type, char *buf, int len)
{
    if (type != 3)
        return -1;
    int n = (int)strlen(klog) < len ? (int)strlen(klog) : len;
    memcpy(buf, klog, (size_t)n);
    return n;
}

/* ---- the fake debugfs and sysfs */
static char root[256];
static void put_file(const char *rel, const void *data, size_t n)
{
    char path[512], dir[600];
    snprintf(path, sizeof path, "%s/%s", root, rel);
    snprintf(dir, sizeof dir, "mkdir -p \"$(dirname '%s')\"", path);
    if (system(dir)) {}
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, data, n) != (ssize_t)n)
        abort();
    close(fd);
}
static void node(uint32_t feat, uint32_t serial, uint32_t n_done)
{
    uint8_t b[132] = {0};
    memcpy(b, "WTR2", 4);
    p32(b + 4, 1), p32(b + 8, 1000), p32(b + 12, feat), p32(b + 16, serial), p32(b + 20, 990);
    p32(b + 28, n_done), p32(b + 56, n_done); /* n; bucket 0 (success) */
    p32(b + 96, 3 * n_done), p32(b + 104, 7), p32(b + 112, 4); /* residence sum, max; oldest age */
    put_file("debug/ieee80211/phy0/wl12xx/txdiag_v2", b, sizeof b);
}

static void run_for(long long ms)
{
    for (long long end = now_ms + ms; now_ms < end; now_ms += 10) {
        int64_t until = now_ms + 1000;
        worker->now = now_ms;
        fwr_begin_pass(0);
        fwr_tick(now_ms, &until);
        usleep(1000); /* 10 ms of the test's clock per real ms: the worker answers within microseconds */
    }
}
static void session(const char *m);
/* Keep both test clocks fixed until the real worker answers outstanding
   requests, including the autonomous gate when it is due. */
static void wait_for_worker(int fast)
{
    for (int i = 0; worker->reply_seq != sent_seq || (fast && worker->last_gate != now_ms); i++) {
        if (i == 2000) {
            fprintf(stderr, "worker did not finish tick %lld: seq=%u/%u gate=%lld fast=%d\n",
                    now_ms, worker->reply_seq, sent_seq, worker->last_gate, fast);
            exit(1);
        }
        usleep(500);
    }
}

static void tick_and_wait(int fast)
{
    int64_t until = now_ms + 1000;
    worker->now = now_ms;
    fwr_begin_pass(0);
    fwr_tick(now_ms, &until);
    wait_for_worker(fast);
}

/* Advance the real worker one minute at its normal 500 ms gate cadence. */
static void worker_minute(int fast)
{
    for (int k = 0; k < 6; k++) {
        for (int tick = 0; tick < 20; tick++) {
            tick_and_wait(fast);
            now_ms += 500;
        }
        fwr_begin_pass(0);
        fwr_diag_sample(now_ms);
    }
    fwr_minute_rows(1);
}

/* "rows": the rows a car-like 30-minute session writes with the diagnostic copy (every gate read answered, the
   gate clear, a 4-byte device clock in microseconds, a beacon failure streak of 2, about 300 completions per
   10 s), one a line, for test_storage's writer budget (test_car_session_fits_the_writer_budget). */
static int rows_mode(const char *m)
{
    static const unsigned car[FWR_FIELDS] = {0, 3000000000u, 2900000000u, 0, 2, 0x18400000, 0x10000000};
    snprintf(root, sizeof root, "/tmp/fwread-rows-%d", getpid());
    char sys[300];
    snprintf(sys, sizeof sys, "%s/sys", root);
    setenv("WAA_IEEE80211_SYS", sys, 1);
    setenv("WAA_RADIO_PICK", "/nonexistent", 1);
    put_file("sys/phy0/index", "0\n", 2);
    field_values = car;
    now_ms = 100000;
    uint8_t b[132] = {0};
    memcpy(b, "WTR2", 4);
    p32(b + 4, 0), p32(b + 8, 1000), p32(b + 12, 0x103), p32(b + 16, 12345), p32(b + 20, 990);
    p32(b + 28, 300), p32(b + 56, 297), p32(b + 92, 3); /* n; status 0 and "other" */
    p32(b + 96, 300 * 4), p32(b + 104, 25), p32(b + 112, 6);
    put_file("debug/ieee80211/phy0/wl12xx/txdiag_v2", b, sizeof b);
    if (!strcmp(m, "rows-breach")) {
        session("slow-soft");
        run_for(1000);
        fwr_session_end();
        for (int i = 0; i < nrows; i++)
            printf("%s\n", rows[i]);
    } else {
        session(m);
        int printed = 0;
        for (int minute = 1; minute <= 31; minute++) {
            if (minute <= 30)
                worker_minute(minute == 1 || strcmp(m, "rows-slow"));
            else {
                run_for(1500);
                fwr_minute_rows(0);
                fwr_session_end();
            }
            for (; printed < nrows; printed++)
                printf("%d %s\n", minute, rows[printed]);
        }
    }
    char rm[300];
    snprintf(rm, sizeof rm, "rm -rf '%s'", root);
    if (system(rm)) {}
    return 0;
}
/* until every worker is reaped (the daemon's minute reaps a killed one): a session after it starts its own at once */
static void settle(void)
{
    for (int i = 0; i < 400; i++) {
        siginfo_t si;
        if (waitid(P_ALL, 0, &si, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD)
            return;
        usleep(5000);
        fwr_minute_rows(1);
    }
}
static int count_rows(const char *prefix)
{
    int n = 0;
    for (int i = 0; i < nrows; i++)
        n += !strncmp(rows[i], prefix, strlen(prefix));
    return n;
}
static void session(const char *m)
{
    static char dbg[300];
    snprintf(dbg, sizeof dbg, "%s/debug", root);
    mode = m;
    worker->now = now_ms;
    nrows = 0;
    fwr_begin_pass(0);
    fwr_session_start(dbg, "phy0");
}

static int fwid_case(const char *m, const char *expected, int reconnect, int mismatch, int due)
{
    pid_t child = fork();
    if (child < 0)
        abort();
    if (!child) {
        fixture_pid = getpid();
        snprintf(root, sizeof root, "/tmp/fwread-fwid-%d", getpid());
        char sys[300], pick[300], radio[300], boot[300], confirm[300], rm[300];
        snprintf(sys, sizeof sys, "%s/sys", root);
        snprintf(pick, sizeof pick, "%s/cmutune-radio", root);
        setenv("WAA_IEEE80211_SYS", sys, 1);
        setenv("WAA_RADIO_PICK", pick, 1);
        snprintf(radio, sizeof radio, "%s/radio", root);
        snprintf(boot, sizeof boot, "%s/boot_id", root);
        snprintf(confirm, sizeof confirm, "%s/radio/confirm", root);
        setenv("WAA_RADIO_DIR", radio, 1);
        setenv("WAA_BOOT_ID", boot, 1);
        put_file("radio/state", "", 0);
        put_file("boot_id", "0123abcd-0000-4000-8000-000000000001\n", 37);
        put_file("sys/phy0/index", "0\n", 2);
        const char *line = !strcmp(m, "only-psi") || !strcmp(m, "late-psi") || !strcmp(m, "psi-ambiguous") || reconnect
            ? "radio_pick driver=diag reason=armed out=1 fw=psi\n"
            : !strcmp(m, "stock") ? "radio_pick driver=diag reason=armed out=2 fw=stock\n"
            : !strcmp(m, "only-tim") ? "radio_pick driver=diag reason=armed out=1 fw=stock\n"
            : "radio_pick driver=diag reason=armed out=1 fw=tim\n";
        put_file("cmutune-radio", line, strlen(line));
        node(strstr(line, "fw=tim") ? 0x203 : 0x103, 5, 10);
        if (mismatch)
            put_file("radio/confirm", "boot=0123abcd-0000-4000-8000-000000000001\n", 42);
        now_ms = 100000;
        worker->id_attempts[0] = worker->id_attempts[1] = 0;
        session(m);
        if (reconnect) {
            /* Disconnect before sending either ID command. The first session
               can publish the report, but cannot consume the verification. */
            fwr_session_end();
            settle();
            char dbg[300];
            snprintf(dbg, sizeof dbg, "%s/debug", root);
            fwr_session_start(dbg, "phy0");
        }
        for (int i = 0; i < 5; i++) {
            run_for(!strcmp(m, "late-psi") ? 3000 : 600);
            now_ms += 10000;
            fwr_begin_pass(0);
            fwr_diag_sample(now_ms);
        }
        int confirm_due = fwr_confirm_due();
        int contradicted = fwr_firmware_mismatch();
        fwr_confirm("sta1", (long long[2]){100, 100});
        fwr_confirm("sta1", (long long[2]){200, 200});
        int eligible = !fwr_firmware_unverified();
        int confirmed = !access(confirm, F_OK);
        int stale_credit = 0;
        if (!strcmp(m, "no-fwid")) {
            node(3, 5, 10); /* diagnostic class no longer admitted */
            fwr_begin_pass(0);
            fwr_diag_sample(now_ms);
            stale_credit = !fwr_firmware_unverified();
        }
        if (mismatch) {
            /* A previous daemon in this same boot may already have confirmed
               a selector-only leg. The selector reads the file on next boot. */
            stale_credit |= !access(confirm, F_OK);
        }
        fwr_session_end();
        fwr_session_start(NULL, NULL);
        const char *row = row_with("radio_pick ");
        int ok = row && strstr(row, expected) && count_rows("radio_pick ") == 1 &&
                 confirm_due == due && confirmed == due && eligible == due && contradicted == mismatch && !stale_credit;
        for (unsigned i = 0; i < 2; i++) {
            long long calls = worker->id_attempts[i];
            if (!strcmp(m, "transient"))
                ok &= calls == 2;
            if (!strcmp(m, "no-fwid") || !strcmp(m, "missing-first"))
                ok &= calls == ((!strcmp(m, "missing-first") && i == 1) ? 1 : 3);
        }
        if (!ok)
            fprintf(stderr, "fwid %s reconnect=%d: %s due=%d contradicted=%d confirmed=%d\n",
                    m, reconnect, row ? row : "(no row)", confirm_due, contradicted, confirmed);
        snprintf(rm, sizeof rm, "rm -rf '%s'", root);
        if (system(rm)) {}
        _exit(ok ? 0 : 1);
    }
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int overdue_gate_case(void)
{
    pid_t child = fork();
    if (child < 0)
        abort();
    if (!child) {
        fixture_pid = getpid();
        snprintf(root, sizeof root, "/tmp/fwread-overdue-%d", getpid());
        char sys[300], path[300], rm[300], got[32];
        snprintf(sys, sizeof sys, "%s/sys", root);
        snprintf(path, sizeof path, "%s/data", root);
        setenv("WAA_IEEE80211_SYS", sys, 1);
        setenv("WAA_RADIO_PICK", "/nonexistent", 1);
        put_file("sys/phy0/index", "0\n", 2);
        put_file("data", "ready\n", 6);
        node(0x103, 5, 10);
        now_ms = 100000;
        worker->gate_reads = 0;
        session("overdue");
        fwr_tick(now_ms, NULL);
        /* Don't advance the parent clock while the slow gate is in flight.
           The worker's clock advances by more than its 500 ms interval. */
        for (int i = 0; i < 300 && !count_rows("fwread breach=slow"); i++) {
            usleep(5000);
            fwr_tick(now_ms, NULL);
        }
        int stopped = count_rows("fwread breach=slow read_us=");
        int n = -1;
        if (stopped)
            for (int i = 0; i < 5 && n < 0; i++) {
                fwr_begin_pass(1);
                n = fwr_read_file(path, got, sizeof got);
                fwr_tick(now_ms, NULL);
                usleep(100000);
            }
        long long reads = worker->gate_reads;
        fwr_session_end();
        settle();
        snprintf(rm, sizeof rm, "rm -rf '%s'", root);
        if (system(rm)) {}
        fprintf(stderr, "overdue sampler: mode-change=%d reads=%lld file=%d\n", stopped, reads, n);
        _exit(stopped && n > 0 && reads <= 2 ? 0 : 1);
    }
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* F1a: the coordinator can collect two autonomous replies on one wake. The first (25 ms) switches to
   SLOW; the second (150 ms) must still reach the hard breaker before any mode filter drops it. */
static int two_replies_case(int delayed_error)
{
    pid_t child = fork();
    if (child < 0)
        abort();
    if (!child) {
        fixture_pid = getpid();
        snprintf(root, sizeof root, "/tmp/fwread-two-%d", getpid());
        char sys[300], rm[300];
        snprintf(sys, sizeof sys, "%s/sys", root);
        setenv("WAA_IEEE80211_SYS", sys, 1);
        setenv("WAA_RADIO_PICK", "/nonexistent", 1);
        put_file("sys/phy0/index", "0\n", 2);
        node(0x103, 5, 10);
        now_ms = 100000;
        worker->gate_reads = 0;
        worker->release_error = worker->gate_messages = worker->last_gate = 0;
        session(delayed_error ? "delayed-error" : "two-replies");
        fwr_tick(now_ms, NULL); /* enable 2 Hz once, then let the worker finish both reads */
        for (int i = 0; i < 2000 && worker->gate_reads < 2; i++)
            usleep(1000);
        if (delayed_error) {
            fwr_tick(now_ms, NULL); /* the 25 ms reply disables the sampler while the second read is in flight */
            worker->release_error = 1;
        }
        for (int i = 0; i < 2000 && worker->last_gate != now_ms + 500; i++)
            usleep(1000);
        fwr_collect(now_ms);
        int off = count_rows("fwread breach=slow read_us=150000 mode=off") == 1;
        fwr_minute_rows(0);
        const char *r = row_with("fwgate ");
        char gate[8];
        fwr_stall_gate(gate, sizeof gate, now_ms, now_ms + 500);
        int ok = worker->gate_messages == 2 && off && r && strstr(r, "cost_max_us=150000") && strstr(r, "mode=off") &&
                 !strcmp(gate, delayed_error ? "3" : "33") && !strstr(r, " err=");
        fprintf(stderr, "%s: messages=%lld gate=%s %s\n", mode, worker->gate_messages, gate, r ? r : "missing row");
        fwr_session_end();
        settle();
        snprintf(rm, sizeof rm, "rm -rf '%s'", root);
        if (system(rm)) {}
        _exit(ok ? 0 : 1);
    }
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* Freeze the parent clock so its explicit-request watchdog cannot claim the worker's timeout. */
static int timeout_reply_case(void)
{
    pid_t child = fork();
    if (child < 0)
        abort();
    if (!child) {
        fixture_pid = getpid();
        snprintf(root, sizeof root, "/tmp/fwread-timeout-%d", getpid());
        char sys[300], rm[300];
        snprintf(sys, sizeof sys, "%s/sys", root);
        setenv("WAA_IEEE80211_SYS", sys, 1);
        setenv("WAA_RADIO_PICK", "/nonexistent", 1);
        put_file("sys/phy0/index", "0\n", 2);
        node(0x103, 5, 10);
        now_ms = 100000;
        worker->gate_reads = 0;
        session("timeout-gate");
        for (int i = 0; i < 100 && !count_rows("fwread breach="); i++) {
            fwr_tick(now_ms, NULL);
            usleep(1000);
        }
        int off = count_rows("fwread breach=timeout mode=off") == 1;
        fwr_minute_rows(0);
        const char *r = row_with("fwgate ");
        int row_off = r && strstr(r, "err=1 to=1") && strstr(r, "cost_max_us=1010000") && strstr(r, "mode=off");
        fprintf(stderr, "completed receive: %s\n", r ? r : "missing row");
        fwr_session_end();
        settle();
        session("ok");
        run_for(1000);
        fwr_minute_rows(1);
        r = row_with("fwgate ");
        int next_off = r && strstr(r, "n=0/0") && strstr(r, "mode=off");
        fwr_session_end();
        settle();
        snprintf(rm, sizeof rm, "rm -rf '%s'", root);
        if (system(rm)) {}
        fprintf(stderr, "completed timeout: notice=%d row=%d reconnect=%d\n", off, !!row_off, !!next_off);
        _exit(off && row_off && next_off ? 0 : 1);
    }
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void blocked(int sig)
{
    (void)sig;
    static const char msg[] = "FAIL the test's loop blocked (120 s alarm)\n";
    if (write(1, msg, sizeof msg - 1)) {}
    _exit(1);
}
static void check_blocked_node(void)
{
    /* a driver that holds its mutex for seconds (a recovery): the node's reader waits for it in the kernel
       (patches/wl12xx_diag.s: the txdiag_v2 reader takes wl->mutex; mutex_lock is uninterruptible, a
       non-blocking open does not bound it). A FIFO nobody writes to stands for it: its open waits. The loop
       waits at most FWR_WAIT_MS, then the read is missing (counted with the unreadable ones), and a read
       while the worker still waits is not sent at all. */
    char fifo[400];
    snprintf(fifo, sizeof fifo, "%s/debug/ieee80211/phy0/wl12xx/txdiag_v2", root);
    if (unlink(fifo) || mkfifo(fifo, 0600))
        abort();
    settle();
    int before = forks;
    alarm(120);
    struct timespec t0, t1, t2;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    session("ok"); /* its first node read */
    clock_gettime(CLOCK_MONOTONIC, &t1);
    fwr_diag_sample(now_ms);
    clock_gettime(CLOCK_MONOTONIC, &t2);
    alarm(0);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    long ms2 = (t2.tv_sec - t1.tv_sec) * 1000 + (t2.tv_nsec - t1.tv_nsec) / 1000000;
    printf("     node reads with the driver's mutex held: %ld ms, then %ld ms\n", ms, ms2);
    printf("TEST blocked node ms=%ld next_ms=%ld requested_ms=%d\n", ms, ms2, FWR_WAIT_MS);
    CHECK("while the driver holds the reader, no second worker starts", forks == before + 1);
    fwr_session_end();
    const char *r = row_with("txq ");
    CHECK("both reads missing, counted as unreadable", r && !strcmp(r, "txq reads=0/2"));
}

/* The AP failure limit across sessions of one boot (one daemon): the real worker, the fake stock driver of the
   "maxtx*" modes. Each step: a session, the image identified as the radio_pick claim says, the node read every
   10 s. Returns 1 when every step wrote what it expects. */
struct maxtx_step {
    const char *mode;
    unsigned feat, role, limit, peers; /* the node's features; the chip block before the session */
    const char *row;                   /* the session's maxtx row (a substring), NULL for no row */
    unsigned configures, body_role;    /* configure commands so far in the boot; the role the last one carried */
    unsigned limit_after;              /* the chip's limit after the session */
    const char *also;                  /* a second maxtx row of the session (a substring), NULL for one row */
};
static int maxtx_case(const char *fw, const struct maxtx_step *steps, unsigned nsteps)
{
    pid_t child = fork();
    if (child < 0)
        abort();
    if (!child) {
        fixture_pid = getpid();
        snprintf(root, sizeof root, "/tmp/fwread-maxtx-%d", getpid());
        char sys[300], pick[300], radio[300], boot[300], rm[300], line[96];
        snprintf(sys, sizeof sys, "%s/sys", root);
        snprintf(pick, sizeof pick, "%s/cmutune-radio", root);
        snprintf(radio, sizeof radio, "%s/radio", root);
        snprintf(boot, sizeof boot, "%s/boot_id", root);
        setenv("WAA_IEEE80211_SYS", sys, 1);
        setenv("WAA_RADIO_PICK", pick, 1);
        setenv("WAA_RADIO_DIR", radio, 1);
        setenv("WAA_BOOT_ID", boot, 1);
        put_file("radio/state", "", 0);
        put_file("boot_id", "0123abcd-0000-4000-8000-000000000001\n", 37);
        put_file("sys/phy0/index", "0\n", 2);
        /* the owner's car, 2026-12-18 (cmu-20261218-UWrt daemon.log): radio_pick driver=diag ... fw=stock
           fwid=80caf080/d0582801 ident=chip */
        snprintf(line, sizeof line, "radio_pick driver=diag reason=armed out=1 fw=%s\n", fw);
        put_file("cmutune-radio", line, strlen(line));
        now_ms = 100000;
        worker->configures = worker->recoveries = 0;
        worker->id_attempts[0] = worker->id_attempts[1] = 0;
        int ok = 1;
        for (unsigned s = 0; s < nsteps; s++) {
            const struct maxtx_step *t = &steps[s];
            node(t->feat, 5, 10);
            worker->role = t->role, worker->limit = t->limit, worker->peers = t->peers;
            session(t->mode);
            for (int i = 0; i < 3; i++) {
                run_for(600);
                now_ms += 10000;
                fwr_begin_pass(0);
                fwr_diag_sample(now_ms);
            }
            run_for(600);
            const char *row = row_with("maxtx ");
            int also = 0;
            for (int i = 0; t->also && i < nrows; i++)
                also |= !strncmp(rows[i], "maxtx ", 6) && strstr(rows[i], t->also) != NULL;
            int good = (t->row ? row && strstr(row, t->row) && count_rows("maxtx ") == 1 + !!t->also : !row) &&
                       (!t->also || also) &&
                       worker->configures == t->configures && worker->limit == t->limit_after &&
                       (!t->configures || worker->body[8] == t->body_role) && !worker->recoveries;
            if (!good)
                fprintf(stderr, "maxtx %s step %u: %s configures=%u limit=%u body_role=%u recoveries=%u\n", fw, s,
                        row ? row : "(no row)", worker->configures, worker->limit, worker->body[8], worker->recoveries);
            ok &= good;
            fwr_session_end();
            settle();
        }
        snprintf(rm, sizeof rm, "rm -rf '%s'", root);
        if (system(rm)) {}
        _exit(ok ? 0 : 1);
    }
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int main(int argc, char **argv)
{
    fixture_pid = getpid();
    worker = mmap(NULL, sizeof *worker, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (worker == MAP_FAILED)
        abort();
    signal(SIGALRM, blocked);
    if (argc > 1 && (!strcmp(argv[1], "rows") || !strcmp(argv[1], "rows-slow") || !strcmp(argv[1], "rows-breach") || !strcmp(argv[1], "rows-changes")))
        return rows_mode(argv[1]);
    if (argc > 1 && !strcmp(argv[1], "--blocked-only")) {
        snprintf(root, sizeof root, "/tmp/fwread-blocked-%d", getpid());
        char sys[300], radio[300], rm[300];
        snprintf(sys, sizeof sys, "%s/sys", root);
        snprintf(radio, sizeof radio, "%s/radio", root);
        setenv("WAA_IEEE80211_SYS", sys, 1);
        setenv("WAA_RADIO_PICK", "/nonexistent", 1);
        setenv("WAA_RADIO_DIR", radio, 1);
        put_file("sys/phy0/index", "0\n", 2);
        node(0x103, 5, 10);
        now_ms = 100000;
        check_blocked_node();
        settle();
        siginfo_t child;
        CHECK("no worker left unreaped", waitid(P_ALL, 0, &child, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD);
        snprintf(rm, sizeof rm, "rm -rf '%s'", root);
        if (system(rm)) {}
        return failed != 0;
    }
    CHECK("fwid: both firmware words on the one radio_pick row",
          fwid_case("ok", " fwid=80caf080/800ea909", 0, 0, 1));
    /* qr05 daemon.log:18185,18188. Boot 110 used stock and then confirmed it. */
    CHECK("radio_pick: two unconfirmed attempts still admit and confirm stock firmware",
          fwid_case("stock", "driver=diag reason=armed unconfirmed=2 fw=stock retired=- fwid=80caf080/d0582801 ident=chip",
                    0, 0, 1));
    CHECK("fwid: transient errors recover without reconnect",
          fwid_case("transient", " fwid=80caf080/800ea909 ident=chip", 0, 0, 1));
    CHECK("fwid: two exhausted reads on a working node credit the marked claim",
          fwid_case("no-fwid", " fwid=- ident=claim", 0, 0, 1));
    CHECK("fwid: one matching word and one exhausted read credit the marked claim",
          fwid_case("missing-first", " fwid=-/800ea909 ident=claim", 0, 0, 1));
    CHECK("fwid: a stock psi word vetoes psi even when tim is unreadable",
          fwid_case("only-psi", " fwid=80caf080/-", 0, 1, 0));
    CHECK("fwid: a tim word vetoes stock even when psi is unreadable",
          fwid_case("only-tim", " fwid=-/800ea909", 0, 1, 0));
    CHECK("fwid: psi-specific word unreadable and stock-compatible word observed is claim only",
          fwid_case("psi-ambiguous", " fwid=-/d0582801 ident=claim", 0, 0, 1));
    CHECK("fwid: reconnect still reads the chip after the report was written",
          fwid_case("ok", " fwid=", 1, 1, 0));
    CHECK("fwid: a late contradictory reply still vetoes the selector",
          fwid_case("late-psi", " fwid=", 0, 1, 0));
    {   /* The AP failure limit 100 -> 65535 (maxtx18/README.md: command 58 is read only at 0x25d2a, for the
           one-second hold and the 0x100000 notice; u16, compared as count+1 >= limit, 0 and 1 hold at once). */
        static const struct maxtx_step set_again[] = {
            {"maxtx", 0x107, 2, 100, 1, "maxtx state=set why=- role=2 was=100 now=65535", 1, 2, 65535, NULL},
            /* the same AP: the limit is still ours, nothing is sent */
            {"maxtx", 0x107, 2, 65535, 1, "maxtx state=already why=- role=2 was=65535 now=65535", 1, 2, 65535, NULL},
            /* the AP was brought up again: the driver wrote its 100 (wl1271_init_vif_specific 0x14b48) */
            {"maxtx", 0x107, 0, 100, 1, "maxtx state=set why=- role=0 was=100 now=65535", 2, 0, 65535, NULL}};
        CHECK("maxtx: a verified stock chip gets 65535 once a session, read back, again after the driver's 100",
              maxtx_case("stock", set_again, 3));
        static const struct maxtx_step other[] = {
            {"maxtx", 0x107, 2, 300, 1, "maxtx state=skip why=limit role=2 was=300 now=300", 0, 0, 300, NULL},
            {"maxtx", 0x107, 2, 100, 0, "maxtx state=skip why=peer role=2 was=100 now=100", 0, 0, 100, NULL},
            {"maxtx", 0x107, 2, 100, 2, "maxtx state=skip why=peer role=2 was=100 now=100", 0, 0, 100, NULL},
            /* beyond the driver's role ids 0..5 (wl12xx_cmd_role_enable 0x7da8): never sent */
            {"maxtx", 0x107, 6, 100, 1, "maxtx state=skip why=role role=6 was=100 now=100", 0, 0, 100, NULL},
            /* the copy without the hold read (node feature 4): nothing asked, no row */
            {"maxtx", 0x103, 2, 100, 1, NULL, 0, 0, 100, NULL},
            {"maxtx", 0x107, 2, 100, 1, "maxtx state=set why=- role=2 was=100 now=65535", 1, 2, 65535, NULL}};
        CHECK("maxtx: an unknown limit, not exactly one peer or an impossible role is left alone, the next session "
              "still sets it", maxtx_case("stock", other, 6));
        /* The coordinator's 1 s comes first (the worker held on the test clock past it): a timeout row, then the
           worker's late answer with what it knows; reads stop for the boot as for any request the driver held. */
        static const struct maxtx_step lost[] = {
            {"maxtx-lost", 0x107, 2, 100, 1, "maxtx state=fail why=ack err=-110 role=2 was=100 now=- ms=", 1, 2,
             65535, "maxtx state=fail why=timeout role=- was=- now=-"},
            {"maxtx", 0x107, 2, 100, 1, NULL, 1, 2, 100, NULL}};
        CHECK("maxtx: an unanswered command is a failure (timeout row, then the late answer), never resent",
              maxtx_case("stock", lost, 2));
        /* The worker's own 1 s comes first: the same failure, and the same stop of the boot's reads. */
        static const struct maxtx_step silent[] = {
            {"maxtx-silent", 0x107, 2, 100, 1, "maxtx state=fail why=ack err=-110 role=2 was=100 now=- ms=", 1, 2,
             65535, NULL},
            {"maxtx", 0x107, 2, 100, 1, NULL, 1, 2, 100, NULL}};
        CHECK("maxtx: the worker's own receive timeout is the same failure", maxtx_case("stock", silent, 2));
        static const struct maxtx_step moved[] = {
            {"maxtx-rolemove", 0x107, 2, 100, 1, "maxtx state=fail why=readback role=2 was=100 now=65535", 1, 2,
             65535, NULL},
            {"maxtx", 0x107, 2, 100, 1, NULL, 1, 2, 100, NULL}};
        CHECK("maxtx: a read back under another role is a failure for the boot", maxtx_case("stock", moved, 2));
        static const struct maxtx_step tim[] = {{"maxtx-tim", 0x207, 2, 100, 1, NULL, 0, 0, 100, NULL}};
        CHECK("maxtx: only the stock image the analysis covers (a tim image: nothing sent)", maxtx_case("tim", tim, 1));
        static const struct maxtx_step nack[] = {
            {"maxtx-nack", 0x107, 2, 100, 1, "maxtx state=fail why=ack err=-16 role=2 was=100 now=-", 1, 2, 100, NULL},
            {"maxtx", 0x107, 2, 100, 1, NULL, 1, 2, 100, NULL}};
        CHECK("maxtx: a refused command is not sent again in this boot", maxtx_case("stock", nack, 2));
        static const struct maxtx_step ignored[] = {
            {"maxtx-ignore", 0x107, 2, 100, 1, "maxtx state=fail why=readback role=2 was=100 now=100", 1, 2, 100, NULL},
            {"maxtx", 0x107, 2, 100, 1, NULL, 1, 2, 100, NULL}};
        CHECK("maxtx: a limit that does not read back is a failure for the boot", maxtx_case("stock", ignored, 2));
    }
    CHECK("worker checks queued commands before another overdue gate sample", overdue_gate_case());
    CHECK("one wake counts both gate values and latches OFF", two_replies_case(0));
    CHECK("a filtered gate error still latches OFF", two_replies_case(1));
    CHECK("a completed worker timeout latches OFF across reconnect", timeout_reply_case());
    uint8_t buf[2048];
    uint32_t v = 0;
    /* ---- the request and the answer, byte for byte */
    size_t n = fwr_request(buf, sizeof buf, 41, 7, 2, FWR_GATE);
    static const uint8_t want[48] = {0x30, 0, 0, 0, 0x29, 0, 1, 0, 7, 0, 0, 0, 0, 0, 0, 0, 0x2d, 0, 0, 0, 8, 0, 1, 0,
                                     2, 0, 0, 0, 0x14, 0, 0x45, 0x80, 8, 0, 1, 0, 2, 0, 0, 0, 8, 0, 4, 0, 0xf0, 0, 0, 0};
    CHECK("request: 48 bytes, command 45, WIPHY, nested TESTDATA (interrogate, selector 0xf0)", n == 48 && !memcmp(buf, want, 48));
    CHECK("request: an unknown field is refused", fwr_request(buf, sizeof buf, 41, 7, 2, FWR_FIELDS) == 0);
    uint8_t q[48], a[700];
    fwr_request(q, sizeof q, FAMILY, 9, 0, FWR_GATE); /* phy0 */
    mode = "ok", value = 0x1800;
    size_t m = answer(q, 48, a);
    CHECK("answer: the field's value", !fwr_reply(a, m, FAMILY, 9, FWR_GATE, &v) && v == 0x1800);
    const char *bad[] = {"seq", "family", "short", "echo"};
    for (unsigned i = 0; i < 4; i++) {
        mode = bad[i];
        m = answer(q, 48, a);
        char name[96];
        snprintf(name, sizeof name, "answer refused: %s", bad[i]);
        CHECK(name, fwr_reply(a, m, FAMILY, 9, FWR_GATE, &v) == 1);
    }
    mode = "error", m = answer(q, 48, a);
    CHECK("answer: the kernel's netlink error comes back as its errno", fwr_reply(a, m, FAMILY, 9, FWR_GATE, &v) == -ENODEV);
    mode = "ok", m = answer(q, 48, a);
    uint8_t c[700];
    memcpy(c, a, m);
    p16(c + 28 + 2, 1); /* status 0 instead of 1: the command failed */
    c[28 + 2] = 0;
    CHECK("answer refused: command status not success", fwr_reply(c, m, FAMILY, 9, FWR_GATE, &v) == 1);
    memcpy(c, a, m);
    p16(c + 24, 4 + 575);
    CHECK("answer refused: data not 576 bytes", fwr_reply(c, m, FAMILY, 9, FWR_GATE, &v) == 1);
    memcpy(c, a, m);
    p32(c, (uint32_t)m + 4);
    CHECK("answer refused: length beyond the datagram", fwr_reply(c, m, FAMILY, 9, FWR_GATE, &v) == 1);
    memcpy(c, a, m);
    c[16] = 46;
    CHECK("answer refused: another command", fwr_reply(c, m, FAMILY, 9, FWR_GATE, &v) == 1);
    memcpy(c, a, m);
    p16(c + 24, 0xffff);
    CHECK("answer refused: an attribute longer than its nest", fwr_reply(c, m, FAMILY, 9, FWR_GATE, &v) == 1);
    {   /* two TESTDATA attributes */
        uint8_t d[1400];
        memcpy(d, a, m);
        memcpy(d + m, a + 20, m - 20);
        p32(d, (uint32_t)(m + m - 20));
        CHECK("answer refused: a repeated attribute", fwr_reply(d, m + m - 20, FAMILY, 9, FWR_GATE, &v) == 1);
    }
    fwr_request(q, sizeof q, FAMILY, 9, 0, FWR_STREAK);
    mode = "ok", value = 0x1207;
    m = answer(q, 48, a);
    CHECK("answer: the one-byte streak", !fwr_reply(a, m, FAMILY, 9, FWR_STREAK, &v) && v == 7);
    CHECK("answer refused: the echo of another field", fwr_reply(a, m, FAMILY, 9, FWR_GATE, &v) == 1);

    /* AP image 7.3.10.0.142 at 0x25cd0, 0x25dec, 0x25ed4 and 0x25f2c, exercised with
       command 10 at 0x1cf38. Removing a station cancels its timer but leaves the handle. */
    CHECK("request: fixed hold selector", fwr_request(q, sizeof q, FAMILY, 9, 0, 9) == 48 && g32(q + 44) == 0xf9);
    p32(q + 44, 0xf9);
    m = answer(q, 48, a);
    uint8_t *ap = a + 40;
    p16(ap + 2, 100);
    ap[10] = 1;
    CHECK("hold: no timer after expiry", !fwr_reply(a, m, FAMILY, 9, 9, &v) && v == (100u << 8));
    p32(ap + 28 + 8 * 4, 0x100);
    CHECK("hold: last slot, even with a zero low byte", !fwr_reply(a, m, FAMILY, 9, 9, &v) && v == ((100u << 8) | 8));
    ap[16 + 8] = 1;
    CHECK("hold: a stale cancelled handle is not a hold", !fwr_reply(a, m, FAMILY, 9, 9, &v) && v == (100u << 8));
    p16(ap + 2, 300);
    p32(ap + 28 + 4, 1);
    CHECK("hold: first slot, measured 16-bit threshold", !fwr_reply(a, m, FAMILY, 9, 9, &v) && v == ((300u << 8) | 1));
    ap[10] = 0;
    CHECK("hold: no associated station is no observation", fwr_reply(a, m, FAMILY, 9, 9, &v) == -ENODATA);
    ap[10] = 2;
    CHECK("hold: ambiguous station is no observation", fwr_reply(a, m, FAMILY, 9, 9, &v) == -ENODATA);
    ap[10] = 1;
    ap[16 + 8] = 0;
    CHECK("hold: two suspended slots are ambiguous", fwr_reply(a, m, FAMILY, 9, 9, &v) == -ENODATA);
    p32(a + 36, 4);
    CHECK("hold: wrong width refused", fwr_reply(a, m, FAMILY, 9, 9, &v) == 1);

    /* ---- the AP failure limit: command 58 through the stock testmode configure (wl1271_tm_cmd 0x1bcac) with the
       stock 12-byte body of wl1271_acx_ap_max_tx_retry 0x11be8 (8 header bytes the driver fills, role, 0, le16) */
    {
        uint8_t r[128], k[700];
        size_t rn = fwr_maxtx_request(r, sizeof r, FAMILY, 11, 0, 2, FWR_MAXTX_LIMIT);
        static const uint8_t wantx[64] = {
            0x40, 0, 0, 0, FAMILY, 0, 5, 0, 11, 0, 0, 0, 0, 0, 0, 0, 0x2d, 0, 0, 0, /* NLM_F_REQUEST|NLM_F_ACK */
            8, 0, 1, 0, 0, 0, 0, 0,                                                  /* NL80211_ATTR_WIPHY 0 */
            36, 0, 0x45, 0x80,                                                       /* TESTDATA, nested */
            8, 0, 1, 0, 3, 0, 0, 0,                                                  /* CMD_ID: configure */
            8, 0, 4, 0, 58, 0, 0, 0,                                                 /* IE_ID: ACX_MAX_TX_FAILURE */
            16, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0xff, 0xff};                  /* DATA: role 2, limit 65535 */
        CHECK("maxtx request: 64 bytes, configure command 58, role and le16 limit", rn == 64 && !memcmp(r, wantx, 64));
        CHECK("maxtx request: too small a buffer", fwr_maxtx_request(r, 63, FAMILY, 11, 0, 2, 100) == 0);
        CHECK("maxtx request: a role beyond a byte is refused", fwr_maxtx_request(r, sizeof r, FAMILY, 11, 0, 256, 100) == 0);
        CHECK("maxtx request: a limit beyond 16 bits is refused",
              fwr_maxtx_request(r, sizeof r, FAMILY, 11, 0, 2, 65536) == 0);
        mode = "maxtx", worker->role = 2, worker->limit = 100, worker->recoveries = 0;
        size_t kn = answer(r, rn, k);
        CHECK("maxtx: the stock driver acknowledges the request and the chip takes the limit",
              fwr_ack(k, kn, 11) == 0 && worker->limit == 65535 && !worker->recoveries);
        CHECK("maxtx: an acknowledgement of another request is not ours", fwr_ack(k, kn, 12) == 1);
        fwr_maxtx_request(r, sizeof r, FAMILY, 11, 0, 3, FWR_MAXTX_LIMIT);
        kn = answer(r, rn, k);
        CHECK("maxtx: a wrong role is refused and costs the driver a recovery (why the role is read, never guessed)",
              fwr_ack(k, kn, 11) == -EIO && worker->limit == 65535 && worker->recoveries == 1);
        CHECK("maxtx: a testmode answer is no acknowledgement", fwr_ack(a, m, 9) == 1);
        unsigned role = 9, limit = 9, peers = 9;
        fwr_request(q, sizeof q, FAMILY, 13, 0, FWR_HOLD);
        worker->role = 2, worker->limit = 100, worker->peers = 1;
        kn = answer(q, 48, k);
        CHECK("maxtx block: role +0, limit +2, registered peers +10 of 0x20009104",
              !fwr_maxtx_block(k, kn, FAMILY, 13, &role, &limit, &peers) && role == 2 && limit == 100 && peers == 1);
        worker->peers = 0;
        kn = answer(q, 48, k);
        CHECK("maxtx block: no peer is still a reading", !fwr_maxtx_block(k, kn, FAMILY, 13, &role, &limit, &peers) &&
                                                         peers == 0);
        CHECK("maxtx block: another sequence is not ours", fwr_maxtx_block(k, kn, FAMILY, 14, &role, &limit, &peers) == 1);
        p32(k + 36, 4);
        CHECK("maxtx block: wrong width refused", fwr_maxtx_block(k, kn, FAMILY, 13, &role, &limit, &peers) == 1);
        mode = "error", kn = answer(q, 48, k);
        CHECK("maxtx block: the kernel's error is its errno", fwr_maxtx_block(k, kn, FAMILY, 13, &role, &limit, &peers) == -ENODEV);
        mode = "ok";
    }

    /* Command 10 on stock 7.3.10.0.142. At 0xddf0 the power-save path checks the
       slot registered at +20, then clears its bit in the first word on PM entry.
       A poll can set eligibility for one frame. Slot 10 is outside the peer set. */
    CHECK("request: fixed PS selector", fwr_request(q, sizeof q, FAMILY, 9, 0, 10) == 48 && g32(q + 44) == 0xfa);
    m = answer(q, 48, a);
    for (unsigned i = 1; i <= 8; i++) {
        p32(ap + 20, 1u << i);
        p32(ap, 0);
        CHECK("PS: one registered peer, ineligible", !fwr_reply(a, m, FAMILY, 9, 10, &v) && v == i * 2);
        p32(ap, (1u << i) | 0x400);
        CHECK("PS: one eligible peer", !fwr_reply(a, m, FAMILY, 9, 10, &v) && v == i * 2 + 1);
    }
    p32(ap, 2);
    CHECK("PS: wrong peer is ambiguous", fwr_reply(a, m, FAMILY, 9, 10, &v) == -ENODATA);
    p32(ap + 20, 6);
    CHECK("PS: two peers are ambiguous", fwr_reply(a, m, FAMILY, 9, 10, &v) == -ENODATA);
    p32(ap, 0);
    p32(ap + 20, 0);
    CHECK("PS: removal is not a blocked peer", fwr_reply(a, m, FAMILY, 9, 10, &v) == -ENODATA);
    p32(ap + 20, 8);
    p32(a + 36, 4);
    CHECK("PS: no registration word", fwr_reply(a, m, FAMILY, 9, 10, &v) == 1);
    p32(a + 36, 24);
    p32(a + 32, 0x20009104);
    CHECK("PS: wrong address refused", fwr_reply(a, m, FAMILY, 9, 10, &v) == 1);

    /* ---- the node record, the kernel line */
    struct fwr_diag d;
    uint8_t rec[132] = {0};
    memcpy(rec, "WTR2", 4);
    p32(rec + 12, 0x103), p32(rec + 112, 135);
    CHECK("node: a record parsed (witness, oldest age)", !fwr_diag_parse(rec, 132, &d) && d.feat == 0x103 && d.oldest == 135);
    CHECK("node: short or not ours refused", fwr_diag_parse(rec, 131, &d) && (rec[0] = 'X', fwr_diag_parse(rec, 132, &d)));
    struct fwr_peer p;
    const char *log = "<6>wl12xx: x\n<4>waa_peer hlid=1 aid=1 ac_bytes=00000000 sp=0 wmm=1\n<4>waa_peer hlid=2 aid=3 ac_bytes=01010000 sp=2 wmm=1\n<6>y\n";
    CHECK("peer: the newest line (BE BK VI VO bytes, max SP, WME)", !fwr_peer_parse(log, strlen(log), &p) && p.hlid == 2 &&
          p.aid == 3 && p.ac[0] == 0 && p.ac[1] == 0 && p.ac[2] == 1 && p.ac[3] == 1 && p.sp == 2 && p.wmm == 1);
    CHECK("peer: none, or a broken line", fwr_peer_parse("abc", 3, &p) && fwr_peer_parse("waa_peer hlid=x", 15, &p));

    /* ---- the cost breaker. The car's own gate reads: 5.960 ms at 81.821 s and 6.364 ms at 189.880 s,
       the second while both cores were saturated by the CMU TUNE profiler snapshot at 181 s. The new
       12 ms read / 8 ms p99 limits keep both with about twice their cost as headroom. */
    struct fwr_cost k = {0};
    unsigned p99, max;
    int b = 0;
    for (int i = 0; i < 120; i++)
        b |= fwr_cost_read(&k, 800 + i, 0);
    CHECK("cost: 120 reads under 1 ms: no breach, 2 Hz", !b && !fwr_cost_minute(&k, &p99, &max, 1) && k.mode == FWR_FAST && p99 == 918 && max == 919);
    CHECK("cost: the car's 5.960 ms read is no breach", !fwr_cost_read(&k, 5960, 0) && k.mode == FWR_FAST);
    CHECK("cost: the car's 6.364 ms read under load is no breach", !fwr_cost_read(&k, 6364, 0) && k.mode == FWR_FAST);
    CHECK("cost: a read over 12 ms backs off to once a minute", fwr_cost_read(&k, 12500, 0) && k.mode == FWR_SLOW && !strcmp(k.why, "slow"));
    (void)fwr_cost_minute(&k, &p99, &max, 1);
    CHECK("cost: a second slow read repeats the back-off, not off", fwr_cost_read(&k, 12500, 0) && k.mode == FWR_SLOW);
    (void)fwr_cost_minute(&k, &p99, &max, 1);
    /* F4: empty, partial and session-end rows do not advance recovery. */
    (void)fwr_cost_minute(&k, &p99, &max, 0); /* n=0 */
    (void)fwr_cost_minute(&k, &p99, &max, 0); /* partial end row */
    CHECK("cost: an empty, partial or session-end minute does not recover", k.mode == FWR_SLOW && k.quiet == 0);
    fwr_cost_read(&k, 1000, 0); /* no gate read this minute */
    (void)fwr_cost_minute(&k, &p99, &max, 0);
    CHECK("cost: a minute without a gate read does not count", k.mode == FWR_SLOW && k.quiet == 0);
    k.quiet = 1;
    fwr_cost_read(&k, 12500, 0);
    CHECK("cost: a breach resets the recovery count", k.quiet == 0);
    struct fwr_cost costp = {0};
    for (int i = 0; i < 120; i++)
        fwr_cost_read(&costp, 5960 + i % 4, 0);
    CHECK("cost: a minute p99 like the car's 6 ms is no breach", !fwr_cost_minute(&costp, &p99, &max, 1) && costp.mode == FWR_FAST && p99 == 5963);
    for (int i = 0; i < 120; i++)
        fwr_cost_read(&costp, 7000, 0);
    CHECK("cost: a p99 under 8 ms leaves 2 Hz", !fwr_cost_minute(&costp, &p99, &max, 1) && costp.mode == FWR_FAST && p99 == 7000);
    for (int i = 0; i < 120; i++)
        fwr_cost_read(&costp, 9000, 0);
    CHECK("cost: a p99 over 8 ms backs off but keeps reading", fwr_cost_minute(&costp, &p99, &max, 1) && costp.mode == FWR_SLOW && !strcmp(costp.why, "p99"));
    struct fwr_cost lim = {0};
    CHECK("cost: a 12 ms read is no soft breach, 100 ms latches OFF",
          !fwr_cost_read(&lim, 12000, 0) && fwr_cost_read(&lim, 100000, 0) && lim.mode == FWR_OFF && !strcmp(lim.why, "slow"));
    struct fwr_cost h = {0};
    CHECK("cost: a read over 100 ms stops the reads for the boot", fwr_cost_read(&h, 150000, 0) && h.mode == FWR_OFF && !strcmp(h.why, "slow"));
    CHECK("cost: an OFF breaker takes no more reads", !fwr_cost_read(&h, 1000000, 0));
    struct fwr_cost t = {0};
    CHECK("cost: even a short timeout reply latches OFF and keeps its cost",
          fwr_cost_read(&t, 6000, 1) && t.mode == FWR_OFF && t.n == 1 && t.max_us == 6000 && !strcmp(t.why, "timeout"));

    /* ---- the gate's minute */
    struct fwr_gate g = {.last = -1};
    uint32_t words[] = {0, 0x800, 0x1800, 0, 0x1000};
    for (unsigned i = 0; i < 5; i++)
        fwr_gate_sample(&g, 500 * i, 1, words[i]);
    fwr_gate_sample(&g, 2500, 0, 0);
    fwr_gate_sample(&g, 3000, 1, 0);
    CHECK("gate: set 3 of 5, 1000 ms set, 3 edges, bits 11 and 12, one error (its interval unknown)",
          g.n == 6 && g.set == 3 && g.set_ms == 1000 && g.edges == 3 && g.bits == 3 && g.err == 1);

    /* ---- sessions through the real worker against the fake peer and node */
    snprintf(root, sizeof root, "/tmp/fwread-test-%d", getpid());
    char sys[300], radio[300];
    snprintf(sys, sizeof sys, "%s/sys", root);
    snprintf(radio, sizeof radio, "%s/radio", root);
    setenv("WAA_IEEE80211_SYS", sys, 1);
    setenv("WAA_RADIO_DIR", radio, 1);
    put_file("sys/phy0/index", "0\n", 2);
    char pickf[300], bootf[300];
    snprintf(pickf, sizeof pickf, "%s/cmutune-radio", root);
    snprintf(bootf, sizeof bootf, "%s/boot_id", root);
    setenv("WAA_RADIO_PICK", pickf, 1);
    setenv("WAA_BOOT_ID", bootf, 1);
    const char *pick_line = "radio_pick driver=diag reason=armed out=1 fw=tim "
                            "ms=999999/999999/-/999999/999999/999999/-/999999 path_ms=999999 cs=1000/200/200/349/99999 cpu1=99999/99999/99999\n";
    put_file("cmutune-radio", pick_line, strlen(pick_line));
    put_file("boot_id", "0123abcd-0000-4000-8000-000000000001\n", 37);
    const char *st = "cmutune-radio 1\nboot=0123abcd-0000-4000-8000-000000000001\nout=1\nretired=-\n";
    put_file("radio/state", st, strlen(st));
    now_ms = 100000;
    session("ok");
    CHECK("radio_pick: preserve step times, wake times and core ticks on the one admission row", count_rows("radio_pick ") == 1 &&
          !strcmp(row_with("radio_pick "), "radio_pick driver=diag reason=armed unconfirmed=1 fw=tim "
                  "ms=999999/999999/-/999999/999999/999999/-/999999 path_ms=999999 cs=1000/200/200/349/99999 cpu1=99999/99999/99999 "
                  "retired=- fwid=- ident=pending"));
    CHECK("a missing driver directory cannot authorize legacy credit", fwr_firmware_unverified());
    fwr_session_end();
    settle();
    put_file("debug/ieee80211/phy0/wl12xx/driver_state", "", 0);
    session("ok");
    CHECK("only a missing leaf in the driver directory accepts the selector claim",
          !fwr_firmware_unverified() && !fwr_confirm_due());
    CHECK("stock driver (no node): no rows", !count_rows("fwgate") && (fwr_minute_rows(1), !count_rows("fwgate")));
    {   /* the driver's own files (driver_state, fw-statistics) are read by the worker with any driver */
        char text[64];
        put_file("debug/ieee80211/phy0/wl12xx/driver_state", "ap_fw_ps_map = 0x8\n", 19);
        file_reply_watchdog = 1;
        fwr_begin_pass(0);
        int missing = fwr_read_file("/nonexistent", text, sizeof text);
        fwr_begin_pass(0);
        int bytes = fwr_read_file(strcat(strcpy((char[400]){0}, root), "/debug/ieee80211/phy0/wl12xx/driver_state"),
                                  text, sizeof text);
        file_reply_watchdog = 0;
        CHECK("stock driver: its debugfs files read by the session's worker",
              missing == -1 && bytes == 19 && !strcmp(text, "ap_fw_ps_map = 0x8\n"));
    }
    fwr_session_end();
    node(0x103, 5, 10);
    value = 0x800;
    session("ok");
    run_for(60000);
    fwr_minute_rows(1);
    const char *r = row_with("fwgate ");
    CHECK("2 Hz gate reads for a minute: about 120 answered, all set, cost measured", r && strstr(r, " set=") &&
          strstr(r, "mode=2hz") && !strstr(r, " to=") && !strstr(r, " err=") && strstr(r, " bfs=0 ") && !strstr(r, "cost"));
    if (r) printf("     %s\n", r);
    int answered = 0;
    if (r)
        sscanf(strstr(r, "n="), "n=%d", &answered);
    CHECK("2 Hz: 110-125 gate samples in a minute", answered >= 110 && answered <= 125);
    r = row_with("txq ");
    CHECK("txq: one row per 5 minutes, none after the first", !r);
    {
        long long a[2] = {100, 100}, b2[2] = {200, 100}, c2[2] = {300, 200};
        char confirm[300], text[80] = "";
        snprintf(confirm, sizeof confirm, "%s/radio/confirm", root);
        CHECK("confirm due: the copy runs, nothing confirmed yet", fwr_confirm_due());
        fwr_confirm("sta1", a);
        fwr_confirm("sta2", b2);
        fwr_confirm("sta2", b2);
        CHECK("confirm: not on a new station, not without traffic both ways", access(confirm, F_OK) && !count_rows("radio_confirm"));
        fwr_confirm("sta2", c2);
        CHECK("confirm: a stock witness cannot confirm the selector's TIM image",
              access(confirm, F_OK) && !count_rows("radio_confirm"));
        file_reply_watchdog = 1;
        node(0x203, 5, 0);
        fwr_begin_pass(0);
        fwr_diag_sample(now_ms);
        put_file("debug/ieee80211/phy0/wl12xx/txdiag_v2", "short", 5);
        fwr_begin_pass(0);
        fwr_diag_sample(now_ms);
        fwr_confirm("sta2", (long long[2]){400, 300});
        CHECK("confirm: an unreadable node cannot reuse an earlier witness",
              access(confirm, F_OK) && !count_rows("radio_confirm"));
        node(0x203, 5, 0);
        fwr_begin_pass(0);
        fwr_diag_sample(now_ms);
        fwr_confirm("sta2", (long long[2]){500, 400});
        CHECK("confirm: rx and tx risen with the selector's TIM witness: boot= written, one row",
              read_text(confirm, text, sizeof text) > 0 && !strcmp(text, "boot=0123abcd-0000-4000-8000-000000000001\n") &&
              count_rows("radio_confirm witness=200") == 1 && !fwr_confirm_due());
        fwr_confirm("sta2", (long long[2]){600, 500});
        CHECK("confirm: once a boot", count_rows("radio_confirm") == 1);
        file_reply_watchdog = 0;
    }
    char gate[64];
    CHECK("stall: the gate samples of its seconds", fwr_stall_gate(gate, sizeof gate, now_ms - 3000, now_ms) >= 5 && strchr(gate, '1'));
    fwr_session_end();
    r = row_with("txq ");
    CHECK("txq at the session end: its minutes, the node read (witness 0x103), only the statuses that occurred",
          r && !strcmp(r, "txq min=1 n=10 res_ms=30/70 old_ms=40 st=0:10 ps=1/0/100"));
    if (r) printf("     %s\n", r);
    {
        node(0x10f, 5, 10);
        session("stall");
        run_for(1000);
        long long detect = now_ms, at = detect - 800;
        char out[40] = "";
        fwr_stall_probe(1);
        tick_and_wait(0);
        now_ms += 100;
        tick_and_wait(0);
        fwr_collect(now_ms);
        fwr_stall_hold(out, sizeof out, at, detect, now_ms);
        CHECK("a backdated recovery at PS completion keeps only the earlier hold", !strcmp(out, " hold=800/800/100/0"));
        fwr_stall_hold(out, sizeof out, at, detect, now_ms + 1);
        CHECK("both reads fit before recovery a millisecond later", !strcmp(out, " hold=800/800/100/0 ptx=900/900/3/0"));
        /* CMU 20261214 6Rqf, daemon.log:445, stall at 783166, dr=930, fx=-.
           Leave the first byte for "-" as resources.c does. */
        fwr_stall_hold(out, sizeof out - 1, detect - 930, detect, now_ms + 1);
        CHECK("a 930 ms detection and 1030 ms follow-up both fit beside fx=-",
              !strcmp(out, " hold=930/930/100/0 ptx=1030/1030/3/0"));
        fwr_stall_hold(out, sizeof out - 7, at, detect, now_ms + 1);
        CHECK("an overlong PS suffix never displaces a hold or leaves a partial field", !strcmp(out, " hold=800/800/100/0"));
        now_ms += 100;
        detect = now_ms;
        fwr_stall_probe(1);
        tick_and_wait(0);
        now_ms += 151;
        tick_and_wait(0);
        fwr_collect(now_ms);
        fwr_stall_hold(out, sizeof out, detect - 800, detect, now_ms + 1);
        CHECK("a pass over 150 ms later cannot request or reuse a PS sample",
              worker->ptx_reads == 1 && !strcmp(out, " hold=800/800/100/0"));

        /* A coordinator wake while the first read is pending. The next
           pass starts before its answer, then reaches fwr_tick after it. */
        detect = now_ms += 100;
        worker->hold_until = detect + 6;
        fwr_stall_probe(1);
        for (int t = 0; t <= 1; t++) {
            worker->now = now_ms = detect + t;
            fwr_begin_pass(0);
            fwr_tick(now_ms, NULL);
        }
        worker->now = now_ms = detect + 6;
        wait_for_worker(0);
        fwr_begin_pass(0);
        fwr_tick(detect + 5, NULL);
        wait_for_worker(0);
        fwr_collect(now_ms);
        fwr_stall_hold(out, sizeof out, detect - 800, detect, now_ms + 1);
        CHECK("an early wake preserves one PS opportunity bracketed after the hold reply",
              worker->ptx_reads == 2 && !strcmp(out, " hold=800/806/100/0 ptx=806/806/3/0"));
        fwr_session_end();
    }
    node(0x203, 5, 10); /* the tim image cached: the copy admits it */
    session("ok");
    run_for(5000);
    fwr_minute_rows(1);
    r = row_with("fwgate ");
    CHECK("the tim image cached (witness 0x203): fixed reads as with the stock image", r && !strstr(r, "n=0/0") && !strstr(r, "ready=0"));
    fwr_session_end();
    node(0x003, 5, 10); /* another image cached */
    session("ok");
    run_for(5000);
    fwr_minute_rows(1);
    r = row_with("fwgate ");
    CHECK("an image that is not the pinned one: no fixed read at all (and no gate time fields without a set gate)",
          r && strstr(r, "n=0/0 set=0 clear_ms=") && strstr(r, "ready=0"));
    fwr_session_end();
    {   /* the worker holds nothing of the daemon's: a descriptor the daemon closes (a listener, the PTY, a pipe) is
           closed for good, even while a worker waits in the kernel */
        int pipe_fd[2];
        if (pipe(pipe_fd))
            abort();
        node(0x103, 5, 10);
        session("ok");
        close(pipe_fd[1]);
        struct pollfd p = {pipe_fd[0], POLLIN, 0};
        char c;
        CHECK("the worker closes the descriptors it inherited", poll(&p, 1, 2000) == 1 && read(pipe_fd[0], &c, 1) == 0);
        close(pipe_fd[0]);
        fwr_session_end();
    }
    {   /* a reconnect while the previous worker is killed but not yet gone: no second worker until it is reaped,
           then the replacement starts by itself and reads */
        held = 1;
        session("ok");
        int before = forks; /* this session's worker, or none while the one before it is still unreaped */
        fwr_session_end();
        session("ok");
        CHECK("a reconnect while the killed worker is not reaped: no second worker", forks == before);
        fwr_session_end();
        session("ok");
        held = 0;
        run_for(3000);
        fwr_minute_rows(1);
        r = row_with("fwgate ");
        int n_ok = 0;
        if (r)
            sscanf(strstr(r, "n="), "n=%d", &n_ok);
        CHECK("once it is reaped the replacement starts and reads", forks == before + 1 && n_ok >= 4);
        fwr_session_end();
    }
    node(0x103, 5, 10);
    settle();
    session("hold-field");
    int64_t until = now_ms + 500;
    wait_budget_ms = 0;
    fwr_begin_pass(0);
    fwr_tick(now_ms, &until);
    fwr_diag_sample(now_ms);
    CHECK("one pass budgets at most 50 ms across field and node reads", wait_budget_ms <= FWR_WAIT_MS);
    fwr_session_end();
    settle();
    session("ok");
    int before_exit = forks;
    if (kill(worker_pid, SIGKILL))
        abort();
    siginfo_t died = {0};
    if (waitid(P_PID, worker_pid, &died, WEXITED | WNOWAIT))
        abort();
    fwr_diag_sample(now_ms);
    run_for(500);
    CHECK("a worker that hits EOF is replaced on the next tick", forks == before_exit + 1);
    fwr_session_end();
    settle();
    int before_retry = forks;
    fail_fork = 1;
    session("ok");
    CHECK("failed fork did not create a worker", forks == before_retry && !fail_fork);
    fwr_begin_pass(1);
    fwr_tick(now_ms, NULL);
    CHECK("health retries a failed worker fork", forks == before_retry + 1);
    fwr_session_end();
    settle();
    before_retry = forks;
    fail_socketpair = 1;
    session("ok");
    CHECK("failed socketpair did not create a worker", forks == before_retry && !fail_socketpair);
    fwr_tick(now_ms, NULL);
    CHECK("worker creation waits for a health tick after a resource failure", forks == before_retry);
    fwr_begin_pass(1);
    fwr_tick(now_ms, NULL);
    CHECK("health retries a failed worker socketpair", forks == before_retry + 1);
    fwr_session_end();
    settle();
    session("slow");
    run_for(70000);
    fwr_minute_rows(1);
    r = row_with("fwgate ");
    int n_ok = -1, asked = -1;
    if (r && strstr(r, "n="))
        sscanf(strstr(r, "n="), "n=%d/%d", &n_ok, &asked);
    CHECK("the car's 6 ms gate reads survive 70 s: about 140 of 150 answered, 2 Hz, no breach",
          r && strstr(r, "mode=2hz") && n_ok >= 135 && n_ok <= 145 && asked >= 145 && asked <= 155 &&
          !count_rows("fwread breach="));
    if (r) printf("     %s\n", r);
    fwr_session_end();
    settle();
    session("ok");
    run_for(5000);
    fwr_minute_rows(1);
    r = row_with("fwgate ");
    CHECK("the 6 ms reads latched no breaker for the next session", r && strstr(r, "mode=2hz") && !strstr(r, "n=0/0"));
    fwr_session_end();
    /* F3/F4: five soft diagnostics a minute in SLOW write one transition notice; slow minutes at the real
       one-gate-read-a-minute cadence do not recover on empty or partial rows. */
    session("slow-soft");
    run_for(1000);
    fwr_minute_rows(1);
    for (int m = 0; m < 2; m++) {
        run_for(60000);
        fwr_minute_rows(1);
    }
    fwr_minute_rows(0);
    r = row_with("fwgate ");
    CHECK("a sustained SLOW minute writes one transition notice, not one per slow read",
          count_rows("fwread breach=") == 1 && r && strstr(r, "mode=1min") && strstr(r, "cost_max_us=15000"));
    if (r) printf("     %s\n", r);
    fwr_session_end();
    settle();
    session("ok"); /* reconnect in SLOW queues its first gate probe */
    worker_minute(0);
    r = row_with("fwgate ");
    CHECK("the first quiet one-probe minute stays SLOW", r && strstr(r, " n=1/") && strstr(r, "mode=1min"));
    if (r) printf("     %s\n", r);
    run_for(3000);
    fwr_minute_rows(0); /* a successful probe in a partial session-end row is neutral */
    r = row_with("fwgate ");
    CHECK("a partial one-probe minute stays SLOW", r && strstr(r, " n=1/") && strstr(r, "mode=1min"));
    fwr_session_end();
    settle();
    session("ok");
    worker_minute(0);
    r = row_with("fwgate ");
    CHECK("the second quiet one-probe minute restores 2 Hz", r && strstr(r, " n=1/") && strstr(r, "mode=2hz"));
    if (r) printf("     %s\n", r);
    run_for(3000);
    fwr_minute_rows(0);
    r = row_with("fwgate ");
    if (r) printf("     %s\n", r);
    CHECK("the recovered worker samples at 2 Hz", r && sscanf(r, "fwgate n=%d/", &n_ok) == 1 && n_ok >= 5 && n_ok <= 7);
    fwr_session_end();
    settle();
    session("late-timeout");
    /* the fake driver holds this reply for 1,100 ms: at 1,050 ms only the daemon's own 1 s deadline can have
       stopped the reads (the worker's late timeout reply would latch OFF too, but not before 1,100 ms) */
    run_for(1050);
    CHECK("no answer in 1 s: the watchdog stops the reads before the late reply",
          count_rows("fwread breach=timeout mode=off") == 1 && worker->reply_seq != sent_seq);
    run_for(450);
    CHECK("no answer in 1 s: the reads stop for the boot", count_rows("fwread breach=timeout mode=off") == 1);
    {
        int64_t until = now_ms + 1000;
        fwr_tick(now_ms, &until);
        CHECK("a read without an answer does not wake the loop every 20 ms", until == now_ms + 1000);
    }
    fwr_minute_rows(1);
    r = row_with("fwgate ");
    CHECK("the explicit watchdog and its late timeout reply count once",
          worker->reply_seq == sent_seq && r && strstr(r, " to=1 ") && strstr(r, "mode=off"));
    fwr_session_end();
    session("ok");
    run_for(5000);
    fwr_minute_rows(1);
    r = row_with("fwgate ");
    CHECK("a new session keeps the boot's breaker: nothing asked", r && strstr(r, "n=0/0") && strstr(r, "mode=off"));
    fwr_session_end();
    if (argc < 2 || strcmp(argv[1], "--skip-blocked"))
        check_blocked_node();
    {   /* every worker ever started is reaped: none is left behind as a zombie */
        int none = 0, leaked = 0;
        for (int i = 0; i < 100 && !none && !leaked; i++) {
            usleep(10000);
            fwr_begin_pass(1); /* health pass with no session and no minute rows */
            siginfo_t si = {0};
            if (waitid(P_ALL, 0, &si, WEXITED | WNOHANG | WNOWAIT) < 0) {
                none = errno == ECHILD;
                break;
            }
            if (!si.si_pid)
                continue; /* still exiting */
            fwr_begin_pass(1); /* one that died just after the pass above */
            siginfo_t again = {0};
            leaked = !waitid(P_PID, (id_t)si.si_pid, &again, WEXITED | WNOHANG | WNOWAIT) && again.si_pid == si.si_pid;
        }
        CHECK("no worker left unreaped", none && !leaked);
    }

    printf("%d passed, %d failed\n", passed, failed);
    char rm[300];
    snprintf(rm, sizeof rm, "rm -rf '%s'", root);
    if (system(rm)) {}
    return failed != 0;
}
