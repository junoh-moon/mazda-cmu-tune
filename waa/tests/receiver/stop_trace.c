/* Measure the actual Stop call, including the adapter and both stock players. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include "../physical_clock.h"

int gst_media_audio_player_stop(void *player, int hi)
{
    static int (*next)(void *, int);
    if (!next) next = dlsym(RTLD_NEXT, "gst_media_audio_player_stop");
    if (!next) abort();
    long long start = physical_clock_us(CLOCK_MONOTONIC);
    int rc = next(player, hi);
    int saved_errno = errno;
    long long end = physical_clock_us(CLOCK_MONOTONIC);
    FILE *f = fopen("/tmp/media-stop-windows", "a");
    if (!f || fprintf(f, "%lld %lld\n", start, end) < 0 || fclose(f)) abort();
    errno = saved_errno;
    return rc;
}
