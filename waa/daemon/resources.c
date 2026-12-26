#define _GNU_SOURCE
#include <time.h>
#include "daemon.h"
#include "service.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <linux/netlink.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../shim/sha256.h"
#include "video.h"
#include "fwread.h"
#include "swin.h"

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
    ticks count, reported;
    int missing;
};
struct irq_window {
    struct irq lines[16];
    unsigned n;
    int64_t since, through;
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
    struct {
        long pid, rss;
    } shown[16];
    unsigned cpus, tasks, nshown;
    int have_drops;
    long long rx_drops, tx_drops; /* last successfully written for this session */
    int64_t time;
};
enum { MEMORY_STEP_KIB = 256 };
static struct snapshot wireless, wired;

/* Prefix for the eight transport-scoped measurements. */
const char *measurement_transport(const char *transport)
{
    if (!strcmp(transport, "wired")) return "transport=wired ";
    if (!strcmp(transport, "ap")) return "transport=ap ";
    return "";
}

static FILE *proc_file(const char *name)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", setting("WAA_PROC", "/proc"), name) >=
        (int)sizeof path)
        return NULL;
    return fopen(path, "r");
}

/* Stock bluetoothSco and bluetoothScoWB capture both use hw:1,0.
 * Keep recent coverage for link and producer windows with different boundaries. */
enum { HFP_SPANS = 16, HFP_TICK_MS = 1000, HFP_MAX_STEP_MS = 2000, HFP_OPEN_GRACE_MS = 120000 };
enum hfp_card { HFP_CARD_UNKNOWN, HFP_CARD_BT, HFP_CARD_OTHER };
static const char *const hfp_card_name[] = {"unknown", "ok", "mismatch"};
struct hfp_span { long long from, to; };
struct hfp_history {
    struct hfp_span span[HFP_SPANS];
    unsigned last;
};
static struct {
    long long sampled;
    int state, reported;
    enum hfp_card card;
    struct hfp_history clear, open;
} hfp = {.state = -1};

static enum hfp_card hfp_card_read(void)
{
    FILE *fp = proc_file("asound/cards");
    if (!fp)
        return HFP_CARD_UNKNOWN;
    char line[256];
    enum hfp_card card = HFP_CARD_UNKNOWN;
    while (fgets(line, sizeof line, fp)) {
        int index, at = 0;
        if (sscanf(line, " %d [%*[^]]]:%n", &index, &at) != 1 || !at || index != 1)
            continue;
        const char *name = strstr(line + at, " - ");
        if (name && strchr(name, '\n'))
            card = !strcmp(name + 3, "wl1285q-audio\n") ? HFP_CARD_BT : HFP_CARD_OTHER;
        break;
    }
    fclose(fp);
    return card;
}

static void hfp_extend(struct hfp_history *history, long long from, long long to)
{
    struct hfp_span *last = &history->span[history->last];
    if (!last->to || last->to < from) {
        history->last = (history->last + 1) % HFP_SPANS;
        last = &history->span[history->last];
        last->from = from;
    }
    last->to = to;
}

static void hfp_sample(long long now, int session_start, int force)
{
    char marker[512];
    int report = 0, fd = -1;
    if (session_start) {
        enum hfp_card card = hfp_card_read();
        if (hfp.card != card) {
            memset(&hfp, 0, sizeof hfp);
            hfp.card = card;
            hfp.state = -1;
        }
    }
    if (session_start && !hfp.reported) {
        /* The shim directory is on the stock boot's /tmp tmpfs. */
        if (snprintf(marker, sizeof marker, "%s/hfp-source-seen-%s", setting("WAA_DIR", "/tmp/waa"),
                     hfp_card_name[hfp.card]) <
            (int)sizeof marker) {
            fd = open(marker, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd >= 0)
                close(fd);
            else if (errno == EEXIST)
                hfp.reported = 1;
        }
        report = !hfp.reported;
    }
    if (!report && hfp.card != HFP_CARD_BT)
        return;
    if (!report && !force && hfp.sampled && now - hfp.sampled < HFP_TICK_MS)
        return;
    const char *pcm = "asound/card1/pcm0c/sub0/hw_params";
    FILE *fp = hfp.card == HFP_CARD_BT ? proc_file(pcm) : NULL;
    char line[40], exists = '?';
    const char *first = "-";
    int state = -1, readable = 0;
    if (fp) {
        exists = '1';
        if (fgets(line, sizeof line, fp)) {
            readable = 1;
            if (!strcmp(line, "closed\n"))
                state = 0, first = "closed";
            else if (!strncmp(line, "access: ", 8))
                state = 1, first = "access";
            else if (!strcmp(line, "no setup\n"))
                state = 1, first = "no-setup";
            else
                first = "other";
        } else if (feof(fp)) {
            readable = 1;
            first = "empty";
        }
        fclose(fp);
    } else if (report) {
        char path[PATH_MAX];
        struct stat st;
        if (snprintf(path, sizeof path, "%s/%s", setting("WAA_PROC", "/proc"), pcm) < (int)sizeof path) {
            if (!stat(path, &st))
                exists = '1';
            else if (errno == ENOENT || errno == ENOTDIR)
                exists = '0';
        }
    }
    if (report) {
        hfp.reported = note("hfp_source exists=%c readable=%d first=%s card=%s",
                            exists, readable, first, hfp_card_name[hfp.card]);
        if (!hfp.reported && fd >= 0)
            unlink(marker);
    }
    int nearby = hfp.sampled && now - hfp.sampled <= HFP_MAX_STEP_MS;
    if (state == 0) {
        struct hfp_span *open = &hfp.open.span[hfp.open.last];
        if (open->to > now)
            open->to = now;
        hfp_extend(&hfp.clear, nearby && hfp.state == 0 ? hfp.sampled : now, now);
    }
    if (state == 1)
        hfp_extend(&hfp.open, nearby ? hfp.sampled : now - HFP_TICK_MS, now + HFP_OPEN_GRACE_MS);
    hfp.state = state;
    hfp.sampled = now;
}

/* A witnessed opening takes precedence. Idle requires coverage of the entire interval. */
static int hfp_coverage(long long from, long long to)
{
    if (hfp.card != HFP_CARD_BT || from >= to)
        return -1;
    for (unsigned i = 0; i < HFP_SPANS; i++) {
        const struct hfp_span *span = &hfp.open.span[i];
        if (span->to > from && span->from < to)
            return 1;
    }
    for (unsigned i = 0; i < HFP_SPANS; i++) {
        const struct hfp_span *span = &hfp.clear.span[i];
        if (span->to && span->from <= from && span->to >= to)
            return 0;
    }
    return -1;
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

static void tcp_options(char *out, size_t cap);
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
    if (!strcmp(point, "active") && !strcmp(transport, "wireless"))
        tcp_options(temp, sizeof temp);
    long hz = sysconf(_SC_CLK_TCK);
    char frequency[32] = "";
    if (hz != 100)
        snprintf(frequency, sizeof frequency, " hz=%ld", hz);
    note("resources %ssample=%s load=%s,%s,%s free_buf_cache_kib=%ld%s "
         "self_ms=%lld logw=%u/%lld%s",
         measurement_transport(transport), point, load[0], load[1], load[2], available_kib(),
         frequency, self_ms, stalls, longest, temp);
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

static void network_sample(const char *transport, struct snapshot *now, const struct snapshot *base)
{
    long long rx = wlan_counter("rx_dropped"), tx = wlan_counter("tx_dropped");
    char rx_field[40] = "", tx_field[40] = "";
    if (!base || !base->have_drops || rx != base->rx_drops)
        snprintf(rx_field, sizeof rx_field, " rx_drops=%lld", rx);
    if (!base || !base->have_drops || tx != base->tx_drops)
        snprintf(tx_field, sizeof tx_field, " tx_drops=%lld", tx);
    if (note_detail("wlan %srx_bytes=%lld rx_packets=%lld%s tx_bytes=%lld tx_packets=%lld%s",
                    measurement_transport(transport), wlan_counter("rx_bytes"), wlan_counter("rx_packets"),
                    rx_field, wlan_counter("tx_bytes"), wlan_counter("tx_packets"), tx_field)) {
        now->have_drops = 1;
        now->rx_drops = rx;
        now->tx_drops = tx;
    } else if (base) {
        now->have_drops = base->have_drops;
        now->rx_drops = base->rx_drops;
        now->tx_drops = base->tx_drops;
    }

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
    note_detail("tcp %sin_segs=%lld out_segs=%lld retrans_segs=%lld", measurement_transport(transport), in, out, retrans);
}

/* Keep the minute reads so a reset or a disappearing controller starts a new
   named baseline even when it falls between delta rows. */
static int irq_read(const char *transport, struct irq_window *w)
{
    FILE *fp = proc_file("interrupts");
    if (!fp)
        return 0;
    struct irq seen[sizeof w->lines / sizeof *w->lines];
    unsigned n = 0, matched = 0;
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
        const struct irq *old = NULL;
        for (unsigned j = 0; j < w->n; j++) {
            if (w->lines[j].irq != irq)
                continue;
            matched |= 1u << j;
            if (!w->lines[j].missing && w->lines[j].count <= count)
                old = &w->lines[j];
            break;
        }
        if (!old && !note_detail("irq %sirq=%u count=%llu name=%s", measurement_transport(transport), irq, count, p))
            continue; /* retry the total before writing any deltas from it */
        if (n < sizeof seen / sizeof *seen)
            seen[n++] = (struct irq){irq, count, old ? old->reported : count, 0};
    }
    int ok = cpus && !ferror(fp);
    fclose(fp);
    if (ok) {
        /* A removed device can still have an increase due at the next write. */
        for (unsigned j = 0; j < w->n && n < sizeof seen / sizeof *seen; j++) {
            if (!(matched & (1u << j)) && w->lines[j].count != w->lines[j].reported) {
                seen[n] = w->lines[j];
                seen[n++].missing = 1;
            }
        }
        memcpy(w->lines, seen, n * sizeof *seen);
        w->n = n;
    }
    return ok;
}

static void irq_sample(const char *transport, enum sample_point point, int64_t now, unsigned minutes)
{
    static struct irq_window wireless_irqs, wired_irqs;
    struct irq_window *w = !strcmp(transport, "wired") ? &wired_irqs : &wireless_irqs;
    if (point == SAMPLE_ACTIVE)
        *w = (struct irq_window){.since = now, .through = now};
    if (irq_read(transport, w))
        w->through = now;
    else if (w->through == w->since)
        return;
    if (point == SAMPLE_ACTIVE || (point == SAMPLE_MINUTE && minutes % 5))
        return;

    /* The car's seven controllers fit in one row. Split a wider list between
       complete pairs and advance only the counters the writer accepted. */
    unsigned next = 0;
    do {
        char row[352];
        int at = snprintf(row, sizeof row, "irq %selapsed_ms=%lld d=", measurement_transport(transport),
                          (long long)(w->through - w->since));
        unsigned first = next;
        int any = 0;
        for (; next < w->n && at < (int)sizeof row - 33; next++) {
            const struct irq *v = &w->lines[next];
            if (v->count != v->reported) {
                at += snprintf(row + at, sizeof row - at, "%s%u:%llu", any ? "," : "", v->irq, v->count - v->reported);
                any = 1;
            }
        }
        if (!note_detail("%s%s", row, any ? "" : "-"))
            return;
        for (unsigned i = first; i < next; i++)
            w->lines[i].reported = w->lines[i].count;
    } while (next < w->n);
    w->since = w->through;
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
    int at = label ? snprintf(row, sizeof row, "memory %ssample=%s kib=", measurement_transport(transport), label)
                   : snprintf(row, sizeof row, "memory %srss_kib=", measurement_transport(transport)), any = 0;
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
                      !strcmp(comm, "hostapd") || !strcmp(comm, "udhcpd") || !strcmp(comm, "waa-guard") ||
                      !strcmp(comm, "waa-dhcp"); /* the native DHCP child names itself (ap_dhcp) */
        ticks f[3] = {0}; /* utime, stime, starttime (fields 14, 15, 22) */
        char *save = NULL, *token = strtok_r(end + 1, " ", &save);
        int field = 3;
        for (; token && field <= 22; field++, token = strtok_r(NULL, " ", &save))
            if (field == 14 || field == 15 || field == 22)
                f[field == 14 ? 0 : field == 15 ? 1 : 2] = strtoull(token, NULL, 10);
        if (!watched && !strstr(comm, "wl12") && !strstr(comm, "sdio") && strncmp(comm, "ksoftirqd/", 10)) {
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
        if (field > 22) {
            t->user = f[0];
            t->system = f[1];
            t->born = f[2];
            snprintf(t->comm, sizeof t->comm, "%.31s", comm);
            snap->tasks++;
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
/* TCPSpuriousRTOs (a timeout F-RTO found spurious), TCPDSACKRecv (the phone reported a duplicate: a
   retransmission that was not needed), TCPLossUndo (a loss recovery undone by timestamps or DSACK): the car's
   3.0.35 has all three (its kernel image's MIB names); a kernel without one leaves its field out. */
static const char *const tcpx_key[] = {"TCPOFOQueue", "DelayedACKs", "TCPTimeouts",
                                       "TCPFastRetrans", "PruneCalled", "TCPBacklogDrop",
                                       "TCPSpuriousRTOs", "TCPDSACKRecv", "TCPLossUndo"};
static const char *const tcpx_name[] = {"ofo", "dack", "to", "fr", "prune", "bldrop", "srto", "dsack", "lundo"};
static const unsigned bca_ids[] = {1, 2, 4, 6, WAA_SERVICE_ID};
static long bca_status[] = {-1, -1, -1, -1, -1};

enum { NTCPX = sizeof tcpx_key / sizeof *tcpx_key };
struct receiver_tuple { unsigned local, phone, lport, rport; };
static struct receiver_tuple conn; /* stays in memory from the accept through the projection */
static struct {
    int on, mounted;
    int have_bca;
    long shown_bca[sizeof bca_ids / sizeof *bca_ids];
    int64_t next, last_ms;
    long long last_rx;
    unsigned kbps[LINK_SECONDS], n;
    unsigned rxq_max, rxq_n, ps_set, ps_n, txq_max, bt_set, bt_n;
    unsigned long long rxq_sum, txq_sum;
    int diag;                     /* inet_diag netlink socket + 1; 0 none */
    unsigned misses;              /* consecutive seconds without an answer for that tuple */
    unsigned diag_seq;
    long long cpu_ms;             /* getrusage user+system at the last minute row */
    long long tcpx[NTCPX], tcpx_at;
    char debugfs[256], phy[32], sta[64]; /* sta: the station's directory name, memory only */
    long long stac[5];                    /* its mac80211 counters at the last link row (-1 unread) */
    char assoc[320];                      /* the last radio_assoc row */
    int opt;                              /* tcpi_options at the session's first lookup (-1 none) */
    int opt_pending;                      /* the active row had no options to report */
    int64_t data_at;                      /* when the phone's last data arrived, from the newest answer (0 none) */
    int64_t next_state;                   /* the next driver_state read (every 10 s) */
    int ps_now, bt_now;                   /* that read's power-save and Bluetooth bits (-1 none yet) */
    int64_t state_at;                     /* its time */
    int sig_min, sig_max, sig_sum;        /* last_signal at those reads, dBm; sig_n samples */
    unsigned sig_n;
    /* the power-save map at 2 Hz (ps_tick): samples, at 1, 0->1 edges, with a wl12xx interrupt since the sample
       before (the driver refreshes its cached copy only on an interrupt), with the host's ap_ps_map set */
    int64_t next_ps;
    int ps_last, minute_due;              /* the previous sample's bit (-1 none); the 10 s figures are due */
    long long irq_last;                   /* wl12xx's interrupt count at the previous sample (-1 none) */
    unsigned p2_n, p2_one, p2_edge, p2_fresh, p2_host;
    int assoc_due;                        /* a new station: the next probe asks hostapd for its STA facts */
} wl;
/* The chip's and the driver's statistics (wl12xx debugfs; README "Reading a parked trial"): fw-statistics/
   isr_pci_pm (in this firmware the aggregate count of transmit exchanges that EXPIRED, beacons that missed their
   20 ms budget among them: the stock name is misleading), fw-statistics/rx_fcs_err, fw-statistics/event_tx_stuck,
   and the driver's retry_count and excessive_retries. All five are cumulative counters on this image: the
   debugfs reader copies the chip's statistics word (stock wl12xx.ko's rx_fcs_err_read calls
   wl1271_debugfs_update_stats under wl->mutex and does not clear it; the car's wlfw fcs divided by rd rose
   3.2k -> 90.6k), and the driver's two counters are its own running totals. Every fx field is therefore the
   change between two fresh reads, never the value one read answered. A fw-statistics read makes the driver send
   one command to the chip under its mutex (wl1271_debugfs_update_stats), and it answers from its copy for 1 s
   after that: read once a minute and at a stall's start and end, never twice within FWS_FRESH_MS (a read sooner
   would be its copy). */
enum { FWS_N = 5, FWS_FRESH_MS = 1050, FWS_STALL_READS = 10 };
static const char *const fws_file[FWS_N] = {"fw-statistics/isr_pci_pm", "fw-statistics/rx_fcs_err",
                                            "fw-statistics/event_tx_stuck", "retry_count", "excessive_retries"};
static struct {
    long long v[FWS_N], base[FWS_N]; /* the latest fresh read (-1 unread); at the last minute row */
    long long last[FWS_N];           /* last readable value per field, across missing intermediate reads */
    long long stall_base[FWS_N];     /* start of the current stall, used only with a valid start timestamp */
    int64_t at;                      /* the latest fresh read (0 none) */
    unsigned reads, max_ms, stall_reads;
} fws;
/* Every fx delta saturates at seven characters, so five fields fit the row budget whatever the counter
   holds. 999999+ means "at least a million", not a measurement of the excess. */
static int fx_append(char *o, size_t cap, long long start, long long end, unsigned i)
{
    const char *sep = i ? "/" : "";
    if (start < 0 || end < start)
        return snprintf(o, cap, "%s-", sep);
    long long d = end - start;
    if (d >= 1000000)
        return snprintf(o, cap, "%s999999+", sep);
    return snprintf(o, cap, "%s%lld", sep, d);
}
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
static int wl_state; /* the TCP state of the latest receiver_rxq answer (diag_query) */
static pid_t probe;
static int probe_fd = -1;
static unsigned probe_off;
static char probe_out[1024], probe_ap[64] = "\n";
static size_t probe_used;

static void netstat_read(const char *const *names, unsigned count, long long *out)
{
    for (unsigned i = 0; i < count; i++)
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
            for (unsigned i = 0; i < count; i++)
                if (!strcmp(key, names[i]))
                    out[i] = strtoll(val, NULL, 10);
        break;
    }
    fclose(fp);
}
static void tcpx_read(long long out[NTCPX])
{
    netstat_read(tcpx_key, NTCPX, out);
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
    if (fresh) {
        station_counters(wl.stac), wl.assoc_due = 1; /* a new station: its counters' baseline, its STA facts */
        fwr_peer_row(); /* what it negotiated (the diagnostic driver only) */
    }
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
/* One read: ps the power-save bit (-1 no such line), bt bit 11 (-1 no flags line), txq the host's queues
   (tx_queue_count[0..3]) and alloc the frames inside the firmware (tx_allocated_pkts[0..3], the driver's
   count of packets it handed to the firmware and the firmware has not completed; the stock wl12xx.ko's
   format strings name both arrays). 0: no file. */
struct fw {
    int ps, bt, hps; /* hps: the host's ap_ps_map (-1 no such line) */
    unsigned txq, alloc;
    unsigned frames, available, charged, busy; /* driver TX IDs, blocks and FW_TX_BUSY (flag 7) */
};
static int fw_read(struct fw *f, int periodic)
{
    char path[PATH_MAX], text[4096];
    f->ps = f->bt = f->hps = -1;
    f->txq = f->alloc = 0;
    f->frames = f->available = f->charged = f->busy = UINT_MAX;
    if (!*wl.debugfs)
        return 0;
    snprintf(path, sizeof path, "%s/ieee80211/%s/wl12xx/driver_state", wl.debugfs, wl.phy);
    if ((periodic ? fwr_read_state(path, text, sizeof text) : fwr_read_file(path, text, sizeof text)) <= 0)
        return 0; /* also a read the driver holds (a recovery): this sample is missing */
    for (char *save, *l = strtok_r(text, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char *v = strstr(l, " = ");
        if (!v)
            continue;
        if (!strncmp(l, "ap_fw_ps_map ", 13))
            f->ps = strtoull(v + 3, NULL, 0) != 0;
        else if (!strncmp(l, "ap_ps_map ", 10))
            f->hps = strtoull(v + 3, NULL, 0) != 0;
        else if (!strncmp(l, "tx_queue_count", 14))
            f->txq += (unsigned)strtoul(v + 3, NULL, 0);
        else if (!strncmp(l, "tx_allocated_pkts", 17))
            f->alloc += (unsigned)strtoul(v + 3, NULL, 0);
        else if (!strncmp(l, "tx_frames_cnt ", 14))
            f->frames = (unsigned)strtoul(v + 3, NULL, 0);
        else if (!strncmp(l, "tx_blocks_available ", 20))
            f->available = (unsigned)strtoul(v + 3, NULL, 0);
        else if (!strncmp(l, "tx_allocated_blocks ", 20))
            f->charged = (unsigned)strtoul(v + 3, NULL, 0);
        else if (!strncmp(l, "flags ", 6)) {
            unsigned long flags = strtoul(v + 3, NULL, 0);
            f->bt = (int)(flags >> 11 & 1);
            f->busy = (unsigned)(flags >> 7 & 1);
        }
    }
    return 1;
}
/* The 10 s read's share of the minute's samples (a stall's read serves it while a stall runs). */
static void fw_minute(const struct fw *f, int64_t now)
{
    if (f->bt >= 0) {
        wl.bt_set += (unsigned)f->bt;
        wl.bt_n++;
    }
    if (f->ps < 0)
        return;
    wl.ps_now = f->ps;
    wl.bt_now = f->bt;
    wl.state_at = now;
    wl.ps_set += (unsigned)f->ps;
    wl.ps_n++;
    wl.txq_sum += f->txq;
    if (f->txq > wl.txq_max)
        wl.txq_max = f->txq;
}
/* wl12xx's interrupt count, the "wl12xx" line of /proc/interrupts summed over the CPUs (-1 none) */
static long long wl_irq(void)
{
    FILE *fp = proc_file("interrupts");
    char line[512];
    long long n = -1;
    while (fp && fgets(line, sizeof line, fp)) {
        if (!strstr(line, "wl12xx") || !strchr(line, ':'))
            continue;
        char *p = strchr(line, ':') + 1, *end;
        for (n = 0;; p = end) {
            long long v = strtoll(p, &end, 10);
            if (end == p)
                break;
            n += v;
        }
        break;
    }
    if (fp)
        fclose(fp);
    return n;
}
/* One 2 Hz sample's accounting (ps_tick, or a stall's read); *fresh: '1' wl12xx interrupted since the previous
   sample, '0' not, '-' unknown */
static void ps_account(const struct fw *f, char *fresh)
{
    long long irq = wl_irq();
    *fresh = irq < 0 || wl.irq_last < 0 ? '-' : irq != wl.irq_last ? '1' : '0';
    if (irq >= 0)
        wl.irq_last = irq;
    if (f->ps < 0)
        return;
    wl.p2_n++;
    wl.p2_one += (unsigned)f->ps;
    wl.p2_edge += f->ps && wl.ps_last == 0;
    wl.p2_fresh += *fresh == '1';
    wl.p2_host += f->hps > 0;
    wl.ps_last = f->ps;
}
static int64_t real_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
/* Use a fresh snapshot at this boundary or take one. A capped stall cannot claim a cached endpoint. */
static int fws_read(int64_t now, int stall)
{
    if (!*wl.debugfs || (stall && fws.stall_reads >= FWS_STALL_READS))
        return 0;
    if (fws.at && now - fws.at <= FWS_FRESH_MS)
        return 1;
    char path[PATH_MAX], text[32];
    int64_t t0 = real_ms();
    int any = 0;
    for (unsigned i = 0; i < FWS_N; i++) {
        fws.v[i] = -1;
        if (snprintf(path, sizeof path, "%s/ieee80211/%s/wl12xx/%s", wl.debugfs, wl.phy, fws_file[i]) <
                (int)sizeof path && fwr_read_file(path, text, sizeof text) > 0)
            fws.v[i] = strtoll(text, NULL, 10), any = 1;
        if (fws.v[i] < 0)
            continue;
        if (fws.v[i] < fws.last[i]) {
            fws.base[i] = -1;
            fws.stall_base[i] = -1;
        }
        fws.last[i] = fws.v[i];
    }
    if (!any)
        return 0; /* no such files: n/a, never retried faster than the minute */
    unsigned ms = (unsigned)(real_ms() - t0);
    fws.at = now;
    fws.reads++;
    fws.stall_reads += stall != 0;
    if (ms > fws.max_ms)
        fws.max_ms = ms;
    return 1;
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

/* Every 10 s of a wireless session: the diagnostic driver's node (fwread.c) and, while CMU TUNE's selector
   waits for it, the station's traffic both ways (its confirmation). Nothing without the diagnostic driver. */
static void radio_ten_seconds(int64_t now)
{
    fwr_diag_sample(now);
    if (!*wl.sta || !fwr_confirm_due())
        return;
    char dir[PATH_MAX], text[32];
    long long rxtx[2] = {-1, -1};
    if (snprintf(dir, sizeof dir, "%s/ieee80211/%s/netdev:wlan0/stations/%s", wl.debugfs, wl.phy, wl.sta) <
        (int)sizeof dir) {
        if (read_small(dir, "rx_bytes", text, sizeof text) > 0)
            rxtx[0] = strtoll(text, NULL, 0);
        if (read_small(dir, "tx_bytes", text, sizeof text) > 0)
            rxtx[1] = strtoll(text, NULL, 0);
    }
    fwr_confirm(wl.sta, rxtx);
}

/* The receiver's established connection in /proc/net/tcp (one walk of the
   kernel's tables): its address pair stays in memory. Only one on
   the AP's own address (WAA_AP_IP, as listen.c binds it): another flow on the
   receiver's port (a wired or loopback peer) is not the phone's (adv14 C1). */
static struct receiver_tuple receiver_find(void)
{
    FILE *fp = proc_file("net/tcp");
    char line[256];
    struct in_addr ap;
    if (!inet_aton(setting("WAA_AP_IP", "192.168.53.1"), &ap))
        ap.s_addr = 0;
    struct receiver_tuple found = {0};
    while (fp && fgets(line, sizeof line, fp)) {
        unsigned la, lp, ra, rp, st;
        if (sscanf(line, " %*u: %8x:%4x %8x:%4x %2x", &la, &lp, &ra, &rp, &st) == 5 && lp == RECEIVER_PORT &&
            st == 1 && la == ap.s_addr) {
            found = (struct receiver_tuple){la, ra, lp, rp}; /* addresses in memory order */
            break;
        }
    }
    if (fp)
        fclose(fp);
    return found;
}

/* One reader for the whole daemon. Only the coordinator installs a completed
   tuple. A new accept can queue behind an obsolete scan without using its answer. */
enum lookup_kind { NO_LOOKUP, ACCEPT_LOOKUP, LINK_LOOKUP };
static struct {
    pthread_t thread;
    enum lookup_kind running, requested;
    int discard;
    struct receiver_tuple result;
    long long cpu, wall;
} lookup;

static void *read_receiver(void *unused)
{
    (void)unused;
    long long cpu = swin_clock_us(CLOCK_THREAD_CPUTIME_ID), wall = swin_clock_us(CLOCK_MONOTONIC);
    lookup.result = receiver_find();
    lookup.cpu = swin_clock_us(CLOCK_THREAD_CPUTIME_ID) - cpu;
    lookup.wall = swin_clock_us(CLOCK_MONOTONIC) - wall;
    return NULL;
}

static long diag_query(struct tcp_now *info, int *state, long *rmem);
static int receiver_options(void)
{
    struct tcp_now t;
    int state;
    return diag_query(&t, &state, NULL) >= 0 && t.valid ? (int)t.options : -1;
}

int receiver_lookup_poll(void)
{
    if (lookup.running) {
        if (pthread_tryjoin_np(lookup.thread, NULL)) return -1;
        if (!lookup.discard) {
            conn = lookup.result;
            wl.misses = 0;
            if (conn.lport && wl.on && wl.opt < 0)
                wl.opt = receiver_options();
            if (lookup.running == ACCEPT_LOOKUP) {
                swin_found(conn.lport != 0, lookup.cpu, lookup.wall);
                if (!conn.lport && wl.on) lookup.requested = LINK_LOOKUP;
            }
        }
        lookup.running = NO_LOOKUP;
        lookup.discard = 0;
    }
    if (lookup.requested) {
        pthread_attr_t attr;
        if (!pthread_attr_init(&attr)) {
            size_t min_stack = PTHREAD_STACK_MIN;
            if (!pthread_attr_setstacksize(&attr, min_stack > 65536 ? min_stack : 65536) &&
                !pthread_create(&lookup.thread, &attr, read_receiver, NULL))
                lookup.running = lookup.requested;
            pthread_attr_destroy(&attr);
        }
        lookup.requested = NO_LOOKUP;
    }
    return lookup.running ? -1 : conn.lport != 0;
}

void receiver_lookup_cancel(void)
{
    lookup.requested = NO_LOOKUP;
    lookup.discard = lookup.running != NO_LOOKUP;
}

static void link_lookup(void)
{
    if (!conn.lport && receiver_lookup_poll() == 0) {
        lookup.requested = LINK_LOOKUP;
        receiver_lookup_poll();
    }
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
/* How long the receiver connection has been dead as last sampled: no inbound data and no ACK from the phone,
   with a retransmission timeout running (tcpi_retransmits); -1 without a session, TCP_INFO or a running RTO. */
static long long dead_for(const struct tcp_now *t)
{
    if (!t->valid || !t->retransmits)
        return -1;
    return t->last_data_recv < t->last_ack_recv ? t->last_data_recv : t->last_ack_recv;
}
long long receiver_dead_ms(void)
{
    if (!wl.on || dead_for(&tcp_last) < 0)
        return -1;
    /* The cache can be a second old or a previous connection's: confirm with one lookup of this session's
       connection now (still established, still dead), before anything is ended on it. */
    if (receiver_rxq() < 0 || wl_state != 1)
        return -1;
    return dead_for(&tcp_last);
}
/* struct tcp_info of 3.0 (include/linux/tcp.h): the bytes state, ca_state, retransmits, probes, backoff,
   options, the window scales, then 32-bit words from offset 8: rto (v[2]), ato, snd_mss, rcv_mss,
   unacked (v[6]), sacked, lost, retrans, fackets, last_data_sent, last_ack_sent, last_data_recv (v[13]),
   last_ack_recv (v[14]), pmtu, rcv_ssthresh, rtt (v[17]), rttvar, snd_ssthresh, snd_cwnd (v[20]), advmss,
   reordering, rcv_rtt, rcv_space, total_retrans (v[25]). */
static void tcp_info_parse(struct tcp_now *n, const unsigned char *a, const unsigned char *end)
{
    n->valid = 0;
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
            n->retransmits = t[2];
            n->backoff = t[4];
            n->options = t[5];
            n->rto_us = v[2];
            n->unacked = v[6];
            n->sacked = v[7];
            n->lost = v[8];
            n->retrans = v[9];
            n->last_data_sent = v[11];
            n->last_data_recv = v[13];
            n->last_ack_recv = v[14];
            n->rtt_us = v[17];
            n->rttvar_us = v[18];
            n->cwnd = v[20];
            n->total_retrans = v[25];
            n->valid = 1;
            return;
        }
        a += (len + 3u) & ~3u;
    }
}
/* One exact lookup of the receiver's connection: its receive queue (-1 when the answer is not that
   established connection), its TCP_INFO in *n and in *state the TCP state the answer gives the requested
   four-tuple (0: no answer for it: gone, or the listener answered). A connection the phone closed first is
   still answered (CLOSE_WAIT 8, LAST_ACK 9, with TCP_INFO), one the car closed first too (FIN_WAIT 4/5,
   TIME_WAIT 6 without it). */
long receiver_rxq(void)
{
    return diag_query(&tcp_last, &wl_state, NULL);
}
/* rmem (the session-start window only): also INET_DIAG_MEMINFO (idiag_ext bit 1 << (1 - 1); 3.0's
   inet_csk_diag_fill copies sk_rmem_alloc, sk_wmem_queued, sk_forward_alloc and sk_wmem_alloc without the
   socket lock), idiag_rmem in *rmem, -1 without the attribute. */
static long diag_query(struct tcp_now *info, int *state, long *rmem)
{
    struct {
        struct nlmsghdr h;
        uint8_t family, src_len, dst_len, ext;
        uint16_t sport, dport;
        uint32_t src[4], dst[4], ifindex, cookie[2], states, dbs;
    } q;
    info->valid = 0;
    *state = 0;
    if (rmem)
        *rmem = -1;
    if (!conn.lport)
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
    q.sport = htons((uint16_t)conn.lport);
    q.dport = htons((uint16_t)conn.rport);
    q.src[0] = conn.local;
    q.dst[0] = conn.phone;
    q.ext = 1 << (2 - 1) | (rmem ? 1 : 0); /* INET_DIAG_INFO, INET_DIAG_MEMINFO */
    q.cookie[0] = q.cookie[1] = ~0u; /* INET_DIAG_NOCOOKIE */
    q.states = ~0u;
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    if (sendto(wl.diag - 1, &q, sizeof q, 0, (struct sockaddr *)&kernel, sizeof kernel) != (ssize_t)sizeof q)
        return -1;
    union {
        struct nlmsghdr h;
        unsigned char b[1024];
    } r;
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
        if (m[0] != AF_INET || memcmp(m + 4, &q.sport, 2) || memcmp(m + 6, &q.dport, 2) || src != conn.local ||
            dst != conn.phone)
            return -1;
        *state = m[1];
        tcp_info_parse(info, r.b + NLMSG_HDRLEN + 72, r.b + r.h.nlmsg_len);
        for (const unsigned char *a = r.b + NLMSG_HDRLEN + 72, *end = r.b + r.h.nlmsg_len; rmem && a + 4 <= end;) {
            uint16_t len, type;
            memcpy(&len, a, 2);
            memcpy(&type, a + 2, 2);
            if (len < 4 || a + len > end)
                break;
            if (type == 1 && len >= 4 + 16) { /* struct inet_diag_meminfo: rmem, wmem, fmem, tmem */
                uint32_t v;
                memcpy(&v, a + 4, 4);
                *rmem = (long)v;
            }
            a += (len + 3u) & ~3u;
        }
        if (m[1] != 1 /* TCP_ESTABLISHED */)
            return -1;
        uint32_t expires, rq;
        memcpy(&expires, m + 52, 4);
        memcpy(&info->wqueue, m + 60, 4); /* established: write_seq - snd_una */
        info->expires_ms = m[2] == 1 && expires <= 120000 ? (int)expires : -1;
        memcpy(&rq, r.b + NLMSG_HDRLEN + 56, sizeof rq); /* inet_diag_msg.idiag_rqueue */
        return rq;
    }
    return -1;
}

/* A fresh accept starts a table walk. Activation reuses its pending or completed lookup.
   Socket samples use the exact query with MEMINFO once the connection is known. */
void swin_find(void)
{
    if (wl.on) {
        swin_found(conn.lport != 0, 0, 0);
        return;
    }
    receiver_lookup_cancel();
    conn = (struct receiver_tuple){0};
    lookup.requested = ACCEPT_LOOKUP;
    receiver_lookup_poll();
}
int swin_socket(struct swin_sock *s)
{
    struct tcp_now t;
    int state;
    memset(s, 0, sizeof *s);
    if (!conn.lport)
        return 0;
    s->rq = diag_query(&t, &state, &s->rmem);
    if (s->rq < 0 || !t.valid)
        return 0;
    s->valid = 1;
    s->dr = t.last_data_recv;
    s->ar = t.last_ack_recv;
    s->unacked = t.unacked;
    s->retransmits = t.retransmits;
    s->total = t.total_retrans;
    return 1;
}
/* The station's mac80211 counters (debugfs_sta.c of 3.0, the stock mac80211.ko's names): each a u32 file the
   kernel's generic debugfs_u32_get serves (simple_attr_read: its own per-open mutex, no driver mutex, rtnl or
   station lock; read from the car's 3.0.35 image). Only during a session: the station is known from link_start. */
int swin_station(long long v[4])
{
    static const char *const leaf[4] = {"rx_packets", "rx_duplicates", "tx_retry_count", "tx_retry_failed"};
    char dir[PATH_MAX], text[32];
    if (!wl.on || !*wl.debugfs || !*wl.sta ||
        snprintf(dir, sizeof dir, "%s/ieee80211/%s/netdev:wlan0/stations/%s", wl.debugfs, wl.phy, wl.sta) >=
            (int)sizeof dir)
        return 0;
    for (unsigned i = 0; i < 4; i++) {
        if (read_small(dir, leaf[i], text, sizeof text) <= 0)
            return 0;
        v[i] = strtoll(text, NULL, 0);
    }
    return 1;
}
void swin_netstat(long long v[4])
{
    static const char *const key[4] = {"TCPDSACKOldSent", "TCPDSACKOfoSent", "TCPTimeouts", "TCPDSACKRecv"};
    netstat_read(key, 4, v);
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

/* Stalls of the receiver connection (the first drive, 2026-11-24: the phone's video stopped arriving for
   0.2-1.7 s many times and once for 4 s, which ended the session). Was the radio firmware HOLDING the car's
   frames for a phone it believed asleep (the phone's bit in ap_fw_ps_map, frames inside the firmware, no
   failed frame; the firmware gives each frame 8.19 s) or were frames LOST and TCP's backoff stretched the
   outage (tcpi_backoff and tcpi_retransmits climbing, frames failed after all retries)? The per-second
   lookup decides when one is in progress: no data from the phone for STALL_QUIET_MS or more
   (tcpi_last_data_recv), or a retransmission timeout running (tcpi_retransmits). Then, for the stall only,
   the same lookup every STALL_POLL_MS, driver_state every STALL_FW_MS (at most STALL_FW_READS: it takes
   the driver mutex wl12xx's receive thread needs; the 10 s read falls on one of these, none extra) and the
   station's mac80211 counters at its start and end; sampling ends with the data, the connection, the
   session, or after STALL_CAP_MS (then no new stall until data flows). Outside a stall nothing more is
   read than before. Each stall is counted on the minute's link row (stall=n/ms/longest); the
   minute's three longest get core rows. The first 64 one-second events per session also qualify for path rows. */
enum { STALL_QUIET_MS = 300, STALL_POLL_MS = 100, STALL_CAP_MS = 15000, STALL_FW_MS = 500, STALL_FW_READS = 20,
       STALL_KEEP = 3, STALL_SESSION = 64, FW_MAX = 99999 };
struct stall {
    long long at, ms;        /* the silence's start (or the detection when data still flowed), its length */
    const char *end;         /* data, cap, gone (the connection), session */
    unsigned bo, rtm, rtx, dr[2], ar[2], una[2], reads, bt;
    int fw[2], hq;           /* frames inside the firmware max/min, host queue max; -1 no read */
    char pool[40];           /* first queued sample with ID and block counts */
    long long sr, sf, ina[2]; /* retries and failures in the stall, inactive_ms at start/end; -1 unread */
    char ps[STALL_FW_READS + 1];
    char psi[STALL_FW_READS + 1]; /* beside each read: wl12xx interrupted since the sample before (1/0/-) */
    unsigned aps;                 /* reads with the host's ap_ps_map set */
    int64_t fx_at;                /* the start read's snapshot (0 none): the end must be a different one */
    char fx[40];                  /* five deltas or "-", then hold and ptx as space permits */
    /* the gate word's samples from 1 s before the stall to its end (diagnostic driver; fwread.c), taken when it
       ends: the ring holds about 32 s and the row is written at the minute's end. 2 Hz: a capped stall's 16 s and
       the second before it. */
    char gate[34];
    long long detected, socket_at, due, ack, ack_from;
    unsigned initial_wqueue;
    struct tcp_now socket;
    long long pic;
};
static struct {
    int on, hold, fw_due;
    int64_t begin, next, next_fw;
    unsigned total0, total;
    long long sta0[3];
    struct stall s, kept[STALL_KEEP], paths[STALL_SESSION];
    unsigned npaths, retained, overflow, budget_drops, reported_overflow;
    unsigned prev_queue;
    long long prev_at;
    struct { int64_t at, end; } intervals[RING];
    unsigned interval_next;
    unsigned nkept, count;
    long long sum_ms, max_ms;
    unsigned to_count;       /* of count: events with a car-side timeout in progress (rtm > 0) */
    long long to_sum_ms;
} st;
static char end_reason[32];

/* tx_retry_count, tx_retry_failed and inactive_ms of the station (mac80211 debugfs_sta.c of 3.0, the stock
   mac80211.ko's names; the link row's sta= reads the first two too) */
static void sta_read(long long out[3])
{
    static const char *const leaf[] = {"tx_retry_count", "tx_retry_failed", "inactive_ms"};
    char dir[PATH_MAX], text[32];
    for (unsigned i = 0; i < 3; i++)
        out[i] = -1;
    if (!*wl.debugfs || !*wl.sta ||
        snprintf(dir, sizeof dir, "%s/ieee80211/%s/netdev:wlan0/stations/%s", wl.debugfs, wl.phy, wl.sta) >=
            (int)sizeof dir)
        return;
    for (unsigned i = 0; i < 3; i++)
        if (read_small(dir, leaf[i], text, sizeof text) > 0)
            out[i] = strtoll(text, NULL, 0);
}

static void stall_track(long long now, const struct tcp_now *t)
{
    struct stall *s = &st.s;
    if (t->backoff > s->bo)
        s->bo = t->backoff;
    if (t->retransmits > s->rtm)
        s->rtm = t->retransmits;
    if (s->ack < 0 && st.prev_at >= s->at && st.prev_queue > t->wqueue) {
        s->ack = now - s->at;
        s->ack_from = st.prev_at - s->at;
    }
    if (!s->socket_at || (s->ack < 0 && t->expires_ms >= 0)) {
        s->socket_at = now;
        s->socket = *t;
        s->due = t->expires_ms >= 0 ? now - s->at + t->expires_ms : -1;
    }
    st.total = t->total_retrans;
    s->dr[1] = t->last_data_recv;
    s->ar[1] = t->last_ack_recv;
    s->una[1] = t->unacked;
}

static void stall_begin(int64_t now, const struct tcp_now *t)
{
    memset(&st.s, 0, sizeof st.s);
    st.on = 1;
    st.begin = now;
    st.next = now + STALL_POLL_MS;
    st.next_fw = now;
    st.s.at = now - (t->last_data_recv >= STALL_QUIET_MS ? t->last_data_recv : 0);
    st.s.detected = now;
    st.s.pic = -1;
    st.s.ack = st.s.ack_from = -1;
    st.s.dr[0] = t->last_data_recv;
    st.s.ar[0] = t->last_ack_recv;
    st.s.una[0] = t->unacked;
    st.s.initial_wqueue = t->wqueue;
    st.s.fw[0] = st.s.fw[1] = st.s.hq = -1;
    /* the retransmissions since the second before (the ring's previous sample): those before the detection */
    st.total0 = t->total_retrans;
    const struct second *prev = ring_n >= 2 ? &ring[(ring_head + 2 * RING - 2) % RING] : NULL;
    if (prev && prev->tcp.valid && prev->tcp.total_retrans <= t->total_retrans)
        st.total0 = prev->tcp.total_retrans;
    sta_read(st.sta0);
    stall_track(now, t);
    /* The start read is taken at detection; at= can be backdated to the silence. A read the ten-read cap
       skipped, or an unreadable one, is no start at all: the row prints - instead of an old snapshot. */
    if (fws_read(now, 1)) {
        st.s.fx_at = fws.at;
        memcpy(fws.stall_base, fws.v, sizeof fws.v);
    }
}

static void stall_end(int64_t now, const char *why, const struct tcp_now *t)
{
    struct stall *s = &st.s;
    st.on = st.fw_due = 0;
    long long end = t && !strcmp(why, "data") ? now - t->last_data_recv : now;
    s->ms = end > s->at ? end - s->at : 0;
    st.intervals[st.interval_next].at = s->at;
    st.intervals[st.interval_next].end = end;
    st.interval_next = (st.interval_next + 1) % RING;
    s->end = why;
    swin_stall(s->at, s->ms, why); /* the session-start window's early stalls (swin.c) */
    if (s->rtm > 0 && s->ms >= 1000 && !strcmp(why, "data"))
        swin_music(end, (unsigned)s->ms, 1);
    s->rtx = st.total >= st.total0 ? st.total - st.total0 : 0;
    long long sta[3];
    sta_read(sta);
    s->sr = sta[0] >= 0 && st.sta0[0] >= 0 && sta[0] >= st.sta0[0] ? sta[0] - st.sta0[0] : -1;
    s->sf = sta[1] >= 0 && st.sta0[1] >= 0 && sta[1] >= st.sta0[1] ? sta[1] - st.sta0[1] : -1;
    s->ina[0] = st.sta0[2];
    s->ina[1] = sta[2];
    strcpy(s->fx, "-");
    if (fwr_stall_gate(s->gate, sizeof s->gate, s->at - 1000, s->at + s->ms) <= 0)
        strcpy(s->gate, "-");
    if (s->ms >= STALL_QUIET_MS && s->fx_at && fws_read(now, 1) && fws.at != s->fx_at) {
        char *o = s->fx;
        for (unsigned i = 0; i < FWS_N; i++) {
            o += fx_append(o, sizeof s->fx - (size_t)(o - s->fx), fws.stall_base[i], fws.v[i], i);
        }
    }
    size_t used = strlen(s->fx);
    fwr_stall_hold(s->fx + used, sizeof s->fx - used, s->at, s->detected, end);
    st.count++;
    st.sum_ms += s->ms;
    if (s->ms > st.max_ms)
        st.max_ms = s->ms;
    if (s->rtm > 0) {        /* a car-side retransmission timeout was seen in progress (the per-stall
                                row's tcp= middle value): the freezes q26f separated from quiet gaps */
        st.to_count++;
        st.to_sum_ms += s->ms;
    }
    if (s->ms < STALL_QUIET_MS)
        return; /* counted on the link row only */
    if (s->ms >= 1000) {
        if (st.retained < STALL_SESSION) {
            st.paths[st.npaths++] = *s;
            st.retained++;
        } else
            st.overflow++;
    }
    unsigned k = st.nkept;
    if (k == STALL_KEEP)
        for (unsigned i = k = 0; i < STALL_KEEP; i++)
            if (st.kept[i].ms < st.kept[k].ms)
                k = i;
    if (k < st.nkept && st.kept[k].ms >= s->ms)
        return;
    st.kept[k] = *s;
    if (k == st.nkept)
        st.nkept++;
}

/* A sample of the connection (each second's lookup, and every STALL_POLL_MS in a stall). t->valid: the
   established connection answered with TCP_INFO. */
static void stall_update(int64_t now, const struct tcp_now *t)
{
    int quiet = t->valid && (t->last_data_recv >= STALL_QUIET_MS || t->retransmits > 0);
    if (t->valid)
        wl.data_at = now - t->last_data_recv;
    if (!st.on) {
        if (!quiet)
            st.hold = 0;
        else if (!st.hold)
            stall_begin(now, t);
        return;
    }
    if (!t->valid) {
        stall_end(now, "gone", NULL);
        return;
    }
    stall_track(now, t);
    if (!quiet)
        stall_end(now, "data", t);
    else if (now - st.begin >= STALL_CAP_MS) {
        st.hold = 1;
        stall_end(now, "cap", t);
    }
}

static void stall_sample(int64_t now, const struct tcp_now *t)
{
    /* A data-ended stall can recover before its first proven sender ACK. Use
       the same socket samples for one more second. A missing socket ends the join. */
    if (t->valid && st.prev_at && st.prev_queue > t->wqueue) {
        for (unsigned i = st.npaths; i > 0; i--) {
            struct stall *s = &st.paths[i - 1];
            if (now - (s->at + s->ms) > 1000) break;
            if (s->ack < 0 && st.prev_at >= s->at && !strcmp(s->end, "data")) {
                s->ack = now - s->at;
                s->ack_from = st.prev_at - s->at;
            }
        }
    }
    stall_update(now, t);
    st.prev_at = t->valid ? now : 0;
    if (t->valid) st.prev_queue = t->wqueue;
}

/* A stall's driver_state read (STALL_FW_MS apart, at most STALL_FW_READS); one due for the minute's
   10 s samples takes its figures from it. */
static void stall_fw(int64_t now)
{
    struct stall *s = &st.s;
    st.next_fw = now + STALL_FW_MS;
    if (s->reads >= STALL_FW_READS) {
        st.fw_due = 0;
        return;
    }
    struct fw f;
    int ok = fw_read(&f, 0);
    if (ok && st.fw_due)
        fw_minute(&f, now);
    st.fw_due = 0;
    wl.next_ps = now + 500; /* this read is the 2 Hz sample */
    s->psi[s->reads] = '-';
    if (ok)
        ps_account(&f, &s->psi[s->reads]);
    s->ps[s->reads++] = !ok || f.ps < 0 ? '-' : f.ps ? '1' : '0';
    if (!ok)
        return;
    s->aps += f.hps > 0;
    int alloc = f.alloc > FW_MAX ? FW_MAX : (int)f.alloc, txq = f.txq > FW_MAX ? FW_MAX : (int)f.txq;
    if (alloc > 0 && s->fw[0] <= 0)
        fwr_stall_probe(txq > 0); /* first nonempty firmware queue in this stall */
    if (s->fw[0] < 0 || alloc > s->fw[0])
        s->fw[0] = alloc;
    if (s->fw[1] < 0 || alloc < s->fw[1])
        s->fw[1] = alloc;
    if (txq > s->hq)
        s->hq = txq;
    /* The maxima above can come from different reads. Keep the first
       backlog with both resources from that same driver_state read.
       WL128x has 16 IDs and shares 147 blocks. With the five-digit
       FW_MAX above and the bounds below the field takes at most 39 bytes. */
    long long at = now - s->at;
    if (!*s->pool && txq && at >= 0 && at <= 99999 && f.frames <= 16 &&
        f.available <= 255 && f.charged <= 255 && f.busy <= 1)
        snprintf(s->pool, sizeof s->pool, " tx_pool=%lld/%d/%d/%u/%u/%u/%u",
                 at, alloc, txq, f.frames, f.available, f.charged, f.busy);
    s->bt += f.bt > 0;
}

/* Every STALL_POLL_MS while a stall runs (link_tick): the lookup alone; the second's own lookup serves as
   its sample in that second. */
static void stall_poll(int64_t now)
{
    struct tcp_now t;
    int state;
    if (diag_query(&t, &state, NULL) < 0)
        t.valid = 0;
    st.next = now + STALL_POLL_MS;
    stall_sample(now, &t);
    if (st.on && now >= st.next_fw)
        stall_fw(now);
}

static int stall_path_row(const struct stall *s)
{
    struct fwr_path path;
    fwr_stall_path(s->at, s->detected, s->at + s->ms, &path);
    char radio[112] = "", worst[32] = "", good[32] = "", ack[64] = "";
    if (path.unavailable)
        snprintf(radio, sizeof radio, " history=n/a why=%s", path.unavailable);
    else if (path.serial >= 0)
        snprintf(radio, sizeof radio, " pm=%d/%lld/%lld age=%lld old=%d", path.ps, path.serial, path.ps_at,
                 s->detected - s->at - path.ps_at, path.oldest);
    if (path.status >= 0)
        snprintf(worst, sizeof worst, " worst=%d/%d", path.status, path.retries);
    if (path.good >= 0)
        snprintf(good, sizeof good, " good=%d", path.good);
    if (s->ack >= 0)
        snprintf(ack, sizeof ack, " ack_from=%lld ack=%lld", s->ack_from, s->ack);
    const struct tcp_now *t = &s->socket;
    char tx[112] = "";
    /* A larger write queue can be unsent bytes. Keep the in-flight counters
       from the same sample as the deadline, before the observed queue drop. */
    if (s->rtm)
        snprintf(tx, sizeof tx, " tcp_tx=%u/%u/%u/%u/%u/%u/%u/%u/%u", s->initial_wqueue, t->wqueue,
                 t->retransmits, t->cwnd, t->sacked, t->lost, t->retrans, t->last_data_sent, t->last_ack_recv);
    /* Two closed bins straddling onset. Preserve a burst just BEFORE
       the queue stops progressing, without crediting it to worst=. */
    char runs[56] = "";
    struct fwr_air_bin bins[2];
    const char *why;
    if (fwr_air(s->at - 320, s->at + 320, bins, 2, &why) == 2 &&
        bins[0].run >= 0 && bins[1].run >= 0 && bins[1].start == bins[0].start + 640 &&
        bins[0].start >= s->at - 950 && bins[0].start <= s->at - 310)
        snprintf(runs, sizeof runs, " runs=%lld/%d/%d/%d/%d", bins[0].start - s->at,
                 bins[0].run >> 8, bins[0].run & 63, bins[1].run >> 8, bins[1].run & 63);
    return note_stall_path("stall_path at=%lld ms=%lld end=%s sock=%lld/%u/%u/%u due=%lld%s%s%s%s%s pic=%lld%s%s%s",
                           s->at, s->ms, s->end, s->socket_at - s->at, t->rto_us / 1000, t->backoff,
                           t->unacked, s->due, radio, worst, path.limited ? " wlim=1" : "", good, ack, s->pic, tx, runs,
                           s->pool);
}

static void stall_rows(void)
{
    for (unsigned i = 1; i < st.nkept; i++)
        for (unsigned j = i; j > 0 && st.kept[j].at < st.kept[j - 1].at; j--) {
            struct stall x = st.kept[j];
            st.kept[j] = st.kept[j - 1];
            st.kept[j - 1] = x;
        }
    for (unsigned i = 0; i < st.nkept; i++) {
        const struct stall *s = &st.kept[i];
        note("stall at=%lld ms=%lld end=%s tcp=%u/%u/%u dr=%u/%u ar=%u/%u una=%u/%u ps=%s fw=%d/%d/%d bt=%u/%u "
             "sta=%lld/%lld ina=%lld/%lld psi=%s aps=%u fx=%s gate=%s",
             s->at, s->ms, s->end, s->bo, s->rtm, s->rtx, s->dr[0], s->dr[1], s->ar[0], s->ar[1], s->una[0],
             s->una[1], *s->ps ? s->ps : "-", s->fw[0], s->fw[1], s->hq, s->bt, s->reads, s->sr, s->sf,
             s->ina[0], s->ina[1], *s->psi ? s->psi : "-", s->aps, s->fx, s->gate);
    }
    st.nkept = 0;
}

/* A path may need the next existing socket, video or firmware snapshot. A core never waits for it. */
static void stall_paths(int full)
{
    unsigned pending = 0;
    long long now = wpp_now_ms();
    long long history = fwr_history_until();
    for (unsigned i = 0; i < st.npaths; i++) {
        struct stall *s = &st.paths[i];
        long long end = s->at + s->ms;
        int recovered = !strcmp(s->end, "data");
        if (recovered && s->pic < 0)
            s->pic = video_stall_picture(s->at, end);
        int wait_socket = recovered && now - end < 1000 && (s->ack < 0 || s->pic < 0);
        int wait_driver = history && history < end + 1000 && now - end < 10000;
        if (full && (wait_socket || wait_driver))
            st.paths[pending++] = *s;
        else if (!stall_path_row(s)) {
            st.budget_drops++;
            st.overflow++;
        }
    }
    st.npaths = pending;
    if (st.overflow != st.reported_overflow && log_stall_overflow(st.overflow, st.budget_drops, !full))
        st.reported_overflow = st.overflow;
}

/* An end that is not an orderly stop (the receiver's status 0, our own end, a USB or wired session taking
   over): the per-second ring's last 15 s (the first drive's fatal stall had only one driver_state read
   and no TCP figure of its last seconds). Oldest first, one character a second for tcpi_backoff (backoff),
   tcpi_retransmits (tmo) and the retransmissions in that second (retx: 0-9, a-f, + above 15), comma lists
   of tcpi_last_data_recv and tcpi_last_ack_recv in tenths of a second (data_ds, ack_ds; 999 at most) and
   tcpi_unacked (unacked; 999 at most); "-" a second without a sample. */
enum { RING_END = 15 };
static void tcp_end_row(void)
{
    static const char *const orderly[] = {"session-stopped", "control", "usb-aa-attach", "wired-session"};
    if (!*end_reason)
        return;
    for (unsigned i = 0; i < sizeof orderly / sizeof *orderly; i++)
        if (!strcmp(end_reason, orderly[i]))
            return;
    unsigned n = ring_n < RING_END ? ring_n : RING_END;
    if (!n)
        return;
    char bo[RING_END + 1], tmo[RING_END + 1], retx[RING_END + 1], dr[64] = "", ar[64] = "", una[64] = "";
    const struct second *newest = &ring[(ring_head + RING - 1) % RING];
    for (unsigned k = 0; k < n; k++) {
        unsigned idx = (ring_head + RING - n + k) % RING;
        const struct second *e = &ring[idx], *prev = k || ring_n > n ? &ring[(idx + RING - 1) % RING] : NULL;
        const struct tcp_now *t = e->tcp.valid ? &e->tcp : NULL;
        static const char hex[] = "0123456789abcdef";
        bo[k] = t ? t->backoff < 16 ? hex[t->backoff] : '+' : '-';
        tmo[k] = t ? t->retransmits < 16 ? hex[t->retransmits] : '+' : '-';
        unsigned step = t && prev && prev->tcp.valid && t->total_retrans >= prev->tcp.total_retrans
                            ? t->total_retrans - prev->tcp.total_retrans : 99;
        retx[k] = step == 99 ? '-' : step < 16 ? hex[step] : '+';
        const char *sep = k ? "," : "";
        if (t) {
            unsigned d = t->last_data_recv / 100, a = t->last_ack_recv / 100;
            snprintf(dr + strlen(dr), sizeof dr - strlen(dr), "%s%u", sep, d > 999 ? 999 : d);
            snprintf(ar + strlen(ar), sizeof ar - strlen(ar), "%s%u", sep, a > 999 ? 999 : a);
            snprintf(una + strlen(una), sizeof una - strlen(una), "%s%u", sep, t->unacked > 999 ? 999 : t->unacked);
        } else {
            snprintf(dr + strlen(dr), sizeof dr - strlen(dr), "%s-", sep);
            snprintf(ar + strlen(ar), sizeof ar - strlen(ar), "%s-", sep);
            snprintf(una + strlen(una), sizeof una - strlen(una), "%s-", sep);
        }
    }
    bo[n] = tmo[n] = retx[n] = 0;
    note("tcp_end why=%s at=%lld secs=%u backoff=%s tmo=%s retx=%s data_ds=%s ack_ds=%s unacked=%s", end_reason,
         (long long)newest->at, n, bo, tmo, retx, dr, ar, una);
}

static const char *tcp_state_name(int state)
{
    static const char *const name[] = {"gone", "est", "syn_sent", "syn_recv", "fin_wait1", "fin_wait2",
                                       "time_wait", "close", "close_wait", "last_ack", "gone", "closing"};
    return state >= 0 && state < (int)(sizeof name / sizeof *name) ? name[state] : "other";
}

void link_end_fields(char *out, size_t cap)
{
    if (!cap)
        return;
    *out = 0;
    if (!wl.on)
        return;
    struct tcp_now t;
    int state;
    (void)diag_query(&t, &state, NULL);
    long long quiet = t.valid ? (long long)t.last_data_recv : wl.data_at ? (long long)(wpp_now_ms() - wl.data_at) : -1;
    snprintf(out, cap, " quiet_ms=%lld tcp=%s", quiet, tcp_state_name(state));
}

void link_end_reason(const char *reason)
{
    snprintf(end_reason, sizeof end_reason, "%s", reason ? reason : "");
}

static void link_second(int64_t now)
{
    /* The minute's boundary read can be less than a second before this tick. */
    hfp_sample(now, 0, 1);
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
    } else if (conn.lport && ++wl.misses >= DIAG_MISSES)
        conn.lport = 0; /* gone: looked for again at the next minute row, not before */
    /* a stall begins or ends with this second's answer (an answer that is not the established connection
       is no sample) */
    struct tcp_now t = tcp_last;
    if (q < 0)
        t.valid = 0;
    stall_sample(now, &t);
    /* driver_state takes the driver's mutex, which wl12xx's receive thread also
       needs: every 10 s, not every second; the station listing with it. In a
       stall the stall's next read serves it. */
    if (now >= wl.next_state) {
        wl.next_state = now + 10000;
        if (st.on)
            st.fw_due = 1;
        else
            wl.minute_due = 1; /* this pass's 2 Hz sample serves it (ps_tick) */
        station_rows(0);
        signal_sample();
        radio_ten_seconds(now);
    }
    if (st.on && now >= st.next_fw)
        stall_fw(now);
    /* stat_idle() filled r->idle before this assignment; keep it. */
    r->at = now; r->kbps = kbps; r->rxq = q; r->tcp = tcp_last;
    r->ps = wl.ps_now; r->bt = wl.bt_now; r->state_at = wl.state_at;
    if (q < 0)
        r->tcp.valid = 0;
}

/* The TCP counter is sampled, so a positive step straddling the input
 * boundary cannot localize the retransmission. A sampled RTO inside can. */
void video_input_link(long long at, char flags[3])
{
    long long end = at + 1000;
    int stall = st.on && st.s.at < end && at < wpp_now_ms();
    for (unsigned i = 0; i < RING && !stall; i++)
        stall = st.intervals[i].at < end && st.intervals[i].end > at &&
                st.intervals[i].at < st.intervals[i].end;
    int covered = 0, missing = 0, ambiguous = 0, retrans = 0;
    const struct second *prev = NULL;
    for (unsigned i = 0; i < ring_n; i++) {
        const struct second *s = &ring[(ring_head + RING - ring_n + i) % RING];
        if (s->at >= at && s->at < end && s->tcp.valid && s->tcp.retransmits) retrans = 1;
        if (prev && prev->at < end && s->at > at) {
            if (prev->at <= at) covered = 1;
            if (!prev->tcp.valid || !s->tcp.valid || s->at - prev->at > 1500 ||
                s->tcp.total_retrans < prev->tcp.total_retrans) missing = 1;
            else if (s->tcp.total_retrans > prev->tcp.total_retrans) {
                if (prev->at >= at && s->at < end) retrans = 1;
                else ambiguous = 1;
            }
        }
        prev = s;
        if (s->at >= end) break;
    }
    covered = covered && prev && prev->at >= end;
    flags[0] = stall ? '1' : covered && !missing ? '0' : '?';
    flags[1] = retrans ? '1' : covered && !missing && !ambiguous ? '0' : '?';
    flags[2] = 0;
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
void bca_state(unsigned service, unsigned status)
{
    for (unsigned i = 0; i < sizeof bca_ids / sizeof *bca_ids; i++)
        if (bca_ids[i] == service)
            bca_status[i] = status;
    btsniff_bca(wpp_now_ms(), service, status);
}

static int by_value(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : x > y;
}

/* The minute's chip statistics, one row: wlfw fx=<exchange expiries>/<rx read completions (read from the
   stock-named fw-statistics/rx_fcs_err: on this firmware that word counts the host's RX read completions, not
   frames with a bad checksum)>/<tx stuck events>/<driver retries>/<excessive retries> since the previous minute
   row, each a delta of cumulative counters (- unreadable), rd=<fw-statistics reads in the minute>/<the longest, ms>. */
static void fws_minute(void)
{
    int got = fws_read(wpp_now_ms(), 0) && fws.reads; /* a distinct snapshot since the previous row */
    char fx[48];
    int at = 0;
    for (unsigned i = 0; i < FWS_N; i++) {
        long long end = got ? fws.v[i] : -1;
        at += fx_append(fx + at, sizeof fx - (size_t)at, fws.base[i], end, i);
        fws.base[i] = end;
    }
    note("wlfw fx=%s rd=%u/%u", fx, fws.reads, fws.max_ms);
    fws.reads = fws.max_ms = fws.stall_reads = 0;
}

static void link_minute(int full)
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
    LPRINT(" n=%u stall=%u/%lld/%lld sto=%u/%lld", wl.n, st.count, st.sum_ms, st.max_ms,
                   st.to_count, st.to_sum_ms);
    if (wl.p2_n)
        LPRINT(" ps2=%u/%u/%u/%u/%u", wl.p2_one, wl.p2_n, wl.p2_edge, wl.p2_fresh, wl.p2_host);

    long long now[NTCPX];
    tcpx_read(now);
    int64_t end = wpp_now_ms();
    hfp_sample(end, 0, 1);
    int sco = hfp_coverage(wl.tcpx_at, end);
    char options[24] = "";
    if (wl.opt_pending && wl.opt >= 0)
        tcp_options(options, sizeof options);
    LPRINT(" hfp=%c%s", sco < 0 ? '-' : sco ? '1' : '0', options);
    wl.tcpx_at = end;
    for (unsigned i = 0; i < NTCPX; i++) {
        if (now[i] >= 0 && wl.tcpx[i] >= 0 && now[i] >= wl.tcpx[i])
            LPRINT(" %s=%lld", tcpx_name[i], now[i] - wl.tcpx[i]);
        wl.tcpx[i] = now[i];
    }
    int show_bca = !wl.have_bca || memcmp(wl.shown_bca, bca_status, sizeof bca_status);
    if (show_bca) {
        for (unsigned i = 0; i < sizeof bca_ids / sizeof *bca_ids; i++)
            if (bca_status[i] < 0)
                LPRINT("%s%u.-", i ? "," : " bca=", bca_ids[i]);
            else
                LPRINT("%s%u.%ld", i ? "," : " bca=", bca_ids[i], bca_status[i]);
    }
    /* sta=<retried>/<failed>/<duplicates>/<rx dropped>/<filtered>: the station's counters in the minute */
    long long stac[5];
    station_counters(stac);
    /* Reserve 44 bytes for sta, 13 for cpu_ms and 13 for the timestamp and newline. */
    if (*wl.sta && at < (int)sizeof row - 70) {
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
        LPRINT(" cpu_ms=%lld", ms - wl.cpu_ms);
        wl.cpu_ms = ms;
    }
    int logged = note("%s", row);
    if (logged && *options)
        wl.opt_pending = 0;
    if (logged && show_bca) {
        memcpy(wl.shown_bca, bca_status, sizeof bca_status);
        wl.have_bca = 1;
    }
#undef LPRINT
    stall_rows();
    stall_paths(full);
    fws_minute();
    st.count = st.to_count = 0;
    st.sum_ms = st.max_ms = st.to_sum_ms = 0;
    fwr_minute_rows(full);
    if (wl.on && full)
        link_lookup();
    if (wl.on)
        station_rows(1);

    wl.n = wl.rxq_n = wl.rxq_max = wl.ps_set = wl.ps_n = wl.txq_max = wl.bt_set = wl.bt_n = wl.sig_n = 0;
    wl.p2_n = wl.p2_one = wl.p2_edge = wl.p2_fresh = wl.p2_host = 0;
    wl.sig_sum = 0;
    wl.rxq_sum = wl.txq_sum = 0;
}

static void link_start(void)
{
    radio_probe_stop();
    if (wl.diag)
        close(wl.diag - 1);
    memset(&wl, 0, sizeof wl);
    memset(&st, 0, sizeof st);
    *end_reason = 0;
    ring_n = ring_head = 0;
    g_stat_have = 0;
    wl.ps_now = wl.bt_now = -1;
    wl.ps_last = -1;
    wl.irq_last = -1;
    memset(&fws, 0, sizeof fws);
    for (unsigned i = 0; i < FWS_N; i++)
        fws.v[i] = fws.base[i] = -1;
    wl.on = 1;
    wl.last_ms = wpp_now_ms();
    hfp_sample(wl.last_ms, 1, 0);
    wl.last_rx = wlan_counter("rx_bytes");
    wl.next = wl.last_ms + 1000;
    wl.next_state = wl.last_ms;
    tcpx_read(wl.tcpx);
    wl.tcpx_at = wpp_now_ms();
    struct rusage self;
    if (!getrusage(RUSAGE_SELF, &self))
        wl.cpu_ms = (long long)(self.ru_utime.tv_sec + self.ru_stime.tv_sec) * 1000 +
                    (self.ru_utime.tv_usec + self.ru_stime.tv_usec) / 1000;
    /* A completed accept already has a tuple. A pending lookup reads the options when it installs one. */
    wl.opt = conn.lport ? receiver_options() : -1;
    link_lookup();
    wl.opt_pending = wl.opt < 0;
    probe_off = 0;
    debugfs_start();
    fwr_session_start(wl.debugfs, wl.phy); /* before station_rows: its first association's peer row */
    station_rows(0);
    fws_read(wl.last_ms, 0); /* the session's baseline: all five counters are cumulative, so every fx is a delta */
    memcpy(fws.base, fws.v, sizeof fws.v);
    fws.reads = fws.max_ms = 0;
    wl.next_ps = wl.last_ms;
    swin_active(wl.last_ms);
}

/* tcpopt: the receiver connection's tcpi_options on the active resources row or, if learned later, the next
   link row (ts timestamps, sack, ws window scaling, ecn; - none of them, ? no answer): a spurious timeout is
   told by timestamps (TCPSpuriousRTOs), a needless retransmission by SACK's DSACK (TCPDSACKRecv). */
static void tcp_options(char *out, size_t cap)
{
    static const char *const name[] = {"ts", "sack", "ws", "ecn"};
    int at = snprintf(out, cap, " tcpopt=%s", wl.opt < 0 ? "?" : wl.opt & 15 ? "" : "-");
    for (unsigned i = 0; wl.opt > 0 && i < 4 && at > 0 && (size_t)at < cap; i++)
        if (wl.opt >> i & 1)
            at += snprintf(out + at, cap - (size_t)at, "%s%s", out[at - 1] == '=' ? "" : ",", name[i]);
}

static void link_end(void)
{
    if (st.on)
        stall_end(wpp_now_ms(), "session", NULL);
    link_minute(0); /* a session-end row is not a full streaming minute for gate recovery */
    tcp_end_row();
    *end_reason = 0;
    ring_n = ring_head = 0; /* the end sample's gap rows were written before (resource_sample): none later */
    radio_probe_stop();
    swin_flush(); /* the session's early stalls with the history read so far */
    fwr_session_end();
    if (wl.diag)
        close(wl.diag - 1);
    wl.diag = 0;
    if (wl.mounted && umount(wl.debugfs))
        note("radio debugfs_umount errno=%d", errno);
    wl.on = wl.mounted = 0;
    receiver_lookup_cancel();
    conn = (struct receiver_tuple){0};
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
   AP start, $4 hostapd's control directory, $5 wlan0's sysfs directory, $6 1 once per association. Each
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
    /* once per association ($6 = 1): hostapd 2.6's STA answer of the first station, numbers and flag names only
       (the address line, the rates and the counters never pass) */
    "if [ \"$6\" = 1 ]; then if out=$(b 2 hostapd_cli -p \"$4\" -i wlan0 all_sta); then printf '%s\\n' \"$out\" | awk -F= '\n"
    "  $1 == \"flags\" && fl == \"\" {fl=$2; gsub(/\\]\\[/, \",\", fl); gsub(/[][]/, \"\", fl)}\n"
    "  $1 == \"aid\" && aid == \"\" {aid=$2} $1 == \"capability\" && cap == \"\" {cap=$2}\n"
    "  $1 == \"listen_interval\" && li == \"\" {li=$2}\n"
    "  END {if (li == \"\") print \"radio_sta n/a\"; else printf \"radio_sta li=%s cap=%s aid=%s flags=%s\\n\", li, cap, aid, fl == \"\" ? \"-\" : fl}'\n"
    "else echo 'radio_sta n/a'; fi; fi\n"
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
    if (conn.phone)
        snprintf(phone, sizeof phone, "%u.%u.%u.%u", conn.phone & 255, conn.phone >> 8 & 255,
                 conn.phone >> 16 & 255, conn.phone >> 24);
    snprintf(ctrl, sizeof ctrl, "%s/control", run);
    int f[2];
    if (pipe2(f, O_CLOEXEC | O_NONBLOCK))
        return;
    int assoc = wl.assoc_due;
    wl.assoc_due = 0;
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
              setting("WAA_WLAN_SYS", "/sys/class/net/wlan0"), assoc ? "1" : "0", (char *)NULL);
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

/* Sample the power-save map on existing loop wakes, at most twice a second.
   A stall's own 500 ms reads also sample it. The 10 s link figures use the
   same reads. The map is refreshed only when the chip interrupts. */
enum { PS_TICK_MS = 500 };
static void ps_tick(int64_t now)
{
    if (now < wl.next_ps)
        return;
    wl.next_ps = now + PS_TICK_MS;
    if (st.on && st.s.reads < STALL_FW_READS)
        return; /* stall_fw reads at this rate itself */
    struct fw f;
    char fresh;
    if (!fw_read(&f, 1))
        return;
    ps_account(&f, &fresh);
    if (wl.minute_due)
        fw_minute(&f, now);
    wl.minute_due = 0;
}

/* Every loop pass (main.c). until: NULL outside a wireless session. */
int link_tick(int64_t *until)
{
    receiver_lookup_poll();
    probe_read();
    if (!wl.on || !until)
        return 0;
    int64_t now = wpp_now_ms();
    fwr_collect(now);
    int second = now >= wl.next;
    if (second) {
        link_second(now);
        wl.next = now + 1000;
        if (st.on && st.next <= now)
            st.next = now + STALL_POLL_MS; /* the second's lookup was this poll */
    } else if (st.on && now >= st.next)
        stall_poll(now);
    ps_tick(now);
    fwr_tick(now, until);
    if (wl.next < *until)
        *until = wl.next;
    if (st.on && st.next < *until)
        *until = st.next; /* every STALL_POLL_MS only while a stall runs */
    return second;
}

/* Each CPU line's delta since the previous sample, one row: name=user,nice,system,idle,iowait,irq,
   softirq,steal (a line whose counters went back is left out). */
static void cpu_row(const char *transport, const struct snapshot *now, const struct snapshot *start)
{
    ticks delta[5][8];
    int valid[5] = {0};
    unsigned n = now->cpus < start->cpus ? now->cpus : start->cpus;
    for (unsigned i = 0; i < n; i++) {
        if (strcmp(now->cpu[i].name, start->cpu[i].name))
            continue;
        valid[i] = 1;
        for (unsigned j = 0; j < 8; j++) {
            valid[i] &= now->cpu[i].ticks[j] >= start->cpu[i].ticks[j];
            delta[i][j] = now->cpu[i].ticks[j] - start->cpu[i].ticks[j];
        }
    }
    int pair = n == 3 && valid[1] && valid[2] && !strcmp(now->cpu[0].name, "cpu") &&
               !strcmp(now->cpu[1].name, "cpu0") && !strcmp(now->cpu[2].name, "cpu1");
    int sum = pair && valid[0];
    for (unsigned j = 0; sum && j < 8; j++)
        sum = delta[0][j] >= delta[1][j] && delta[0][j] - delta[1][j] == delta[2][j];

    char row[384];
    int at = snprintf(row, sizeof row, "cpu %selapsed_ms=%lld%s", measurement_transport(transport),
                      (long long)(now->time - start->time), pair && !valid[0] ? " cpu=-" : "");
    int any = 0;
    for (unsigned i = sum ? 1 : 0; i < n && at < (int)sizeof row - 100; i++) {
        if (!valid[i]) continue;
        const ticks *t = delta[i];
        at += snprintf(row + at, sizeof row - at, " %s=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu", now->cpu[i].name,
                       t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]);
        any = 1;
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
    int at = snprintf(row, sizeof row, "task %sn=%u ticks=", measurement_transport(transport), n);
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
            link_minute(1);
    }
    struct snapshot now = { .time = wpp_now_ms() };
    const char *label = point == SAMPLE_ACTIVE ? "active" : point == SAMPLE_END ? "end" : "minute";
    host_sample(transport, label, &now);
    /* An end within 10 s of the previous sample (a minute just written, or a session of a few seconds:
       reconnects come in bursts) still flushes IRQs and memory high-water marks. */
    int brief = point == SAMPLE_END && now.time - start->time < 10000;
    /* a session shorter than a minute: its end sample is its only one of the minute rows (log_detail_key) */
    static unsigned minutes[2];
    unsigned *had = &minutes[start == &wired];
    if (point == SAMPLE_ACTIVE)
        *had = 0;
    else if (point == SAMPLE_MINUTE)
        (*had)++;
    log_detail_key(point == SAMPLE_END && !*had);
    if (!brief)
        network_sample(transport, &now, point == SAMPLE_ACTIVE ? NULL : start);
    irq_sample(transport, point, now.time, *had);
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
    log_detail_key(0);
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
