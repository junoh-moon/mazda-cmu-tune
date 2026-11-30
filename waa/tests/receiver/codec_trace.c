/* Timed receiver drives only. Count real accepted AAC units and decoded
 * 48 kHz stereo S16 frames on the named adapter pipeline. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern char *gst_object_get_name(void *);
extern void g_free(void *);
static int log_fd, tails;
static unsigned tag, released;
static uint64_t stamp(void);

__attribute__((constructor)) static void open_trace(void)
{
    tails = getenv("WAA_TEST_TAIL") != NULL;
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
        if (tails) {
            void *(*writable)(void *) = dlsym(RTLD_DEFAULT, "gst_mini_object_make_writable");
            buf = writable(buf);
            int16_t *samples = *(int16_t **)((char *)buf + 0x10);
            unsigned size = *(unsigned *)((char *)buf + 0x14);
            unsigned id = __atomic_add_fetch(&tag, 1, __ATOMIC_RELAXED);
            for (unsigned i = 1; i < size / 2; i += 2) samples[i] = id;
        }
        unsigned bytes = *(unsigned *)((char *)buf + 0x14); /* stock ARM GstBuffer 0.10 */
        if (bytes % 4) abort();
        record(stamp(), -(int32_t)(bytes / 4));
    }
    return buf;
}

/* After the adapter in the preload list, these are the rescue player's
 * actual Stop and the corresponding write into the paced media device. */
int gst_media_audio_player_stop(void *p, int hi)
{
    static int (*stop)(void *, int);
    if (!stop) stop = dlsym(RTLD_NEXT, "gst_media_audio_player_stop");
    if (tails && p) {
        /* libaap_adplayer.so player config, pinned in aacfix.c player_cfg. */
        const unsigned *cfg = *(const unsigned **)((char *)p + 0x6c);
        if (cfg && cfg[3] == 3 && cfg[4] == 0xa03) {
            FILE *f = fopen("/tmp/rescue-stops", "a");
            if (!f) abort();
            fprintf(f, "%llu %u\n", (unsigned long long)stamp(), __atomic_load_n(&tag, __ATOMIC_RELAXED));
            fclose(f);
            __atomic_add_fetch(&released, 1, __ATOMIC_RELEASE);
        }
    }
    return stop(p, hi);
}

long snd_pcm_writei(void *pcm, const void *buf, unsigned long frames)
{
    static long (*next)(void *, const void *, unsigned long);
    if (!next) next = dlsym(RTLD_NEXT, "snd_pcm_writei");
    if (tails && buf && frames && ((const int16_t *)buf)[1] && !unlink("/tmp/hold-tail")) {
        unsigned before = __atomic_load_n(&released, __ATOMIC_ACQUIRE);
        FILE *f = fopen("/tmp/held.part", "wb");
        if (!f || fwrite(buf, 4, frames, f) != frames || fclose(f) ||
            rename("/tmp/held.part", "/tmp/held-tail")) abort();
        uint64_t until = stamp() + 10000000;
        while (__atomic_load_n(&released, __ATOMIC_ACQUIRE) == before) {
            if (stamp() >= until) abort();
            usleep(10000);
        }
    }
    return next(pcm, buf, frames);
}
