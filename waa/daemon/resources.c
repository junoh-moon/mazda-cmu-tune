#define _GNU_SOURCE
#include "daemon.h"
#include "service.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <linux/netlink.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../shim/sha256.h"
#include "video.h"

/* The CMU has two cores; bound output on
   development hosts. Linux's aggregate row still includes every online CPU. */
typedef unsigned long long ticks;
struct cpu {
    char name[12];
    ticks ticks[8];
};
struct task {
    char comm[32];
    long pid, rss, hwm; /* rss, hwm: KiB, for watched processes only (-1 unreadable) */
    int watched;
    ticks born, user, system;
};
struct irq {
    unsigned irq;
    ticks count;
};
/* One transport's sample. shown: the RSS last written for each watched process, so a minute's memory
   row names only the processes that moved by MEMORY_STEP_KIB or more since. */
struct snapshot {
    struct cpu cpu[5];
    struct task task[32];
    /* C6: every other process of the same walk (pid, start, CPU ticks), only for ranking top= */
    struct {
        long pid;
        ticks born, cpu;
        char comm[16];
    } other[256];
    unsigned others;
    struct irq irq[16];
    struct {
        long pid, rss;
    } shown[16];
    unsigned cpus, tasks, irqs, nshown;
    int64_t time;
};
enum { MEMORY_STEP_KIB = 256 };
static struct snapshot wireless, wired;

static FILE *proc_file(const char *name)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", setting("WAA_PROC", "/proc"), name) >=
        (int)sizeof path)
        return NULL;
    return fopen(path, "r");
}

/* Validate each kernel kB field separately. Shmem is tmpfs and shared memory,
   inside Cached but not reclaimable: a filling /tmp is not free (opus-a F2). */
long available_kib(void)
{
    FILE *fp = proc_file("meminfo");
    if (!fp)
        return -1;
    long free_kib = -1, buffers = -1, cached = -1, shmem = 0, value;
    char line[128], key[32], unit[8];
    while (fgets(line, sizeof line, fp)) {
        if (sscanf(line, "%31s %ld %7s", key, &value, unit) != 3 || strcmp(unit, "kB"))
            continue;
        if (!strcmp(key, "MemFree:"))
            free_kib = value;
        else if (!strcmp(key, "Buffers:"))
            buffers = value;
        else if (!strcmp(key, "Cached:"))
            cached = value;
        else if (!strcmp(key, "Shmem:"))
            shmem = value; /* 3.0 kernels report it; absent means none counted */
    }
    fclose(fp);
    if (free_kib < 0 || buffers < 0 || cached < 0 || shmem < 0 || shmem > cached ||
        free_kib > LONG_MAX - buffers || free_kib + buffers > LONG_MAX - cached)
        return -1;
    return free_kib + buffers + cached - shmem;
}

static void host_sample(const char *transport, const char *point, struct snapshot *snap)
{
    char line[256], load[3][24] = {"?", "?", "?"};
    FILE *fp = proc_file("loadavg");
    if (fp) {
        if (fgets(line, sizeof line, fp))
            (void)sscanf(line, "%23s %23s %23s", load[0], load[1], load[2]);
        fclose(fp);
    }
    /* self_ms: the daemon's own user+system CPU since it started, in every phase
       (the car's v1.6.3 boot spent ~6 s of it before any session). */
    struct rusage self;
    long long self_ms = getrusage(RUSAGE_SELF, &self) ? -1 :
        (long long)(self.ru_utime.tv_sec + self.ru_stime.tv_sec) * 1000 +
        (self.ru_utime.tv_usec + self.ru_stime.tv_usec) / 1000;
    /* logw: daemon.log appends and syncs of 50 ms or more since this transport's previous resources row, and
       the longest (ms). temp_c: the SoC's anatop thermal zone (the car's kernel log: "Thermal sensor with
       ratio = 181", "Anatop Thermal registered as thermal_zone0", the NXP 3.0.35 driver), read only at the
       minute sample: that driver measures on each read with 10 ms sleeps (up to about half a second) on this
       only thread, so never at a session's activation or end or the AP's points (adv14b2 codex M1);
       temp_ms its duration. The unit is not assumed: 1000 or more is millidegrees, less whole degrees (the
       NXP driver's); absent where unreadable. */
    unsigned stalls;
    long long longest;
    log_write_stats(transport, &stalls, &longest);
    char temp[48] = "", text[24];
    int64_t asked = wpp_now_ms();
    if (!strcmp(point, "minute") &&
        read_text(setting("WAA_THERMAL", "/sys/class/thermal/thermal_zone0/temp"), text, sizeof text) > 0) {
        char *end;
        long v = strtol(text, &end, 10);
        if (end != text && v > -100000 && v < 200000)
            snprintf(temp, sizeof temp, " temp_c=%ld temp_ms=%lld", v >= 1000 || v <= -1000 ? v / 1000 : v,
                     (long long)(wpp_now_ms() - asked));
    }
    note("resources transport=%s sample=%s load=%s,%s,%s free_buf_cache_kib=%ld "
         "hz=%ld self_ms=%lld logw=%u/%lld%s",
         transport, point, load[0], load[1], load[2], available_kib(),
         sysconf(_SC_CLK_TCK), self_ms, stalls, longest, temp);
    fp = proc_file("stat");
    if (!fp)
        return;
    while (snap->cpus < sizeof snap->cpu / sizeof snap->cpu[0] && fgets(line, sizeof line, fp)) {
        struct cpu *cpu = &snap->cpu[snap->cpus];
        ticks *t = cpu->ticks;
        if (strncmp(line, "cpu", 3) ||
            sscanf(line, "%11s %llu %llu %llu %llu %llu %llu %llu %llu", cpu->name, t, t + 1, t + 2,
                   t + 3, t + 4, t + 5, t + 6, t + 7) < 8)
            break;
        snap->cpus++;
    }
    fclose(fp);
}

static long long wlan_counter(const char *name)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/statistics/%s",
                 setting("WAA_WLAN_SYS", "/sys/class/net/wlan0"), name) >= (int)sizeof path)
        return -1;
    char text[32], *end;
    if (read_text(path, text, sizeof text) <= 0) /* each second of a session: no stdio buffer */
        return -1;
    long long value = strtoll(text, &end, 10);
    return end != text && value >= 0 ? value : -1;
}

static void network_sample(const char *transport)
{
    note_detail("wlan transport=%s rx_bytes=%lld rx_packets=%lld rx_drops=%lld "
         "tx_bytes=%lld tx_packets=%lld tx_drops=%lld", transport,
         wlan_counter("rx_bytes"), wlan_counter("rx_packets"), wlan_counter("rx_dropped"),
         wlan_counter("tx_bytes"), wlan_counter("tx_packets"), wlan_counter("tx_dropped"));

    long long in = -1, out = -1, retrans = -1;
    FILE *fp = proc_file("net/snmp");
    if (fp) {
        char header[2048], values[2048];
        while (fgets(header, sizeof header, fp)) {
            if (strncmp(header, "Tcp: ", 5))
                continue;
            if (!fgets(values, sizeof values, fp) || strncmp(values, "Tcp: ", 5))
                break;
            char *keys, *vals;
            char *key = strtok_r(header + 5, " \t\n", &keys);
            char *val = strtok_r(values + 5, " \t\n", &vals);
            while (key && val) {
                char *end;
                long long v = strtoll(val, &end, 10);
                if (*end || v < 0)
                    v = -1;
                if (!strcmp(key, "InSegs"))
                    in = v;
                else if (!strcmp(key, "OutSegs"))
                    out = v;
                else if (!strcmp(key, "RetransSegs"))
                    retrans = v;
                key = strtok_r(NULL, " \t\n", &keys);
                val = strtok_r(NULL, " \t\n", &vals);
            }
            break;
        }
        fclose(fp);
    }
    note_detail("tcp transport=%s in_segs=%lld out_segs=%lld retrans_segs=%lld", transport, in, out, retrans);
}

/* The interrupts that answer the session's questions (radio, decoder, flash, USB). At the start each
   one's total since boot with its name (one row each); then one row a minute and at the end with the
   increase of each since the previous sample (d=irq:increase,..., the unchanged left out; d=- none),
   recovering the totals by summing. An interrupt absent from the previous sample (or with a smaller
   count) gets its own total row again. */
static void irq_sample(const char *transport, struct snapshot *snap, const struct snapshot *base)
{
    FILE *fp = proc_file("interrupts");
    if (!fp)
        return;
    char row[320];
    int at = snprintf(row, sizeof row, "irq transport=%s d=", transport), any = 0;
    char line[1024];
    unsigned cpus = 0;
    if (fgets(line, sizeof line, fp)) {
        const char *p = line;
        while ((p = strstr(p, "CPU"))) {
            cpus++;
            p += 3;
        }
    }
    while (cpus && fgets(line, sizeof line, fp)) {
        unsigned irq;
        int offset = 0;
        if (sscanf(line, " %u:%n", &irq, &offset) != 1 || !offset)
            continue;
        char *p = line + offset;
        ticks count = 0;
        unsigned i;
        for (i = 0; i < cpus; i++) {
            char *end;
            ticks v = strtoull(p, &end, 10);
            if (end == p)
                break;
            count += v;
            p = end;
        }
        p += strspn(p, " \t");
        p[strcspn(p, "\n")] = 0;
        /* vpu: the decoder's interrupt; not a frame count (car 2026-11-23: 5550 against 2427 rendered frames). */
        if (i != cpus || !(strcasestr(p, "wl12") || strcasestr(p, "wlcore") || strcasestr(p, "vpu") ||
                           strcasestr(p, "sdio") || strcasestr(p, "sdhc") || strcasestr(p, "mmc") ||
                           strcasestr(p, "usb") || strcasestr(p, "ehci") || strcasestr(p, "ci_hdrc") ||
                           strcasestr(p, "ohci")))
            continue;
        if (snap->irqs < sizeof snap->irq / sizeof *snap->irq)
            snap->irq[snap->irqs++] = (struct irq){irq, count};
        const struct irq *old = NULL;
        for (unsigned j = 0; base && j < base->irqs && !old; j++)
            if (base->irq[j].irq == irq && base->irq[j].count <= count)
                old = &base->irq[j];
        if (!old)
            note_detail("irq transport=%s irq=%u count=%llu name=%s", transport, irq, count, p);
        else if (count > old->count && at < (int)sizeof row - 24) {
            at += snprintf(row + at, sizeof row - at, "%s%u:%llu", any ? "," : "", irq, count - old->count);
            any = 1;
        }
    }
    fclose(fp);
    if (base)
        note_detail("%s%s", row, any ? "" : "-");
}

/* The VM and sm.conf show this launcher owns the BLM. Children inherit its
   environment, and every other JCI service can have the same executable. */
static int aapa_launcher(long pid)
{
    char leaf[48], argv[512];
    snprintf(leaf, sizeof leaf, "%ld/cmdline", pid);
    FILE *fp = proc_file(leaf);
    if (!fp)
        return 0;
    size_t n = fread(argv, 1, sizeof argv, fp);
    fclose(fp);
    const char *nul = memchr(argv, 0, n);
    if (!nul)
        return 0;
    const char *base = strrchr(argv, '/');
    static const char args[] = "-l\0jciAAPA\0/jci/aapa/blmjciaapa.so";
    return !strcmp(base ? base + 1 : argv, "sm_svclauncher") &&
           (size_t)(argv + n - (nul + 1)) >= sizeof args &&
           !memcmp(nul + 1, args, sizeof args);
}

static void task_memory(struct task *t)
{
    char leaf[48], line[128];
    t->rss = t->hwm = -1;
    snprintf(leaf, sizeof leaf, "%ld/status", t->pid);
    FILE *fp = proc_file(leaf);
    if (fp) {
        while (fgets(line, sizeof line, fp)) {
            (void)sscanf(line, "VmRSS: %ld", &t->rss);
            (void)sscanf(line, "VmHWM: %ld", &t->hwm);
        }
        fclose(fp);
    }
}

/* Watched processes' memory, comm.pid:rss/hwm KiB: every one with label (a session's start and end, a
   one-off point); otherwise (a minute) comm.pid:rss of those whose RSS moved MEMORY_STEP_KIB or more
   since the value last written for them, and no row when none did. */
static void memory_row(const char *transport, const char *label, struct snapshot *snap)
{
    char row[384];
    long rss[sizeof snap->shown / sizeof *snap->shown]; /* the values this row writes, by shown index */
    long add[sizeof snap->shown / sizeof *snap->shown][2]; /* pid, rss of watched processes new to shown */
    unsigned nadd = 0;
    for (unsigned k = 0; k < snap->nshown; k++)
        rss[k] = snap->shown[k].rss;
    int at = label ? snprintf(row, sizeof row, "memory transport=%s sample=%s kib=", transport, label)
                   : snprintf(row, sizeof row, "memory transport=%s rss_kib=", transport), any = 0;
    for (unsigned i = 0; i < snap->tasks; i++) {
        struct task *t = &snap->task[i];
        if (!t->watched)
            continue;
        unsigned k = 0;
        while (k < snap->nshown && snap->shown[k].pid != t->pid)
            k++;
        if (!label && k < snap->nshown && labs(t->rss - snap->shown[k].rss) < MEMORY_STEP_KIB)
            continue;
        if (at > (int)sizeof row - 64)
            break;
        at += label ? snprintf(row + at, sizeof row - at, "%s%s.%ld:%ld/%ld", any ? "," : "", t->comm, t->pid,
                               t->rss, t->hwm)
                    : snprintf(row + at, sizeof row - at, "%s%s.%ld:%ld", any ? "," : "", t->comm, t->pid, t->rss);
        any = 1;
        if (k < snap->nshown)
            rss[k] = t->rss;
        else if (snap->nshown + nadd < sizeof snap->shown / sizeof *snap->shown)
            add[nadd][0] = t->pid, add[nadd++][1] = t->rss;
    }
    /* the remembered values move only with a written row: a step the budget refused is written later
       (adv14b2 codex L4, Fable F4) */
    if (!any || !note_detail("%s", row))
        return;
    for (unsigned k = 0; k < snap->nshown; k++)
        snap->shown[k].rss = rss[k];
    for (unsigned j = 0; j < nadd; j++) {
        snap->shown[snap->nshown].pid = add[j][0];
        snap->shown[snap->nshown++].rss = add[j][1];
    }
}

static void task_sample(struct snapshot *snap)
{
    DIR *dir = opendir(setting("WAA_PROC", "/proc"));
    if (!dir)
        return;
    struct dirent *e;
    while (snap->tasks < sizeof snap->task / sizeof snap->task[0] && (e = readdir(dir))) {
        if (!isdigit((unsigned char)e->d_name[0]))
            continue;
        long pid = atol(e->d_name);
        char leaf[48], line[1024];
        snprintf(leaf, sizeof leaf, "%ld/stat", pid);
        FILE *fp = proc_file(leaf);
        if (!fp)
            continue;
        int ok = fgets(line, sizeof line, fp) != NULL;
        fclose(fp);
        char *comm = ok ? strchr(line, '(') : NULL, *end = ok ? strrchr(line, ')') : NULL;
        if (!comm || !end || end <= comm)
            continue;
        comm++;
        *end = 0;
        static char self[32];
        if (!*self) {
            char me[1024];
            ssize_t n = readlink("/proc/self/exe", me, sizeof me - 1);
            me[n > 0 ? n : 0] = 0;
            snprintf(self, sizeof self, "%.15s", strrchr(me, '/') ? strrchr(me, '/') + 1 : me);
        }
        if (pid == getpid())
            comm = "waa-daemon";
        else if (*self && !strcmp(comm, self))
            comm = "waa-guard"; /* the AP guard runs this executable */
        else if ((!strcmp(comm, "L_jciAAPA") || !strcmp(comm, "sm_svclauncher") || !strcmp(comm, "jciAAPA")) &&
                 aapa_launcher(pid))
            comm = "jciAAPA"; /* G8: any other launcher is an ordinary process, ranked for top= */
        int watched = pid == getpid() || !strcmp(comm, "jciAAPA") || !strcmp(comm, "aap_service") ||
                      !strcmp(comm, "hostapd") || !strcmp(comm, "udhcpd") || !strcmp(comm, "waa-guard");
        if (!watched && !strstr(comm, "wl12") && !strstr(comm, "sdio") && strncmp(comm, "ksoftirqd/", 10)) {
            ticks f[3] = {0}; /* utime, stime, starttime (fields 14, 15, 22) */
            char *save = NULL, *token = strtok_r(end + 1, " ", &save);
            int field = 3;
            for (; token && field <= 22; field++, token = strtok_r(NULL, " ", &save))
                if (field == 14 || field == 15 || field == 22)
                    f[field == 14 ? 0 : field == 15 ? 1 : 2] = strtoull(token, NULL, 10);
            if (field > 22 && snap->others < sizeof snap->other / sizeof snap->other[0]) {
                __typeof__(snap->other[0]) *o = &snap->other[snap->others++];
                o->pid = pid;
                o->born = f[2];
                o->cpu = f[0] + f[1];
                snprintf(o->comm, sizeof o->comm, "%.15s", comm);
            }
            continue;
        }
        struct task *t = &snap->task[snap->tasks];
        t->watched = watched;
        t->pid = pid;
        if (watched)
            task_memory(t);
        char *save = NULL, *token = strtok_r(end + 1, " ", &save);
        for (int field = 3; token && field <= 22; field++, token = strtok_r(NULL, " ", &save)) {
            if (field == 14)
                t->user = strtoull(token, NULL, 10);
            if (field == 15)
                t->system = strtoull(token, NULL, 10);
            if (field == 22) {
                t->born = strtoull(token, NULL, 10);
                t->pid = pid;
                snprintf(t->comm, sizeof t->comm, "%.31s", comm);
                snap->tasks++;
            }
        }
    }
    closedir(dir);
}

/* Wireless link rows (perf-20261122: the car session ran at ~10 fps and its
   log could not tell a link ceiling from a latency-bound sender or a slow
   reader). Every second, in memory only and without spawning: wlan0's rx
   bytes, the receiver connection's receive queue and, with debugfs, the
   firmware's power-save map of the station. The minute sample writes one
   summary row; the radio commands run afterwards in one bounded child.
   Budget: at most about 1 % of one core. Per second: one sysfs counter, one
   debugfs driver_state read (kmalloc, the driver mutex, 37 scnprintf; no chip
   wake, no SDIO: stock wl12xx.ko driver_state_read), one listing of the
   debugfs stations directory and one inet_diag exact lookup (a hash lookup).
   Never /proc/net/tcp per second: on the car's 3.0 kernel each read walks the
   whole established hash (131072 buckets, kernel-log "TCP established hash
   table entries"), at least twice per open; the v1.6.3 build did that every
   second and the daemon used ~690 ticks a minute, almost all kernel time
   (cmu-20261123-f7c4 daemon.log task rows; 7-20 before). It is read once per
   session to find the receiver's connection, and again at most once a minute
   while that connection is unknown. cpu_ms on the minute row is the daemon's
   own CPU, so this cost cannot go unseen again. */
enum { LINK_SECONDS = 64, PROBE_LIMIT_S = 50, DIAG_MISSES = 3 };
enum { PROBE_STA = 1, PROBE_RTT = 2, PROBE_NOISE = 4 };
static const char *const tcpx_key[] = {"TCPOFOQueue", "DelayedACKs", "TCPTimeouts",
                                       "TCPFastRetrans", "PruneCalled", "TCPBacklogDrop"};
static const char *const tcpx_name[] = {"ofo", "dack", "to", "fr", "prune", "bldrop"};
enum { NTCPX = sizeof tcpx_key / sizeof *tcpx_key };
static struct {
    int on, mounted;
    int64_t next, last_ms;
    long long last_rx;
    unsigned kbps[LINK_SECONDS], n;
    unsigned rxq_max, rxq_n, ps_set, ps_n, txq_max, bt_set, bt_n;
    unsigned long long rxq_sum, txq_sum;
    unsigned phone; /* the receiver's peer, as /proc/net/tcp prints it; never logged */
    unsigned local, lport, rport; /* the receiver's connection (found once), memory only */
    int diag;                     /* inet_diag netlink socket + 1; 0 none */
    unsigned misses;              /* consecutive seconds without an answer for that tuple */
    unsigned diag_seq;
    long long cpu_ms;             /* getrusage user+system at the last minute row */
    long long tcpx[NTCPX];
    char debugfs[256], phy[32], sta[64]; /* sta: the station's directory name, memory only */
    long long stac[5];                    /* its mac80211 counters at the last link row (-1 unread) */
    char assoc[320];                      /* the last radio_assoc row */
    int64_t next_state;                   /* the next driver_state read (every 10 s) */
    int ps_now, bt_now;                   /* that read's power-save and Bluetooth bits (-1 none yet) */
    int64_t state_at;                     /* its time */
    int sig_min, sig_max, sig_sum;        /* last_signal at those reads, dBm; sig_n samples */
    unsigned sig_n;
} wl;
/* The per-second samples of the latest RING seconds, for the context of a video gap (video_gap_context):
   what link_second already has, kept instead of dropped. A gap row is written at the minute sample,
   3 to 63 s after the gap: the ring reaches back 72 s. */
enum { RING = 72 };
static struct second {
    int64_t at;         /* the sample's time: it covers the second before it */
    long kbps, rxq;     /* -1 none */
    struct tcp_now tcp; /* the receiver connection's TCP_INFO in the same inet_diag answer */
    int ps, bt;         /* the latest driver_state read at that time (-1 none) */
    int64_t state_at;
    int idle[2];        /* H9: cpu0/cpu1 idle percent of the second, -1 none (one /proc/stat read) */
} ring[RING];
static unsigned ring_n, ring_head;
static struct tcp_now tcp_last;
static pid_t probe;
static int probe_fd = -1;
static unsigned probe_off;
static char probe_out[1024], probe_ap[64] = "\n";
static size_t probe_used;

static void tcpx_read(long long out[NTCPX])
{
    for (unsigned i = 0; i < NTCPX; i++)
        out[i] = -1;
    FILE *fp = proc_file("net/netstat");
    if (!fp)
        return;
    char header[2048], values[2048];
    while (fgets(header, sizeof header, fp)) {
        if (strncmp(header, "TcpExt: ", 8) || !fgets(values, sizeof values, fp))
            continue;
        char *keys, *vals, *key = strtok_r(header + 8, " \n", &keys), *val = strtok_r(values + 8, " \n", &vals);
        for (; key && val; key = strtok_r(NULL, " \n", &keys), val = strtok_r(NULL, " \n", &vals))
            for (unsigned i = 0; i < NTCPX; i++)
                if (!strcmp(key, tcpx_key[i]))
                    out[i] = strtoll(val, NULL, 10);
        break;
    }
    fclose(fp);
}

/* The first station directory under debugfs; its name (an address) stays here. */
static int station_dir(char *path, size_t cap, char name[64])
{
    char dir[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/ieee80211/%s/netdev:wlan0/stations", wl.debugfs, wl.phy);
    DIR *d = opendir(dir);
    struct dirent *e;
    *name = 0;
    while (d && (e = readdir(d)))
        if (*e->d_name != '.') {
            snprintf(name, 64, "%.63s", e->d_name);
            break;
        }
    if (d)
        closedir(d);
    return *name && snprintf(path, cap, "%s/%s", dir, name) < (int)cap;
}

static int read_small(const char *dir, const char *leaf, char *buf, size_t cap)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", dir, leaf);
    return read_text(path, buf, cap);
}

/* Once per association: mac80211's flags, HT capability and block-ack state;
   again with recheck (once a minute), written only when it changed (the
   receive agreement can start after the association: car, 2026-11-23). */
/* mac80211's per-station counters (debugfs_sta.c of 3.0; the stock mac80211.ko has these file names;
   the car's iw 0.9.21 prints none of them): frames retried, frames that failed after all retries,
   duplicate receptions, received frames dropped, frames filtered (sent while the station dozed). */
static const char *const stac_file[] = {"tx_retry_count", "tx_retry_failed", "rx_duplicates", "rx_dropped",
                                        "tx_filtered"};
static void station_counters(long long out[5])
{
    char dir[PATH_MAX], text[32];
    for (unsigned i = 0; i < 5; i++)
        out[i] = -1;
    if (!*wl.debugfs || !*wl.sta ||
        snprintf(dir, sizeof dir, "%s/ieee80211/%s/netdev:wlan0/stations/%s", wl.debugfs, wl.phy, wl.sta) >=
            (int)sizeof dir)
        return;
    for (unsigned i = 0; i < 5; i++)
        if (read_small(dir, stac_file[i], text, sizeof text) > 0)
            out[i] = strtoll(text, NULL, 0);
}

static void station_rows(int recheck)
{
    char dir[PATH_MAX], name[64], text[2048], flags[128] = "", rx[48] = "", tx[48] = "";
    char cap[16] = "?", ampdu[16] = "?";
    int ht = -1;
    if (!*wl.debugfs || !station_dir(dir, sizeof dir, name)) {
        wl.sta[0] = wl.assoc[0] = 0;
        return;
    }
    if (!strcmp(name, wl.sta) && !recheck)
        return;
    int fresh = strcmp(name, wl.sta) != 0;
    if (fresh)
        wl.assoc[0] = 0;
    strcpy(wl.sta, name);
    if (fresh)
        station_counters(wl.stac); /* a new station: its counters' baseline */
    if (read_small(dir, "flags", text, sizeof text) > 0)
        for (char *save, *f = strtok_r(text, "\n", &save); f; f = strtok_r(NULL, "\n", &save))
            if (strspn(f, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") == strlen(f) &&
                strlen(flags) + strlen(f) + 2 < sizeof flags)
                snprintf(flags + strlen(flags), sizeof flags - strlen(flags), "%s%s", *flags ? "," : "", f);
    if (read_small(dir, "ht_capa", text, sizeof text) > 0) {
        ht = !strncmp(text, "ht supported", 12);
        char *p = strstr(text, "cap: 0x");
        if (p)
            sscanf(p + 5, "%15[0-9a-fx]", cap);
        if ((p = strstr(text, "ampdu factor/density: ")))
            sscanf(p + 22, "%15[0-9/]", ampdu);
    }
    if (read_small(dir, "agg_status", text, sizeof text) > 0)
        for (char *save, *l = strtok_r(text, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
            unsigned tid, on_rx, on_tx;
            char a[16], b[16];
            if (sscanf(l, "%2u %x %15s %15s %x", &tid, &on_rx, a, b, &on_tx) != 5 || tid > 15)
                continue;
            if (on_rx)
                snprintf(rx + strlen(rx), sizeof rx - strlen(rx), "%s%u", *rx ? "," : "", tid);
            if (on_tx)
                snprintf(tx + strlen(tx), sizeof tx - strlen(tx), "%s%u", *tx ? "," : "", tid);
        }
    char row[sizeof wl.assoc];
    snprintf(row, sizeof row, "radio_assoc flags=%s ht=%d htcap=%s ampdu=%s rxba=%s txba=%s", *flags ? flags : "-",
             ht, cap, ampdu, *rx ? rx : "-", *tx ? tx : "-");
    if (strcmp(row, wl.assoc)) {
        strcpy(wl.assoc, row);
        note("%s", row);
    }
}

/* debugfs for the session: the one already mounted, else ours until the end. */
static void debugfs_start(void)
{
    char line[512], dev[64], at[256], type[32];
    char path[PATH_MAX], target[PATH_MAX];
    wl.debugfs[0] = 0;
    wl.mounted = 0;
    FILE *fp = proc_file("mounts");
    while (fp && fgets(line, sizeof line, fp))
        if (sscanf(line, "%63s %255s %31s", dev, at, type) == 3 && !strcmp(type, "debugfs")) {
            strcpy(wl.debugfs, at);
            break;
        }
    if (fp)
        fclose(fp);
    if (!*wl.debugfs) {
        const char *want = setting("WAA_DEBUGFS", "/sys/kernel/debug");
        if (mount("none", want, "debugfs", 0, NULL)) {
            note("radio debugfs=n/a errno=%d", errno);
            return;
        }
        snprintf(wl.debugfs, sizeof wl.debugfs, "%s", want);
        wl.mounted = 1;
    }
    snprintf(path, sizeof path, "%s/phy80211", setting("WAA_WLAN_SYS", "/sys/class/net/wlan0"));
    ssize_t n = readlink(path, target, sizeof target - 1);
    target[n > 0 ? n : 0] = 0;
    const char *base = strrchr(target, '/');
    snprintf(wl.phy, sizeof wl.phy, "%.31s", n <= 0 ? "phy0" : base ? base + 1 : target);
}

/* Firmware power-save map (any station bit: one phone), the tx queues and
   bit 11 of the driver's flags, from wl12xx's driver_state: only these numbers
   leave the read buffer. Bit 11 (WL1271_FLAG_SOFT_GEMINI in this driver) is
   set and cleared by the firmware's soft-gemini sense event, Bluetooth activity
   sensed (stock wl12xx.ko: wl1271_event_handle .text 0xbd2c-0xbd5c sets/clears
   bit 11 of wl+0x50; driver_state_read prints wl+0x50 as "flags = 0x%lx"). A
   share of samples, not of airtime. */
static void driver_state(void)
{
    char path[PATH_MAX], text[4096];
    if (!*wl.debugfs)
        return;
    snprintf(path, sizeof path, "%s/ieee80211/%s/wl12xx/driver_state", wl.debugfs, wl.phy);
    if (read_text(path, text, sizeof text) <= 0)
        return;
    int ps = -1, bt = -1;
    unsigned txq = 0;
    for (char *save, *l = strtok_r(text, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char *v = strstr(l, " = ");
        if (!v)
            continue;
        if (!strncmp(l, "ap_fw_ps_map ", 13))
            ps = strtoull(v + 3, NULL, 0) != 0;
        else if (!strncmp(l, "tx_queue_count", 14))
            txq += (unsigned)strtoul(v + 3, NULL, 0);
        else if (!strncmp(l, "flags ", 6)) {
            bt = (int)(strtoul(v + 3, NULL, 0) >> 11 & 1);
            wl.bt_set += (unsigned)bt;
            wl.bt_n++;
        }
    }
    if (ps < 0)
        return;
    wl.ps_now = ps;
    wl.bt_now = bt;
    wl.state_at = wl.last_ms; /* link_second's time of this read */
    wl.ps_set += (unsigned)ps;
    wl.ps_n++;
    wl.txq_sum += txq;
    if (txq > wl.txq_max)
        wl.txq_max = txq;
}

/* The station's last_signal (mac80211 debugfs_sta.c of 3.0, "%d\n" dBm: the last received frame's
   level; the car's iw prints no average) with each driver_state read: the minute keeps min, mean
   and max of those samples instead of the probe's one frame (car, 2026-11-23: -83 during video,
   -40 after it, unreadable alone). One small file every 10 s in the station directory that
   station_rows found; no listing of its own. */
static void signal_sample(void)
{
    char dir[PATH_MAX], text[32];
    if (!*wl.debugfs || !*wl.sta ||
        snprintf(dir, sizeof dir, "%s/ieee80211/%s/netdev:wlan0/stations/%s", wl.debugfs, wl.phy, wl.sta) >=
            (int)sizeof dir ||
        read_small(dir, "last_signal", text, sizeof text) <= 0)
        return;
    char *end;
    long v = strtol(text, &end, 10);
    if (end == text || v < -127 || v > 0)
        return;
    int dbm = (int)v;
    if (!wl.sig_n || dbm < wl.sig_min)
        wl.sig_min = dbm;
    if (!wl.sig_n || dbm > wl.sig_max)
        wl.sig_max = dbm;
    wl.sig_sum += dbm;
    wl.sig_n++;
}

/* The receiver's established connection in /proc/net/tcp (one walk of the
   kernel's tables): its address pair stays in memory. 1 found. Only one on
   the AP's own address (WAA_AP_IP, as listen.c binds it): another flow on the
   receiver's port (a wired or loopback peer) is not the phone's (adv14 C1). */
int receiver_find(void)
{
    FILE *fp = proc_file("net/tcp");
    char line[256];
    struct in_addr ap;
    if (!inet_aton(setting("WAA_AP_IP", "192.168.53.1"), &ap))
        ap.s_addr = 0;
    wl.lport = 0;
    wl.misses = 0;
    while (fp && fgets(line, sizeof line, fp)) {
        unsigned la, lp, ra, rp, st;
        if (sscanf(line, " %*u: %8x:%4x %8x:%4x %2x", &la, &lp, &ra, &rp, &st) == 5 && lp == RECEIVER_PORT &&
            st == 1 && la == ap.s_addr) {
            wl.local = la; /* as printed: the address's bytes in memory order */
            wl.phone = ra;
            wl.lport = lp;
            wl.rport = rp;
            break;
        }
    }
    if (fp)
        fclose(fp);
    return wl.lport != 0;
}

/* Its receive queue (rcv_nxt - copied_seq, the rx_queue column of
   /proc/net/tcp) by one exact inet_diag request: TCPDIAG_GETSOCK with the
   legacy struct inet_diag_req that the 3.0 kernel takes (inet_diag and
   tcp_diag are built in: modules.builtin), no cookie. -1: no answer (gone).
   The same request asks for INET_DIAG_INFO (idiag_ext bit 1 << (2 - 1), the
   3.0 inet_diag.h enum; inet_diag_get_exact passes idiag_ext to the fill,
   which adds struct tcp_info from tcp_get_info, a copy of socket fields): the
   reply path's RTT, RTO, unacknowledged and retransmitted segments of that
   second, read by receiver_tcp; no attribute (another kernel) leaves it
   invalid and the queue as before. */
const struct tcp_now *receiver_tcp(void)
{
    return &tcp_last;
}
static void tcp_info_parse(const unsigned char *a, const unsigned char *end)
{
    tcp_last.valid = 0;
    while (a + 4 <= end) { /* struct rtattr: len, type; 4-byte aligned */
        uint16_t len, type;
        memcpy(&len, a, 2);
        memcpy(&type, a + 2, 2);
        if (len < 4 || a + len > end)
            return;
        if (type == 2 && len >= 4 + 104) { /* INET_DIAG_INFO: struct tcp_info of 3.0, 104 bytes */
            const unsigned char *t = a + 4;
            uint32_t v[26];
            memcpy(v, t, sizeof v);
            tcp_last.retransmits = t[2];
            tcp_last.rto_us = v[2];
            tcp_last.unacked = v[6];
            tcp_last.lost = v[8];
            tcp_last.retrans = v[9];
            tcp_last.rtt_us = v[17];
            tcp_last.rttvar_us = v[18];
            tcp_last.cwnd = v[20];
            tcp_last.total_retrans = v[25];
            tcp_last.valid = 1;
            return;
        }
        a += (len + 3u) & ~3u;
    }
}
long receiver_rxq(void)
{
    struct {
        struct nlmsghdr h;
        uint8_t family, src_len, dst_len, ext;
        uint16_t sport, dport;
        uint32_t src[4], dst[4], ifindex, cookie[2], states, dbs;
    } q;
    if (!wl.lport)
        return -1;
    if (!wl.diag) {
        int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 4 /* NETLINK_INET_DIAG */);
        if (fd < 0)
            return -1;
        wl.diag = fd + 1;
    }
    memset(&q, 0, sizeof q);
    q.h.nlmsg_len = sizeof q;
    q.h.nlmsg_type = 18; /* TCPDIAG_GETSOCK */
    q.h.nlmsg_flags = NLM_F_REQUEST;
    q.h.nlmsg_seq = ++wl.diag_seq;
    q.family = AF_INET;
    q.sport = htons((uint16_t)wl.lport);
    q.dport = htons((uint16_t)wl.rport);
    q.src[0] = wl.local;
    q.dst[0] = wl.phone;
    q.ext = 1 << (2 - 1);            /* INET_DIAG_INFO */
    q.cookie[0] = q.cookie[1] = ~0u; /* INET_DIAG_NOCOOKIE */
    q.states = ~0u;
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    if (sendto(wl.diag - 1, &q, sizeof q, 0, (struct sockaddr *)&kernel, sizeof kernel) != (ssize_t)sizeof q)
        return -1;
    union {
        struct nlmsghdr h;
        unsigned char b[1024];
    } r;
    tcp_last.valid = 0;
    /* The kernel answers inside sendto: the reply is queued already. Older
       replies (a lost earlier answer) are skipped by their sequence number. */
    for (int tries = 0; tries < 4; tries++) {
        ssize_t n = recv(wl.diag - 1, &r, sizeof r, MSG_DONTWAIT);
        if (n < (ssize_t)sizeof r.h || r.h.nlmsg_len > (size_t)n)
            return -1;
        if (r.h.nlmsg_seq != q.h.nlmsg_seq)
            continue;
        if (r.h.nlmsg_type != 18 || r.h.nlmsg_len < NLMSG_HDRLEN + 72)
            return -1;
        /* the answer must describe the requested socket: 3.0's exact lookup falls back to the listener when
           the established child is gone, or answers a TIME_WAIT record (adv14b2 codex L3). inet_diag_msg:
           family, state, then inet_diag_sockid at 4 (sport, dport, src[4], dst[4]); anything else is a miss */
        const unsigned char *m = r.b + NLMSG_HDRLEN;
        uint32_t src, dst;
        memcpy(&src, m + 8, 4);
        memcpy(&dst, m + 24, 4);
        if (m[0] != AF_INET || m[1] != 1 /* TCP_ESTABLISHED */ || memcmp(m + 4, &q.sport, 2) ||
            memcmp(m + 6, &q.dport, 2) || src != wl.local || dst != wl.phone)
            return -1;
        uint32_t rq;
        memcpy(&rq, r.b + NLMSG_HDRLEN + 56, sizeof rq); /* inet_diag_msg.idiag_rqueue */
        tcp_info_parse(r.b + NLMSG_HDRLEN + 72, r.b + r.h.nlmsg_len);
        return rq;
    }
    return -1;
}

/* H9: ONE small /proc/stat read per second, only while a wireless session runs.
 * F5: idle over all the ticks of the second (user, nice, system, idle, iowait, irq, softirq, steal; an
 * older kernel's missing fields read 0): Wi-Fi softirq or a flash stall (iowait) is not idle. The first
 * sample after link_start is the average since boot: it only sets the base (-1). */
static ticks g_stat_last[2][8];
static int g_stat_have;
static void stat_idle(int out[2])
{
    out[0] = out[1] = -1;
    FILE *fp = proc_file("stat");
    if (!fp)
        return;
    char line[256];
    while (fgets(line, sizeof line, fp)) {
        int cpu = -1;
        if (!strncmp(line, "cpu0 ", 5)) cpu = 0;
        else if (!strncmp(line, "cpu1 ", 5)) cpu = 1;
        if (cpu < 0) continue;
        ticks t[8] = {0};
        if (sscanf(line + 5, "%llu %llu %llu %llu %llu %llu %llu %llu", &t[0], &t[1], &t[2], &t[3], &t[4],
                   &t[5], &t[6], &t[7]) >= 4) {
            ticks all = 0, was = 0;
            for (unsigned i = 0; i < 8; i++)
                all += t[i], was += g_stat_last[cpu][i];
            if (g_stat_have && all > was && t[3] >= g_stat_last[cpu][3])
                out[cpu] = (int)((t[3] - g_stat_last[cpu][3]) * 100 / (all - was));
            memcpy(g_stat_last[cpu], t, sizeof t);
        }
    }
    fclose(fp);
    g_stat_have = 1;
}

static void link_second(int64_t now)
{
    long long rx = wlan_counter("rx_bytes");
    long kbps = -1;
    if (rx >= 0 && wl.last_rx >= 0 && rx >= wl.last_rx && now > wl.last_ms) {
        kbps = (long)((rx - wl.last_rx) * 8 / (now - wl.last_ms));
        if (wl.n < LINK_SECONDS)
            wl.kbps[wl.n++] = (unsigned)kbps;
    }
    wl.last_rx = rx;
    wl.last_ms = now;
    long q = receiver_rxq();
    struct second *r = &ring[ring_head];
    stat_idle(r->idle);
    ring_head = (ring_head + 1) % RING;
    if (ring_n < RING)
        ring_n++;
    if (q >= 0) {
        unsigned rxq = (unsigned)q;
        wl.rxq_sum += rxq;
        wl.rxq_n++;
        if (rxq > wl.rxq_max)
            wl.rxq_max = rxq;
        wl.misses = 0;
    } else if (wl.lport && ++wl.misses >= DIAG_MISSES)
        wl.lport = 0; /* gone: looked for again at the next minute row, not before */
    /* driver_state takes the driver's mutex, which wl12xx's receive thread also
       needs: every 10 s, not every second; the station listing with it. */
    if (now >= wl.next_state) {
        wl.next_state = now + 10000;
        driver_state();
        station_rows(0);
        signal_sample();
    }
    /* stat_idle() filled r->idle before this assignment; keep it. */
    r->at = now; r->kbps = kbps; r->rxq = q; r->tcp = tcp_last;
    r->ps = wl.ps_now; r->bt = wl.bt_now; r->state_at = wl.state_at;
    if (q < 0)
        r->tcp.valid = 0;
}

/* A field of three seconds, oldest first: "-" where the sample has no value. */
static int triple(char *out, size_t cap, const char *name, const struct second *s[3], int field)
{
    int at = snprintf(out, cap, " %s=", name);
    for (int i = 0; i < 3; i++) {
        const struct second *x = s[i];
        long long v = -1;
        if (x && field == 0)
            v = x->kbps;
        else if (x && field == 1)
            v = x->rxq;
        else if (x && x->tcp.valid && field == 2)
            v = x->tcp.rtt_us / 1000;
        else if (x && x->tcp.valid && field == 3)
            v = x->tcp.rto_us / 1000;
        else if (x && x->tcp.valid && field == 4)
            v = x->tcp.unacked;
        else if (x && x->tcp.valid && field == 5)
            v = x->tcp.retransmits;
        at += v < 0 ? snprintf(out + at, cap - at, "%s-", i ? "/" : "")
                    : snprintf(out + at, cap - at, "%s%lld", i ? "/" : "", v);
    }
    return at;
}

/* The daemon's own samples around a video gap that ended at at_ms (video.c's merge point): for the
   second that holds at_ms and the two before it, kbit/s on wlan0, the receiver's receive queue, the
   reply path's smoothed RTT and RTO (ms), its unacknowledged segments, the timeouts in progress
   (tcpi_retransmits: unrecovered RTO retransmissions of the head segment) and the retransmissions in
   each second (tcp_info's total_retrans step), led by the power-save and Bluetooth bits of the latest
   driver_state read (every 10 s) and that read's time relative to the gap (st, s). "" when the gap is
   older than the ring or no session ring exists. At most 180 bytes. */
const char *video_gap_context(long long at_ms)
{
    static char out[190];
    *out = 0;
    /* s[3]: the sample of the second that holds at_ms (taken at or up to 1 s after it), s[2], s[1], s[0]
       the three seconds before; each only from a sample of that very second, else absent (adv14b2 codex
       L2: a gap after the newest sample took the last samples' figures) */
    const struct second *s[4] = {NULL, NULL, NULL, NULL};
    int any = 0;
    for (unsigned k = 0; k < ring_n; k++) {
        const struct second *e = &ring[(ring_head + RING - ring_n + k) % RING];
        long long i = 3 + (e->at - at_ms >= 0 ? (e->at - at_ms) / 1000 : -((at_ms - e->at + 999) / 1000));
        if (i >= 0 && i <= 3 && !s[i])
            s[i] = e, any |= i > 0;
    }
    if (!any)
        return out;
    char buf[256];
    int at = 0;
    const struct second **three = s + 1, *last = s[3] ? s[3] : s[2] ? s[2] : s[1];
    if (last && last->ps >= 0)
        at += snprintf(buf + at, sizeof buf - at, " ps=%d bt=%d st=%lld", last->ps, last->bt,
                       (long long)(last->state_at - at_ms) / 1000);
    /* the most telling first: a cut at 150 bytes drops the queue fields, not the air or the timeouts */
    at += triple(buf + at, sizeof buf - at, "kbps", three, 0);
    at += triple(buf + at, sizeof buf - at, "tmo", three, 5);
    at += snprintf(buf + at, sizeof buf - at, " rtx=");
    for (int i = 1; i < 4; i++) {
        int ok = s[i] && s[i - 1] && s[i]->tcp.valid && s[i - 1]->tcp.valid &&
                 s[i]->tcp.total_retrans >= s[i - 1]->tcp.total_retrans;
        at += ok ? snprintf(buf + at, sizeof buf - at, "%s%u", i > 1 ? "/" : "",
                            s[i]->tcp.total_retrans - s[i - 1]->tcp.total_retrans)
                 : snprintf(buf + at, sizeof buf - at, "%s-", i > 1 ? "/" : "");
    }
    at += triple(buf + at, sizeof buf - at, "rto", three, 3);
    at += triple(buf + at, sizeof buf - at, "rtt", three, 2);
    at += triple(buf + at, sizeof buf - at, "una", three, 4);
    at += triple(buf + at, sizeof buf - at, "rxq", three, 1);
    /* H9: the watched second's own CPU idle, from the one-per-second read. */
    if (s[3] && s[3]->idle[0] >= 0 && s[3]->idle[1] >= 0)
        at += snprintf(buf + at, sizeof buf - at, " idle=%d/%d", s[3]->idle[0], s[3]->idle[1]);
    if (at > 180) { /* whole fields only */
        buf[180] = 0;
        char *cut = strrchr(buf, ' ');
        if (cut)
            *cut = 0;
    }
    size_t len = strlen(buf + 1);
    memcpy(out, buf + 1, len < sizeof out ? len + 1 : sizeof out);
    out[sizeof out - 1] = 0;
    return out;
}

/* BCA's latest status per stock Bluetooth service: 1 hands-free, 2 music,
   4 phone book, 6 messages, 16 ours; -1 not seen since the daemon started. */
static const unsigned bca_ids[] = {1, 2, 4, 6, WAA_SERVICE_ID};
static long bca_status[] = {-1, -1, -1, -1, -1};

void bca_state(unsigned service, unsigned status)
{
    for (unsigned i = 0; i < sizeof bca_ids / sizeof *bca_ids; i++)
        if (bca_ids[i] == service)
            bca_status[i] = status;
}

static int by_value(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : x > y;
}

static void link_minute(void)
{
    /* H15: the writer's row cap is 383, not 320. snprintf returns the would-be
     * length; clamp the accumulator so a wide value cannot underflow the size
     * argument and silently drop the late sta/cpu_ms fields. */
    char row[384];
#define LPRINT(...) do { \
        if (at > (int)sizeof row - 1) at = (int)sizeof row - 1; \
        int written = snprintf(row + at, sizeof row - (size_t)at, __VA_ARGS__); \
        if (written > 0) at += written; \
        if (at > (int)sizeof row - 1) at = (int)sizeof row - 1; \
    } while (0)
    int at = snprintf(row, sizeof row, "link kbps=");
    if (wl.n) {
        qsort(wl.kbps, wl.n, sizeof *wl.kbps, by_value);
        LPRINT("%u/%u/%u", wl.kbps[wl.n - 1],
                       wl.kbps[(wl.n - 1) * 90 / 100], wl.kbps[(wl.n - 1) * 50 / 100]);
    } else
        LPRINT("n/a");
    if (wl.rxq_n)
        LPRINT(" rxq=%u/%llu", wl.rxq_max, wl.rxq_sum / wl.rxq_n);
    if (wl.ps_n)
        LPRINT(" ps=%u/%u txq=%u/%llu", wl.ps_set, wl.ps_n,
                       wl.txq_max, wl.txq_sum / wl.ps_n);
    if (wl.bt_n)
        LPRINT(" bt=%u/%u", wl.bt_set, wl.bt_n);
    if (wl.sig_n)
        LPRINT(" sig=%d/%d/%d/%u", wl.sig_min, wl.sig_sum / (int)wl.sig_n,
                       wl.sig_max, wl.sig_n);
    LPRINT(" n=%u", wl.n);
    long long now[NTCPX];
    tcpx_read(now);
    for (unsigned i = 0; i < NTCPX; i++) {
        if (now[i] >= 0 && wl.tcpx[i] >= 0 && now[i] >= wl.tcpx[i] && at < (int)sizeof row)
            LPRINT(" %s=%lld", tcpx_name[i], now[i] - wl.tcpx[i]);
        wl.tcpx[i] = now[i];
    }
    for (unsigned i = 0; i < sizeof bca_ids / sizeof *bca_ids && at < (int)sizeof row; i++)
        if (bca_status[i] < 0)
            LPRINT("%s%u.-", i ? "," : " bca=", bca_ids[i]);
        else
            LPRINT("%s%u.%ld", i ? "," : " bca=", bca_ids[i], bca_status[i]);
    /* sta=<retried>/<failed>/<duplicates>/<rx dropped>/<filtered>: the station's counters in the minute */
    long long stac[5];
    station_counters(stac);
    if (*wl.sta && at < (int)sizeof row - 64) {
        LPRINT(" sta=");
        for (unsigned i = 0; i < 5; i++)
            if (stac[i] >= 0 && wl.stac[i] >= 0 && stac[i] >= wl.stac[i])
                LPRINT("%s%lld", i ? "/" : "", stac[i] - wl.stac[i]);
            else
                LPRINT("%s-", i ? "/" : "");
    }
    memcpy(wl.stac, stac, sizeof stac);
    struct rusage self;
    if (!getrusage(RUSAGE_SELF, &self)) {
        long long ms = (long long)(self.ru_utime.tv_sec + self.ru_stime.tv_sec) * 1000 +
                       (self.ru_utime.tv_usec + self.ru_stime.tv_usec) / 1000;
        if (at < (int)sizeof row)
            LPRINT(" cpu_ms=%lld", ms - wl.cpu_ms);
        wl.cpu_ms = ms;
    }
    note("%s", row);
#undef LPRINT
    if (wl.on && !wl.lport)
        receiver_find();
    if (wl.on)
        station_rows(1);
    wl.n = wl.rxq_n = wl.rxq_max = wl.ps_set = wl.ps_n = wl.txq_max = wl.bt_set = wl.bt_n = wl.sig_n = 0;
    wl.sig_sum = 0;
    wl.rxq_sum = wl.txq_sum = 0;
}

static void link_start(void)
{
    radio_probe_stop();
    if (wl.diag)
        close(wl.diag - 1);
    memset(&wl, 0, sizeof wl);
    ring_n = ring_head = 0;
    g_stat_have = 0;
    wl.ps_now = wl.bt_now = -1;
    wl.on = 1;
    wl.last_ms = wpp_now_ms();
    wl.last_rx = wlan_counter("rx_bytes");
    wl.next = wl.last_ms + 1000;
    wl.next_state = wl.last_ms;
    tcpx_read(wl.tcpx);
    struct rusage self;
    if (!getrusage(RUSAGE_SELF, &self))
        wl.cpu_ms = (long long)(self.ru_utime.tv_sec + self.ru_stime.tv_sec) * 1000 +
                    (self.ru_utime.tv_usec + self.ru_stime.tv_usec) / 1000;
    receiver_find();
    probe_off = 0;
    debugfs_start();
    station_rows(0);
}

static void link_end(void)
{
    link_minute();
    ring_n = ring_head = 0; /* the end sample's gap rows were written before (resource_sample): none later */
    radio_probe_stop();
    if (wl.diag)
        close(wl.diag - 1);
    wl.diag = 0;
    if (wl.mounted && umount(wl.debugfs))
        note("radio debugfs_umount errno=%d", errno);
    wl.on = wl.mounted = 0;
}

/* Output lines of the probe: only "radio..." rows of plain fields; nothing
   with a colon (an address) passes. */
static void probe_rows(void)
{
    probe_out[probe_used] = 0;
    for (char *save, *l = strtok_r(probe_out, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        if (strncmp(l, "radio", 5) || strlen(l) > 200 ||
            strspn(l, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_=./,+- ") != strlen(l))
            continue;
        if (strstr(l, " sta=n/a"))
            probe_off |= PROBE_STA;
        if (strstr(l, " rtt=n/a"))
            probe_off |= PROBE_RTT;
        if (strstr(l, " noise=n/a"))
            probe_off |= PROBE_NOISE;
        if (strcmp(l, "radio"))
            note("%s", l);
    }
    probe_used = 0;
}

/* Kept with the daemon's source: BusyBox 1.19.2 ash on the car, any POSIX sh
   in the tests. $1 probes to skip, $2 the phone's IPv4 or -, $3 1 once per
   AP start, $4 hostapd's control directory, $5 wlan0's sysfs directory. Each
   command is bounded by the car's timeout applet (about 60 ms a spawn). Three
   pings, about 2 s (ten kept a dozing phone awake for ten seconds at each
   minute boundary and took air from its video: fps-20261123); -w 4 ends the
   last wait, the applet's 6 s only a ping that hangs. */
static const char probe_script[] =
    "PATH=${PATH:+$PATH:}/sbin:/usr/sbin:/bin:/usr/bin; export PATH LC_ALL=C\n"
    "b() { t=$1; shift; busybox timeout -t \"$t\" -s KILL \"$@\"; }\n"
    "row=radio\n"
    "case \" $1 \" in *' sta '*) ;; *)\n"
    "  if out=$(b 2 iw dev wlan0 station dump); then row=\"$row $(printf '%s\\n' \"$out\" | awk '\n"
    "    $1==\"Station\" {n++} n==1 && $1==\"inactive\" {ina=$3} n==1 && $1==\"signal:\" {sig=$2}\n"
    "    n==1 && $1==\"tx\" && $2==\"bitrate:\" {txr=$3; for (i=4; i<=NF; i++) {if ($i==\"MCS\") mcs=$(i+1); if ($i==\"short\") sgi=1}}\n"
    "    END {printf \"sta=%d\", n; if (n) printf \" sig=%s txr=%s ina=%s\", sig, txr, ina\n"
    "      if (mcs != \"\") printf \" mcs=%s\", mcs; if (sgi) printf \" sgi=1\"}')\"\n"
    "  else row=\"$row sta=n/a\"; fi;;\n"
    "esac\n"
    /* wl12xx's survey has one entry, the current channel and its noise (no
       busy time); no awk: the first word after "noise:". */
    "case \" $1 \" in *' noise '*) ;; *)\n"
    "  if out=$(b 2 iw dev wlan0 survey dump); then v=-; case $out in *noise:*) for w in ${out#*noise:}; do v=$w; break; done;; esac\n"
    "    case $v in -[0-9]|-[0-9][0-9]|-[0-9][0-9][0-9]) ;; *) v=-;; esac; row=\"$row noise=$v\"\n"
    "  else row=\"$row noise=n/a\"; fi;;\n"
    "esac\n"
    "case \" $1 \" in *' rtt '*) ;; *) if [ \"$2\" != - ]; then\n"
    "  out=$(b 6 ping -q -c 3 -w 4 \"$2\")\n"
    "  row=\"$row $(printf '%s\\n' \"$out\" | awk '/packets transmitted/ {sent=$1; got=$4; ok=1}\n"
    "    /round-trip/ {split($4, v, \"/\"); r=v[1] \"/\" v[2] \"/\" v[3]}\n"
    "    END {if (!ok) printf \"rtt=n/a\"; else printf \"rtt=%s rx=%s/%s\", r == \"\" ? \"-\" : r, got, sent}')\"\n"
    "fi;; esac\n"
    "echo \"$row\"\n"
    "[ \"$3\" = 1 ] || exit 0\n"
    "if out=$(b 2 hostapd_cli -p \"$4\" -i wlan0 status); then printf '%s\\n' \"$out\" | awk -F= '\n"
    "  BEGIN {row=\"radio_ap\"} $1 ~ /^(state|olbc|num_sta_ht_no_gf|num_sta_no_ht|num_sta_ht_20_mhz|olbc_ht|"
    "ht_op_mode|channel|secondary_channel|ieee80211n|beacon_int|dtim_period|num_sta\\[0\\])$/ && NF == 2 {\n"
    "  k=$1; sub(/\\[0\\]/, \"\", k); row=row \" \" k \"=\" $2} END {print row}'\n"
    "else echo 'radio_ap n/a'; fi\n"
    "if out=$(b 2 iw phy); then printf '%s\\n' \"$out\" | awk '\n"
    "  /^[ \\t]*Band [0-9]+:/ {bands++} /Capabilities: 0x/ && cap == \"\" {cap=$2} /RX Greenfield/ {gf=1}\n"
    "  /RX HT20 SGI/ {sgi=1} /RX STBC [0-9]/ {stbc=$3; sub(/-.*/, \"\", stbc)}\n"
    "  /Maximum RX AMPDU length [0-9]/ {ampdu=$5} /MCS rate indexes supported:/ && mcs == \"\" {mcs=$NF}\n"
    "  /\\* [0-9]+ MHz \\[/ {if (/disabled/) off++; else on++}\n"
    "  END {printf \"radio_phy bands=%d htcap=%s gf=%d sgi20=%d stbc=%s ampdu=%s mcs=%s chans=%d/%d\\n\",\n"
    "    bands, cap, gf, sgi, stbc == \"\" ? 0 : stbc, ampdu, mcs, on, on + off}'\n"
    "else echo 'radio_phy n/a'; fi\n"
    "if v=$(cat \"$5/phy80211/device/bt_coex_state\" 2>/dev/null); then echo \"radio_coex bt_coex_state=$v\";\n"
    "else echo 'radio_coex n/a'; fi\n";

/* After a wireless minute sample (main.c): one low-priority child at a time,
   its output read without blocking by link_tick and written as rows. */
void radio_probe_start(void)
{
    if (!wl.on)
        return;
    radio_probe_stop();
    char ap[PATH_MAX], id[64] = "", skip[24], phone[16] = "-", ctrl[PATH_MAX];
    const char *run = setting("WAA_AP_RUN", "/var/run/waa-ap");
    snprintf(ap, sizeof ap, "%s/hostapd.child", run);
    if (read_text(ap, id, sizeof id) < 0)
        *id = 0;
    int once = strcmp(id, probe_ap) != 0;
    snprintf(probe_ap, sizeof probe_ap, "%s", id);
    snprintf(skip, sizeof skip, "%s%s%s", probe_off & PROBE_STA ? "sta " : "", probe_off & PROBE_RTT ? "rtt " : "",
             probe_off & PROBE_NOISE ? "noise" : "");
    if (wl.phone)
        snprintf(phone, sizeof phone, "%u.%u.%u.%u", wl.phone & 255, wl.phone >> 8 & 255,
                 wl.phone >> 16 & 255, wl.phone >> 24);
    snprintf(ctrl, sizeof ctrl, "%s/control", run);
    int f[2];
    if (pipe2(f, O_CLOEXEC | O_NONBLOCK))
        return;
    pid_t parent = getpid();
    pid_t p = fork();
    if (!p) {
        setpgid(0, 0); /* sh and its commands go together */
        int null = open("/dev/null", O_RDWR);
        if (dup2(f[1], 1) < 0 || null < 0 || dup2(null, 0) < 0 || dup2(null, 2) < 0)
            _exit(126);
        for (int fd = 3; fd < 1024; fd++)
            close(fd);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
            _exit(1);
        if (nice(19) < 0) {}
        alarm(PROBE_LIMIT_S);
        execl("/bin/sh", "sh", "-c", probe_script, "radio", skip, phone, once ? "1" : "0", ctrl,
              setting("WAA_WLAN_SYS", "/sys/class/net/wlan0"), (char *)NULL);
        _exit(127);
    }
    close(f[1]);
    if (p < 0) {
        close(f[0]);
        note("radio probe_fork_failed errno=%d", errno);
        return;
    }
    probe = p;
    probe_fd = f[0];
    probe_used = 0;
}

static void probe_read(void)
{
    ssize_t n = -1;
    while (probe_fd >= 0 && (n = read(probe_fd, probe_out + probe_used,
                                      sizeof probe_out - 1 - probe_used)) > 0)
        probe_used += (size_t)n;
    if (probe_fd >= 0 && (n == 0 || probe_used >= sizeof probe_out - 1)) {
        close(probe_fd);
        probe_fd = -1;
        probe_rows();
    }
    if (probe > 0 && probe_fd < 0 && waitpid(probe, NULL, WNOHANG) == probe)
        probe = 0;
}

/* A probe still running at the next minute or the session's end goes with
   its process group; its partial output is not written. */
void radio_probe_stop(void)
{
    if (probe_fd >= 0) {
        close(probe_fd);
        probe_fd = -1;
        if (probe > 0)
            note("radio probe=stopped");
    }
    if (probe > 0) {
        kill(-probe, SIGKILL);
        kill(probe, SIGKILL);
        int64_t end = wpp_now_ms() + 500;
        while (waitpid(probe, NULL, WNOHANG) == 0 && wpp_now_ms() < end)
            poll(NULL, 0, 20);
        probe = 0;
    }
    probe_used = 0;
}

/* Every loop pass (main.c). until: NULL outside a wireless session. */
void link_tick(int64_t *until)
{
    probe_read();
    if (!wl.on || !until)
        return;
    int64_t now = wpp_now_ms();
    if (now >= wl.next) {
        link_second(now);
        wl.next = now + 1000;
    }
    if (wl.next < *until)
        *until = wl.next;
}

/* Each CPU line's delta since the previous sample, one row: name=user,nice,system,idle,iowait,irq,
   softirq,steal (a line whose counters went back is left out). */
static void cpu_row(const char *transport, const struct snapshot *now, const struct snapshot *start)
{
    char row[384];
    int at = snprintf(row, sizeof row, "cpu transport=%s elapsed_ms=%lld", transport,
                      (long long)(now->time - start->time)), any = 0;
    for (unsigned i = 0; i < now->cpus && i < start->cpus && at < (int)sizeof row - 100; i++) {
        if (strcmp(now->cpu[i].name, start->cpu[i].name))
            continue;
        ticks t[8];
        int valid = 1;
        for (unsigned j = 0; j < 8; j++) {
            valid &= now->cpu[i].ticks[j] >= start->cpu[i].ticks[j];
            t[j] = now->cpu[i].ticks[j] - start->cpu[i].ticks[j];
        }
        if (valid) {
            at += snprintf(row + at, sizeof row - at, " %s=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu", now->cpu[i].name,
                           t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]);
            any = 1;
        }
    }
    if (any)
        note_detail("%s", row);
}

/* The sampled tasks' CPU ticks since the previous sample, one row: n= tasks present in both samples,
   then comm:utime/stime of those with any tick, the most first; a task without ticks is left out, and
   +k counts any the row had no room for. */
static void task_row(const char *transport, const struct snapshot *now, const struct snapshot *start)
{
    struct {
        const char *comm;
        ticks user, system;
        int watched;
    } d[32];
    unsigned n = 0, busy = 0;
    for (unsigned i = 0; i < now->tasks; i++)
        for (unsigned j = 0; j < start->tasks; j++) {
            const struct task *t = &now->task[i], *old = &start->task[j];
            if (t->pid == old->pid && t->born == old->born && !strcmp(t->comm, old->comm)) {
                n++;
                if (t->user != old->user || t->system != old->system) {
                    d[busy].comm = t->comm;
                    d[busy].user = t->user - old->user;
                    d[busy].system = t->system - old->system;
                    d[busy++].watched = t->watched;
                }
                break;
            }
        }
    if (!n)
        return;
    for (unsigned i = 1; i < busy; i++) /* the most ticks first */
        for (unsigned j = i; j > 0 && d[j].user + d[j].system > d[j - 1].user + d[j - 1].system; j--) {
            __typeof__(d[0]) x = d[j];
            d[j] = d[j - 1];
            d[j - 1] = x;
        }
    char row[384];
    int at = snprintf(row, sizeof row, "task transport=%s n=%u ticks=", transport, n);
    unsigned i;
    for (i = 0; i < busy && i < 4 && at < (int)sizeof row - 64; i++)
        at += snprintf(row + at, sizeof row - at, "%s%s:%llu/%llu", i ? "," : "", d[i].comm, d[i].user, d[i].system);
    /* G8: finish ticks= (its suffix, or "-" with no busy task) before top= is appended */
    if (i < busy)
        at += snprintf(row + at, sizeof row - at, ",+%u", busy - i);
    else if (!busy)
        at += snprintf(row + at, sizeof row - at, "-");
    /* H9: the three busiest tasks we do NOT watch (the decode thread can be
     * anonymous): from the same minute /proc walk, no extra scan. C6: ranked over
     * every process of the walk, not only the threads this row keeps. */
    struct {
        const char *comm;
        ticks cpu;
    } top[3] = {{0, 0}, {0, 0}, {0, 0}};
    for (unsigned j = 0; j < busy + now->others; j++) {
        const char *comm = NULL;
        ticks cpu = 0;
        if (j < busy) {
            if (d[j].watched)
                continue;
            comm = d[j].comm, cpu = d[j].user + d[j].system;
        } else {
            const __typeof__(now->other[0]) *o = &now->other[j - busy];
            for (unsigned k = 0; k < start->others; k++)
                if (start->other[k].pid == o->pid && start->other[k].born == o->born) {
                    if (o->cpu > start->other[k].cpu)
                        comm = o->comm, cpu = o->cpu - start->other[k].cpu;
                    break;
                }
        }
        if (!comm)
            continue;
        for (unsigned k = 0; k < 3; k++)
            if (!top[k].comm || cpu > top[k].cpu) {
                for (unsigned m = 2; m > k; m--)
                    top[m] = top[m - 1];
                top[k].comm = comm, top[k].cpu = cpu;
                break;
            }
    }
    if (at < (int)sizeof row - 80)
        for (unsigned k = 0; k < 3 && top[k].comm; k++)
            at += snprintf(row + at, sizeof row - at, "%s%s:%llu", k ? "," : " top=", top[k].comm, top[k].cpu);
    note_detail("%s", row);
}

void resource_sample(const char *transport, enum sample_point point)
{
    struct snapshot *start = !strcmp(transport, "wired") ? &wired : &wireless;
    video_sample(transport, point); /* video.c: the preload's video rows */
    if (start == &wireless) {
        if (point == SAMPLE_ACTIVE)
            link_start();
        else if (point == SAMPLE_END)
            link_end();
        else
            link_minute();
    }
    struct snapshot now = { .time = wpp_now_ms() };
    const char *label = point == SAMPLE_ACTIVE ? "active" : point == SAMPLE_END ? "end" : "minute";
    host_sample(transport, label, &now);
    /* An end within 10 s of the previous sample (a minute just written, or a session of a few seconds:
       reconnects come in bursts) writes no counter detail again, only memory with its high-water marks. */
    int brief = point == SAMPLE_END && now.time - start->time < 10000;
    if (!brief) {
        network_sample(transport);
        irq_sample(transport, &now, point == SAMPLE_ACTIVE ? NULL : start);
    }
    task_sample(&now);
    if (point != SAMPLE_ACTIVE) {
        memcpy(now.shown, start->shown, sizeof now.shown);
        now.nshown = start->nshown;
    }
    memory_row(transport, point == SAMPLE_MINUTE ? NULL : label, &now);
    if (point == SAMPLE_ACTIVE) {
        *start = now;
        return;
    }
    if (!brief) {
        cpu_row(transport, &now, start);
        task_row(transport, &now, start);
    }
    *start = now;
}

/* One-off samples (first AP ready, exit): host and per-process memory only,
   never a delta baseline for a session. */
void resource_point(const char *label)
{
    static struct snapshot once;
    memset(&once, 0, sizeof once);
    once.time = wpp_now_ms();
    host_sample("ap", label, &once);
    task_sample(&once);
    memory_row("ap", label, &once);
}

/* The executable's own digest prefix identifies the exact build installed. */
const char *build_id(void)
{
    static char id[13];
    char digest[65];
    if (!*id)
        snprintf(id, sizeof id, "%.12s", waa_sha256_file("/proc/self/exe", digest) ? digest : "unknown");
    return id;
}

/* Clock anchor, the inherited stack limit (init_cmu sets 128 KiB) and whether
   PATH was set: once per daemon start (adv1 C4/C10). */
void startup_rows(void)
{
    char clock[128];
    clock_row(clock, sizeof clock);
    note("%s", clock);
    struct rlimit stack;
    long kib = getrlimit(RLIMIT_STACK, &stack) ? -2
               : stack.rlim_cur == RLIM_INFINITY ? -1 : (long)(stack.rlim_cur / 1024);
    note("limits stack_kib=%ld path=%s", kib, getenv("PATH") ? "set" : "unset");
}
