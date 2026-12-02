/* place.c: the AP start chain's CPU placement row (one per AP start).
 *
 * At the worker's fork the coordinator takes one snapshot (its own ticks and
 * TASKSTATS delay, its allowed CPUs, /proc/stat's cpu0/cpu1 lines, the clock).
 * When the daemon accepts the worker's ready marker - or when the start fails
 * or times out - it reads every member of the chain again and writes one row:
 *
 *   ap_cpu win_ms=<launch-to-row window> d=<mask>/<cpu_ms>/<wait_ms>
 *       w=<mask>/<cpu+kid_ms>/<wait_ms> h=<mask>/<cpu_ms>/<wait_ms>
 *       c=<mask>/<cpu_ms>/<wait_ms> g=<mask>/<cpu_ms>/<wait_ms>|late
 *       busy0=<pct> busy1=<pct>
 *
 * d is the coordinator, w the worker shell (its reaped short-lived children
 * are summed into cpu through the parent's cumulative child accounting,
 * cutime+cstime), h hostapd, c the DHCP child, g the native guard. The members
 * are born inside the window, so their TASKSTATS totals are their whole life;
 * the coordinator is older and uses begin-to-end differences. A member that
 * died without a record keeps its inherited mask (nothing re-pins this chain)
 * with unknown values (<mask>/-/-); one with no live journalled identity -
 * the guard starts after the ready publication and can lose that race - is
 * "late". busyN is the whole-machine busy share of core N over the window
 * (100 x (sum - idle - iowait) / sum from /proc/stat deltas).
 *
 * The waits come from the kernel's TASKSTATS delay accounting over generic
 * netlink. /proc/<pid>/schedstat does not exist on the stock 3.0.35 kernel
 * (confirmed in the system VM, codex-20261126/s135), TASKSTATS v8 answers
 * per-thread and per-group GETs (also confirmed; exit records through a
 * registered per-CPU listener work too but are not used: the listener cost
 * about 0.4 ms of CPU per task exit on every exiting task of the registered
 * CPUs in the same guest, too much to add to a contended boot). The reply
 * blob is parsed at fixed offsets because the ARM toolchain's 2.6-era
 * linux/taskstats.h lacks the later fields; the offsets were verified against
 * the stock kernel (cpu_delay_total at 24, cpu_run_total at 64).
 *
 * If the mechanism is unavailable at runtime the row degrades to
 * "ap_cpu unavailable why=<step>" and nothing else changes. The members are
 * live kernel tasks of this boot, so /proc is read directly, not through the
 * WAA_PROC fixture tree. No name, address or credential appears in the row. */
#define _GNU_SOURCE
#include "daemon.h"
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>

/* Offsets into the kernel's struct taskstats (fixed ABI; see the comment
 * above). The first 80 bytes cover the delay-accounting fields this row uses. */
enum { TS_OFF_DELAY = 24, TS_MIN = 80 };
/* The taskstats versions the fixed offsets are known right for: the delay
 * fields sit before every later extension and the struct has grown
 * append-only from version 1 through 8, the stock kernel's version (verified
 * against it in the system VM, codex-20261126/s135). Unknown later versions
 * are refused rather than decoded on trust. */
enum { TS_VERSION_MAX = 8 };
/* One deadline per edge for ALL of the edge's netlink requests together (the
 * begin's family lookup and first GET, the end's member GETs). On the first
 * timeout or error the edge stops querying and the mechanism is off for the
 * rest of this daemon life. The clock is CLOCK_MONOTONIC_RAW: real time even
 * when the coordinator's journal clock is driven. */
enum { EDGE_BEGIN_MS = 20, EDGE_END_MS = 30 };
/* The ARM toolchain's 2.6-era headers predate this clock ID, which the
 * kernel supports (the fixture makes the same substitution for CLOCK_BOOTTIME). */
#ifndef CLOCK_MONOTONIC_RAW
#define CLOCK_MONOTONIC_RAW 4
#endif
#ifndef TASKSTATS_CMD_GET
#define TASKSTATS_CMD_GET 1
#endif
#ifndef TASKSTATS_CMD_ATTR_TGID
#define TASKSTATS_CMD_ATTR_TGID 2
#endif
#ifndef TASKSTATS_TYPE_AGGR_TGID
#define TASKSTATS_TYPE_STATS 3
#define TASKSTATS_TYPE_AGGR_TGID 5
#endif
#ifndef CTRL_CMD_GETFAMILY
#define CTRL_CMD_GETFAMILY 3
#endif
#ifndef CTRL_ATTR_FAMILY_NAME
#define CTRL_ATTR_FAMILY_NAME 2
#endif
#ifndef CTRL_ATTR_FAMILY_ID
#define CTRL_ATTR_FAMILY_ID 1
#endif
#ifndef GENL_ID_CTRL
#define GENL_ID_CTRL 0x10
#endif

/* /proc/<pid>/stat fields this row reads: utime stime cutime cstime born. */
enum { STAT_UT = 0, STAT_ST, STAT_CUT, STAT_CST, STAT_BORN, STAT_FIELDS };

static struct {
    int active;                     /* a chain is being measured */
    int64_t begin_ms;               /* the fork moment */
    unsigned long long self[STAT_FIELDS]; /* own ticks at begin */
    unsigned long long delay_begin; /* own TASKSTATS cpu delay at begin, ns */
    unsigned long long stat[2][8];  /* /proc/stat cpu0/cpu1 at begin */
    unsigned inherited;             /* own mask at begin: what children get */
    int fd, family, seq;            /* the TASKSTATS socket, -1 when unusable */
    const char *why;                /* first failing step, NULL when usable */
    int self_ok, stat_ok;           /* the begin's own reads are valid */
    int64_t edge_deadline;          /* this edge's deadline, CLOCK_MONOTONIC_RAW ms */
    int edge_failed;                /* this edge stopped querying */
    int dead;                       /* no TASKSTATS for the rest of this daemon life */
    const char *dead_why;           /* the failure that turned the source off */
    int reported;                   /* this start's row was written already */
    int snap;                       /* the end snapshot was taken */
} place = {.fd = -1}; /* zero otherwise: the begin's close guard would close fd 0 */

static long long ticks_to_ms(unsigned long long ticks)
{
    return (long long)(ticks * 1000 / (unsigned long long)sysconf(_SC_CLK_TCK));
}

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* An edge failure stops this edge's remaining queries and turns the wait
 * source off for the rest of the daemon life: later starts write the
 * unavailable row without any netlink traffic. */
static int ts_fail(const char *word)
{
    place.edge_failed = 1;
    place.dead = 1;
    if (!place.dead_why)
        place.dead_why = word;
    return -1;
}

/* Drain answers that arrived between the edges: a late reply must never be
 * decoded as the next request's answer. */
static void ts_drain(void)
{
    char bit;
    while (recv(place.fd, &bit, 1, MSG_DONTWAIT) > 0) {}
}

/* One validated request-reply round inside the current edge's deadline. The
 * socket is nonblocking (no blocking sendto, no receive timeout). The
 * deadline bounds the WAIT, not the round: the reply already queued in the
 * socket is read and validated first, however late it was queued (the
 * coordinator can stop mid-edge and run again past the deadline); only the
 * wait for an answer that is not yet there is bounded by the edge's
 * deadline, so a silent source costs at most that one wait. Every reply is
 * validated before it is decoded: netlink length, no truncation (MSG_TRUNC),
 * the expected generic netlink family, nlmsg_seq equal to the request's, and
 * - once the caller knows the payload shape - the attribute shapes and the
 * taskstats version. Anything else fails the edge, never becomes data. */
static int ts_round(int expect_family, int cmd, int at, const void *value, size_t len,
                    void *reply, size_t cap)
{
    if (place.edge_failed || place.fd < 0)
        return -1;
    char msg[128] = {0};
    struct nlmsghdr *h = (void *)msg;
    struct genlmsghdr *g = (void *)(msg + NLMSG_HDRLEN);
    struct nlattr *attr = (void *)(msg + NLMSG_HDRLEN + GENL_HDRLEN);
    struct sockaddr_nl dest = {.nl_family = AF_NETLINK};
    g->cmd = cmd;
    g->version = 1;
    attr->nla_type = at;
    attr->nla_len = NLA_HDRLEN + len;
    memcpy((char *)attr + NLA_HDRLEN, value, len);
    h->nlmsg_type = place.family;
    h->nlmsg_len = NLMSG_HDRLEN + GENL_HDRLEN + NLA_ALIGN(attr->nla_len);
    h->nlmsg_flags = NLM_F_REQUEST;
    h->nlmsg_seq = ++place.seq;
    int seq = place.seq;
    ssize_t sent;
    do
        sent = sendto(place.fd, msg, h->nlmsg_len, MSG_DONTWAIT, (void *)&dest, sizeof dest);
    while (sent < 0 && errno == EINTR);
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        /* The send is covered by the same deadline: wait for socket room. */
        struct pollfd room = {.fd = place.fd, .events = POLLOUT, .revents = 0};
        int64_t left = place.edge_deadline - mono_ms();
        if (left <= 0 || poll(&room, 1, left) <= 0)
            return ts_fail("get");
        do
            sent = sendto(place.fd, msg, h->nlmsg_len, MSG_DONTWAIT, (void *)&dest, sizeof dest);
        while (sent < 0 && errno == EINTR);
    }
    if (sent < 0)
        return ts_fail("get");
    for (;;) {
        struct iovec iov = {.iov_base = reply, .iov_len = cap};
        struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1};
        ssize_t n;
        do
            n = recvmsg(place.fd, &mh, MSG_DONTWAIT);
        while (n < 0 && errno == EINTR);
        if (n >= 0) {
            struct nlmsghdr *rh = reply;
            if (n < (ssize_t)NLMSG_HDRLEN || (mh.msg_flags & MSG_TRUNC) ||
                rh->nlmsg_len < NLMSG_HDRLEN || rh->nlmsg_len > (size_t)n)
                return ts_fail("get");
            if (rh->nlmsg_type == NLMSG_ERROR) {
                struct nlmsgerr *err = (void *)NLMSG_DATA(rh);
                if (rh->nlmsg_len < NLMSG_LENGTH(sizeof *err) || !err->error)
                    return ts_fail("get");
                errno = -err->error;
                return ts_fail("get");
            }
            if (rh->nlmsg_seq != (uint32_t)seq)
                return ts_fail("get");
            if (rh->nlmsg_type != expect_family)
                return ts_fail("get");
            return n;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return ts_fail("get");
        /* Nothing queued: the one wait the deadline bounds. left shrinks with
         * the edge, so no iteration polls past it, and each iteration either
         * reads a datagram or polls once - no spin. */
        int64_t left = place.edge_deadline - mono_ms();
        if (left <= 0)
            return ts_fail("get");
        struct pollfd wait = {.fd = place.fd, .events = POLLIN, .revents = 0};
        int rc = poll(&wait, 1, left);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0)
            return ts_fail("get");
    }
}

static const void *ts_field(const void *ptr, int len, int type, size_t minimum)
{
    const struct nlattr *a = ptr;
    while (len >= (int)sizeof *a && a->nla_len >= NLA_HDRLEN && a->nla_len <= len) {
        if ((a->nla_type & 0x3fff) == type && a->nla_len >= NLA_HDRLEN + minimum)
            return (const char *)a + NLA_HDRLEN;
        int step = NLA_ALIGN(a->nla_len);
        len -= step;
        a = (const void *)((const char *)a + step);
    }
    return NULL;
}

/* The thread group's summed cpu_delay_total (ns); -1 when the kernel did not
 * answer a validated reply. */
static int ts_delay(long long tgid, unsigned long long *out)
{
    char buf[2048];
    uint32_t key = (uint32_t)tgid;
    int n = ts_round(place.family, TASKSTATS_CMD_GET, TASKSTATS_CMD_ATTR_TGID, &key, sizeof key,
                     buf, sizeof buf);
    int off = NLMSG_HDRLEN + GENL_HDRLEN;
    if (n <= off)
        return -1;
    /* The reply nests the asked-for identity and the stats inside the
     * AGGR_TGID aggregate (kernel taskstats.c mk_reply): [TGID u32][STATS]. */
    const char *body = ts_field(buf + off, n - off, TASKSTATS_TYPE_AGGR_TGID, NLA_HDRLEN);
    if (!body)
        return ts_fail("get");
    const struct nlattr *all = (const void *)((const char *)body - NLA_HDRLEN);
    const char *named_attr = ts_field(body, all->nla_len - NLA_HDRLEN, TASKSTATS_CMD_ATTR_TGID, 4);
    if (!named_attr)
        return ts_fail("get");
    uint32_t named;
    memcpy(&named, named_attr, 4);
    if (named != key)
        return ts_fail("get");
    const char *s = ts_field(body, all->nla_len - NLA_HDRLEN, TASKSTATS_TYPE_STATS, TS_MIN);
    if (!s)
        return ts_fail("get");
    unsigned short version;
    memcpy(&version, s, 2);
    if (!version || version > TS_VERSION_MAX)
        return ts_fail("get");
    memcpy(out, s + TS_OFF_DELAY, 8);
    return 0;
}

/* /proc/<pid>/stat's utime, stime, cutime, cstime and start ticks (clock ticks). */
static int proc_stat(long long pid, unsigned long long out[STAT_FIELDS])
{
    char path[64], buf[1024];
    if (snprintf(path, sizeof path, "/proc/%lld/stat", pid) >= (int)sizeof path)
        return -1;
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    int ok = fgets(buf, sizeof buf, f) == buf;
    fclose(f);
    if (!ok)
        return -1;
    const char *pos = strrchr(buf, ')');
    if (!pos || strncmp(pos, ") ", 2))
        return -1;
    pos += 2;
    memset(out, 0, STAT_FIELDS * sizeof *out);
    for (int field = 3; field <= 22; field++) {
        if (!pos)
            return -1;
        if (field >= 14 && field <= 17)
            out[field - 14] = strtoull(pos, NULL, 10);
        else if (field == 22)
            out[STAT_BORN] = strtoull(pos, NULL, 10);
        pos = strchr(pos, ' ');
        if (pos)
            pos++;
    }
    return out[STAT_BORN] ? 0 : -1;
}

/* The allowed CPUs of a live task, low 32 bits (the CMU has two cores). */
static int proc_mask(long long pid, unsigned *mask)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    if (pid <= 0 || pid > INT_MAX || sched_getaffinity((pid_t)pid, sizeof set, &set))
        return -1;
    unsigned long long all = 0;
    for (int cpu = 0; cpu < 32; cpu++)
        if (CPU_ISSET(cpu, &set))
            all |= 1u << cpu;
    *mask = (unsigned)all;
    return 0;
}

/* /proc/stat's cpu0/cpu1 tick rows (user nice system idle iowait irq softirq steal). */
static int proc_busy(unsigned long long out[2][8])
{
    memset(out, 0, 2 * 8 * sizeof **out);
    FILE *f = fopen("/proc/stat", "r");
    if (!f)
        return -1;
    char line[256];
    int have = 0;
    while (fgets(line, sizeof line, f)) {
        int cpu = !strncmp(line, "cpu0 ", 5) ? 0 : !strncmp(line, "cpu1 ", 5) ? 1 : -1;
        if (cpu < 0)
            continue;
        int n = sscanf(line + 5, "%llu %llu %llu %llu %llu %llu %llu %llu", &out[cpu][0], &out[cpu][1],
                       &out[cpu][2], &out[cpu][3], &out[cpu][4], &out[cpu][5], &out[cpu][6], &out[cpu][7]);
        if (n >= 5)
            have |= 1 << cpu;
    }
    fclose(f);
    return have == 3 ? 0 : -1;
}

/* "<pid> <born>\n" as the worker journals hostapd and the DHCP child and the
 * guard journals itself; the identity must still be live. */
static int child_identity(const char *leaf, long long *pid, unsigned long long *born)
{
    char path[512], line[64], tail;
    if (snprintf(path, sizeof path, "%s/%s", setting("WAA_AP_RUN", "/var/run/waa-ap"), leaf) >=
            (int)sizeof path ||
        read_text(path, line, sizeof line) <= 0 ||
        sscanf(line, "%lld %llu%c", pid, born, &tail) != 3 || tail != '\n')
        return 0;
    return process_generation_live(*pid, *born);
}

static void ts_open(void)
{
    char buf[2048];
    const char name[] = "TASKSTATS";
    place.fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_GENERIC);
    if (place.fd < 0) {
        place.why = place.dead_why = "open";
        place.dead = 1;
        return;
    }
    struct sockaddr_nl me = {.nl_family = AF_NETLINK, .nl_pid = 0};
    if (bind(place.fd, (void *)&me, sizeof me)) {
        place.why = place.dead_why = "open";
        place.dead = 1;
        return;
    }
    place.family = GENL_ID_CTRL;
    place.edge_deadline = mono_ms() + EDGE_BEGIN_MS;
    place.edge_failed = 0;
    ts_drain();
    int n = ts_round(GENL_ID_CTRL, CTRL_CMD_GETFAMILY, CTRL_ATTR_FAMILY_NAME, name, sizeof name,
                     buf, sizeof buf);
    int off = NLMSG_HDRLEN + GENL_HDRLEN;
    const void *id = n >= off ? ts_field(buf + off, n - off, CTRL_ATTR_FAMILY_ID, 2) : NULL;
    if (!id) {
        place.why = place.dead_why = "family";
        place.dead = 1;
        return;
    }
    place.family = *(const unsigned short *)id;
    if (ts_delay(getpid(), &place.delay_begin)) {
        place.why = place.dead_why = "get";
        return;
    }
}

void place_chain_begin(void)
{
    if (place.dead) {
        /* The wait source is off for this daemon life: later starts write the
         * unavailable row without any netlink traffic. Clear the previous
         * start's snapshot flag: the later end must take the dead branch
         * below, not find a snapshot still standing and write no row at all. */
        if (place.fd >= 0) {
            close(place.fd);
            place.fd = -1;
        }
        place.active = 0;
        place.reported = 0;
        place.snap = 0;
        return;
    }
    if (place.fd >= 0)
        close(place.fd);
    memset(&place, 0, sizeof place);
    place.fd = -1;
    place.begin_ms = wpp_now_ms();
    place.self_ok = !proc_stat(getpid(), place.self);
    if (!place.self_ok)
        memset(place.self, 0, sizeof place.self);
    place.stat_ok = !proc_busy(place.stat);
    unsigned mask = 0;
    place.inherited = proc_mask(getpid(), &mask) ? 0 : mask;
    ts_open();
    place.active = 1;
}

struct member {
    long long pid;
    unsigned long long born;        /* the journalled start ticks, 0 when none */
    unsigned mask;
    long cpu_ms, wait_ms;           /* -1 unknown; only a validated value prints */
    int live;
};

/* One member's cpu ticks (the worker's reaped children included on request)
 * and its whole-life queue wait: the member was born inside the window.
 * Unknown stays unknown: a read that failed or a reply that never came
 * prints '-', never zero. After the sampling the member's generation (pid
 * and start ticks) must still match what it was read for. */
static void member_sample(struct member *m, int with_children)
{
    unsigned long long now[STAT_FIELDS];
    m->live = !proc_stat(m->pid, now);
    if (!m->live)
        return;
    if (m->born && now[STAT_BORN] != m->born) {
        m->live = 0;
        return;
    }
    unsigned long long born = now[STAT_BORN];
    unsigned long long ticks = now[STAT_UT] + now[STAT_ST];
    if (with_children)
        ticks += now[STAT_CUT] + now[STAT_CST];
    m->cpu_ms = ticks_to_ms(ticks);
    unsigned mask = 0;
    m->mask = proc_mask(m->pid, &mask) ? m->mask : mask;
    unsigned long long delay;
    if (!ts_delay(m->pid, &delay))
        m->wait_ms = (long)(delay / 1000000);
    unsigned long long again[STAT_FIELDS];
    if (proc_stat(m->pid, again) || again[STAT_BORN] != born)
        m->live = 0; /* it exited and was replaced while being sampled */
}

/* "<mask>/<cpu>/<wait>" with '-' for an unknown value; a measured zero
 * prints 0. The values are milliseconds of this short window. */
static void fmt_member(char *out, size_t cap, unsigned mask, long cpu, long wait)
{
    if (cpu < 0 && wait < 0)
        snprintf(out, cap, "%x/-/-", mask);
    else if (cpu < 0)
        snprintf(out, cap, "%x/-/%ld", mask, wait);
    else if (wait < 0)
        snprintf(out, cap, "%x/%ld/-", mask, cpu);
    else
        snprintf(out, cap, "%x/%ld/%ld", mask, cpu, wait);
}

/* The end edge: every member sampled once, under one 30 ms deadline for all
 * of its netlink requests. Taken at the FIRST ready observation (the place
 * the coordinator first accepts the AP as ready) and kept in memory; the row
 * is still written at the publication point, so the journal append stays
 * behind the phone-event dispatch. A start that fails without a ready
 * observation takes the snapshot at its failure edge, which keeps writing at
 * once. */
static struct {
    int64_t snap_ms;                /* the end edge's moment */
    char self[48], worker[48], hostapd[32], dhcp[32], guard[32];
    int busy[2];
} row;

static void end_snapshot(void)
{
    place.edge_deadline = mono_ms() + EDGE_END_MS;
    place.edge_failed = 0;
    ts_drain();
    row.snap_ms = wpp_now_ms();
    /* The coordinator: begin-to-end differences, one stat read, one GET. */
    unsigned mask = 0;
    proc_mask(getpid(), &mask);
    unsigned long long self_now[STAT_FIELDS];
    long cpu = -1;
    if (place.self_ok && !proc_stat(getpid(), self_now))
        cpu = ticks_to_ms(self_now[STAT_UT] + self_now[STAT_ST]) -
              ticks_to_ms(place.self[STAT_UT] + place.self[STAT_ST]);
    unsigned long long delay_end = 0;
    long wait = -1;
    if (!ts_delay(getpid(), &delay_end) && delay_end >= place.delay_begin)
        wait = (long)((delay_end - place.delay_begin) / 1000000);
    fmt_member(row.self, sizeof row.self, mask, cpu, wait);
    struct member w = {.pid = ap_worker_pid(), .mask = place.inherited,
                       .cpu_ms = -1, .wait_ms = -1};
    struct member h = {.mask = place.inherited, .cpu_ms = -1, .wait_ms = -1},
                  c = {.mask = place.inherited, .cpu_ms = -1, .wait_ms = -1},
                  g = {.mask = place.inherited, .cpu_ms = -1, .wait_ms = -1};
    member_sample(&w, 1);
    unsigned long long now[2][8];
    row.busy[0] = row.busy[1] = -1;
    if (place.stat_ok && !proc_busy(now)) {
        for (int core = 0; core < 2; core++) {
            unsigned long long all = 0, was = 0, idle = 0, was_idle = 0;
            for (int i = 0; i < 8; i++) {
                all += now[core][i];
                was += place.stat[core][i];
            }
            idle = now[core][3] + now[core][4];
            was_idle = place.stat[core][3] + place.stat[core][4];
            if (all > was && idle >= was_idle)
                row.busy[core] = (int)((all - was - idle + was_idle) * 100 / (all - was));
        }
    }
    long long pid;
    unsigned long long born;
    if (child_identity("hostapd.child", &pid, &born)) {
        h.pid = pid;
        h.born = born;
        member_sample(&h, 0);
    }
    if (child_identity("dhcp.child", &pid, &born)) {
        c.pid = pid;
        c.born = born;
        member_sample(&c, 0);
    }
    if (child_identity("guard.child", &pid, &born)) {
        g.pid = pid;
        g.born = born;
        member_sample(&g, 0);
    }
    fmt_member(row.worker, sizeof row.worker, w.pid > 0 && w.live ? w.mask : place.inherited,
               w.pid > 0 && w.live ? w.cpu_ms : -1, w.pid > 0 && w.live ? w.wait_ms : -1);
    if (h.pid)
        fmt_member(row.hostapd, sizeof row.hostapd, h.live ? h.mask : place.inherited,
                   h.live ? h.cpu_ms : -1, h.live ? h.wait_ms : -1);
    else
        snprintf(row.hostapd, sizeof row.hostapd, "late"); /* no journalled identity: it lost the race */
    if (c.pid)
        fmt_member(row.dhcp, sizeof row.dhcp, c.live ? c.mask : place.inherited,
                   c.live ? c.cpu_ms : -1, c.live ? c.wait_ms : -1);
    else
        snprintf(row.dhcp, sizeof row.dhcp, "late");
    if (g.pid)
        fmt_member(row.guard, sizeof row.guard, g.live ? g.mask : place.inherited,
                   g.live ? g.cpu_ms : -1, g.live ? g.wait_ms : -1);
    else
        snprintf(row.guard, sizeof row.guard, "late");
}

void place_chain_sample(void)
{
    if (!place.active || place.reported || place.dead || place.why)
        return;
    end_snapshot();
    place.snap = 1;
}

void place_chain_end(void)
{
    if (place.reported)
        return;
    if (place.dead && !place.snap && !place.active) {
        /* A later start with the source off: the unavailable row, no traffic. */
        place.reported = 1;
        note("ap_cpu unavailable why=%s", place.dead_why);
        if (place.fd >= 0) {
            close(place.fd);
            place.fd = -1;
        }
        return;
    }
    if (!place.active)
        return;
    place.active = 0;
    place.reported = 1;
    if (!place.why) {
        if (!place.snap) /* the failure edge: the snapshot happens here, the row writes at once */
            end_snapshot();
        note("ap_cpu win_ms=%lld d=%s w=%s h=%s c=%s g=%s busy0=%d busy1=%d",
             (long long)(row.snap_ms - place.begin_ms), row.self, row.worker, row.hostapd,
             row.dhcp, row.guard, row.busy[0], row.busy[1]);
    } else
        note("ap_cpu unavailable why=%s", place.why);
    if (place.fd >= 0) {
        close(place.fd);
        place.fd = -1;
    }
}
