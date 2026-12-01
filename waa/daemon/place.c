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
#include <unistd.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>

/* Offsets into the kernel's struct taskstats (fixed ABI; see the comment
 * above). The first 80 bytes cover the delay-accounting fields this row uses. */
enum { TS_OFF_DELAY = 24, TS_MIN = 80 };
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
} place = {.fd = -1}; /* zero otherwise: the begin's close guard would close fd 0 */

static long long ticks_to_ms(unsigned long long ticks)
{
    return (long long)(ticks * 1000 / (unsigned long long)sysconf(_SC_CLK_TCK));
}

static int ts_request(int cmd, int at, const void *value, size_t len, void *reply, size_t cap)
{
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
    if (sendto(place.fd, msg, h->nlmsg_len, 0, (void *)&dest, sizeof dest) < 0)
        return -1;
    /* The reply must never hold the coordinator's loop: a kernel or loader that
     * does not answer (qemu-user's netlink proxy can stay silent) costs one
     * bounded poll and reads as an unavailable row, not a stall. */
    struct pollfd wait = {.fd = place.fd, .events = POLLIN, .revents = 0};
    if (poll(&wait, 1, 50) <= 0)
        return -1;
    int n = recvfrom(place.fd, reply, cap, 0, NULL, NULL);
    if (n < 0)
        return -1;
    h = reply;
    if (h->nlmsg_type == NLMSG_ERROR && ((struct nlmsgerr *)NLMSG_DATA(h))->error) {
        errno = -((struct nlmsgerr *)NLMSG_DATA(h))->error;
        return -1;
    }
    return n;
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

/* The thread group's summed cpu_delay_total (ns); -1 when the kernel did not answer. */
static int ts_delay(long long tgid, unsigned long long *out)
{
    char buf[2048];
    uint32_t key = (uint32_t)tgid;
    int n = ts_request(TASKSTATS_CMD_GET, TASKSTATS_CMD_ATTR_TGID, &key, sizeof key, buf, sizeof buf);
    int off = NLMSG_HDRLEN + GENL_HDRLEN;
    if (n <= off)
        return -1;
    const char *aggr = ts_field(buf + off, n - off, TASKSTATS_TYPE_AGGR_TGID, NLA_HDRLEN);
    if (!aggr)
        return -1;
    const struct nlattr *all = (const void *)((const char *)aggr - NLA_HDRLEN);
    const char *s = ts_field(aggr, all->nla_len - NLA_HDRLEN, TASKSTATS_TYPE_STATS, TS_MIN);
    if (!s)
        return -1;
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
    struct timeval tv = {.tv_sec = 0, .tv_usec = 50000};
    char buf[2048];
    const char name[] = "TASKSTATS";
    place.fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
    if (place.fd < 0) {
        place.why = "open";
        return;
    }
    struct sockaddr_nl me = {.nl_family = AF_NETLINK, .nl_pid = 0};
    if (bind(place.fd, (void *)&me, sizeof me) || setsockopt(place.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv)) {
        place.why = "open";
        return;
    }
    place.family = GENL_ID_CTRL;
    int n = ts_request(CTRL_CMD_GETFAMILY, CTRL_ATTR_FAMILY_NAME, name, sizeof name, buf, sizeof buf);
    int off = NLMSG_HDRLEN + GENL_HDRLEN;
    const void *id = n >= off ? ts_field(buf + off, n - off, CTRL_ATTR_FAMILY_ID, 2) : NULL;
    if (!id) {
        place.why = "family";
        return;
    }
    place.family = *(const unsigned short *)id;
    if (ts_delay(getpid(), &place.delay_begin)) {
        place.why = "get";
        return;
    }
}

void place_chain_begin(void)
{
    if (place.fd >= 0)
        close(place.fd);
    memset(&place, 0, sizeof place);
    place.fd = -1;
    place.begin_ms = wpp_now_ms();
    if (proc_stat(getpid(), place.self))
        memset(place.self, 0, sizeof place.self);
    proc_busy(place.stat);
    unsigned mask = 0;
    place.inherited = proc_mask(getpid(), &mask) ? 0 : mask;
    ts_open();
    place.active = 1;
}

struct member {
    long long pid;
    unsigned mask;
    long long cpu_ms, wait_ms;
    int live;
};

/* One member's cpu ticks (the worker's reaped children included on request)
 * and its whole-life queue wait: the member was born inside the window. */
static void member_sample(struct member *m, int with_children)
{
    unsigned long long now[STAT_FIELDS];
    m->live = !proc_stat(m->pid, now);
    if (!m->live)
        return;
    unsigned long long ticks = now[STAT_UT] + now[STAT_ST];
    if (with_children)
        ticks += now[STAT_CUT] + now[STAT_CST];
    m->cpu_ms = ticks_to_ms(ticks);
    unsigned mask = 0;
    m->mask = proc_mask(m->pid, &mask) ? m->mask : mask;
    unsigned long long delay;
    if (!ts_delay(m->pid, &delay))
        m->wait_ms = (long long)(delay / 1000000);
}

void place_chain_end(void)
{
    if (!place.active)
        return;
    place.active = 0;
    int64_t end_ms = wpp_now_ms();
    if (!place.why) {
        /* The coordinator: begin-to-end differences, one stat read, one GET. */
        unsigned mask = 0;
        proc_mask(getpid(), &mask);
        unsigned long long self_now[STAT_FIELDS];
        long long cpu = 0;
        if (!proc_stat(getpid(), self_now))
            cpu = ticks_to_ms(self_now[STAT_UT] + self_now[STAT_ST]) -
                  ticks_to_ms(place.self[STAT_UT] + place.self[STAT_ST]);
        if (cpu < 0)
            cpu = 0;
        unsigned long long delay_end = 0;
        long long wait = ts_delay(getpid(), &delay_end) || delay_end < place.delay_begin
                             ? -1 : (long long)((delay_end - place.delay_begin) / 1000000);
        char self[40];
        snprintf(self, sizeof self, wait >= 0 ? "%x/%lld/%lld" : "%x/%lld/-", mask, cpu, wait);
        struct member w = {.pid = ap_worker_pid(), .mask = place.inherited};
        struct member h = {.mask = place.inherited}, c = {.mask = place.inherited},
                      g = {.mask = place.inherited};
        member_sample(&w, 1);
        unsigned long long now[2][8];
        int busy[2] = {-1, -1};
        if (!proc_busy(now)) {
            for (int core = 0; core < 2; core++) {
                unsigned long long all = 0, was = 0, idle = 0, was_idle = 0;
                for (int i = 0; i < 8; i++) {
                    all += now[core][i];
                    was += place.stat[core][i];
                }
                idle = now[core][3] + now[core][4];
                was_idle = place.stat[core][3] + place.stat[core][4];
                if (all > was && idle >= was_idle)
                    busy[core] = (int)((all - was - idle + was_idle) * 100 / (all - was));
            }
        }
        long long pid;
        unsigned long long born;
        if (child_identity("hostapd.child", &pid, &born)) {
            h.pid = pid;
            member_sample(&h, 0);
        }
        if (child_identity("dhcp.child", &pid, &born)) {
            c.pid = pid;
            member_sample(&c, 0);
        }
        if (child_identity("guard.child", &pid, &born)) {
            g.pid = pid;
            member_sample(&g, 0);
        }
        char worker[40], hostapd[24], dhcp[24], guard[24];
        snprintf(worker, sizeof worker, w.live ? "%x/%lld/%lld" : "%x/-/-", w.mask, w.cpu_ms, w.wait_ms);
        snprintf(hostapd, sizeof hostapd, h.pid ? (h.live ? "%x/%lld/%lld" : "%x/-/-") : "late",
                 h.mask, h.cpu_ms, h.wait_ms);
        snprintf(dhcp, sizeof dhcp, c.pid ? (c.live ? "%x/%lld/%lld" : "%x/-/-") : "late",
                 c.mask, c.cpu_ms, c.wait_ms);
        snprintf(guard, sizeof guard, g.pid ? (g.live ? "%x/%lld/%lld" : "%x/-/-") : "late",
                 g.mask, g.cpu_ms, g.wait_ms);
        note("ap_cpu win_ms=%lld d=%s w=%s h=%s c=%s g=%s busy0=%d busy1=%d",
             (long long)(end_ms - place.begin_ms), self, worker, hostapd, dhcp, guard,
             busy[0], busy[1]);
    } else
        note("ap_cpu unavailable why=%s", place.why);
    if (place.fd >= 0) {
        close(place.fd);
        place.fd = -1;
    }
}
