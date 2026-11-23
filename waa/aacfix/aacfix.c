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
 * through the same AAPAudioPlayer push. So, per AAC player, the configuration normally is the first buffer
 * pushed after gst_media_audio_player_play; it is taken wherever it comes (Fable F3), because no AAC-LC access
 * unit begins with the five bits of object type 2, 5 or 29 (see the push hook): a 2..5-byte buffer that parses as
 * an AudioSpecificConfig is the configuration, every other buffer an access unit.
 *
 * Hooks (called through libaap_adplayer.so's PLT; the next definitions are resolved in the constructor:
 * RTLD_NEXT, which is oem-aa-mod's own push hook on the car, else the defining library):
 *   gst_media_audio_player_play         AAC player: a new Start (its first audio is stamped); the
 *                                       last valid configuration is kept, because the stock receiver hands the
 *                                       phone's configuration on once, not at every Start (a pause
 *                                       and resume may come without it)
 *   gst_media_audio_player_push_buffer  AAC player: config taken (not pushed); access units wrapped;
 *                                       an ADTS frame passes; without any configuration the units are
 *                                       framed with the advertised AAC-LC 48 kHz stereo (defaulted); after
 *                                       an HE-AAC configuration, or for a unit too large for ADTS, the
 *                                       buffer passes unchanged and is counted (no_config, oversize). Any
 *                                       other player: untouched, same arguments.
 *   gst_bus_add_watch                   only for libaap_adplayer.so's own call for an AAC player: its
 *                                       bus callback is chained behind a counter of its pipeline's
 *                                       ERROR messages and PLAYING transitions.
 * Slot repair (README.md "Slot repair"): the stock library keeps ONE activation slot per stream id
 * (media 0xa03: .bss 0xe774, the player at +8, its mutex at +0x0c, a "valid" byte at +0x24).
 * gst_media_audio_player_start (0x39f4, from init) writes each new player into it, and AudioActive
 * (0x49a8, the audio manager's activation) moves the SLOT's player to PLAYING. In an aac-mode start
 * aap_service builds two media players (PCM, then AAC), so the AAC player owns the slot while the phone's
 * play and data may go to the PCM player: silence (the owner's car, 2026-11-23). At the play of a media
 * player P the hook puts P in the slot, under the slot's own mutex (AudioActive holds it for its whole
 * activation), when the slot is valid and holds the other media player. When that other player had already
 * been activated (its +0x69 byte, set by AudioActive and cleared by stop: the activation came before the
 * play), the hook then calls AudioActive(0xa03, 1) itself after the play, as the audio manager did for the
 * wrong player: with one player the stock library activates even a player not played yet (gate case L).
 * Armed only when the mapped library is the pinned build (resolve: symbol offsets, the four PC-relative
 * references to the slot); unarmed, play passes through untouched.
 * The AAC offer needs the repair (README.md "Offer guard"): aap_service parses the attribute file the shim
 * handed to aap_create_session once, at create session, opening it with fopen (ales_osal_fopen, also for its
 * size). The hook below sees that path. The installer's derived file (AAC-LC media advertised) is opened only
 * when the slot repair is armed in this process (offer=aac); else the live stock file it was derived from is
 * opened instead (offer=stock why=slot-unarmed): an AAC advert without the repair is the v1.6.3 silent case.
 * With the repair armed, chswap.c lists the AAC media sink first (first=aac) when aap_service is the pinned build.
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
 * In an AAC offer, media pushes (stream 0xa03) to a player whose construction (bus watch) was not seen are counted
 * (unknown_media_pushes): the daemon's aac-unknown-player rule; guidance and voice players are not counted.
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
#ifndef WAA_STREAM_DIR /* only the host test moves these two */
#define WAA_STREAM_DIR "/data_persist/mx5-aa-dr/waa"
#endif
#ifndef WAA_ETC_DIR
#define WAA_ETC_DIR "/etc"
#endif
#define GST_LIB "libgstreamer-0.10.so.0"
#define PLAYER_LIB "libaap_adplayer.so"
#define SLOTS 8
#define GAP_SHORT 200 /* ms: over the stock sink's own ring (alsasink's default 200 ms; the player sets none) */
#define GAP_LONG 1000 /* ms: a cut unless the phone had sent more than a second ahead (README) */
#define MEDIA 0xa03u     /* the media stream id (the player's configuration word 4) */
#define SLOT 0xe774u     /* the stock library's activation record of stream 0xa03 (resolve) */
#define ACTIVATED 0x69   /* a player's byte set by AudioActive, cleared by gst_media_audio_player_stop */
#define NOT_PLAYING_MS 5000 /* a Start's audio not PLAYING by then: the daemon's aac-not-playing (daemon/stream.c) */

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    unsigned aac_players, pcm_media_players, pcm_media_pushes, starts, configs, bad_config, no_config, wrapped, adts,
        oversize, push_fail, errors, playing, gap_short, gap_long, defaulted,
        push_wait, wait_run, /* the stock push's -2 on AAC players; those since its last accepted push */
        pcm_starts, slot_moved, reactivated, /* plays of the PCM media player; slot repairs; activations by us */
        unplayed, /* AAC Starts whose audio did not reach PLAYING within 5 s, replaced by a later Start (Codex A01) */
        unknown_media_pushes; /* in an AAC offer: media pushes to a player whose construction was not seen (hy4 R5) */
    long long start_ms, playing_ms; /* the latest AAC start and the first PLAYING after it */
    long long unit_ms; /* the first audio buffer (not the configuration) after the latest AAC start, 0 none */
    unsigned long long aac_bytes, pcm_bytes, audio_ms; /* wrapped AAC units / PCM media payload; time between pushes */
    long long gap_max, gap_at; /* the longest gap of the newest media players and when it ended */
    char asc[11];      /* the last valid configuration taken, hex ("" none) */
} C;
/* per AAC player (g_mx): cfg = prof/sfi/ch hold a valid configuration (kept over Stop/Start, gone
 * with the slot: a new player never inherits it, also one at a freed player's address: the slot is
 * cleared when the stock player registers a new AAC player's bus watch) */
static struct { const void *player; int kind, cfg, bad, dflt; unsigned prof, sfi, ch; unsigned long age; long long last; } g_p[SLOTS];
/* bad: the phone's configuration named an AAC other than LC (HE-AAC object type 5 or 29): its units are never
 * framed as LC; kept like cfg until a valid configuration comes. dflt: this Start's units are framed with the
 * advertised default (counted once per Start). */
/* kind: what the player is, read from its configuration block when the stock library constructs it (its bus watch
 * registration). Never read later: in an aac-mode start aap_service's cc_audiosink_init (0x45b14) builds the PCM
 * and then the AAC media player from ONE block, writing its codec word (3, then 1) before each construction, so
 * afterwards both point at a block that says AAC (the owner's car, 2026-11-23: the phone's PCM was counted as AAC).
 * last: the player's previous media push since its Start (CLOCK_MONOTONIC ms; 0 none) */
enum { KIND_NONE, KIND_AAC, KIND_PCM_MEDIA };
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
typedef void (*active_fn)(uint32_t stream, int active);
static active_fn n_active;
static struct { void **player; pthread_mutex_t *mx; volatile uint8_t *valid; } g_slot; /* armed: player set */
typedef FILE *(*fopen_fn)(const char *path, const char *mode);
static fopen_fn n_fopen;
/* the installer's derived attribute files and the live files they come from (aa-dr/packaging/common.sh
 * waa_stream_prepare; the shim's g_xml_map) */
static const struct { const char *derived, *live; } g_xml[] = {
    {WAA_STREAM_DIR "/aap-ucp.aac.xml", WAA_ETC_DIR "/aap_system_attributes_UCP.xml"},
    {WAA_STREAM_DIR "/aap-plain.aac.xml", WAA_ETC_DIR "/aap_system_attributes.xml"}};
static int g_offer, g_first; /* g_mx: 0 the derived file never opened, 1 AAC offered, 2 kept stock; 1 AAC first */
static const char *g_offer_why = "-"; /* g_mx: why the live file was opened (slot-unarmed, selftest, advert) */
static int g_advert;                  /* g_mx: WAA_ADVERT_* in force (chswap.c) */
enum { WAA_ADVERT_STOCK, WAA_ADVERT_AAC, WAA_ADVERT_PCM }; /* as in chswap.c */
static const char *const g_advert_name[] = {"stock", "aac", "pcm"};
int waa_advert(int mode);  /* chswap.c */
int waa_aap_exe(void);     /* chswap.c */
int waa_state_write(const char *name, const char *buf, size_t n); /* state.c */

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
static uint32_t word_at(const uint8_t *base, uint32_t off) { uint32_t v; memcpy(&v, base + off, 4); return v; }
/* "add rX, pc, rY" at add with its literal at lit: the address it computes (from the base) */
static uint32_t pcrel(const uint8_t *base, uint32_t add, uint32_t lit) { return add + 8 + word_at(base, lit); }
/* The slot repair is armed only on the pinned libaap_adplayer.so (NA 74.00.324A, sha256 9890b470...), mapped:
 * AudioActive at +0x49a8 and gst_media_audio_player_play at +0x3c7c, and the four references to the 0xa03 slot
 * decode to +0xe774 with their own instructions: gst_media_audio_player_start's store of the player
 * (0x3bd8 add r6,pc,r6 / 0x3be0 str r5,[r6,#8]), AudioActive's read (0x4a78 add r4,pc,r4 / 0x4a8c ldrne
 * r4,[r4,#8]), and gst_media_audio_player_deinit's two clears (0x48fc add r5,pc,r5; 0x48b0 add r3,pc,r3). */
static void arm_slot(void)
{
    void *h = dlopen(PLAYER_LIB, RTLD_NOW | RTLD_NOLOAD);
    void *aa = h ? dlsym(h, "AudioActive") : 0, *pl = h ? dlsym(h, "gst_media_audio_player_play") : 0;
    if (h) dlclose(h); /* the library stays: aap_service links it */
    Dl_info i;
    const uint8_t *b = aa && pl && dladdr(aa, &i) ? (const uint8_t *)i.dli_fbase : 0;
    if (!b || (const uint8_t *)aa - b != 0x49a8 || (const uint8_t *)pl - b != 0x3c7c) return;
    if (word_at(b, 0x3bd8) != 0xe08f6006 || word_at(b, 0x3be0) != 0xe5865008 || pcrel(b, 0x3bd8, 0x3c74) != SLOT ||
        word_at(b, 0x4a78) != 0xe08f4004 || word_at(b, 0x4a8c) != 0x15944008 || pcrel(b, 0x4a78, 0x4ca4) != SLOT ||
        word_at(b, 0x48fc) != 0xe08f5005 || pcrel(b, 0x48fc, 0x499c) != SLOT ||
        word_at(b, 0x48b0) != 0xe08f3003 || pcrel(b, 0x48b0, 0x498c) != SLOT)
        return;
    uint8_t *s = (uint8_t *)b + SLOT;
    n_active = (active_fn)aa; /* the library's own definition, not a hook in front of it */
    g_slot.mx = (pthread_mutex_t *)(s + 0x0c);
    g_slot.valid = s + 0x24;
    g_slot.player = (void **)(s + 0x08);
}
__attribute__((constructor)) static void resolve(void)
{
    int e = errno;
    n_push = (push_fn)next_sym(PLAYER_LIB, "gst_media_audio_player_push_buffer");
    n_play = (play_fn)next_sym(PLAYER_LIB, "gst_media_audio_player_play");
    n_watch = (add_watch_fn)next_sym(GST_LIB, "gst_bus_add_watch");
    n_parse = (parse_state_fn)next_sym(GST_LIB, "gst_message_parse_state_changed");
    n_fopen = (fopen_fn)dlsym(RTLD_NEXT, "fopen");
    arm_slot();
    errno = e;
}

/* g_mx held. The state file (state.c: a private directory of this uid, replaced by rename). Errors are ignored: the
 * counts stay dirty, and the once-a-second rule counts from this attempt, so a failing file costs no more tries.
 * It runs on aap_service's audio threads, which it cancels (deferred; Fable F5): the writer turns cancellation off,
 * so a cancelled thread never leaves g_mx locked (every later audio hook would wait for good). */
static void publish_locked(void)
{
    g_published = mono_ms();
    char b[1024]; /* the daemon reads up to 1023 bytes (waa/daemon/stream.c counters) */
    int n = snprintf(b, sizeof b,
        "aacfix=1 pid=%d resolved=%d aac_players=%u pcm_media_players=%u starts=%u configs=%u bad_config=%u "
        "no_config=%u wrapped=%u adts=%u oversize=%u push_fail=%u errors=%u playing=%u start_ms=%lld "
        "playing_ms=%lld pcm_media_pushes=%u aac_bytes=%llu pcm_bytes=%llu audio_ms=%llu gap200=%u gap1000=%u "
        "gap_max=%lld gap_at=%lld unit_ms=%lld push_wait=%u wait_run=%u armed=%d pcm_starts=%u slot_moved=%u "
        "reactivated=%u offer=%s first=%s defaulted=%u asc=%s unknown_media_pushes=%u unplayed=%u advert=%s "
        "offer_why=%s\n",
        (int)getpid(), n_push && n_play && n_watch && n_parse, C.aac_players, C.pcm_media_players, C.starts,
        C.configs, C.bad_config, C.no_config, C.wrapped, C.adts, C.oversize, C.push_fail, C.errors, C.playing,
        C.start_ms, C.playing_ms, C.pcm_media_pushes, C.aac_bytes, C.pcm_bytes, C.audio_ms, C.gap_short, C.gap_long,
        C.gap_max, C.gap_at, C.unit_ms, C.push_wait, C.wait_run, g_slot.player != 0, C.pcm_starts, C.slot_moved,
        C.reactivated, g_offer == 1 ? "aac" : g_offer == 2 ? "stock" : "-", g_offer != 1 ? "-" : g_first ? "aac" : "pcm", C.defaulted,
        C.asc[0] ? C.asc : "-", C.unknown_media_pushes, C.unplayed, g_advert_name[g_advert], g_offer_why);
    if (n < 0 || n >= (int)sizeof b) return; /* never a cut line (the longest is about 800 bytes) */
    if (!waa_state_write("state", b, (size_t)n)) g_dirty = 0;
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
/* g_mx held: the player's slot, -1 for a player whose construction did not make it a media player */
static int find_locked(const void *p)
{
    for (int i = 0; i < SLOTS; i++)
        if (g_p[i].player == p) { g_p[i].age = ++g_age; return i; }
    return -1;
}
/* g_mx held: a player just constructed (it may sit at a freed player's address: nothing of that one is kept); a
 * media player gets a fresh slot (the least recently used one is reused) */
static void construct_locked(const void *p, int kind)
{
    int k = 0;
    for (int i = 0; i < SLOTS; i++) {
        if (g_p[i].player == p) memset(&g_p[i], 0, sizeof g_p[i]);
        if (g_p[i].age < g_p[k].age) k = i;
    }
    if (kind == KIND_NONE) return;
    memset(&g_p[k], 0, sizeof g_p[k]);
    g_p[k].player = p;
    g_p[k].kind = kind;
    g_p[k].age = ++g_age;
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
/* the stock push's answer for an AAC player, wrapped or ADTS alike: -2 keeps the buffer for later (its
 * bufferingGstBuf list, as between a Start and the audio manager's activation) or had no GstBuffer; counted apart
 * (push_wait, wait_run: the daemon's aac-push-wait rule after PLAYING). The pinned stock push returns only 0 or -2
 * (its disassembly; oem-aa-mod's hook returns the stock answer or -2), so push_fail, any other answer, stays 0 on
 * this firmware. */
static void answer(int r, long long now)
{
    if (r && r != -2) count_at(&C.push_fail, now);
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
/* only at construction (see g_p): AAC (codec word 1..2), PCM media (codec 3, stream 0xa03), or neither */
static int kind_now(const void *p)
{
    const uint32_t *c = player_cfg(p);
    return !c ? KIND_NONE : c[3] == 1 || c[3] == 2 ? KIND_AAC : c[3] == 3 && c[4] == 0xa03 ? KIND_PCM_MEDIA : KIND_NONE;
}

/* The slot repair for a media player p about to be played: 1 when the slot moved to p and the player it held had
 * been activated already (the caller then activates p after its play). Never holds g_mx. */
static int slot_take(void *p)
{
    const uint32_t *c = player_cfg(p);
    if (!g_slot.player || !c || c[4] != MEDIA) return 0;
    pthread_mutex_lock(g_slot.mx);
    void *was = *g_slot.player;
    /* valid first: the stock deinit clears it (under this mutex) before it frees its player */
    int move = *g_slot.valid && was && was != p;
    const uint32_t *wc = move ? player_cfg(was) : 0;
    move = wc && wc[4] == MEDIA;
    int active = move && ((const volatile uint8_t *)was)[ACTIVATED];
    if (move) *g_slot.player = p;
    pthread_mutex_unlock(g_slot.mx);
    if (move) count(&C.slot_moved);
    return active;
}

EXPORT int gst_media_audio_player_play(void *p, int hi, int a, int b)
{
    if (!n_play) return -2;
    int e = errno;
    int activate = slot_take(p);
    pthread_mutex_lock(&g_mx);
    int k = find_locked(p);
    if (k >= 0) g_p[k].last = 0; /* a media player's arrivals are measured from its next push */
    if (k >= 0 && g_p[k].kind == KIND_PCM_MEDIA) count_locked(&C.pcm_starts, 0);
    int aac = k >= 0 && g_p[k].kind == KIND_AAC;
    if (aac) { /* the phone starts an AAC stream (set before the play: PLAYING may follow it at once) */
        long long now = mono_ms();
        /* the previous Start's audio never reached PLAYING within 5 s: kept, a quiet Start would erase it */
        if (C.unit_ms && C.playing_ms < C.start_ms && now - C.unit_ms >= NOT_PLAYING_MS) C.unplayed++;
        g_p[k].dflt = 0;
        C.start_ms = now;
        C.unit_ms = 0;
    }
    pthread_mutex_unlock(&g_mx);
    errno = e;
    int r = n_play(p, hi, a, b);
    if (aac && !r) { /* counted only when the stock play took it (it refuses a null handle or a player without a
                      * pipeline) */
        e = errno;
        pthread_mutex_lock(&g_mx);
        C.starts++;
        publish_locked();
        pthread_mutex_unlock(&g_mx);
        errno = e;
    }
    if (activate && !r) { /* the audio manager activated the other player before this play: do it for p */
        e = errno;
        n_active(MEDIA, 1);
        count(&C.reactivated);
        errno = e;
    }
    return r;
}

EXPORT int gst_media_audio_player_push_buffer(void *p, int hi, const uint8_t *data, size_t size, uint32_t ts_lo,
                                              uint32_t ts_hi)
{
    if (!n_push) return -2;
    if (!data || !size) return n_push(p, hi, data, size, ts_lo, ts_hi);
    int e = errno;
    pthread_mutex_lock(&g_mx);
    int k = find_locked(p), kind = k < 0 ? KIND_NONE : g_p[k].kind;
    long long now = kind == KIND_NONE ? 0 : mono_ms();
    if (kind != KIND_AAC) { /* any other player is never changed */
        if (kind == KIND_PCM_MEDIA) { /* media sent as PCM: the daemon judges it in an aac start */
            arrival_locked(k, now);
            C.pcm_bytes += size;
            count_locked(&C.pcm_media_pushes, now);
        } else if (g_offer == 1) { /* an AAC offer (armed: the pinned library's player layout): a media player whose
                                    * construction was not seen gets the phone's AAC raw, and no other count moves */
            const uint32_t *c = player_cfg(p);
            if (c && c[4] == MEDIA) count_locked(&C.unknown_media_pushes, 0);
        }
        pthread_mutex_unlock(&g_mx);
        errno = e;
        return n_push(p, hi, data, size, ts_lo, ts_hi);
    }
    unsigned ot = size >= 2 ? data[0] >> 3 : 0, sfi = size >= 2 ? ((data[0] & 7u) << 1) | (data[1] >> 7) : 0,
             ch = size >= 2 ? (data[1] >> 3) & 15u : 0;
    /* the configuration, wherever it comes (the stock receiver replays it first after a Start, but a later one must
     * not become a 2..5-byte frame): 2..5 bytes, an AudioSpecificConfig with a valid rate index and channel count;
     * AAC-LC (object type 2) is taken, HE-AAC (5, 29) marks the stream as not LC; anything else is an access unit
     * (a raw AAC-LC frame from the phone starts with an SCE/CPE element of instance tag 0: object type 0 or 4..7,
     * never 2, 5 or 29) */
    int asc_like = size >= 2 && size <= 5 && sfi < 13 && ch >= 1 && ch <= 7 && (ot == 2 || ot == 5 || ot == 29);
    int config = asc_like && ot == 2;
    if (config) {
        g_p[k].prof = ot - 1; g_p[k].sfi = sfi; g_p[k].ch = ch; g_p[k].cfg = 1; g_p[k].bad = 0;
        for (size_t i = 0; i < size; i++) snprintf(C.asc + 2 * i, 3, "%02x", data[i]);
    } else if (asc_like) {
        g_p[k].bad = 1;
        g_p[k].cfg = 0;
    } else { /* every access unit is an arrival, wrapped, ADTS or passed raw */
        arrival_locked(k, now);
        if (!C.unit_ms) C.unit_ms = now; /* the daemon owes PLAYING only after audio of this Start */
    }
    int have = g_p[k].cfg, bad = g_p[k].bad, dflt = 0;
    unsigned prof = g_p[k].prof;
    sfi = g_p[k].sfi;
    ch = g_p[k].ch;
    if (!asc_like && !have && !bad && !(size >= 2 && data[0] == 0xff && (data[1] & 0xf6) == 0xf0)) {
        /* no configuration from the phone: the format the receiver advertised for its only AAC media sink
         * (AAC_LC_48KHZ_2: AAC-LC, 48 kHz, 2 channels; README "Default framing") */
        prof = 1; sfi = 3; ch = 2; have = 1;
        dflt = !g_p[k].dflt;
        g_p[k].dflt = 1;
    }
    pthread_mutex_unlock(&g_mx);
    errno = e;
    if (config) { count_at(&C.configs, now); return 0; }
    if (asc_like) { count_at(&C.bad_config, now); return 0; } /* not LC: taken, never pushed as audio */
    if (dflt) count_at(&C.defaulted, now);
    if (size >= 2 && data[0] == 0xff && (data[1] & 0xf6) == 0xf0) { /* already ADTS */
        count_at(&C.adts, now);
        int r = n_push(p, hi, data, size, ts_lo, ts_hi);
        answer(r, now);
        return r;
    }
    size_t total = size + 7;
    if (!have || total > ADTS_MAX) { /* the stock behaviour, counted */
        count_at(have ? &C.oversize : &C.no_config, now);
        return n_push(p, hi, data, size, ts_lo, ts_hi);
    }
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
    count_locked(&C.wrapped, now);
    pthread_mutex_unlock(&g_mx);
    errno = e;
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
    /* the stock gst_media_audio_player_init (0x125a8) registers the new player's bus watch while constructing it:
     * its configuration block holds this player's own codec now (see g_p) */
    int kind = kind_now(user), e = errno;
    pthread_mutex_lock(&g_mx);
    construct_locked(user, kind);
    if (kind != KIND_NONE) C.gap_max = C.gap_at = 0; /* a new media player (per session): the longest gap again */
    pthread_mutex_unlock(&g_mx);
    errno = e;
    if (kind == KIND_PCM_MEDIA) count(&C.pcm_media_players);
    if (kind != KIND_AAC) return n_watch(bus, func, user);
    struct watch *w = malloc(sizeof *w); /* lives as long as the watch; one per player */
    if (!w) return n_watch(bus, func, user);
    w->orig = func;
    w->player = user;
    count(&C.aac_players);
    return n_watch(bus, watch_cb, w);
}

/* ---- the offer guard: aap_service opens the attribute file the shim chose ---------------------- */
#ifndef WAA_SELFTEST /* only the host test moves it */
#define WAA_SELFTEST WAA_STREAM_DIR "/aac-selftest"
#endif
/* the installer's decoder self-test on this unit (SPEC.md "Interface"): the marker's first word is "pass" */
static int selftest_passed(void)
{
    char b[16] = "";
    int fd = open(WAA_SELFTEST, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    return n >= 4 && !memcmp(b, "pass", 4) && (n == 4 || b[4] == ' ' || b[4] == '\n');
}
EXPORT FILE *fopen(const char *path, const char *mode)
{
    if (!n_fopen) {
        n_fopen = (fopen_fn)dlsym(RTLD_NEXT, "fopen");
        if (!n_fopen) { errno = ENOSYS; return 0; }
    }
    for (unsigned k = 0; path && k < sizeof g_xml / sizeof *g_xml; k++) {
        if (strcmp(path, g_xml[k].derived)) continue;
        int e = errno;
        int passed = selftest_passed(); /* read before our mutex: no file I/O under it here */
        pthread_mutex_lock(&g_mx);
        if (!g_offer) { /* once per process; a second open (the stock code reads the size first) follows the first */
            /* the AAC offer needs the slot repair, this unit's own decoder self-test, and the AAC-only advert */
            g_offer_why = !g_slot.player ? "slot-unarmed" : !passed ? "selftest" : "-";
            if (g_offer_why[0] == '-') {
                g_advert = waa_advert(WAA_ADVERT_AAC);
                /* in aap_service the advert must be AAC only (the old "both sinks" advert is not offered); another
                 * process (the gates' drivers) has no advert to patch */
                if (g_advert != WAA_ADVERT_AAC && waa_aap_exe()) g_offer_why = "advert";
            }
            g_offer = g_offer_why[0] == '-' ? 1 : 2;
            g_first = g_advert == WAA_ADVERT_AAC;
            publish_locked();
        }
        if (g_offer == 2) path = g_xml[k].live; /* no AAC advert: the live file it was derived from */
        pthread_mutex_unlock(&g_mx);
        errno = e;
        break;
    }
    return n_fopen(path, mode);
}
