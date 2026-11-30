#define _GNU_SOURCE
#include "daemon.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pid_t worker = -1;
static int logs = -1;
static int nms_refusal, preflight_owner, marker_wait_expired;
/* Each action has at most one killed child awaiting reap. A late status
   helper must never prevent a down command from releasing the radio. */
static pid_t pending_up, pending_down, pending_status;

static void reap_pending(pid_t *pid)
{
    if (*pid > 0) {
        pid_t done = waitpid(*pid, NULL, WNOHANG);
        if (done == *pid || (done < 0 && errno == ECHILD))
            *pid = 0;
    }
}

void ap_reap_pending(void)
{
    reap_pending(&pending_up);
    reap_pending(&pending_down);
    reap_pending(&pending_status);
}

static pid_t launch(const char *action, int out)
{
    const char *script = setting("WAA_AP", "/data_persist/waa/ap/ap.sh");
    pid_t coordinator = getpid();
    pid_t p = fork();
    if (!p) {
        if (setpgid(0, 0))
            _exit(126);
        int up = !strcmp(action, "up"), chsw = !strcmp(action, "chsw");
        /* Also cover the interval before ap.sh starts the native guard.
           Its TERM trap requests release and its EXIT trap unwinds the journal. */
        if (up) {
            signal(SIGTERM, SIG_DFL);
            if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != coordinator)
                _exit(126);
        }
        int input = open(up ? "credentials" : "/dev/null", O_RDONLY | O_NOFOLLOW);
        if (input < 0 || dup2(input, 0) < 0 || dup2(out, 1) < 0 || dup2(out, 2) < 0)
            _exit(126);
        close(input);
        close(out);
        if (up || chsw) {
            /* the native guard (up) and the channel-switch sender (chsw) are this executable */
            char self[1024];
            ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
            if (n <= 0 || n >= (ssize_t)sizeof self - 1)
                _exit(126);
            self[n] = 0;
            if (setenv("WAA_GUARD", self, 1) || (up && setenv("WAA_AP_ARM", "a", 1)))
                _exit(126);
            if (up) {
                char channel[4];
                snprintf(channel, sizeof channel, "%u", AP_DEFAULT_CHANNEL);
                execl(script, script, "up", channel, "5288", (char *)NULL);
            } else
                execl(script, script, action, (char *)NULL);
        } else
            execl(script, script, action, (char *)NULL);
        _exit(127);
    }
    if (p > 0)
        (void)setpgid(p, p);
    return p;
}

static void retire(pid_t p, pid_t *pending)
{
    /* Only this invocation and its descendants are in its private process group. */
    if (p <= 0)
        return;
    kill(-p, SIGKILL);
    int64_t end = wpp_now_ms() + 500;
    do {
        pid_t rc = waitpid(p, NULL, WNOHANG);
        if (rc == p || (rc < 0 && errno == ECHILD))
            return;
        poll(NULL, 0, 20);
    } while (wpp_now_ms() < end);
    *pending = p;
    note("ap_child_reap_pending pid=%ld", (long)p);
}

/* Bounded command with a bounded capture. A pipe EOF can precede child exit. */
static int command(const char *action, int timeout, char *output, size_t cap)
{
    int f[2], status;
    pid_t *pending = !strcmp(action, "down") ? &pending_down : &pending_status;
    reap_pending(pending);
    if (*pending)
        return -1;
    size_t used = 0;
    int64_t end = wpp_now_ms() + timeout;
    if (pipe2(f, O_CLOEXEC | O_NONBLOCK))
        return -1;
    pid_t p = launch(action, f[1]);
    close(f[1]);
    if (p < 0) {
        close(f[0]);
        return -1;
    }
    int rc = -1;
    for (;;) {
        char buf[512];
        ssize_t n;
        while ((n = read(f[0], buf, sizeof buf)) > 0) {
            size_t count = (size_t)n;
            if (count >= cap - used)
                count = cap - used - 1;
            memcpy(output + used, buf, count);
            used += count;
            if (wpp_now_ms() >= end)
                break;
        }
        pid_t done = waitpid(p, &status, WNOHANG);
        if (done == p) {
            /* The final write may have raced the preceding read. */
            n = read(f[0], output + used, cap - used - 1);
            if (n > 0)
                used += (size_t)n;
            rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            break;
        }
        if (done < 0 && errno != EINTR)
            break;
        if (wpp_now_ms() >= end) {
            retire(p, pending);
            note("ap_timeout command=%s", action);
            break;
        }
        struct pollfd fd = {f[0], POLLIN, 0};
        if (!n)
            poll(NULL, 0, 10);
        else
            poll(&fd, 1, 40);
    }
    output[used] = 0;
    close(f[0]);
    /* opus-b F9: a slow or failed helper call is visible (it blocks the loop). Every status call of a
       dial too (checklist S3: a handful a session); the AP guard's first look loops and logs only those. */
    long long ms = (long long)(wpp_now_ms() - (end - timeout));
    if (rc || ms > 1000 || (!strcmp(action, "status") && timeout == AP_STATUS_DIAL_MS))
        note("ap_cmd action=%s ms=%lld rc=%d", action, ms, rc);
    return rc;
}

int ap_log_fd(void)
{
    return logs;
}

/* The rows up to here reach flash now. A start that dies with the radio and
   leaves no stock reset report (the case the guard's short-start pause exists
   for) has nothing else to say how far it came: the log is otherwise synced
   only by the minute samples of a session. Best effort, twice an AP start. */
void ap_log_sync(void)
{
    int log = open("daemon.log", O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (log >= 0) {
        fsync(log);
        close(log);
    }
}

static ssize_t read_logs(void)
{
    /* ap.sh reports the terminal missing-marker reason before diagnostics. */
    static const char marker_timeout[] = "waa-ap: stock network or BLM restore incomplete, missing:";
    static char line[256];
    static size_t used;
    if (logs < 0)
        return 0;
    char buf[512];
    ssize_t n = read(logs, buf, sizeof buf);
    if (!n) {
        close(logs);
        logs = -1;
        used = 0;
    }
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            line[used] = 0;
            if (!strcmp(line, "waa-ap: NMS is using wlan0"))
                nms_refusal = 1;
            else if (nms_refusal && !strncmp(line, "waa-ap: preflight blm owner=", 28))
                preflight_owner = 1;
            else if (!strncmp(line, marker_timeout, sizeof marker_timeout - 1))
                marker_wait_expired = 1;
            /* Only the helper's own diagnostics; never log child output or configs. */
            if (!strncmp(line, "waa-ap: ", 8)) {
                note("ap %s", line + 8);
                if (!strncmp(line + 8, "starting radio", 14))
                    ap_log_sync();
            }
            used = 0;
        } else if (used + 1 < sizeof line)
            line[used++] = buf[i];
    }
    return n;
}

void ap_logs(void)
{
    read_logs();
}

int ap_preflight_owner(void)
{
    return preflight_owner;
}

int ap_marker_wait_expired(void)
{
    return marker_wait_expired;
}

int ap_start(void)
{
    /* A guard can yield just before its last diagnostic pipe reaches EOF. */
    if (logs >= 0) {
        ap_logs();
        if (logs >= 0)
            close(logs);
        logs = -1;
    }
    nms_refusal = preflight_owner = marker_wait_expired = 0;
    reap_pending(&pending_up);
    int f[2];
    if (pending_up || pipe2(f, O_CLOEXEC | O_NONBLOCK))
        return -1;
    worker = launch("up", f[1]);
    close(f[1]);
    logs = f[0];
    if (worker < 0) {
        close(logs);
        logs = -1;
        return -1;
    }
    return 0;
}

void ap_wake_waiter(const char *file)
{
    char path[512], value[32];
    if (worker <= 1 ||
        snprintf(path, sizeof path, "%s/%s", setting("WAA_AP_RUN", "/var/run/waa-ap"), file) >= (int)sizeof path ||
        read_text(path, value, sizeof value) <= 0)
        return;
    char *end;
    long pid = strtol(value, &end, 10);
    if (pid == worker && !strcmp(end, "\n"))
        kill(worker, SIGUSR1);
}

int ap_worker_alive(void)
{
    if (worker < 0)
        return 0;
    int status;
    pid_t rc = waitpid(worker, &status, WNOHANG);
    if (!rc || (rc < 0 && errno == EINTR))
        return 1;
    /* A health tick can reap the supervisor before poll delivers its last rows. */
    for (int chunks = 0; chunks < 128 && read_logs() > 0; chunks++) {}
    note("ap_worker_exit status=%d", rc > 0 ? status : -1);
    worker = -1;
    return 0;
}

int ap_release_journal(void)
{
    char output[512];
    /* ap.sh "down" waits 32 s for the supervisor's teardown (with the phone, both rules and the
       address about 23 bounded calls and 22 s); 5 s more for its start and its own cleanup. A teardown whose utilities hang
       outlasts that wait: "down" fails and ap_down waits for the cleanup while it holds its lock
       (AP_CLEANUP_WAIT_MS) before retiring it. stop_waa.sh waits 100 s for the stop entry and 120 s
       for the daemon; ap_down's worst case fits the first with a second to spare (adv14 B-2, adv14c
       opus O3): down 37 s + its retirement 0.5 s + the worker's 0.5 s + the wait 16 s + 0.5 s after
       it + the worker's retirement 0.5 s + down again 37 s + its retirement 0.5 s = 92.5 s. With the
       channel-switch probe in front (AP_CHSW_MS) and the 14 s offer retirement after it, the daemon's
       stop leaves 6 s of stop_waa.sh's 120 s (tests/teardown.py). */
    int rc = command("down", 37000, output, sizeof output);
    if (rc)
        note("ap_down_failed rc=%d", rc);
    return rc;
}

/* The channel-switch probe (waa/ap/README.md "Channel switch probe"): ap.sh decides whether it runs
   (an owner's stop of a ready AP with one phone, once per CMU start) and budgets 8.5 s including time for
   the car's timeout watcher. Before the session ends and before "down"; its rows go to the log. */
enum { AP_CHSW_MS = 9000 };
void ap_chsw(void)
{
    char output[1024];
    command("chsw", AP_CHSW_MS, output, sizeof output);
    for (char *line = output, *end; *line; line = end) {
        end = line + strcspn(line, "\n");
        if (*end)
            *end++ = 0;
        /* only the helper's own rows, as read_logs */
        if (!strncmp(line, "waa-ap: ", 8))
            note("ap %s", line + 8);
    }
}

/* At a cold boot the AP's private run directory does not exist (/var is /tmp/var, a RAM disk on
   the car). Every record of ours lives in it (the request, the children's identities, the owned
   address and rule markers, the locks), so a "down" there would only create it and release
   nothing: about 1.1 s of spawns at ~33 s of uptime on the car (cmu-20261123-f7c4). 0: skip. */
int ap_down_needed(void)
{
    if (access(setting("WAA_AP_RUN", "/var/run/waa-ap"), F_OK) && errno == ENOENT) {
        note("ap_down skipped=no-run-dir");
        return 0;
    }
    return 1;
}

/* 1 while a process (the supervisor: ap.sh holds it for the radio session including its cleanup,
   its children close it) holds the AP's session lock */
static int session_locked(void)
{
    char path[512];
    if (snprintf(path, sizeof path, "%s/session.lock", setting("WAA_AP_RUN", "/var/run/waa-ap")) >= (int)sizeof path)
        return 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return 0;
    int held = flock(fd, LOCK_SH | LOCK_NB) && errno == EWOULDBLOCK;
    close(fd); /* also releases our shared lock when we got it */
    return held;
}

/* How long a failed "down" leaves the supervisor's cleanup to finish while it holds its lock:
   with two downs and the five half-second steps around them, 92.5 s (ap_release_journal) */
enum { AP_CLEANUP_WAIT_MS = 16000 };

int ap_down(void)
{
    int rc = ap_release_journal();
    int64_t end = wpp_now_ms() + 500;
    while (worker > 0 && ap_worker_alive() && wpp_now_ms() < end)
        poll(NULL, 0, 20);
    int waited = 0;
    if (worker > 0 && session_locked()) {
        /* still tearing down (a hung utility outlasted down's wait): killing its group now would
           leave the address, the rules or a child behind */
        int64_t from = wpp_now_ms();
        while (worker > 0 && wpp_now_ms() - from < AP_CLEANUP_WAIT_MS && session_locked() && ap_worker_alive()) {
            read_logs();
            poll(NULL, 0, 100);
        }
        for (end = wpp_now_ms() + 500; worker > 0 && ap_worker_alive() && wpp_now_ms() < end;)
            poll(NULL, 0, 20); /* the lock released: the supervisor is exiting */
        waited = 1;
        note("ap_cleanup_wait ms=%lld exited=%d", (long long)(wpp_now_ms() - from), worker <= 0);
    }
    if (worker > 0) {
        retire(worker, &pending_up);
        worker = -1;
        rc = ap_release_journal();
    } else if (waited && rc)
        rc = ap_release_journal(); /* the cleanup finished after down gave up: down again for its journal */
    if (logs >= 0) {
        ap_logs();
        if (logs >= 0)
            close(logs);
        logs = -1;
    }
    return rc;
}

/* First line is the same ownership journal read by ap.sh status. Only the
   current supervisor can publish a reusable proof. */
static unsigned long long ready_generation(const char *path, char *buf, size_t cap, const char **proof)
{
    char stop[512], owner_major[11], owner_minor[11], pid[11], born[20];
    int end = 0, n;
    if (worker <= 1 ||
        snprintf(stop, sizeof stop, "%s/stop", setting("WAA_AP_RUN", "/var/run/waa-ap")) >= (int)sizeof stop ||
        !access(stop, F_OK) || errno != ENOENT ||
        (n = read_text(path, buf, cap)) <= 0 || memchr(buf, 0, (size_t)n) ||
        sscanf(buf, ":%10[0-9].%10[0-9] %10[0-9] %19[0-9]%n", owner_major, owner_minor, pid, born, &end) != 4 ||
        buf[end] != '\n' || strtoll(pid, NULL, 10) != (long long)worker)
        return 0;
    *proof = buf + end + 1;
    return strtoull(born, NULL, 10);
}

int ap_ready_same(const char *path, unsigned long long generation)
{
    char buf[192];
    const char *proof;
    return ready_generation(path, buf, sizeof buf, &proof) == generation;
}

static int process_generation_live(long long pid, unsigned long long generation)
{
    char path[64], buf[512], *pos;
    if (pid <= 1 || pid > INT_MAX || !generation)
        return 0;
    snprintf(path, sizeof path, "/proc/%lld/stat", pid);
    if (read_text(path, buf, sizeof buf) <= 0 || !(pos = strrchr(buf, ')')) || strncmp(pos, ") ", 2) ||
        (pos[2] == 'Z' || pos[2] == 'X'))
        return 0;
    for (int field = 3; field <= 22; field++) {
        pos = strchr(pos, ' ');
        if (!pos)
            return 0;
        pos++;
    }
    return strtoull(pos, NULL, 10) == generation;
}

static int wlan_matches(const char *bssid)
{
    char path[512], value[32];
    const char *sys = setting("WAA_WLAN_SYS", "/sys/class/net/wlan0");
    if (snprintf(path, sizeof path, "%s/address", sys) >= (int)sizeof path ||
        read_text(path, value, sizeof value) != 18 || value[17] != '\n' ||
        strncasecmp(value, bssid, 17) ||
        snprintf(path, sizeof path, "%s/carrier", sys) >= (int)sizeof path ||
        read_text(path, value, sizeof value) != 2 || strcmp(value, "1\n"))
        return 0;
    return address_current();
}

int ap_ready_proof(const char *path, char ip[16], char mac[18], unsigned *freq,
                   unsigned long long *generation, unsigned expected_mhz, int freshness_ms)
{
    char buf[192], seconds[11], fraction[3], address[16], bssid[18], mhz[6];
    char host_pid[11], host_born[20], dhcp_pid[11], dhcp_born[20];
    const char *proof;
    unsigned long long born = ready_generation(path, buf, sizeof buf, &proof);
    int end = 0;
    if (!born ||
        sscanf(proof, "v2 %10[0-9].%2[0-9] %15[0-9.] %17[0-9a-fA-F:] %5[0-9] up %10[0-9] %19[0-9] %10[0-9] %19[0-9]%n",
               seconds, fraction, address, bssid, mhz, host_pid, host_born, dhcp_pid, dhcp_born, &end) != 9 ||
        !end || strcmp(proof + end, "\n") || strlen(fraction) != 2 ||
        strcmp(address, setting("WAA_AP_IP", "192.168.53.1")) ||
        strtoul(mhz, NULL, 10) != expected_mhz || strlen(bssid) != 17 ||
        !strchr("02468aceACE", bssid[1]) || !strcmp(bssid, "00:00:00:00:00:00"))
        return -1;
    for (int i = 0; i < 17; i++)
        if ((i % 3 == 2) != (bssid[i] == ':'))
            return -1;

    /* /proc/uptime and CLOCK_BOOTTIME share the suspend-aware boot clock.
       Convert the age to the coordinator's monotonic timeline in arm(). */
#ifndef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME 7
#endif
    struct timespec boot;
    int64_t sample = strtoll(seconds, NULL, 10) * 1000 + atoi(fraction) * 10;
    if (!sample || clock_gettime(CLOCK_BOOTTIME, &boot))
        return -1;
    int64_t age = (int64_t)boot.tv_sec * 1000 + boot.tv_nsec / 1000000 - sample;
    if (age < 0 || age > freshness_ms || !process_generation_live(worker, born) ||
        !process_generation_live(strtoll(host_pid, NULL, 10), strtoull(host_born, NULL, 10)) ||
        !process_generation_live(strtoll(dhcp_pid, NULL, 10), strtoull(dhcp_born, NULL, 10)) ||
        !wlan_matches(bssid))
        return -1;
    strcpy(ip, address);
    strcpy(mac, bssid);
    *freq = expected_mhz;
    *generation = born;
    return (int)age;
}

/* `timeout` in ms. One status is about 30 short processes and two bus calls:
   on the car a spawned command costs about 60 ms of wall time at 70 s of
   uptime (v1.6.1's own rows), so about 2 s, not the few hundred ms the old
   2.5 s limit assumed. */
int ap_status(char ip[16], char mac[18], unsigned *freq, int timeout, unsigned expected_mhz)
{
    char out[1024], extra;
    unsigned channel;
    int rc = command("status", timeout, out, sizeof out);
    if (rc ||
        sscanf(out,
               "ready=yes\nbssid=%17[0-9a-fA-F:]\nip=%15[0-9.]\nchannel=%u\n"
               "frequency_mhz=%u\ndhcp=up %c",
               mac, ip, &channel, freq, &extra) != 4 ||
        strcmp(ip, setting("WAA_AP_IP", "192.168.53.1")) || *freq != expected_mhz || *freq != 2407 + 5 * channel ||
        !strstr(out, "\ndhcp=up\n"))
        return -1;
    return 0;
}
