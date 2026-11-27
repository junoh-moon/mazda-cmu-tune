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
 *   gst_media_audio_player_stop/deinit  the session's AAC player in an AAC offer: the own pipeline and the rescue
 *                                       PCM player follow it (README.md "Playback path")
 *   snd_pcm_writei                      while a session pushes media, on the media device: the first non-zero write,
 *                                       -EPIPE answers and the non-zero frames (the routing evidence), every frame
 *                                       accepted (the playout cushion's clock) and runs of zero writes; every call
 *                                       passes through unchanged
 * In an AAC offer the phone's units go to our own decoder and its PCM into the rescue PCM player (path own), PCM sent
 * into the AAC sink into the rescue player (path pcm); the AAC player is never fed. Without an AAC offer the units are
 * framed into the AAC player (below).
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
 * Counts go to /tmp/waa-aac/state (one line, replaced by rename) on each first event, at each start, at each Stop that
 * finishes a Start, at most once a second while they change, and on any bus message of an AAC player (its stop); the
 * daemon reads it per session (waa/daemon/stream.c).
 * The player layout (config pointer at +0x6c: codec word 3, stream word 4) and the GstMessage fields
 * (type +0x18, source +0x28) are the stock libaap_adplayer.so's own reads (its push and bus callback)
 * of GStreamer 0.10; the gate runs them against the stock libraries. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "gaps.h"

#define EXPORT __attribute__((visibility("default")))
#define PLAYER_CFG 0x6c
#define MSG_TYPE 0x18
#define MSG_SRC 0x28
#define GST_MESSAGE_ERROR 2
#define GST_MESSAGE_STATE_CHANGED 0x40
#define GST_STATE_PLAYING 4
#define ADTS_MAX 8191 /* the 13-bit frame length */
#define UNIT_PCM 4096 /* the PCM of one AAC-LC unit at 48 kHz stereo 16 bit (1024 samples; own_nz counts in these) */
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
static int g_pi; /* g_mx inherits priority: the protocol and the init both answered 0 (pi=) */
/* held across a whole media Stop (its own pipeline teardown, the stock stop calls of stream 0xa03: the rescue player,
 * then the AAC player, and the latch) and around session_retire's rescue stop; g_mx may be taken inside it, never the
 * other way round: the stock players of the stream share one retry list, and the session-end stop (session thread: exe
 * 0x35c68 -> 0x4571c -> 0x45740) and the phone's Stop (media work thread) must not run them at once (Opus F4, Fable N1) */
static pthread_mutex_t g_stop_mx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    unsigned aac_players, pcm_media_players, pcm_media_pushes, starts, configs, bad_config, no_config, wrapped, adts,
        oversize, push_fail, errors, playing, gap_short, gap_long, defaulted,
        push_wait, wait_run, /* the stock push's -2 on AAC players; those since its last accepted push */
        pcm_starts, slot_moved, reactivated, /* plays of the PCM media player; slot repairs; activations by us */
        unplayed, /* AAC Starts whose audio did not reach PLAYING within 5 s, replaced by a later Start (Codex A01) */
        unknown_media_pushes, /* in an AAC offer: media pushes to a player whose construction was not seen (hy4 R5) */
        own_units, own_err, own_wait, rescued; /* the playback path (README "Playback path") */
    unsigned long long own_pcm; /* PCM bytes the own decoder produced */
    long long verdict_ms;       /* CLOCK_MONOTONIC ms of the verdict, 0 none */
    const char *verdict;        /* "-" or the verdict (aac-dead, aac-he, aac-unknown-player): for the process */
    const char *verdict_why;    /* "-" or what decided it (stock-error, stock-noplay, stock-noout, he-aac, unknown-player) */
    long long start_ms, playing_ms; /* the latest AAC start and the first PLAYING after it */
    long long unit_ms; /* the first audio buffer (not the configuration) after the latest AAC start, 0 none */
    unsigned long long aac_bytes, pcm_bytes, audio_ms; /* wrapped AAC units / PCM media payload; time between pushes */
    long long gap_max, gap_at; /* the longest gap of the newest media players and when it ended */
    char asc[11];      /* the last valid configuration taken, hex ("" none) */
} C;
/* per AAC player (g_mx): cfg = prof/sfi/ch hold a valid configuration (kept over Stop/Start, gone
 * with the slot: a new player never inherits it, also one at a freed player's address: the slot is
 * cleared when the stock player registers a new AAC player's bus watch) */
static struct { const void *player; int kind, cfg, bad, dflt; unsigned prof, sfi, ch, session; unsigned long age; long long last; } g_p[SLOTS];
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
typedef int (*stop_fn)(void *, int);
static stop_fn n_stop, n_deinit;
struct player_cfg { uint32_t channels, rate, bits, codec, stream; char device[64]; }; /* the stock player's block */
typedef int (*init_fn)(void **out, void *cb, struct player_cfg *cfg, void *user);
static init_fn l_init; /* the stock gst_media_audio_player_init: the rescue PCM player */
/* GStreamer 0.10 and its app library, resolved from the global scope (aap_service links them; no NEEDED of ours) */
static struct {
    void *(*parse_launch)(const char *, void **);
    void *(*bin_get_by_name)(void *, const char *);
    int (*set_state)(void *, int);
    void *(*get_bus)(void *);
    void *(*bus_pop_filtered)(void *, int);
    void (*mini_unref)(void *);
    void (*object_unref)(void *);
    void *(*buffer_new_and_alloc)(unsigned);
    int (*src_push)(void *, void *);
    void (*sink_set_callbacks)(void *, void *, void *, void *);
    void *(*sink_pull)(void *);
    void (*error_free)(void *);
    void *(*static_pad)(void *, const char *);
    unsigned long (*add_probe)(void *, void *, void *);
} G;
static int g_gst; /* 1 all resolved, -1 not, 0 not tried */
int gst_media_audio_player_play(void *p, int hi, int a, int b);
enum { PATH_NONE, PATH_OWN, PATH_PCM };
static const char *const g_path_name[] = {"none", "own", "pcm"};
/* the playout cushion of one Start (README "Playout cushion"): FIFO levels while feeding (units; min -1 before), units
 * dropped at the cap and repeated, silence at the device that ended with sound (runs, frames), activation to the first
 * hand-off (ms, -1 none), the fallback (0 none, 1 no device clock, 2 no feeder thread) */
struct cu_stat {
    long long max, min, pre, lvl; unsigned drop, rep, sil; unsigned long long sil_frames; unsigned fb;
    int mode;                      /* 0 TIGHT, 1 WIDE, 2 WIDE shrinking back to TIGHT (README "Playout cushion") */
    unsigned wide, sdrop, kdrop;   /* entries into WIDE; units dropped at the Start (above CU_TIGHT), by shrinking */
    long long wide_ms;             /* time in WIDE that ended (the open stretch is added at a snapshot) */
    unsigned long long dsum, dn;   /* FIFO + stock chain (frames) summed over the feeder's ticks while fed: the delay */
};
/* one Start of the session's AAC player (g_mx): the latest (S.st, reset at its play) and the finished one, latched at
 * its Stop (S.ls; README "Measurement keys") */
struct start_rec {
    struct cu_stat cu;           /* latched: its cushion (the live one is the feeder's, g_cu_mx) */
    long long play_ms;           /* CLOCK_MONOTONIC ms of its play; 0: none, or ended by a Stop */
    long long act_ms;            /* play -> the rescue player's activation byte first seen set, -1 not seen */
    long long dur, stop;         /* latched: ms play -> Stop, ms the Stop took (both stock stops) */
    unsigned units, wait;        /* units received; rescue pushes refused */
    unsigned nz0, nz;            /* latched: own_nz0, own_nz (units' worth) */
    unsigned long long dev;      /* latched: dev_nz */
};
/* the current session's published values (g_mx): reset when a session begins (session_open), so nothing of an earlier
 * session is shown for a session that carried no media */
static struct {
    unsigned sess;                   /* 1-based count of sessions in this process */
    int open, aac_seen;              /* a media player of it not deinitialised yet; its AAC player constructed */
    int path;                        /* PATH_*: none until this session's first media */
    long long own_first_ms;          /* first unit -> first decoded PCM, -1 none */
    long long first_write_ms;        /* first unit -> first non-zero write to the media device, -1 none */
    unsigned resc_ok, resc_wait;     /* rescue pushes taken / refused (-2) */
    int act;                         /* the latest Start: the rescue player's activation byte was seen set */
    unsigned long long nz_act;       /* the latest Start: non-zero PCM handed over since the activation (own_nz) */
    unsigned long long nz0;          /* ... non-zero PCM decoded (own_nz0) */
    unsigned handed;                 /* ... buffers handed to the rescue player */
    unsigned start_pushes;           /* ... pushes to it (the gates' WAA_REFUSE_AFTER) */
    unsigned long long skip_bytes;   /* decoded PCM discarded to keep the newest (own_skip, in units) */
    unsigned own_drop;               /* units never decoded: over the bound, no pipeline, or left in one at its end */
    unsigned own_q_max;              /* largest units fed minus units decoded */
    unsigned own_rebuild;            /* pipelines rebuilt after a failure */
    const char *own_fail;            /* the reason of the session's latest pipeline failure, "-" none */
    unsigned xrun;                   /* writes to the media device answered -EPIPE */
    unsigned long long cpu_us;       /* the own streaming threads' CPU (deltas) + the feeding of appsrc */
    unsigned long long stop_ms_max;  /* the longest Stop of the AAC player (both stock stops, rescue first) */
    unsigned win_units;              /* what decided the verdict: units */
    unsigned long long win_out;      /* ... and the output (PCM bytes; not-routed: device frames) */
    unsigned long long dev_nz;       /* the latest Start: non-zero frames at the media device */
    unsigned own_aff;                /* the own streaming thread's CPU mask */
    char own_sched[24];              /* its policy/priority as it came and after our calls (README "Scheduling") */
    long long push_ms;               /* the first media push of the session (any media player), 0 none */
    unsigned rx;                     /* units received (own_rx), fed or not */
    unsigned stops, ls_n;            /* Stops of the session's AAC player; Starts they finished */
    long long act_max;               /* the longest act_ms of the session's Starts, -1 none */
    struct start_rec st, ls;         /* the latest Start; the finished one */
    unsigned ag[6];                  /* media arrival gaps of 200, 300, 500, 700, 1000, 2000 ms and more (README) */
    unsigned zr[6];                  /* zero runs of the media device, the same classes (its write hook: atomic) */
} S;
/* the media of the current session (g_mx): the AAC player that receives the phone's stream, the rescue PCM player
 * (built with the stock init; the car's everyday PCM output), the own decode pipeline (README "Playback path") */
static struct {
    void *aac;                 /* the AAC player the stream arrives at */
    char dev[64];              /* its ALSA device (the media device) */
    void *pcm[2];              /* the rescue PCM player (gst_media_audio_player_init's out[0], out[1]) */
    struct player_cfg cfg;     /* its configuration block (the stock player keeps a pointer to it) */
    int path, live;            /* live: the rescue player played since its last stop */
    void *pipe, *src, *sink, *bus; /* the own pipeline (pipe 0: none) */
    long long first_ms;        /* the session's first AAC unit, 0 none */
    /* the pipeline: units fed, PCM out; units offered and the time since its first unit or its last PCM */
    unsigned o_fed, o_since;
    unsigned long long o_out;
    long long o_since_ms;
    int o_off;                 /* a Stop came: no pipeline until the next Start */
    int rebuild;               /* a failure wants a rebuild: 1 at once, 2 once WIN units came since the previous one */
    unsigned streak;           /* failures in a row this session (a pipeline that gave HEALTHY units' worth ends it) */
    unsigned rx, rb_rx;        /* units received this session; at the latest rebuild */
    int task_seen;             /* the pipeline's streaming thread was seen (own_probe) */
    long long cb_ms;           /* the previous decoded buffer (own_buffer) */
    long long cpu_at;          /* its CPU clock at the last sample */
} M;
static volatile int g_rescue_building; /* g_mx: the rescue player's stock init runs on g_rescue_thread */
static pthread_t g_rescue_thread;
int waa_own_sched(char *out, size_t n, unsigned *aff); /* own_sched.c */
long long waa_thread_cpu_us(void);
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
static int g_advert;                  /* g_mx: WAA_ADVERT_* in force (chswap.c): the list as it really is */
static int g_advert_req;              /* g_mx: the advert asked for (differs from g_advert after a failed change) */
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
    n_stop = (stop_fn)next_sym(PLAYER_LIB, "gst_media_audio_player_stop");
    n_deinit = (stop_fn)next_sym(PLAYER_LIB, "gst_media_audio_player_deinit");
    void *h = dlopen(PLAYER_LIB, RTLD_NOW | RTLD_NOLOAD);
    l_init = h ? (init_fn)dlsym(h, "gst_media_audio_player_init") : 0;
    if (h) dlclose(h);
    /* priority inheritance: real-time stock threads (the media work thread's push hook, SCHED_FIFO 15 on the car) take
     * g_mx too, and a normal-policy thread (the decode thread) may hold it across the state file write (Fable F3) */
    pthread_mutexattr_t ma;
    if (!pthread_mutexattr_init(&ma)) {
        g_pi = !pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT) && !pthread_mutex_init(&g_mx, &ma);
        pthread_mutexattr_destroy(&ma);
    }
    C.verdict = C.verdict_why = "-";
    S.own_first_ms = S.first_write_ms = -1;
    S.st.act_ms = S.ls.act_ms = S.act_max = -1;
    strcpy(S.own_sched, "-");
    arm_slot();
    errno = e;
}

static void cu_snapshot(struct cu_stat *st, unsigned *drops); /* the playout cushion */
/* g_mx held. The state file (state.c: a private directory of this uid, replaced by rename). Errors are ignored: the
 * counts stay dirty, and the once-a-second rule counts from this attempt, so a failing file costs no more tries.
 * It runs on aap_service's audio threads, which it cancels (deferred; Fable F5): the writer turns cancellation off,
 * so a cancelled thread never leaves g_mx locked (every later audio hook would wait for good). */
static void publish_locked(void)
{
    g_published = mono_ms();
    /* The daemon reads the whole state line into 4096 bytes (SPEC3, raised from 2048 for the cushion's modes). With every
     * count saturated at 7 digits (U7) and every 64-bit value at 10 (L10) the line is at most 2106 bytes, every value at
     * most 22 characters (gate.py state_width). switch=0 switch_why=- are constants: v3 has no second path (they stay for
     * the daemon's parser). The measurement keys from pi= on come last (existing readers compare the line's prefix).
     * g_mx held: one buffer, not on the calling stock thread's stack. */
    static char b[4096];
#define U7(x) ((unsigned)(x) > 9999999u ? 9999999u : (unsigned)(x))
#define L10(x) ((long long)(x) > 9999999999LL ? 9999999999LL : (long long)(x) < -1 ? -1LL : (long long)(x))
    unsigned long long cpu = S.cpu_us / 1000;
    int pid = (int)getpid(), path = S.path;
    struct cu_stat cu;
    unsigned drops;
    cu_snapshot(&cu, &drops); /* the latest Start's cushion */
    int n = snprintf(b, sizeof b,
        "aacfix=1 pid=%d gen=%d sess=%u starts=%u wrapped=%u errors=%u push_fail=%u oversize=%u no_config=%u "
        "bad_config=%u pcm_media_players=%u pcm_media_pushes=%u aac_bytes=%lld pcm_bytes=%lld audio_ms=%lld gap200=%u "
        "gap1000=%u adts=%u push_wait=%u pcm_starts=%u slot_moved=%u reactivated=%u defaulted=%u "
        "unknown_media_pushes=%u unplayed=%u own_units=%u own_pcm=%lld own_err=%u own_first_ms=%lld rescued=%u "
        "switch=0 verdict_ms=%lld start_ms=%lld playing_ms=%lld gap_max=%lld gap_at=%lld unit_ms=%lld wait_run=%u "
        "armed=%d offer=%s first=%s asc=%s advert=%s path=%s verdict=%s playing=%u resc_ok=%u resc_wait=%u "
        "own_drop=%u own_skip=%u own_cpu_ms=%u first_write_ms=%lld switch_why=- verdict_why=%s win_units=%u win_out=%lld "
        "advert_req=%s own_rebuild=%u own_fail=%s stop_ms_max=%lld dev_nz=%lld own_nz=%u own_nz0=%u own_q_max=%u xrun=%u resolved=%d "
        "aac_players=%u configs=%u offer_why=%s own_wait=%u own_aff=0x%x own_sched=%s pi=%d stops=%u act_ms=%lld "
        "act_max=%lld own_rx=%u ls_n=%u ls_dur=%lld ls_act=%lld ls_stop=%lld ls_units=%u ls_nz0=%u ls_nz=%u ls_dev=%lld "
        "ls_wait=%u cu_max=%lld cu_min=%lld cu_drop=%u cu_rep=%u cu_sil=%u cu_sil_ms=%lld cu_pre=%lld cu_fb=%u "
        "ls_cmax=%lld ls_cmin=%lld ls_cdrop=%u ls_crep=%u ls_csil=%u ls_csil_ms=%lld ls_cpre=%lld ls_cfb=%u "
        "ag200=%u ag300=%u ag500=%u ag700=%u ag1000=%u ag2000=%u zr200=%u zr300=%u zr500=%u zr700=%u zr1000=%u "
        "zr2000=%u cu_lvl=%lld ls_clvl=%lld cu_mode=%d cu_wide=%u cu_wide_ms=%lld cu_sdrop=%u cu_kdrop=%u cu_dly=%lld\n",
        pid, pid, U7(S.sess), U7(C.starts), U7(C.wrapped), U7(C.errors), U7(C.push_fail), U7(C.oversize),
        U7(C.no_config), U7(C.bad_config), U7(C.pcm_media_players), U7(C.pcm_media_pushes), L10(C.aac_bytes),
        L10(C.pcm_bytes), L10(C.audio_ms), U7(C.gap_short), U7(C.gap_long), U7(C.adts), U7(C.push_wait),
        U7(C.pcm_starts), U7(C.slot_moved), U7(C.reactivated), U7(C.defaulted), U7(C.unknown_media_pushes),
        U7(C.unplayed), U7(C.own_units), L10(C.own_pcm), U7(C.own_err), L10(S.own_first_ms), U7(C.rescued),
        L10(C.verdict_ms), L10(C.start_ms), L10(C.playing_ms), L10(C.gap_max), L10(C.gap_at),
        L10(C.unit_ms), U7(C.wait_run), g_slot.player != 0, g_offer == 1 ? "aac" : g_offer == 2 ? "stock" : "-",
        g_offer != 1 ? "-" : g_first ? "aac" : "pcm", C.asc[0] ? C.asc : "-", g_advert_name[g_advert],
        g_path_name[path], C.verdict, U7(C.playing), U7(S.resc_ok), U7(S.resc_wait), U7(S.own_drop), U7(S.skip_bytes / UNIT_PCM + drops), U7(cpu),
        L10(S.first_write_ms), C.verdict_why, U7(S.win_units), L10(S.win_out),
        g_advert_req == g_advert ? "-" : g_advert_name[g_advert_req], U7(S.own_rebuild), S.own_fail ? S.own_fail : "-", L10(S.stop_ms_max),
        L10(S.dev_nz), U7(S.nz_act / UNIT_PCM), U7(S.nz0 / UNIT_PCM), U7(S.own_q_max), U7(S.xrun), n_push && n_play && n_watch && n_parse,
        U7(C.aac_players), U7(C.configs), g_offer_why, U7(C.own_wait), S.own_aff, S.own_sched, g_pi, U7(S.stops),
        L10(S.st.act_ms), L10(S.act_max), U7(S.rx), U7(S.ls_n), L10(S.ls.dur), L10(S.ls.act_ms), L10(S.ls.stop),
        U7(S.ls.units), U7(S.ls.nz0), U7(S.ls.nz), L10(S.ls.dev), U7(S.ls.wait), L10(cu.max), L10(cu.min),
        U7(cu.drop), U7(cu.rep), U7(cu.sil), L10(cu.sil_frames / 48), L10(cu.pre), U7(cu.fb), L10(S.ls.cu.max),
        L10(S.ls.cu.min), U7(S.ls.cu.drop), U7(S.ls.cu.rep), U7(S.ls.cu.sil), L10(S.ls.cu.sil_frames / 48),
        L10(S.ls.cu.pre), U7(S.ls.cu.fb), U7(S.ag[0]), U7(S.ag[1]), U7(S.ag[2]), U7(S.ag[3]), U7(S.ag[4]), U7(S.ag[5]),
        U7(S.zr[0]), U7(S.zr[1]), U7(S.zr[2]), U7(S.zr[3]), U7(S.zr[4]), U7(S.zr[5]), L10(cu.lvl), L10(S.ls.cu.lvl),
        cu.mode, U7(cu.wide), L10(cu.wide_ms), U7(cu.sdrop), U7(cu.kdrop), L10(cu.dn ? (long long)(cu.dsum / cu.dn / 48) : -1));
#undef U7
#undef L10
    if (n < 0 || n >= (int)sizeof b) return; /* never a cut line */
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
    g_p[k].session = S.sess;
    g_p[k].age = ++g_age;
}
/* the class of a gap or a zero run in ms for the histograms ag and zr: 200, 300, 500, 700, 1000, 2000 ms and more; -1
 * shorter */
/* every arrival gap of GAP_MIN_MS or more (gaps.c; README "Every arrival gap"): the ring under g_mx, its Play
 * generation (each play of a media player), and the publisher thread (0 not started, 1 runs, -1 could not start) */
static struct gap_ring g_gaps;
static unsigned g_gap_gen;
static int g_gap_thread;
static pthread_mutex_t g_pub_mx = PTHREAD_MUTEX_INITIALIZER; /* the records (gap_publish); g_mx only inside it */
/* g_mx NOT held: the new events copied out under g_mx (a few; never an allocation, never I/O under it), folded into
 * minute records; the file also publishes changed open gap counts. cut: the session's end (the deinit), 0 none */
static void gap_publish(long long cut, unsigned session)
{
    static struct gap_ev buf[GAP_RING];
    static struct gap_pub pub;
    static char text[GAP_KEEP * GAP_LINE + 128];
    static int retry;
    static unsigned long long cursor;
    int c;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &c); /* the deinit runs on aap_service's thread (Fable F5) */
    pthread_mutex_lock(&g_pub_mx);
    unsigned long long lost;
    pthread_mutex_lock(&g_mx);
    unsigned n = gap_copy(&g_gaps, &cursor, buf, GAP_RING, &lost);
    struct gap_play play = g_gaps.play;
    unsigned closed = cut && session == S.sess && !S.open ? session : 0;
    for (unsigned i = 0; closed && i < SLOTS; i++)
        if (g_p[i].last) closed = 0;
    pthread_mutex_unlock(&g_mx);
    if (gap_fold(&pub, buf, n, lost, &play, mono_ms(), cut) || cut || retry) {
        int h = snprintf(text, sizeof text, "gaps=1 pid=%d rseq=%llu closed=%u live=%u/%u\n",
                         (int)getpid(), pub.rseq, closed, pub.n200, pub.n1000);
        int m = gap_text(&pub, text + h, sizeof text - (size_t)h);
        retry = m < 0 || waa_state_write("gaps", text, (size_t)(h + m));
    }
    pthread_mutex_unlock(&g_pub_mx);
    pthread_setcancelstate(c, 0);
}
/* the publisher: once a second, off the audio path */
static void *gap_main(void *arg)
{
    (void)arg;
    for (;;) {
        struct timespec t = {1, 0};
        while (nanosleep(&t, &t) && errno == EINTR) {}
        gap_publish(0, 0);
    }
    return 0;
}
/* g_mx held: started once, at the process's first media arrival (SCHED_OTHER whatever thread asks, every signal
 * blocked, as the cushion's feeder) */
static void gap_thread_locked(void)
{
    if (g_gap_thread) return;
    g_gap_thread = -1;
    pthread_attr_t a;
    if (pthread_attr_init(&a)) return;
    struct sched_param sp = {0};
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 64 * 1024);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_OTHER);
    pthread_attr_setschedparam(&a, &sp);
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    pthread_t t;
    int r = pthread_create(&t, &a, gap_main, 0);
    if (r) {
        pthread_attr_setinheritsched(&a, PTHREAD_INHERIT_SCHED);
        r = pthread_create(&t, &a, gap_main, 0);
    }
    pthread_sigmask(SIG_SETMASK, &old, 0);
    pthread_attr_destroy(&a);
    if (!r) g_gap_thread = 1;
}
static int hist_class(long long ms)
{
    return ms < 200 ? -1 : ms < 300 ? 0 : ms < 500 ? 1 : ms < 700 ? 2 : ms < 1000 ? 3 : ms < 2000 ? 4 : 5;
}
/* g_mx held: a media push of slot k at now */
static long long arrival_locked(int k, long long now)
{
    long long gap = gap_push(&g_gaps, &g_p[k].last, now, g_gap_gen); /* every gap of 100 ms or more is recorded */
    gap_thread_locked();
    if (!S.push_ms) S.push_ms = now; /* media is pushed in this session: the device evidence counts from here */
    if (gap < 0) return gap;
    int h = hist_class(gap);
    if (h >= 0) S.ag[h]++;
    C.audio_ms += (unsigned long long)gap;
    C.gap_short += gap >= GAP_SHORT;
    C.gap_long += gap >= GAP_LONG;
    if (gap > C.gap_max) { C.gap_max = gap; C.gap_at = now; }
    return gap;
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


/* ---- the playback path of an AAC offer (README.md "Playback path"; SPEC3.md, aac3) ---------------------------------
 * One path: the phone's units, ADTS-framed as below, into our own pipeline of the stock elements, its 48 kHz PCM into
 * the rescue PCM player; the stock AAC player is never fed. A fresh pipeline at the first unit after every Start.
 * Failure of a pipeline, judged only on what we observe and only when a unit arrives: a bus ERROR of our pipeline;
 * before its first PCM, 141 units offered and 8 s since its first unit; after it, 141 units offered and 3 s since the
 * last PCM; it cannot be built. Every failure rebuilds (the first of a streak at once, then at most one per 141 units);
 * the verdict at a streak of 2 when the failing pipeline gave no PCM, or of 4 (own_fail). Not routed (the media device
 * got no non-zero frame in the Start): 235 units' worth of non-zero PCM handed to the rescue player since its activation,
 * or, never activated, 600 units' worth decoded. Over 141 undecoded units a unit is dropped; over 47, and beyond 50
 * buffers per Start while the rescue player is not activated, the decoded PCM is discarded (the newest is kept).
 * PCM sent into the AAC sink (a buffer no AAC-LC unit can be) goes to the rescue player (path pcm), with the same
 * 50-buffer bound while it is not activated. */
#ifndef WAA_OWN_CHAIN /* only the gates' fault builds change it (Makefile OWN_CHAIN) */
#define WAA_OWN_CHAIN "aacparse ! beepdec ! audioresample"
#endif
#ifndef WAA_COLD_MS /* the gates' fault builds only: the streaming thread stalls this long at its first buffer; */
#define WAA_COLD_MS 0
#endif
#ifndef WAA_STALL_AFTER /* every pipeline stops giving PCM after this many buffers; */
#define WAA_STALL_AFTER 0
#endif
#ifndef WAA_FAIL_FIRST /* the first this many pipelines of the process never give PCM; */
#define WAA_FAIL_FIRST 0
#endif
#ifndef WAA_REFUSE_AFTER /* the rescue push refuses from the n-th push of a Start on */
#define WAA_REFUSE_AFTER 0
#endif
static unsigned g_pipes; /* g_mx: pipelines built in this process (the gates' WAA_FAIL_FIRST) */
#define OWN_CAPS "audio/x-raw-int,rate=48000,width=16,depth=16,channels=2,signed=true,endianness=1234"
#define WIN 141          /* units: about 3 s of media (the evidence window, the undecoded bound, the rebuild pace) */
#define SKIP 47          /* undecoded units above which decoded PCM is discarded, not pushed (1 s) */
#define HEALTHY 1410     /* units' worth of PCM (30 s) from one pipeline that ends a failure streak */
#define FIRST_MS 8000    /* before the first PCM: wall time a cold decoder gets (a codec library read from flash) */
#define STALL_MS 3000    /* after it: wall time since the last PCM */
#define ROUTED 235       /* units' worth of non-zero PCM handed over since the activation (about 5 s) */
#define UNROUTED 600     /* units' worth of non-zero PCM decoded without any activation (12.8 s; README "Not routed") */
#define HOLD 50          /* buffers handed to a rescue player that is not activated, per Start */
#define PCM_MIN 2048     /* a raw AAC-LC stereo unit is at most 2 x 6144 bits = 1536 bytes: anything longer is PCM */
/* the playout cushion (README "Playout cushion"): decoded units wait in a FIFO; a feeder thread hands one to the rescue
 * player for every unit's worth of frames the media device accepted, so the stock chain holds about CU_D0 units */
#define CU_D0 6          /* units kept downstream in the stock player (128 ms) */
#define CU_STOCK_RING_FRAMES (200 * 48) /* stock alsasink starts with a full 200 ms ring */
#define CU_PRIME 12      /* ... until the device takes its first frame: the stock sink starts its 200 ms ring
                          * only once it is full (gate: 6 units never started it), so up to 12 units (256 ms) go first */
/* Two modes (the lead's choice from the first drive, 2026-11-24: 758 arrival gaps of 200 ms or more in an hour,
 * clustered at places, between them clean stretches of minutes; and the owner's lip-sync: video through the projection
 * must not wait for a reserve kept for gaps that do not come). TIGHT at every Start: audio at most about 0.3 s behind
 * its arrival. WIDE around real gaps: the 1 s reserve of the backlog. */
#define CU_START 6       /* TIGHT: feeding starts at this level once the rescue player is activated (128 ms) ... */
#define CU_START_MS 150  /* ... or this long after the activation was seen */
#define CU_TIGHT 12      /* TIGHT's target (256 ms; with the stock chain's CU_D0 about 0.3..0.4 s): also what a Start keeps of
                          * the units that waited for the activation (the oldest go: the first few hundred ms of a Start) */
#define CU_CAP SKIP      /* the FIFO's hard cap (1 s) */
#define CU_GAP_MS 200    /* an arrival gap this long while fed, or the device running dry: WIDE (arrival jitter of up to
                          * 150 ms is ordinary and stays TIGHT) */
#define CU_STANDING_MS 120000 /* observe settled playback before measuring standing delay */
#ifndef CU_CLEAN_MS          /* the gate shortens gap recovery to reach TIGHT within W46 */
#define CU_CLEAN_MS CU_STANDING_MS /* WIDE this long clean: shrink back to TIGHT ... */
#endif
#ifndef CU_SHRINK_MS
#define CU_SHRINK_MS 2000  /* trim one unit after this long with the reserve always above its target */
#endif
#define CU_FLOOR_FROM_MS 600     /* sample the FIFO after the stock ring starts */
#define CU_FLOOR_END_MS 2000
#define CU_SLOW_SPLICE_MS 30000 /* at these rates the FIFO need not drain to two units before correction */
#define CU_RATE_MS 2000  /* AAC ingress compared with the running device, across many writes */
#define CU_LOW 2         /* a level this low while units keep coming: one unit repeated ... */
#define CU_LIVE_MS 50    /* ("keep coming": one arrived this recently) */
#define CU_REP_MS 1000   /* ... at most once in this time */
#define CU_XF 256        /* frames of crossfade at a joint (a drop or a repeat) */
#define CU_NOCLOCK_MS 1000 /* fed this long and the media device took no frame: no clock, direct push for the Start
                            * (the gate's stock sink starts about 190 ms after the first hand-off) */
#define CU_TICK_US 21333 /* the feeder's period while it has units (one unit of 48 kHz) */
#define CU_TICK_MS ((CU_TICK_US + 999) / 1000)
#define CU_ASSIST_MS ((2 * CU_TICK_US + 999) / 1000 + 1) /* two ticks and the timestamp resolution */
#define CU_CLOCK_GRACE_MS 64 /* longer than a dmix period: refill the stock ring if writes stop */
#define GST_STATE_NULL 1
#define GST_STATE_PLAYING_ 4
#define GST_MESSAGE_ERROR_MASK 2

static int gst_resolve(void)
{
    if (g_gst) return g_gst > 0;
#define R(f, n) (G.f = (typeof(G.f))dlsym(RTLD_DEFAULT, n))
    int ok = R(parse_launch, "gst_parse_launch") && R(bin_get_by_name, "gst_bin_get_by_name") &&
             R(set_state, "gst_element_set_state") && R(get_bus, "gst_element_get_bus") &&
             R(bus_pop_filtered, "gst_bus_pop_filtered") && R(mini_unref, "gst_mini_object_unref") &&
             R(object_unref, "gst_object_unref") && R(buffer_new_and_alloc, "gst_buffer_new_and_alloc") &&
             R(src_push, "gst_app_src_push_buffer") && R(sink_set_callbacks, "gst_app_sink_set_callbacks") &&
             R(sink_pull, "gst_app_sink_pull_buffer") && R(error_free, "g_error_free") &&
             R(static_pad, "gst_element_get_static_pad") && R(add_probe, "gst_pad_add_buffer_probe");
#undef R
    g_gst = ok ? 1 : -1;
    return ok;
}

/* g_mx held: the verdict (once per process); every later session of the process advertises PCM only */
static void verdict_locked(const char *verdict, const char *why, unsigned wu, unsigned long long wo, long long now)
{
    if (C.verdict[0] != '-') return;
    C.verdict = verdict;
    C.verdict_why = why;
    C.verdict_ms = now ? now : mono_ms();
    S.win_units = wu;
    S.win_out = wo;
    g_advert_req = WAA_ADVERT_PCM;
    if (waa_aap_exe()) g_advert = waa_advert(WAA_ADVERT_PCM);
    g_dirty = 1;
    publish_locked();
}

static int rescue_cb(void *a, void *b, void *c) { (void)a; (void)b; (void)c; return 0; }
/* The rescue PCM player of the session (built once, with the AAC player's device), played and, when the AAC player
 * had been activated already, activated: its start (inside the stock init) put it in the 0xa03 slot, so the audio
 * manager's next activation reaches it too. Not under g_mx (the stock init and play take their own locks). 0 ready. */
static int rescue_live(void)
{
    pthread_mutex_lock(&g_mx);
    void *aac = M.aac, *pcm = M.pcm[0];
    int live = M.live;
    pthread_mutex_unlock(&g_mx);
    if (live && pcm) return 0;
    if (!pcm) {
        const uint32_t *c = player_cfg(aac);
        if (!l_init || !c) return -1;
        struct player_cfg cfg = {2, 48000, 16, 3, MEDIA, ""};
        memcpy(cfg.device, (const char *)(c + 5), sizeof cfg.device - 1); /* the AAC player's ALSA device */
        void *out[2] = {0, 0};
        pthread_mutex_lock(&g_mx);
        M.cfg = cfg; /* the stock player keeps a pointer to its block: ours lives as long as M */
        g_rescue_thread = pthread_self();
        g_rescue_building = 1;
        pthread_mutex_unlock(&g_mx);
        int r = l_init(out, (void *)rescue_cb, &M.cfg, 0);
        pthread_mutex_lock(&g_mx);
        g_rescue_building = 0;
        if (!r && out[0]) { M.pcm[0] = pcm = out[0]; M.pcm[1] = out[1]; }
        pthread_mutex_unlock(&g_mx);
        if (r || !out[0]) return -1;
    }
    if (gst_media_audio_player_play(pcm, (int)(intptr_t)M.pcm[1], 0, 0)) return -1; /* our hook: the slot repair */
    if (g_slot.player && aac && ((const volatile uint8_t *)aac)[ACTIVATED] && !((const volatile uint8_t *)pcm)[ACTIVATED])
        n_active(MEDIA, 1); /* the AAC player was activated before the rescue player existed: activate it */
    pthread_mutex_lock(&g_mx);
    M.live = 1;
    pthread_mutex_unlock(&g_mx);
    return 0;
}
/* PCM bytes into the rescue player. The stock push answers 0 (taken) or -2: not taken now, kept with the newest 50
 * buffers of the stream for later, after sleeping 200 ms (the first time) or 40 ms on the calling thread
 * (libaap_adplayer.so push_buffer 0x3e18). Taken and refused are only counted: a refusal is no fault by itself. */
static int rescue_push(const uint8_t *d, size_t n)
{
    pthread_mutex_lock(&g_mx);
    void *pcm = M.pcm[0];
    int hp = (int)(intptr_t)M.pcm[1];
    pthread_mutex_unlock(&g_mx);
    if (!pcm) return -2;
#if WAA_REFUSE_AFTER /* the gates' fault build: from the n-th push of a Start on, refused as by the stock push */
    pthread_mutex_lock(&g_mx);
    int refuse = ++S.start_pushes > WAA_REFUSE_AFTER;
    pthread_mutex_unlock(&g_mx);
    int r = refuse ? (usleep(40000), -2) : n_push(pcm, hp, d, n, 0, 0);
#else
    int r = n_push(pcm, hp, d, n, 0, 0);
#endif
    int e = errno;
    pthread_mutex_lock(&g_mx);
    if (r) S.resc_wait++, C.own_wait++, S.st.wait++;
    else S.resc_ok++;
    count_locked(&C.rescued, 0); /* published at most ~1/s */
    pthread_mutex_unlock(&g_mx);
    errno = e;
    return r;
}

/* g_mx held: 1 when the rescue player's activation byte (the audio manager's AudioActive) is set, read where PCM is
 * handed to it (own_buffer, pcm_into_aac); the first time in a Start it is seen set gives that Start's act_ms (an upper
 * bound: seen at the next buffer) and may raise the session's act_max */
static int act_locked(long long now)
{
    int act = M.pcm[0] && ((const volatile uint8_t *)M.pcm[0])[ACTIVATED];
    if (act && S.st.act_ms < 0 && S.st.play_ms) {
        S.st.act_ms = now - S.st.play_ms;
        if (S.st.act_ms > S.act_max) S.act_max = S.st.act_ms;
        g_dirty = 1;
    }
    return act;
}
/* g_mx held: the CPU the own streaming thread used since the last sample (a pooled thread: deltas only) */
static void cpu_locked(void)
{
    long long c = waa_thread_cpu_us();
    if (M.cpu_at && c > M.cpu_at) S.cpu_us += (unsigned long long)(c - M.cpu_at);
    M.cpu_at = c;
}

/* ---- the playout cushion (README "Playout cushion") ------------------------------------------------------------------
 * The decoded units of a Start wait in a preallocated FIFO (own_buffer puts them in); one feeder thread hands them to the
 * rescue player, paced by the frames the media device accepted (the snd_pcm_writei hook only adds them up, atomically:
 * g_dev_frames), so the stock chain holds about CU_D0 units and the rest of the reserve stays here, where a Stop drops it
 * at once and the cap bounds the delay. States of a Start: COLLECT (units collect until the rescue player is activated
 * and CU_START units wait, or CU_START_MS after the activation), RUN (fed), EMPTY (the device ran dry: resume at
 * the first new unit), DIRECT (no device clock, or no feeder thread: today's direct
 * push, the FIFO handed over first, in order; a clock that returns can pace the same Start again). IDLE between Starts.
 * Locks, in this order only: g_stop_mx, g_feed_mx (held by the feeder across a hand-off, by a flush to exclude it),
 * g_mx, g_cu_mx (the FIFO and the cushion's state: a leaf, nothing is taken while it is held). */
enum { CU_IDLE, CU_COLLECT, CU_RUN, CU_EMPTY, CU_DIRECT };
enum { CU_FEEDER, CU_ASSIST_LATE, CU_ASSIST_REFILL };
static pthread_mutex_t g_feed_mx = PTHREAD_MUTEX_INITIALIZER, g_cu_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cu_cv;
static unsigned long long g_dev_frames; /* frames the media device accepted (snd_pcm_writei hook, atomic) */
static unsigned long g_zrun;            /* frames of the media device's open all-zero run (its hook; a Start clears it) */
static int g_cu_thread;                 /* g_cu_mx: 1 the feeder runs, -1 it could not be started */

static struct {
    uint8_t q[CU_CAP][UNIT_PCM];  /* the FIFO: decoded units (at most UNIT_PCM bytes each) */
    unsigned len[CU_CAP];
    uint8_t nz[CU_CAP];           /* the unit has a non-zero sample (own_nz at its hand-off) */
    unsigned head, n, preactive, clean_floor, repay;
    unsigned retry_head, retry_n, retry_frames, retry[HOLD]; /* stock's retained, as yet unaccepted buffers */
    unsigned xrun;
    unsigned long long aac_frames;
    long long aac0_ms, aac_ms, rate_ms, tick_ms, due_ms;
    long long rate_best, rate_mark, rate_origin, rate_at, rate_step_ms, splice_ms, splice_interval;
    int trend;                    /* signed count of distinct steps, saturated at three */
    unsigned paid;                /* single-unit corrections on the current slope */
    long long deficit, drift_base;
    long long ring_full_ms, start_reserve, reserve_from, reserve_floor;
    unsigned drift_trims;        /* excludes losses at the FIFO ceiling */
    int start_refused, cold_direct, uneven_start, standing_paid;
    int state, waiting, kick;       /* waiting: the feeder sleeps until a unit comes; kick: wake it now */
    long long act_ms, last_in, rep_ms, prime_ms; /* activation, newest PCM, last repeat and paced priming hand-off */
    long long dev_ms;               /* the device's counter last advanced (from the first hand-off) */
    unsigned long long dev0, dev_last, sil_run; /* device frames at the first hand-off / last tick; silent ones */
    long long down;                 /* frames handed and not yet taken by the device (estimate, never below 0) */
    int xf;                         /* the next unit handed is crossfaded from xf_buf (what the last one led into) */
    int16_t xf_buf[CU_XF * 2];
    uint8_t last[UNIT_PCM];         /* the last unit handed (a repeat hands it again) */
    unsigned last_len;
    unsigned drops;                 /* the session's units dropped (own_skip) */
    long long clean_ms, wide_at, above_ms; /* last gap or underrun; WIDE entered; FIFO last began staying above its target */
    struct cu_stat st;              /* this Start's */
} CU;
#ifdef WAA_CU_TRACE /* the gates' trace build only (make CU_TRACE=1): one line per tick, hand-off and put, appended to
                     * the file $WAA_CU_TRACE (g_cu_mx held: one write each, in order) */
static void cu_trace(char kind, long long now, long long a, long long b, long long c, long long d, long long e)
{
    static int fd = -2;
    if (fd == -2) {
        const char *p = getenv("WAA_CU_TRACE");
        fd = p && *p ? open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;
    }
    if (fd < 0) return;
    char l[160];
    int n = snprintf(l, sizeof l, "%c %lld %lld %lld %lld %lld %lld\n", kind, now, a, b, c, d, e);
    if (n > 0 && write(fd, l, (size_t)n) < 0) { /* best effort */ }
}
#define CU_TRACE(...) cu_trace(__VA_ARGS__)
#else
#define CU_TRACE(...) do { } while (0)
#endif

/* g_mx held (g_cu_mx is taken inside it only): the latest Start's cushion and the session's drops at the cap */
static void cu_snapshot(struct cu_stat *st, unsigned *drops)
{
    long long now = mono_ms();
    pthread_mutex_lock(&g_cu_mx);
    *st = CU.st;
    if (st->mode && CU.wide_at) st->wide_ms += now - CU.wide_at; /* the open stretch (closed at a Stop) */
    *drops = CU.drops;
    pthread_mutex_unlock(&g_cu_mx);
}
/* g_cu_mx held: a real gap (an arrival gap of CU_GAP_MS or more while fed, or the device ran dry): WIDE, its clean
 * time from now (a gap while shrinking returns to plain WIDE) */
static void cu_gap_locked(long long now)
{
    CU.clean_ms = now;
    CU.above_ms = 0;
    CU.repay = CU.standing_paid = 0;
    CU.reserve_from = 0;
    CU.rep_ms = now; /* the first unit after a gap can arrive ahead of the decoder's catch-up burst */
    CU.rate_ms = 0;
    CU.deficit = 0;
    if (!CU.st.mode) CU.st.wide++, CU.wide_at = now;
    CU.st.mode = 1;
}
static long long cu_aac_balance_locked(void)
{
    return (long long)CU.aac_frames - (CU.aac_ms - CU.aac0_ms) * 48;
}

/* Compare ingress with the device itself. A delayed burst can move the
 * phase by several units in one step. Require three distinct falls in the
 * least-late phase before treating it as a running rate difference. */
static void cu_rate_locked(long long now)
{
    const long long unit = UNIT_PCM / 4;
    long long phase = (long long)CU.aac_frames -
                      (long long)(__sync_fetch_and_add(&g_dev_frames, 0) - CU.dev0);
    if (!CU.rate_ms) {
        CU.rate_ms = CU.rate_at = CU.rate_step_ms = now;
        CU.rate_best = CU.rate_mark = CU.rate_origin = phase;
        CU.trend = CU.paid = CU.splice_interval = 0;
    }
    if (phase > CU.rate_best) CU.rate_best = phase;
    if (now - CU.rate_ms >= CU_RATE_MS) {
        long long step = CU.rate_best - CU.rate_mark;
        if (llabs(step) >= unit / 4) {
            int sign = step > 0 ? 1 : -1;
            if (sign * CU.trend <= 0) {
                /* Discard the first step: a changed transport offset may
                 * be many units, even though the rates still agree. */
                CU.trend = 0;
                CU.rate_origin = CU.rate_best;
                CU.rate_at = now;
                CU.paid = 0;
            }
            if (sign * CU.trend < 3) CU.trend += sign;
            CU.rate_mark = CU.rate_best;
            CU.rate_step_ms = now;
        }
        long long change = CU.rate_best - CU.rate_origin;
        CU.splice_interval = (now - CU.rate_at) * unit / (llabs(change) + unit / 2);
        if (CU.splice_interval < CU_REP_MS) CU.splice_interval = CU_REP_MS;
        int recent = now - CU.rate_step_ms <= CU_RATE_MS + CU.splice_interval / 2;
        CU.deficit = CU.trend == -3 && recent ? -change - (long long)CU.paid * unit : 0;
        CU.rate_best = phase;
        CU.rate_ms = now;
    }
    long long live = CU.rate_origin - phase - (long long)CU.paid * unit;
    if (CU.deficit > live) CU.deficit = live;
}
static void cu_arrival(long long now, long long interval)
{
    pthread_mutex_lock(&g_cu_mx);
    int clocked = (CU.state == CU_RUN || CU.state == CU_EMPTY) && CU.dev_last != CU.dev0;
    if (clocked && now - CU.act_ms >= CU_FLOOR_FROM_MS && now - CU.act_ms < CU_FLOOR_END_MS &&
        (interval < 20 || interval > 23 || now - CU.last_in > CU_LIVE_MS))
        CU.uneven_start = 1;
    if (interval >= CU_GAP_MS && clocked) cu_gap_locked(now);
    /* The first isolated AAC buffer can precede paced ingress. Later gaps
     * keep their elapsed time so their catch-up is not counted as new audio. */
    if (!CU.aac0_ms || (!CU.aac_frames && CU.state == CU_COLLECT && interval >= CU_GAP_MS))
        CU.aac0_ms = now;
    else
        CU.aac_frames += UNIT_PCM / 4;
    if (interval >= CU_GAP_MS || !clocked) CU.rate_ms = CU.deficit = 0;
    CU.aac_ms = now;
    if (clocked) cu_rate_locked(now);
    pthread_mutex_unlock(&g_cu_mx);
}
/* g_cu_mx held. During WIDE recovery, reserve moved into stock still counts.
 * TIGHT uses the FIFO floor: the stock write phase can put it a unit ahead. */
static long long cu_reserve_locked(void)
{
    const unsigned unit = UNIT_PCM / 4;
    long long extra = CU.down - CU_D0 * unit;
    return CU.n * unit + (CU.st.mode ? extra : 0);
}
/* A steady paced Start can play below twelve. Keep its measured floor within
 * a unit when working off a backlog. An irregular Start uses the fixed target. */
static unsigned cu_target_locked(void)
{
    if ((CU.st.mode || (CU.trend == 3 && CU.splice_interval >= CU_SLOW_SPLICE_MS)) &&
        !CU.uneven_start && CU.clean_floor >= CU_LOW && CU.clean_floor < CU_TIGHT)
        return CU.clean_floor + (CU.st.mode != 0);
    return CU_TIGHT;
}
static void cu_level_locked(long long now)
{
    if (CU.state != CU_RUN && CU.state != CU_EMPTY) return;
    if (!CU.st.mode && CU.dev_last != CU.dev0 && now - CU.act_ms >= CU_FLOOR_FROM_MS &&
        now - CU.act_ms < CU_FLOOR_END_MS && now - CU.last_in <= CU_LIVE_MS &&
        now - CU.aac_ms <= CU_LIVE_MS &&
        CU.n < CU.clean_floor)
        CU.clean_floor = CU.n;
    if (cu_reserve_locked() <= cu_target_locked() * (UNIT_PCM / 4)) {
        CU.above_ms = 0;
        /* During a gap the FIFO can pass the target on its way to empty.
         * Keep shrinking open until live ingress confirms the lower level. */
        if (CU.st.mode == 2 && now - CU.aac_ms <= CU_LIVE_MS) {
            CU.st.wide_ms += now - CU.wide_at;
            CU.st.mode = 0;
            CU.drift_base = cu_aac_balance_locked();
            CU.drift_trims = 0;
            CU.rate_ms = CU.deficit = 0;
        }
    }
    if ((long long)CU.n > CU.st.max) CU.st.max = CU.n;
    if (CU.st.min < 0 || (long long)CU.n < CU.st.min) CU.st.min = CU.n;
}
/* g_cu_mx held: drop the oldest units down to `keep`. While the device plays what was handed, the next unit handed is
 * crossfaded from the tail of the last hand-off */
static void cu_trim_locked(unsigned keep, unsigned *count, long long now)
{
    while (CU.n > keep) {
        unsigned h = CU.head;
        if (CU.state == CU_RUN && CU.last_len && !CU.xf) {
            unsigned n = CU.last_len < sizeof CU.xf_buf ? CU.last_len : sizeof CU.xf_buf;
            memset(CU.xf_buf, 0, sizeof CU.xf_buf);
            memcpy(CU.xf_buf, CU.last + CU.last_len - n, n);
            CU.xf = 1;
        }
        CU.head = (h + 1) % CU_CAP;
        CU.n--;
        (*count)++;
        CU.drops++;
    }
    cu_level_locked(now);
}
/* out[0..CU_XF) from `from` into out (S16 stereo, linear) */
static void cu_fade(uint8_t *out, unsigned len, const int16_t *from)
{
    unsigned frames = len / 4 < CU_XF ? len / 4 : CU_XF;
    for (unsigned i = 0; i < frames * 2; i++) {
        int16_t v;
        memcpy(&v, out + 2 * i, 2);
        int w = (int)(i / 2);
        v = (int16_t)((from[i] * (CU_XF - w) + v * w) / CU_XF);
        memcpy(out + 2 * i, &v, 2);
    }
}
/* Shorten a decoded stereo unit in place, retaining its first and last
 * frames. Only standing-delay recovery pays this cost. A full unit of
 * delay is repaid in small pieces while every unit is still handed on. */
static unsigned cu_repay_locked(uint8_t *out, unsigned len)
{
    if (!CU.repay || len != UNIT_PCM) return len;
    unsigned cut = CU.repay < 16 ? CU.repay : 16;
    const unsigned frames = UNIT_PCM / 4, count = frames - cut;
    unsigned step = ((frames - 1) << 16) / (count - 1);
    for (unsigned i = 1, pos = step; i < count - 1; i++, pos += step) {
        unsigned src = pos >> 16, frac = (pos >> 8) & 255;
        int16_t a[2], b[2];
        memcpy(a, out + 4 * src, 4);
        memcpy(b, out + 4 * (src + 1), 4);
        for (unsigned ch = 0; ch < 2; ch++)
            a[ch] = (int16_t)((a[ch] * (256 - (int)frac) + b[ch] * (int)frac) / 256);
        memcpy(out + 4 * i, a, 4);
    }
    memcpy(out + 4 * (count - 1), out + len - 4, 4);
    CU.repay -= cut;
    return count * 4;
}
/* A slow clock splice should remain isolated even when a device period
 * makes the most recent estimate temporarily too short. */
static int cu_splice_due_locked(long long now)
{
    long long interval = CU.splice_interval;
    return now - CU.splice_ms >= interval - interval / (interval >= CU_SLOW_SPLICE_MS ? 8 : 4);
}
/* g_cu_mx held: the next unit to hand now into out (its length, 0 none), nz: it has sound. Decides the state. */
static unsigned cu_next_locked(uint8_t *out, long long now, int assist, int *nz)
{
    if (!CU.n) return 0;
    if (CU.state == CU_COLLECT) {
        if (!CU.act_ms || (CU.n < CU_START && now - CU.act_ms < CU_START_MS)) return 0;
        CU.state = CU_RUN;
        CU.rep_ms = CU.dev_ms = now; /* priming the stock chain can empty the FIFO during the first second */
        CU.st.pre = now - CU.act_ms;
        CU.st.lvl = CU.n; /* at least CU_START: the count began the feeding; fewer: CU_START_MS did (README "Start") */
        if (CU.preactive > CU_TIGHT) { /* only units already waiting when activation was seen */
            cu_trim_locked(CU.n - (CU.preactive - CU_TIGHT), &CU.st.sdrop, now);
            memset(CU.xf_buf, 0, sizeof CU.xf_buf); /* the first unit kept fades in from silence */
            CU.xf = 1;
        }
        cu_level_locked(now);
    }
    if (CU.state == CU_EMPTY) {
        CU.state = CU_RUN;
        CU.rep_ms = now;
        memset(CU.xf_buf, 0, sizeof CU.xf_buf);
        CU.xf = 1;
    }
    int clocked = CU.dev_last != CU.dev0;
    /* Only a moving clock can justify forwarding the local reserve. A
     * stopped clock needs enough for priming and then the usual fallback. */
    unsigned limit = !clocked || now - CU.dev_ms >= CU_CLOCK_GRACE_MS ? CU_PRIME : assist ? CU_CAP : CU_D0;
    if (CU.state == CU_RUN && CU.down > (limit - 1) * (UNIT_PCM / 4)) return 0;
    unsigned h = CU.head, len;
    unsigned low = CU.splice_interval >= CU_SLOW_SPLICE_MS ? CU_TIGHT : CU_LOW;
    if (CU.state == CU_RUN && CU.deficit >= (low == CU_LOW ? 2 : 1) * (UNIT_PCM / 4) && CU.n <= low && CU.last_len &&
        (low != CU_LOW || CU.down <= CU_LOW * (UNIT_PCM / 4) ||
         CU.rate_origin - CU.rate_mark >= CU_GAP_MS * 48) && cu_splice_due_locked(now) &&
        now - CU.last_in <= CU_LIVE_MS && now - CU.rep_ms >= CU_REP_MS) {
        /* the phone's clock is slower than the device's: the last unit again, faded in from what it led into */
        len = CU.last_len;
        memcpy(out, CU.last, len);
        int16_t from[CU_XF * 2];
        memset(from, 0, sizeof from);
        if (CU.xf) memcpy(from, CU.xf_buf, sizeof from);
        else memcpy(from, CU.q[h], CU.len[h] < sizeof from ? CU.len[h] : sizeof from);
        cu_fade(out, len, from);
        unsigned i = 0;
        while (i < len && !out[i]) i++;
        *nz = i < len;
        CU.st.rep++;
        CU.rep_ms = now;
        CU.deficit -= len / 4;
        CU.paid++;
        CU.splice_ms = now;
    } else {
        len = CU.len[h];
        memcpy(out, CU.q[h], len);
        *nz = CU.nz[h];
        CU.head = (h + 1) % CU_CAP;
        CU.n--;
        if (CU.xf && CU.state == CU_RUN) cu_fade(out, len, CU.xf_buf);
        CU.xf = 0;
        len = cu_repay_locked(out, len);
        memcpy(CU.last, out, len);
        CU.last_len = len;
        cu_level_locked(now);
    }
    return len;
}
/* A refusal adds to the stock player's bounded retry list. A successful push drains
 * that list before accepting the new buffer. Only then can its frames be downstream. */
static void cu_pushed_locked(unsigned frames, int result)
{
    if (CU.state == CU_IDLE) return;
    if (result) {
        if (result != -2) return;
        CU.start_refused = 1;
        if (CU.retry_n == HOLD) {
            CU.retry_frames -= CU.retry[CU.retry_head];
            CU.retry_head = (CU.retry_head + 1) % HOLD;
            CU.retry_n--;
        }
        CU.retry[(CU.retry_head + CU.retry_n++) % HOLD] = frames;
        CU.retry_frames += frames;
        CU.last_len = 0;
        return;
    }
    if (CU.retry_n && !CU.cold_direct && CU.state == CU_DIRECT && (CU.st.fb == 1 || CU.st.fb == 3)) {
        /* Stock can take data again. The retry list can already fill its ring.
         * Pace the remaining FIFO while giving a fresh priming interval to the clock. */
        CU.state = CU_RUN;
        CU.dev_ms = mono_ms();
    }
    CU.down += frames + CU.retry_frames;
    if (!CU.ring_full_ms && CU.dev_last == CU.dev0 && CU.down >= CU_STOCK_RING_FRAMES)
        CU.ring_full_ms = mono_ms();
    CU.retry_n = CU.retry_head = CU.retry_frames = 0;
    if (CU.sil_run && CU.state == CU_RUN) CU.st.sil++, CU.st.sil_frames += CU.sil_run;
    CU.sil_run = 0;
}
/* On the first device advance, estimate the reserve of a paced Start.
 * Five unit intervals prime the FIFO and nine more fill the 200 ms stock
 * ring. Allow half a tick for the feeder phase. Observing a write late
 * adds both elapsed time and accepted frames, which cancel each other. */
static void cu_measure_start_locked(unsigned long long accepted, long long now)
{
    if (!accepted || CU.start_reserve || !CU.ring_full_ms) return;
    const unsigned unit = UNIT_PCM / 4;
    long long target = (CU_START - 1 + (CU_STOCK_RING_FRAMES - 1) / unit) * unit + unit / 2 +
                       (now - CU.ring_full_ms) * 48 - (long long)accepted;
    /* Leave half a unit for the phase between a feeder tick and ingress. */
    long long maximum = (CU_TIGHT + CU_D0) * unit - unit / 2;
    if (target < CU_D0 * unit) target = CU_D0 * unit;
    CU.start_reserve = target > maximum ? maximum : target;
}
/* g_cu_mx held: one tick's bookkeeping before any hand-off: what the device took since the last tick, the no-clock
 * fallback, the cap */
static void cu_account_locked(unsigned long long dev, long long now)
{
    if (CU.state == CU_DIRECT && (CU.st.fb == 1 || CU.st.fb == 3) && dev != CU.dev_last) {
        CU.state = CU_RUN;
        CU.last_len = 0; /* direct pushes were newer than the feeder's last repeat candidate */
        CU.rep_ms = now;
        if (CU.st.fb == 3) cu_gap_locked(now);
    }
    if (CU.state == CU_RUN || CU.state == CU_EMPTY) {
        unsigned xrun = __sync_fetch_and_add(&S.xrun, 0);
        if (xrun != CU.xrun) CU.xrun = xrun, cu_gap_locked(now);
        unsigned long long c = dev - CU.dev_last;
        int had_clock = CU.dev_last != CU.dev0;
        cu_measure_start_locked(dev - CU.dev0, now);
        CU.dev_last = dev;
        if ((long long)c > CU.down) CU.sil_run += c - (unsigned long long)CU.down, CU.down = 0;
        else CU.down -= (long long)c;
        if (c) {
            /* A late feeder can first see the final write before the
             * clock stopped. One unit across two grace periods is
             * enough to refill the ring at this service. */
            int stopped = had_clock && c <= UNIT_PCM / 4 && now - CU.dev_ms >= 2 * CU_CLOCK_GRACE_MS;
            CU.dev_ms = stopped ? now - CU_CLOCK_GRACE_MS : now;
        }
        /* no clock: fed and the device took nothing for CU_NOCLOCK_MS (1); or it took frames and then stopped while
         * units wait (3: a sink that stopped and starts again only on a full ring would wait for good) */
        if (now - CU.dev_ms >= CU_NOCLOCK_MS && (dev == CU.dev0 || CU.n)) {
            CU.state = CU_DIRECT;
            CU.st.fb = dev == CU.dev0 ? 1 : 3;
            if (CU.st.fb == 3) cu_gap_locked(now);
            CU.above_ms = 0;
            return;
        }
        if (CU.state == CU_RUN && !CU.down && CU.sil_run) CU.state = CU_EMPTY, CU.xf = 0, cu_gap_locked(now); /* dry */
        if (CU.state == CU_RUN) CU.st.dsum += (unsigned long long)CU.n * (UNIT_PCM / 4) + (unsigned long long)CU.down,
                                CU.st.dn++;
    }
    if (CU.state != CU_RUN || dev == CU.dev0) return;
    /* Initial stock-ring fill can raise the FIFO while the decoder is still settling. */
    if (!CU.st.mode && now - CU.act_ms < 2 * CU_SHRINK_MS) return;
    if (CU.st.mode == 1) {
        if (now - CU.clean_ms < CU_CLEAN_MS) return;
        CU.st.mode = 2;
    }
    const unsigned unit = UNIT_PCM / 4;
    long long reserve = cu_reserve_locked();
    unsigned target = cu_target_locked();
    /* After pacing settles, measure FIFO and stock together across a
     * full shrink window. A write can move a unit from one to the other.
     * Pay a standing debt once; a new gap starts a new observation. */
    int regular = !CU.uneven_start && !CU.st.wide && !CU.st.fb;
    if (!CU.st.mode && !CU.standing_paid && CU.start_reserve && (!regular || !CU.st.sdrop) &&
        now - CU.act_ms >= CU_STANDING_MS && now - CU.clean_ms >= CU_STANDING_MS) {
        long long total = CU.n * (long long)unit + CU.down;
        if (!CU.reserve_from || total < CU.reserve_floor) CU.reserve_floor = total;
        if (!CU.reserve_from) CU.reserve_from = now;
        if (now - CU.reserve_from >= CU_SHRINK_MS) {
            long long debt = CU.reserve_floor - CU.start_reserve;
            if (debt > 0) CU.repay = regular ? (unsigned)((debt + unit / 2) / unit) * unit : (unsigned)debt;
            CU.standing_paid = 1;
        }
    }
    if (reserve <= target * unit) {
        cu_level_locked(now);
    } else if (!CU.above_ms) {
        CU.above_ms = now;
    } else if (CU.n && now - CU.above_ms >= CU_SHRINK_MS) {
        long long surplus = cu_aac_balance_locked() - CU.drift_base - (long long)CU.drift_trims * unit;
        long long relative = CU.rate_mark - CU.rate_origin - CU.paid * (long long)unit;
        if (CU.st.mode || surplus >= CU_GAP_MS * 48 ||
            (CU.trend == 3 && CU.splice_interval >= CU_SLOW_SPLICE_MS && now - CU.rate_at >= CU_SLOW_SPLICE_MS &&
             now - CU.rate_step_ms <= CU_RATE_MS + CU.splice_interval / 2 && relative >= (long long)unit / 2)) {
            if (!CU.st.mode && !cu_splice_due_locked(now)) return;
            if (CU.st.mode) cu_trim_locked(CU.n - 1, &CU.st.kdrop, now);
            else {
                CU.drift_trims++;
                if (CU.trend > 0) CU.paid++;
                CU.splice_ms = now;
                cu_trim_locked(CU.n - 1, &CU.st.drop, now);
            }
            CU.above_ms = cu_reserve_locked() > target * unit ? now : 0;
        }
    }
}
/* the feeder's hand-off of one unit (g_feed_mx held, nothing else) */
static int cu_hand(const uint8_t *d, unsigned len, int nz)
{
    pthread_mutex_lock(&g_mx);
    if (nz && S.act) S.nz_act += len; /* rule (a): sound handed over since the activation */
    pthread_mutex_unlock(&g_mx);
    return rescue_push(d, len);
}
static int cu_paced_prime_locked(void)
{
    return CU.state == CU_RUN && CU.dev_last == CU.dev0 && CU.st.lvl <= CU_TIGHT;
}
/* one tick of the feeder: hand what is due (g_feed_mx across it, so a flush never runs beside a hand-off) */
static void cu_service(uint8_t *buf, int assist)
{
    if (assist) {
        if (pthread_mutex_trylock(&g_feed_mx)) return;
    } else pthread_mutex_lock(&g_feed_mx);
    long long c0 = assist ? 0 : waa_thread_cpu_us();
    pthread_mutex_lock(&g_mx);
    int act = M.pcm[0] && ((const volatile uint8_t *)M.pcm[0])[ACTIVATED];
    pthread_mutex_unlock(&g_mx);
    long long now = mono_ms();
    pthread_mutex_lock(&g_cu_mx);
    unsigned long long dev = __sync_fetch_and_add(&g_dev_frames, 0);
    if (!assist) CU.tick_ms = now;
    if (CU.state == CU_COLLECT && CU.act_ms == 0 && act) CU.act_ms = now, CU.preactive = CU.n;
    if (CU.state == CU_COLLECT) CU.dev_last = CU.dev0 = dev;
    cu_account_locked(dev, now);
    CU_TRACE('T', now, (long long)dev, CU.state, CU.n, CU.down, (long long)CU.sil_run);
    for (;;) {
        int paced = cu_paced_prime_locked() && (assist != CU_ASSIST_LATE || !CU.start_refused);
        /* The decoder and feeder can see the same tick. The next full
         * period is eligible at either rounding of the millisecond clock. */
        if (paced && CU.prime_ms && now - CU.prime_ms < CU_TICK_US / 1000) break;
        int nz = 0;
        unsigned len = cu_next_locked(buf, now, assist == CU_ASSIST_LATE, &nz);
        if (!len) break;
        CU_TRACE('H', now, len, CU.state, CU.n, CU.st.rep, CU.act_ms);
        pthread_mutex_unlock(&g_cu_mx);
        int result = cu_hand(buf, len, nz);
        pthread_mutex_lock(&g_cu_mx);
        cu_pushed_locked(len / 4, result);
        if (CU.state == CU_DIRECT && (CU.st.fb == 1 || CU.st.fb == 3)) {
            dev = __sync_fetch_and_add(&g_dev_frames, 0);
            if (dev != CU.dev_last) cu_account_locked(dev, mono_ms());
        }
        /* Keep the reserve of a paced Start. After a stock refusal, a late
         * decoder may have the last callback that can finish the prime. */
        if (result) {
            if (result == -2 && CU.state == CU_RUN && CU.dev_last != CU.dev0 &&
                now - CU.dev_ms >= CU_CLOCK_GRACE_MS) {
                CU.state = CU_DIRECT;
                CU.st.fb = 3;
                cu_gap_locked(now);
            }
            break; /* Stop can run between refusals, each of which can sleep 40 ms */
        }
        if (cu_paced_prime_locked() && (assist != CU_ASSIST_LATE || !CU.start_refused)) {
            CU.prime_ms = now;
            break;
        }
    }
    pthread_mutex_unlock(&g_cu_mx);
    if (c0) {
        long long c1 = waa_thread_cpu_us();
        pthread_mutex_lock(&g_mx);
        S.cpu_us += (unsigned long long)(c1 > c0 ? c1 - c0 : 0);
        pthread_mutex_unlock(&g_mx);
    }
    pthread_mutex_unlock(&g_feed_mx);
}
static void cu_tick(uint8_t *buf)
{
    cu_service(buf, CU_FEEDER);
}
/* the feeder: sleeps while the FIFO is empty (or between Starts), else ticks every CU_TICK_US */
static void *cu_main(void *arg)
{
    (void)arg;
    char sched[24];
    unsigned aff;
    waa_own_sched(sched, sizeof sched, &aff);
    static uint8_t buf[UNIT_PCM];
    struct timespec next;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &next);
    pthread_mutex_lock(&g_cu_mx);
    for (;;) {
        if (CU.state == CU_IDLE || !CU.n) {
            CU.waiting = 1;
            pthread_cond_wait(&g_cu_cv, &g_cu_mx);
            CU.waiting = 0;
            syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &next); /* a new unit: a tick now */
        } else {
            struct timespec t;
            syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
            while (!CU.kick && (t.tv_sec < next.tv_sec || (t.tv_sec == next.tv_sec && t.tv_nsec < next.tv_nsec))) {
                pthread_cond_timedwait(&g_cu_cv, &g_cu_mx, &next);
                syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
            }
            CU.kick = 0;
            next.tv_nsec += CU_TICK_US * 1000L;
            if (next.tv_nsec >= 1000000000L) next.tv_sec++, next.tv_nsec -= 1000000000L;
            if (next.tv_sec < t.tv_sec || (next.tv_sec == t.tv_sec && next.tv_nsec < t.tv_nsec)) next = t; /* late */
        }
        if (CU.state == CU_IDLE || !CU.n) continue;
        CU.due_ms = (long long)next.tv_sec * 1000 + (next.tv_nsec + 999999) / 1000000;
        pthread_mutex_unlock(&g_cu_mx);
        cu_tick(buf);
        pthread_mutex_lock(&g_cu_mx);
    }
    return 0;
}
/* g_cu_mx held: the feeder, started once (SCHED_OTHER whatever thread asks, every signal blocked); 0 it runs */
static int cu_thread_locked(void)
{
#ifdef WAA_NO_CUSHION /* the gates' build of today's direct push: the feeder never starts (fallback 2) */
    return -1;
#endif
    if (g_cu_thread) return g_cu_thread > 0 ? 0 : -1;
    g_cu_thread = -1;
    pthread_condattr_t ca;
    if (pthread_condattr_init(&ca) || pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) || pthread_cond_init(&g_cu_cv, &ca))
        return -1;
    pthread_condattr_destroy(&ca);
    pthread_attr_t a;
    if (pthread_attr_init(&a)) return -1;
    struct sched_param sp = {0};
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 256 * 1024);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_OTHER);
    pthread_attr_setschedparam(&a, &sp);
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    pthread_t t;
    int r = pthread_create(&t, &a, cu_main, 0);
    if (r) { /* the explicit scheduling refused: inherited */
        pthread_attr_setinheritsched(&a, PTHREAD_INHERIT_SCHED);
        r = pthread_create(&t, &a, cu_main, 0);
    }
    pthread_sigmask(SIG_SETMASK, &old, 0);
    pthread_attr_destroy(&a);
    if (!r) g_cu_thread = 1;
    return r ? -1 : 0;
}
/* The FIFO emptied and the cushion set to `state` (IDLE at a Stop, a deinit, a retired session; COLLECT at a Start:
 * its statistics begin). Latch the finishing Start while marking IDLE and discarding the queue, before
 * waiting on g_feed_mx. Only the hand-off already in progress can delay the flush. g_mx NOT held. */
static void cu_flush_snapshot(int state, struct cu_stat *finished)
{
    pthread_mutex_lock(&g_cu_mx);
    if (CU.st.mode && CU.wide_at) CU.st.wide_ms += mono_ms() - CU.wide_at;
    CU.wide_at = 0;
    if (finished) *finished = CU.st;
    CU.state = CU_IDLE;
    CU.head = CU.n = 0;
    pthread_mutex_unlock(&g_cu_mx);

    pthread_mutex_lock(&g_feed_mx);
    pthread_mutex_lock(&g_cu_mx);
    CU.xf = 0, CU.last_len = 0, CU.down = 0, CU.sil_run = 0;
    CU.act_ms = CU.last_in = CU.rep_ms = CU.tick_ms = CU.due_ms = 0;
    CU.clean_floor = CU_TIGHT;
    CU.repay = CU.standing_paid = 0;
    CU.reserve_from = 0;
    CU.ring_full_ms = CU.start_reserve = 0;
    CU.prime_ms = CU.splice_ms = CU.splice_interval = 0;
    CU.preactive = CU.retry_n = CU.retry_head = CU.retry_frames = 0;
    CU.start_refused = CU.cold_direct = CU.uneven_start = 0;
    CU.aac0_ms = CU.aac_ms = CU.rate_ms = CU.deficit = CU.drift_base = 0;
    CU.aac_frames = CU.drift_trims = 0;
    CU.xrun = __sync_fetch_and_add(&S.xrun, 0);
    CU.clean_ms = CU.wide_at = CU.above_ms = 0;
    CU.state = state;
    if (state == CU_COLLECT) {
        memset(&CU.st, 0, sizeof CU.st);
        CU.st.max = 0, CU.st.min = CU.st.pre = CU.st.lvl = -1;
        if (cu_thread_locked()) CU.state = CU_DIRECT, CU.st.fb = 2; /* no feeder: today's direct push */
    }
    CU.kick = 1;
    if (g_cu_thread > 0) pthread_cond_signal(&g_cu_cv);
    pthread_mutex_unlock(&g_cu_mx);
    pthread_mutex_unlock(&g_feed_mx);
}
static void cu_flush(int state)
{
    cu_flush_snapshot(state, 0);
}
/* g_cu_mx held. Account for writes since the last feeder tick. */
static long long cu_down_now_locked(void)
{
    long long used = (long long)(__sync_fetch_and_add(&g_dev_frames, 0) - CU.dev_last);
    return CU.down > used ? CU.down - used : 0;
}
/* After assistance moves audio to stock, the same frames still occupy
 * reserve. A catch-up must not grow a second full FIFO behind them. */
static unsigned cu_capacity_locked(void)
{
    const unsigned unit = UNIT_PCM / 4;
    if ((CU.state != CU_RUN && CU.state != CU_EMPTY) || CU.dev_last == CU.dev0 ||
        CU.down <= CU_D0 * unit)
        return CU_CAP;
    long long excess = cu_down_now_locked() - CU_D0 * unit;
    if (excess <= 0) return CU_CAP;
    unsigned occupied = (excess + unit - 1) / unit;
    return occupied < CU_CAP ? CU_CAP - occupied : 1;
}
static unsigned own_pending(unsigned fed, unsigned decoded)
{
    return fed > decoded ? fed - decoded : 0;
}

static int own_skip_decoded(unsigned fed, unsigned decoded, int fast, int act, unsigned handed)
{
    return (fast && own_pending(fed, decoded) > SKIP) || (!act && handed >= HOLD);
}

/* own_buffer's PCM into the FIFO (in units of at most UNIT_PCM bytes). 1 taken (or dropped: no Start), 0 the Start
 * pushes directly (DIRECT). g_mx NOT held. */
static int cu_put(const uint8_t *d, uint32_t n, long long now, int act, unsigned undecoded)
{
    pthread_mutex_lock(&g_cu_mx);
    /* Keep one stock catch-up sequence through a cold backlog. Until
     * the decoder catches up, a running clock alone cannot end it. */
    if (CU.state == CU_COLLECT && !CU.n && act && undecoded > SKIP) {
        CU.act_ms = CU.dev_ms = now;
        CU.dev_last = CU.dev0 = __sync_fetch_and_add(&g_dev_frames, 0);
        CU.state = CU_DIRECT;
        CU.st.fb = 1;
        CU.cold_direct = 1;
    }
    if (CU.cold_direct) {
        /* Account at each callback, so zeros played during a second
         * stall cannot be subtracted from audio accepted afterward. */
        unsigned long long dev = __sync_fetch_and_add(&g_dev_frames, 0);
        long long used = (long long)(dev - CU.dev_last);
        cu_measure_start_locked(dev - CU.dev0, now);
        CU.dev_last = dev;
        if (used) CU.dev_ms = now;
        CU.down = CU.down > used ? CU.down - used : 0;
        if ((undecoded <= 1 && dev != CU.dev0 && now - CU.dev_ms < CU_CLOCK_GRACE_MS) ||
            CU.down >= (CU_CAP + CU_D0) * (UNIT_PCM / 4)) {
            CU.cold_direct = 0;
            CU.state = CU_RUN;
            CU.dev_ms = now;
            cu_gap_locked(now);
        }
    } else if (CU.state == CU_DIRECT && (CU.st.fb == 1 || CU.st.fb == 3) && !CU.n) {
        cu_account_locked(__sync_fetch_and_add(&g_dev_frames, 0), mono_ms());
    }
    int state = CU.state;
    if (state == CU_COLLECT && act && !CU.act_ms) CU.act_ms = now, CU.preactive = CU.n;
    if (!CU.tick_ms || (!CU.n && CU.waiting)) {
        CU.tick_ms = now;
        CU.due_ms = 0; /* no deadline until the sleeping feeder wakes */
    }
    if (state == CU_DIRECT && !CU.n) { pthread_mutex_unlock(&g_cu_mx); return 0; }
    unsigned cap = cu_capacity_locked();
    for (uint32_t o = 0; state != CU_IDLE && o < n; o += UNIT_PCM) { /* IDLE: after a Stop, nothing is kept */
        unsigned len = n - o < UNIT_PCM ? n - o : UNIT_PCM, i = 0;
        if (CU.n >= cap) {
            unsigned dropped = CU.n - cap + 1;
            cu_trim_locked(cap - 1, &CU.st.drop, now);
            CU.preactive = CU.preactive > dropped ? CU.preactive - dropped : 0;
        }
        unsigned k = (CU.head + CU.n) % CU_CAP;
        memcpy(CU.q[k], d + o, len);
        CU.len[k] = len;
        while (i < len && !d[o + i]) i++;
        CU.nz[k] = i < len;
        CU.n++;
        cu_level_locked(now);
    }
    CU.last_in = now;
    CU_TRACE('P', now, n, state, CU.n, CU.st.drop, 0);
    if (CU.waiting && CU.n) pthread_cond_signal(&g_cu_cv);
    /* Refill the normal stock reserve when another complete unit fits.
     * A callback just before a gap can be the last chance to do so.
     * Once the feeder misses two ticks, the decoder may also move local reserve. */
    int assist = CU_FEEDER;
    long long deadline = CU.tick_ms + CU_ASSIST_MS;
    if (CU.due_ms >= CU.tick_ms + CU_TICK_US / 1000) deadline = CU.due_ms + CU_TICK_MS;
    if (CU.n && state != CU_IDLE && now >= deadline) assist = CU_ASSIST_LATE;
    else if (CU.n && (state == CU_EMPTY ||
             (state == CU_RUN && CU.dev_last != CU.dev0 &&
              cu_down_now_locked() <= (CU_D0 - 1) * (UNIT_PCM / 4))))
        assist = CU_ASSIST_REFILL;
    pthread_mutex_unlock(&g_cu_mx);
    if (assist) {
        uint8_t buf[UNIT_PCM];
        cu_service(buf, assist);
    }
    return 1;
}
/* g_feed_mx held: once the FIFO drained, the decoder makes the same accounted stock push. */
static int cu_push_direct(const uint8_t *d, size_t n)
{
    int result = rescue_push(d, n);
    pthread_mutex_lock(&g_cu_mx);
    if (CU.st.fb == 1 || CU.st.fb == 3) cu_pushed_locked(n / 4, result);
    pthread_mutex_unlock(&g_cu_mx);
    return result;
}
/* appsrc's src pad: on the pipeline's streaming thread, before any element works on the buffer (the task waits for its
 * first buffer before anything decodes). The first buffer of a pipeline: SCHED_OTHER and every online CPU for the
 * thread (own_sched.c), observed after the calls; its CPU clock's start. */
static int own_probe(void *pad, void *buf, void *user)
{
    (void)pad; (void)buf; (void)user;
    pthread_mutex_lock(&g_mx);
    int first = !M.task_seen, seen = ++M.task_seen;
    unsigned pipes = g_pipes;
    pthread_mutex_unlock(&g_mx);
    (void)seen; (void)pipes;
    if (WAA_STALL_AFTER && seen > WAA_STALL_AFTER) return 0; /* the gates' stalling decoder: buffers dropped */
    if (WAA_FAIL_FIRST && pipes <= WAA_FAIL_FIRST) return 0;  /* the gates' decoder that fails its first pipelines */
    if (!first) return 1;
    char sched[24];
    unsigned aff = 0;
    waa_own_sched(sched, sizeof sched, &aff);
    pthread_mutex_lock(&g_mx);
    memcpy(S.own_sched, sched, sizeof S.own_sched);
    S.own_aff = aff;
    M.cpu_at = waa_thread_cpu_us();
    pthread_mutex_unlock(&g_mx);
    if (WAA_COLD_MS) usleep(WAA_COLD_MS * 1000); /* the gates' cold decoder */
    return 1; /* TRUE: the buffer passes */
}
/* the own pipeline's appsink: each decoded buffer (48 kHz/16/2) into the rescue player. On the pipeline's streaming
 * thread (appsrc's task runs aacparse, beepdec, audioresample and this callback: no queue element); no stock mutex
 * held, ours only around the counts. */
static int own_buffer(void *sink, void *user)
{
    (void)user;
    void *buf = G.sink_pull(sink);
    if (!buf) return 0;
    const uint8_t *d = *(const uint8_t *const *)((const uint8_t *)buf + 0x10); /* GstBuffer data, size (0.10) */
    uint32_t n = *(const uint32_t *)((const uint8_t *)buf + 0x14);
    uint32_t i = 0;
    while (i < n && !d[i]) i++;
    long long now = mono_ms();
    pthread_mutex_lock(&g_mx);
    if (S.own_first_ms < 0 && M.first_ms) { S.own_first_ms = now - M.first_ms; g_dirty = 1; }
    C.own_pcm += n;
    M.o_out += n;
    if (n) M.o_since = 0, M.o_since_ms = 0; /* progress: a fresh stall window */
    if (M.o_out >= (unsigned long long)HEALTHY * UNIT_PCM) M.streak = 0;
    unsigned dec = (unsigned)(M.o_out / UNIT_PCM), fed = M.o_fed;
    int act = act_locked(now); /* the audio manager's activation */
    if (act) S.act = 1;
    int fast = M.cb_ms && now - M.cb_ms < 10;
    M.cb_ms = now;
    if (i < n) S.nz0 += n; /* decoded sound this Start (rule b) */
    cpu_locked();
    pthread_mutex_unlock(&g_mx);
    unsigned undecoded = own_pending(fed, dec);
    /* into the playout cushion; the feeder hands it on (its cap keeps the newest second) */
    if (!n || cu_put(d, n, now, act, undecoded)) {
        G.mini_unref(buf);
        return 0;
    }
    /* Direct fallback after the FIFO's last hand-off. Recheck after taking the feed lock in case the clock returned. */
    pthread_mutex_lock(&g_feed_mx);
    if (cu_put(d, n, now, act, undecoded)) {
        pthread_mutex_unlock(&g_feed_mx);
        G.mini_unref(buf);
        return 0;
    }
    pthread_mutex_lock(&g_mx);
    /* keep the newest: while more than SKIP units wait undecoded (a cold decoder, a burst, refusals), the decoded PCM
     * is discarded here, not pushed (no refusal sleep either): the decoder catches up and the rescue player gets the
     * freshest second; catching up only: a decoder that delivers faster than twice real time (a cold start, a burst);
     * a decoder that is slower than the stream keeps everything it decodes (the feed-side bound drops then) ... and
     * while the rescue player is not activated, at most HOLD buffers per Start: on a session's first Start the stock
     * push accepts and keeps everything before the activation (no bound), on a later one it refuses and keeps the
     * newest 50 (Fable F2) */
    int skip = own_skip_decoded(M.o_fed, dec, fast, act, S.handed);
    if (skip) S.skip_bytes += n;
    else S.handed++;
    if (i < n && !skip && S.act) S.nz_act += n; /* handed over since the activation (rule a) */
    pthread_mutex_unlock(&g_mx);
    if (!skip) cu_push_direct(d, n);
    pthread_mutex_unlock(&g_feed_mx);
    G.mini_unref(buf);
    return 0; /* GST_FLOW_OK */
}

/* g_mx NOT held. The pipeline to NULL and released (Stop, failure, deinit); its undecoded units are dropped. */
static void own_destroy(void)
{
    pthread_mutex_lock(&g_mx);
    void *pipe = M.pipe, *src = M.src, *sink = M.sink, *bus = M.bus;
    M.pipe = M.src = M.sink = M.bus = 0;
    pthread_mutex_unlock(&g_mx);
    if (!pipe) return;
    G.set_state(pipe, GST_STATE_NULL); /* joins the streaming thread */
    if (bus) G.object_unref(bus);
    if (src) G.object_unref(src);
    if (sink) G.object_unref(sink);
    G.object_unref(pipe);
    pthread_mutex_lock(&g_mx);
    unsigned dec = (unsigned)(M.o_out / UNIT_PCM);
    S.own_drop += M.o_fed > dec ? M.o_fed - dec : 0;
    M.o_fed = M.o_since = M.task_seen = 0;
    M.o_out = 0;
    M.o_since_ms = M.cpu_at = M.cb_ms = 0;
    pthread_mutex_unlock(&g_mx);
}
/* g_mx NOT held. 0 the pipeline runs, -1 it could not be built */
static int own_create(void)
{
    if (!gst_resolve()) return -1;
    void *err = 0;
    void *pipe = G.parse_launch("appsrc name=waa_src ! " WAA_OWN_CHAIN " ! " OWN_CAPS
                                " ! appsink name=waa_sink sync=false max-buffers=8", &err);
    if (err) { /* a missing element: parse_launch may still return what it could build */
        G.error_free(err);
        if (pipe) G.object_unref(pipe);
        return -1;
    }
    if (!pipe) return -1;
    void *src = G.bin_get_by_name(pipe, "waa_src"), *sink = G.bin_get_by_name(pipe, "waa_sink");
    void *pad = src ? G.static_pad(src, "src") : 0;
    if (!src || !sink || !pad) {
        if (pad) G.object_unref(pad);
        if (src) G.object_unref(src);
        if (sink) G.object_unref(sink);
        G.object_unref(pipe);
        return -1;
    }
    G.add_probe(pad, (void *)own_probe, 0);
    G.object_unref(pad);
    void *cbs[8] = {0, 0, (void *)own_buffer, 0, 0, 0, 0, 0}; /* GstAppSinkCallbacks: eos, new_preroll, new_buffer */
    G.sink_set_callbacks(sink, cbs, 0, 0);
    void *bus = G.get_bus(pipe);
    pthread_mutex_lock(&g_mx);
    M.pipe = pipe; M.src = src; M.sink = sink; M.bus = bus;
    g_pipes++;
    pthread_mutex_unlock(&g_mx);
    if (G.set_state(pipe, GST_STATE_PLAYING_) == 0) { /* GST_STATE_CHANGE_FAILURE */
        own_destroy();
        return -1;
    }
    return 0;
}
/* 1 when the own pipeline posted an error (popped: not blocking) */
static int own_error(void)
{
    pthread_mutex_lock(&g_mx);
    void *bus = M.bus;
    pthread_mutex_unlock(&g_mx);
    if (!bus) return 0;
    void *m = G.bus_pop_filtered(bus, GST_MESSAGE_ERROR_MASK);
    if (m) G.mini_unref(m);
    return m != 0;
}
/* g_mx NOT held. The running pipeline failed (why): it goes; the session's failure streak grows (a pipeline that gave
 * HEALTHY units' worth of PCM ended it); the verdict at a streak of 2 when the failing pipeline gave no PCM at all, or
 * at 4 (pipelines that play a little and die again and again). The first rebuild of a streak comes at once, the
 * next ones at most one per 141 units received since the previous rebuild (the units between are dropped). */
static void own_fail(const char *why, unsigned wu, unsigned long long wo, long long now)
{
    pthread_mutex_lock(&g_mx);
    int none = !M.o_out;
    pthread_mutex_unlock(&g_mx);
    own_destroy();
    pthread_mutex_lock(&g_mx);
    S.own_fail = why;
    M.streak++;
    if ((M.streak >= 2 && none) || M.streak >= 4) verdict_locked("aac-dead", why, wu, wo, now);
    M.rebuild = M.streak > 1 ? 2 : 1; /* 1: at once; 2: once WIN units have come since the previous rebuild */
    g_dirty = 1;
    pthread_mutex_unlock(&g_mx);
}
/* g_mx NOT held. A pipeline now: the first of a Start, or a rebuild after a failure (own_rebuild) */
static void own_build(long long now)
{
    pthread_mutex_lock(&g_mx);
    if (M.rebuild) S.own_rebuild++, M.rb_rx = M.rx, M.rebuild = 0;
    pthread_mutex_unlock(&g_mx);
    if (!rescue_live() && !own_create()) return;
    pthread_mutex_lock(&g_mx);
    C.own_err++;
    pthread_mutex_unlock(&g_mx);
    own_fail("own-build", 0, 0, now);
}
/* g_mx held: a pipeline may be built at this unit (none runs, no Stop since the Start, any rebuild allowed) */
static int build_due_locked(void)
{
    return !M.src && !M.o_off && (M.rebuild != 2 || M.rx - M.rb_rx >= WIN);
}
/* One ADTS frame of the AAC player p (an AAC offer): into the own pipeline, or dropped; aap_service gets 0 (taken). */
static void deliver(void *p, const uint8_t *f, size_t n, long long now)
{
    pthread_mutex_lock(&g_mx);
    if (M.path == PATH_NONE) {
        M.aac = p;
        M.first_ms = now;
        const uint32_t *c = player_cfg(p);
        if (c) memcpy(M.dev, (const char *)(c + 5), sizeof M.dev - 1);
        M.path = S.path = PATH_OWN;
        publish_locked();
    }
    M.rx++, S.rx++, S.st.units++;
    int build = build_due_locked();
    pthread_mutex_unlock(&g_mx);
    if (build) own_build(now);
    int bad = own_error();
    pthread_mutex_lock(&g_mx);
    const char *why = 0;
    if (M.src) { /* the evidence of this pipeline: units offered since its first unit or its last PCM */
        M.o_since++;
        if (!M.o_since_ms) M.o_since_ms = now;
        why = bad ? "own-error"
            : M.o_since < WIN ? 0
            : !M.o_out ? (now - M.o_since_ms >= FIRST_MS ? "own-noout" : 0)
            : now - M.o_since_ms >= STALL_MS ? "own-stall" : 0;
    }
    if (bad) C.own_err++;
    unsigned wu = M.o_since;
    unsigned long long wo = M.o_out;
    /* not routed, keyed on the rescue player's activation byte (0x69; acceptance proves nothing: on a session's first
     * Start the stock push accepts everything before the activation), while the media device got no non-zero frame in
     * this Start: (a) activated: ROUTED units' worth of non-zero PCM handed to it since the byte was first seen set;
     * (b) never activated in this Start: UNROUTED units' worth of non-zero PCM decoded (handed over, refused or
     * skipped). The phone streams audible media only after the head unit granted it focus. A focus the car takes
     * back (a call) is NOT told to the players: the audio manager mutes and re-sources below the hook, the byte stays
     * set and the phone's Stop follows seconds later (car log 2026-11-23: 3.1 s), so (a) cannot fire in a Start that
     * already reached the device. A media Start made while a call holds the cabin is never activated: (b) can fire
     * there after 12.8 s of audible media (one strike; the README names the limit). */
    unsigned long long nz = S.act ? S.nz_act : S.nz0, dev = __sync_fetch_and_add(&S.dev_nz, 0);
    if (C.verdict[0] == '-' && !dev && nz >= (unsigned long long)(S.act ? ROUTED : UNROUTED) * UNIT_PCM)
        verdict_locked("aac-dead", "not-routed", (unsigned)(nz / UNIT_PCM), dev, now);
    pthread_mutex_unlock(&g_mx);
    if (why) {
        own_fail(why, wu, wo, now);
        pthread_mutex_lock(&g_mx);
        build = build_due_locked();
        pthread_mutex_unlock(&g_mx);
        if (build) own_build(now);
    }
    pthread_mutex_lock(&g_mx);
    unsigned dec = (unsigned)(M.o_out / UNIT_PCM), queued = M.o_fed > dec ? M.o_fed - dec : 0;
    void *src = queued < WIN ? M.src : 0; /* the bound: a unit that would exceed it is dropped */
    if (!src) S.own_drop++, g_dirty = 1;
    pthread_mutex_unlock(&g_mx);
    if (!src) return;
    long long c0 = waa_thread_cpu_us();
    void *b = G.buffer_new_and_alloc((unsigned)n);
    int flow = -1;
    if (b) {
        memcpy(*(uint8_t **)((uint8_t *)b + 0x10), f, n);
        flow = G.src_push(src, b); /* takes the buffer; never blocks (block=false) */
    }
    long long c1 = waa_thread_cpu_us();
    pthread_mutex_lock(&g_mx);
    S.cpu_us += (unsigned long long)(c1 > c0 ? c1 - c0 : 0);
    if (!flow) {
        M.o_fed++;
        if (queued + 1 > S.own_q_max) S.own_q_max = queued + 1;
        count_locked(&C.own_units, now);
    } else {
        C.own_err++;
        S.own_drop++;
    }
    pthread_mutex_unlock(&g_mx);
}
/* PCM sent into the AAC sink: played through the rescue player (path pcm) */
static int pcm_into_aac(void *p, const uint8_t *d, size_t n, long long now)
{
    pthread_mutex_lock(&g_mx);
    if (!M.aac) M.aac = p;
    if (!M.first_ms) M.first_ms = now;
    int first = M.path != PATH_PCM, off = M.o_off;
    M.path = S.path = PATH_PCM;
    if (off) { /* a Stop or the deinit came: nothing is built or handed over until the next Start (Codex F5); answered
                * taken, counted as discarded */
        S.skip_bytes += n, g_dirty = 1;
        if (first) publish_locked();
    }
    pthread_mutex_unlock(&g_mx);
    if (off) return 0;
    if (first) own_destroy();
    if (rescue_live()) return -2;
    pthread_mutex_lock(&g_mx);
    /* as own_buffer: while the rescue player is not activated, at most HOLD buffers per Start (on a session's first
     * Start the stock push accepts and keeps everything before the activation); the rest is discarded (own_skip, in
     * 4096-byte units) and answered taken, so the receiver does not retry it (Codex F4) */
    int skip = !act_locked(mono_ms()) && S.handed >= HOLD; /* seen now, after the rescue player's construction and play */
    if (skip) S.skip_bytes += n, g_dirty = 1;
    else S.handed++;
    if (first) publish_locked(); /* published at the change of path */
    pthread_mutex_unlock(&g_mx);
    return skip ? 0 : rescue_push(d, n);
}

EXPORT int gst_media_audio_player_play(void *p, int hi, int a, int b)
{
    if (!n_play) return -2;
    int e = errno, stale = 0;
    int activate = slot_take(p);
    pthread_mutex_lock(&g_mx);
    int k = find_locked(p);
    if (k >= 0) g_p[k].last = 0, g_gap_gen++; /* a media player's arrivals are measured from its next push */
    if (k >= 0 && g_p[k].kind == KIND_PCM_MEDIA) {
        if (p != M.pcm[0]) S.dev_nz = 0; /* a Start of the stock PCM media player (not our rescue player's internal
                                          * play): the device evidence of this Start, as at an AAC Start (Codex F9) */
        count_locked(&C.pcm_starts, 0);
    }
    int aac = k >= 0 && g_p[k].kind == KIND_AAC;
    if (aac) { /* the phone starts an AAC stream (set before the play: PLAYING may follow it at once) */
        long long now = mono_ms();
        /* the previous Start's audio never reached PLAYING within 5 s: kept, a quiet Start would erase it */
        if (C.unit_ms && C.playing_ms < C.start_ms && now - C.unit_ms >= NOT_PLAYING_MS) C.unplayed++;
        g_p[k].dflt = 0;
        C.start_ms = now;
        C.unit_ms = 0;
        M.o_off = 0;             /* a fresh pipeline at this Start's first unit */
        if (g_offer == 1 && !M.aac) M.aac = p; /* the session's AAC player from its play: a Stop before its first unit
                                                 * is its Stop too (Codex F5) */
        stale = M.pipe != 0;     /* a Start without a Stop before it: the live pipeline goes first */
        if (M.rebuild == 2) M.rebuild = 1;
        S.dev_nz = S.nz_act = S.nz0 = 0; /* the routing evidence of this Start */
        S.act = 0, S.handed = 0, S.start_pushes = 0;
        memset(&S.st, 0, sizeof S.st);
        S.st.play_ms = now, S.st.act_ms = -1;
    }
    int cushion = aac && g_offer == 1;
    pthread_mutex_unlock(&g_mx);
    if (cushion) { /* nothing of an earlier Start is handed on after this one began (a Start without a Stop too) */
        cu_flush(CU_IDLE);
        __sync_lock_test_and_set(&g_zrun, 0); /* a zero run still open belongs to no Start */
    }
    if (stale) own_destroy(); /* fresh evidence for this Start: the next unit builds a new pipeline */
    if (cushion) cu_flush(CU_COLLECT); /* this Start's units collect from its first one */
    errno = e;
    int r = n_play(p, hi, a, b);
    if (aac) { /* counted only when the stock play took it (it refuses a null handle or a player without a
                * pipeline) */
        e = errno;
        pthread_mutex_lock(&g_mx);
        if (r) S.st.play_ms = 0; /* no Start: none to latch */
        else C.starts++, publish_locked();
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
            const uint32_t *c = M.dev[0] ? 0 : player_cfg(p);
            if (c) memcpy(M.dev, (const char *)(c + 5), sizeof M.dev - 1); /* its ALSA device: the media device */
            arrival_locked(k, now);
            C.pcm_bytes += size;
            count_locked(&C.pcm_media_pushes, now);
        } else if (g_offer == 1) { /* an AAC offer (armed: the pinned library's player layout): a media player whose
                                    * construction was not seen gets the phone's AAC raw, and no other count moves */
            const uint32_t *c = player_cfg(p);
            if (c && c[4] == MEDIA) {
                count_locked(&C.unknown_media_pushes, 0);
                verdict_locked("aac-unknown-player", "unknown-player", 0, 0, 0);
            }
        }
        pthread_mutex_unlock(&g_mx);
        errno = e;
        return n_push(p, hi, data, size, ts_lo, ts_hi);
    }
    if (g_offer == 1 && size > PCM_MIN) { /* no AAC-LC unit is this long: PCM sent into the AAC sink */
        arrival_locked(k, now);
        C.pcm_bytes += size;
        pthread_mutex_unlock(&g_mx);
        errno = e;
        return pcm_into_aac(p, data, size, now);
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
        long long interval = arrival_locked(k, now);
        if (g_offer == 1) cu_arrival(now, interval);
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
    if (asc_like) { /* not LC: taken, never pushed as audio; in an AAC offer nothing can play it */
        count_at(&C.bad_config, now);
        if (g_offer == 1) {
            pthread_mutex_lock(&g_mx);
            verdict_locked("aac-he", "he-aac", 0, 0, now);
            pthread_mutex_unlock(&g_mx);
        }
        return 0;
    }
    if (dflt) count_at(&C.defaulted, now);
    if (size >= 2 && data[0] == 0xff && (data[1] & 0xf6) == 0xf0) { /* already ADTS */
        count_at(&C.adts, now);
        if (g_offer == 1) { deliver(p, data, size, now); return 0; }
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
    int r = 0; /* copied by the stock push (or ours) before it returns */
    if (g_offer == 1) deliver(p, buf, total, now);
    else r = n_push(p, hi, buf, total, ts_lo, ts_hi);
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
/* g_mx NOT held: the adapter's pipeline and rescue player of a session that ended without our deinit hook (Fable N7,
 * Codex R09): released while their configuration block is still ours */
static void session_retire(void)
{
    cu_flush(CU_IDLE);
    own_destroy();
    pthread_mutex_lock(&g_mx);
    void *pcm = M.pcm[0];
    int hp = (int)(intptr_t)M.pcm[1];
    pthread_mutex_unlock(&g_mx);
    if (pcm) {
        pthread_mutex_lock(&g_stop_mx);
        n_stop(pcm, hp);
        pthread_mutex_unlock(&g_stop_mx);
        n_deinit(pcm, hp);
    }
    pthread_mutex_lock(&g_mx);
    memset(&M, 0, sizeof M);
    pthread_mutex_unlock(&g_mx);
}
/* g_mx NOT held: a media player is constructed (not our rescue player). An AAC player always begins a new published
 * session, unless a PCM media player of the same session came just before it (the old two-sink advert); a PCM media
 * player begins one when none is open. */
static void session_open(void *user, int kind)
{
    pthread_mutex_lock(&g_mx);
    int rescue = g_rescue_building && pthread_equal(g_rescue_thread, pthread_self());
    int fresh = !rescue && (!S.open || (kind == KIND_AAC && S.aac_seen));
    int stale = !rescue && kind == KIND_AAC && (M.aac || M.pipe || M.pcm[0]) && M.aac != user;
    pthread_mutex_unlock(&g_mx);
    if (rescue) return;
    if (stale) session_retire();
    if (fresh) {
        pthread_mutex_lock(&g_mx);
        int req = g_advert_req, retry = g_offer == 1 && g_advert != req;
        pthread_mutex_unlock(&g_mx);
        int adv = retry && waa_aap_exe() ? waa_advert(req) : -1; /* a list change that failed: again */
        pthread_mutex_lock(&g_mx);
        if (adv >= 0) g_advert = adv;
        unsigned sess = S.sess + 1;
        memset(&S, 0, sizeof S);
        S.sess = sess;
        S.open = 1;
        S.own_first_ms = S.first_write_ms = -1;
        S.st.act_ms = S.ls.act_ms = S.act_max = -1;
        S.ls.cu.min = S.ls.cu.pre = S.ls.cu.lvl = -1;
        strcpy(S.own_sched, "-");
        pthread_mutex_lock(&g_cu_mx);
        CU.drops = 0;
        memset(&CU.st, 0, sizeof CU.st);
        CU.st.min = CU.st.pre = CU.st.lvl = -1;
        pthread_mutex_unlock(&g_cu_mx);
        publish_locked();
        pthread_mutex_unlock(&g_mx);
    }
    if (kind == KIND_AAC) {
        pthread_mutex_lock(&g_mx);
        S.aac_seen = 1;
        pthread_mutex_unlock(&g_mx);
    }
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
    if (kind != KIND_NONE) session_open(user, kind);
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

/* ---- the media ALSA output of a session with media: first sound, underruns, routing evidence ---------------------- */
typedef long (*writei_fn)(void *, const void *, unsigned long);
static writei_fn n_writei;
typedef const char *(*pcm_name_fn)(void *);
static pcm_name_fn n_pcm_name;
typedef long (*f2b_fn)(void *, long);
static f2b_fn n_f2b;
EXPORT long snd_pcm_writei(void *pcm, const void *buf, unsigned long frames)
{
    if (!n_writei) {
        n_writei = (writei_fn)dlsym(RTLD_NEXT, "snd_pcm_writei");
        n_pcm_name = (pcm_name_fn)dlsym(RTLD_DEFAULT, "snd_pcm_name");
        n_f2b = (f2b_fn)dlsym(RTLD_DEFAULT, "snd_pcm_frames_to_bytes");
        if (!n_writei) return -38; /* -ENOSYS */
    }
    long r = n_writei(pcm, buf, frames);
    int e = errno;
    /* from the session's first media push to its end, any media player (the own path, PCM into the AAC sink, the stock
     * PCM media player): the media device (read without the lock) */
    if (S.push_ms && S.open && n_pcm_name && n_f2b && buf) {
        const char *nm = n_pcm_name(pcm);
        if (nm && !strcmp(nm, M.dev[0] ? M.dev : "androidautoMainAudio")) {
            /* non-zero frames only: the sink writes silence of its own while nothing reaches it */
            long b = r > 0 ? n_f2b(pcm, r) : 0, i = 0;
            const uint8_t *d = buf;
            while (i < b && !d[i]) i++;
            /* on the stock audio sink thread (real time on the car): atomic counts, the adapter's lock only for the
             * session's one first-write stamp (Fable F3). Every frame the device accepted, zero or not, is the
             * cushion's clock (the stock sink writes silence of its own while it has nothing: README "Playout
             * cushion"); a run of all-zero writes is classed when the next write with sound ends it. */
            if (r > 0) {
                __sync_fetch_and_add(&g_dev_frames, (unsigned long long)r);
                if (i < b) {
                    int h = hist_class((long long)(__sync_lock_test_and_set(&g_zrun, 0) / 48)); /* 48 frames a ms */
                    if (h >= 0) __sync_fetch_and_add(&S.zr[h], 1);
                } else
                    __sync_fetch_and_add(&g_zrun, (unsigned long)r);
            }
            if (r == -EPIPE) __sync_fetch_and_add(&S.xrun, 1);
            else if (i < b) {
                __sync_fetch_and_add(&S.dev_nz, (unsigned long long)r);
                if (S.first_write_ms < 0) {
                    pthread_mutex_lock(&g_mx);
                    if (S.first_write_ms < 0 && S.push_ms) S.first_write_ms = mono_ms() - S.push_ms;
                    pthread_mutex_unlock(&g_mx);
                }
            }
        }
    }
    errno = e;
    return r;
}

/* ---- Stop and deinit of the session's AAC player: the own pipeline and the rescue player follow --------------- */
/* Stop (the phone's pause; a mute press on this car): the own pipeline goes (a fresh one at the next Start's first
 * unit); the rescue player is stopped first, then the AAC player, on this one thread, under g_stop_mx: the stock players of stream 0xa03 share one
 * retry list (libaap_adplayer.so listGstBufMedia, drained by a stop and a push), so no two stock operations on it may
 * run at once (Codex R01). The path, the counts and the verdict stay for the session. */
EXPORT int gst_media_audio_player_stop(void *p, int hi)
{
    if (!n_stop) return 1;
    int e = errno;
    long long t0 = mono_ms();
    const uint32_t *c = player_cfg(p);
    int media = c && c[4] == MEDIA;
    /* the whole Stop of a media player is one critical section (the pipeline's teardown, the rescue stop, the AAC stop,
     * the latch): the session-end stop (session thread) and the phone's (work thread) one after the other. Taken
     * before anything else: a second Stop that came in while the first was joining the decoder took the rescue player
     * from nobody and stopped the AAC player first, whose stop then drained refused PCM of the shared retry list into
     * its own appsrc; the player's next activation crashed (Fable N1) */
    if (media) pthread_mutex_lock(&g_stop_mx);
    pthread_mutex_lock(&g_mx);
    int mine = p && p == M.aac;
    void *pcm = mine && M.live ? M.pcm[0] : 0;
    int hp = (int)(intptr_t)M.pcm[1];
    if (mine) M.live = 0, M.o_off = 1; /* no pipeline until the next Start (a unit queued behind the Stop) */
    pthread_mutex_unlock(&g_mx);
    struct cu_stat finished = {0};
    if (mine) cu_flush_snapshot(CU_IDLE, &finished); /* only what stock holds is left */
    if (mine) own_destroy();
    /* a Stop of the session's AAC player; the Start it finishes is taken (test and clear of S.st.play_ms under g_mx: by
     * exactly one Stop) once its pipeline is gone (nothing more is handed over; the next play resets S.st) and latched
     * after the stock stops (their time is part of it); a second Stop finishes nothing */
    pthread_mutex_lock(&g_mx);
    int k = find_locked(p), aac = k >= 0 && g_p[k].kind == KIND_AAC, open = aac && S.st.play_ms;
    if (k >= 0) gap_end(&g_gaps, &g_p[k].last, t0, g_gap_gen); /* playing ends: a silence before it, a lower bound */
    unsigned sess = S.sess;
    struct start_rec ls = S.st;
    if (aac) S.stops++, S.st.play_ms = 0, g_dirty = 1;
    if (open) {
        ls.dur = t0 - ls.play_ms;
        ls.nz0 = (unsigned)(S.nz0 / UNIT_PCM), ls.nz = (unsigned)(S.nz_act / UNIT_PCM);
        ls.dev = __sync_fetch_and_add(&S.dev_nz, 0);
    }
    pthread_mutex_unlock(&g_mx);
    if (pcm) n_stop(pcm, hp);
    errno = e;
    int r = n_stop(p, hi);
    e = errno;
    if (mine || open) {
        long long ms = mono_ms() - t0;
        pthread_mutex_lock(&g_mx);
        if (mine && ms > (long long)S.stop_ms_max) S.stop_ms_max = (unsigned long long)ms;
        g_dirty = 1;
        if (open && S.sess == sess) { /* published now: a drive ends with a power cut, maybe in this pause */
            ls.stop = ms;
            ls.cu = finished;
            /* its device frames once the stock stops returned (their drain included; Codex F9); a Start that began
             * meanwhile (another thread) reset them: then those taken before the stock stops */
            if (!S.st.play_ms) ls.dev = __sync_fetch_and_add(&S.dev_nz, 0);
            S.ls = ls;
            S.ls_n++;
            publish_locked();
        }
        pthread_mutex_unlock(&g_mx);
    }
    if (media) pthread_mutex_unlock(&g_stop_mx);
    errno = e;
    return r;
}
/* deinit (the session's end): the own pipeline and the rescue player go BEFORE the stock AAC player; the session's
 * values stay published until the next session's first media player */
EXPORT int gst_media_audio_player_deinit(void *p, int hi)
{
    if (!n_deinit) return 1;
    int e = errno;
    pthread_mutex_lock(&g_mx);
    int k = find_locked(p), media = k >= 0 && g_p[k].kind != KIND_NONE;
    unsigned session = media ? g_p[k].session : 0;
    long long cut = media ? mono_ms() : 0;
    if (media) gap_end(&g_gaps, &g_p[k].last, cut, g_gap_gen); /* a gap still open: a lower bound */
    int mine = p && p == M.aac;
    void *pcm = mine ? M.pcm[0] : 0;
    int hp = (int)(intptr_t)M.pcm[1];
    if (mine) M.o_off = 1; /* as at a Stop: a unit still arriving on the work thread builds no pipeline now */
    pthread_mutex_unlock(&g_mx);
    if (mine) {
        cu_flush(CU_IDLE);
        own_destroy();
        if (pcm) n_deinit(pcm, hp);
        pthread_mutex_lock(&g_mx);
        memset(&M, 0, sizeof M); /* the next session starts from nothing; the counts and the verdict stay */
        M.o_off = 1; /* ... and its first pipeline only after its play: a unit of p still arriving before the stock
                      * deinit below builds no pipeline or rescue player for a player that is going */
        pthread_mutex_unlock(&g_mx);
    }
    if (media) {
        pthread_mutex_lock(&g_mx);
        if (session == S.sess) S.open = 0;
        publish_locked();
        pthread_mutex_unlock(&g_mx);
        gap_publish(cut, session); /* the session's record ends here, in the file before the stock deinit returns */
    }
    errno = e;
    return n_deinit(p, hi);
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
                g_advert_req = WAA_ADVERT_AAC;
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
