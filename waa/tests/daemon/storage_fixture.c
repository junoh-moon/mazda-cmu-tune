/* Isolated temp-directory writer. Kill at publication boundaries including a
   partial temporary write; the production objects carry no fault switches. */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include "../../daemon/video.h"
#include "../../daemon/fwread.h"
#include "../../daemon/swin.h"
#include "../../daemon/netdiag.h"
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <linux/netlink.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define CAR_START_MS 9000000000LL
/* S123c: a fresh preload record on each reconnect. The old fixture reused sid=1,
   so every short row came from the first session and a displaced master row
   could not be seen. */
static unsigned review_sid = 1;
static long long review_start = CAR_START_MS;
static int64_t now = 1000000000;
static volatile int64_t *worker_time;
static pid_t fixture_pid;

int64_t wpp_now_ms(void)
{
    return worker_time && getpid() != fixture_pid ? *worker_time : now;
}

int __real_poll(struct pollfd *fds, nfds_t count, int timeout);
int __wrap_poll(struct pollfd *fds, nfds_t count, int timeout)
{
    if (worker_time && getpid() != fixture_pid && timeout > 1)
        timeout = 1;
    return __real_poll(fds, count, timeout);
}
static const char *cut;
static void boundary(const char *name)
{
    if (cut && !strcmp(name, cut))
        raise(SIGKILL);
}
int __real_fsync(int fd);
int __wrap_fsync(int fd)
{
    const char *slow = getenv("FIXTURE_SLOW_SYNC_MS"); /* a flash that stalls the sync (simulated clock) */
    if (slow)
        now += atoi(slow);
    struct stat st;
    int have_stat = fstat(fd, &st) == 0;
    int dir = have_stat && S_ISDIR(st.st_mode);
    boundary(dir ? "before-dir-sync" : "before-sync");
    int rc = __real_fsync(fd);
    if (!rc && have_stat && S_ISREG(st.st_mode) && getenv("FIXTURE_STOP_AT_SYNC")) {
        struct stat active;
        if (!stat("daemon.log", &active) && active.st_dev == st.st_dev && active.st_ino == st.st_ino) {
            FILE *trace = fopen("synced-log", "a");
            if (!trace || fprintf(trace, "%llu %lld\n", (unsigned long long)st.st_ino, (long long)st.st_size) < 0 ||
                fclose(trace))
                abort();
        }
    }
    boundary(dir ? "after-dir-sync" : "after-sync");
    return rc;
}
int __real_rename(const char *src, const char *dest);
int __wrap_rename(const char *src, const char *dest)
{
    boundary("before-rename");
    /* A partition with room for one snapshot only: the rename into
       volatile.first fails (adv3 D4). */
    if (getenv("FIXTURE_FAIL_FIRST") && !strcmp(dest, "volatile.first")) {
        errno = ENOSPC;
        return -1;
    }
    int rc = __real_rename(src, dest);
    boundary("after-rename");
    return rc;
}
static int fail_row_write; /* ENOSPC in the rows fixture */
ssize_t __real_write(int fd, const void *buf, size_t n);
ssize_t __wrap_write(int fd, const void *buf, size_t n)
{
    if (fail_row_write == 2 && n > 1) {
        fail_row_write = 0;
        return __real_write(fd, buf, n - 1); /* all but the terminating newline */
    }
    if (fail_row_write) {
        errno = ENOSPC;
        return -1;
    }
    /* The stock logger still writing a segment while it is copied (adv4 E1). */
    const char *grow = getenv("FIXTURE_GROW");
    static int grown;
    if (grow && !grown && n >= 4 && !memcmp(buf, "\x09\x09\x09\x09", 4)) { /* while copying it */
        grown = 1;
        int g = open(grow, O_WRONLY | O_APPEND);
        if (g >= 0) {
            (void)__real_write(g, "more", 4);
            close(g);
        }
    }
    /* A keeper killed after its first archive write (adv5 codex-b 2). */
    if (getenv("FIXTURE_DIE_COPYING") && n >= 4 && !memcmp(buf, "\x0a\x0a\x0a\x0a", 4)) {
        (void)__real_write(fd, buf, n);
        raise(SIGKILL);
    }
    if (cut && !strcmp(cut, "partial")) {
        (void)__real_write(fd, buf, n / 2);
        raise(SIGKILL);
    }
    return __real_write(fd, buf, n);
}
/* The keeper's free-space look (FIXTURE_FREE_KIB: what the partition has free). */
int __real_statvfs(const char *path, struct statvfs *v);
int __wrap_statvfs(const char *path, struct statvfs *v)
{
    int rc = __real_statvfs(path, v);
    const char *free_kib = getenv("FIXTURE_FREE_KIB");
    if (!rc && free_kib) {
        v->f_frsize = 1024;
        v->f_bavail = strtoul(free_kib, NULL, 10);
    }
    return rc;
}
/* FIXTURE_DIAG: the kernel's answer to the sampler's exact inet_diag request (resources.c receiver_rxq)
   without a kernel, as a function of the clock: the 3.0 layout, inet_diag_msg (72 bytes) with the queue
   and an INET_DIAG_INFO attribute carrying struct tcp_info (104 bytes) when idiag_ext asks for it.
   "max" answers the largest values a car session can show (for the row length). Unset: the real calls. */
ssize_t __real_sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t len);
ssize_t __real_recv(int fd, void *buf, size_t n, int flags);
static unsigned char diag_reply[16 + 72 + 4 + 104 + 4 + 16];
static size_t diag_pending;
/* fx (the tcpstall and car modes set it per moment): the connection's TCP_INFO and state instead of the
   clock's pattern; diag_queries counts the sampler's lookups, fw_reads its driver_state reads */
static struct {
    int on;
    unsigned state, retransmits, backoff, options, unacked, dr, ar, total, timer, expires, wqueue, rmem;
    unsigned sacked, lost, retrans, last_sent, cwnd;
} fx;
static unsigned diag_queries, fw_reads;
static int direct_fw_files, direct_ps_samples;
/* the sampler's driver_state reads, counted where the coordinator asks for them (its worker makes the read) */
int __real_fwr_read_file(const char *path, char *buf, size_t cap);
int __wrap_fwr_read_file(const char *path, char *buf, size_t cap)
{
    if (strstr(path, "/driver_state"))
        fw_reads++;
    if (direct_fw_files)
        return read_text(path, buf, cap);
    return __real_fwr_read_file(path, buf, cap);
}
int __real_fwr_read_state(const char *path, char *buf, size_t cap);
int __wrap_fwr_read_state(const char *path, char *buf, size_t cap)
{
    if (strstr(path, "/driver_state"))
        fw_reads++;
    if (direct_fw_files || direct_ps_samples)
        return read_text(path, buf, cap);
    return __real_fwr_read_state(path, buf, cap);
}
/* Boot 87 worst-minute aggregate 14/9599/1653. Synthetic timing and WSH1 events from the review replay. */
static const unsigned replay_length[] = {1258, 1236, 1653, 1000, 1000, 1000, 1000,
                                         400, 400, 400, 63, 63, 63, 63};
static int diag_fd = -1; /* the sampler's inet_diag socket: only its answers are this fixture's */
/* FIXTURE_NL80211: the stock 3.0.35 nl80211 with the diagnostic wl12xx.ko's testmode, as fwread_test.c's peer
   answers it when every read succeeds (its comment names the formats): the family "nl80211" (id 0x1c) with its
   "mlme" group, and command 45 answered by nested TESTDATA child 3 of 576 bytes (command 10, status 1, the field's
   address and width) with the gate word clear. One socketpair stands for the worker's netlink socket. */
static int nl_fd = -1, nl_peer = -1;
int __real_socket(int family, int type, int protocol);
int __wrap_socket(int family, int type, int protocol)
{
    int sv[2];
    if (family != AF_NETLINK || protocol != 16 || !getenv("FIXTURE_NL80211"))
        return __real_socket(family, type, protocol);
    if (socketpair(AF_UNIX, SOCK_DGRAM | (type & SOCK_CLOEXEC), 0, sv))
        return -1;
    nl_fd = sv[0];
    nl_peer = sv[1];
    return sv[0];
}
int __real_bind(int fd, const struct sockaddr *a, socklen_t n);
int __wrap_bind(int fd, const struct sockaddr *a, socklen_t n)
{
    return nl_fd >= 0 && fd == nl_fd ? 0 : __real_bind(fd, a, n);
}
ssize_t __real_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *fl);
ssize_t __wrap_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *fl)
{
    if (nl_fd < 0 || fd != nl_fd)
        return __real_recvfrom(fd, buf, n, flags, from, fl);
    ssize_t got = __real_recvfrom(fd, buf, n, flags, NULL, NULL);
    if (from && fl && *fl >= sizeof(struct sockaddr_nl)) {
        struct sockaddr_nl k = {.nl_family = AF_NETLINK}; /* nl_pid 0: the kernel */
        memcpy(from, &k, sizeof k);
        *fl = sizeof k;
    }
    return got;
}
static void nl_p16(unsigned char *p, unsigned v) { p[0] = v & 255; p[1] = v >> 8 & 255; }
static void nl_p32(unsigned char *p, uint32_t v) { nl_p16(p, v & 0xffff); nl_p16(p + 2, v >> 16); }
static uint32_t nl_g32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static ssize_t nl80211(const unsigned char *q, size_t n)
{
    unsigned char out[640] = {0};
    size_t len = 0;
    uint32_t seq = nl_g32(q + 8);
    if (n >= 20 && (q[4] | q[5] << 8) == 0x10) { /* CTRL_CMD_GETFAMILY */
        nl_p16(out + 4, 0x10), nl_p32(out + 8, seq), out[16] = 1 /* NEWFAMILY */, out[17] = 2;
        nl_p16(out + 20, 6), nl_p16(out + 22, 1), nl_p16(out + 24, 0x1c);   /* CTRL_ATTR_FAMILY_ID */
        nl_p16(out + 28, 28), nl_p16(out + 30, 7 | 0x8000);                 /* CTRL_ATTR_MCAST_GROUPS */
        nl_p16(out + 32, 24), nl_p16(out + 34, 1);                          /* group 1 */
        nl_p16(out + 36, 9), nl_p16(out + 38, 1), memcpy(out + 40, "mlme", 5);
        nl_p16(out + 48, 8), nl_p16(out + 50, 2), nl_p32(out + 52, 3);
        len = 56;
    } else if (n == 48 && q[16] == 45) {
        unsigned sel = nl_g32(q + 44) - 0xf0;
        len = 20 + 4 + 4 + 576;
        nl_p16(out + 4, 0x1c), nl_p32(out + 8, seq), out[16] = 45;
        nl_p16(out + 20, 4 + 4 + 576), nl_p16(out + 22, 69 | 0x8000);
        nl_p16(out + 24, 4 + 576), nl_p16(out + 26, 3);
        nl_p16(out + 28, 10), nl_p16(out + 30, 1);
        nl_p32(out + 32, sel < FWR_FIELDS ? fwr_addr[sel] : 0), nl_p32(out + 36, sel < FWR_FIELDS ? fwr_width[sel] : 0);
        if (sel == 9) {
            /* Stock 7.3.10.0.142 AP (0x25cd0, 0x25ed4): in the first stall the old
               timer was cancelled. In the second it is live. The third has no allocation. */
            ++worker_time[1];
            nl_p16(out + 42, 100);
            out[40 + 10] = 1;
            out[40 + 16 + 3] = *worker_time < 1000020000;
            nl_p32(out + 40 + 28 + 3 * 4, 1);
        } else if (sel == 10) {
            /* AP 7.3.10.0.142, 0xe71e / 0xddf0. One registered peer, slot 3.
               PS-Poll can allow one frame while the cached PS bit stays set. */
            if (!getenv("FIXTURE_PERMIT"))
                abort();
            ++worker_time[2];
            nl_p32(out + 32, 0x20007b28);
            nl_p32(out + 36, 24);
            nl_p32(out + 40, getenv("FIXTURE_ALLOW") ? 8 : 0);
            nl_p32(out + 60, getenv("FIXTURE_TWO_PEERS") ? 10 : 8);
        }
    } else
        return (ssize_t)n; /* no answer */
    nl_p32(out, (uint32_t)len);
    return write(nl_peer, out, len) == (ssize_t)len ? (ssize_t)n : -1;
}
ssize_t __wrap_sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t len)
{
    if (nl_fd >= 0 && fd == nl_fd)
        return nl80211(buf, n);
    const char *mode = getenv("FIXTURE_DIAG");
    const unsigned char *q = buf;
    uint16_t type;
    if (!mode || n != 76 || (memcpy(&type, q + 4, 2), type != 18))
        return __real_sendto(fd, buf, n, flags, to, len);
    diag_queries++;
    diag_fd = fd;
    /* FIXTURE_DIAG_PEER: the one connection the kernel knows (the peer word as /proc/net/tcp prints it);
       FIXTURE_DIAG_FAIL: it is gone. Either way a miss is NLMSG_ERROR -ENOENT. */
    const char *peer = getenv("FIXTURE_DIAG_PEER");
    uint32_t dst;
    memcpy(&dst, q + 40, 4);
    if (getenv("FIXTURE_DIAG_FAIL") || (getenv("FIXTURE_ONE_DIAG_MISS") && now == 1000042100) ||
        (peer && dst != (uint32_t)strtoul(peer, NULL, 16))) {
        uint32_t len = 16 + 20;
        int32_t err = -ENOENT;
        uint16_t etype = 2;
        memset(diag_reply, 0, sizeof diag_reply);
        memcpy(diag_reply, &len, 4);
        memcpy(diag_reply + 4, &etype, 2);
        memcpy(diag_reply + 8, q + 8, 4);
        memcpy(diag_reply + 16, &err, 4);
        diag_pending = len;
        return (ssize_t)n;
    }
    int max = !strcmp(mode, "max"), car = !strcmp(mode, "car");
    uint32_t sec = (uint32_t)(now / 1000), info[26] = {0};
    /* INET_DIAG_INFO (idiag_ext bit 2) and INET_DIAG_MEMINFO (bit 1, the session-start window's lookup) */
    uint32_t total = 16 + 72 + (q[19] & 2 ? 4 + 104 : 0) + (q[19] & 1 ? 4 + 16 : 0), rq = max ? 9999999 : sec % 1000 * 10;
    memset(diag_reply, 0, sizeof diag_reply);
    memcpy(diag_reply, &total, 4);
    memcpy(diag_reply + 4, &type, 2);
    memcpy(diag_reply + 8, q + 8, 4); /* the request's sequence number */
    diag_reply[16] = AF_INET;
    /* the socket the kernel found, as 3.0's exact lookup answers: the established one (state 1) with the
       requested four-tuple; FIXTURE_DIAG_STATE=10 the listener (its own port and address, no peer), =6 a
       TIME_WAIT record of the tuple (adv14b2 codex L3) */
    const char *state = getenv("FIXTURE_DIAG_STATE");
    diag_reply[17] = state ? (unsigned char)atoi(state) : 1;
    if (state && atoi(state) == 10) {
        memcpy(diag_reply + 20, q + 20, 2);  /* idiag_sport */
        memcpy(diag_reply + 24, q + 24, 16); /* idiag_src */
    } else
        memcpy(diag_reply + 20, q + 20, 48); /* inet_diag_sockid */
    memcpy(diag_reply + 16 + 56, &rq, 4);
    uint16_t alen = 4 + 104, atype = 2;
    memcpy(diag_reply + 88, &alen, 2);
    memcpy(diag_reply + 90, &atype, 2);
    info[0] = (max ? 15u : sec % 2) << 16;                /* tcpi_retransmits, the third byte */
    info[2] = max ? 120000000 : 204000 + sec % 2 * 1000;  /* tcpi_rto, us */
    info[6] = max ? 9999 : sec % 4;                        /* tcpi_unacked */
    info[17] = max ? 120000000 : 30000 + sec % 3 * 1000;   /* tcpi_rtt, us */
    info[25] = max ? sec * 999 : sec / 3;                  /* tcpi_total_retrans */
    if (car) { /* a bad car minute: two stalls, the phone silent in its seconds 10-11 (a hold) and three
                  timeouts in its seconds 40-41 (a loss); otherwise data within the second */
        unsigned elapsed = (unsigned)((now - CAR_START_MS) / 1000);
        unsigned s = (elapsed + 5) % 60, retx = s == 40 || s == 41 ? s - 38 : 0;
        info[0] = 1 | retx << 16;
        info[1] = retx;
        info[13] = info[14] = s == 10 || s == 11 ? (s - 9) * 1000 : 0;
        info[25] = (elapsed + 5) / 60 * 5 + (s > 41 ? 3 : s > 40 ? 2 : s > 39 ? 1 : 0);
        if (getenv("FIXTURE_CENSUS")) {
            info[0] = 1;
            info[1] = 0;
            info[13] = info[14] = elapsed % 2 ? 1000 : 0;
        } else if (getenv("FIXTURE_CAP_CROSSING")) {
            /* Five three-second stalls consume ten reads. The sixth ends in the next minute. */
            int quiet = (elapsed < 50 && elapsed % 10 >= 3 && elapsed % 10 <= 5) ||
                        (elapsed >= 58 && elapsed <= 63);
            info[0] = 1;
            info[1] = 0;
            info[13] = info[14] = quiet ? 1000 : 0;
        } else if (getenv("FIXTURE_BOUNDARY_STALL")) {
            /* One end a second before each boundary, or a stall across the first boundary. */
            unsigned phase = elapsed % 60;
            int quiet = getenv("FIXTURE_STALL_DIP") ? elapsed >= 54 && elapsed < 66 :
                                                      phase >= 56 && phase < 59;
            info[0] = 1;
            info[1] = 0;
            info[13] = info[14] = quiet ? 1000 : 0;
        }
    }
    if (car && getenv("FIXTURE_BUSY_STALLS")) {
        unsigned elapsed = (unsigned)(now - CAR_START_MS), phase = elapsed % 60000;
        info[0] = 1;
        info[1] = info[13] = info[14] = 0;
        if (phase >= 4000) {
            unsigned i = phase / 4000 - 1, since = phase % 4000, ms = replay_length[i];
            if (since < ms) {
                info[0] |= 1 << 16;
                info[13] = info[14] = since;
                if (ms >= 1000) {
                    diag_reply[18] = 1;
                    uint32_t expires = ms + 70 - since, wqueue = 200;
                    memcpy(diag_reply + 16 + 52, &expires, 4);
                    memcpy(diag_reply + 16 + 60, &wqueue, 4);
                    info[6] = 2;
                }
            } else if (since - ms < 100)
                info[13] = info[14] = since - ms;
        }
    }
    if (fx.on) { /* struct tcp_info of 3.0: state, ca_state, retransmits, probes, backoff, options, ... */
        diag_reply[17] = (unsigned char)fx.state;
        /* Linux 3.0.35 inet_diag_msg: timer at 2, expires at 52, wqueue at 60.
           The stock-kernel VM returned type 1 with ms remaining, including
           an overdue jiffy represented as a large unsigned value. */
        diag_reply[18] = (unsigned char)fx.timer;
        memcpy(diag_reply + 16 + 52, &fx.expires, 4);
        memcpy(diag_reply + 16 + 60, &fx.wqueue, 4);
        info[0] = fx.state | fx.retransmits << 16;
        info[1] = fx.backoff | fx.options << 8;
        info[6] = fx.unacked;
        info[7] = fx.sacked;
        info[8] = fx.lost;
        info[9] = fx.retrans;
        info[11] = fx.last_sent;
        info[20] = fx.cwnd;
        info[13] = fx.dr;
        info[14] = fx.ar;
        info[25] = fx.total;
    }
    memcpy(diag_reply + 92, info, sizeof info);
    if (q[19] & 1) { /* struct inet_diag_meminfo after the tcp_info: rmem, wmem, fmem, tmem */
        unsigned char *m = diag_reply + 16 + 72 + (q[19] & 2 ? 4 + 104 : 0);
        uint16_t mlen = 4 + 16, mtype = 1;
        uint32_t mem[4] = {fx.on ? fx.rmem : 4096, 0, 0, 0};
        memcpy(m, &mlen, 2);
        memcpy(m + 2, &mtype, 2);
        memcpy(m + 4, mem, sizeof mem);
    }
    diag_pending = total;
    return (ssize_t)n;
}
ssize_t __wrap_recv(int fd, void *buf, size_t n, int flags)
{
    if (!getenv("FIXTURE_DIAG") || fd != diag_fd)
        return __real_recv(fd, buf, n, flags);
    if (!diag_pending || n < diag_pending) {
        errno = EAGAIN;
        return -1;
    }
    size_t got = diag_pending;
    memcpy(buf, diag_reply, got);
    diag_pending = 0;
    return (ssize_t)got;
}
/* The aap_service preload's video state (waa/aacfix/vidmon.c layout, the keys checked against the real
   preload by the aacfix gate) as a 30 fps session leaves it: written before each minute sample, and at
   the end; ten long arrival gaps and ten display gaps early in the session, written once. */
static void video_state(int last)
{
    static char text[4096];
    const char *dir = getenv("WAA_AAC_DIR");
    if (!dir)
        return;
    long long sec = now / 1000;
    int at = snprintf(text, sizeof text,
        "vidmon=1 pid=3733 resolved=1 pub=thread probe=1 vdrop=off sid=1 ended=%d starts=1 frames=%lld out=%lld bytes=%lld keys=%lld "
        "fails=0 frame_max=98765 gap100=123 gap250=45 gap500=6 gap_max=1234 gap_at=1000123456 out_gap100=234 "
        "out_gap250=56 out_gap500=7 out_max=2345 out_at=1000234567 first_ms=1000000500 last_ms=%lld sec=%lld",
        last, sec * 30, sec * 30, sec * 300000, sec / 2, (long long)now, sec);
    const char *names[] = {" fin=", " fout=", " kib=", " fmax="};
    unsigned values[] = {30, 30, 293, 41};
    for (unsigned k = 0; k < 4; k++) {
        at += snprintf(text + at, sizeof text - at, "%s", names[k]);
        for (unsigned i = 0; i < 64; i++)
            at += snprintf(text + at, sizeof text - at, "%s%u", i ? "," : "", values[k]);
    }
    at += snprintf(text + at, sizeof text - at, " worst=");
    for (unsigned i = 0; i < 10; i++)
        at += snprintf(text + at, sizeof text - at, "%s%lld/%u/48213/25/176/30/390/1/15000/33", i ? "," : "",
                       1000100000LL + i * 1000, 1234 - i);
    at += snprintf(text + at, sizeof text - at, " oworst=");
    for (unsigned i = 0; i < 10; i++)
        at += snprintf(text + at, sizeof text - at, "%s%lld/%u", i ? "," : "", 1000200000LL + i, 2345 - i);
    at += snprintf(text + at, sizeof text - at, " burst=%lld/%lld/31/1180/495/1000,0/0/0/0/0/0", sec / 60,
                   (long long)now - 30000);
    /* S123c: publish a completed nonzero histogram every minute, including the
       wide four-sample form. Without this the ten-hour fixture priced
       video_short at zero bytes: both the row-enabled and row-disabled runs
       passed with no row written at all. */
    if (!getenv("FIXTURE_NO_SHORT") && sec / 60 > 0) {
        long long base = (long long)(sec / 60 - 1) * 60000;
        at += snprintf(text + at, sizeof text - at,
                       " short=%lld/40/1/0/0/0/0/0/1:%lld/105,%lld/125,%lld/200,%lld/160",
                       sec / 60 - 1, base + 10105, base + 25125, base + 40200, base + 55160);
    }
    char path[512], tmp[520];
    snprintf(path, sizeof path, "%s/video", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (f && fprintf(f, "%s\n", text) > 0 && !fclose(f))
        rename(tmp, path);
}
/* The car's worst ordinary minute for the video rows: three new long arrival gaps (written the next
   minute, at most three) and display gaps, in a 25 fps session. */
static void car_video_state(int minute, int last)
{
    static char text[4096];
    const char *dir = getenv("WAA_AAC_DIR");
    long long clock_minute = now / 60000;
    /* Six 1 s holes per minute occupy one tenth of the stream. Cycle their
       phase over ten reads taken at the boundary: one reads the pre-hole state. */
    int quiet = !last && minute % 10 == 1;
    long long sec = now / 1000 - quiet;
    int at = snprintf(text, sizeof text,
        "vidmon=1 pid=3733 resolved=1 pub=thread probe=1 vdrop=off sid=%u ended=%d starts=1 frames=%lld out=%lld bytes=%lld keys=%lld "
        "fails=0 frame_max=131072 gap100=%d gap250=%d gap500=%d gap_max=1734 gap_at=%lld out_gap100=%d "
        "out_gap250=%d out_gap500=%d out_max=1802 out_at=%lld first_ms=%lld last_ms=%lld sec=%lld",
        review_sid, last, sec * 25, sec * 25 - 40, sec * 250000, sec / 2, 9 * minute, 6 * minute, 6 * minute,
        (long long)now - 9000, 9 * minute, 6 * minute, 6 * minute, (long long)now - 8900,
        review_start + 1500, sec * 1000, sec);
    const char *names[] = {" fin=", " fout=", " kib=", " fmax="};
    for (unsigned k = 0; k < 4; k++) {
        at += snprintf(text + at, sizeof text - at, "%s", names[k]);
        for (unsigned i = 0; i < 64; i++) {
            unsigned v[] = {i % 7 ? 27 : 9, i % 7 ? 26 : 8, i % 11 ? 247 : 1312, i % 13 ? 38 : 128};
            at += snprintf(text + at, sizeof text - at, "%s%u", i ? "," : "", v[k]);
        }
    }
    /* longest first: this minute's three (minute m's at 10, 25 and 40 s of it) and up to seven of the
       minutes before, written already */
    at += snprintf(text + at, sizeof text - at, " worst=");
    for (unsigned i = 0; i < 10 && minute - (int)i / 3 >= 1; i++) {
        long long t = (now - (last ? 42000 : 0)) - 60000LL * (i / 3) - 50000 + (i % 3) * 15000;
        at += snprintf(text + at, sizeof text - at, "%s%lld/%u/%u/%u/%u/%u/%u/%u/%d/%u", i ? "," : "", t, 1734 - i * 97,
                       48213 + i * 1111, 27 - i, 1176 + i * 13, 25 + i, 1390 + i * 7, i == 0, i == 0 ? 15000 : -1,
                       3021u);
    }
    at += snprintf(text + at, sizeof text - at, " oworst=");
    for (unsigned i = 0; i < 10; i++)
        at += snprintf(text + at, sizeof text - at, "%s%lld/%u", i ? "," : "", (long long)now - 49900 + i * 5000,
                       1802 - i * 60);
    at += snprintf(text + at, sizeof text - at, " burst=%lld/%lld/31/1180/495/1000,0/0/0/0/0/0", sec / 60,
                   (long long)now - 30000);
    at += snprintf(text + at, sizeof text - at, " lat=");
    if (!last && minute % 10 == 2)
        at += snprintf(text + at, sizeof text - at, "%lld/204/987/3021/4567/13/2/1491/1491,",
                       clock_minute - 2);
    unsigned pairs = last ? 1043 : 1490;
    at += snprintf(text + at, sizeof text - at, "%lld/204/987/3021/4567/13/1/%u/%u",
                   clock_minute - !last, pairs, pairs);
    for (unsigned i = 0; i < 64; i++)
        at += snprintf(text + at, sizeof text - at, "%s3022", i ? "," : " lnear=");
    /* Eligible short gaps in each of the last three complete minutes, at absolute
       boot-clock end times. A minute that began before this player record existed
       publishes no sample of it, and no sample from the future. Four samples and
       a padded wide histogram are the normal case (158 of 166 owner-recorded
       minutes had four); FIXTURE_SHORT_SAMPLES=3 prices the narrow, three-sample
       row too. FIXTURE_NO_SHORT reproduces the master daemon (no short= key). */
    if (!getenv("FIXTURE_NO_SHORT")) {
        int samples = getenv("FIXTURE_SHORT_SAMPLES") ? atoi(getenv("FIXTURE_SHORT_SAMPLES")) : 4;
        if (samples != 3) samples = 4;
        const int offs[] = {10105, 25125, 40200, 55160};
        const int dts[] = {105, 125, 200, 160};
        const int bin[] = {3, 5, 6, 7};
        for (int off = 2; off >= 0; off--) {
            long long m = clock_minute - off, base = m * 60000;
            if (m < CAR_START_MS / 60000 || m > sec / 60 || (m + 1) * 60000 <= review_start) continue;
            int used[4], n = 0;
            for (int k = 0; k < samples; k++)
                if (base + offs[k] - dts[k] >= review_start && base + offs[k] <= (long long)sec * 1000)
                    used[n++] = k;
            if (!n) continue;
            unsigned counts[8] = {0};
            if (samples == 4) counts[3] = 40; /* two base36 digits per bin in the wide form */
            for (int k = 0; k < n; k++)
                if (bin[used[k]] != 3 || samples != 4) counts[bin[used[k]]] = 1;
            at += snprintf(text + at, sizeof text - at, "%s%lld/",
                           strstr(text, " short=") ? ";" : " short=", m);
            for (int i = 0; i < 8; i++)
                at += snprintf(text + at, sizeof text - at, "%s%u", i ? "/" : "", counts[i]);
            at += snprintf(text + at, sizeof text - at, ":");
            for (int k = 0; k < n; k++)
                at += snprintf(text + at, sizeof text - at, "%s%lld/%d", k ? "," : "",
                               base + offs[used[k]], dts[used[k]]);
        }
    }
    if (getenv("FIXTURE_BUSY_STALLS")) {
        unsigned minute = (unsigned)(now - CAR_START_MS - 1) / 60000;
        for (unsigned i = 0; i < 7; i++) {
            unsigned ms = replay_length[i];
            at += snprintf(text + at, sizeof text - at, "%s%lld/%u", i ? "," : " pics=",
                           CAR_START_MS + minute * 60000 + 4000 * (i + 1) + ms + 50, ms + 80);
        }
    }
    if (getenv("FIXTURE_BOUNDARY_JOIN"))
        snprintf(text + at, sizeof text - at, "%s", now < 1000061050LL ?
                 " pics=1000059600/650" : " pics=1000059600/650,1000061050/1450");
    if (getenv("FIXTURE_STALL_PATH"))
        snprintf(text + at, sizeof text - at, " pics=1000010220/550,1000012040/1820,1000023550/3180,1000032550/2200");
    if (getenv("FIXTURE_TAIL_PIC") && now >= 1000066900LL)
        snprintf(text + at, sizeof text - at, " pics=1000066900/950");
    char path[512], tmp[520];
    snprintf(path, sizeof path, "%s/video", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (f && fprintf(f, "%s\n", text) > 0 && !fclose(f))
        rename(tmp, path);
}
/* A row of the car's length (cmu-20261123-f7c4 daemon.log, the v1.6.3 session): synthetic words, no content. */
static void car_row(const char *kind, int length)
{
    char row[400];
    int n = snprintf(row, sizeof row, "%s", kind);
    for (int i = 0; n < length - 14 && n < (int)sizeof row - 10; i++) /* "1000000000 " and the newline */
        n += snprintf(row + n, sizeof row - n, " f%d=%d", i % 10, 100 + i);
    note("%s", row);
}
/* WAA_PROC for the sample of minute m: $FIXTURE_PROC/<m> (test_storage.py writes the car's counters per
   minute there); this process is the daemon in each. */
static void car_proc(int m)
{
    static char path[512], self[600];
    snprintf(path, sizeof path, "%s/%d", getenv("FIXTURE_PROC"), m);
    snprintf(self, sizeof self, "%s/%d", path, (int)getpid());
    if (symlink("daemon", self)) {
        char target[sizeof "daemon"];
        if (errno != EEXIST || readlink(self, target, sizeof target) != sizeof "daemon" - 1 ||
            memcmp(target, "daemon", sizeof "daemon" - 1)) {
            fprintf(stderr, "car_proc: cannot install the daemon PID alias at %s\n", self);
            exit(1);
        }
    }
    setenv("WAA_PROC", path, 1);
}
static void car_wlan_counter(const char *name, long long value)
{
    char path[512];
    snprintf(path, sizeof path, "%s/statistics/%s", getenv("WAA_WLAN_SYS"), name);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%lld\n", value);
        fclose(f);
    }
}
/* WSH1, as checked against the assembled hooks in wl12xx_diag_test.py.
   Like the CMU's CONFIG_HZ=100, the timestamps wrap independently of the daemon clock. */
static void path_history(const char *dbg, unsigned t)
{
    int with_runs = getenv("FIXTURE_PEER_RUNS") != NULL;
    uint32_t w[435] = {0};
    memcpy(w, "WTR2", 4);
    memcpy(w + 33, "WSH1", 4);
    if (with_runs) memcpy(w + 418, "WSR1", 4);
    const uint32_t origin = 0xfffffc00u;
    w[2] = origin + t / 10;
    if (getenv("FIXTURE_LEGACY_DIAG")) w[3] = 3;
    const unsigned events[][7] = {
        /* ms, status serial, peer PS, oldest ticks, completion (1 good, 3 excessive), failed ACKs, WSR1 peak */
        {11000, 5, 1, 79, 0}, {11990, 0, 0, 0, 1},
        /* Same 640 ms bin straddles onset. The stronger failure is outside. */
        {20380, 0, 0, 0, 3, 12}, {20450, 0, 0, 0, 3, 7}, {21000, 9, 0, 58, 0}, {23400, 0, 0, 0, 1},
        {31100, 21, 0, 0, 1},
        /* A crowded boundary: only four detail ticks fit. The larger maximum
           follows the cap, so the recorded in-stall retry count is a lower bound. */
        {55900, 0, 0, 0, 1, 1}, {55910, 0, 0, 0, 1, 2}, {55920, 0, 0, 0, 1, 3},
        {55930, 0, 0, 0, 1, 4}, {55940, 0, 0, 0, 1, 6}, {56010, 0, 0, 0, 3, 12},
        /* Synthetic WSR1 runs as in wl12xx_diag_test.py. The first bin
           closes at the tick rollover between the 10 and 20 s reads. */
        {9700, 0, 0, 0, 3, 10, 1}, {20370, 0, 0, 0, 3, 10, 9},
        {25900, 0, 0, 0, 3, 10, 9}, {30730, 0, 0, 0, 3, 10, 3}
    };
    unsigned replay[42][7] = {{0}};
    const unsigned (*use)[7] = events;
    unsigned count = getenv("FIXTURE_EMPTY_HISTORY") ? 0 : sizeof events / sizeof *events;
    if (getenv("FIXTURE_BUSY_STALLS")) {
        use = replay;
        count = 0;
        unsigned m = t / 60000;
        for (unsigned minute = m ? m - 1 : m; minute <= m; minute++) {
            for (unsigned i = 0; i < 7; i++) {
                unsigned onset = minute * 60000 + (i + 1) * 4000;
                const unsigned samples[3][7] = {
                    {onset - 10, 5000 + minute * 7 + i, 1, 30, 0, 0},
                    {onset + 200, 0, 0, 0, 3, 7},
                    {onset + 700, 0, 0, 0, 1, 0}
                };
                memcpy(replay + count, samples, sizeof samples);
                count += 3;
            }
        }
    }
    for (unsigned i = 0; i < count; i++) {
        const unsigned *e = use[i];
        if ((!with_runs && e[6]) || t < e[0] || t - e[0] >= 19840) continue;
        uint32_t tick = origin + e[0] / 10;
        uint32_t *b = w + 34 + 12 * ((tick >> 6) % 32);
        b[0] = (tick >> 6) + 1;
        if (e[6]) {
            uint16_t peak = (e[6] << 8) | (tick & 63);
            memcpy((char *)(w + 419) + 2 * ((tick >> 6) % 32), &peak, sizeof peak);
        }
        if (e[1]) {
            b[4] = e[1]; b[5] = tick; b[6] = e[2]; b[7] = e[3];
        }
        if (e[4] == 1) b[1 + (tick >> 5 & 1)] |= 1u << (tick & 31);
        if (e[4]) {
            uint32_t result = (e[4] << 24) | (e[5] << 16) | (e[4] == 3 ? 3u << 8 : 0) | (tick & 63);
            if (result > b[3]) b[3] = result;
            if (e[5] || e[4] != 1)
                for (unsigned k = 8; k < 12; k++)
                    if (!b[k] || (b[k] & 63) == (tick & 63)) {
                        if (result > b[k]) b[k] = result;
                        break;
                    }
        }
    }
    char path[600];
    snprintf(path, sizeof path, "%s/ieee80211/phy0/wl12xx/txdiag_v2", dbg);
    FILE *f = fopen(path, "wb");
    size_t size = getenv("FIXTURE_LEGACY_DIAG") ? 132 : with_runs ? sizeof w : 1672;
    if (!f || fwrite(w, size, 1, f) != 1 || fclose(f)) abort();
}

/* The tcpstall mode's radio at moment t (ms since the session's start): a HELD stall 10.2-12.0 s (the
   firmware holds the phone in power save: its bit set, frames inside the firmware, no retransmission, no
   failed frame), a LOST one 20.4-23.5 s (retransmissions with backoff, frames failed after all retries, no
   power save), a silence 40-60 s (longer than the 15 s cap, Bluetooth sensed) and, with stopped, a silence
   from 66 s to the end. The car's files: wl12xx's driver_state (its format strings in the stock wl12xx.ko:
   "tx_allocated_pkts[%d] = %d", "tx_queue_count[%d] = %d", "flags = 0x%lx", "ap_fw_ps_map = 0x%x") and the
   station's mac80211 counters (debugfs_sta.c of 3.0: tx_retry_count, tx_retry_failed, inactive_ms). */
static void tcp_scenario(int64_t t, int stopped)
{
    const char *dbg = getenv("FIXTURE_DBG");
    int held = t >= 10200 && t < 12000, lost = t >= 20400 && t < 23500, quiet = t >= 40000 && t < 60000;
    int tail = stopped && t >= 66000;
    unsigned ps = 0, alloc = 0, hq = 0, flags = 0, retry = 1000, failed = 50, inactive = 30;
    fx.dr = fx.ar = 0;
    fx.unacked = 1;
    fx.retransmits = fx.backoff = 0;
    fx.sacked = fx.lost = fx.retrans = fx.last_sent = fx.cwnd = 0;
    fx.total = t >= 23500 ? 103 : 100;
    fx.rmem = 2048;
    /* the phone's frames the car received (rx_packets) and their duplicates (rx_duplicates): 30 a 100 ms while
       the phone sends, none while it is held or silent; in the lost stall a few, most of them duplicates */
    long long rx = 0, dup = 3;
    for (long long u = 0; u < t; u += 100)
        rx += (u >= 10200 && u < 12000) || (u >= 40000 && u < 60000) || (stopped && u >= 66000) ? 0 :
              u >= 20400 && u < 23500 ? (dup += 2, 3) : 30;
    if (held) {
        fx.dr = fx.ar = (unsigned)(t - 10200);
        fx.unacked = 2;
        ps = 8, alloc = 3, hq = 2, inactive = (unsigned)(t - 10200), retry = t >= 11500 ? 1001 : 1000;
        fx.rmem = 6000; /* the car holds what it received: rmem stays, nothing is read */
    } else if (lost) {
        fx.dr = fx.ar = (unsigned)(t - 20400);
        fx.unacked = 4;
        fx.retransmits = fx.backoff = t >= 21800 ? 3 : t >= 21000 ? 2 : t >= 20600 ? 1 : 0;
        fx.total = 100 + fx.retransmits;
        hq = 5, inactive = 40, retry = 1000 + (unsigned)(t - 20400) / 155, failed = 50 + (unsigned)(t - 20400) / 517;
    } else if (quiet || tail) {
        fx.dr = fx.ar = (unsigned)(t - (tail ? 66000 : 40000));
        ps = 8, alloc = 1, flags = 0x800, inactive = fx.dr;
    }
    if (getenv("FIXTURE_HOLD") && atoi(getenv("FIXTURE_HOLD"))) {
        if (lost) alloc = 4;
        if (quiet) alloc = 0;
        if (held && getenv("FIXTURE_NO_BACKLOG")) hq = 0;

        if (held && t > 11000 && getenv("FIXTURE_END_AT_READ"))
            fx.dr = fx.ar = t == 11100 ? 100 : 0; /* next poll backdates recovery to the read */
    }
    if (getenv("FIXTURE_STALL_PATH")) {
        path_history(dbg, (unsigned)t);
        fx.timer = held ? 4 : lost ? 1 : 0;
        fx.expires = held ? 70 : lost ? 42949663 : 0;
        fx.wqueue = lost ? 351 : 0;
        if (lost) {  /* Synthetic loss state. A retransmission is still outstanding. */
            fx.cwnd = 2;
            fx.lost = 3;
            fx.retrans = 1;
        }
        if (t >= 30400 && t < 32500) {
            fx.dr = (unsigned)(t - 30400);
            fx.ar = t >= 31200 ? 0 : fx.dr; /* even a duplicate ACK refreshes this age */
            fx.timer = t < 32300 ? 1 : 0;
            fx.expires = fx.timer ? (unsigned)(32300 - t) : 0;
            fx.unacked = fx.timer ? 2 : 0;
            fx.wqueue = fx.timer ? 200 : 0;
            if (t == 32200) {
                /* Stock 3.0.35 under QEMU, two local sockets, two segments
                   received out of order. Times and transition are synthetic. */
                fx.unacked = 10;
                fx.wqueue = 858;
                fx.sacked = 2;
                fx.lost = fx.retrans = fx.retransmits = 1;
                fx.last_sent = 30;
                fx.cwnd = 8;
            }
            fx.backoff = 1;
        }
    }
    if (getenv("FIXTURE_BOUNDARY_JOIN") && t >= 40000) {
        fx.dr = t >= 59000 && t < 61000 ? (unsigned)(t - 59000) : 0;
        fx.wqueue = t >= 59000 && t < 62000 ? 200 : 0;
    }
    if (t >= 23500)
        retry = 1020, failed = 56;
    char path[600];
    snprintf(path, sizeof path, "%s/ieee80211/phy0/wl12xx/driver_state", dbg);
    FILE *f = fopen(path, "w");
    if (f) {
        /* wl12xx.ko driver_state_read 0x15e88..0x15fec. For the same nine
           admissions, wl1271_tx_work_locked under emulation can run out of
           blocks (28 or 30 free initially) or IDs (seven still occupied). */
        if (getenv("FIXTURE_TX_POOL")) {
            int timer = t >= 31000 && t < 32500;
            int queued = held || lost || timer;
            if (queued) {
                alloc = 9;
                hq = lost && t >= 22000 ? 12 : 9;
                flags |= 0x80;
            }
            fprintf(f, "tx_blocks_available = %d\ntx_allocated_blocks = %d\n",
                    held ? 0 : lost ? 2 : timer ? 16 : 44, queued ? 28 : 0);
            if (!lost || t >= 21500) { /* first read lacks the ID count */
                unsigned frames = timer ? 16u : alloc;
                if (timer && t < 31500) frames = 17; /* invalid first sample */
                fprintf(f, "tx_frames_cnt = %u\n", frames);
            }
        } else
            fprintf(f, "tx_blocks_available = 100\ntx_allocated_blocks = 0\n");
        for (int i = 0; i < 4; i++)
            fprintf(f, "tx_allocated_pkts[%d] = %u\n", i, i == 1 ? alloc : 0);
        for (int i = 0; i < 4; i++)
            fprintf(f, "tx_queue_count[%d] = %u\n", i, i == (lost ? 0 : 1) ? hq : 0);
        fprintf(f, "flags = 0x%x\nap_fw_ps_map = 0x%x\nap_ps_map = 0x%x\nssid = FIXTURE-NETWORK-NAME\n", flags, ps,
                quiet ? 8u : 0u);
        fclose(f);
    }
    /* the chip's statistics (stock wl12xx.ko: DEBUGFS_FWSTATS_FILE "%u\n" under fw-statistics/, the driver's own
       retry_count and excessive_retries "%u\n" beside driver_state): exchange expiries (isr_pci_pm) grow 2 a second
       in the held stall's seconds (beacons that missed their budget). rx_fcs_err is CUMULATIVE on this image: the
       debugfs reader copies the chip's statistics word under wl->mutex and does not clear it (stock wl12xx.ko's
       rx_fcs_err_read -> wl1271_debugfs_update_stats; the car's wlfw fcs divided by rd rose 3.2k -> 90.6k). It grows
       7 a second here, so a row must report the change between reads, not what a read answered. The driver's
       retry_count and excessive_retries are its own cumulative counters and follow the station's. */
    if (!getenv("FIXTURE_NO_FWSTATS")) {
        snprintf(path, sizeof path, "%s/ieee80211/phy0/wl12xx/fw-statistics", dbg);
        mkdir(path, 0700);
        long long held_ms = t < 10200 ? 0 : t < 12000 ? t - 10200 : 1800;
        const char *fs[] = {"fw-statistics/isr_pci_pm", "fw-statistics/rx_fcs_err", "fw-statistics/event_tx_stuck",
                            "retry_count", "excessive_retries"};
        long long fcs = 7 * t / 1000;
        if (getenv("FIXTURE_FCS_CONSTANT"))
            fcs = 100; /* a constant counter: every delta must be zero, so a real delta cannot pass by chance */
        if (getenv("FIXTURE_FCS_RESET"))
            /* The dip at 35 s stays above the starting 5,000 and climbs again before the boundary. */
            fcs = t < 35000 ? 5000 + t / 2 : 6500 + (t - 35000) / 2;
        long long fv[] = {40 + held_ms / 500, fcs, 0, retry, failed};
        for (int i = 0; i < 5; i++) {
            snprintf(path, sizeof path, "%s/ieee80211/phy0/wl12xx/%s", dbg, fs[i]);
            if ((f = fopen(path, "w"))) {
                fprintf(f, "%lld\n", getenv("FIXTURE_SATURATE") ? t * 10000 : fv[i]);
                fclose(f);
            }
        }
    }
    /* wl12xx's interrupt line: 50 a second, none in the held stall (the cached power-save map goes stale there) */
    long long irqs = 7279 + 50 * (t < 10200 ? t : t < 12000 ? 10200 : t - 1800) / 1000;
    snprintf(path, sizeof path, "%s/interrupts", getenv("WAA_PROC"));
    if ((f = fopen(path, "w"))) {
        fprintf(f, "           CPU0       CPU1       \n 55:     113503          0       GIC  mmc0\n"
                   "378:   %8lld          0      GPIO  wl12xx\n", irqs);
        fclose(f);
    }
    const char *names[] = {"tx_retry_count", "tx_retry_failed", "inactive_ms", "rx_packets", "rx_duplicates"};
    unsigned values[] = {retry, failed, inactive, (unsigned)rx, (unsigned)dup};
    for (int i = 0; i < (getenv("FIXTURE_SWIN") ? 5 : 3); i++) {
        snprintf(path, sizeof path, "%s/ieee80211/phy0/netdev:wlan0/stations/7a:11:22:33:44:55/%s", dbg, names[i]);
        if ((f = fopen(path, "w"))) {
            fprintf(f, "%u\n", values[i]);
            fclose(f);
        }
    }
}
/* The simulated clock advances faster than the worker's real clock. Give
   each pass the same fresh worker budget the coordinator would use. */
/* The car session's debugfs counters, readable by the real readers (direct_fw_files): five- to six-digit
   cumulative values rising by thousands a minute (cmu-20261127-2SG8's wlfw fcs/rd grew 3.2k to 90.6k). */
static void car_fwstats(void)
{
    if (!getenv("FIXTURE_CAR_FWSTATS"))
        return;
    const char *dbg = getenv("FIXTURE_DBG");
    if (!dbg)
        dbg = getenv("WAA_DEBUGFS"); /* the car mode's debugfs root */
    if (!dbg)
        return;
    char path[600], text[32];
    long long sec = now % 100000000 / 1000; /* fixture clock starts at a large boot-relative value */
    long long v[5] = {12345 + sec * 37, 12656 + sec * 200, 12 + sec, 54321 + sec * 50, 6789 + sec * 11};
    if (getenv("FIXTURE_STALL_DIP") && sec >= 64)
        v[1] -= 1400; /* below the minute read at second 60 but above stall detection at 54 */
    static const char *const fs[] = {"fw-statistics/isr_pci_pm", "fw-statistics/rx_fcs_err",
                                     "fw-statistics/event_tx_stuck", "retry_count", "excessive_retries"};
    snprintf(path, sizeof path, "%s/ieee80211/phy0/wl12xx/fw-statistics", dbg);
    mkdir(path, 0700);
    for (unsigned i = 0; i < 5; i++) {
        snprintf(path, sizeof path, "%s/ieee80211/phy0/wl12xx/%s", dbg, fs[i]);
        if (getenv("FIXTURE_MISSING_BOUNDARY") && sec == 120) {
            unlink(path);
            continue;
        }
        FILE *f = fopen(path, "w");
        if (f) {
            snprintf(text, sizeof text, "%lld\n", v[i]);
            fputs(text, f);
            fclose(f);
        }
    }
}
/* The table is already populated in these accelerated scenarios. Finish its
   read before jumping the simulated clock; test_daemon.py drives a blocked read. */
static int finish_lookup(void)
{
    int found;
    while ((found = receiver_lookup_poll()) < 0)
        usleep(1000);
    return found;
}
static void fixture_link_tick(int64_t *until)
{
    finish_lookup();
    if (worker_time) {
        *worker_time = now;
        usleep(2500);
    }
    car_fwstats();
    if (getenv("FIXTURE_BUSY_STALLS"))
        path_history(getenv("WAA_DEBUGFS"), (unsigned)(now - CAR_START_MS));
    fwr_begin_pass(0);
    link_tick(until);
    if (worker_time && *until > now + 500)
        *until = now + 500; /* the worker's virtual sample steps in this fixture */
}

/* The coordinator's loop as main.c runs it: link_tick at each deadline it asks for, the scenario first. */
static void tcp_run(int64_t start, int64_t end, int stopped)
{
    while (now < start + end) {
        tcp_scenario(now - start, stopped);
        int64_t until = INT64_MAX;
        if (getenv("FIXTURE_SWIN"))
            swin_tick(&until); /* main.c's order: the window, then the link */
        fixture_link_tick(&until);
        if (until <= now)
            until = now + 1;
        now = until < start + end ? until : start + end;
    }
}
/* A wireless reconnect as the first drive wrote it (cmu-20261124 daemon.log, the newest boot: dial to
   activation at their lengths), its early stream sample 20 s later, `seconds` of the session with its minute
   samples, and its end without the AP's teardown (the AP stays up between reconnects). */
static void car_second(long long *rx)
{
    int64_t until = INT64_MAX;
    now += 1000;
    *rx += 400000;
    car_wlan_counter("rx_bytes", *rx);
    if (getenv("FIXTURE_SWIN"))
        swin_tick(&until); /* main.c's order: the window, then the link */
    fixture_link_tick(&until);
}
/* FIXTURE_SWIN_SPENT: the window's own allowance used up before the reconnect (storage.c log_window_grant) */
static void spend_window_allowance(void)
{
    if (!getenv("FIXTURE_SWIN_SPENT"))
        return;
    while (log_window_grant(1024)) {}
    while (log_window_grant(1)) {}
}
static void car_audio_rows(void)
{
    FILE *f = fopen(getenv("FIXTURE_CAR_AUDIO"), "r");
    if (!f) {
        perror("open car audio rows");
        exit(2);
    }
    char row[384];
    while (fgets(row, sizeof row, f)) {
        char *end = strchr(row, '\n');
        if (!end || (strncmp(row, "agap ", 5) && strncmp(row, "stream-aac", 10))) {
            fprintf(stderr, "invalid car audio row\n");
            exit(2);
        }
        *end = 0;
        note("%s", row);
    }
    fclose(f);
}

static void car_reconnect(int m, int seconds, long long *rx)
{
    static const struct { const char *kind; int length; } start[] = {
        {"bca", 63}, {"rfcomm", 95}, {"ap_cmd", 38}, {"ap_ready", 90}, {"arm_pending", 40}, {"shim=armed", 35},
        {"ap_cmd", 38}, {"first_frame_ms=1", 90}, {"wpp=WAITING_FOR_AP", 55}, {"wpp=START_SENT", 55},
        {"bca", 63}, {"bca", 63}, {"bca", 63}, {"bca", 63}, {"bca", 63}, {"credential_request", 45},
        {"credential_written", 45}, {"wpp=CREDENTIALS_SENT", 55}, {"wpp=PHONE_STATUS", 55},
        {"wpp=PHONE_STATUS", 55}, {"shim=starting", 35}, {"tcp_accepted", 37}, {"shim=active", 35},
        {"tcp_accepted", 58}, {"activation_fallback", 100}, {"projection_activated", 45}, {"tcp_tune", 30}};
    spend_window_allowance();
    int opened = 0;
    for (unsigned i = 0; i < sizeof start / sizeof *start; i++) {
        car_row(start[i].kind, start[i].length);
        if (getenv("FIXTURE_SWIN") && !opened && !strcmp(start[i].kind, "tcp_accepted"))
            swin_accept(now, opened = 1); /* main.c: the accept's window */
    }
    car_proc(m);
    ++review_sid;
    review_start = now;
    resource_sample("wireless", SAMPLE_ACTIVE);
    for (int second = 1; second <= seconds; second++) {
        car_second(rx);
        if (second == 20) { /* the early stream sample (main.c stream_early_sample) */
            car_row("stream-aac", 330);
            car_row("stream-aac2", 300);
            car_row("stream-aac3", 280);
            car_row("stream-repair", 120);
            car_row("stream_setup", 60);
            car_row("video_first", 60);
        }
        if (second % 60 == 0) {
            car_video_state(m, 0);
            car_proc(++m);
            resource_sample("wireless", SAMPLE_MINUTE);
            car_audio_rows();
            note("radio sta=1 sig=-83 txr=72.2 ina=40 mcs=7 sgi=1 noise=-92 rtt=3.835/29.013/92.478 rx=3/3");
        }
    }
    car_row("shim=idle", 35);
    car_row("shim_ended", 78);
    car_row("tcp_tune", 40);
    car_video_state(m, 1);
    car_proc(m + 1);
    if (getenv("FIXTURE_SWIN"))
        swin_end(); /* main.c finish */
    link_end_reason("disconnected");
    resource_sample("wireless", SAMPLE_END);
    car_row("stream", 300);
    car_row("stream-aac", 330);
    car_row("stream-aac2", 340);
    car_row("stream-aac3", 300);
    car_row("stream-repair", 120);
    car_row("vwin", 90);
    car_row("finish", 182);
    car_row("bca", 63);
    car_row("rfcomm_down", 95);
}
static const char *fixture_boot(void)
{
    const char *boot = getenv("FIXTURE_BOOT");
    return boot ? boot : "11111111-2222-3333-4444-555555555555";
}
static int fixture_pcm(const char *state)
{
    FILE *f = fopen("proc/asound/card1/pcm0c/sub0/hw_params", "w");
    if (!f)
        return 1;
    int written = fputs(state, f);
    return fclose(f) || written < 0;
}

static void fixture_hfp_tick(int64_t at)
{
    int64_t until = INT64_MAX;
    now = at;
    link_tick(&until);
}

static int hfp_after_boundary(const char *scenario)
{
    int call = !strcmp(scenario, "call");
    int64_t start = now;
    resource_sample("wireless", SAMPLE_ACTIVE);
    for (int i = 1; i <= 60; i++)
        fixture_hfp_tick(start + i * 1000);
    /* The PCM opens between the last tick and the minute read. */
    int at_boundary = !strcmp(scenario, "boundary");
    if (at_boundary && fixture_pcm("access: MMAP_INTERLEAVED\n"))
        return 1;
    now = start + 60006;
    resource_sample("wireless", SAMPLE_MINUTE);
    if (at_boundary)
        return 0;

    /* A 1.3 s call straddles only the tick that runs 2 ms after its deadline.
       The idle variant delays subsequent ticks by another 5 ms. */
    now = start + 60500;
    if (call && fixture_pcm("access: MMAP_INTERLEAVED\n"))
        return 1;
    fixture_hfp_tick(start + 61002);
    now = start + 61800;
    if (call && fixture_pcm("closed\n"))
        return 1;
    for (int i = 62; i < 120; i++)
        fixture_hfp_tick(start + i * 1000 + (call ? 4 : 9));
    now = start + 120006;
    resource_sample("wireless", SAMPLE_MINUTE);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    if (getenv("FIXTURE_NL80211")) {
        fixture_pid = getpid();
        worker_time = mmap(NULL, 3 * sizeof *worker_time, PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (worker_time == MAP_FAILED)
            return 2;
        *worker_time = now;
    }
    if (!strcmp(argv[1], "hfp-after-boundary"))
        return hfp_after_boundary(argv[2]);
    if (!strcmp(argv[1], "input-credit")) {
        video_sample("wireless", SAMPLE_ACTIVE);
        now += 60000;
        /* Key rows spend the writer's credit, including its reserve. */
        for (int i = 0; i < 150; i++)
            note("finish reason=fill%0330d", i);
        video_sample("wireless", SAMPLE_MINUTE);
        now += 180000;
        video_sample("wireless", SAMPLE_MINUTE);
        return 0;
    }
    if (!strcmp(argv[1], "retention")) {
        /* The accelerated ten-hour writer test supplies readable files on
           every simulated pass. Worker delays have their own fwread tests. */
        direct_fw_files = 1;
        note("first_session_row");
        /* The stock Bluetooth manager's services as a car session has them (bus.c passes them on). */
        bca_state(1, 3);
        bca_state(2, 3);
        bca_state(4, 0);
        bca_state(6, 3);
        bca_state(16, 3);
        resource_sample("wireless", SAMPLE_ACTIVE);
        for (int minute = 0; minute < 600; minute++) {
            for (int second = 0; second < 60; second++) {
                int64_t until = INT64_MAX;
                now += 1000;
                fixture_link_tick(&until);
            }
            video_state(0);
            resource_sample("wireless", SAMPLE_MINUTE);
            /* The radio probe's row as test_daemon.py's car fixture makes it
               (test_wireless_link_rows); the probe itself runs from main.c. */
            note("radio sta=1 sig=-45 txr=65.0 ina=304 mcs=7 sgi=1 noise=-92 rtt=1.234/62.345/203.456 rx=3/3");
        }
        video_state(1);
        resource_sample("wireless", SAMPLE_END);
        note("last_session_row");
        return 0;
    }
    if (!strcmp(argv[1], "car")) {
        now = CAR_START_MS;
        direct_fw_files = 1;
        /* A car session of argv[2] minutes with the car's row mix (the v1.6.3 session of cmu-20261123-f7c4:
           per minute 10 task, 7 irq, 6 memory and 3 cpu rows; its event rows at their lengths) and every
           row of this build, the worst ordinary minute for the event rows: three long video gaps a minute. */
        int minutes = atoi(argv[2]);
        long long rx = 12733;
        note("first_session_row");
        if (getenv("FIXTURE_AP_CHECKPOINT"))
            note_checkpoint("%s", getenv("FIXTURE_AP_CHECKPOINT"));
        /* the self-test rows at their widest (test_storage.test_no_row_can_be_cut: 93 and 63 bytes) */
        car_row("stream_selftest", 93);
        car_row("stream_selftest_result", 63);
        car_row("projection_activated", 45);
        bca_state(1, 3);
        bca_state(2, 3);
        bca_state(4, 3);
        bca_state(6, 3);
        bca_state(16, 3);
        car_proc(0);
        car_wlan_counter("rx_bytes", rx);
        car_fwstats();
        if (getenv("FIXTURE_BUSY_STALLS"))
            path_history(getenv("WAA_DEBUGFS"), 0);
        resource_sample("wireless", SAMPLE_ACTIVE);
        for (int minute = 1; minute <= minutes; minute++) {
            for (int second = 0; second < 60; second++) {
                int64_t until = INT64_MAX;
                now += 1000;
                rx += 400000 + (second % 9) * 70000;
                car_wlan_counter("rx_bytes", rx);
                if (getenv("FIXTURE_BUSY_STALLS")) {
                    int64_t target = now;
                    for (now = target - 900; now < target; now += 100) {
                        until = INT64_MAX;
                        fixture_link_tick(&until);
                    }
                    until = INT64_MAX;
                }
                fixture_link_tick(&until);
                if (second == 20 || second == 50) /* the stock segments' keeper: receipt rows */
                    note_receipt("oem_keep why=tick kept=log_0003.tar.gz:46463 skipped=none kept_bytes=46463 "
                                 "total_bytes=580221 files=8");
            }
            if (minute == 2) {
                bca_state(4, 0);
                car_wlan_counter("rx_dropped", 12734);
            }
            if (minute == 3)
                unlink("wlan/statistics/tx_dropped");
            if (minute % 10 == 2) /* the stock Bluetooth policy drops and restores profiles (7 rows) */
                for (int i = 0; i < 7; i++)
                    car_row("bca", 63);
            /* Input activity in nine clock minutes of the 38-minute OLD drive.
               Its 137-send sampler minute contained 15 starts. Use synthetic timings. */
            if (minute % 4 == 0) {
                char path[512];
                snprintf(path, sizeof path, "%s/inputs", getenv("WAA_AAC_DIR"));
                FILE *f = fopen(path, "w");
                if (!f) return 1;
                fprintf(f, "input1 3733\n%lld -1 -1 0 0 1000 1000\n"
                           "%lld 206 211 16 16 245 241\n%lld 81 85 40 40 150 148\n",
                        (long long)now - 49000, (long long)now - 31000, (long long)now - 18000);
                for (int i = 0; i < 12; i++)
                    fprintf(f, "%lld 54 58 22 22 150 152\n", (long long)now - 16000 + 1000 * i);
                if (fclose(f)) return 1;
                snprintf(path, sizeof path, "%s/vwin", getenv("WAA_AAC_DIR"));
                f = fopen(path, "w");
                if (!f) return 1;
                fputs("window=8 pid=3733\n", f);
                if (fclose(f)) return 1;
            }
            car_video_state(minute, 0);
            car_proc(minute);
            resource_sample("wireless", SAMPLE_MINUTE);
            car_audio_rows();
            /* The probe's row at the car's length with tonight's noise field. */
            note("radio sta=1 sig=-83 txr=72.2 ina=40 mcs=7 sgi=1 noise=-92 rtt=3.835/29.013/92.478 rx=3/3");
            if (minute == 1 && getenv("FIXTURE_AP_SNAPSHOT"))
                note("%s", getenv("FIXTURE_AP_SNAPSHOT"));
        }
        /* The end as the car wrote it (daemon.log lines 854-903 of that session, at their lengths), with
           this build's stream rows before the session's end, 42 s after the last minute. */
        /* FIXTURE_SHORT_END: the session ends within the driver's 1 s statistics copy of its minute row,
           so the end wlfw has no fresh read and must print -, never a snapshot subtracted from itself. */
        if (!getenv("FIXTURE_SHORT_END"))
            for (int second = 0; second < 42; second++) {
                int64_t until = INT64_MAX;
                now += 1000;
                fixture_link_tick(&until);
            }
        /* One more Bluetooth status row, as a slightly busier drive sends it. */
        if (getenv("FIXTURE_EXTRA_BCA"))
            car_row("bca", 63);
        car_row("ap", 51);
        car_row("shim=idle", 35);
        car_row("shim_ended", 78); /* with this build's quiet_ms= tcp= */
        car_video_state(minutes, 1);
        car_proc(minutes + 1);
        link_end_reason("disconnected"); /* main.c finish */
        resource_sample("wireless", SAMPLE_END);
        note("stream mode=stock xml=derived media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=stock "
             "why=stock-start misses=0 aac_bytes=0 pcm_bytes=47185920 audio_ms=1795000 gap200=12 gap1000=1 "
             "gap_max=1312 gap_at=1001234567 push_wait=0 wait_run=0");
        note("stream-repair media_player=pcm slot_moved=0 reactivated=0 armed=1 offer=stock first=pcm defaulted=0 "
             "asc=-");
        /* the preload's key row and the verdict/lowered events at their widest (93/95/80/202 bytes) */
        car_row("stream-aac", 202);
        car_row("stream_verdict", 95);
        car_row("stream_lowered", 80);
        car_row("finish", 182);
        for (int i = 0; i < 7; i++)
            car_row("bca", 63);
        car_row("ap_cmd", 38);
        car_row("ap", 44);
        car_row("ap sta_summary", 128);
        car_row("ap teardown", 112);
        car_row("ap teardown_kernel", 60);
        car_row("ap", 36);
        car_row("ap_worker_exit", 30);
        car_row("rfcomm_down", 95);
        if (getenv("FIXTURE_RECONNECT")) {
            /* the first drive's reconnects (cmu-20261124: an end, a session of 58 s 8 s later, another 8 s
               after it): two ends and two starts within two minutes after a long session */
            for (int second = 0; second < 8; second++)
                car_second(&rx);
            car_reconnect(minutes + 2, 58, &rx);
            /* The second reconnect a second early is an ordinary drive-to-drive variation. */
            for (int second = 0; second < (getenv("FIXTURE_SEVEN_SECONDS") ? 7 : 8); second++)
                car_second(&rx);
            car_reconnect(minutes + 4, 190, &rx);
        }
        if (getenv("FIXTURE_SWIN"))
            swin_exit(); /* main.c: the daemon's exit writes what is still queued */
        note("last_session_row");
        return 0;
    }
    if (!strcmp(argv[1], "select-state")) {
        /* the receiver's connection, then answers that describe the listener or a TIME_WAIT record of the
           tuple: misses, three of them drop it until the minute */
        static const char *plan[] = {"ok", "listen", "tw", "listen", "ok", NULL};
        resource_sample("wireless", SAMPLE_ACTIVE);
        for (unsigned i = 0; plan[i]; i++) {
            if (!strcmp(plan[i], "ok"))
                unsetenv("FIXTURE_DIAG_STATE");
            else
                setenv("FIXTURE_DIAG_STATE", !strcmp(plan[i], "tw") ? "6" : "10", 1);
            int64_t until = INT64_MAX;
            now += 1000;
            fixture_link_tick(&until);
            const char *c = strstr(video_gap_context(now), " rxq=");
            printf("%s %s\n", plan[i], c ? strrchr(c, '/') + 1 : "none");
        }
        return 0;
    }
    if (!strcmp(argv[1], "select")) {
        /* The receiver's connection among two established ones on its port, then answers missing for 2 s,
           for 3 s, and a new connection found at the minute: one line a second, the newest queue sample. */
        static const char *plan[] = {"ok", "ok", "ok", "gone", "gone", "ok", "gone", "gone", "gone", "ok", "ok",
                                     "minute", "ok", NULL};
        resource_sample("wireless", SAMPLE_ACTIVE);
        for (unsigned i = 0; plan[i]; i++) {
            if (!strcmp(plan[i], "minute")) {
                char path[512];
                snprintf(path, sizeof path, "%s/net/tcp", getenv("WAA_PROC"));
                FILE *f = fopen(path, "w");
                if (!f)
                    return 3;
                fputs("  sl  local_address rem_address   st tx_queue rx_queue\n"
                      "   1: 0135A8C0:14A8 6535A8C0:C351 01 00000000:00000000 00:00000000 00000000 0 0 9 1\n", f);
                fclose(f);
                setenv("FIXTURE_DIAG_PEER", "6535A8C0", 1);
                resource_sample("wireless", SAMPLE_MINUTE);
                printf("minute\n");
                continue;
            }
            if (!strcmp(plan[i], "gone"))
                setenv("FIXTURE_DIAG_FAIL", "1", 1);
            else
                unsetenv("FIXTURE_DIAG_FAIL");
            int64_t until = INT64_MAX;
            now += 1000;
            fixture_link_tick(&until);
            const char *c = strstr(video_gap_context(now), " rxq=");
            printf("%s %s\n", plan[i], c ? strrchr(c, '/') + 1 : "none");
        }
        return 0;
    }
    if (!strcmp(argv[1], "idle")) {
        /* F5: the /proc/stat lines of argv[2] (separated by '|', one per second) and, after each second,
           the gap context of that very second on stdout. */
        char path[600];
        snprintf(path, sizeof path, "%s/stat", getenv("WAA_PROC"));
        resource_sample("wireless", SAMPLE_ACTIVE);
        for (char *save, *line = strtok_r(argv[2], "|", &save); line; line = strtok_r(NULL, "|", &save)) {
            FILE *f = fopen(path, "w");
            if (!f)
                return 1;
            fprintf(f, "cpu  0 0 0 0 0 0 0 0 0 0\n%s\n", line);
            fclose(f);
            int64_t until = INT64_MAX;
            now += 1000;
            fixture_link_tick(&until);
            printf("[%s]\n", video_gap_context(now));
        }
        return 0;
    }
    if (!strcmp(argv[1], "worstidle")) {
        /* C6: seventy seconds with a per-second /proc/stat (10 % busy on each CPU), then a video minute
           whose second argv[2] (0..63 of the state's window) had 3 frames: its video_worst row. */
        char path[600];
        snprintf(path, sizeof path, "%s/stat", getenv("WAA_PROC"));
        long long rx = 1000;
        car_wlan_counter("rx_bytes", rx);
        resource_sample("wireless", SAMPLE_ACTIVE);
        for (int k = 1; k <= 70; k++) {
            FILE *f = fopen(path, "w");
            if (!f)
                return 1;
            fprintf(f, "cpu  0 0 0 0 0 0 0 0 0 0\ncpu0 %d 0 0 %d 0 0 0 0 0 0\ncpu1 %d 0 0 %d 0 0 0 0 0 0\n",
                    10 * k, 90 * k, 10 * k, 90 * k);
            fclose(f);
            int64_t until = INT64_MAX;
            now += 1000;
            rx += k * 100LL * 125;
            car_wlan_counter("rx_bytes", rx);
            fixture_link_tick(&until);
        }
        static char text[4096];
        int at = snprintf(text, sizeof text, "vidmon=1 pid=3733 pub=thread probe=1 vdrop=off sid=1 ended=0 starts=1 frames=1 "
                          "out=1 bytes=1 keys=1 fails=0 frame_max=1 gap100=1 gap250=1 gap500=1 gap_max=1 gap_at=1 "
                          "out_gap100=0 out_gap250=0 out_gap500=0 out_max=0 out_at=0 first_ms=%lld last_ms=%lld sec=%lld",
                          (long long)now - 70000, (long long)now, (long long)now / 1000);
        const char *names[] = {" fin=", " fout=", " kib=", " fmax="};
        int low = atoi(argv[2]);
        for (unsigned k = 0; k < 4; k++) {
            at += snprintf(text + at, sizeof text - at, "%s", names[k]);
            for (int i = 0; i < 64; i++)
                at += snprintf(text + at, sizeof text - at, "%s%d", i ? "," : "", k < 2 && i == low ? 3 : 25);
        }
        snprintf(text + at, sizeof text - at, " worst=- oworst=- burst=0/0/0/0/0/0,0/0/0/0/0/0\n");
        FILE *f = fopen("aac/video", "w");
        if (!f || fputs(text, f) < 0 || fclose(f))
            return 3;
        now += 1000;
        resource_sample("wireless", SAMPLE_MINUTE);
        return 0;
    }
    if (!strcmp(argv[1], "context")) {
        direct_ps_samples = 1; /* keep the input timestamp on the synthetic session clock */
        /* Seventy seconds of a session's per-second samples (wlan0 rx k*100 kbit/s in second k, the
           FIXTURE_DIAG answers), then the video state's gaps (argv[2]: the worst= list, at times relative to
           the session's start) written at the minute sample and the end. */
        int max = !strcmp(getenv("FIXTURE_DIAG"), "max");
        long long rx = 1000, start = now;
        car_wlan_counter("rx_bytes", rx);
        resource_sample("wireless", SAMPLE_ACTIVE);
        for (int k = 1; k <= 70; k++) {
            int64_t until = INT64_MAX;
            now += 1000;
            rx += max ? 99999LL * 125 : k * 100LL * 125;
            car_wlan_counter("rx_bytes", rx);
            fixture_link_tick(&until);
        }
        static char worst[2048], text[4096];
        int at = 0;
        for (char *save, *g = strtok_r(argv[2], ",", &save); g; g = strtok_r(NULL, ",", &save)) {
            char *rest;
            long long t = strtoll(g, &rest, 10);
            at += snprintf(worst + at, sizeof worst - at, "%s%lld%s", at ? "," : "", start + t, rest);
        }
        at = snprintf(text, sizeof text, "vidmon=1 pid=3733 pub=thread probe=1 vdrop=off sid=%d ended=0 starts=1 frames=1 out=1 bytes=1 "
                      "keys=1 fails=0 frame_max=1 gap100=1 gap250=1 gap500=1 gap_max=1 gap_at=1 out_gap100=0 "
                      "out_gap250=0 out_gap500=0 out_max=0 out_at=0 first_ms=1 last_ms=1 sec=%lld",
                      max ? 99999 : 1, (long long)now / 1000);
        const char *names[] = {" fin=", " fout=", " kib=", " fmax="};
        for (unsigned k = 0; k < 4; k++) {
            at += snprintf(text + at, sizeof text - at, "%s", names[k]);
            for (unsigned i = 0; i < 64; i++)
                at += snprintf(text + at, sizeof text - at, "%s25", i ? "," : "");
        }
        snprintf(text + at, sizeof text - at, " worst=%s oworst=- burst=0/0/0/0/0/0,0/0/0/0/0/0\n", worst);
        FILE *f = fopen("aac/video", "w");
        if (!f || fputs(text, f) < 0 || fclose(f))
            return 3;
        now += 1000;
        resource_sample("wireless", SAMPLE_MINUTE);
        const char *variant = getenv("FIXTURE_CONTEXT");
        if (variant && !strcmp(variant, "long")) {
            /* 80 more seconds (the ring moves past the early gaps), the credit spent before the next minute
               (its gap rows refused), then five quiet minutes and the end (adv14b2 codex L1) */
            for (int k = 0; k < 80; k++) {
                int64_t until = INT64_MAX;
                now += 1000;
                rx += 12500;
                car_wlan_counter("rx_bytes", rx);
                fixture_link_tick(&until);
            }
            for (int i = 0; i < 300; i++)
                note("radio fill=%d", i);
            resource_sample("wireless", SAMPLE_MINUTE);
            now += 300000;
        }
        if (variant && !strcmp(variant, "worsening")) {
            /* six more minutes, each with ten new gaps longer than the minute before's (the preload's ten
               longest are replaced every minute), all inside the ring at their first minute sample
               (adv14c codex C1, Fable F2) */
            for (int m = 1; m <= 6; m++) {
                for (int k = 0; k < 60; k++) {
                    int64_t until = INT64_MAX;
                    now += 1000;
                    rx += 12500;
                    car_wlan_counter("rx_bytes", rx);
                    fixture_link_tick(&until);
                }
                char *w = strstr(text, " worst=");
                if (!w)
                    return 4;
                int n = (int)(w - text) + snprintf(w, sizeof text - (size_t)(w - text), " worst=");
                for (int i = 0; i < 10; i++)
                    n += snprintf(text + n, sizeof text - (size_t)n, "%s%lld/%d/48213/27/1176/25/1390/1/15000",
                                  i ? "," : "", (long long)now - 55000 + i * 5000, 1000 * (m + 1) + 100 - i);
                snprintf(text + n, sizeof text - (size_t)n, " oworst=- burst=0/0/0/0/0/0,0/0/0/0/0/0\n");
                f = fopen("aac/video", "w");
                if (!f || fputs(text, f) < 0 || fclose(f))
                    return 3;
                resource_sample("wireless", SAMPLE_MINUTE);
            }
            now += 1000;
        }
        resource_sample("wireless", SAMPLE_END);
        if (variant && !strcmp(variant, "wired")) {
            /* a wired session right after: the same gaps in its own record get no wireless figures (L2) */
            resource_sample("wired", SAMPLE_ACTIVE);
            char *sid = strstr(text, " sid=");
            if (!sid)
                return 4;
            sid[5] = '7';
            f = fopen("aac/video", "w");
            if (!f || fputs(text, f) < 0 || fclose(f))
                return 3;
            now += 1000;
            resource_sample("wired", SAMPLE_END);
        }
        return 0;
    }
    if (!strcmp(argv[1], "tcpstall")) {
        /* The capture clock jumps to its next event as fast as possible.
           Supply the scheduled periodic samples on that clock. Stall reads
           and diagnostic fields still go to the real worker. */
        direct_ps_samples = 1;
        /* A wireless session of 70 s through tcp_scenario (argv[2]: "disconnected" or "stopped": the end's
           reason, and the stopped one in a silence), the sampler's lookups and driver_state reads printed
           at moments around each stall, the end's fields, then the minute and end rows in daemon.log. */
        int stopped = !strcmp(argv[2], "stopped");
        fx.on = 1;
        fx.state = 1;
        if (getenv("FIXTURE_SWIN")) { /* main.c: the accept opens the window 600 ms before the activation */
            tcp_scenario(0, stopped);
            swin_accept(now, 1);
            for (int64_t open = now; now < open + 600;) {
                int64_t until = open + 600;
                swin_tick(&until);
                now = until;
            }
        }
        int64_t start = now;
        review_start = start;
        tcp_scenario(0, stopped);
        resource_sample("wireless", SAMPLE_ACTIVE);
        static const int64_t marks[] = {500, 9500, 10500, 12500, 20500, 23999, 40500, 56500, 59500};
        for (unsigned i = 0; i < sizeof marks / sizeof *marks; i++) {
            tcp_run(start, marks[i], stopped);
            printf("t=%lld q=%u fw=%u\n", (long long)marks[i], diag_queries, fw_reads);
        }
        tcp_run(start, getenv("FIXTURE_BOUNDARY_JOIN") ? 61001 : 61000, stopped);
        if (getenv("FIXTURE_STALL_PATH") || getenv("FIXTURE_BOUNDARY_JOIN")) car_video_state(1, 0);
        resource_sample("wireless", SAMPLE_MINUTE);
        if (getenv("FIXTURE_STOP_AT_SYNC")) {
            puts("who=[minute sync]");
            return log_sync() != 0;
        }
        tcp_run(start, 69900, stopped);
        if (getenv("FIXTURE_HOLD") && worker_time[1] != atoi(getenv("FIXTURE_HOLD"))) {
            fprintf(stderr, "expected %s hold reads, got %lld\n", getenv("FIXTURE_HOLD"), (long long)worker_time[1]);
            return 2;
        }
        if (getenv("FIXTURE_PERMIT") && worker_time[2] != atoi(getenv("FIXTURE_PERMIT"))) {
            fprintf(stderr, "expected %s PS reads, got %lld\n", getenv("FIXTURE_PERMIT"), (long long)worker_time[2]);
            return 2;
        }
        if (getenv("FIXTURE_BOUNDARY_JOIN") || getenv("FIXTURE_TAIL_PIC")) car_video_state(1, 0);
        now = start + 70000;
        tcp_scenario(70000, stopped);
        if (!stopped) { /* the phone's FIN: the car's side in CLOSE_WAIT, 1.5 s after the last data */
            fx.state = 8;
            fx.dr = 1500;
        }
        char who[128];
        link_end_fields(who, sizeof who);
        printf("who=[%s]\n", who);
        if (getenv("FIXTURE_SWIN"))
            swin_end(); /* main.c: shim_ended before finish */
        link_end_reason(stopped ? "session-stopped" : "disconnected");
        resource_sample("wireless", SAMPLE_END);
        printf("t=70000 q=%u fw=%u\n", diag_queries, fw_reads);
        for (int64_t end = now + 5000; getenv("FIXTURE_SWIN") && now < end;) { /* the queued rows, one a pass */
            int64_t until = now + 1000;
            swin_tick(&until);
            now = until;
        }
        return 0;
    }
    if (!strcmp(argv[1], "diag")) {
        /* The sampler's receive queue from this host's real kernel: a loopback
           connection on the receiver port with 1234 bytes the server has not read,
           found once in /proc/net/tcp (WAA_PROC=/proc) and then asked for by inet_diag. */
        int l = socket(AF_INET, SOCK_STREAM, 0), one = 1;
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(RECEIVER_PORT)};
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (l < 0 || setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) ||
            bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 1))
            return 3;
        int c = socket(AF_INET, SOCK_STREAM, 0);
        if (c < 0 || connect(c, (struct sockaddr *)&a, sizeof a))
            return 4;
        int srv = accept(l, NULL, NULL);
        static char data[1234];
        if (srv < 0 || send(c, data, sizeof data, 0) != (ssize_t)sizeof data)
            return 5;
        usleep(200000);
        swin_find();
        int found = finish_lookup();
        long rxq = receiver_rxq();
        const struct tcp_now *t = receiver_tcp();
        /* TCP_INFO in the same answer: RTO is never 0 on a live connection (at least 200 ms) */
        printf("found=%d rxq=%ld info=%d\n", found, rxq, t->valid && t->rto_us >= 200000 && t->unacked == 0);
        return 0;
    }
    if (!strcmp(argv[1], "swinbench")) {
        /* The session-start window's cost as this binary spends it (swin_cost.py; run_arm.sh under qemu-arm):
           a session with the station's counter files under WAA_PROC's debugfs and the socket lookup answered by
           FIXTURE_DIAG, one window of 600 samples, then its own swin_end row (cpu sum/max, wall max). */
        fx.on = 1;
        fx.state = 1;
        fx.rmem = 2048;
        swin_accept(now, 1); /* the accept's one lookup of the connection, then the activation 600 ms later */
        finish_lookup();
        for (int64_t open = now; now < open + SWIN_MS + 100;) {
            int64_t until = now + 1000;
            if (now - open == 600)
                resource_sample("wireless", SAMPLE_ACTIVE);
            swin_tick(&until);
            now = until;
        }
        swin_exit();
        return 0;
    }
    if (!strcmp(argv[1], "burst")) {
        for (int i = 0; i < 120000; i++) {
            now += 100;
            note("rfcomm source=signal device=7 status=0 redial_interval_ms=%d", i);
        }
        return 0;
    }
    if (!strcmp(argv[1], "stall")) {
        /* The minute sync stalls argv[2] ms, then a quick one; a resources row after each. */
        setenv("FIXTURE_SLOW_SYNC_MS", argv[2], 1);
        note("row_before_sync");
        if (log_sync())
            return 3;
        setenv("FIXTURE_SLOW_SYNC_MS", "20", 1);
        if (log_sync())
            return 3;
        unsetenv("FIXTURE_SLOW_SYNC_MS");
        resource_point("first");
        resource_point("second");
        return 0;
    }
    if (!strcmp(argv[1], "irq-windows")) {
        for (int i = 0; i <= 7; i++) {
            car_proc(i);
            if (i) now += i == 7 ? 1000 : 60000;
            resource_sample("wired", i == 0 ? SAMPLE_ACTIVE : i == 7 ? SAMPLE_END : SAMPLE_MINUTE);
        }
        return 0;
    }
    if (!strcmp(argv[1], "temp")) { /* a wireless session's active, minute and end samples, then an AP point */
        resource_sample("wireless", SAMPLE_ACTIVE);
        now += 60000;
        resource_sample("wireless", SAMPLE_MINUTE);
        now += 30000;
        resource_sample("wireless", SAMPLE_END);
        resource_point("exit");
        return 0;
    }
    if (!strcmp(argv[1], "stall-two")) {
        /* One 70 ms sync stall, then a wired and a wireless minute sample in the same minute, then each
           again with no stall (hy4 F8: the first row of the minute took the other's figure). */
        note("row_before_sync");
        setenv("FIXTURE_SLOW_SYNC_MS", "70", 1);
        if (log_sync())
            return 3;
        unsetenv("FIXTURE_SLOW_SYNC_MS");
        resource_sample("wired", SAMPLE_MINUTE);
        resource_sample("wireless", SAMPLE_MINUTE);
        now += 60000;
        resource_sample("wired", SAMPLE_MINUTE);
        resource_sample("wireless", SAMPLE_MINUTE);
        return 0;
    }
    if (!strcmp(argv[1], "priority")) {
        /* At one instant: a minute's detail rows more than the credit holds, then the event rows of a
           session end (a gap, the stream row); then a quiet minute and one more row. */
        for (int i = 0; i < 400; i++) /* about 40 KB: more than the 33 KiB burst */
            note_detail("task transport=wireless n=10 ticks=aap_service:180/106,jciAAPA:73/107,row:%d", i);
        note("video_gap sid=1 at=999998500 ms=1734 size=48213 before=27/1176 after=25/1390 key=1 "
             "quiet=15000 kbps=5933/120/4200 rxq=0/0/2900");
        note("stream mode=stock xml=derived media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=stock");
        now += 60000;
        note("finish reason=disconnected");
        return 0;
    }
    if (!strcmp(argv[1], "memstep")) {
        /* $FIXTURE_PROC/0..2: a session's start, a minute whose detail rows the spent credit refuses, a
           minute five minutes later with the same RSS (adv14b2 codex L4, Fable F4) */
        car_proc(0);
        resource_sample("wireless", SAMPLE_ACTIVE);
        now += 60000;
        for (int i = 0; i < 200; i++)
            note("radio fill=%d", i);
        car_proc(1);
        resource_sample("wireless", SAMPLE_MINUTE);
        now += 300000;
        car_proc(2);
        resource_sample("wireless", SAMPLE_MINUTE);
        return 0;
    }
    if (!strcmp(argv[1], "kinds")) { /* stdin: one row message per line -> "key" or "event" */
        static char line[1024];
        while (fgets(line, sizeof line, stdin))
            printf("%s\n", log_key_row(line) ? "key" : "event");
        return 0;
    }
    if (!strcmp(argv[1], "rows")) { /* "+<ms>" advances the clock. "!written" reports the last write;
                                       "!final <end>" uses the finish/exit result, as in main.c. */
        static char line[4096];
        int written = 1, end_written = 1;
        while (fgets(line, sizeof line, stdin)) {
            line[strcspn(line, "\n")] = 0;
            if (line[0] == '+')
                now += atoll(line + 1);
            else if (!strcmp(line, "!no-space"))
                fail_row_write = 1;
            else if (!strcmp(line, "!short-write"))
                fail_row_write = 2;
            else if (!strcmp(line, "!space"))
                fail_row_write = 0;
            else if (!strcmp(line, "!written"))
                printf("%d\n", written);
            else if (!strncmp(line, "!dns ", 5)) {
                char row[sizeof line + 32];
                snprintf(row, sizeof row, "%lld %s\n", (long long)now, line + 5);
                written = netdiag_write(row);
            } else if (!strncmp(line, "!final ", 7)) /* main.c: after the finish or exit row */
                log_final(line + 7, end_written);
            else if (!strncmp(line, "!keeper ", 8)) {
                pid_t pid = fork();
                if (!pid) {
                    note_receipt("%s", line + 8);
                    _exit(0);
                }
                int status;
                if (pid < 0 || waitpid(pid, &status, 0) != pid || status)
                    return 1;
            } else if (!strncmp(line, "oem_keep", 8))
                note_receipt("%s", line);
            else if (!strcmp(line, "!stall_final"))
                written = log_stall_overflow(4294967295U, 4294967295U, 1);
            else if (!strncmp(line, "!enddetail ", 11)) {
                log_detail_key(1);
                written = note_detail("%s", line + 11);
                log_detail_key(0);
            } else if (!strncmp(line, "!detail ", 8))
                written = note_detail("%s", line + 8);
            else if (!strncmp(line, "ap_checkpoint ", 14))
                written = note_checkpoint("%s", line);
            else if (!strncmp(line, "stall_path ", 11))
                written = note_stall_path("%s", line);
            else if (!strncmp(line, "short_path ", 11)) {
                /* The real measurement writer with an explicit gap minute, so a test can drive
                   its refusals at a fixed clock (no refill) and see the one-per-minute receipt. */
                char *end;
                long long minute = strtoll(line + 11, &end, 10);
                written = note_measurement(minute, "%s", end + (*end == ' '));
            } else if (!strcmp(line, "!short_final"))
                written = log_short_overflow(1);
            else {
                written = note("%s", line);
                if (!strncmp(line, "finish ", 7) || !strncmp(line, "exit ", 5))
                    end_written = written;
            }
        }
        return 0;
    }
    if (!strcmp(argv[1], "burst-keep")) { /* the credit spent at one instant, then a look */
        for (int i = 0; i < 1000; i++) /* rfcomm is a key row: past the 33 KiB burst and the 8 KiB borrow */
            note("rfcomm source=signal device=7 status=0 redial_interval_ms=%d", i);
        return keep_oem_archives(argv[2], fixture_boot());
    }
    if (!strcmp(argv[1], "filter")) { /* stdin lines -> kept, masked lines on stdout */
        static char line[65536], out[70000];
        while (fgets(line, sizeof line, stdin)) {
            line[strcspn(line, "\n")] = 0;
            int kept = oem_filter(line, out, sizeof out);
            if (kept)
                printf("%d %s\n", kept, out);
        }
        return 0;
    }
    if (!strcmp(argv[1], "words")) { /* the zone table's keep words */
        const char *zone, *word;
        int nocase;
        for (unsigned i = 0; (word = oem_keep_word(i, &zone, &nocase)); i++)
            printf("%s\t%d\t%s\n", zone, nocase, word);
        return 0;
    }
    if (!strcmp(argv[1], "credentials")) {
        char ssid[33], key[64];
        return credentials(ssid, key) ? 1 : printf("%s %s\n", ssid, key) < 0;
    }
    if (!strcmp(argv[1], "keep")) /* one look (the keeper child's or the guard's) */
        return keep_oem_archives(argv[2], fixture_boot());
    if (!strcmp(argv[1], "reclaim")) {
        reclaim_exported_log();
        return 0;
    }
    cut = getenv("CUT");
    if (!strcmp(argv[1], "row")) { /* one admitted row, killable at CUT */
        note("%s", argv[2]);
        return 0;
    }
    if (!strcmp(argv[1], "rotate"))
        return snapshot_start(argv[2]) != 0;
    /* "first:EVENT": the caller's decision that this is a charged or
       unrecoverable failure (main.c finish/stop_offers, adv3 D1). */
    const char *event = argv[2];
    if (!strncmp(event, "first:", 6)) {
        snapshot_first_next();
        event += 6;
    }
    int rc = snapshot_save("fixture-boot", event, "Mazda-AA-12345678",
                           "0123456789abcdef0123456789abcdef", 0) != 0;
    const char *look = oem_keep_requested(); /* a trigger asks the coordinator for a look */
    if (look)
        printf("look=%s\n", look);
    return rc;
}
