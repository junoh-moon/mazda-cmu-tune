/* aacfix: LD_PRELOAD for the stock aap_service (NA 74.00.324A only), preloaded only by the wireless
 * candidate configuration (aa-dr/packaging/common.sh stage_waa_candidate), in front of oem-aa-mod's
 * libpatch-aap_service.so when the car has it. Contract: waa/aacfix/README.md.
 *
 * Android Auto's AAC-LC media stream carries the AudioSpecificConfig (codec configuration) and then
 * one raw AAC access unit per message. The stock media player (libaap_adplayer.so: appsrc without
 * caps -> aacparse -> beepdec -> alsasink) pushes them unchanged, and aacparse finds no frame: no
 * sound (waa/tests/aacfix case A). This adapter gives each access unit a 7-byte ADTS header (case B).
 *
 * Where the configuration arrives, from the stock aap_service: AudioSinkCallbacks::
 * codecConfigCallback (0x49270) keeps it as a work item that AudioDataWorkItem::run (0x48b04) puts at
 * the FRONT of the queue when playback starts (bufferWorkItemAtFront), and both it and the data go
 * through the same AAPAudioPlayer push. So, per AAC player: the first buffer pushed after
 * gst_media_audio_player_play is the configuration (taken only if it parses as an AAC-LC
 * AudioSpecificConfig); every later buffer is an access unit, whatever its size or first bits.
 * On the car (Galaxy S25, aa-dr/private-data/vehicle-logs/cmu-20261123-f7c4) no Start's first buffer
 * was such a configuration (aap_service logged audio frames arriving before the player was ready), and
 * the raw units played nothing. The receiver advertises exactly one AAC type, AAC_LC_48KHZ_2, so a
 * player without a configuration frames its units as AAC-LC, 48 kHz, 2 channels (defaulted).
 *
 * Hooks (called through libaap_adplayer.so's PLT; the next definitions are resolved in the constructor:
 * RTLD_NEXT, which is oem-aa-mod's own push hook on the car, else the defining library):
 *   gst_media_audio_player_play         AAC player: its next buffer may be a (new) configuration; the
 *                                       last valid one is kept, because the stock receiver hands the
 *                                       phone's configuration on once, not at every Start (a pause
 *                                       and resume may come without it)
 *   gst_media_audio_player_push_buffer  AAC player: config taken (not pushed); access units wrapped
 *                                       (with the advertised format before a config); an ADTS frame
 *                                       passes; a unit too large for ADTS passes unchanged, counted
 *                                       (oversize). Any other player: untouched, same arguments.
 *   gst_bus_add_watch                   only for libaap_adplayer.so's own call for an AAC player: its
 *                                       bus callback is chained behind a counter of its pipeline's
 *                                       ERROR messages and PLAYING transitions.
 * Arrival evidence, AAC players and the PCM media player (stream 0xa03) alike, read-only: the payload
 * bytes, and per player the CLOCK_MONOTONIC time between consecutive media pushes (the configuration is
 * not one), summed (audio_ms) and counted over 200 ms and over 1 s, with the longest and the stamp of the
 * push that ended it. A Start (gst_media_audio_player_play) begins the measurement again, so a pause
 * (Stop ... Start: aap_service's media Stop never pushes) is no gap. The longest gap restarts with each
 * new media player (the stock aap_service creates its players per session, cc_audiosink_init). The
 * timestamp aap_service passes with each push is not the phone's: AudioDataWorkItem::run overwrites it
 * with its own gettimeofday just before the push (ales_osal_get_current_time_us), so it is not used.
 * The stock push copies the bytes into a new GstBuffer (gst_buffer_new_and_alloc + memcpy, also in
 * its bufferingGstBuf retry path) before it returns, so the wrapped copy may live on our stack.
 * Counts go to /tmp/waa-aac/state (one line, replaced by rename) on each first event, at each start,
 * at most once a second while they change, and on any bus message of an AAC player (its stop); the daemon reads it per session (waa/daemon/stream.c).
 * The player layout (config pointer at +0x6c: codec word 3, stream word 4) and the GstMessage fields
 * (type +0x18, source +0x28) are the stock libaap_adplayer.so's own reads (its push and bus callback)
 * of GStreamer 0.10; the gate runs them against the stock libraries. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
#define PLAYER_CFG 0x6c
#define MSG_TYPE 0x18
#define MSG_SRC 0x28
#define GST_MESSAGE_ERROR 2
#define GST_MESSAGE_STATE_CHANGED 0x40
#define GST_STATE_PLAYING 4
#define ADTS_MAX 8191 /* the 13-bit frame length */
#define ASC_MAX 16    /* an AudioSpecificConfig: 2 bytes for AAC-LC, 5 or 7 with SBR/PS extension signalling */
/* the receiver advertises one AAC media type, AAC_LC_48KHZ_2 (the derived XML's stream_media): without a
 * configuration from the phone, units are framed as that (profile LC = 1, sampling index 3, 2 channels) */
#define DEF_PROF 1
#define DEF_SFI 3
#define DEF_CH 2
#ifndef WAA_AAC_DIR /* only the host test (waa/tests/aacfix/host_slots.c) moves it */
#define WAA_AAC_DIR "/tmp/waa-aac"
#endif
#define DIR WAA_AAC_DIR
#define GST_LIB "libgstreamer-0.10.so.0"
#define PLAYER_LIB "libaap_adplayer.so"
#define SLOTS 8
#define GAP_SHORT 200 /* ms: over the stock sink's own ring (alsasink's default 200 ms; the player sets none) */
#define GAP_LONG 1000 /* ms: a cut unless the phone had sent more than a second ahead (README) */

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    unsigned aac_players, pcm_media_players, pcm_media_pushes, starts, configs, bad_config, no_config, wrapped, adts,
        oversize, push_fail, errors, playing, gap_short, gap_long,
        push_wait, wait_run, /* the stock push's -2 on AAC players; those since its last accepted push */
        defaulted, config_len, first_len, first_bytes; /* units framed with the advertised format; the last
                                * configuration's size; the latest Start's first buffer: length, first two bytes */
    long long start_ms, playing_ms; /* the latest AAC start and the first PLAYING after it */
    long long unit_ms; /* the first audio buffer (not the configuration) after the latest AAC start, 0 none */
    unsigned long long aac_bytes, pcm_bytes, audio_ms; /* wrapped AAC units / PCM media payload; time between pushes */
    long long gap_max, gap_at; /* the longest gap of the newest media players and when it ended */
} C;
/* per AAC player (g_mx): state 0 = the next buffer is the first after a Start (it may be a
 * configuration), 1 = later; cfg = prof/sfi/ch hold a valid configuration (kept over Stop/Start, gone
 * with the slot: a new player never inherits it, also one at a freed player's address: the slot is
 * cleared when the stock player registers a new AAC player's bus watch) */
static struct { const void *player; int state, cfg; unsigned prof, sfi, ch; unsigned long age; long long last; } g_p[SLOTS];
/* last: the player's previous media push since its Start (CLOCK_MONOTONIC ms; 0 none) */
static unsigned long g_age;
static int g_dirty;           /* counts changed since the last publication (g_mx) */
static long long g_published; /* the last publication attempt (g_mx) */

typedef int (*push_fn)(void *, int, const uint8_t *, size_t, uint32_t, uint32_t);
typedef int (*play_fn)(void *, int, int, int);
typedef int (*bus_fn)(void *bus, void *msg, void *user);
typedef unsigned (*add_watch_fn)(void *bus, bus_fn func, void *user);
typedef void (*parse_state_fn)(void *msg, int *old, int *now, int *pending);
static push_fn n_push;
static play_fn n_play;
static add_watch_fn n_watch;
static parse_state_fn n_parse;

static long long mono_ms(void)
{
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static const uint32_t *player_cfg(const void *p)
{
    return p ? *(const uint32_t *const *)((const uint8_t *)p + PLAYER_CFG) : 0;
}
static int is_aac(const void *p)
{
    const uint32_t *c = player_cfg(p);
    return c && (c[3] == 1 || c[3] == 2);
}
/* The next definition: RTLD_NEXT (aap_service links both libraries, so they are in the global
 * scope), else the defining library's own handle. */
static void *next_sym(const char *lib, const char *name)
{
    void *p = dlsym(RTLD_NEXT, name);
    if (!p) {
        void *h = dlopen(lib, RTLD_NOW | RTLD_NOLOAD);
        p = h ? dlsym(h, name) : 0;
        if (h) dlclose(h);
    }
    return p;
}
__attribute__((constructor)) static void resolve(void)
{
    int e = errno;
    n_push = (push_fn)next_sym(PLAYER_LIB, "gst_media_audio_player_push_buffer");
    n_play = (play_fn)next_sym(PLAYER_LIB, "gst_media_audio_player_play");
    n_watch = (add_watch_fn)next_sym(GST_LIB, "gst_bus_add_watch");
    n_parse = (parse_state_fn)next_sym(GST_LIB, "gst_message_parse_state_changed");
    errno = e;
}

/* g_mx held. A private directory of this uid; the file replaced by rename. Errors are ignored: the counts
 * stay dirty, and the once-a-second rule counts from this attempt, so a failing file costs no more tries. */
static void publish_locked(void)
{
    struct stat st;
    g_published = mono_ms();
    if (mkdir(DIR, 0700) && errno != EEXIST) return;
    if (lstat(DIR, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) return;
    char b[640];
    int n = snprintf(b, sizeof b,
        "aacfix=1 pid=%d resolved=%d aac_players=%u pcm_media_players=%u starts=%u configs=%u bad_config=%u "
        "no_config=%u wrapped=%u adts=%u oversize=%u push_fail=%u errors=%u playing=%u start_ms=%lld "
        "playing_ms=%lld pcm_media_pushes=%u aac_bytes=%llu pcm_bytes=%llu audio_ms=%llu gap200=%u gap1000=%u "
        "gap_max=%lld gap_at=%lld unit_ms=%lld push_wait=%u wait_run=%u defaulted=%u config_len=%u first_len=%u "
        "first_bytes=%04x\n",
        (int)getpid(), n_push && n_play && n_watch && n_parse, C.aac_players, C.pcm_media_players, C.starts,
        C.configs, C.bad_config, C.no_config, C.wrapped, C.adts, C.oversize, C.push_fail, C.errors, C.playing,
        C.start_ms, C.playing_ms, C.pcm_media_pushes, C.aac_bytes, C.pcm_bytes, C.audio_ms, C.gap_short, C.gap_long,
        C.gap_max, C.gap_at, C.unit_ms, C.push_wait, C.wait_run, C.defaulted, C.config_len, C.first_len,
        C.first_bytes);
    int fd = open(DIR "/state.tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return;
    int ok = write(fd, b, (size_t)n) == n;
    close(fd);
    if (!ok || rename(DIR "/state.tmp", DIR "/state")) unlink(DIR "/state.tmp");
    else g_dirty = 0;
}
/* g_mx held; now: CLOCK_MONOTONIC ms or 0 (read here) */
static void count_locked(unsigned *what, long long now)
{
    unsigned v = ++*what;
    if (what == &C.playing && C.playing_ms < C.start_ms) C.playing_ms = mono_ms();
    g_dirty = 1;
    if (v == 1 || what == &C.playing || (now ? now : mono_ms()) - g_published >= 1000) publish_locked(); /* at most ~1/s */
}
static void count_at(unsigned *what, long long now)
{
    int e = errno;
    pthread_mutex_lock(&g_mx);
    count_locked(what, now);
    pthread_mutex_unlock(&g_mx);
    errno = e;
}
static void count(unsigned *what) { count_at(what, 0); }
/* g_mx held: the player's slot (created when absent; the least recently used one is reused) */
static int slot_locked(const void *p)
{
    int k = 0;
    for (int i = 0; i < SLOTS; i++) {
        if (g_p[i].player == p) { g_p[i].age = ++g_age; return i; }
        if (g_p[i].age < g_p[k].age) k = i;
    }
    memset(&g_p[k], 0, sizeof g_p[k]);
    g_p[k].player = p;
    g_p[k].age = ++g_age;
    return k;
}
/* g_mx held: a media push of slot k at now */
static void arrival_locked(int k, long long now)
{
    long long gap = g_p[k].last ? now - g_p[k].last : -1;
    g_p[k].last = now;
    if (gap < 0) return;
    C.audio_ms += (unsigned long long)gap;
    C.gap_short += gap >= GAP_SHORT;
    C.gap_long += gap >= GAP_LONG;
    if (gap > C.gap_max) { C.gap_max = gap; C.gap_at = now; }
}
/* the stock push's answer for an AAC player: -2 keeps the buffer for later (its bufferingGstBuf list, as
 * between a Start and the audio manager's activation) or had no GstBuffer; counted apart, never a failure */
static void answer(int r, long long now)
{
    if (r == -2) {
        int e = errno;
        pthread_mutex_lock(&g_mx);
        C.wait_run++;
        count_locked(&C.push_wait, now);
        pthread_mutex_unlock(&g_mx);
        errno = e;
    } else if (!r && C.wait_run) { /* read without the lock: only a hint; the reset itself is locked */
        pthread_mutex_lock(&g_mx);
        C.wait_run = 0;
        g_dirty = 1;
        pthread_mutex_unlock(&g_mx);
    }
}
static int is_pcm_media(const void *p)
{
    const uint32_t *c = player_cfg(p);
    return c && c[3] == 3 && c[4] == 0xa03;
}

EXPORT int gst_media_audio_player_play(void *p, int hi, int a, int b)
{
    if (!n_play) return -2;
    if (is_aac(p)) { /* the phone started an AAC stream: its first buffer may be a configuration */
        int e = errno;
        pthread_mutex_lock(&g_mx);
        int k = slot_locked(p);
        g_p[k].state = 0;
        g_p[k].last = 0;
        C.starts++;
        C.start_ms = mono_ms();
        C.unit_ms = 0;
        C.first_len = C.first_bytes = 0;
        publish_locked();
        pthread_mutex_unlock(&g_mx);
        errno = e;
    } else if (is_pcm_media(p)) { /* arrivals are measured from its next push */
        pthread_mutex_lock(&g_mx);
        g_p[slot_locked(p)].last = 0;
        pthread_mutex_unlock(&g_mx);
    }
    return n_play(p, hi, a, b);
}

EXPORT int gst_media_audio_player_push_buffer(void *p, int hi, const uint8_t *data, size_t size, uint32_t ts_lo,
                                              uint32_t ts_hi)
{
    if (!n_push) return -2;
    int e = errno;
    if (!is_aac(p) || !data || !size) {
        if (is_pcm_media(p) && data && size) { /* media sent as PCM: the daemon judges it in an aac start */
            long long now = mono_ms();
            pthread_mutex_lock(&g_mx);
            arrival_locked(slot_locked(p), now);
            C.pcm_bytes += size;
            count_locked(&C.pcm_media_pushes, now);
            pthread_mutex_unlock(&g_mx);
            errno = e;
        }
        return n_push(p, hi, data, size, ts_lo, ts_hi);
    }
    long long now = mono_ms();
    errno = e;
    pthread_mutex_lock(&g_mx);
    int k = slot_locked(p), first = g_p[k].state == 0;
    if (first) g_p[k].state = 1; /* only the first buffer after the start can be the configuration */
    unsigned ot = size >= 2 ? data[0] >> 3 : 0, sfi = size >= 2 ? ((data[0] & 7u) << 1) | (data[1] >> 7) : 0,
             ch = size >= 2 ? (data[1] >> 3) & 15u : 0;
    /* an AudioSpecificConfig by its leading bits: AAC-LC, a tabled sampling rate, 1..7 channels; anything else
     * (also a 2-byte unit that does not parse so) is audio */
    int config = first && size >= 2 && size <= ASC_MAX && ot == 2 && sfi < 13 && ch >= 1 && ch <= 7;
    if (first) { C.first_len = (unsigned)size; C.first_bytes = size >= 2 ? (unsigned)data[0] << 8 | data[1] : 0; }
    if (config) {
        g_p[k].prof = ot - 1; g_p[k].sfi = sfi; g_p[k].ch = ch; g_p[k].cfg = 1;
        C.config_len = (unsigned)size;
    }
    else { /* every access unit is an arrival, wrapped, ADTS or passed raw */
        arrival_locked(k, now);
        if (!C.unit_ms) C.unit_ms = now; /* the daemon owes PLAYING only after audio of this Start */
    }
    int have = g_p[k].cfg;
    unsigned prof = g_p[k].prof;
    sfi = g_p[k].sfi;
    ch = g_p[k].ch;
    pthread_mutex_unlock(&g_mx);
    if (config) { count_at(&C.configs, now); return 0; }
    if (size >= 2 && data[0] == 0xff && (data[1] & 0xf6) == 0xf0) { /* already ADTS */
        count_at(&C.adts, now);
        int r = n_push(p, hi, data, size, ts_lo, ts_hi);
        answer(r, now);
        return r;
    }
    size_t total = size + 7;
    if (total > ADTS_MAX) { /* the stock behaviour, counted */
        count_at(&C.oversize, now);
        return n_push(p, hi, data, size, ts_lo, ts_hi);
    }
    if (!have) { prof = DEF_PROF; sfi = DEF_SFI; ch = DEF_CH; } /* no configuration: the advertised format */
    uint8_t buf[ADTS_MAX];
    buf[0] = 0xff;
    buf[1] = 0xf1; /* MPEG-4, layer 0, no CRC */
    buf[2] = (uint8_t)((prof << 6) | (sfi << 2) | ((ch & 4) >> 2));
    buf[3] = (uint8_t)(((ch & 3) << 6) | (total >> 11));
    buf[4] = (uint8_t)(total >> 3);
    buf[5] = (uint8_t)(((total & 7) << 5) | 0x1f); /* buffer fullness 0x7ff: VBR */
    buf[6] = 0xfc;
    memcpy(buf + 7, data, size);
    int r = n_push(p, hi, buf, total, ts_lo, ts_hi); /* copied by the stock push before it returns */
    e = errno;
    pthread_mutex_lock(&g_mx);
    C.aac_bytes += size;
    if (!have) C.defaulted++;
    count_locked(&C.wrapped, now);
    pthread_mutex_unlock(&g_mx);
    errno = e;
    /* -2 is the stock push keeping the buffer for later (its bufferingGstBuf list): ordinary between a
     * Start and the audio manager's activation, as after every pause */
    if (r && r != -2) count_at(&C.push_fail, now);
    answer(r, now);
    return r;
}

/* ---- the AAC player's bus: errors and PLAYING of its pipeline -------------------------------- */
struct watch { bus_fn orig; void *player; };
static int watch_cb(void *bus, void *msg, void *user)
{
    struct watch *w = user;
    int e = errno;
    pthread_mutex_lock(&g_mx); /* any message of the AAC player (its stop, EOS): the latest counts */
    if (g_dirty) publish_locked();
    pthread_mutex_unlock(&g_mx);
    errno = e;
    if (msg) {
        uint32_t type = *(const uint32_t *)((const uint8_t *)msg + MSG_TYPE);
        void *src = *(void *const *)((const uint8_t *)msg + MSG_SRC);
        if (type == GST_MESSAGE_ERROR) count(&C.errors);
        else if (type == GST_MESSAGE_STATE_CHANGED && src && src == *(void *const *)w->player && n_parse) {
            int old = 0, now = 0, pending = 0;
            n_parse(msg, &old, &now, &pending);
            if (now == GST_STATE_PLAYING) count(&C.playing);
        }
    }
    return w->orig(bus, msg, w->player);
}
EXPORT unsigned gst_bus_add_watch(void *bus, bus_fn func, void *user)
{
    if (!n_watch) return 0;
    Dl_info i;
    const char *b = 0;
    int from_player = dladdr(__builtin_return_address(0), &i) && i.dli_fname && (b = strrchr(i.dli_fname, '/')) &&
                      !strcmp(b + 1, PLAYER_LIB);
    if (!from_player || !func || !user) return n_watch(bus, func, user);
    if (is_pcm_media(user) || is_aac(user)) { /* a new media player (per session): its longest gap starts again */
        int e = errno;
        pthread_mutex_lock(&g_mx);
        C.gap_max = C.gap_at = 0;
        pthread_mutex_unlock(&g_mx);
        errno = e;
    }
    if (is_pcm_media(user)) count(&C.pcm_media_players);
    if (!is_aac(user)) return n_watch(bus, func, user);
    int e = errno;
    pthread_mutex_lock(&g_mx); /* a new player object (the stock player's construction): it may sit at a freed
                                * player's address, and must not inherit that player's configuration */
    for (int i = 0; i < SLOTS; i++)
        if (g_p[i].player == user) memset(&g_p[i], 0, sizeof g_p[i]);
    pthread_mutex_unlock(&g_mx);
    errno = e;
    struct watch *w = malloc(sizeof *w); /* lives as long as the watch; one per player */
    if (!w) return n_watch(bus, func, user);
    w->orig = func;
    w->player = user;
    count(&C.aac_players);
    return n_watch(bus, watch_cb, w);
}
