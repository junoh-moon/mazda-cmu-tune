/* Test only (aacfix gate, receiver gate): makes the ALSA null/file stand-in consume audio in real time (each handle at
 * the rate it was opened with: the rescue player and the own path 48 kHz, the stock AAC player's decoder 44.1 kHz), like a
 * real device, so the decoded stream is not drowned in underrun silence. With WAA_CAPTURE set, every write to the
 * media device (androidautoMainAudio) is also APPENDED to that file: the ALSA file plugin starts its file again at
 * each open of the device, so it keeps only the last player's audio (a pause, a switch). With WAA_ZERO_MEDIA set the
 * media device gets zeros instead of the audio (a route that loses the sound below the adapter's hook: the adapter's
 * snd_pcm_writei sees the zeros). With WAA_APPSRC_LOG set, every gst_app_src_push_buffer (the stock players' and the
 * adapter's own) appends "<parent pipeline> <bytes>" to that file. With WAA_WRITES_LOG set, every write to the media
 * device appends "<CLOCK_MONOTONIC us after it> <frames it accepted> <1 when any of them is non-zero, else 0>" (the
 * device's timeline: the capture holds the samples, this file when they were written). With WAA_NO_CLOCK set, the
 * writes go straight to libasound, past the adapter's snd_pcm_writei hook (a device the adapter cannot see). With
 * WAA_PAUSE_MS=<ms> set (the cushion cases), a write called more than that late is taken as a pause of the whole
 * process (qemu-user stops every thread at times: 50..150 ms measured on the cushion cases, 2026-11-25): the device's
 * clock stops for it instead of catching up, so a pause that a real device would not see (its own buffer plays
 * on) is not turned into 150 ms of audio taken at once; each media pause prints its duration and end time. The
 * media device's stopped time so far is waa_pace_paused_ns(): player.c moves the phone's schedule by the same amount,
 * so both clocks stop together and a writer that was late alone (no whole-process pause) changes no level. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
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
static pthread_mutex_t g_pace_mx = PTHREAD_MUTEX_INITIALIZER;
static struct pace_handle { void *pcm; long long t0, frames, rate; } g_handles[8];

static void pace_reset(void *pcm)
{
    pthread_mutex_lock(&g_pace_mx);
    for (unsigned i = 0; i < sizeof g_handles / sizeof *g_handles; i++)
        if (g_handles[i].pcm == pcm) g_handles[i].pcm = 0;
    pthread_mutex_unlock(&g_pace_mx);
}

int snd_pcm_drop(void *pcm)
{
    int (*drop)(void *) = dlsym(RTLD_NEXT, "snd_pcm_drop");
    int r = drop ? drop(pcm) : -1;
    if (!r) pace_reset(pcm);
    return r;
}

int snd_pcm_close(void *pcm)
{
    int (*close_pcm)(void *) = dlsym(RTLD_NEXT, "snd_pcm_close");
    pace_reset(pcm);
    return close_pcm ? close_pcm(pcm) : -1;
}

static long long g_paused_ns; /* the media device's stopped time (atomic) */
long long waa_pace_paused_ns(void) { return __sync_fetch_and_add(&g_paused_ns, 0); }
long snd_pcm_writei(void *pcm, const void *buf, unsigned long frames)
{
    static wfn next;
    static nfn name;
    static bfn bytes;
    static int fd = -2;
    static int wlog = -2;
    if (!next && getenv("WAA_NO_CLOCK")) { /* libasound's own: the adapter's hook never sees a write */
        void *h = dlopen("libasound.so.2", RTLD_NOW | RTLD_NOLOAD);
        if (h) next = (wfn)dlsym(h, "snd_pcm_writei");
    }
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
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long ns = (long long)now.tv_sec * 1000000000LL + now.tv_nsec;
    long long rate = rate_of(pcm);
    const char *nm = name ? name(pcm) : 0;
    int media = nm && !strcmp(nm, "androidautoMainAudio");
    const char *pz = getenv("WAA_PAUSE_MS");
    long long pause = pz ? atoll(pz) * 1000000LL : 0;
    long long credit = 0;
    pthread_mutex_lock(&g_pace_mx);
    size_t slot = 0, free_slot = 0;
    for (; slot < sizeof g_handles / sizeof *g_handles; slot++) {
        if (g_handles[slot].pcm == pcm) break;
        if (!g_handles[slot].pcm) free_slot = slot;
    }
    struct pace_handle *h = &g_handles[slot < sizeof g_handles / sizeof *g_handles ? slot : free_slot];
    long long late = h->pcm == pcm ? ns - (h->t0 + h->frames * 1000000000LL / h->rate) : 0;
    if (h->pcm != pcm || rate != h->rate || ((!media || pause <= 0) && late > 200000000LL)) {
        *h = (struct pace_handle){pcm, ns, 0, rate};
    } else if (pause > 0 && late > pause) {
        h->t0 += late;
        if (media) credit = late;
    }
    h->frames += (long long)frames;
    long long due = h->t0 + h->frames * 1000000000LL / h->rate;
    pthread_mutex_unlock(&g_pace_mx);
    if (credit) {
        __sync_fetch_and_add(&g_paused_ns, credit);
        char line[96];
        int n = snprintf(line, sizeof line, "TEST device pause us=%lld end_us=%lld\n", credit / 1000, ns / 1000);
        if (write(1, line, (size_t)n) < 0) { /* best effort */ }
    }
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
    if (zero && buf && media && bytes) {
        long b = bytes(pcm, (long)frames);
        if (b > 0 && (size_t)b <= sizeof z) buf = z;
    }
    long r = next(pcm, buf, frames);
    if (fd >= 0 && r > 0 && media && bytes && buf) {
        long b = bytes(pcm, r);
        if (b > 0 && write(fd, buf, (size_t)b) < 0) { /* best effort */ }
    }
    if (wlog == -2) {
        const char *c = getenv("WAA_WRITES_LOG");
        wlog = c && *c ? open(c, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;
    }
    if (wlog >= 0 && r > 0 && media && bytes && buf) {
        long b = bytes(pcm, r), i = 0;
        const char *d = buf;
        while (i < b && !d[i]) i++;
        clock_gettime(CLOCK_MONOTONIC, &now);
        char line[64];
        int n = snprintf(line, sizeof line, "%lld %ld %d\n",
                         (long long)now.tv_sec * 1000000LL + now.tv_nsec / 1000, r, i < b);
        if (write(wlog, line, (size_t)n) < 0) { /* best effort */ }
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
