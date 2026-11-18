#define _GNU_SOURCE
#include "daemon.h"
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Sample only at session boundaries. The CMU has two cores; bound output on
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

static FILE *proc_file(const char *name)
{
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", setting("WAA_PROC", "/proc"), name) >=
        (int)sizeof path)
        return NULL;
    return fopen(path, "r");
}

static void host_sample(const char *transport, int begin, struct snapshot *snap)
{
    char line[256], load[3][24] = {"?", "?", "?"};
    FILE *fp = proc_file("loadavg");
    if (fp) {
        if (fgets(line, sizeof line, fp))
            (void)sscanf(line, "%23s %23s %23s", load[0], load[1], load[2]);
        fclose(fp);
    }
    long memory = 0, value;
    unsigned seen = 0;
    fp = proc_file("meminfo");
    if (fp) {
        while (fgets(line, sizeof line, fp))
            if (sscanf(line, "MemFree: %ld", &value) == 1 ||
                sscanf(line, "Buffers: %ld", &value) == 1 ||
                sscanf(line, "Cached: %ld", &value) == 1) {
                memory += value;
                seen++;
            }
        fclose(fp);
    }
    note("resources transport=%s sample=%s load=%s,%s,%s free_buf_cache_kib=%ld "
         "hz=%ld",
         transport, begin ? "active" : "end", load[0], load[1], load[2], seen == 3 ? memory : -1L,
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
        if (pid != getpid() && strcmp(comm, "aap_service") && strcmp(comm, "hostapd") &&
            !strstr(comm, "wl12") && !strstr(comm, "sdio") && strncmp(comm, "ksoftirqd/", 10))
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

void resource_sample(const char *transport, int begin)
{
    struct snapshot now;
    memset(&now, 0, sizeof now);
    struct snapshot *start = !strcmp(transport, "wired") ? &wired : &wireless;
    now.time = wpp_now_ms();
    host_sample(transport, begin, &now);
    task_sample(&now);
    if (begin) {
        *start = now;
        return;
    }
    for (unsigned i = 0; i < now.cpus && i < start->cpus; i++) {
        if (strcmp(now.cpu[i].name, start->cpu[i].name))
            continue;
        ticks *t = now.cpu[i].ticks;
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
}
