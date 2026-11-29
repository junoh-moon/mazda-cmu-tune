/* Timed receiver drives only. Count real accepted AAC units and decoded
 * 48 kHz stereo S16 frames on the named adapter pipeline. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern char *gst_object_get_name(void *);
extern void g_free(void *);
static int log_fd;

__attribute__((constructor)) static void open_trace(void)
{
    log_fd = open("/tmp/codec-events", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (log_fd < 0) abort();
}

static int named(void *object, const char *name)
{
    char *value = gst_object_get_name(object);
    int match = value && !strcmp(name, value);
    g_free(value);
    return match;
}

static uint64_t stamp(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static void record(uint64_t us, int32_t frames)
{
    struct { uint64_t us; int32_t frames; uint32_t pad; } row = {us, frames, 0};
    if (write(log_fd, &row, sizeof row) != sizeof row) abort();
}

int gst_app_src_push_buffer(void *src, void *buf)
{
    static int (*push)(void *, void *);
    if (!push) push = dlsym(RTLD_NEXT, "gst_app_src_push_buffer");
    int ours = named(src, "waa_src");
    uint64_t us = ours ? stamp() : 0;
    int rc = push(src, buf);
    if (ours && !rc) record(us, 1024);
    return rc;
}

void *gst_app_sink_pull_buffer(void *sink)
{
    static void *(*pull)(void *);
    if (!pull) pull = dlsym(RTLD_NEXT, "gst_app_sink_pull_buffer");
    void *buf = pull(sink);
    if (buf && named(sink, "waa_sink")) {
        unsigned bytes = *(unsigned *)((char *)buf + 0x14); /* stock ARM GstBuffer 0.10 */
        if (bytes % 4) abort();
        record(stamp(), -(int32_t)(bytes / 4));
    }
    return buf;
}
