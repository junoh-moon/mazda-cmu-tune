/* Host-test daemon. Each poll reports the requested wait and blocks on stdin.
 * -1 releases real socket I/O. A nonnegative command advances monotonic ms. */
#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static long elapsed_ms = 1000;

static int driven_clock_gettime(clockid_t id, struct timespec *ts)
{
    if (id != CLOCK_MONOTONIC)
        return clock_gettime(id, ts);
    ts->tv_sec = elapsed_ms / 1000;
    ts->tv_nsec = (elapsed_ms % 1000) * 1000000;
    return 0;
}

static int driven_poll(struct pollfd *fds, nfds_t n, int timeout)
{
    int advance;
    printf("%d\n", timeout);
    fflush(stdout);
    if (scanf("%d", &advance) != 1)
        _exit(0);
    if (advance == -1)
        return poll(fds, n, -1);
    elapsed_ms += advance;
    return poll(fds, n, 0);
}

#define clock_gettime driven_clock_gettime
#define poll driven_poll
#include "../meters/daemon/cmumetersd.c"
