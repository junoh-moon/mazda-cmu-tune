/* vidmon: measurement of the stock VIDEO path in aap_service (NA 74.00.324A), part of libwaa-aacfix.so
 * (aacfix.c is the audio adapter). See README.md "Video measurement", "Decoded-picture catch-up" and
 * "Decoder display drop".
 *
 * Each interposed player call forwards its arguments and return value. A missing definition returns the stock failure
 * code. The stock video path (libaap_vdplayer.so, checked in its disassembly):
 *   aap_service -> aap_plat_vplayer_process_data(handle, data, size, u64 ts) -> (its PLT)
 *   gst_media_video_player_appsrc_push_buffer(player, hi, data, size, u64 ts): copies the bytes into a
 *     new GstBuffer and gst_app_src_push_buffer; 0 pushed, 1 failed. One call per video message.
 *   gst_media_video_player_play(player, hi), gst_media_video_player_deinit(player, hi): 1 on a null
 *     handle. The pipeline (gst_media_video_player_init): appsrc ! queue ! capsfilter ! vpudec !
 *     mfw_v4lsink, the sink made by gst_element_factory_make("mfw_v4lsink", ...) through its PLT.
 * Hooks:
 *   gst_media_video_player_appsrc_push_buffer  the arrival of a frame (before the stock push): its
 *       time, size and whether its first slice NAL is an IDR/SPS (a key frame). The u64 ts is not read: the
 *       stock receiver puts its own dequeue time there, not the phone's (and the stock push does not use it)
 *   gst_element_factory_make                   for the factory "mfw_v4lsink" only: a buffer probe on the
 *       new sink's "sink" pad that admits decoded frames and discards a waiting picture on its successor.
 *       For the factory "vpudec" (the i.MX decoder) only: its property framedrop set FALSE; any other
 *       factory: untouched
 *   gst_media_video_player_play                a (re)start: the next frame closes no gap
 *   gst_media_video_player_stop                cancel a waiting delivery before the stock pipeline goes NULL
 *   gst_media_video_player_deinit              the session's end: ended=1, the record kept aside for the
 *       publisher (E); the next frame or play starts a new record (sid+1)
 * Per frame: one clock read and a few additions under a mutex. The state file /tmp/waa-aac/video (one
 * line, replaced by rename) is written by a publisher thread for the first arrival of each new second, at a play and
 * at a deinit: the hooks only wake it (the arrival hook after the stock push); at most about once a second, outside
 * that mutex (write_snap). No stock thread writes it or waits for it. The daemon reads it (waa/daemon/video.c). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#define PUB_STACK ((size_t)(64 * 1024 > PTHREAD_STACK_MIN ? 64 * 1024 : PTHREAD_STACK_MIN))

#define EXPORT __attribute__((visibility("default")))
#define VD_LIB "libaap_vdplayer.so"
#define GST_LIB "libgstreamer-0.10.so.0"
#define GOBJ_LIB "libgobject-2.0.so.0"
#define GLIB_LIB "libglib-2.0.so.0"
enum { SECS = 64, RECENT = 128, WORST = 10, BIG = 32768 };
enum { CATCH_MIN = 4, CATCH_MAX = 11, BUNCH_MS = 33, HOLD_MS = 34, RECOVERY_MS = 100 };
#ifndef VIDMON_LINE /* the state line's buffer; only the host test (waa/tests/aacfix/host_video.c) makes it smaller */
#define VIDMON_LINE 8192
#endif

typedef int (*vpush_fn)(void *, int, const uint8_t *, size_t, uint32_t, uint32_t);
typedef int (*vcall_fn)(void *, int, int, int);
typedef int (*vstop_fn)(void *, int);
typedef void *(*make_fn)(const char *, const char *);
typedef void *(*pad_fn)(void *, const char *);
typedef unsigned long (*probe_fn)(void *, void *, void *);
typedef void (*unref_fn)(void *);
typedef void *(*ref_fn)(void *);
typedef int (*chain_fn)(void *, void *);
typedef void *(*findprop_fn)(void *, const char *);
typedef void (*gobj_fn)(void *, const char *, ...);
static vpush_fn n_push;
static vcall_fn n_play, n_deinit;
static vstop_fn n_stop;
static make_fn n_make;
static pad_fn n_pad;
static probe_fn n_probe, n_event_probe;
static ref_fn n_pad_ref, n_buf_ref;
static unref_fn n_unref, n_buf_unref;
static void (*n_stream_lock)(void *), (*n_stream_unlock)(void *);
static chain_fn n_chain;
static findprop_fn n_find;
static gobj_fn n_set, n_get;
static unsigned g_probes; /* display probes installed since the last deinit: this session's sink (v_mx) */
static void *g_sink_pad; /* identity only, owned by the sink */
static int g_events; /* flush probe installed on this sink */
static int g_probe_failed; /* a sink was created without a probe (v_mx) */
/* the decoder's display drop since the last deinit (v_mx): no decoder made, framedrop set FALSE, no such property,
 * not done (a GObject call missing or the property still TRUE) */
enum { VD_NONE, VD_OFF, VD_MISS, VD_ERROR };
static const char *const vdrop_word[] = {"-", "off", "miss", "error"};
static unsigned g_vdrop;

struct gap { long long at, quiet, lag; unsigned gap, size, bf, bb, af, ab, key; };
struct side { unsigned frames, g100, g250, g500, max, n; long long at, prev; struct gap w[WORST]; };
/* the busiest 500 ms of a clock minute: first arrival, frames, bytes, arrival span */
struct burst { long long minute, at; unsigned frames, bytes, arrive; };
/* A power-of-two ring: one mask per arrival, no hardware unsigned divide on the Cortex-A9. */
enum { SHORT_MINUTES = 4, SHORT_BINS = 8, SHORT_SAMPLES = 4 };
struct short_sample { unsigned short end_ms, gap_ms; }; /* end relative to its minute */
struct short_minute {
    long long minute;
    unsigned bins[SHORT_BINS], n;
    uint32_t random;
    struct short_sample samples[SHORT_SAMPLES];
};

/* Three clock minutes cover a minute reader crossing a boundary in either direction.
 * A 60 Hz sink hands off at most 3600 frames/min. Never publish a percentile of a prefix. */
enum { LAT_MINUTES = 3, LAT_FRAMES = 4096 };
struct lag_minute {
    long long start;
    unsigned n, max, stretch, peak, unmatched, stamped;
    unsigned drops, run, run_before, longest, before, after, off;
    unsigned ms[LAT_FRAMES], sorted;
};
static pthread_mutex_t v_mx = PTHREAD_MUTEX_INITIALIZER;
struct queued_input { long long at; unsigned gap, serial; };
struct picture_refs { void *pad, *buf; };
/* v_mx. Only the delivery thread uses gst_pad_chain. Once it takes the references,
 * cancellation only invalidates its admission token; the chain consumes the buffer. */
static struct {
    struct picture_refs refs;
    struct queued_input input;
    unsigned depth;
    long long until;
    int valid, chaining;
} held;
static pthread_cond_t delivery_cv;
static pthread_t delivery_thread;
static int delivery_running, delivery_busy;
struct vstate {
    unsigned sid, ended, starts, keys, fails, frame_max, disabled;
    unsigned long long bytes;
    long long first_ms, last_ms, big_ms, sec, pub_sec, asked; /* asked: the second the publisher was asked for */
    struct side in, out;
    /* Picture gaps at least 500 ms. 128 cover a full minute even at the threshold. */
    long long prev_picture;
    struct { long long at; unsigned gap; } pictures[128];
    unsigned picture_next, picture_count;
    unsigned fin[SECS], fout[SECS], bsec[SECS], msec[SECS]; /* per second: frames in/out, bytes, largest */
    unsigned near[SECS];             /* nearest sink hand-off to the second boundary, delay + 1 */
    struct burst b[2];               /* by clock minute parity */
    struct short_minute short_gaps[SHORT_MINUTES];
    /* The lag samples below are copied incrementally. The input rings stay private. */
    struct { long long t; unsigned size; } recent[RECENT]; /* the latest arrivals */
    unsigned ri, wi, wframes, wbytes; /* the 500 ms window: its oldest entry in recent, its frames and bytes */
    struct queued_input queue[RECENT];
    unsigned queue_head, queue_count, skipped_outputs, lag_slot;
    unsigned pushing, at_probe; /* one push in flight; accepted input ordinal at the last sink callback */
    unsigned ready, remaining; /* saw an empty FIFO; stale outputs left before the fixed target */
    unsigned tried, verify_next, stopped, flushing;
    long long deadline; /* nonzero while waiting for a decoded hand-off, CLOCK_MONOTONIC ms */
    long long high_since, matched_at, matched_sec;
    unsigned matched_ms;
    struct lag_minute lat[LAT_MINUTES];
};
static struct vstate V;
/* The publication (hy4 R1, Codex A03, hy4 F4): under v_mx copy the published counters and newly appended frame delays into S;
 * the line is formatted and written after v_mx is released. Every publication runs in a publisher thread of this
 * library (publisher), which the hooks only wake: the arrival hook at the first frame of a second, play (v_force) and
 * deinit (E, the ended record, copied under v_mx before a next frame can start the next record). No stock thread
 * formats or writes the file or waits for it; a publisher that falls behind misses a second, never E. p_mx (taken
 * before v_mx; a hook takes it only with a try-lock, in the fallback without the thread) keeps one publication at a
 * time and S and the line with it. */
static pthread_mutex_t p_mx = PTHREAD_MUTEX_INITIALIZER;
static int q_want; /* atomic futex word: publication requested */
static pthread_once_t q_once = PTHREAD_ONCE_INIT;
static int q_running; /* the publisher thread exists (set once, before the first wake-up) */
static struct vstate S, E;
static unsigned s_probes, e_probes, s_vdrop, e_vdrop;
int waa_state_write(const char *name, const char *buf, size_t n); /* state.c */
static int e_pending, v_force; /* v_mx: E waits for its publication; a play asked for one */

static long long mono_ms(void)
{
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
/* At a spacing of >500 ms only the latest two windows can still be
 * open. 144 slots cover over 72 seconds even at that rate. v_mx protects
 * the ring; the publisher alone owns the snapshot and formats outside it. */
enum { INPUT_KEEP = 144, SINK_PENDING = -2 };
struct input_episode {
    long long at;
    uint64_t picture; /* video record and serial of the first arrival */
    int first, hand, count[2], gap[2], last[2];
};
static struct input_episode inputs[INPUT_KEEP];
static unsigned input_head, input_n;
static long long last_send = -1000, published_input = -1;
static unsigned input_missed, published_missed;

/* Setting the word before waking makes requests survive a racing wait.
 * The stock input path never waits on a lock, the futex or the publisher. */
static void publish_signal(void)
{
    if (!__atomic_exchange_n(&q_want, 1, __ATOMIC_RELEASE))
        syscall(SYS_futex, &q_want, FUTEX_WAKE_PRIVATE, 1);
}

/* The two callbacks share v_mx. Count real decoder callbacks here, before
 * catch-up may hold a buffer; a timed second visit of that buffer is not a decode. */
enum { START_INPUTS = 8, START_KEEP = 16 };
struct start_trace {
    long long at;
    int pre, callbacks;
    unsigned n;
    struct { uint32_t types; unsigned char size, outcome; } input[START_INPUTS];
};
static struct start_trace current_start, start_history[START_KEEP];
static unsigned starts_saved, starts_published;
static int start_accepted, start_closed;

/* Stop can be the last event for minutes. Keep these edges out of the frame file:
 * its publication age is an input to video-window recovery. All changes hold v_mx. */
static struct play_history {
    unsigned sid, count;
    long long from[START_KEEP], to[START_KEEP];
} plays;
static unsigned play_revision, play_published;
static long long stop_during_play;

static void play_begin(long long at)
{
    unsigned i = plays.count ? (plays.count - 1) % START_KEEP : 0;
    if (plays.count && !plays.to[i]) return;
    if (!plays.count || plays.to[i] != at) {
        i = plays.count++ % START_KEEP;
        plays.from[i] = at;
    }
    plays.to[i] = stop_during_play >= at ? stop_during_play : 0;
    play_revision++;
}

static void play_end(long long at)
{
    stop_during_play = at;
    if (!plays.count) return;
    unsigned i = (plays.count - 1) % START_KEEP;
    if (!plays.to[i] && at >= plays.from[i]) {
        plays.to[i] = at;
        play_revision++;
        publish_signal();
    }
}

static void publish_plays(void)
{
    pthread_mutex_lock(&v_mx);
    unsigned revision = play_revision;
    if (revision == play_published) {
        pthread_mutex_unlock(&v_mx);
        return;
    }
    struct play_history h = plays;
    pthread_mutex_unlock(&v_mx);
    char buf[START_KEEP * 44 + 40];
    int len = sprintf(buf, "%d %u ", (int)getpid(), h.sid);
    unsigned first = h.count > START_KEEP ? h.count - START_KEEP : 0;
    for (unsigned n = first; n < h.count; n++) {
        unsigned i = n % START_KEEP;
        len += sprintf(buf + len, "%s%lld/%lld", n == first ? "" : ",", h.from[i], h.to[i]);
    }
    buf[len++] = '\n';
    if (!waa_state_write("video-play", buf, (size_t)len)) play_published = revision;
}

static void close_start(void)
{
    if (!current_start.at) return;
    start_closed = 1;
    if (start_accepted) {
        start_history[starts_saved++ % START_KEEP] = current_start;
        current_start.at = 0;
        publish_signal();
    }
}

/* A short Play has no next input to close its last interval. A positive
 * callback is certain already; distinguish a truncated interval from a zero. */
static void end_start(void)
{
    if (current_start.at && !start_closed && current_start.n &&
        !current_start.input[current_start.n - 1].outcome)
        current_start.input[current_start.n - 1].outcome = 2;
    close_start();
}

/* Search the entire message only for the first eight inputs. Both Annex B
 * prefixes end in 00 00 01. An escaped 00 00 03 01 is payload. */
static uint32_t start_types(const uint8_t *d, size_t n)
{
    size_t i = 0;
    while (i < n && !d[i]) i++;
    if (i < 2 || i == n || d[i] != 1) return 0;
    uint32_t types = 0;
    for (; i + 1 < n; i++)
        if (d[i] == 1 && !d[i - 1] && !d[i - 2])
            types |= UINT32_C(1) << (d[++i] & 31);
    return types;
}

static void start_input(const uint8_t *d, size_t n)
{
    if (!current_start.at || start_closed) return;
    if (current_start.n == START_INPUTS) {
        close_start();
        return;
    }
    unsigned i = current_start.n++;
    current_start.input[i].types = start_types(d, n);
    current_start.input[i].size = n < 256 ? 0 : n < 4096 ? 1 : 2;
    current_start.input[i].outcome = g_probes == 1 && !g_probe_failed ? 0 : 2;
}

static void start_decode(void)
{
    if (!current_start.at || start_closed) return;
    if (!current_start.n) {
        if (current_start.pre >= 0) current_start.pre++;
    } else {
        current_start.callbacks++;
        current_start.input[current_start.n - 1].outcome = 1;
        if (current_start.n == START_INPUTS) close_start();
    }
}

/* Keep the usual NAL sets readable. Dense sets take exactly eight hex digits
 * (a decimal list of up to three types always has either a plus or <=2 digits). */
static int format_types(char *out, uint32_t mask)
{
    if (!mask) { *out = '-'; return 1; }
    if (__builtin_popcount(mask) > 3) return sprintf(out, "%08x", (unsigned)mask);
    int len = 0;
    while (mask) {
        int type = __builtin_ctz(mask);
        len += sprintf(out + len, "%s%d", len ? "+" : "", type);
        mask &= mask - 1;
    }
    return len;
}

/* Existing publisher, outside the player callbacks. A single atomic tmpfs
 * replacement retains rapid Plays for the daemon's next sample. */
static void publish_starts(void)
{
    struct start_trace snap[START_KEEP];
    pthread_mutex_lock(&v_mx);
    unsigned saved = starts_saved;
    unsigned count = saved < START_KEEP ? saved : START_KEEP;
    if (saved != starts_published)
        for (unsigned i = 0; i < count; i++)
            snap[i] = start_history[(saved - count + i) % START_KEEP];
    pthread_mutex_unlock(&v_mx);
    if (saved == starts_published) return;
    char buf[START_KEEP * 128];
    int len = 0;
    for (unsigned i = 0; i < count; i++) {
        const struct start_trace *s = &snap[i];
        len += sprintf(buf + len, "%lld %d ", s->at, s->pre);
        if (!s->n) buf[len++] = '-';
        for (unsigned j = 0; j < s->n; j++) {
            if (j) buf[len++] = ',';
            buf[len++] = "smlSMLuvw"[3 * s->input[j].outcome + s->input[j].size];
            len += format_types(buf + len, s->input[j].types);
        }
        len += sprintf(buf + len, " %d\n", s->callbacks);
    }
    if (!waa_state_write("video-starts", buf, (size_t)len)) starts_published = saved;
}

void waa_driver_input(void)
{
    if (pthread_mutex_trylock(&v_mx)) {
        __atomic_fetch_add(&input_missed, 1, __ATOMIC_RELAXED);
        publish_signal();
        return;
    }
    long long now = mono_ms();
    int start = now - last_send > 500;
    last_send = now;
    if (start) {
        int sink = SINK_PENDING;
        if (g_probe_failed || g_probes > 1) sink = -1;
        else if (g_probes == 1) sink = 0;
        inputs[input_head] = (struct input_episode){.at = now, .first = -1, .hand = -1,
            .count = {0, sink}};
        input_head = (input_head + 1) % INPUT_KEEP;
        if (input_n < INPUT_KEEP) input_n++;
    }
    pthread_mutex_unlock(&v_mx);
    if (start) publish_signal();
}

static void input_frame(long long now, int sink, uint64_t picture)
{
    if (!input_n || now - last_send >= 1000) return;
    for (unsigned i = 0; i < input_n && i < 2; i++) {
        struct input_episode *e = &inputs[(input_head + INPUT_KEEP - 1 - i) % INPUT_KEEP];
        long long dt = now - e->at;
        if (dt >= 1000) break;
        if (dt < 0) continue;
        if (!sink && !e->count[0]) {
            e->first = (int)dt;
            e->picture = picture;
        }
        if (sink && e->hand < 0 && e->picture && (picture >> 32) == (e->picture >> 32) &&
            picture >= e->picture) e->hand = (int)dt;
        if (e->count[sink] < 0) continue;
        e->count[sink]++;
        int gap = (int)dt - e->last[sink];
        if (gap > e->gap[sink]) e->gap[sink] = gap;
        e->last[sink] = (int)dt;
    }
}

/* v_mx held. A sink arriving inside an open window completes its
 * coverage only if every sink was observable. */
static void input_sink_probe(unsigned long id)
{
    if (id) g_probes++;
    else g_probe_failed = 1;
    if (current_start.at && !start_closed && (g_probe_failed || g_probes > 1)) {
        if (!current_start.n) current_start.pre = -1;
        else if (!current_start.input[current_start.n - 1].outcome)
            current_start.input[current_start.n - 1].outcome = 2;
    }
    if (!input_n) return;
    long long now = mono_ms();
    for (unsigned i = 0; i < input_n && i < 2; i++) {
        struct input_episode *e = &inputs[(input_head + INPUT_KEEP - 1 - i) % INPUT_KEEP];
        if (now - e->at >= 1000) break;
        if (g_probe_failed || g_probes > 1) e->count[1] = -1;
        else if (e->count[1] == SINK_PENDING) e->count[1] = 0;
    }
}

/* p_mx held. Publish completed windows only. The deadline wakes the existing
 * worker once even when a button is followed by a completely silent player. */
static long long publish_inputs(void)
{
    static struct input_episode snap[INPUT_KEEP];
    static char text[INPUT_KEEP * 80 + 40];
    unsigned n = 0;
    long long next = 0;
    pthread_mutex_lock(&v_mx);
    unsigned missed = __atomic_load_n(&input_missed, __ATOMIC_RELAXED);
    if (input_n) {
        long long now = mono_ms();
        unsigned count = input_n, oldest = (input_head + INPUT_KEEP - count) % INPUT_KEEP;
        while (count) {
            long long end = inputs[(oldest + count - 1) % INPUT_KEEP].at + 1000;
            if (end <= now) break;
            next = end;
            count--;
        }
        if (count && (missed != published_missed ||
                      inputs[(oldest + count - 1) % INPUT_KEEP].at > published_input))
            for (unsigned i = 0; i < count; i++) {
                const struct input_episode *e = &inputs[(oldest + i) % INPUT_KEEP];
                if (now - e->at <= 72000) snap[n++] = *e;
            }
    }
    pthread_mutex_unlock(&v_mx);
    if (n || missed != published_missed) {
        int pos = snprintf(text, sizeof text, "input1 %d %u\n", (int)getpid(), missed);
        for (unsigned i = 0; i < n; i++) {
            struct input_episode *e = &snap[i];
            for (unsigned k = 0; k < 2; k++)
                if (1000 - e->last[k] > e->gap[k]) e->gap[k] = 1000 - e->last[k];
            pos += snprintf(text + pos, sizeof text - pos, "%lld %d %d %d %d %d %d\n",
                            e->at, e->first, e->hand, e->count[0], e->count[1] < 0 ? -1 : e->count[1],
                            e->gap[0], e->count[1] < 0 ? -1 : e->gap[1]);
        }
        if (!waa_state_write("inputs", text, (size_t)pos)) {
            if (n) published_input = snap[n - 1].at;
            published_missed = missed;
        }
    }
    return next;
}
static void *next_of(const char *lib, const char *name)
{
    void *p = dlsym(RTLD_NEXT, name);
    if (!p) {
        void *h = dlopen(lib, RTLD_NOW | RTLD_NOLOAD);
        p = h ? dlsym(h, name) : 0;
        if (h) dlclose(h);
    }
    return p;
}
/* The pinned receiver starts the publisher from input_hook's default-priority
 * constructor. Its one-time worker check needs the stock pad functions first. */
__attribute__((constructor(200))) static void vresolve(void)
{
    int e = errno;
    n_push = (vpush_fn)next_of(VD_LIB, "gst_media_video_player_appsrc_push_buffer");
    n_play = (vcall_fn)next_of(VD_LIB, "gst_media_video_player_play");
    n_stop = (vstop_fn)next_of(VD_LIB, "gst_media_video_player_stop");
    n_deinit = (vcall_fn)next_of(VD_LIB, "gst_media_video_player_deinit");
    n_make = (make_fn)next_of(GST_LIB, "gst_element_factory_make");
    n_pad = (pad_fn)next_of(GST_LIB, "gst_element_get_static_pad");
    n_probe = (probe_fn)next_of(GST_LIB, "gst_pad_add_buffer_probe");
    n_event_probe = (probe_fn)next_of(GST_LIB, "gst_pad_add_event_probe");
    n_pad_ref = (ref_fn)next_of(GST_LIB, "gst_object_ref");
    n_buf_ref = (ref_fn)next_of(GST_LIB, "gst_mini_object_ref");
    n_buf_unref = (unref_fn)next_of(GST_LIB, "gst_mini_object_unref");
    n_chain = (chain_fn)next_of(GST_LIB, "gst_pad_chain");
    n_stream_lock = (void (*)(void *))next_of(GLIB_LIB, "g_static_rec_mutex_lock");
    n_stream_unlock = (void (*)(void *))next_of(GLIB_LIB, "g_static_rec_mutex_unlock");
    n_unref = (unref_fn)next_of(GST_LIB, "gst_object_unref");
    n_find = (findprop_fn)next_of(GOBJ_LIB, "g_object_class_find_property");
    n_set = (gobj_fn)next_of(GOBJ_LIB, "g_object_set");
    n_get = (gobj_fn)next_of(GOBJ_LIB, "g_object_get");
    V.sec = V.pub_sec = -1;
    errno = e;
}

/* H.264 Annex B: a key frame when an SPS (7) or IDR slice (5) comes before any other slice (1),
 * looking at the first 64 bytes only */
static int key_frame(const uint8_t *d, size_t n)
{
    size_t lim = n < 64 ? n : 64;
    for (size_t i = 0; i + 3 < lim; i++)
        if (!d[i] && !d[i + 1] && d[i + 2] == 1) {
            unsigned t = d[i + 3] & 31u;
            if (t == 5 || t == 7) return 1;
            if (t == 1) return 0;
            i += 2;
        }
    return 0;
}

/* The stock push has lost the receiver's codec-config work kind. Only exclude
 * complete Annex B messages made entirely of parameter sets. In particular an
 * IDR may follow an SPS/PPS well beyond the key-frame observer's 64 bytes. */
static int parameter_sets_only(const uint8_t *d, size_t n)
{
    size_t i = 0;
    while (i < n && !d[i]) i++;
    if (i < 2) return 0;
    for (;;) {
        if (n - i < 3 || d[i] != 1) return 0; /* start code, header and payload */
        unsigned header = d[i + 1], type = header & 31;
        if ((header & 0x80) || !(header & 0x60) || (type != 7 && type != 8)) return 0;
        i += 2;
        while (n - i >= 3 && (d[i] || d[i + 1] || d[i + 2] != 1)) i++;
        if (n - i < 3) return 1;
        i += 2; /* the 1 of the next start code */
    }
}

/* v_mx held: a new record after a deinit (or the first event) */
static void begin_locked(void)
{
    unsigned sid = V.sid + 1;
    memset(&V, 0, offsetof(struct vstate, lat));
    for (unsigned i = 0; i < LAT_MINUTES; i++)
        memset(&V.lat[i], 0, offsetof(struct lag_minute, ms));
    V.sid = sid;
    V.sec = V.pub_sec = -1;
    plays = (struct play_history){.sid = sid};
    play_revision++;
}
/* v_mx held: the per-second slots up to second s (zeroing the seconds without an event) */
static unsigned slot_locked(long long s)
{
    if (V.sec < 0 || s - V.sec >= SECS) {
        memset(V.fin, 0, sizeof V.fin), memset(V.fout, 0, sizeof V.fout);
        memset(V.bsec, 0, sizeof V.bsec), memset(V.msec, 0, sizeof V.msec);
        memset(V.near, 0, sizeof V.near);
    } else
        for (long long k = V.sec + 1; k <= s; k++) {
            unsigned i = (unsigned)(k % SECS);
            V.fin[i] = V.fout[i] = V.bsec[i] = V.msec[i] = V.near[i] = 0;
        }
    if (s > V.sec) V.sec = s;
    return (unsigned)(V.sec % SECS);
}
/* v_mx held: a gap of `side` ending now; returns the entry when it is among the ten longest */
static struct gap *gap_locked(struct side *x, long long now)
{
    if (!x->prev) return 0;
    unsigned g = (unsigned)(now - x->prev);
    x->g100 += g > 100, x->g250 += g > 250, x->g500 += g > 500;
    if (g > x->max) x->max = g, x->at = now;
    if (g <= 100) return 0;
    unsigned k = 0;
    if (x->n < WORST) k = x->n++;
    else {
        for (unsigned i = 1; i < WORST; i++)
            if (x->w[i].gap < x->w[k].gap) k = i;
        if (g <= x->w[k].gap) return 0;
    }
    memset(&x->w[k], 0, sizeof x->w[k]);
    x->w[k].at = now, x->w[k].gap = g, x->w[k].lag = -1;
    return &x->w[k];
}
/* v_mx held. Check the wide interval before narrowing the saved duration. */
static void short_gap(long long minute, long long now)
{
    struct short_minute *m = &V.short_gaps[(unsigned)minute & (SHORT_MINUTES - 1)];
    if (!m->random || m->minute != minute) {
        /* A multiplicative hash of the minute: adjacent small boot minutes land in different parts
         * of the xorshift stream. The old minute | 0x80000000 always evicted the third arrival. */
        uint32_t seed = (uint32_t)(minute + 1) * UINT32_C(2654435761);
        *m = (struct short_minute){.minute = minute, .random = seed ? seed : UINT32_C(0x9e3779b9)};
    }
    long long gap = V.in.prev ? now - V.in.prev : 0;
    if (gap < 96 || gap > 250) return;
    static const unsigned edge[] = {99, 101, 103, 112, 124, 149, 199};
    unsigned bin = 0;
    while (bin < sizeof edge / sizeof *edge && gap > edge[bin]) bin++;
    m->bins[bin]++;
    if (gap <= 100) return;

    /* Reservoir sampling: after the first four, every eligible gap has
     * the same chance of surviving, independent of its duration. */
    unsigned n = ++m->n, i = n - 1;
    if (n > SHORT_SAMPLES) {
        uint32_t r = m->random;
        r ^= r << 13, r ^= r >> 17, r ^= r << 5;
        m->random = r;
        i = (unsigned)(((uint64_t)r * n) >> 32);
    }
    if (i < SHORT_SAMPLES)
        m->samples[i] = (struct short_sample){(unsigned short)(now - minute * 60000), (unsigned short)gap};
}

static int by_sample_end(const void *a, const void *b)
{
    const struct short_sample *x = a, *y = b;
    return (int)x->end_ms - y->end_ms;
}

static int by_gap(const void *a, const void *b)
{
    const struct gap *x = a, *y = b;
    return x->gap < y->gap ? 1 : x->gap > y->gap ? -1 : (x->at > y->at) - (x->at < y->at);
}
static int list(char *b, size_t cap, const unsigned *v, unsigned div)
{
    int at = 0;
    for (long long k = S.sec - SECS + 1; k <= S.sec && at < (int)cap; k++) {
        unsigned x = k < 0 || S.sec < 0 ? 0 : v[k % SECS];
        at += snprintf(b + at, cap - at, "%s%u", at ? "," : "", div ? (x + div - 1) / div : x);
    }
    return at;
}
/* v_mx held. Normally copy just the samples appended in the last second.
 * A sorted prefix in S still contains exactly the same observations. */
static void copy_record(struct vstate *dst, const struct vstate *src)
{
    for (unsigned i = 0; i < LAT_MINUTES; i++) {
        struct lag_minute *d = &dst->lat[i];
        const struct lag_minute *m = &src->lat[i];
        unsigned have = dst->sid == src->sid && d->start == m->start ? d->n : 0;
        if (m->n <= LAT_FRAMES && have < m->n) {
            memcpy(d->ms + have, m->ms + have, (m->n - have) * sizeof *m->ms);
            d->sorted = 0;
        }
        memcpy(d, m, offsetof(struct lag_minute, ms));
    }
    memcpy(dst, src, offsetof(struct vstate, recent));
}
static int by_delay(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return (x > y) - (x < y);
}
/* p_mx and v_mx held: the record to publish, one attempt per second also when the write fails */
static void snap_locked(void)
{
    copy_record(&S, &V);
    s_probes = g_probes, s_vdrop = g_vdrop;
    V.pub_sec = V.sec;
}
/* p_mx held, v_mx not: S as the state line. Errors are ignored: the measurement never stands in the video's way. */
static void write_snap(void)
{
    static char b[VIDMON_LINE];
    struct gap w[WORST];
    /* The daemon parses a complete state line. Skip this publication if any field would be cut. */
#define ADD(x) do { at += (x); if (at >= (int)sizeof b - 1) return; } while (0)
    int at = 0;
    ADD(snprintf(b, sizeof b,
        "vidmon=1 pid=%d resolved=%d pub=%s probe=%u vdrop=%s sid=%u ended=%u starts=%u frames=%u out=%u bytes=%llu keys=%u "
        "fails=%u frame_max=%u gap100=%u gap250=%u gap500=%u gap_max=%u gap_at=%lld out_gap100=%u out_gap250=%u "
        "out_gap500=%u out_max=%u out_at=%lld first_ms=%lld last_ms=%lld sec=%lld fin=",
        (int)getpid(), n_push && n_play && n_deinit && n_make && n_pad && n_probe && n_unref,
        q_running ? "thread" : "edges", s_probes, vdrop_word[s_vdrop], S.sid, S.ended,
        S.starts, S.in.frames, S.out.frames, S.bytes, S.keys, S.fails, S.frame_max, S.in.g100, S.in.g250,
        S.in.g500, S.in.max, S.in.at, S.out.g100, S.out.g250, S.out.g500, S.out.max, S.out.at, S.first_ms,
        S.last_ms, S.sec));
    ADD(list(b + at, sizeof b - at, S.fin, 0));
    ADD(snprintf(b + at, sizeof b - at, " fout="));
    ADD(list(b + at, sizeof b - at, S.fout, 0));
    ADD(snprintf(b + at, sizeof b - at, " kib="));
    ADD(list(b + at, sizeof b - at, S.bsec, 1024));
    ADD(snprintf(b + at, sizeof b - at, " fmax="));
    ADD(list(b + at, sizeof b - at, S.msec, 1024));
    /* at/gap/size/before_frames/before_kib/after_frames/after_kib/key/quiet, longest first */
    memcpy(w, S.in.w, sizeof w);
    qsort(w, S.in.n, sizeof *w, by_gap);
    ADD(snprintf(b + at, sizeof b - at, " worst=%s", S.in.n ? "" : "-"));
    int latency = s_probes == 1 && s_vdrop == VD_OFF;
    for (unsigned i = 0; i < S.in.n; i++) {
        ADD(snprintf(b + at, sizeof b - at, "%s%lld/%u/%u/%u/%u/%u/%u/%u/%lld", i ? "," : "", w[i].at,
                       w[i].gap, w[i].size, w[i].bf, (w[i].bb + 1023) / 1024, w[i].af, (w[i].ab + 1023) / 1024,
                       w[i].key, w[i].quiet));
        if (latency) ADD(snprintf(b + at, sizeof b - at, "/%lld", w[i].lag));
    }
    memcpy(w, S.out.w, sizeof w);
    qsort(w, S.out.n, sizeof *w, by_gap);
    ADD(snprintf(b + at, sizeof b - at, " oworst=%s", S.out.n ? "" : "-"));
    for (unsigned i = 0; i < S.out.n; i++)
        ADD(snprintf(b + at, sizeof b - at, "%s%lld/%u", i ? "," : "", w[i].at, w[i].gap));
    ADD(snprintf(b + at, sizeof b - at, " burst="));
    for (unsigned i = 0; i < 2; i++) /* minute/at/frames/kib/arrive_ms */
        ADD(snprintf(b + at, sizeof b - at, "%s%lld/%lld/%u/%u/%u", i ? "," : "", S.b[i].minute, S.b[i].at,
                       S.b[i].frames, (S.b[i].bytes + 1023) / 1024, S.b[i].arrive));
    if (S.disabled) ADD(snprintf(b + at, sizeof b - at, " fallback=%c", S.disabled));
    ADD(snprintf(b + at, sizeof b - at, " short="));
    unsigned short_printed = 0;
    long long latest = S.last_ms / 60000;
    for (long long minute = latest - SHORT_MINUTES + 1; minute <= latest; minute++) {
        if (minute < 0) continue;
        const struct short_minute *m = &S.short_gaps[(unsigned)minute & (SHORT_MINUTES - 1)];
        if (!m->random || m->minute != minute) continue;
        ADD(snprintf(b + at, sizeof b - at, "%s%lld", short_printed++ ? ";" : "", minute));
        for (unsigned i = 0; i < SHORT_BINS; i++)
            ADD(snprintf(b + at, sizeof b - at, "/%u", m->bins[i]));
        ADD(snprintf(b + at, sizeof b - at, ":%s", m->n ? "" : "-"));
        struct short_sample sample[SHORT_SAMPLES];
        unsigned n = m->n < SHORT_SAMPLES ? m->n : SHORT_SAMPLES;
        memcpy(sample, m->samples, n * sizeof *sample);
        qsort(sample, n, sizeof *sample, by_sample_end);
        for (unsigned i = 0; i < n; i++)
            ADD(snprintf(b + at, sizeof b - at, "%s%lld/%u", i ? "," : "",
                         minute * 60000 + sample[i].end_ms, (unsigned)sample[i].gap_ms));
    }
    if (!short_printed) ADD(snprintf(b + at, sizeof b - at, "-"));
    if (latency) {
        ADD(snprintf(b + at, sizeof b - at, " lnear="));
        ADD(list(b + at, sizeof b - at, S.near, 0));
        ADD(snprintf(b + at, sizeof b - at, " lat="));
        unsigned printed = 0;
        for (long long minute = S.sec / 60 - LAT_MINUTES + 1; minute <= S.sec / 60; minute++) {
            if (minute < 0) continue;
            struct lag_minute *m = &S.lat[minute % LAT_MINUTES];
            if (m->start != minute * 60000 || !(m->n || m->peak || m->unmatched || m->drops || m->off)) continue;
            long long p50 = -1, p95 = -1;
            if (m->n && m->n <= LAT_FRAMES) {
                if (!m->sorted) qsort(m->ms, m->n, sizeof *m->ms, by_delay);
                m->sorted = 1;
                p50 = m->ms[(m->n - 1) / 2];
                p95 = m->ms[(95 * m->n - 1) / 100];
            }
            ADD(snprintf(b + at, sizeof b - at, "%s%lld/%lld/%lld/%lld/%u/%u/%u/%u/%u", printed++ ? "," : "",
                         minute, p50, p95, m->n ? (long long)m->max : -1, m->stretch, m->peak, m->unmatched,
                         m->n, m->stamped));
            if (m->drops)
                ADD(snprintf(b + at, sizeof b - at, ":%u/%u/%u/%u", m->drops, m->longest,
                             m->before, m->after));
            if (m->off) ADD(snprintf(b + at, sizeof b - at, "%s!%c", m->drops ? "" : ":", m->off));
        }
        if (!printed) ADD(snprintf(b + at, sizeof b - at, "-"));
    }
    unsigned printed_pics = 0;
    for (unsigned j = 0; j < S.picture_count; j++) {
        unsigned i = (S.picture_next + 128 - S.picture_count + j) % 128;
        if (S.last_ms - S.pictures[i].at <= 90000)
            ADD(snprintf(b + at, sizeof b - at, "%s%lld/%u", printed_pics++ ? "," : " pics=",
                         S.pictures[i].at, S.pictures[i].gap));
    }
#undef ADD
    b[at++] = '\n';
    waa_state_write("video", b, (size_t)at);
}

/* p_mx held: everything due, oldest first: an ended record (E), then the current one when its second was not
 * published yet or a play asked. Each pass takes what is due under v_mx and writes it after; a hook that asks while
 * a write runs is seen by the next pass. */
static long long publish_due(void)
{
    for (;;) {
        pthread_mutex_lock(&v_mx);
        int due = 1;
        if (e_pending) {
            copy_record(&S, &E);
            s_probes = e_probes, s_vdrop = e_vdrop;
            e_pending = 0;
        } else if (V.sid && (V.sec != V.pub_sec || v_force)) {
            snap_locked();
            v_force = 0;
        } else
            due = 0;
        pthread_mutex_unlock(&v_mx);
        if (!due) {
            publish_plays();
            publish_starts();
            return publish_inputs();
        }
        write_snap();
    }
}
static struct lag_minute *lag_minute(long long now);
static void end_run(void)
{
    V.deadline = V.remaining = V.verify_next = 0;
}
/* v_mx held. Latch for the whole player record, including pause and resume. */
static void stop_catchup(struct lag_minute *m, unsigned cause)
{
    if (V.disabled) return;
    V.disabled = m->off = cause;
    end_run();
    v_force = 1;
}
static void publish_ask(int edge);
/* Wait for the pad with just a pad reference. A decoder or Stop winning the
 * stream lock can still return the held buffer immediately. Never wait for
 * this lock or call the sink chain under v_mx. */
static void *deliver_latest(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&v_mx);
    for (;;) {
        while (!held.valid) pthread_cond_wait(&delivery_cv, &v_mx);
        long long now = mono_ms();
        if (now < held.until) {
            struct timespec until = {held.until / 1000, (held.until % 1000) * 1000000};
            pthread_cond_timedwait(&delivery_cv, &v_mx, &until);
            continue;
        }
        delivery_busy = 1; /* even a new player must pass until this worker is free */
        void *pad = n_pad_ref(held.refs.pad);
        pthread_mutex_unlock(&v_mx);
        void *lock;
        /* GST_PAD_STREAM_LOCK on the pinned ARM core: gst_pad_chain loads
         * the GStaticRecMutex pointer at 0x55360 and locks it at 0x55378. */
        memcpy(&lock, (const char *)pad + 0x34, sizeof lock);
        n_stream_lock(lock);
        pthread_mutex_lock(&v_mx);
        if (held.valid) {
            held.chaining = 1;
            struct picture_refs refs = held.refs;
            unsigned sid = V.sid;
            pthread_mutex_unlock(&v_mx);
            int flow = n_chain(refs.pad, refs.buf); /* recursively locks the pad and consumes the buffer */
            n_unref(refs.pad);
            pthread_mutex_lock(&v_mx);
            if (sid == V.sid && V.deadline) {
                /* The chain returned. A queued codec header may never produce another picture. */
                if (flow < 0) {
                    stop_catchup(lag_minute(mono_ms()), 'p');
                    publish_signal();
                } else end_run();
            }
            memset(&held, 0, sizeof held);
        }
        pthread_mutex_unlock(&v_mx);
        n_stream_unlock(lock);
        n_unref(pad);
        pthread_mutex_lock(&v_mx);
        delivery_busy = 0;
    }
    return NULL;
}
/* Wake for a driver input window or the independent catch-up recovery check. */
static void *publisher(void *arg)
{
    (void)arg;
    long long next = 0;
    for (;;) {
        while (!__atomic_exchange_n(&q_want, 0, __ATOMIC_ACQUIRE)) {
            struct timespec wait, *timeout = NULL;
            if (next) {
                long long left = next - mono_ms();
                if (left <= 0) break;
                wait = (struct timespec){.tv_sec = (time_t)(left / 1000),
                                         .tv_nsec = (long)(left % 1000) * 1000000};
                timeout = &wait;
            }
            syscall(SYS_futex, &q_want, FUTEX_WAIT_PRIVATE, 0, timeout);
        }
        int e = errno;
        pthread_mutex_lock(&p_mx);
        pthread_mutex_lock(&v_mx);
        long long due = V.deadline;
        if (due && mono_ms() >= due) {
            long long now = mono_ms();
            slot_locked(now / 1000);
            stop_catchup(lag_minute(now), 't');
            due = 0;
        }
        pthread_mutex_unlock(&v_mx);
        next = publish_due();
        if (due && (!next || due < next)) next = due;
        pthread_mutex_unlock(&p_mx);
        errno = e;
    }
    return 0;
}
static void start_publisher(void)
{
    pthread_attr_t a;
    sigset_t all, old;
    pthread_t t;
    struct sched_param sp = {0};
    if (pthread_attr_init(&a)) return;
    size_t sink_stack = 0;
    pthread_attr_getstacksize(&a, &sink_stack);
    pthread_condattr_t ca;
    int delivery_clock = 0;
    if (!pthread_condattr_init(&ca)) {
        delivery_clock = !pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) && !pthread_cond_init(&delivery_cv, &ca);
        pthread_condattr_destroy(&ca);
    }
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    /* 64 KiB on the car (ARM glibc 2.11.1: PTHREAD_STACK_MIN is 16 KiB). A host whose minimum is larger
     * (arm64: 128 KiB) would refuse 64 KiB and silently give the default 8 MiB: ask for its minimum. */
    pthread_attr_setstacksize(&a, PUB_STACK);
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old); /* inherited by the new thread */
    /* SCHED_OTHER, not the scheduling of the thread that asks first (aap_service gives some of its threads real-time
     * priorities: a formatting thread must never run at one); the inherited one only if the explicit one is refused */
    int x = !pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED) &&
            !pthread_attr_setschedpolicy(&a, SCHED_OTHER) && !pthread_attr_setschedparam(&a, &sp);
    int normal_policy = x && !pthread_create(&t, &a, publisher, 0);
    int running = normal_policy;
    if (!running && !pthread_attr_setinheritsched(&a, PTHREAD_INHERIT_SCHED))
        running = !pthread_create(&t, &a, publisher, 0);
    pthread_mutex_lock(&v_mx);
    q_running = running;
    /* This worker calls the stock render chain. Give it the process default
     * thread stack and SCHED_OTHER, not the publisher's small formatting stack. */
    delivery_running = normal_policy && delivery_clock && n_stop && n_play && n_deinit &&
                       n_buf_ref && n_buf_unref && n_chain && n_pad_ref && n_unref && n_event_probe &&
                       sizeof(void *) == 4 && n_stream_lock && n_stream_unlock &&
                       !pthread_attr_setstacksize(&a, sink_stack) &&
                       !pthread_create(&delivery_thread, &a, deliver_latest, NULL);
    pthread_mutex_unlock(&v_mx);
    pthread_sigmask(SIG_SETMASK, &old, 0);
    pthread_attr_destroy(&a);
}
/* The pinned service does not daemonize itself. Start up before its input
 * serializer can call the observer, including when video has yet to play. */
void waa_input_start(void)
{
    pthread_once(&q_once, start_publisher);
}

/* a hook asks for a publication (v_mx not held): it wakes the publisher. Without the thread (its creation failed:
 * the state says pub=edges) only play and deinit (edge) publish, here, with a try-lock, never waiting: a publication
 * running elsewhere sees the request after its write (publish_due), or this loop takes p_mx when that one has let it
 * go. The frames publish nothing then (Codex P1): their counts wait in memory for the next edge. */
static void publish_ask(int edge)
{
    pthread_once(&q_once, start_publisher);
    if (q_running) {
        publish_signal();
        return;
    }
    if (!edge) return;
    while (!pthread_mutex_trylock(&p_mx)) { /* the writer turns cancellation off (F5): p_mx is never left locked */
        publish_due();
        pthread_mutex_unlock(&p_mx);
        pthread_mutex_lock(&v_mx);
        int more = e_pending || v_force;
        pthread_mutex_unlock(&v_mx);
        if (!more) return;
    }
}

/* Arrival and admission use v_mx. FIFO order is an estimate of picture identity. */
static struct lag_minute *lag_minute(long long now)
{
    struct lag_minute *m = &V.lat[V.lag_slot];
    if (now < m->start || now >= m->start + 60000) {
        long long minute = now / 60000;
        V.lag_slot = (unsigned)(minute % LAT_MINUTES);
        m = &V.lat[V.lag_slot];
        if (m->start != minute * 60000) {
            memset(m, 0, offsetof(struct lag_minute, ms));
            m->start = minute * 60000;
        }
    }
    return m;
}
static void forget_pending(void)
{
    end_run();
    V.ready = V.pushing = V.tried = 0;
    V.at_probe = V.in.frames;
    V.lat[V.lag_slot].unmatched += V.queue_count; /* overwritten timestamps already counted */
    V.queue_count = V.skipped_outputs = 0;
    V.high_since = V.matched_at = 0;
}
static void queue_frame(long long now, struct gap *g, int picture)
{
    struct lag_minute *m = lag_minute(now); /* charge a quiet reset where pairing resumes */
    /* Both sides silent for half a second: pending pre-hole inputs have no
     * identifiable output. A sink hand-off before the new input still matches. */
    if ((V.queue_count || V.skipped_outputs) && now - V.in.prev >= 500 && now - V.out.prev >= 500)
        forget_pending();
    if (!picture) return;
    if (V.queue_count == RECENT) {
        end_run();
        V.ready = 0;
        V.queue_head = (V.queue_head + 1) % RECENT;
        V.queue_count--, V.skipped_outputs++, m->unmatched++;
    }
    unsigned i = (V.queue_head + V.queue_count++) % RECENT;
    V.queue[i].at = now;
    V.queue[i].serial = V.in.frames;
    V.queue[i].gap = g ? 1 + (unsigned)(g - V.in.w) : 0;
    V.pushing = 1;
    if (V.queue_count + V.skipped_outputs > m->peak) m->peak = V.queue_count + V.skipped_outputs;
}
static struct queued_input pop_input(void)
{
    struct queued_input input = V.queue[V.queue_head];
    V.queue_head = (V.queue_head + 1) % RECENT;
    V.queue_count--;
    return input;
}
static void matched_hand_off(struct lag_minute *m, long long now, long long sec, const void *buf,
                            struct queued_input pair)
{
    long long input = pair.at;
    unsigned gap = pair.gap, delay = (unsigned)(now - input);
    if (gap && V.in.w[gap - 1].at == input) V.in.w[gap - 1].lag = delay;
    if (m->n < LAT_FRAMES) m->ms[m->n] = delay;
    m->n++; /* every pair is ordered: the stock push sets GST_CLOCK_TIME_NONE */
    if (buf) {
        uint64_t pts;
        /* GstBuffer.timestamp on the pinned ARM ABI, read by vpudec's chain.
         * A present sink timestamp differs from the value in every stock push. */
        memcpy(&pts, (const char *)buf + 0x18, sizeof pts);
        m->stamped += pts != UINT64_MAX;
    }
    if (delay > m->max) m->max = delay;
    if (delay > 100) {
        if (!V.high_since) V.high_since = now;
        if (V.high_since < m->start && V.matched_at < m->start) {
            struct lag_minute *prev = &V.lat[(V.matched_sec / 60) % LAT_MINUTES];
            if (prev->start <= V.matched_at && V.matched_at < prev->start + 60000) {
                long long from = V.high_since > prev->start ? V.high_since : prev->start;
                unsigned run = (unsigned)(prev->start + 60000 - from);
                if (run > prev->stretch) prev->stretch = run;
            }
        }
        long long from = V.high_since > m->start ? V.high_since : m->start;
        if (now - from > m->stretch) m->stretch = (unsigned)(now - from);
    } else V.high_since = 0;
    if (!V.queue_count) V.high_since = 0;

    /* For each second boundary between these hand-offs, the nearer of the
     * two. Usually no boundary is crossed; a long gap visits at most SECS. */
    if (!V.matched_at || V.matched_sec != sec) {
        long long first = V.matched_at ? V.matched_sec + 1 : sec;
        if (first < sec - SECS + 1) first = sec - SECS + 1;
        for (; first <= sec; first++) {
            long long edge = first * 1000;
            /* A play or extra output can clear matched_at within this second.
             * Its already recorded match is closer than any subsequent hand-off. */
            if (!V.near[first % SECS])
                V.near[first % SECS] = 1 + (V.matched_at && edge - V.matched_at < now - edge ? V.matched_ms : delay);
        }
    }
    V.matched_at = now, V.matched_ms = delay, V.matched_sec = sec;
}
static unsigned hand_off(struct lag_minute *m, long long now, long long sec, const void *buf)
{
    unsigned depth = V.queue_count + V.skipped_outputs;
    if (depth > m->peak) m->peak = depth; /* includes frames carried over a minute boundary */
    if (V.skipped_outputs || !V.queue_count || V.queue[V.queue_head].at > now) {
        if (V.skipped_outputs) V.skipped_outputs--;
        else m->unmatched++;
        V.matched_at = V.high_since = 0;
        return 0;
    }
    struct queued_input pair = pop_input();
    matched_hand_off(m, now, sec, buf, pair);
    return pair.serial;
}

static uint64_t arrival(const uint8_t *d, size_t n)
{
    int key = key_frame(d, n);
    int picture = !parameter_sets_only(d, n);
    pthread_mutex_lock(&v_mx);
    long long now = mono_ms(); /* timestamp and account before a window can close */
    if (V.ended || !V.sid) begin_locked();
    unsigned s = slot_locked(now / 1000);
    start_input(d, n);
    V.fin[s]++;
    V.bsec[s] += (unsigned)n;
    if (n > V.msec[s]) V.msec[s] = (unsigned)n;
    V.in.frames++, V.bytes += n, V.keys += key;
    if (n > V.frame_max) V.frame_max = (unsigned)n;
    if (!V.first_ms) V.first_ms = now;
    V.last_ms = now;
    for (unsigned i = 0; i < V.in.n; i++) /* the second after each recent long gap */
        if (now < V.in.w[i].at + 1000 && now >= V.in.w[i].at) {
            V.in.w[i].af++, V.in.w[i].ab += (unsigned)n;
            V.in.w[i].key |= (unsigned)key;
        }
    if (picture) {
        if (V.prev_picture && now - V.prev_picture >= 500) {
            unsigned i = V.picture_next;
            V.pictures[i].at = now;
            V.pictures[i].gap = (unsigned)(now - V.prev_picture);
            V.picture_next = (i + 1) % 128;
            if (V.picture_count < 128) V.picture_count++;
        }
        V.prev_picture = now;
    }
    struct gap *g = gap_locked(&V.in, now);
    if (g) { /* rare: a gap over 100 ms among the ten longest so far */
        g->size = (unsigned)n, g->key = (unsigned)key, g->af = 1, g->ab = (unsigned)n;
        g->quiet = V.big_ms ? now - V.big_ms : -1;
        for (unsigned i = 0; i < RECENT; i++)
            if (V.recent[i].t && V.recent[i].t <= V.in.prev && V.recent[i].t > V.in.prev - 1000)
                g->bf++, g->bb += V.recent[i].size;
    }
    /* the 500 ms ending now (entries wi.. of recent): drop what is older, and the oldest before its slot
     * is reused */
    while (V.wframes && (V.recent[V.wi].t <= now - 500 || V.wframes >= RECENT - 1))
        V.wframes--, V.wbytes -= V.recent[V.wi].size, V.wi = (V.wi + 1) % RECENT;
    if (!V.wframes) V.wi = V.ri;
    V.recent[V.ri].t = now, V.recent[V.ri].size = (unsigned)n;
    V.ri = (V.ri + 1) % RECENT;
    V.wframes++, V.wbytes += (unsigned)n;
    long long minute = now / 60000;
    short_gap(minute, now);
    struct burst *bu = &V.b[minute % 2];
    if (bu->minute != minute) memset(bu, 0, sizeof *bu), bu->minute = minute;
    if (V.wbytes > bu->bytes) {
        bu->at = V.recent[V.wi].t, bu->frames = V.wframes, bu->bytes = V.wbytes;
        bu->arrive = (unsigned)(now - V.recent[V.wi].t);
    }
    if (n >= BIG) V.big_ms = now;
    if (g_vdrop == VD_OFF && g_probes == 1) queue_frame(now, g, picture);
    int watch = picture && V.verify_next && !V.deadline;
    if (watch) V.deadline = now + RECOVERY_MS;
    int wake = watch || (V.disabled && v_force);
    uint64_t id = ((uint64_t)V.sid << 32) | V.in.frames;
    input_frame(now, 0, id);
    V.in.prev = now;
    pthread_mutex_unlock(&v_mx);
    if (wake) publish_ask(0); /* arm or report even if the stock push blocks */
    return id;
}

EXPORT int gst_media_video_player_appsrc_push_buffer(void *p, int hi, const uint8_t *d, size_t n, uint32_t ts_lo,
                                                     uint32_t ts_hi)
{
    if (!n_push) return 1; /* the stock push's failure */
    int e = errno;
    uint64_t id = d && n ? arrival(d, n) : 0;
    errno = e;
    int r = n_push(p, hi, d, n, ts_lo, ts_hi);
    if (d && n) { /* after the stock push: its failure; at the first frame of a second the publisher is woken */
        e = errno;
        pthread_mutex_lock(&v_mx);
        V.fails += r != 0;
        /* This worker has not begun its next push. A deinit/play may
         * already have retired the failed input while the stock push ran. */
        if (id == (((uint64_t)V.sid << 32) | V.in.frames)) {
            if (r && V.pushing && V.queue_count) {
                V.ready = 0;
                V.queue_count--;
                V.lat[V.lag_slot].unmatched++;
                V.high_since = 0;
            }
            V.pushing = 0;
            if (r && V.tried && !V.ended && !V.disabled)
                stop_catchup(&V.lat[V.lag_slot], 'p');
        }
        int due = v_force || (V.sec != V.pub_sec && V.sec != V.asked);
        if (due) V.asked = V.sec;
        pthread_mutex_unlock(&v_mx);
        if (due) publish_ask(0);
        errno = e;
    }
    return r;
}

/* v_mx held. In-flight gst_pad_chain owns its references, even if its probe
 * has not run yet. All other releases take place outside our state mutex. */
static struct picture_refs cancel_held(void)
{
    struct picture_refs release = {0};
    held.valid = 0;
    if (!held.chaining) {
        release = held.refs;
        held.refs = (struct picture_refs){0};
    }
    return release;
}
static void release_picture(struct picture_refs refs)
{
    if (refs.buf) {
        n_buf_unref(refs.buf);
        n_unref(refs.pad);
    }
}
static struct picture_refs abandon_held(void)
{
    end_run();
    V.ready = V.tried = 0;
    if (held.valid) V.lat[V.lag_slot].unmatched++;
    return cancel_held();
}
EXPORT int gst_media_video_player_stop(void *p, int hi)
{
    if (!n_stop) return 1;
    int e = errno;
    pthread_mutex_lock(&v_mx);
    unsigned sid = V.sid;
    long long at = mono_ms();
    end_start();
    V.stopped = 1;
    struct picture_refs refs = abandon_held();
    pthread_mutex_unlock(&v_mx);
    release_picture(refs);
    errno = e;
    int r = n_stop(p, hi);
    e = errno;
    if (!r) {
        pthread_mutex_lock(&v_mx);
        if (V.sid == sid && !V.ended) play_end(at);
        pthread_mutex_unlock(&v_mx);
    }
    errno = e;
    return r;
}
EXPORT int gst_media_video_player_play(void *p, int hi, int a, int b)
{
    if (!n_play) return 1;
    int e = errno;
    pthread_mutex_lock(&v_mx);
    if (V.ended || !V.sid) begin_locked();
    forget_pending();
    end_start();
    long long play_at = mono_ms();
    unsigned sid = V.sid;
    stop_during_play = 0;
    current_start = (struct start_trace){.at = play_at, .pre = g_probes == 1 && !g_probe_failed ? 0 : -1};
    start_accepted = start_closed = 0;
    V.stopped = 0;
    V.in.prev = V.out.prev = 0; /* a pause and resume is not a stall */
    pthread_mutex_unlock(&v_mx);
    errno = e;
    int r = n_play(p, hi, a, b);
    e = errno;
    pthread_mutex_lock(&v_mx);
    if (current_start.at == play_at) {
        if (r) current_start.at = 0;
        else {
            if (V.sid == sid) play_begin(play_at);
            start_accepted = 1;
            if (start_closed) close_start();
        }
    }
    V.starts += !r; /* a play the stock refused is no start */
    v_force = 1;
    pthread_mutex_unlock(&v_mx);
    publish_ask(1);
    errno = e;
    return r;
}

EXPORT int gst_media_video_player_deinit(void *p, int hi, int a, int b)
{
    if (!n_deinit) return 1;
    int e = errno;
    pthread_mutex_lock(&v_mx);
    end_start();
    int due = V.sid && !V.ended;
    struct picture_refs refs = abandon_held();
    if (due) { /* this record, before a next frame can start the next one; published by the publisher */
        play_end(mono_ms());
        forget_pending();
        V.ended = 1;
        copy_record(&E, &V);
        e_probes = g_probes, e_vdrop = g_vdrop;
        e_pending = 1;
        V.pub_sec = V.sec, v_force = 0; /* E is this record's last publication */
    }
    g_probes = g_probe_failed = g_events = 0, g_sink_pad = NULL, g_vdrop = VD_NONE;
    pthread_mutex_unlock(&v_mx);
    release_picture(refs);
    if (due) publish_ask(1);
    errno = e;
    return n_deinit(p, hi, a, b);
}

/* The input FIFO sets a budget for lookahead. Only a newer decoded buffer can
 * confirm a discard. New input cannot extend the run. */
static int may_hold(struct lag_minute *m, long long now, int *wake)
{
    unsigned depth = V.queue_count;
    if (V.disabled || !delivery_running || !g_events || V.stopped || V.flushing)
        return 0;
    if (V.skipped_outputs || !depth || V.queue[V.queue_head].at > now) {
        V.ready = 0;
        if (V.tried && !V.skipped_outputs) {
            stop_catchup(m, 'u');
            *wake = 1;
        }
        return 0;
    }
    unsigned accepted = depth - V.pushing;
    if (V.deadline) {
        if (now >= V.deadline) {
            stop_catchup(m, 't');
            *wake = 1;
            return 0;
        }
        if (V.verify_next) {
            /* A later decoded output proves that the target returned from the sink. */
            V.verify_next = 0;
            V.deadline = 0;
        } else if (!V.remaining || accepted <= V.remaining || delivery_busy) {
            V.verify_next = 1;
            /* With no pending input a static picture needs no successor yet. */
            V.deadline = depth > 1 ? now + RECOVERY_MS : 0;
            return 0;
        }
    }
    if (!V.deadline) {
        if (delivery_busy || !V.ready || accepted < CATCH_MIN || accepted > CATCH_MAX) return 0;
        unsigned tail = V.queue_head + accepted - 1;
        const struct queued_input *first = &V.queue[(tail + 1 - CATCH_MIN) % RECENT];
        if (first->serial <= V.at_probe && V.queue[tail % RECENT].at - first->at > BUNCH_MS) return 0;
        V.ready = 0;
        V.tried = 1;
        V.remaining = accepted - 1;
        V.deadline = now + RECOVERY_MS;
        *wake = 1;
    }
    V.remaining--;
    return 1;
}
/* Charge the minute of the confirming decode. Depth is the backlog the held
 * picture saw, before and after retiring its input, as on an ordinary hand-off. */
static void confirmed_drop(struct lag_minute *m)
{
    if (!m->run) m->run_before = held.depth;
    m->run++;
    m->drops++;
    if (m->run > m->longest) {
        m->longest = m->run;
        m->before = m->run_before;
        m->after = held.depth - 1;
    }
    V.high_since = 0;
}
/* One FIFO entry per real decode. A timed admission uses the original pair
 * and republishes its out/lag counts even if the last input is already past. */
static int admit_picture(void *pad, void *buf, long long now, int replay, int *wake, unsigned *serial)
{
    struct lag_minute *m = lag_minute(now);
    if (replay) {
        matched_hand_off(m, now, now / 1000, buf, held.input);
        *serial = held.input.serial;
        v_force = *wake = 1;
    } else {
        int hold = buf && pad && may_hold(m, now, wake);
        V.at_probe = V.in.frames - V.pushing;
        if (hold) {
            held.depth = V.queue_count;
            if (held.depth > m->peak) m->peak = held.depth;
            held.input = pop_input();
            held.refs = (struct picture_refs){n_pad_ref(pad), n_buf_ref(buf)};
            held.until = now + HOLD_MS;
            held.valid = 1;
            pthread_cond_signal(&delivery_cv);
            return 0;
        }
        *serial = hand_off(m, now, now / 1000, buf);
    }
    m->run = 0;
    if (!V.queue_count && V.matched_at == now) V.ready = 1;
    return 1;
}
/* gst_pad_chain takes the sink stream lock before this probe and holds it through
 * the sink chain. A timed delivery can never pass an intervening newer decode. */
static int shown(void *pad, void *buf, void *user)
{
    (void)user;
    int e = errno, pass = 1, wake = 0;
    pthread_mutex_lock(&v_mx);
    long long now = mono_ms();
    int replay = held.chaining && pad == held.refs.pad && buf == held.refs.buf &&
                 pthread_equal(pthread_self(), delivery_thread);
    if (!replay && pad == g_sink_pad && buf && g_probes == 1 && !g_probe_failed)
        start_decode();
    if (replay) {
        pass = held.valid;
        held.valid = 0;
    } else if (held.valid && held.refs.pad == pad && buf) {
        confirmed_drop(lag_minute(now));
        if (now >= held.until) V.remaining = 0; /* admit the successor that beat the worker */
        unsigned sid = V.sid;
        struct picture_refs old = cancel_held();
        /* Before taking a reference to the successor, return the previous slot. */
        pthread_mutex_unlock(&v_mx);
        release_picture(old);
        pthread_mutex_lock(&v_mx);
        if (V.sid != sid) goto done;
        now = mono_ms();
    }
    if (pass && V.sid && !V.ended) {
        unsigned s = slot_locked(now / 1000);
        unsigned serial = 0;
        if (g_vdrop == VD_OFF && g_probes == 1 && pad == g_sink_pad)
            pass = admit_picture(pad, buf, now, replay, &wake, &serial);
        if (pass) {
            V.fout[s]++;
            V.out.frames++;
            input_frame(now, 1, serial ? ((uint64_t)V.sid << 32) | serial : 0);
            gap_locked(&V.out, now);
            V.out.prev = now;
        }
    }
done:
    pthread_mutex_unlock(&v_mx);
    if (wake) publish_ask(0);
    errno = e;
    return pass;
}
static int sink_event(void *pad, void *event, void *user)
{
    (void)user;
    unsigned type;
    memcpy(&type, (const char *)event + 0x10, sizeof type); /* pinned ARM GstEvent.type */
    if (type != 0x13 && type != 0x27) return 1; /* FLUSH_START / FLUSH_STOP */
    int e = errno;
    struct picture_refs old = {0};
    pthread_mutex_lock(&v_mx);
    if (pad == g_sink_pad) {
        V.flushing = type == 0x13;
        old = abandon_held();
    }
    pthread_mutex_unlock(&v_mx);
    release_picture(old);
    errno = e;
    return 1;
}
/* The decoder (vpudec, gst-fsl-plugins 3.0.5): framedrop FALSE. Its QoS handler then only passes the event upstream:
 * it no longer picks a drop policy from the sink's lateness, so its output step pushes every decoded picture (with
 * the stock TRUE and the lateness 0 a sync=FALSE sink reports, every 8th picture was never shown) and the VPU's skip
 * mode stays off. Only a writable boolean "framedrop" is set; anything else is left alone. A new element, not yet in a
 * pipeline: no other thread sees it. */
static unsigned drop_off(void *el)
{
    if (!n_find || !n_set || !n_get) return VD_ERROR;
    /* GParamSpec's head: its instance's class, name, flags, value type; the element's first word is its class */
    const struct { void *cls; const char *name; int flags; unsigned long type; } *ps = n_find(*(void **)el, "framedrop");
    if (!ps || ps->type != 5ul << 2 /* G_TYPE_BOOLEAN */ || (ps->flags & 0xa) != 0x2 /* WRITABLE, not CONSTRUCT_ONLY */)
        return VD_MISS;
    int on = 1;
    n_set(el, "framedrop", 0, (void *)0);
    n_get(el, "framedrop", &on, (void *)0);
    return on ? VD_ERROR : VD_OFF;
}
EXPORT void *gst_element_factory_make(const char *factory, const char *name)
{
    if (!n_make) return 0;
    void *el = n_make(factory, name);
    if (el && factory && !strcmp(factory, "vpudec")) {
        int e = errno;
        unsigned st = drop_off(el);
        pthread_mutex_lock(&v_mx);
        g_vdrop = st;
        pthread_mutex_unlock(&v_mx);
        errno = e;
    }
    if (el && factory && !strcmp(factory, "mfw_v4lsink")) {
        int e = errno;
        unsigned long id = 0;
        int events = 0;
        void *pad = NULL;
        if (n_pad && n_probe && n_unref) {
            pad = n_pad(el, "sink");
            if (pad) {
                id = n_probe(pad, (void *)shown, 0);
                events = id && n_event_probe && n_event_probe(pad, (void *)sink_event, 0);
                n_unref(pad);
            }
        }
        pthread_mutex_lock(&v_mx);
        if (id) {
            g_sink_pad = pad;
            g_events = events;
        }
        input_sink_probe(id);
        pthread_mutex_unlock(&v_mx);
        errno = e;
    }
    return el;
}
