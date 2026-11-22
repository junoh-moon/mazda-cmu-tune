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
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

/* Aligned 32-bit words also work on the ARMv7 guest. Apply requests only
   on return from the coordinator's five-descriptor poll. Acknowledge on its
   next poll, after that pass has processed timers, I/O and helper results. */
static volatile unsigned *clock_words;
static unsigned offset_ms;
static pid_t coordinator;
/* In stepped mode I/O consumes no logical time. Once the test releases
   timeouts, an actual poll expiration advances by exactly its requested wait. */
enum { WALL_CLOCK, STEPPED, RUN_TIMEOUTS };
static struct timespec clock_origin;
static unsigned expired_ms;

int poll(struct pollfd *fds, nfds_t count, int timeout)
{
    static int (*real_poll)(struct pollfd *, nfds_t, int);
    if (!real_poll)
        real_poll = dlsym(RTLD_NEXT, "poll");
    int main_loop = clock_words && count == 5 && getpid() == coordinator;
    if (main_loop)
        clock_words[1] = offset_ms;
    int rc = real_poll(fds, count, timeout);
    if (main_loop) {
        offset_ms = clock_words[0];
        if (!rc && timeout > 0 && clock_words[2] == RUN_TIMEOUTS)
            expired_ms += timeout;
    }
    return rc;
}

int clock_gettime(clockid_t id, struct timespec *ts)
{
    static int (*real_clock)(clockid_t, struct timespec *);
    if (!real_clock)
        real_clock = dlsym(RTLD_NEXT, "clock_gettime");
    int rc = real_clock(id, ts);
    if (!rc && clock_words && id == CLOCK_MONOTONIC) {
        if (clock_words[2] != WALL_CLOCK && getpid() == coordinator)
            *ts = clock_origin;
        unsigned ms = offset_ms + expired_ms;
        long ns = ts->tv_nsec + (long)(ms % 1000) * 1000000;
        ts->tv_sec += ms / 1000 + ns / 1000000000;
        ts->tv_nsec = ns % 1000000000;
    }
    return rc;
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
    return real_wait(pid, status, options);
}

int fsync(int fd)
{
    static int (*real_sync)(int);
    if (!real_sync)
        real_sync = dlsym(RTLD_NEXT, "fsync");
    int rc = real_sync(fd);
    const char *path = getenv("WAA_TEST_LOG_SYNC");
    struct stat file, log;
    if (!rc && path && !fstat(fd, &file) && !stat("daemon.log", &log) &&
        file.st_dev == log.st_dev && file.st_ino == log.st_ino) {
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
    return real_write(fd, buf, n);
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
    const char *clock = getenv("WAA_TEST_CLOCK");
    if (clock) {
        int fd = open(clock, O_RDWR);
        if (fd < 0)
            abort();
        clock_gettime(CLOCK_MONOTONIC, &clock_origin);
        clock_words = mmap(NULL, 3 * sizeof(unsigned), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (clock_words == MAP_FAILED)
            abort();
        close(fd);
        coordinator = getpid();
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

int __wrap_socket(int family, int type, int protocol)
{
    if (family == AF_INET && protocol == IPPROTO_RAW)
        return __real_socket(family, SOCK_DGRAM, 0);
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
    const char *assigned = getenv("WAA_FIXTURE_ADDR");
    if (assigned && access(assigned, F_OK))
        return -1;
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
    return __real_fopen(!strcmp(path, "/proc/net/udp") ? "udp" : !strcmp(path, "/proc/net/arp") ? fixture_file("arp", "net/") : path, mode);
}
