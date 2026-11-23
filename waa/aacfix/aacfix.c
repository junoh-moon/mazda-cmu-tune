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
 *                                       PCM player follow it (README.md "Playback paths")
 *   snd_pcm_writei                      in an AAC offer, on the media device: the first write with sound, -EPIPE
 *                                       answers, and the frames with sound while the stock path runs (its verdict);
 *                                       every call passes through unchanged
 * In an AAC offer the push hook routes the phone's units by the session's path: own (our decoder into the rescue PCM
 * player), stock (the AAC player, as below), pcm (PCM sent into the AAC sink, into the rescue player).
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
#define MSG_TIME 0x20 /* GstMessage timestamp (guint64, gst_util_get_timestamp at posting) */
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
        unknown_media_pushes, /* in an AAC offer: media pushes to a player whose construction was not seen (hy4 R5) */
        own_units, own_err, own_wait, rescued; /* the playback paths (README "Playback paths") */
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
static struct { const void *player; int kind, cfg, bad, dflt, now_playing; unsigned prof, sfi, ch; unsigned long age; long long last; } g_p[SLOTS];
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
} G;
static int g_gst; /* 1 all resolved, -1 not, 0 not tried */
int gst_media_audio_player_play(void *p, int hi, int a, int b);
enum { PATH_NONE, PATH_OWN, PATH_STOCK, PATH_PCM };
static const char *const g_path_name[] = {"none", "own", "stock", "pcm"};
/* the current session's published values (g_mx): reset when a session's first media player is constructed, so nothing
 * of an earlier session is shown for a session that carried no media (Codex A11) */
static struct {
    unsigned sess;                   /* 1-based count of sessions in this process */
    int open;                        /* a media player of this session not deinitialised yet */
    int path;                        /* PATH_*: none until this session's first media */
    unsigned switched;               /* 1 after the switch to the stock path in this session */
    const char *switch_why;          /* "-", own-build, own-error, own-noout, own-stall, rescue */
    long long own_first_ms;          /* first unit -> first decoded PCM, -1 none */
    long long first_write_ms;        /* first unit -> first non-silent write to the media device, -1 none */
    unsigned resc_ok, resc_wait;     /* rescue pushes taken / refused (-2) */
    unsigned own_drop;               /* units fed to the own path and never decoded (switch, Stop, deinit) */
    unsigned own_q_max;              /* largest units fed minus units decoded */
    unsigned xrun;                   /* writes to the media device answered -EPIPE */
    unsigned long long cpu_us;       /* own pipeline threads that ended + the feeding thread's own-path work */
    unsigned win_units;              /* the window that decided a switch or the verdict: units */
    unsigned long long win_out;      /* ... and its output (own: PCM bytes; stock: device frames) */
    unsigned own_aff;                /* the own streaming thread's CPU mask */
    char own_sched[16];              /* its inherited policy/priority (README "CPU placement") */
} S;
/* the media of the current session (g_mx): the AAC player that receives the phone's stream, the rescue PCM player
 * (built with the stock init; the car's everyday PCM output), the own decode pipeline (README "Playback paths") */
static struct {
    void *aac;                 /* the AAC player the stream arrives at */
    char dev[64];              /* its ALSA device (the media device) */
    void *pcm[2];              /* the rescue PCM player (gst_media_audio_player_init's out[0], out[1]) */
    struct player_cfg cfg;     /* its configuration block (the stock player keeps a pointer to it) */
    int path, live, running;   /* live: the rescue player played since its last stop; running: Start, no Stop since */
    void *pipe, *src, *sink, *bus; /* the own pipeline (pipe 0: none) */
    long long first_ms;        /* the session's first AAC unit, 0 none */
    /* the own window, since the pipeline's latest build: units fed, PCM out; in the current 141-unit window */
    unsigned o_fed, o_wfed;
    unsigned long long o_out, o_wout, o_cpu_us;
    int o_thread_seen;         /* its streaming thread called back (sched, affinity read) */
    unsigned r_run;            /* rescue refusals in a row while running */
    long long r_first;         /* the first of them */
    /* the stock window, since the switch or the latest Start: accepted non-silent units, errors after its first unit */
    int s_base, s_playing, s_first; /* s_first: the first window since the baseline (the decoder may be priming) */
    unsigned s_units, s_err;
    unsigned long long s_mono_ns, s_real_ns; /* the baseline on both clocks (a bus message's timestamp, below) */
} M;
/* frames with sound the media device got since the stock window began (snd_pcm_writei below) */
static volatile unsigned long long g_alsa_frames;
static volatile int g_alsa_count; /* 1 while the stock path of an AAC offer runs */
static volatile int g_rescue_building; /* g_mx: the rescue player's stock init runs on g_rescue_thread */
static pthread_t g_rescue_thread;
int waa_own_sched(char *out, size_t n); /* own_sched.c */
unsigned waa_own_aff(void);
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
    C.verdict = C.verdict_why = "-";
    S.own_first_ms = S.first_write_ms = -1;
    S.switch_why = "-";
    strcpy(S.own_sched, "-");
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
    /* The daemon reads the state file into 1024 bytes (waa/daemon/stream.c counters, read_text). Every key it reads
     * comes first, and with every count saturated at 7 digits (U7) and every 64-bit value at 10 (L10) that part is at
     * most 1014 bytes (gate.py state_width): a longer line can lose only the gates' diagnostics at its end. */
    char b[2048];
#define U7(x) ((unsigned)(x) > 9999999u ? 9999999u : (unsigned)(x))
#define L10(x) ((long long)(x) > 9999999999LL ? 9999999999LL : (long long)(x) < -1 ? -1LL : (long long)(x))
    unsigned long long cpu = (S.cpu_us + M.o_cpu_us) / 1000;
    int pid = (int)getpid(), path = S.path;
    int n = snprintf(b, sizeof b,
        "aacfix=1 pid=%d gen=%d sess=%u starts=%u wrapped=%u errors=%u push_fail=%u oversize=%u no_config=%u "
        "bad_config=%u pcm_media_players=%u pcm_media_pushes=%u aac_bytes=%lld pcm_bytes=%lld audio_ms=%lld gap200=%u "
        "gap1000=%u adts=%u push_wait=%u pcm_starts=%u slot_moved=%u reactivated=%u defaulted=%u "
        "unknown_media_pushes=%u unplayed=%u own_units=%u own_pcm=%lld own_err=%u own_first_ms=%lld rescued=%u "
        "switch=%u verdict_ms=%lld start_ms=%lld playing_ms=%lld gap_max=%lld gap_at=%lld unit_ms=%lld wait_run=%u "
        "armed=%d offer=%s first=%s asc=%s advert=%s path=%s verdict=%s playing=%u resc_ok=%u resc_wait=%u "
        "own_drop=%u own_cpu_ms=%u first_write_ms=%lld switch_why=%s verdict_why=%s win_units=%u win_out=%lld "
        "advert_req=%s resolved=%d aac_players=%u configs=%u offer_why=%s own_wait=%u own_q_max=%u xrun=%u "
        "own_aff=0x%x own_sched=%s\n",
        pid, pid, U7(S.sess), U7(C.starts), U7(C.wrapped), U7(C.errors), U7(C.push_fail), U7(C.oversize),
        U7(C.no_config), U7(C.bad_config), U7(C.pcm_media_players), U7(C.pcm_media_pushes), L10(C.aac_bytes),
        L10(C.pcm_bytes), L10(C.audio_ms), U7(C.gap_short), U7(C.gap_long), U7(C.adts), U7(C.push_wait),
        U7(C.pcm_starts), U7(C.slot_moved), U7(C.reactivated), U7(C.defaulted), U7(C.unknown_media_pushes),
        U7(C.unplayed), U7(C.own_units), L10(C.own_pcm), U7(C.own_err), L10(S.own_first_ms), U7(C.rescued),
        U7(S.switched), L10(C.verdict_ms), L10(C.start_ms), L10(C.playing_ms), L10(C.gap_max), L10(C.gap_at),
        L10(C.unit_ms), U7(C.wait_run), g_slot.player != 0, g_offer == 1 ? "aac" : g_offer == 2 ? "stock" : "-",
        g_offer != 1 ? "-" : g_first ? "aac" : "pcm", C.asc[0] ? C.asc : "-", g_advert_name[g_advert],
        g_path_name[path], C.verdict, U7(C.playing), U7(S.resc_ok), U7(S.resc_wait), U7(S.own_drop), U7(cpu),
        L10(S.first_write_ms), S.switch_why, C.verdict_why, U7(S.win_units), L10(S.win_out),
        g_advert_req == g_advert ? "-" : g_advert_name[g_advert_req], n_push && n_play && n_watch && n_parse,
        U7(C.aac_players), U7(C.configs), g_offer_why, U7(C.own_wait), U7(S.own_q_max), U7(S.xrun), S.own_aff,
        S.own_sched);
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


/* ---- the playback paths of an AAC offer (README.md "Playback paths"; SPEC.md and SPEC2.md, aac3) -----------------
 * own (primary): the phone's units, ADTS-framed as below, decoded in our own pipeline of the stock elements and pushed
 * as 48 kHz PCM into the rescue PCM player; stock (secondary): the units ADTS-framed into the stock AAC player (its
 * chain resamples to 44.1 kHz); pcm: PCM sent into the AAC sink (a buffer no AAC-LC unit can be) played through the
 * rescue player. Every rule counts the units fed to the path under judgement since its latest (re)start (SPEC2
 * "Preload rules"): no unit, no judgement; gaps, pauses and focus loss move no window.
 * own -> stock (switch, same session), checked at each unit before it is fed: a bus ERROR of the own pipeline
 * (own-error); the rescue player refused 141 decoded buffers in a row, or refused everything for 3 s, while media is
 * started (rescue); after the pipeline's first PCM, 94 units fed and not yet decoded (own-stall: the queue bound); a
 * window of 141 units fed whose PCM is under half of 141 x 4096 bytes (own-noout: also a decoder that never gives
 * anything, and the queue bound before the first PCM, while the codec library may still be loading); the pipeline
 * cannot be built or refuses a unit (own-build, own-error).
 * stock -> verdict aac-dead, at each accepted unit: a bus ERROR of the AAC player posted after the baseline, while it
 * runs (stock-error); 235 non-silent units accepted and no PLAYING since the baseline (stock-noplay), or the media
 * device got under half the frames those units stand for (stock-noout; the first window after a baseline owes
 * nothing for its first 141 units: the decoder's loading and priming). The baseline is taken at the switch and at
 * every Start. Silent units (<= SILENT_MAX bytes: encoded digital silence) do not count: the device's frames are
 * counted only when not all zero, because nothing distinguishes the sink's own silence from decoded silence. */
#ifndef WAA_OWN_CHAIN /* only the gates' fault builds change it (Makefile OWN_CHAIN) */
#define WAA_OWN_CHAIN "aacparse ! beepdec ! audioresample"
#endif
#define OWN_CAPS "audio/x-raw-int,rate=48000,width=16,depth=16,channels=2,signed=true,endianness=1234"
#define WIN_OWN 141      /* units: about 3 s of media */
#define BACKLOG_MAX 94   /* units fed and not decoded: 2 s */
#define WIN_STOCK 235    /* units: about 5 s of media */
#define RESC_RUN 141     /* rescue refusals in a row */
#define RESC_MS 3000     /* or refusing for this long (each refusal sleeps 40 ms in the stock push) */
#define SILENT_MAX 16    /* a unit of at most this many bytes is encoded digital silence (README "Silence") */
#define PCM_MIN 2048 /* a raw AAC-LC stereo unit is at most 2 x 6144 bits = 1536 bytes: anything longer is PCM */
#define UNIT_PCM 4096 /* the PCM of one AAC-LC unit at 48 kHz stereo 16 bit (1024 samples) */
#define UNIT_FRAMES_STOCK 940 /* the frames of one unit at the stock chain's 44.1 kHz */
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
             R(sink_pull, "gst_app_sink_pull_buffer") && R(error_free, "g_error_free");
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

/* g_mx held: a fresh observation of the stock path (the switch, every Start) */
static void stock_base_locked(void)
{
    int k = find_locked(M.aac);
    M.s_base = M.s_first = 1;
    M.s_units = M.s_err = 0;
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
    M.s_mono_ns = (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec;
    syscall(SYS_clock_gettime, CLOCK_REALTIME, &t);
    M.s_real_ns = (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec;
    M.s_playing = k >= 0 && g_p[k].now_playing;
    g_alsa_frames = 0;
    g_alsa_count = 1;
}
/* g_mx held: a fresh observation of the own path (its pipeline built: the first unit, after every Stop) */
static void own_base_locked(void)
{
    M.o_fed = M.o_wfed = 0;
    M.o_out = M.o_wout = 0;
    M.r_run = 0;
}

static int rescue_cb(void *a, void *b, void *c) { (void)a; (void)b; (void)c; return 0; }
/* The rescue player's stop runs on a helper thread (its EOS wait times out: README "Stop and switch durations"), so
 * the media work thread does not wait for it; joined before the player is played or deinitialised again. */
static pthread_t g_stopper;
static int g_stopper_on; /* g_mx */
struct stop_job { void *p; int hp; };
static void *stopper(void *a)
{
    struct stop_job *j = a;
    n_stop(j->p, j->hp);
    free(j);
    return 0;
}
static void stopper_join(void)
{
    pthread_mutex_lock(&g_mx);
    int on = g_stopper_on;
    pthread_t t = g_stopper;
    g_stopper_on = 0;
    pthread_mutex_unlock(&g_mx);
    if (on) pthread_join(t, 0);
}
static void rescue_stop_async(void *pcm, int hp)
{
    if (!pcm || !n_stop) return;
    stopper_join();
    struct stop_job *j = malloc(sizeof *j);
    pthread_attr_t a;
    int ok = j && !pthread_attr_init(&a);
    if (ok) {
        j->p = pcm;
        j->hp = hp;
        pthread_attr_setstacksize(&a, 128 * 1024);
        pthread_t t;
        ok = !pthread_create(&t, &a, stopper, j);
        pthread_attr_destroy(&a);
        if (ok) {
            pthread_mutex_lock(&g_mx);
            g_stopper = t;
            g_stopper_on = 1;
            pthread_mutex_unlock(&g_mx);
            return;
        }
    }
    free(j);
    n_stop(pcm, hp); /* no thread: as before, on this thread */
}

/* The rescue PCM player of the session (built once, with the AAC player's device), played and, when the AAC player
 * had been activated already, activated: its start (inside the stock init) put it in the 0xa03 slot, so the audio
 * manager's next activation reaches it too. Not under g_mx (the stock init and play take their own locks).
 * 0 ready, -1 the stock init failed (own-build), -2 its play failed (rescue) */
static int rescue_live(void)
{
    pthread_mutex_lock(&g_mx);
    void *aac = M.aac, *pcm = M.pcm[0];
    int live = M.live;
    pthread_mutex_unlock(&g_mx);
    if (live && pcm) return 0;
    stopper_join();
    if (!pcm) {
        const uint32_t *c = player_cfg(aac);
        if (!l_init || !c) return -1;
        struct player_cfg cfg = {2, 48000, 16, 3, MEDIA, ""};
        memcpy(cfg.device, (const char *)(c + 5), sizeof cfg.device - 1); /* the AAC player's ALSA device */
        void *out[2] = {0, 0};
        pthread_mutex_lock(&g_mx);
        M.cfg = cfg; /* the stock player keeps a pointer to its block: ours lives as long as M */
        g_rescue_building = 1;
        g_rescue_thread = pthread_self();
        pthread_mutex_unlock(&g_mx);
        int r = l_init(out, (void *)rescue_cb, &M.cfg, 0);
        pthread_mutex_lock(&g_mx);
        g_rescue_building = 0;
        if (!r && out[0]) { M.pcm[0] = pcm = out[0]; M.pcm[1] = out[1]; }
        pthread_mutex_unlock(&g_mx);
        if (r || !out[0]) return -1;
    }
    if (gst_media_audio_player_play(pcm, (int)(intptr_t)M.pcm[1], 0, 0)) return -2; /* our hook: the slot repair */
    if (g_slot.player && aac && ((const volatile uint8_t *)aac)[ACTIVATED] && !((const volatile uint8_t *)pcm)[ACTIVATED])
        n_active(MEDIA, 1); /* the AAC player was activated before the rescue player existed: activate it */
    pthread_mutex_lock(&g_mx);
    M.live = 1;
    pthread_mutex_unlock(&g_mx);
    return 0;
}
/* PCM bytes into the rescue player. The stock push answers 0 (taken) or -2: not taken now, kept in its list of the
 * newest 50 buffers per stream for later, after sleeping 200 ms (the first time) or 40 ms on the calling thread
 * (libaap_adplayer.so push_buffer 0x3e18: pushGstBuf_to_appsrc refuses before the activation, usleep(40000) or
 * usleep(200000), bufferingGstBuf). Taken and refused are counted apart (resc_ok, resc_wait); a refusal is a
 * "media started" refusal only between a Start and a Stop (rescue rule). */
static int rescue_push(const uint8_t *d, size_t n, long long now)
{
    pthread_mutex_lock(&g_mx);
    void *pcm = M.pcm[0];
    int hp = (int)(intptr_t)M.pcm[1];
    pthread_mutex_unlock(&g_mx);
    if (!pcm) return -2;
#ifdef WAA_RESCUE_REFUSE /* the gates' fault build: a rescue player the car never takes (the stock refusal's sleep) */
    (void)hp; (void)d; (void)n;
    usleep(40000);
    int r = -2;
#else
    int r = n_push(pcm, hp, d, n, 0, 0);
#endif
    int e = errno;
    pthread_mutex_lock(&g_mx);
    if (!r) {
        S.resc_ok++;
        M.r_run = 0;
    } else {
        S.resc_wait++;
        C.own_wait++;
        if (M.running) {
            if (!M.r_run) M.r_first = now;
            M.r_run++;
        }
    }
    count_locked(&C.rescued, 0); /* published at most ~1/s */
    pthread_mutex_unlock(&g_mx);
    errno = e;
    return r;
}

/* the own pipeline's appsink: each decoded buffer (48 kHz/16/2) into the rescue player. On the pipeline's streaming
 * thread (appsrc's task: aacparse, beepdec, audioresample and this callback all run on it; no queue element); no stock
 * mutex held, ours only around the counts. */
static int own_buffer(void *sink, void *user)
{
    (void)user;
    void *buf = G.sink_pull(sink);
    if (!buf) return 0;
    const uint8_t *d = *(const uint8_t *const *)((const uint8_t *)buf + 0x10); /* GstBuffer data, size (0.10) */
    uint32_t n = *(const uint32_t *)((const uint8_t *)buf + 0x14);
    long long now = mono_ms(), cpu = waa_thread_cpu_us();
    pthread_mutex_lock(&g_mx);
    int first_cb = !M.o_thread_seen;
    M.o_thread_seen = 1;
    pthread_mutex_unlock(&g_mx);
    char sched[16] = "";
    unsigned aff = 0;
    if (first_cb) { /* once per pipeline: this thread's scheduling (never above the video threads) and affinity */
        waa_own_sched(sched, sizeof sched);
        aff = waa_own_aff();
    }
    pthread_mutex_lock(&g_mx);
    if (first_cb) {
        memcpy(S.own_sched, sched, sizeof S.own_sched);
        S.own_aff = aff;
    }
    int first = S.own_first_ms < 0 && M.first_ms;
    C.own_pcm += n;
    M.o_out += n;
    M.o_wout += n;
    M.o_cpu_us = (unsigned long long)cpu;
    if (first) { S.own_first_ms = now - M.first_ms; publish_locked(); }
    pthread_mutex_unlock(&g_mx);
    if (n) rescue_push(d, n, now);
    G.mini_unref(buf);
    return 0; /* GST_FLOW_OK */
}

/* g_mx NOT held. The pipeline to NULL and released (Stop, switch, deinit); what it held undecoded is dropped. */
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
    S.cpu_us += M.o_cpu_us;
    M.o_cpu_us = 0;
    M.o_thread_seen = 0;
    own_base_locked();
    g_dirty = 1;
    pthread_mutex_unlock(&g_mx);
}
/* g_mx NOT held. 0 the pipeline runs, -1 it could not be built (the caller switches to stock) */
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
    if (!src || !sink) {
        if (src) G.object_unref(src);
        if (sink) G.object_unref(sink);
        G.object_unref(pipe);
        return -1;
    }
    void *cbs[8] = {0, 0, (void *)own_buffer, 0, 0, 0, 0, 0}; /* GstAppSinkCallbacks: eos, new_preroll, new_buffer */
    G.sink_set_callbacks(sink, cbs, 0, 0);
    void *bus = G.get_bus(pipe);
    pthread_mutex_lock(&g_mx);
    M.pipe = pipe; M.src = src; M.sink = sink; M.bus = bus;
    own_base_locked();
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
/* The stock path from this unit on, in the same session: the own pipeline goes, the rescue player is stopped (on the
 * helper thread), the AAC player is put back in the slot and started by AudioActive only when the audio manager had
 * granted the media stream (the rescue or the AAC player activated): a withheld activation stays withheld. */
static void switch_to_stock(void *aac, const char *why, unsigned wu, unsigned long long wo)
{
    own_destroy();
    pthread_mutex_lock(&g_mx);
    void *pcm = M.pcm[0];
    int hp = (int)(intptr_t)M.pcm[1];
    int granted = (pcm && M.live && ((const volatile uint8_t *)pcm)[ACTIVATED]) ||
                  (aac && ((const volatile uint8_t *)aac)[ACTIVATED]);
    int live = M.live;
    M.live = 0;
    M.path = PATH_STOCK;
    S.path = PATH_STOCK;
    S.switched = 1;
    S.switch_why = why;
    S.win_units = wu;
    S.win_out = wo;
    stock_base_locked();
    publish_locked();
    pthread_mutex_unlock(&g_mx);
    if (live) rescue_stop_async(pcm, hp);
    if (!g_slot.player) return;
    pthread_mutex_lock(g_slot.mx);
    int move = *g_slot.valid && *g_slot.player != aac;
    if (move) *g_slot.player = aac;
    pthread_mutex_unlock(g_slot.mx);
    if (granted) n_active(MEDIA, 1); /* starts the slot's player, the AAC player (a no-op when it plays already) */
}
/* One ADTS frame (or the phone's own ADTS) of the AAC player p, routed by the session's path; raw: the unit's payload
 * size (the silence rule). Returns what the caller returns to aap_service (0: taken). */
static int deliver(void *p, int hi, const uint8_t *f, size_t n, size_t raw, uint32_t lo, uint32_t th, long long now)
{
    pthread_mutex_lock(&g_mx);
    int path = M.path, offer = g_offer == 1;
    if (offer && path == PATH_NONE) {
        M.aac = p;
        M.first_ms = now;
        const uint32_t *c = player_cfg(p);
        if (c) memcpy(M.dev, (const char *)(c + 5), sizeof M.dev - 1);
    }
    int rebuild = path == PATH_OWN && !M.src; /* after a Stop: the pipeline again, the rescue player played again */
    pthread_mutex_unlock(&g_mx);
    if (offer && (path == PATH_NONE || rebuild)) { /* the session's first unit, or the first after a Stop */
        int first = path == PATH_NONE, rl = rescue_live(), ok = !rl && !own_create();
        pthread_mutex_lock(&g_mx);
        if (ok) M.path = S.path = path = PATH_OWN;
        if (!ok) C.own_err++;
        if (first) publish_locked();
        pthread_mutex_unlock(&g_mx);
        if (!ok) {
            switch_to_stock(p, rl == -2 ? "rescue" : "own-build", 0, 0);
            path = PATH_STOCK;
        }
    }
    if (path == PATH_OWN) {
        int bad = own_error();
        pthread_mutex_lock(&g_mx);
        if (bad) C.own_err++;
        unsigned dec = (unsigned)(M.o_out / UNIT_PCM), backlog = M.o_fed > dec ? M.o_fed - dec : 0;
        const char *why = bad ? "own-error"
                        : M.r_run >= RESC_RUN || (M.r_run && now - M.r_first >= RESC_MS) ? "rescue"
                        /* once the pipeline gave PCM (before it, the decoder may still be loading its codec library
                         * from flash: the 141-unit window below is the bound then) */
                        : M.o_out && backlog >= BACKLOG_MAX ? (M.r_run ? "rescue" : "own-stall") /* refusals stall it */
                        : M.o_wfed >= WIN_OWN && M.o_wout * 2 < (unsigned long long)WIN_OWN * UNIT_PCM ? "own-noout" : 0;
        unsigned wu = !why ? 0 : why[0] == 'r' ? M.r_run : why[4] == 's' ? backlog : M.o_wfed;
        unsigned long long wo = why && why[4] == 'n' ? M.o_wout : M.o_out;
        if (!why && M.o_wfed >= WIN_OWN) { M.o_wfed = 0; M.o_wout = 0; } /* a healthy window: the next one */
        void *src = M.src;
        pthread_mutex_unlock(&g_mx);
        if (!why && src) {
            long long c0 = waa_thread_cpu_us();
            void *b = G.buffer_new_and_alloc((unsigned)n);
            int flow = -1;
            if (b) {
                memcpy(*(uint8_t **)((uint8_t *)b + 0x10), f, n);
                flow = G.src_push(src, b); /* takes the buffer; appsrc never blocks (block=false): BACKLOG_MAX bounds it */
            }
            long long c1 = waa_thread_cpu_us();
            pthread_mutex_lock(&g_mx);
            S.cpu_us += (unsigned long long)(c1 > c0 ? c1 - c0 : 0);
            if (!flow) {
                M.o_fed++;
                M.o_wfed++;
                if (backlog + 1 > S.own_q_max) S.own_q_max = backlog + 1;
                count_locked(&C.own_units, now);
            } else {
                C.own_err++;
            }
            pthread_mutex_unlock(&g_mx);
            if (!flow) return 0;
            why = "own-error";
        }
        switch_to_stock(p, why ? why : "own-error", wu, wo); /* in the same session: this unit goes the stock way */
        path = PATH_STOCK;
    }
    int r = n_push(p, hi, f, n, lo, th);
    if (path == PATH_STOCK && offer) {
        pthread_mutex_lock(&g_mx);
        if (!M.s_base) stock_base_locked();
        if (!r && raw > SILENT_MAX) M.s_units++; /* only accepted, non-silent units fill the window */
        unsigned long long frames = g_alsa_frames;
        /* the first window after a baseline allows the decoder 141 units (3 s of media) to load and prime: an idle
         * stock decoder reads its codec library at its first unit (seconds under flash stalls; 1-3 s under qemu) */
        unsigned owed = M.s_units - (M.s_first ? WIN_OWN : 0);
        const char *why = M.s_err ? "stock-error"
                        : M.s_units < WIN_STOCK ? 0
                        : !M.s_playing ? "stock-noplay"
                        : frames * 2 < (unsigned long long)owed * UNIT_FRAMES_STOCK ? "stock-noout" : 0;
        if (why) verdict_locked("aac-dead", why, M.s_units, frames, now);
        else if (M.s_units >= WIN_STOCK) { M.s_units = 0; M.s_first = 0; g_alsa_frames = 0; } /* healthy: the next */
        pthread_mutex_unlock(&g_mx);
    }
    return r;
}
/* PCM sent into the AAC sink: played through the rescue player (path pcm) */
static int pcm_into_aac(void *p, const uint8_t *d, size_t n, long long now)
{
    pthread_mutex_lock(&g_mx);
    if (!M.aac) { M.aac = p; M.first_ms = now; }
    int first = M.path != PATH_PCM;
    if (first && M.pipe) first = 2;
    M.path = S.path = PATH_PCM;
    pthread_mutex_unlock(&g_mx);
    if (first == 2) own_destroy();
    if (rescue_live()) return -2;
    if (first) { /* published at the change of path */
        pthread_mutex_lock(&g_mx);
        publish_locked();
        pthread_mutex_unlock(&g_mx);
    }
    return rescue_push(d, n, now);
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
        M.running = 1;
        M.r_run = 0;
        if (p == M.aac && M.path == PATH_STOCK) M.s_base = 0; /* a fresh stock observation from this Start's unit */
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
        int r = deliver(p, hi, data, size, size > 7 ? size - 7 : 0, ts_lo, ts_hi, now);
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
    int r = deliver(p, hi, buf, total, size, ts_lo, ts_hi, now); /* copied by the stock push (or ours) before it returns */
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
        if (type == GST_MESSAGE_ERROR) {
            count(&C.errors);
            /* the stock path's own error: its player, while it is the session's path, between a Start and a Stop,
             * after this window's first accepted unit. The idle AAC player's EOS/parser error at a Stop while the own
             * path runs, and an error a Stop left behind, never count (SPEC2 principle 3) */
            unsigned long long ts;
            memcpy(&ts, (const uint8_t *)msg + MSG_TIME, sizeof ts);
            struct timespec t;
            syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
            unsigned long long mono = (unsigned long long)t.tv_sec * 1000000000ull + (unsigned long long)t.tv_nsec;
            pthread_mutex_lock(&g_mx);
            /* posted before the baseline (gst_util_get_timestamp: the monotonic clock, or the wall clock on a build
             * without one): a Stop's error dispatched late */
            int stale = ts <= mono + 60000000000ull ? ts < M.s_mono_ns : ts < M.s_real_ns;
            if (w->player == M.aac && M.path == PATH_STOCK && M.running && M.s_base && !stale) M.s_err++;
            pthread_mutex_unlock(&g_mx);
        } else if (type == GST_MESSAGE_STATE_CHANGED && src && src == *(void *const *)w->player && n_parse) {
            int old = 0, now = 0, pending = 0;
            n_parse(msg, &old, &now, &pending);
            pthread_mutex_lock(&g_mx);
            int k = find_locked(w->player);
            if (k >= 0) g_p[k].now_playing = now == GST_STATE_PLAYING;
            if (now == GST_STATE_PLAYING && w->player == M.aac && M.path == PATH_STOCK) M.s_playing = 1;
            pthread_mutex_unlock(&g_mx);
            if (now == GST_STATE_PLAYING) count(&C.playing);
        }
    }
    return w->orig(bus, msg, w->player);
}
/* g_mx NOT held: a session's first media player (AAC or PCM media; not our rescue player) begins a new session */
static void session_open(void *user, int kind)
{
    pthread_mutex_lock(&g_mx);
    int rescue = g_rescue_building && pthread_equal(g_rescue_thread, pthread_self());
    int fresh = !rescue && !S.open, stale = !rescue && kind == KIND_AAC && M.aac && M.aac != user;
    pthread_mutex_unlock(&g_mx);
    if (rescue) return;
    if (stale) { /* an AAC player went without our deinit hook (Fable N7): nothing of it is kept */
        own_destroy();
        stopper_join();
        pthread_mutex_lock(&g_mx);
        memset(&M, 0, sizeof M);
        pthread_mutex_unlock(&g_mx);
    }
    if (!fresh) return;
    pthread_mutex_lock(&g_mx);
    int req = g_advert_req, retry = g_offer == 1 && g_advert != req;
    pthread_mutex_unlock(&g_mx);
    int adv = retry && waa_aap_exe() ? waa_advert(req) : -1; /* a list change that failed: again at a session's start */
    pthread_mutex_lock(&g_mx);
    if (adv >= 0) g_advert = adv;
    unsigned sess = S.sess + 1;
    memset(&S, 0, sizeof S);
    S.sess = sess;
    S.open = 1;
    S.own_first_ms = S.first_write_ms = -1;
    S.switch_why = "-";
    strcpy(S.own_sched, "-");
    publish_locked();
    pthread_mutex_unlock(&g_mx);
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

/* ---- the media ALSA output in an AAC offer: first sound, underruns, and the stock path's frames ------------ */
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
    if (g_offer == 1 && M.first_ms && n_pcm_name && n_f2b && buf) { /* hints: read without the lock */
        const char *nm = n_pcm_name(pcm);
        if (nm && !strcmp(nm, M.dev[0] ? M.dev : "androidautoMainAudio")) {
            if (r == -EPIPE) __sync_fetch_and_add(&S.xrun, 1);
            /* sound only: the sink writes silence of its own while nothing decoded reaches it */
            long b = r > 0 ? n_f2b(pcm, r) : 0, i = 0;
            const uint8_t *d = buf;
            while (i < b && !d[i]) i++;
            if (i < b) {
                if (g_alsa_count) g_alsa_frames += (unsigned long long)r;
                if (S.first_write_ms < 0) {
                    pthread_mutex_lock(&g_mx);
                    if (S.first_write_ms < 0 && M.first_ms) S.first_write_ms = mono_ms() - M.first_ms;
                    pthread_mutex_unlock(&g_mx);
                }
            }
        }
    }
    errno = e;
    return r;
}

/* ---- Stop and deinit of the session's AAC player: the own pipeline and the rescue player follow --------------- */
/* Stop (the phone's pause, a mute press on this car): the own pipeline goes (rebuilt at the next unit: no stale audio
 * after a Start; a fresh own window), the rescue player is stopped on the helper thread, the stock window ends (a
 * fresh one at the next Start). The path, the counts and the verdict stay for the session. */
EXPORT int gst_media_audio_player_stop(void *p, int hi)
{
    if (!n_stop) return 1;
    int e = errno;
    pthread_mutex_lock(&g_mx);
    int k = find_locked(p);
    if (k >= 0 && g_p[k].kind == KIND_AAC) M.running = 0;
    int mine = p && p == M.aac;
    void *pcm = mine && M.live ? M.pcm[0] : 0;
    int hp = (int)(intptr_t)M.pcm[1];
    if (mine) {
        M.live = 0;
        M.s_base = 0;
        g_alsa_count = 0;
    }
    pthread_mutex_unlock(&g_mx);
    if (mine) own_destroy();
    if (pcm) rescue_stop_async(pcm, hp);
    errno = e;
    return n_stop(p, hi);
}
/* deinit (the session's end): the own pipeline and the rescue player go BEFORE the stock AAC player; the session's
 * values stay published until the next session's first media player */
EXPORT int gst_media_audio_player_deinit(void *p, int hi)
{
    if (!n_deinit) return 1;
    int e = errno;
    pthread_mutex_lock(&g_mx);
    int k = find_locked(p), media = k >= 0 && g_p[k].kind != KIND_NONE;
    int mine = p && p == M.aac;
    void *pcm = mine ? M.pcm[0] : 0;
    int hp = (int)(intptr_t)M.pcm[1];
    pthread_mutex_unlock(&g_mx);
    if (mine) {
        own_destroy();
        stopper_join();
        if (pcm) n_deinit(pcm, hp);
        pthread_mutex_lock(&g_mx);
        g_alsa_count = 0;
        memset(&M, 0, sizeof M); /* the next session starts from nothing; the counts and the verdict stay */
        pthread_mutex_unlock(&g_mx);
    }
    if (media) {
        pthread_mutex_lock(&g_mx);
        S.open = 0;
        publish_locked();
        pthread_mutex_unlock(&g_mx);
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
