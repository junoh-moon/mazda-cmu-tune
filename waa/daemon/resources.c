#define _GNU_SOURCE
#include "daemon.h"
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>
#include "../shim/sha256.h"

/* The CMU has two cores; bound output on
   development hosts. Linux's aggregate row still includes every online CPU. */
typedef unsigned long long ticks;
struct cpu {
    char name[12];
    ticks ticks[8];
};
struct task {
    char comm[32];
    long pid;
    ticks born, user, system;
};
struct snapshot {
    struct cpu cpu[5];
    struct task task[32];
    unsigned cpus, tasks;
    int64_t time;
};
static struct snapshot wireless, wired;
static unsigned wired_sessions;

/* Wired (cable or dongle) sessions this daemon saw start (adv6 F1). */
unsigned wired_sessions_seen(void)
{
    return wired_sessions;
}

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
    note("resources transport=%s sample=%s load=%s,%s,%s free_buf_cache_kib=%ld "
         "hz=%ld",
         transport, point, load[0], load[1], load[2], available_kib(),
         sysconf(_SC_CLK_TCK));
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
    FILE *fp = fopen(path, "r");
    if (!fp)
        return -1;
    long long value;
    int ok = fscanf(fp, "%lld", &value) == 1 && value >= 0;
    fclose(fp);
    return ok ? value : -1;
}

static void network_sample(const char *transport)
{
    note("wlan transport=%s rx_bytes=%lld rx_packets=%lld rx_drops=%lld "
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
    note("tcp transport=%s in_segs=%lld out_segs=%lld retrans_segs=%lld", transport, in, out, retrans);
}

static void irq_sample(const char *transport)
{
    FILE *fp = proc_file("interrupts");
    if (!fp)
        return;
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
        if (i == cpus && (strcasestr(p, "wl12") || strcasestr(p, "wlcore") ||
            strcasestr(p, "sdio") || strcasestr(p, "sdhc") || strcasestr(p, "mmc") ||
            strcasestr(p, "usb") || strcasestr(p, "ehci") || strcasestr(p, "ci_hdrc") ||
            strcasestr(p, "ohci")))
            note("irq transport=%s irq=%u count=%llu name=%s", transport, irq, count, p);
    }
    fclose(fp);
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

static void task_memory(const char *transport, const char *comm, long pid)
{
    char leaf[48], line[128];
    long rss = -1, hwm = -1;
    snprintf(leaf, sizeof leaf, "%ld/status", pid);
    FILE *fp = proc_file(leaf);
    if (fp) {
        while (fgets(line, sizeof line, fp)) {
            (void)sscanf(line, "VmRSS: %ld", &rss);
            (void)sscanf(line, "VmHWM: %ld", &hwm);
        }
        fclose(fp);
    }
    note("memory transport=%s comm=%s pid=%ld rss_kib=%ld hwm_kib=%ld", transport, comm, pid, rss, hwm);
}

static void task_sample(const char *transport, struct snapshot *snap)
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
        else if (!strcmp(comm, "L_jciAAPA") || !strcmp(comm, "sm_svclauncher") || !strcmp(comm, "jciAAPA")) {
            if (!aapa_launcher(pid))
                continue;
            comm = "jciAAPA";
        }
        if (pid == getpid() || !strcmp(comm, "jciAAPA") || !strcmp(comm, "aap_service") ||
            !strcmp(comm, "hostapd") || !strcmp(comm, "udhcpd") || !strcmp(comm, "waa-guard"))
            task_memory(transport, comm, pid);
        else if (!strstr(comm, "wl12") && !strstr(comm, "sdio") && strncmp(comm, "ksoftirqd/", 10))
            continue;
        struct task *t = &snap->task[snap->tasks];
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

void resource_sample(const char *transport, enum sample_point point)
{
    struct snapshot *start = !strcmp(transport, "wired") ? &wired : &wireless;
    struct snapshot now = { .time = wpp_now_ms() };
    host_sample(transport, point == SAMPLE_ACTIVE ? "active" : point == SAMPLE_END ? "end" : "minute", &now);
    network_sample(transport);
    irq_sample(transport);
    task_sample(transport, &now);
    if (point == SAMPLE_ACTIVE) {
        *start = now;
        wired_sessions += start == &wired;
        return;
    }
    for (unsigned i = 0; i < now.cpus && i < start->cpus; i++) {
        if (strcmp(now.cpu[i].name, start->cpu[i].name))
            continue;
        ticks t[8];
        memcpy(t, now.cpu[i].ticks, sizeof t);
        int valid = 1;
        for (unsigned j = 0; j < 8; j++) {
            if (t[j] < start->cpu[i].ticks[j])
                valid = 0;
            t[j] -= start->cpu[i].ticks[j];
        }
        if (valid)
            note("cpu transport=%s cpu=%s "
                 "delta=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu elapsed_ms=%lld",
                 transport, now.cpu[i].name, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7],
                 (long long)(now.time - start->time));
    }
    for (unsigned i = 0; i < now.tasks; i++)
        for (unsigned j = 0; j < start->tasks; j++) {
            struct task *t = &now.task[i], *old = &start->task[j];
            if (t->pid == old->pid && t->born == old->born && !strcmp(t->comm, old->comm)) {
                note("task transport=%s comm=%s pid=%ld utime=%llu stime=%llu", transport, t->comm,
                     t->pid, t->user - old->user, t->system - old->system);
                break;
            }
        }
    *start = now;
}

/* One-off samples (first AP ready, exit): host and per-process memory only,
   never a delta baseline for a session. */
void resource_point(const char *label)
{
    struct snapshot once = { .time = wpp_now_ms() };
    host_sample("ap", label, &once);
    task_sample("ap", &once);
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
