/* Test only (aacfix gate, receiver gate): makes the ALSA null/file stand-in consume audio in real time (each handle at
 * the rate it was opened with: the rescue player and the own path 48 kHz, the stock AAC player's decoder 44.1 kHz), like a
 * real device, so the decoded stream is not drowned in underrun silence. With WAA_CAPTURE set, every write to the
 * media device (androidautoMainAudio) is also APPENDED to that file: the ALSA file plugin starts its file again at
 * each open of the device, so it keeps only the last player's audio (a pause, a switch). With WAA_ZERO_MEDIA set the
 * media device gets zeros instead of the audio (a route that loses the sound below the adapter's hook: the adapter's
 * snd_pcm_writei sees the zeros). With WAA_APPSRC_LOG set, every gst_app_src_push_buffer (the stock players' and the
 * adapter's own) appends "<parent pipeline> <bytes>" to that file. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../physical_clock.h"
typedef long (*wfn)(void *, const void *, unsigned long);
typedef const char *(*nfn)(void *);
typedef long (*bfn)(void *, long);
typedef int (*hcfn)(void *, void *);
typedef int (*hrfn)(const void *, unsigned *, int *);
typedef unsigned long (*hsfn)(void);
/* the rate the handle was set up with (snd_pcm_hw_params_current, then _get_rate), 48000 when it cannot be read */
static long long rate_of(void *pcm)
{
    static hcfn cur;
    static hrfn get;
    static hsfn size;
    if (!cur) {
        cur = (hcfn)dlsym(RTLD_DEFAULT, "snd_pcm_hw_params_current");
        get = (hrfn)dlsym(RTLD_DEFAULT, "snd_pcm_hw_params_get_rate");
        size = (hsfn)dlsym(RTLD_DEFAULT, "snd_pcm_hw_params_sizeof");
    }
    unsigned rate = 0;
    int dir = 0;
    void *p = cur && get && size ? calloc(1, size()) : 0;
    if (p && (cur(pcm, p) || get(p, &rate, &dir))) rate = 0;
    free(p);
    return rate >= 8000 && rate <= 192000 ? rate : 48000;
}
long snd_pcm_writei(void *pcm, const void *buf, unsigned long frames)
{
    static wfn next;
    static nfn name;
    static bfn bytes;
    static int fd = -2;
    if (!next) next = (wfn)dlsym(RTLD_NEXT, "snd_pcm_writei");
    if (!next) { void *h = dlopen("libasound.so.2", RTLD_NOW | RTLD_NOLOAD); if (h) next = (wfn)dlsym(h, "snd_pcm_writei"); }
    if (!next) return -1;
    if (fd == -2) {
        const char *c = getenv("WAA_CAPTURE");
        fd = c && *c ? open(c, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;
        name = (nfn)dlsym(RTLD_DEFAULT, "snd_pcm_name");
        bytes = (bfn)dlsym(RTLD_DEFAULT, "snd_pcm_frames_to_bytes");
    }
    /* paced by the clock, per handle: the write of frame f is due at the handle's first write + f / rate s (a sleep
     * per write would drift: under qemu the write itself takes time, the device would run slow and a player's queue
     * would grow without end); rate: the handle's own (a 44.1 kHz handle paced at 48 kHz runs 8.8 % fast) */
    static struct { void *pcm; long long t0, frames, rate; } h[8];
    int k = 0;
    while (k < 8 && h[k].pcm && h[k].pcm != pcm) k++;
    if (k == 8) k = 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long ns = (long long)now.tv_sec * 1000000000LL + now.tv_nsec;
    /* the rate is read at every write: an address can be reused by a new handle with another rate (adv17b P2) */
    long long rate = rate_of(pcm);
    if (h[k].pcm != pcm || rate != h[k].rate || ns - (h[k].t0 + h[k].frames * 1000000000LL / h[k].rate) > 200000000LL)
        h[k].pcm = pcm, h[k].t0 = ns, h[k].frames = 0, h[k].rate = rate; /* a new handle or rate, or idle: the clock again */
    h[k].frames += (long long)frames;
    long long due = h[k].t0 + h[k].frames * 1000000000LL / h[k].rate;
    if (due > ns) {
        struct timespec t = {(time_t)((due - ns) / 1000000000LL), (long)((due - ns) % 1000000000LL)};
        nanosleep(&t, 0);
    }
    /* one zeroed buffer, never written and never freed. One sink thread writes the media device at a time (the rescue
     * player's, a new one after each Stop/Start; the AAC player's sink is never fed), so the reallocating buffer
     * before this one did not race either (hang26 measured W15/W26: one writer, 1920-byte writes) */
    static const char z[1 << 18];
    static int zero = -1;
    if (zero < 0) zero = getenv("WAA_ZERO_MEDIA") != 0;
    if (zero && buf && name && bytes) {
        const char *nm = name(pcm);
        long b = bytes(pcm, (long)frames);
        if (nm && !strcmp(nm, "androidautoMainAudio") && b > 0 && (size_t)b <= sizeof z) buf = z;
    }
    long r = next(pcm, buf, frames);
    struct timespec accepted;
    static int trace = -1;
    if (trace < 0) trace = getenv("WAA_CAPTURE_STOP") != NULL;
    static int device_trace = -2;
    if (device_trace == -2) {
        const char *path = getenv("WAA_DEVICE_TRACE");
        device_trace = path ? open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;
        if (path && device_trace < 0) abort();
    }
    if (trace || device_trace >= 0) clock_gettime(CLOCK_MONOTONIC, &accepted);
    if (fd >= 0 && r > 0 && name && bytes && buf) {
        const char *nm = name(pcm);
        long b = bytes(pcm, r);
        if (nm && !strcmp(nm, "androidautoMainAudio") && b > 0) {
            if (device_trace >= 0 || trace) {
                const unsigned char *p = buf;
                long i = 0;
                while (i < b && !p[i]) i++;
                if (trace && i < b) fprintf(stderr, "TEST sound write %lld us %ld frames cpu_us=%lld paced_until_us=%lld\n",
                        (long long)accepted.tv_sec * 1000000 + accepted.tv_nsec / 1000, r,
                        physical_cpu_us(), due / 1000);
                if (device_trace >= 0) {
                    struct { uint64_t us, cpu_us, due_us; uint32_t frames, sound; } event = {
                        (uint64_t)accepted.tv_sec * 1000000 + accepted.tv_nsec / 1000,
                        (uint64_t)physical_cpu_us(), due / 1000, (uint32_t)r, i != b};
                    if (write(device_trace, &event, sizeof event) != sizeof event) abort();
                }
            }
            if (write(fd, buf, (size_t)b) < 0) { /* best effort */ }
        }
    }
    return r;
}

typedef int (*pfn)(void *, void *);
typedef void *(*parfn)(void *);
typedef void (*unreffn)(void *);
int gst_app_src_push_buffer(void *src, void *buffer)
{
    static pfn next;
    static parfn parent;
    static unreffn unref;
    static FILE *log;
    static int tried;
    if (!next) next = (pfn)dlsym(RTLD_NEXT, "gst_app_src_push_buffer");
    if (!next) return -5; /* GST_FLOW_ERROR */
    if (!tried) {
        tried = 1;
        const char *p = getenv("WAA_APPSRC_LOG");
        log = p && *p ? fopen(p, "a") : 0;
        if (log) setvbuf(log, 0, _IOLBF, 0);
        parent = (parfn)dlsym(RTLD_DEFAULT, "gst_object_get_parent");
        unref = (unreffn)dlsym(RTLD_DEFAULT, "gst_object_unref");
    }
    if (log && parent && unref && buffer) {
        void *pa = parent(src);
        fprintf(log, "%p %u\n", pa, *(unsigned *)((char *)buffer + 0x14)); /* GstBuffer size (0.10) */
        if (pa) unref(pa);
    }
    return next(src, buffer);
}
