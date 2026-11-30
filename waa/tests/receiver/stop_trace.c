/* Put this fixture before the adapter, so it times the phone's Stop call,
 * including the adapter and both stock players. Charge completed requested
 * waits on that thread. A delay in a separate thread contributes process CPU
 * but cannot be charged as another serial wait on the critical path. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include "../physical_clock.h"

static __thread int in_stop;
static __thread long long waits_us;
static int handover_trace;

__attribute__((constructor)) static void publish_pid(void)
{
    handover_trace = open("/tmp/media-handover-windows", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (handover_trace < 0) abort();
    FILE *f = fopen("/tmp/media-pid", "w");
    if (!f || fprintf(f, "%ld\n", (long)getpid()) < 0 || fclose(f)) abort();
}

/* This comes before the adapter for the same reason as the Stop trace. */
int gst_media_audio_player_push_buffer(void *player, int hi, const uint8_t *data, size_t size, uint32_t ts_lo,
                                       uint32_t ts_hi)
{
    static int (*next)(void *, int, const uint8_t *, size_t, uint32_t, uint32_t);
    if (!next) next = dlsym(RTLD_NEXT, "gst_media_audio_player_push_buffer");
    if (!next) abort();
    long long start = physical_clock_us(CLOCK_MONOTONIC);
    int rc = next(player, hi, data, size, ts_lo, ts_hi);
    int saved_errno = errno;
    int64_t row[] = {start, physical_clock_us(CLOCK_MONOTONIC)};
    if (write(handover_trace, row, sizeof row) != sizeof row) abort();
    errno = saved_errno;
    return rc;
}

int gst_media_audio_player_stop(void *player, int hi)
{
    static int (*next)(void *, int);
    if (!next) next = dlsym(RTLD_NEXT, "gst_media_audio_player_stop");
    if (!next) abort();
    long long start = physical_clock_us(CLOCK_MONOTONIC);
    long long cpu = physical_cpu_us();
    waits_us = 0;
    in_stop = 1;
    int rc = next(player, hi);
    int saved_errno = errno;
    in_stop = 0;
    long long end = physical_clock_us(CLOCK_MONOTONIC);
    cpu = physical_cpu_us() - cpu;
    FILE *f = fopen("/tmp/media-stop-windows", "a");
    if (!f || fprintf(f, "%lld %lld %lld %lld\n", start, end, waits_us, cpu) < 0 || fclose(f)) abort();
    errno = saved_errno;
    return rc;
}

static long long micros(const struct timespec *at)
{
    return (long long)at->tv_sec * 1000000 + at->tv_nsec / 1000;
}

int usleep(useconds_t us)
{
    static int (*next)(useconds_t);
    if (!next) next = dlsym(RTLD_NEXT, "usleep");
    long long before = waits_us;
    int rc = next(us);
    if (in_stop && rc == 0) waits_us = before + us;
    return rc;
}

int nanosleep(const struct timespec *time, struct timespec *left)
{
    static int (*next)(const struct timespec *, struct timespec *);
    if (!next) next = dlsym(RTLD_NEXT, "nanosleep");
    long long before = waits_us;
    int rc = next(time, left);
    if (in_stop && rc == 0) waits_us = before + micros(time);
    return rc;
}

int poll(struct pollfd *fds, nfds_t n, int timeout)
{
    static int (*next)(struct pollfd *, nfds_t, int);
    if (!next) next = dlsym(RTLD_NEXT, "poll");
    int rc = next(fds, n, timeout);
    if (in_stop && rc == 0 && timeout > 0) waits_us += timeout * 1000LL;
    return rc;
}

int pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *lock, const struct timespec *until)
{
    static int (*next)(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
    if (!next) next = dlsym(RTLD_NEXT, "pthread_cond_timedwait");
    long long requested = in_stop ? micros(until) - physical_clock_us(CLOCK_REALTIME) : 0;
    int rc = next(cond, lock, until);
    if (in_stop && rc == ETIMEDOUT && requested > 0)
        waits_us += requested;
    return rc;
}


int sem_timedwait(sem_t *sem, const struct timespec *until)
{
    static int (*next)(sem_t *, const struct timespec *);
    if (!next) next = dlsym(RTLD_NEXT, "sem_timedwait");
    long long start = in_stop ? physical_clock_us(CLOCK_REALTIME) : 0;
    int rc = next(sem, until);
    int saved_errno = errno;
    if (in_stop && (rc == 0 || saved_errno == ETIMEDOUT)) {
        /* The stock player can post completion before its deadline.
         * Count the signalled wait, capped at its requested timeout. */
        long long end = physical_clock_us(CLOCK_REALTIME);
        if (end > micros(until)) end = micros(until);
        if (end > start) waits_us += end - start;
    }
    errno = saved_errno;
    return rc;
}
