/* Offline kernel boundaries for the AP guard. The real Unix datagrams and the
 * guard's read-only filtering/counter handling run as the unprivileged tester. */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include <arpa/inet.h>
#include <limits.h>
#include <linux/if.h>
#include <linux/netfilter/xt_tcpudp.h>
#include <linux/netfilter_ipv4/ip_tables.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef TEST_PRELOAD
#include "../physical_clock.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/rtnetlink.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

/* The ARM glibc headers predate this clock ID, which the CMU kernel supports. */
#ifndef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME 7
#endif

/* Aligned 32-bit words also work on the ARMv7 guest. Apply requests only
   on return from the coordinator's main poll. Acknowledge on its
   next poll, after that pass has processed timers, I/O and helper results. */
static volatile unsigned *clock_words;
static unsigned offset_ms;
static pid_t coordinator;
static int route_fd = -1;
static unsigned queued_links;
static int route_overflow;
/* In stepped mode I/O consumes no logical time. Once the test releases
   timeouts, an actual poll expiration advances by exactly its requested wait. */
enum { WALL_CLOCK, STEPPED, RUN_TIMEOUTS, START_TIMEOUT_CLOCK, WALL_AT_POLL };
static struct timespec clock_origin;
static unsigned expired_ms;
static int wall_sampled;
static const char *driver_sample_log;
/* Optional radio-work drive. The two processes share the requested waits and
   the number of worker ticks acknowledged by reentering its poll. */
static volatile unsigned *radio_work;
static unsigned worker_ticks;
static long long worker_ms;
static int worker_stepped;
static int step_fd = -1;
static int response_clock;
static int eager_clock; /* WAA_TEST_CLOCK_EAGER: the coordinator reads the offset at each clock read, not only at
                           its main poll return, so a test can move time while a blocking D-Bus call is in flight */
static const char *reap_trace;
static pid_t reap_owner;
static volatile unsigned *physical_waits;
/* The coordinator's own timer work, for driven-cadence verdicts: word 0
   counts poll expirations (rc == 0, requested wait > 0) in RUN_TIMEOUTS
   mode, word 1 sums their requested waits as driven ms. A fixture poke or
   any I/O wake advances neither: a stopped process expires nothing. */
static volatile unsigned *timer_stats;

/* The test reads this only on StartRequest timeout. No per-poll I/O. */
static struct {
    unsigned sequence;
    int timeout, result;
    struct pollfd current[COORDINATOR_POLL_FDS], last_wake[COORDINATOR_POLL_FDS];
} *poll_state;
static pid_t poll_owner;
_Static_assert(COORDINATOR_POLL_FDS == 7, "update the test's poll snapshot layout");

/* Count completed waits in the coordinator, including calls outside its
 * main event loop. A forked worker has its own wakeup budget. */
static void completed_wait_for(pid_t owner, unsigned ms)
{
    if (physical_waits && owner == reap_owner)
        __atomic_add_fetch(physical_waits, 1, __ATOMIC_RELAXED);
    if (owner != coordinator) return;
    if (radio_work)
        __atomic_add_fetch(&radio_work[3], 1, __ATOMIC_RELAXED);
    if (response_clock && clock_words[2] == STEPPED) {
        expired_ms += ms;
        clock_words[3] += ms;
    }
}

static void completed_wait(unsigned ms)
{
    completed_wait_for(getpid(), ms);
}

int usleep(useconds_t us)
{
    static int (*real)(useconds_t);
    if (!real) real = dlsym(RTLD_NEXT, "usleep");
    int rc = real(us);
    completed_wait(!rc ? us / 1000 : 0);
    return rc;
}

static unsigned duration_ms(const struct timespec *ts)
{
    return ts->tv_sec * 1000u + ts->tv_nsec / 1000000;
}

int nanosleep(const struct timespec *ts, struct timespec *rem)
{
    static int (*real)(const struct timespec *, struct timespec *);
    if (!real) real = dlsym(RTLD_NEXT, "nanosleep");
    int rc = real(ts, rem);
    completed_wait(!rc ? duration_ms(ts) : 0);
    return rc;
}

int clock_nanosleep(clockid_t id, int flags, const struct timespec *ts, struct timespec *rem)
{
    static int (*real)(clockid_t, int, const struct timespec *, struct timespec *);
    if (!real) real = dlsym(RTLD_NEXT, "clock_nanosleep");
    struct timespec before;
    if (flags & TIMER_ABSTIME) clock_gettime(id, &before);
    int rc = real(id, flags, ts, rem);
    unsigned span = duration_ms(ts);
    if (flags & TIMER_ABSTIME) {
        unsigned start = duration_ms(&before);
        span = (int)(span - start) > 0 ? span - start : 0;
    }
    completed_wait(!rc ? span : 0);
    return rc;
}

int select(int n, fd_set *rd, fd_set *wr, fd_set *ex, struct timeval *tv)
{
    static int (*real)(int, fd_set *, fd_set *, fd_set *, struct timeval *);
    if (!real) real = dlsym(RTLD_NEXT, "select");
    unsigned ms = tv ? tv->tv_sec * 1000u + tv->tv_usec / 1000 : 0;
    int rc = real(n, rd, wr, ex, tv);
    completed_wait(!rc ? ms : 0);
    return rc;
}

ssize_t send(int fd, const void *buf, size_t len, int flags)
{
    static ssize_t (*real_send)(int, const void *, size_t, int);
    if (!real_send)
        real_send = dlsym(RTLD_NEXT, "send");
    ssize_t n = real_send(fd, buf, len, flags);
    /* fwread's periodic reply starts with field=FWR_GATE (0), seq=0,
       rc=0. Other forked helpers also use poll; only step this worker. */
    unsigned header[3];
    if (radio_work && getenv("WAA_TEST_RADIO_STEP") && !worker_stepped && getpid() != coordinator &&
        flags == (MSG_DONTWAIT | MSG_NOSIGNAL) && n >= (ssize_t)sizeof header) {
        memcpy(header, buf, sizeof header);
        if (!header[0] && !header[1] && !header[2]) {
            struct timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            worker_ms = (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
            worker_stepped = 1;
        }
    }
    if (n >= 0 && driver_sample_log) {
        int saved_errno = errno;
        FILE *log = fopen(driver_sample_log, "a");
        driver_sample_log = NULL;
        if (log) {
            fputs("driver_state\n", log);
            fclose(log);
        }
        errno = saved_errno;
    }
    return n;
}

static void ts_late_after_timeout(const struct pollfd *fds, nfds_t count, int rc);

int poll(struct pollfd *fds, nfds_t count, int timeout)
{
    static int (*real_poll)(struct pollfd *, nfds_t, int);
    if (!real_poll)
        real_poll = dlsym(RTLD_NEXT, "poll");
    pid_t owner = count == COORDINATOR_POLL_FDS ? getpid() : 0;
    int main_loop = clock_words && owner && owner == coordinator;
    if (main_loop) {
        if (radio_work)
            radio_work[0] = timeout;
        clock_words[1] = offset_ms;
    }
    if (count == 1 && fds[0].fd == route_fd && (queued_links || route_overflow)) {
        fds[0].revents = POLLIN;
        return 1;
    }
    if (worker_stepped && count == 1 && timeout > 0) {
        /* The worker closes inherited descriptors. Open the clock input here.
           Real requests (including EOF) always take priority over a tick. */
        if (step_fd < 0) {
            step_fd = open(getenv("WAA_TEST_RADIO_STEP"), O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (step_fd < 0) abort();
        }
        struct pollfd both[] = {fds[0], {step_fd, POLLIN, 0}};
        radio_work[1] = timeout;
        __atomic_store_n(&radio_work[2], worker_ticks + 1, __ATOMIC_RELEASE);
        int ready = real_poll(both, 2, -1);
        if (ready < 0) return ready;
        fds[0].revents = both[0].revents;
        if (fds[0].revents) return 1;
        char tick;
        if (read(step_fd, &tick, 1) != 1 || tick != '+') abort();
        worker_ms += timeout;
        worker_ticks++;
        return 0;
    }
    /* The fixture supplies the half-second events in the counted window.
       Host time spent waiting for the next input cannot expire a logical
       timer. The requested interval remains visible in radio_work[0]. */
    int driven = main_loop && radio_work && radio_work[4] && timeout > 0;
    int record = poll_state && owner && owner == poll_owner;
    if (record) {
        __atomic_add_fetch(&poll_state->sequence, 1, __ATOMIC_SEQ_CST);
        poll_state->timeout = timeout;
        memcpy(poll_state->current, fds, sizeof poll_state->current);
        __atomic_add_fetch(&poll_state->sequence, 1, __ATOMIC_SEQ_CST);
    }
    int rc = real_poll(fds, count, driven ? -1 : timeout);
    if (record) {
        __atomic_add_fetch(&poll_state->sequence, 1, __ATOMIC_SEQ_CST);
        poll_state->result = rc >= 0 ? rc : -errno;
        memcpy(poll_state->last_wake, fds, sizeof poll_state->last_wake);
        __atomic_add_fetch(&poll_state->sequence, 1, __ATOMIC_SEQ_CST);
    }
    completed_wait_for(owner ? owner : getpid(), !main_loop && !rc && timeout > 0 ? (unsigned)timeout : 0);
    if (main_loop) {
        const char *wakes = getenv("WAA_TEST_INOTIFY_RETURNS");
        if (wakes && (fds[3].revents & POLLIN)) {
            FILE *log = fopen(wakes, "a");
            if (!log)
                abort();
            fputc('w', log);
            fclose(log);
        }
        /* Publish the AP marker on poll return, so a held dial observes it in
           session_tick before the next worker check. */
        const char *publish = getenv("WAA_TEST_READY_ON_POLL");
        if (publish && (fds[3].revents & POLLIN) && !access(publish, F_OK)) {
            char ready[PATH_MAX];
            snprintf(ready, sizeof ready, "%s/ready", getenv("WAA_AP_RUN"));
            if (rename(publish, ready))
                abort();
        }
        if (clock_words[2] == START_TIMEOUT_CLOCK || clock_words[2] == WALL_AT_POLL) {
            /* Joined gate switches after the last ordinary Handsfree poll.
             * Continue from current monotonic time on the next loop pass. */
            struct timespec ts;
            if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts)) abort();
            clock_origin = ts;
            wall_sampled = 1;
            if (clock_words[2] == START_TIMEOUT_CLOCK) clock_words[2] = RUN_TIMEOUTS;
        } else if (!rc && timeout > 0 && clock_words[2] == RUN_TIMEOUTS) {
            expired_ms += timeout;
            if (timer_stats) {
                __atomic_add_fetch(&timer_stats[0], 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&timer_stats[1], timeout, __ATOMIC_RELAXED);
            }
        }
        /* Deliver the minute-boundary step with the BCA socket readiness,
           even if a timer or the fixture file notification woke us first. */
        if (!response_clock || !clock_words[4] || (rc > 0 && (fds[0].revents & POLLIN))) {
            offset_ms = clock_words[0];
            if (response_clock) clock_words[4] = 0;
        }
        if (response_clock)
            clock_words[3] = duration_ms(&clock_origin) + offset_ms + expired_ms;
    }
    ts_late_after_timeout(fds, count, rc);
    return rc;
}

int clock_gettime(clockid_t id, struct timespec *ts)
{
    static int (*real_clock)(clockid_t, struct timespec *);
    if (!real_clock)
        real_clock = dlsym(RTLD_NEXT, "clock_gettime");
    const char *boot_clock = getenv("WAA_TEST_BOOT_S");
    if (id == CLOCK_BOOTTIME && boot_clock) {
        *ts = (struct timespec){.tv_sec = atol(boot_clock)};
        return 0;
    }
    int rc = real_clock(id, ts);
    if (!rc && clock_words && id == CLOCK_MONOTONIC) {
        if (eager_clock && getpid() == coordinator)
            offset_ms = clock_words[0];
        if ((clock_words[2] == STEPPED || clock_words[2] == RUN_TIMEOUTS ||
             (clock_words[2] == WALL_AT_POLL && wall_sampled)) && getpid() == coordinator)
            *ts = clock_origin;
        unsigned ms = offset_ms + expired_ms;
        long ns = ts->tv_nsec + (long)(ms % 1000) * 1000000;
        ts->tv_sec += ms / 1000 + ns / 1000000000;
        ts->tv_nsec = ns % 1000000000;
    }
    if (!rc && worker_stepped && id == CLOCK_MONOTONIC) {
        ts->tv_sec = worker_ms / 1000;
        ts->tv_nsec = (worker_ms % 1000) * 1000000;
    }
    return rc;
}
/* WAA_TEST_OPENS: every path the coordinator opens, one a line (the sampler's
   reads per second are counted from it). One write per line: the receiver lookup
   thread opens beside the main loop, and a path and its newline written apart
   joined two paths in one line (gate k-upg-merge-22c4caee-1210-193427). */
static void note_open(const char *path)
{
    static int (*real_open)(const char *, int, ...);
    const char *log = getenv("WAA_TEST_OPENS");
    if (!log || !coordinator || getpid() != coordinator)
        return;
    if (!real_open)
        real_open = dlsym(RTLD_NEXT, "open");
    char line[PATH_MAX + 1];
    int n = snprintf(line, sizeof line, "%s\n", path);
    if (n < 0 || n >= (int)sizeof line)
        return;
    int fd = real_open(log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) {
        if (write(fd, line, (size_t)n) < 0) {}
        close(fd);
    }
}

/* The same-path redial fixture reserves both Unix98 PTYs before dialing.
   Route only the first open to the original slave. A real master close then
   hangs it up without racing other users of the shared devpts allocator. */
int open(const char *path, int flags, ...)
{
    static int (*real_open)(const char *, int, ...);
    if (!real_open)
        real_open = dlsym(RTLD_NEXT, "open");
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    note_open(path);
    const char *burst = getenv("WAA_TEST_ROUTE_BURST_AT_PROOF");
    if (burst && getpid() == coordinator && !strcmp(path, burst)) {
        const char *count = getenv("WAA_TEST_ROUTE_LINK_COUNT");
        queued_links = count ? atoi(count) : 0;
        route_overflow = getenv("WAA_TEST_ROUTE_OVERFLOW") != NULL;
        unsetenv("WAA_TEST_ROUTE_BURST_AT_PROOF");
    }
    /* Race the already-published proof: the IPv4 event must be drained
       between the coordinator's sysfs read and its admission decision. */
    const char *drop = getenv("WAA_TEST_DROP_ADDRESS_AT_PROOF");
    if (drop && getpid() == coordinator && !strcmp(path, drop)) {
        if (unlink(getenv("WAA_TEST_ROUTE_ADDR")))
            abort();
        unsetenv("WAA_TEST_DROP_ADDRESS_AT_PROOF");
    }
    /* A stepped test can wait until the worker's next send has queued its
       read result before changing the driver_state fixture or its clock. */
    const char *samples = getenv("WAA_TEST_DRIVER_SAMPLES");
    if (samples && coordinator && getpid() != coordinator) {
        const char *leaf = strrchr(path, '/');
        if (leaf && !strcmp(leaf, "/driver_state"))
            driver_sample_log = samples;
    }
    const char *boot = getenv("WAA_TEST_BOOT_ID");
    if (boot && !strcmp(path, "/proc/sys/kernel/random/boot_id"))
        return real_open(boot, flags, mode);
    /* WAA_TEST_BLOCKING: a debugfs file whose read the driver holds. wl12xx's driver_state_read and the
       fw-statistics readers take wl->mutex with mutex_lock (uninterruptible: O_NONBLOCK does not bound it), and
       a recovery holds that mutex for seconds. That path is a FIFO nobody writes to, opened here without
       O_NONBLOCK: the open waits, in whichever process makes it. */
    const char *blocking = getenv("WAA_TEST_BLOCKING");
    if (blocking && !strcmp(path, blocking))
        flags &= ~O_NONBLOCK;
    const char *first = getenv("WAA_TEST_FIRST_PTY");
    if (first && !strncmp(path, "/dev/pts/", 9)) {
        int fd = real_open(first, flags, mode);
        unsetenv("WAA_TEST_FIRST_PTY");
        return fd;
    }
    return real_open(path, flags, mode);
}

/* Withhold only the named child's completion to exercise delayed reaping.
   SIGKILL still reaches the real helper, leaving an observable zombie. */
pid_t waitpid(pid_t pid, int *status, int options)
{
    static pid_t (*real_wait)(pid_t, int *, int);
    if (!real_wait)
        real_wait = dlsym(RTLD_NEXT, "waitpid");
    const char *path = getenv("WAA_TEST_DELAY_WAITPID");
    if (path && options == WNOHANG) {
        FILE *f = fopen(path, "r");
        long held = -1;
        if (f) {
            if (fscanf(f, "%ld", &held) != 1)
                held = -1;
            fclose(f);
        }
        if (held == pid)
            return 0;
    }
    pid_t result = real_wait(pid, status, options);
    if (result > 0 && reap_trace && getpid() == reap_owner) {
        int saved_errno = errno;
        long long cpu = physical_children_cpu_us();
        long long now = physical_clock_us(CLOCK_MONOTONIC);
        FILE *trace = fopen(reap_trace, "a");
        if (!trace || fprintf(trace, "%lld %lld\n", now, cpu) < 0 || fclose(trace))
            abort();
        errno = saved_errno;
    }
    return result;
}

static void trial_sync_mark(const char *path, const char *file, const char *edge)
{
    struct timespec now;
    FILE *f = fopen(path, "a");
    if (!f || clock_gettime(CLOCK_MONOTONIC, &now))
        abort();
    fprintf(f, "%s %s %lld\n", file, edge, now.tv_sec * 1000LL + now.tv_nsec / 1000000);
    fclose(f);
}

int fsync(int fd)
{
    static int (*real_sync)(int);
    if (!real_sync)
        real_sync = dlsym(RTLD_NEXT, "fsync");
    /* Stall the first checkpoint and want data syncs, leaving unrelated
       files and all subsequent writes at normal speed. */
    const char *trial = getenv("WAA_TEST_ARM_START_DELAY");
    const char *phases = getenv("WAA_TEST_ARM_AP_DELAY");
    const char *sample = getenv("WAA_TEST_ARM_SAMPLE_DELAY");
    const char *snapshots = getenv("WAA_TEST_SNAPSHOT_SYNC");
    char event[80];
    const char *which = NULL;
    if (trial || phases || sample || snapshots) {
        char proc[64], data[1024];
        snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
        int in = open(proc, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (in >= 0) {
            ssize_t n = read(in, data, sizeof data - 1);
            close(in);
            data[n > 0 ? n : 0] = 0;
            if (snapshots && !strncmp(data, "waa-snapshot-v1 ", 16) && strchr(data, '\n') &&
                sscanf(strchr(data, '\n'), "\nevent=%79s", event) == 1) {
                which = event;
                trial = snapshots;
            } else if (sample && n >= 11 && !memcmp(data, "gen=3 boot=", 11) &&
                (strstr(data, " gr=1 ") || strstr(data, " chipmax=0/0/0/0/1/27 "))) {
                which = getpid() == coordinator ? "coordinator" : "worker";
                trial = sample;
            } else if (phases && n >= 11 && !memcmp(data, "gen=3 boot=", 11)) {
                if (strstr(data, " pend=1 "))
                    which = "launch";
                else if (strstr(data, " side=c ") && strstr(data, " rd=1 "))
                    which = "ready";
                trial = phases;
            } else if (trial && n >= 11 && !memcmp(data, "gen=3 boot=", 11) && access("radio-arm", F_OK))
                which = "record";
            else if (trial && n >= 3 && !memcmp(data, "fw=", 3))
                which = "want";
        }
    }
    if (which) {
        trial_sync_mark(trial, which, "begin");
        const char *delay_ms = getenv("WAA_TEST_SNAPSHOT_MS");
        int delay = which == event && delay_ms ? atoi(delay_ms) : phases || sample ? 3200 : 1500;
        poll(NULL, 0, delay);
    }
    int rc = real_sync(fd);
    if (which)
        trial_sync_mark(trial, which, "end");
    const char *path = getenv("WAA_TEST_LOG_SYNC");
    const char *times = getenv("WAA_TEST_LOG_TIMES");
    struct stat file, log;
    if (!rc && times && !fstat(fd, &file) && S_ISDIR(file.st_mode) && getpid() == coordinator) {
        /* The checkpoint syncs the directory under the writer lock. Other
           state-file syncs can share its timestamp and directory inode. */
        int probe = openat(fd, ".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
        if (probe >= 0) {
            int locked = flock(probe, LOCK_EX | LOCK_NB) && errno == EWOULDBLOCK;
            close(probe);
            if (locked)
                trial_sync_mark(times, "directory", "synced");
        }
    }
    if (!rc && path && !fstat(fd, &file) && !stat("daemon.log", &log) &&
        file.st_dev == log.st_dev && file.st_ino == log.st_ino) {
        if (times && getpid() == coordinator) {
            char edge[40];
            snprintf(edge, sizeof edge, "bytes=%lld", (long long)file.st_size);
            trial_sync_mark(times, "journal", edge);
        }
        FILE *f = fopen(path, "w");
        if (f) {
            fprintf(f, "%ld", (long)file.st_size);
            fclose(f);
        }
    }
    return rc;
}

/* A flash write that stalls (WAA_TEST_KEEP_STALL_MS per write) for the
   stock log keeper's copies only: their dot names end in ".part". */
ssize_t write(int fd, const void *buf, size_t n)
{
    static ssize_t (*real_write)(int, const void *, size_t);
    if (!real_write)
        real_write = dlsym(RTLD_NEXT, "write");
    const char *stall = getenv("WAA_TEST_KEEP_STALL_MS");
    if (stall) {
        char link[64], path[4096];
        snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
        ssize_t len = readlink(link, path, sizeof path - 1);
        if (len > 5 && !memcmp(path + len - 5, ".part", 5))
            poll(NULL, 0, atoi(stall));
    }
    /* WAA_TEST_ROW_STALL: the first write holding that text (a journal row) stalls WAA_TEST_ROW_STALL_MS, as a
       flash write can on the car (logw maxima 1.6 s); WAA_TEST_ROW_STALL_MARK is created when the stall begins */
    static int row_stalled;
    const char *row = getenv("WAA_TEST_ROW_STALL");
    if (row && !row_stalled && memmem(buf, n, row, strlen(row))) {
        row_stalled = 1;
        close(open(getenv("WAA_TEST_ROW_STALL_MARK"), O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
        poll(NULL, 0, atoi(getenv("WAA_TEST_ROW_STALL_MS")));
    }
    ssize_t rc = real_write(fd, buf, n);
    int saved_errno = errno;
    if (response_clock && getpid() == coordinator && rc >= 4 && isatty(fd)) {
        const unsigned char *frame = buf;
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now)) abort();
        long long wall_ns = physical_clock_us(CLOCK_MONOTONIC) * 1000;
        FILE *f = fopen(getenv("WAA_TEST_RESPONSE_CLOCK"), "a");
        if (!f) abort();
        fprintf(f, "%u %u %lld\n", frame[2] * 256u + frame[3], duration_ms(&now), wall_ns);
        fclose(f);
    }
    errno = saved_errno;
    /* WAA_TEST_EVIDENCE_DELAY_MS: the daemon held up right after an act another process reacts to (here a
       whole WPP credential frame, type WPP_INFO_RESPONSE 3, written to the phone's PTY): a row stamped after
       the act then lands later than the other side's reaction (joined.py shim_evidence) */
    const char *late = getenv("WAA_TEST_EVIDENCE_DELAY_MS");
    const unsigned char *b = buf;
    if (late && rc == (ssize_t)n && n >= 4 && !b[2] && b[3] == 3 && ((size_t)b[0] << 8 | b[1]) + 4 == n)
        poll(NULL, 0, atoi(late));
    return rc;
}

/* The same for the activation the daemon sends on the system bus (BTPairingResult): the delay follows the
   flush that puts it on the wire (dbus_connection_read_write after the send). */
static int pairing_sent;
dbus_bool_t dbus_connection_send(DBusConnection *c, DBusMessage *m, dbus_uint32_t *serial)
{
    static dbus_bool_t (*real)(DBusConnection *, DBusMessage *, dbus_uint32_t *);
    if (!real)
        real = dlsym(RTLD_NEXT, "dbus_connection_send");
    const char *member = dbus_message_get_member(m);
    if (getenv("WAA_TEST_EVIDENCE_DELAY_MS") && member && !strcmp(member, "BTPairingResult"))
        pairing_sent = 1;
    return real(c, m, serial);
}
dbus_bool_t dbus_connection_read_write(DBusConnection *c, int timeout)
{
    static dbus_bool_t (*real)(DBusConnection *, int);
    if (!real)
        real = dlsym(RTLD_NEXT, "dbus_connection_read_write");
    dbus_bool_t rc = real(c, timeout);
    if (pairing_sent) {
        pairing_sent = 0;
        poll(NULL, 0, atoi(getenv("WAA_TEST_EVIDENCE_DELAY_MS")));
    }
    return rc;
}

/* debugfs for a wireless session without privileges: WAA_TEST_MOUNT names a
   file that records each call; "<file>.fail" makes the mount fail (EPERM). */
static int mount_record(const char *row, const char *target)
{
    const char *path = getenv("WAA_TEST_MOUNT");
    if (!path)
        return 0;
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%s %s%s\n", row, target, *row == 'm' ? " debugfs" : "");
        fclose(f);
    }
    return 1;
}
int mount(const char *source, const char *target, const char *type, unsigned long flags, const void *data)
{
    const char *path = getenv("WAA_TEST_MOUNT");
    char fail[4096];
    if (path && strcmp(source, "none"))
        abort();
    if (path && snprintf(fail, sizeof fail, "%s.fail", path) < (int)sizeof fail && !access(fail, F_OK)) {
        errno = EPERM;
        return -1;
    }
    if (mount_record("mount none", target))
        return strcmp(type, "debugfs") ? (errno = EINVAL, -1) : 0;
    int (*real)(const char *, const char *, const char *, unsigned long, const void *) = dlsym(RTLD_NEXT, "mount");
    return real(source, target, type, flags, data);
}
int umount(const char *target)
{
    if (mount_record("umount", target))
        return 0;
    int (*real)(const char *) = dlsym(RTLD_NEXT, "umount");
    return real(target);
}

/* Limit the substitutions to this product guard process. Its AP status
   subprocesses should inherit their normal host or guest loader settings. */
__attribute__((constructor)) static void private_fixture(void)
{
    reap_trace = getenv("WAA_TEST_REAP_CPU");
    if (reap_trace) reap_owner = getpid();
    const char *poll_path = getenv("WAA_TEST_POLL_STATE");
    if (poll_path) {
        int fd = open(poll_path, O_RDWR | O_CLOEXEC);
        if (fd < 0) abort();
        poll_state = mmap(NULL, sizeof *poll_state, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (poll_state == MAP_FAILED) abort();
        close(fd);
        poll_owner = getpid();
        unsetenv("WAA_TEST_POLL_STATE");
    }
    const char *waits = getenv("WAA_TEST_PHYSICAL_WAITS");
    if (waits) {
        int fd = open(waits, O_RDWR);
        if (fd < 0) abort();
        physical_waits = mmap(NULL, sizeof(unsigned), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (physical_waits == MAP_FAILED) abort();
        close(fd);
    }
    const char *timers = getenv("WAA_TEST_TIMER_STATS");
    if (timers) {
        int fd = open(timers, O_RDWR);
        if (fd < 0) abort();
        timer_stats = mmap(NULL, 2 * sizeof(unsigned), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (timer_stats == MAP_FAILED) abort();
        close(fd);
    }
    const char *clock = getenv("WAA_TEST_CLOCK");
    if (clock) {
        int fd = open(clock, O_RDWR);
        if (fd < 0)
            abort();
        clock_gettime(CLOCK_MONOTONIC, &clock_origin);
        response_clock = getenv("WAA_TEST_RESPONSE_CLOCK") != NULL;
        eager_clock = getenv("WAA_TEST_CLOCK_EAGER") != NULL;
        clock_words = mmap(NULL, (response_clock ? 5 : 3) * sizeof(unsigned),
                           PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (clock_words == MAP_FAILED)
            abort();
        close(fd);
        coordinator = getpid();
        const char *work = getenv("WAA_TEST_RADIO_WORK");
        if (work) {
            fd = open(work, O_RDWR);
            if (fd < 0) abort();
            radio_work = mmap(NULL, 5 * sizeof(unsigned), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (radio_work == MAP_FAILED) abort();
            close(fd);
        }
        unsetenv("WAA_TEST_CLOCK");
    }
    unsetenv("LD_PRELOAD");
}
#define __wrap_socket socket
#define __wrap_getsockopt getsockopt
#define __wrap_ioctl ioctl
#define __wrap_fopen fopen
#define __real_socket ((int (*)(int, int, int))dlsym(RTLD_NEXT, "socket"))
#define __real_fopen ((FILE * (*)(const char *, const char *)) dlsym(RTLD_NEXT, "fopen"))
#else
int __real_socket(int, int, int);
FILE *__real_fopen(const char *, const char *);
#endif
/* The daemon harness (radio_fixture: FIXTURE=<dir>) keeps its kernel inputs
   in that directory; the guard's cwd there is the daemon state directory.
   The narrow guard gate runs in its fixture directory without FIXTURE. */
static const char *fixture_file(const char *name, const char *sub)
{
    static char path[2][4096];
    static unsigned slot;
    const char *dir = getenv("FIXTURE");
    if (!dir || !*dir)
        return name;
    char *p = path[slot++ % 2];
    snprintf(p, sizeof path[0], "%s/%s%s", dir, sub, name);
    return p;
}

#ifdef TEST_PRELOAD
/* WAA_TEST_DIAG: the kernel's inet_diag for the daemon's receive-queue
   sampler. A file line "<local ip> <local port> <remote ip> <remote port> <rxq>"
   is the one established connection the kernel knows; an exact TCPDIAG_GETSOCK
   (18) request for exactly that pair (legacy struct inet_diag_req, as the car's
   3.0 kernel takes it; cookie "none") is answered with an inet_diag_msg whose
   idiag_rqueue is rxq, anything else with NLMSG_ERROR -ENOENT. An optional sixth
   field, ms since the phone's last data, adds INET_DIAG_INFO (3.0's 104-byte
   struct tcp_info) so the daemon can see a stall; optional seventh and
   eighth fields set tcpi_retransmits and tcpi_last_ack_recv (a dead connection).
   The reply goes through a Unix datagram pair standing for the netlink socket. */
static int diag_fd = -1, diag_peer = -1;

/* WAA_TEST_TASKSTATS: the coordinator's TASKSTATS delay-accounting client.
 * The value "refuse" answers the family lookup with an error, "silent" never
 * answers it (the unavailable paths). Otherwise the value is a file of lines:
 *   "<key> <base_ns> <add_ns>"  every GET answers base + add * (GETs so far
 *                               for that pid), so the daemon's begin/end delta
 *                               for itself is exactly add. A numeric key is a
 *                               pid (checked first, so a test can pin each
 *                               member exactly); any other key matches the
 *                               target's comm (the interpreter's name for a
 *                               script).
 *   "trace <path>"              append "<us> <what> <detail>" per request and
 *                               "netlink <inode> <inode>" at socket creation
 *   "slow-family <ms>" "slow-get <ms>"
 *                               answer after <ms>, from a fixture thread; the
 *                               request itself returns at once
 *   "silent-family" "silent-get"  never answer that request kind
 *   "family-after-timeout"      queue the family reply only after the daemon's
 *                               poll on the TASKSTATS socket has returned with
 *                               a timeout: late by construction, on any load
 *   "stop-on-family"            write the family reply, then the coordinator
 *                               SIGSTOPs itself: the reply is already queued
 *                               when its edge's deadline passes while it is
 *                               stopped
 *   "wrong-family" "wrong-seq" "wrong-pid" "bad-version" "short-stats"
 *   "truncated" "one-byte"      malformed GET replies, for the daemon's reply
 *                               validation
 *   "nostat"                    every /proc/stat read in this process fails
 *   "nostat1"                   only the first /proc/stat read fails
 *   "shortstat"                 /proc/stat reads serve a malformed 3-field row
 *   "cpus <16 values>" "cpus2 <16 values>"
 *                               author /proc/stat (cpu0 then cpu1 rows, the
 *                               eight per-cpu fields): the first read serves
 *                               cpus, later reads cpus2
 *   "proc <pid> <born1> <born2> <utime> <stime> <cutime> <cstime>"
 *                               author /proc/<pid>/stat; the born ticks change
 *                               to born2 from the second read on */
static int ts_fd = -1, ts_peer = -1;
#define TS_OFF_VERSION 0
#define TS_OFF_DELAY 24
#define TS_MIN 80
struct ts_counter {
    pid_t pid;
    unsigned count;
};
static struct ts_counter ts_counts[16];
struct ts_author {
    char key[40];
    unsigned long long base, add;
};
struct ts_proc {
    int pid;
    unsigned long long born[2], tick[4];
};
static struct {
    char trace[512];
    int slow_family, slow_get, silent_family, silent_get, stop_family, family_late;
    int wrong_family, wrong_seq, wrong_pid, bad_version, short_stats, truncated, one_byte, nostat;
    int have_cpus, have_cpus2, shortstat, nostat1;
    unsigned long long cpus[2][8], cpus2[2][8];
    struct ts_author auth[16];
    unsigned auth_n;
    struct ts_proc proc[8];
    unsigned proc_n;
} ts_fix;
/* Open counters survive the re-parse: the variant order is per read, and the
 * parse runs between the chain's reads too. */
static unsigned ts_stat_opens, ts_proc_opens[8];

/* The authors file is re-read per request: a test rewrites it between the
 * chain's edges. */
static void ts_parse(void)
{
    memset(&ts_fix, 0, sizeof ts_fix);
    const char *env = getenv("WAA_TEST_TASKSTATS");
    if (!env || !*env || !strcmp(env, "silent") || !strcmp(env, "refuse"))
        return;
    FILE *f = __real_fopen(env, "r");
    if (!f)
        return;
    char line[512], *tok[20];
    while (fgets(line, sizeof line, f)) {
        int n = 0;
        for (char *p = strtok(line, " \t\r\n"); p && n < 20; p = strtok(NULL, " \t\r\n"))
            tok[n++] = p;
        if (!n)
            continue;
        struct ts_proc *pr = NULL;
        if (n >= 7 && !strcmp(tok[0], "proc") && ts_fix.proc_n < 8) {
            pr = &ts_fix.proc[ts_fix.proc_n++];
            pr->pid = atoi(tok[1]);
            for (int i = 0; i < 2; i++)
                pr->born[i] = strtoull(tok[2 + i], NULL, 10);
            for (int i = 0; i < 4; i++)
                pr->tick[i] = strtoull(tok[4 + i], NULL, 10);
        } else if (n == 17 && !strcmp(tok[0], "cpus")) {
            ts_fix.have_cpus = 1;
            for (int cpu = 0; cpu < 2; cpu++)
                for (int i = 0; i < 8; i++)
                    ts_fix.cpus[cpu][i] = strtoull(tok[1 + cpu * 8 + i], NULL, 10);
        } else if (n == 17 && !strcmp(tok[0], "cpus2")) {
            ts_fix.have_cpus2 = 1;
            for (int cpu = 0; cpu < 2; cpu++)
                for (int i = 0; i < 8; i++)
                    ts_fix.cpus2[cpu][i] = strtoull(tok[1 + cpu * 8 + i], NULL, 10);
        } else if (n == 2 && !strcmp(tok[0], "trace")) {
            snprintf(ts_fix.trace, sizeof ts_fix.trace, "%s", tok[1]);
        } else if (n == 2 && !strcmp(tok[0], "slow-family")) {
            ts_fix.slow_family = atoi(tok[1]);
        } else if (n == 2 && !strcmp(tok[0], "slow-get")) {
            ts_fix.slow_get = atoi(tok[1]);
        } else if (n == 1 && !strcmp(tok[0], "silent-family")) {
            ts_fix.silent_family = 1;
        } else if (n == 1 && !strcmp(tok[0], "silent-get")) {
            ts_fix.silent_get = 1;
        } else if (n == 1 && !strcmp(tok[0], "family-after-timeout")) {
            ts_fix.family_late = 1;
        } else if (n == 1 && !strcmp(tok[0], "stop-on-family")) {
            ts_fix.stop_family = 1;
        } else if (n == 1 && !strcmp(tok[0], "wrong-family")) {
            ts_fix.wrong_family = 1;
        } else if (n == 1 && !strcmp(tok[0], "wrong-seq")) {
            ts_fix.wrong_seq = 1;
        } else if (n == 1 && !strcmp(tok[0], "wrong-pid")) {
            ts_fix.wrong_pid = 1;
        } else if (n == 1 && !strcmp(tok[0], "bad-version")) {
            ts_fix.bad_version = 1;
        } else if (n == 1 && !strcmp(tok[0], "short-stats")) {
            ts_fix.short_stats = 1;
        } else if (n == 1 && !strcmp(tok[0], "truncated")) {
            ts_fix.truncated = 1;
        } else if (n == 1 && !strcmp(tok[0], "one-byte")) {
            ts_fix.one_byte = 1;
        } else if (n == 1 && !strcmp(tok[0], "nostat")) {
            ts_fix.nostat = 1;
        } else if (n == 1 && !strcmp(tok[0], "shortstat")) {
            ts_fix.shortstat = 1;
        } else if (n == 1 && !strcmp(tok[0], "nostat1")) {
            ts_fix.nostat1 = 1;
        } else if (n == 3 && ts_fix.auth_n < 16) {
            struct ts_author *a = &ts_fix.auth[ts_fix.auth_n++];
            snprintf(a->key, sizeof a->key, "%s", tok[0]);
            a->base = strtoull(tok[1], NULL, 10);
            a->add = strtoull(tok[2], NULL, 10);
        }
    }
    fclose(f);
}

static void ts_trace(const char *what, unsigned long detail)
{
    if (!ts_fix.trace[0])
        return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    FILE *f = fopen(ts_fix.trace, "a");
    if (!f)
        return;
    fprintf(f, "%lld %s %lu\n", (long long)(now.tv_sec * 1000000LL + now.tv_nsec / 1000), what, detail);
    fclose(f);
}

#ifdef TEST_PRELOAD
/* A delayed answer must not sit inside the daemon's sendto: the deadline
 * bounds the send, so the reply is written from a fixture thread instead. */
struct ts_later {
    unsigned char buf[4200];
    size_t len;
    int ms;
};

static void *ts_answer_later(void *arg)
{
    struct ts_later *late = arg;
    struct timespec pause = {.tv_sec = late->ms / 1000,
                             .tv_nsec = (long)(late->ms % 1000) * 1000000L};
    nanosleep(&pause, NULL);
    if (write(ts_peer, late->buf, late->len) == (ssize_t)late->len)
        ts_trace("reply", late->len);
    free(late);
    return NULL;
}

/* 0 = not intercepted, 1 = the open must fail, else the authored FILE. */
static int ts_open_must_fail;

static FILE *ts_fopen(const char *path)
{
    ts_parse();
    ts_open_must_fail = 0;
    if (!strcmp(path, "/proc/stat")) {
        unsigned opens = ts_stat_opens++;
        if (ts_fix.nostat || (ts_fix.nostat1 && !opens)) {
            /* nostat: every read fails; nostat1: only the baseline read */
            ts_open_must_fail = 1;
            return NULL;
        }
        if (ts_fix.shortstat) {
            static char short_buf[64];
            int n = snprintf(short_buf, sizeof short_buf, "cpu0 1 2 3\n");
            return n > 0 ? fmemopen(short_buf, n, "r") : NULL;
        }
        if (ts_fix.have_cpus || ts_fix.have_cpus2) {
            static char buf[256];
            unsigned long long (*v)[8] = opens ? ts_fix.cpus2 : ts_fix.cpus;
            int n = snprintf(buf, sizeof buf,
                             "cpu0 %llu %llu %llu %llu %llu %llu %llu %llu\n"
                             "cpu1 %llu %llu %llu %llu %llu %llu %llu %llu\n",
                             v[0][0], v[0][1], v[0][2], v[0][3], v[0][4], v[0][5], v[0][6],
                             v[0][7], v[1][0], v[1][1], v[1][2], v[1][3], v[1][4], v[1][5],
                             v[1][6], v[1][7]);
            return n > 0 ? fmemopen(buf, n, "r") : NULL;
        }
        return NULL;
    }
    if (ts_fix.proc_n && !strncmp(path, "/proc/", 6)) {
        char *end;
        long pid = strtol(path + 6, &end, 10);
        if (end && !strcmp(end, "/stat") && pid > 0)
            for (unsigned i = 0; i < ts_fix.proc_n; i++)
                if (ts_fix.proc[i].pid == pid) {
                    static char buf[192];
                    struct ts_proc *p = &ts_fix.proc[i];
                    unsigned long long born = p->born[p->born[1] && ts_proc_opens[i]++ ? 1 : 0];
                    int n = snprintf(buf, sizeof buf,
                                     "%ld (fixture) S 0 0 0 0 0 0 0 0 0 0 %llu %llu %llu %llu "
                                     "0 0 0 0 %llu\n",
                                     pid, p->tick[0], p->tick[1], p->tick[2], p->tick[3], born);
                    return n > 0 ? fmemopen(buf, n, "r") : NULL;
                }
    }
    return NULL;
}

/* ms < 0: hold the reply until a poll on the TASKSTATS socket times out. */
static unsigned char ts_held[4200];
static size_t ts_held_len;

static void ts_late_after_timeout(const struct pollfd *fds, nfds_t count, int rc)
{
    if (rc || !ts_held_len || count != 1 || fds[0].fd != ts_fd || ts_fd < 0)
        return;
    size_t len = ts_held_len;
    ts_held_len = 0;
    if (write(ts_peer, ts_held, len) == (ssize_t)len)
        ts_trace("reply", len);
}

static void ts_send_reply(const unsigned char *out, size_t len, int ms)
{
    if (ms < 0 && len <= sizeof ts_held) {
        memcpy(ts_held, out, len);
        ts_held_len = len;
        return;
    }
    if (ms > 0) {
        struct ts_later *late = malloc(sizeof *late);
        if (late) {
            memcpy(late->buf, out, len);
            late->len = len;
            late->ms = ms;
            pthread_attr_t detached;
            pthread_attr_init(&detached);
            pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
            pthread_t thread;
            if (!pthread_create(&thread, &detached, ts_answer_later, late))
                return;
            free(late);
        }
    }
    if (write(ts_peer, out, len) == (ssize_t)len)
        ts_trace("reply", len);
}
#endif
static int ts_reply(unsigned char *out, unsigned type, unsigned cmd, unsigned seq,
                   const unsigned char *body, size_t body_len, int ms)
{
    unsigned len = 16 + 4 + body_len;
    memset(out, 0, 16); /* the header fields this builder does not set must not hold stale bytes */
    out[0] = len & 255; out[1] = len >> 8 & 255;
    out[4] = type & 255; out[5] = type >> 8 & 255;
    out[8] = seq & 255; out[9] = seq >> 8 & 255; out[10] = seq >> 16 & 255; out[11] = seq >> 24 & 255;
    out[16] = cmd;
    if (body_len)
        memcpy(out + 20, body, body_len);
#ifdef TEST_PRELOAD
    ts_send_reply(out, len, ms);
    return 0;
#else
    return write(ts_peer, out, len) == (int)len ? 0 : -1;
#endif
}
/* The comm-keyed fallback for authors lines without a pid. */
static const char *ts_comm(pid_t pid)
{
    static char comm[32];
    int (*real_open)(const char *, int, ...) = dlsym(RTLD_NEXT, "open");
    char comm_path[64];
    snprintf(comm_path, sizeof comm_path, "/proc/%d/comm", pid);
    int cfd = real_open(comm_path, O_RDONLY | O_CLOEXEC);
    if (cfd >= 0) {
        ssize_t got = read(cfd, comm, sizeof comm - 1);
        close(cfd);
        if (got <= 0)
            comm[0] = 0;
        else
            comm[got > 0 && comm[got - 1] == '\n' ? got - 1 : got] = 0;
    }
    return comm;
}
/* Under an emulator (qemu) the coordinator's comm is the emulator's name, not
   the launched binary's: the begin's author keys the binary name, which the
   comm read cannot see. For every pid, compare against the basename of the
   LAST token of /proc/<pid>/cmdline too; on a native host that basename
   equals the comm for the binary's own process, so nothing new matches. */
static const char *ts_bin_name(pid_t pid)
{
    static char name[64];
    name[0] = 0;
    int (*real_open)(const char *, int, ...) = dlsym(RTLD_NEXT, "open");
    char cmd_path[64];
    snprintf(cmd_path, sizeof cmd_path, "/proc/%d/cmdline", pid);
    int cfd = real_open(cmd_path, O_RDONLY | O_CLOEXEC);
    if (cfd >= 0) {
        char cmd[512];
        ssize_t got = read(cfd, cmd, sizeof cmd - 1);
        close(cfd);
        if (got > 0) {
            cmd[got] = 0;
            /* the last NUL-separated token is the binary path */
            char *arg = cmd;
            for (char *p = cmd; p < cmd + got; p++)
                if (!*p && p + 1 < cmd + got && p[1])
                    arg = p + 1;
            char *slash = strrchr(arg, '/');
            snprintf(name, sizeof name, "%.*s", (int)sizeof name - 1,
                     slash ? slash + 1 : arg);
        }
    }
    return name;
}
static ssize_t taskstats(const unsigned char *q, size_t n)
{
    const char *env = getenv("WAA_TEST_TASKSTATS");
    unsigned char out[4224];
    unsigned seq = q[8] | q[9] << 8 | q[10] << 16 | (unsigned)q[11] << 24;
    ts_parse();
    ts_trace("send", (unsigned long)seq);
    if (n >= 24 && (q[4] | q[5] << 8) == 0x10 && q[16] == 3 /* CTRL_CMD_GETFAMILY */) {
        int file_mode = env && *env && strcmp(env, "silent") && strcmp(env, "refuse");
        if (!file_mode ? !strcmp(env, "silent") : ts_fix.silent_family)
            return (ssize_t)n; /* no answer at all: the row must not stall the loop */
        if (!file_mode ? !strcmp(env, "refuse") : 0) {
            int32_t err = -ENOENT;
            unsigned len = 16 + 20;
            memset(out, 0, len);
            out[0] = len & 255; out[1] = len >> 8 & 255;
            out[4] = 2; out[8] = seq & 255; out[9] = seq >> 8 & 255;
            memcpy(out + 16, &err, 4);
            memcpy(out + 20, q, 16);
            return write(ts_peer, out, len) == (int)len ? (ssize_t)n : -1;
        }
        /* CTRL_ATTR_FAMILY_ID = 0x19 */
        unsigned char body[] = {8, 0, 1, 0, 0x19, 0, 0, 0};
        int written = ts_reply(out, 0x10, 1, seq, body, sizeof body,
                               file_mode ? (ts_fix.family_late ? -1 : ts_fix.slow_family) : 0);
        if (!written && ts_fix.stop_family)
            /* The coordinator stops mid-edge with the reply already queued:
             * only a reader that reads before it waits can accept it. */
            kill(getpid(), SIGSTOP);
        return written ? -1 : (ssize_t)n;
    }
    if (n >= 28 && (q[4] | q[5] << 8) == 0x19 && q[16] == 1 /* TASKSTATS_CMD_GET */) {
        unsigned attr = q[22] | q[23] << 8;
        pid_t pid;
        memcpy(&pid, q + 24, 4);
        unsigned long long delay = 0;
        if (ts_fix.silent_get)
            return (ssize_t)n; /* no answer: the edge's deadline must stop the queries */
        if (attr == 1 || attr == 2) { /* PID or TGID */
            unsigned count = 0;
            struct ts_counter *slot = NULL;
            for (unsigned i = 0; i < sizeof ts_counts / sizeof *ts_counts; i++) {
                if (ts_counts[i].pid == pid && ts_counts[i].count) {
                    slot = &ts_counts[i];
                    break;
                }
                if (!ts_counts[i].count)
                    slot = &ts_counts[i];
            }
            if (!slot)
                slot = &ts_counts[0], slot->pid = 0;
            if (slot->pid != pid)
                slot->pid = pid, slot->count = 0;
            slot->count++;
            count = slot->count;
            for (unsigned i = 0; i < ts_fix.auth_n; i++) {
                struct ts_author *a = &ts_fix.auth[i];
                int pid_key = atoi(a->key);
                /* An author keyed by the binary's basename also matches a
                   process the loader fronts (qemu): its comm is the
                   interpreter's, its cmdline still names the binary. On a
                   native host the basename equals the comm, so nothing new
                   matches there. */
                const char *bin = ts_bin_name(pid);
                if ((pid_key > 0 && pid_key == pid) ||
                    (pid_key <= 0 && (!strcmp(a->key, ts_comm(pid)) ||
                                      (*bin && !strcmp(a->key, bin))))) {
                    delay = a->base + a->add * (count - 1);
                    break; /* the first matching line wins, as the file is read top down */
                }
            }
        }
        unsigned char stats[TS_MIN] = {0};
        stats[TS_OFF_VERSION] = ts_fix.bad_version ? 9 : 8;
        memcpy(stats + TS_OFF_DELAY, &delay, 8);
        unsigned stats_len = ts_fix.short_stats ? 4 + 40 : 4 + TS_MIN;
        /* The aggregate: nest header, then the pid/tgid attr (u32 payload),
         * then the stats attr (nlattr framing: u16 len, u16 type, payload). */
        unsigned char framed[4096];
        unsigned char *at = framed + 4;
        pid_t named = ts_fix.wrong_pid ? pid + 1 : pid;
        at[0] = 8; at[1] = 0; at[2] = attr & 255; at[3] = attr >> 8 & 255;
        memcpy(at + 4, &named, 4);
        at += 8;
        at[0] = stats_len & 255; at[1] = stats_len >> 8 & 255; at[2] = 3; at[3] = 0;
        memcpy(at + 4, stats, stats_len - 4);
        at += stats_len;
        unsigned nest = (unsigned)(at - framed);
        framed[0] = nest & 255; framed[1] = nest >> 8 & 255;
        framed[2] = attr == 1 ? 4 : 5; /* AGGR_PID or AGGR_TGID */
        framed[3] = 0x80;              /* NLA_F_NESTED */
        unsigned type = ts_fix.wrong_family ? 0x1c : 0x19;
        unsigned rseq = ts_fix.wrong_seq ? seq + 1 : seq;
        if (ts_fix.one_byte) {
            out[0] = 1;
            return ts_reply(out, type, 2, rseq, NULL, 0, ts_fix.slow_get) ? -1 : (ssize_t)n;
        }
        size_t pad = ts_fix.truncated ? 4096 - (16 + 4 + nest) : 0;
        return ts_reply(out, type, 2, rseq, framed, nest + pad, ts_fix.slow_get) ? -1 : (ssize_t)n;
    }
    return (ssize_t)n; /* no answer */
}

static int nl_fd = -1, nl_peer = -1;
static void nl_p16(unsigned char *p, unsigned v) { p[0] = v & 255; p[1] = v >> 8 & 255; }
static void nl_p32(unsigned char *p, uint32_t v) { nl_p16(p, v & 0xffff); nl_p16(p + 2, v >> 16); }
static uint32_t nl_g32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static ssize_t nl80211(const unsigned char *q, size_t n)
{
    static const uint32_t addr[] = {0x2000991c, 0x80305560, 0x200079a0, 0x20009d14, 0x20007f4c,
                                    0x20007980, 0x20009904, 0x0000de5c, 0x00019318};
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
        if (sel >= sizeof(addr) / sizeof(addr[0]))
            abort();
        nl_p32(out + 32, addr[sel]), nl_p32(out + 36, sel == 4 ? 1 : 4);
        /* The identity signatures are documented in git show 98b3038b:PHASE1_KO.md, line 174. */
        nl_p32(out + 40, sel == 7 ? 0x80caf080 : sel == 8 ? 0xd0582801 : 0);
    } else
        return (ssize_t)n; /* no answer */
    nl_p32(out, (uint32_t)len);
    return write(nl_peer, out, len) == (ssize_t)len ? (ssize_t)n : -1;
}
ssize_t recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *len)
{
    ssize_t (*real)(int, void *, size_t, int, struct sockaddr *, socklen_t *) = dlsym(RTLD_NEXT, "recvfrom");
    if (fd == nl_fd || fd == ts_fd) {
        if (from && len && *len >= sizeof(struct sockaddr_nl)) {
            *(struct sockaddr_nl *)from = (struct sockaddr_nl){.nl_family = AF_NETLINK};
            *len = sizeof(struct sockaddr_nl);
        }
        return real(fd, buf, n, flags, NULL, NULL);
    }
    return real(fd, buf, n, flags, from, len);
}

ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t len)
{
    static ssize_t (*real)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
    if (!real)
        real = dlsym(RTLD_NEXT, "sendto");
    if (fd >= 0 && fd == ts_fd)
        return taskstats(buf, n);
    if (fd >= 0 && fd == nl_fd)
        return nl80211(buf, n);
    if (fd < 0 || fd != diag_fd)
        return real(fd, buf, n, flags, to, len);
    const unsigned char *q = buf;
    uint32_t want_l = 0, want_r = 0, rxq = 0, quiet = 0, retrans = 0, ack = 0;
    unsigned lport = 0, rport = 0;
    char l[32], r[32];
    FILE *f = __real_fopen(getenv("WAA_TEST_DIAG"), "r");
    int fields = f ? fscanf(f, "%31s %u %31s %u %u %u %u %u", l, &lport, r, &rport, &rxq, &quiet, &retrans, &ack) : 0;
    int have = fields >= 5, info = fields >= 6;
    if (f)
        fclose(f);
    if (have) {
        want_l = inet_addr(l);
        want_r = inet_addr(r);
    }
    uint16_t type, nflags, sport, dport;
    uint32_t seq, src, dst, c0, c1;
    memcpy(&type, q + 4, 2);
    memcpy(&nflags, q + 6, 2);
    memcpy(&seq, q + 8, 4);
    memcpy(&sport, q + 20, 2);
    memcpy(&dport, q + 22, 2);
    memcpy(&src, q + 24, 4);
    memcpy(&dst, q + 40, 4);
    memcpy(&c0, q + 60, 4);
    memcpy(&c1, q + 64, 4);
    int match = have && n == 76 && type == 18 && nflags == 1 && q[16] == AF_INET && src == want_l &&
                dst == want_r && sport == htons(lport) && dport == htons(rport) && c0 == ~0u && c1 == ~0u;
    unsigned char out[16 + 72 + 4 + 104] = {0};
    uint32_t total = match ? 16 + 72 + (info ? 4 + 104 : 0) : 16 + 20;
    uint16_t rtype = match ? 18 : 2;
    memcpy(out, &total, 4);
    memcpy(out + 4, &rtype, 2);
    memcpy(out + 8, &seq, 4);
    if (match) {
        out[16] = AF_INET;
        out[17] = 1; /* TCP_ESTABLISHED */
        memcpy(out + 20, q + 20, 48); /* the socket's id, as the kernel answers it (resources.c checks it) */
        memcpy(out + 16 + 56, &rxq, 4);
        if (info) { /* struct rtattr {len, type 2 INET_DIAG_INFO}, then tcp_info: last_data_recv is word 13 */
            uint16_t alen = 4 + 104, atype = 2;
            memcpy(out + 16 + 72, &alen, 2);
            memcpy(out + 16 + 74, &atype, 2);
            out[16 + 76 + 5] = 7; /* tcpi_options: qr05 boot 111 daemon.log:18296, ts,sack,ws */
            memcpy(out + 16 + 76 + 13 * 4, &quiet, 4);
            out[16 + 76 + 2] = (unsigned char)retrans;
            memcpy(out + 16 + 76 + 14 * 4, &ack, 4);
        }
    } else {
        int32_t err = -ENOENT;
        memcpy(out + 16, &err, 4);
        memcpy(out + 20, q, 16);
    }
    if (write(diag_peer, out, total) != (ssize_t)total)
        return -1;
    return (ssize_t)n;
}
#endif

#ifdef TEST_PRELOAD
/* The AP fixture changes a file instead of configuring wlan0. Convert its
   ordered inotify edges to the IPv4 devinet notifications from Linux 3.0.35. */
static int route_link_wd = -1;
static char route_leaf[NAME_MAX + 1];

struct route_link {
    struct nlmsghdr header;
    struct ifinfomsg link;
    struct rtattr ifname;
    char name[8];
};

static struct route_link route_link_message(int up)
{
    /* Stock Linux 3.0.35 linkwatch reports carrier in ifi_flags and
       rtnl_fill_ifinfo supplies IFLA_IFNAME (net/core/rtnetlink.c). */
    return (struct route_link){
        .header = {.nlmsg_len = sizeof(struct route_link), .nlmsg_type = RTM_NEWLINK},
        .link = {.ifi_index = 2, .ifi_flags = up ? IFF_LOWER_UP : 0},
        .ifname = {.rta_len = RTA_LENGTH(sizeof "wlan0"), .rta_type = IFLA_IFNAME},
        .name = "wlan0",
    };
}


int bind(int fd, const struct sockaddr *addr, socklen_t len)
{
    int (*real)(int, const struct sockaddr *, socklen_t) = dlsym(RTLD_NEXT, "bind");
    if (fd >= 0 && (fd == nl_fd || fd == ts_fd))
        return 0;
    if (fd != route_fd || addr->sa_family != AF_NETLINK)
        return real(fd, addr, len);
    unsigned groups = ((const struct sockaddr_nl *)addr)->nl_groups;
    if (groups != RTMGRP_IPV4_IFADDR && groups != (RTMGRP_IPV4_IFADDR | RTMGRP_LINK))
        abort();
    route_link_wd = -1;
    const char *sysfs = getenv("WAA_WLAN_SYS");
    if ((groups & RTMGRP_LINK) && sysfs) {
        route_link_wd = inotify_add_watch(fd, sysfs, IN_MOVED_TO);
        if (route_link_wd < 0)
            abort();
    }
    char path[PATH_MAX];
    const char *assigned = getenv("WAA_TEST_ROUTE_ADDR");
    if (!assigned)
        assigned = getenv("WAA_FIXTURE_ADDR");
    if (snprintf(path, sizeof path, "%s", assigned) >= (int)sizeof path)
        abort();
    char *leaf = strrchr(path, '/');
    if (!leaf || strlen(leaf + 1) >= sizeof route_leaf)
        abort();
    strcpy(route_leaf, leaf + 1);
    *leaf = 0;
    return inotify_add_watch(fd, path, IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO) < 0 ? -1 : 0;
}

ssize_t recvmsg(int fd, struct msghdr *msg, int flags)
{
    ssize_t (*real)(int, struct msghdr *, int) = dlsym(RTLD_NEXT, "recvmsg");
    if (fd != route_fd)
        return real(fd, msg, flags);
    if (queued_links) {
        /* Replay the burst at admission. Linux 3.0.35 linkwatch sends each
           notification in its own datagram, as measured on the stock kernel. */
        struct route_link row = route_link_message(1);
        *(struct sockaddr_nl *)msg->msg_name = (struct sockaddr_nl){.nl_family = AF_NETLINK};
        msg->msg_namelen = sizeof(struct sockaddr_nl);
        msg->msg_flags = 0;
        if (sizeof row > msg->msg_iov->iov_len)
            abort();
        memcpy(msg->msg_iov->iov_base, &row, sizeof row);
        queued_links--;
        return sizeof row;
    }
    if (route_overflow) {
        route_overflow = 0;
        errno = ENOBUFS;
        return -1;
    }
    union { struct inotify_event event; char bytes[4096]; } events;
    ssize_t n = read(fd, events.bytes, sizeof events.bytes);
    if (n < 0)
        return n;
    *(struct sockaddr_nl *)msg->msg_name = (struct sockaddr_nl){.nl_family = AF_NETLINK};
    msg->msg_namelen = sizeof(struct sockaddr_nl);
    msg->msg_flags = 0;
    size_t used = 0;
    for (ssize_t pos = 0; pos < n;) {
        struct inotify_event *e = (void *)(events.bytes + pos);
        pos += sizeof *e + e->len;
        if (e->mask & IN_Q_OVERFLOW || (e->len && !strcmp(e->name, ".address-loss"))) {
            errno = ENOBUFS;
            return -1;
        }
        if (e->wd == route_link_wd && e->len && !strcmp(e->name, "carrier")) {
            char path[PATH_MAX];
            snprintf(path, sizeof path, "%s/carrier", getenv("WAA_WLAN_SYS"));
            FILE *carrier = fopen(path, "r");
            if (!carrier)
                abort();
            int up = fgetc(carrier) == '1';
            fclose(carrier);
            struct route_link row = route_link_message(up);
            if (used + sizeof row > msg->msg_iov->iov_len)
                abort();
            memcpy((char *)msg->msg_iov->iov_base + used, &row, sizeof row);
            used += sizeof row;
            continue;
        }
        if (!e->len || strcmp(e->name, route_leaf))
            continue;
        struct {
            struct nlmsghdr header;
            struct ifaddrmsg address;
            struct rtattr local;
            struct in_addr ip;
            struct rtattr label;
            char name[8];
        } row = {
            .header = {.nlmsg_type = e->mask & (IN_CREATE | IN_MOVED_TO) ? RTM_NEWADDR : RTM_DELADDR},
            .address = {.ifa_family = AF_INET, .ifa_index = 2},
            .local = {.rta_len = RTA_LENGTH(4), .rta_type = IFA_LOCAL},
            .label = {.rta_len = RTA_LENGTH(sizeof "wlan0"), .rta_type = IFA_LABEL},
            .name = "wlan0",
        };
        row.header.nlmsg_len = sizeof row;
        const char *ip = getenv("WAA_AP_IP");
        row.ip.s_addr = inet_addr(ip ? ip : "192.168.53.1");
        if (used + sizeof row > msg->msg_iov->iov_len)
            abort();
        memcpy((char *)msg->msg_iov->iov_base + used, &row, sizeof row);
        used += sizeof row;
    }
    if (!used) {
        errno = EAGAIN;
        return -1;
    }
    return used;
}
#endif

int __wrap_socket(int family, int type, int protocol)
{
    if (family == AF_INET && protocol == IPPROTO_RAW)
        return __real_socket(family, SOCK_DGRAM, 0);
#ifdef TEST_PRELOAD
    if (family == AF_NETLINK && protocol == NETLINK_ROUTE && getenv("WAA_FIXTURE_ADDR"))
        return route_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (family == AF_NETLINK && protocol == NETLINK_GENERIC && getenv("WAA_TEST_TASKSTATS")) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_DGRAM | (type & (SOCK_CLOEXEC | SOCK_NONBLOCK)), 0, sv))
            return -1;
        ts_fd = sv[0];
        ts_peer = sv[1];
        /* The fd-inheritance tests match this pair's inodes against the
         * worker's and the daemon's open descriptors. */
        ts_parse();
        if (ts_fix.trace[0]) {
            struct stat a, b;
            if (!fstat(sv[0], &a) && !fstat(sv[1], &b)) {
                ts_trace("netlink-fd", a.st_ino);
                ts_trace("netlink-peer", b.st_ino);
            }
        }
        return ts_fd;
    }
    if (family == AF_NETLINK && protocol == NETLINK_GENERIC && getenv("WAA_TEST_NL80211")) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_DGRAM | (type & SOCK_CLOEXEC), 0, sv))
            return -1;
        nl_fd = sv[0];
        nl_peer = sv[1];
        return nl_fd;
    }
    if (family == AF_NETLINK && protocol == 4 && getenv("WAA_TEST_DIAG")) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_DGRAM | (type & (SOCK_CLOEXEC | SOCK_NONBLOCK)), 0, sv))
            return -1;
        diag_fd = sv[0];
        diag_peer = sv[1];
        return sv[0];
    }
#endif
    return __real_socket(family, type, protocol);
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    (void)fd;
    va_list args;
    va_start(args, request);
    struct ifreq *r = va_arg(args, struct ifreq *);
    va_end(args);
    if (request != SIOCGIFADDR && request != SIOCGIFNETMASK) {
#ifdef TEST_PRELOAD
        int (*real)(int, unsigned long, ...) = dlsym(RTLD_NEXT, "ioctl");
        return real(fd, request, r);
#else
        return -1;
#endif
    }
#ifdef TEST_PRELOAD
    const char *rtnl = getenv("WAA_TEST_RTNL_HELD");
    /* Stock Linux 3.0.35 devinet_ioctl takes RTNL for SIOCGIFADDR.
       Model it while stock cfg80211 testmode holds the same lock. */
    if (request == SIOCGIFADDR && rtnl && !access(rtnl, F_OK))
        poll(NULL, 0, 10000);
#endif
    const char *assigned = getenv("WAA_FIXTURE_ADDR");
#ifdef TEST_PRELOAD
    if (request == SIOCGIFADDR && getenv("WAA_TEST_SNAPSHOT_ADDR")) {
        assigned = getenv("WAA_TEST_SNAPSHOT_ADDR");
        /* Keep this snapshot's exit pending in the waitpid fixture until the test releases it. */
        const char *delay = getenv("WAA_TEST_DELAY_WAITPID");
        if (delay) {
            FILE *f = fopen(delay, "w");
            if (!f)
                abort();
            fprintf(f, "%ld\n", (long)getpid());
            fclose(f);
        }
    }
#endif
    if (assigned && access(assigned, F_OK)) {
        errno = EADDRNOTAVAIL;
        return -1;
    }
    const char *ip = getenv("WAA_AP_IP");
    ((struct sockaddr_in *)&r->ifr_addr)->sin_addr.s_addr =
        inet_addr(request == SIOCGIFADDR ? (ip ? ip : "192.168.53.1") : "255.255.255.0");
    return 0;
}

int __wrap_getsockopt(int fd, int level, int opt, void *out, socklen_t *len)
{
#ifdef TEST_PRELOAD
    if (level != IPPROTO_IP || (opt != IPT_SO_GET_INFO && opt != IPT_SO_GET_ENTRIES)) {
        int (*real)(int, int, int, void *, socklen_t *) = dlsym(RTLD_NEXT, "getsockopt");
        return real(fd, level, opt, out, len);
    }
#else
    (void)fd;
    (void)len;
#endif
    static unsigned counter;
    /* A stock-like chain entry whose counters change on every read, then the
       receiver rule as lib.sh adds it; its packet count is 3 once "syn" exists. */
    /* XT_ALIGN is missing from the ARM toolchain's 2.6-era headers; both ABIs align to 8. */
#define FIX_ALIGN(n) (((n) + 7u) & ~7u)
    enum { MATCH = FIX_ALIGN(sizeof(struct xt_entry_match) + sizeof(struct xt_tcp)),
           RULE = sizeof(struct ipt_entry) + MATCH + FIX_ALIGN(sizeof(struct xt_standard_target)) };
    if (level != IPPROTO_IP)
        return -1;
    if (opt == IPT_SO_GET_INFO) {
        ((struct ipt_getinfo *)out)->size = sizeof(struct ipt_entry) + RULE;
    } else if (opt == IPT_SO_GET_ENTRIES) {
        struct ipt_entry *e = ((struct ipt_get_entries *)out)->entrytable;
        e->next_offset = e->target_offset = sizeof *e;
        e->counters.pcnt = ++counter;
        if (!access("changed", F_OK))
            e->ip.proto = 6;
        struct ipt_entry *r = (void *)((char *)e + sizeof *e);
        const char *ip = getenv("WAA_AP_IP");
        r->ip.dst.s_addr = inet_addr(ip ? ip : "192.168.53.1");
        r->ip.dmsk.s_addr = 0xffffffff;
        r->ip.proto = IPPROTO_TCP;
        strcpy(r->ip.iniface, "wlan0");
        r->target_offset = sizeof *r + MATCH;
        r->next_offset = RULE;
        r->counters.pcnt = access(fixture_file("syn", ""), F_OK) ? 0 : 3;
        struct xt_entry_match *m = (void *)r->elems;
        m->u.user.match_size = MATCH;
        strcpy(m->u.user.name, "tcp");
        struct xt_tcp *t = (void *)m->data;
        t->spts[1] = 0xffff;
        t->dpts[0] = t->dpts[1] = 5288;
        struct xt_entry_target *target = (void *)((char *)r + r->target_offset);
        target->u.user.target_size = FIX_ALIGN(sizeof(struct xt_standard_target));
    } else
        return -1;
    return 0;
}

FILE *__wrap_fopen(const char *path, const char *mode)
{
#ifdef TEST_PRELOAD
    note_open(path);
    /* The placement row's /proc reads are authored by the TASKSTATS fixture. */
    if (getenv("WAA_TEST_TASKSTATS")) {
        FILE *authored = ts_fopen(path);
        if (authored)
            return authored;
        if (ts_open_must_fail)
            return NULL;
    }
#endif
    return __real_fopen(!strcmp(path, "/proc/net/udp") ? "udp" : !strcmp(path, "/proc/net/arp") ? fixture_file("arp", "net/") : path, mode);
}
