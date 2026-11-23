/* Test only (aacfix gate, receiver gate): makes the ALSA null/file stand-in consume audio in real time (48 kHz), like a
 * real device, so the decoded stream is not drowned in underrun silence. With WAA_CAPTURE set, every write to the
 * media device (androidautoMainAudio) is also APPENDED to that file: the ALSA file plugin starts its file again at
 * each open of the device, so it keeps only the last player's audio (a pause, a switch). With WAA_ZERO_MEDIA set the
 * media device gets zeros instead of the audio (a route that loses the sound below the adapter's hook: the adapter's
 * snd_pcm_writei sees the zeros). With WAA_APPSRC_LOG set, every gst_app_src_push_buffer (the stock players' and the
 * adapter's own) appends "<parent pipeline> <bytes>" to that file. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
typedef long (*wfn)(void *, const void *, unsigned long);
typedef const char *(*nfn)(void *);
typedef long (*bfn)(void *, long);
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
    struct timespec t = {(time_t)(frames / 48000), (long)(frames % 48000) * 20833L};
    nanosleep(&t, 0);
    static int zero = -1;
    static char *z;
    static size_t zn;
    if (zero < 0) zero = getenv("WAA_ZERO_MEDIA") != 0;
    if (zero && buf && name && bytes) {
        const char *nm = name(pcm);
        long b = bytes(pcm, (long)frames);
        if (nm && !strcmp(nm, "androidautoMainAudio") && b > 0) {
            if ((size_t)b > zn) { free(z); z = calloc(1, (size_t)b); zn = z ? (size_t)b : 0; }
            if (z) buf = z;
        }
    }
    long r = next(pcm, buf, frames);
    if (fd >= 0 && r > 0 && name && bytes && buf) {
        const char *nm = name(pcm);
        long b = bytes(pcm, r);
        if (nm && !strcmp(nm, "androidautoMainAudio") && b > 0 && write(fd, buf, (size_t)b) < 0) { /* best effort */ }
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
