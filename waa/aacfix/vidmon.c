/* vidmon: read-only measurement of the stock VIDEO path in aap_service (NA 74.00.324A), part of
 * libwaa-aacfix.so (aacfix.c is the audio adapter). Contract: README.md "Video measurement".
 *
 * Nothing here changes what the stock player gets: every hook calls the next definition with the same
 * arguments and returns its value; a missing next definition returns the stock function's own failure
 * code. The stock video path (libaap_vdplayer.so, checked in its disassembly):
 *   aap_service -> aap_plat_vplayer_process_data(handle, data, size, u64 ts) -> (its PLT)
 *   gst_media_video_player_appsrc_push_buffer(player, hi, data, size, u64 ts): copies the bytes into a
 *     new GstBuffer and gst_app_src_push_buffer; 0 pushed, 1 failed. One call per video message.
 *   gst_media_video_player_play(player, hi), gst_media_video_player_deinit(player, hi): 1 on a null
 *     handle. The pipeline (gst_media_video_player_init): appsrc ! queue ! capsfilter ! vpudec !
 *     mfw_v4lsink, the sink made by gst_element_factory_make("mfw_v4lsink", ...) through its PLT.
 * Hooks:
 *   gst_media_video_player_appsrc_push_buffer  the arrival of a frame (before the stock push): its
 *       time, size, the phone's timestamp (the u64 aap_service's AAPVideoPlayer::aap_videoplayer_push_buffer
 *       passes on unchanged through process_data; the stock push does not use it; microseconds as
 *       Android Auto sends them) and whether its first slice NAL is an IDR/SPS (a key frame)
 *   gst_element_factory_make                   for the factory "mfw_v4lsink" only: a buffer probe on the
 *       new sink's "sink" pad that takes the time of each decoded frame reaching the display sink and
 *       returns TRUE (the buffer passes untouched); any other factory: untouched
 *   gst_media_video_player_play                a (re)start: the next frame closes no gap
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

#define EXPORT __attribute__((visibility("default")))
#ifndef WAA_AAC_DIR /* only the host test (waa/tests/aacfix/host_video.c) moves it */
#define WAA_AAC_DIR "/tmp/waa-aac"
#endif
#define DIR WAA_AAC_DIR
#define VD_LIB "libaap_vdplayer.so"
#define GST_LIB "libgstreamer-0.10.so.0"
enum { SECS = 64, RECENT = 128, WORST = 10, BIG = 32768 };
#ifndef VIDMON_LINE /* the state line's buffer; only the host test (waa/tests/aacfix/host_video.c) makes it smaller */
#define VIDMON_LINE 4096
#endif

typedef int (*vpush_fn)(void *, int, const uint8_t *, size_t, uint32_t, uint32_t);
typedef int (*vcall_fn)(void *, int, int, int);
typedef void *(*make_fn)(const char *, const char *);
typedef void *(*pad_fn)(void *, const char *);
typedef unsigned long (*probe_fn)(void *, void *, void *);
typedef void (*unref_fn)(void *);
static vpush_fn n_push;
static vcall_fn n_play, n_deinit;
static make_fn n_make;
static pad_fn n_pad;
static probe_fn n_probe;
static unref_fn n_unref;
static unsigned g_probes; /* display probes installed since the last deinit: this session's sink (v_mx) */

struct gap { long long at, quiet, step; unsigned gap, size, bf, bb, af, ab, key; };
struct side { unsigned frames, g100, g250, g500, max, n; long long at, prev, prev_ts; struct gap w[WORST]; };
/* the busiest 500 ms of a clock minute: first arrival, frames, bytes, arrival span, the phone's span */
struct burst { long long minute, at; unsigned frames, bytes, arrive, phone; };
static pthread_mutex_t v_mx = PTHREAD_MUTEX_INITIALIZER;
struct vstate {
    unsigned sid, ended, starts, keys, fails, frame_max;
    unsigned long long bytes;
    long long first_ms, last_ms, big_ms, sec, pub_sec, asked; /* asked: the second the publisher was asked for */
    struct side in, out;
    unsigned fin[SECS], fout[SECS], bsec[SECS], msec[SECS]; /* per second: frames in/out, bytes, largest */
    struct burst b[2];               /* by clock minute parity */
    /* not published (a publication copies the fields above only) */
    struct { long long t, ts; unsigned size; } recent[RECENT]; /* the latest arrivals and their phone times */
    unsigned ri, wi, wframes, wbytes; /* the 500 ms window: its oldest entry in recent, its frames and bytes */
};
static struct vstate V;
/* The publication (hy4 R1, Codex A03, hy4 F4): under v_mx only a copy of the published fields (about 2.4 KB) into S;
 * the line is formatted and written after v_mx is released. Every publication runs in a publisher thread of this
 * library (publisher), which the hooks only wake: the arrival hook at the first frame of a second, play (v_force) and
 * deinit (E, the ended record, copied under v_mx before a next frame can start the next record). No stock thread
 * formats or writes the file or waits for it; a publisher that falls behind misses a second, never E. p_mx (taken
 * before v_mx; a hook takes it only with a try-lock, in the fallback without the thread) keeps one publication at a
 * time and S and the line with it. */
static pthread_mutex_t p_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t q_mx = PTHREAD_MUTEX_INITIALIZER; /* q_want: the publisher's wake-up */
static pthread_cond_t q_cv = PTHREAD_COND_INITIALIZER;
static int q_want;
static pthread_once_t q_once = PTHREAD_ONCE_INIT;
static int q_running; /* the publisher thread exists (set once, before the first wake-up) */
static struct vstate S, E;
static unsigned s_probes, e_probes;
static int e_pending, v_force; /* v_mx: E waits for its publication; a play asked for one */

static long long mono_ms(void)
{
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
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
__attribute__((constructor)) static void vresolve(void)
{
    int e = errno;
    n_push = (vpush_fn)next_of(VD_LIB, "gst_media_video_player_appsrc_push_buffer");
    n_play = (vcall_fn)next_of(VD_LIB, "gst_media_video_player_play");
    n_deinit = (vcall_fn)next_of(VD_LIB, "gst_media_video_player_deinit");
    n_make = (make_fn)next_of(GST_LIB, "gst_element_factory_make");
    n_pad = (pad_fn)next_of(GST_LIB, "gst_element_get_static_pad");
    n_probe = (probe_fn)next_of(GST_LIB, "gst_pad_add_buffer_probe");
    n_unref = (unref_fn)next_of(GST_LIB, "gst_object_unref");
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

/* v_mx held: a new record after a deinit (or the first event) */
static void begin_locked(void)
{
    unsigned sid = V.sid + 1;
    memset(&V, 0, sizeof V);
    V.sid = sid;
    V.sec = V.pub_sec = -1;
}
/* v_mx held: the per-second slots up to second s (zeroing the seconds without an event) */
static unsigned slot_locked(long long s)
{
    if (V.sec < 0 || s - V.sec >= SECS) {
        memset(V.fin, 0, sizeof V.fin), memset(V.fout, 0, sizeof V.fout);
        memset(V.bsec, 0, sizeof V.bsec), memset(V.msec, 0, sizeof V.msec);
    } else
        for (long long k = V.sec + 1; k <= s; k++) {
            unsigned i = (unsigned)(k % SECS);
            V.fin[i] = V.fout[i] = V.bsec[i] = V.msec[i] = 0;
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
    x->w[k].at = now, x->w[k].gap = g;
    return &x->w[k];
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
/* p_mx and v_mx held: the record to publish, one attempt per second also when the write fails */
static void snap_locked(void)
{
    memcpy(&S, &V, offsetof(struct vstate, recent));
    s_probes = g_probes;
    V.pub_sec = V.sec;
}
/* p_mx held, v_mx not: S as the state line. Errors are ignored: the measurement never stands in the video's way. */
static void write_snap(void)
{
    struct stat st;
    if (mkdir(DIR, 0700) && errno != EEXIST) return;
    if (lstat(DIR, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) return;
    static char b[VIDMON_LINE];
    struct gap w[WORST];
    /* each piece stops the line when the buffer is full: nothing is written then (a cut line would mislead the
     * daemon; the phone's timestamps are untrusted). Ten gaps with extreme phone steps make about 1.4 KB
     * (host_video.c). */
#define ADD(x) do { at += (x); if (at >= (int)sizeof b - 1) return; } while (0)
    int at = 0;
    ADD(snprintf(b, sizeof b,
        "vidmon=1 pid=%d resolved=%d pub=%s probe=%u sid=%u ended=%u starts=%u frames=%u out=%u bytes=%llu keys=%u "
        "fails=%u frame_max=%u gap100=%u gap250=%u gap500=%u gap_max=%u gap_at=%lld out_gap100=%u out_gap250=%u "
        "out_gap500=%u out_max=%u out_at=%lld first_ms=%lld last_ms=%lld sec=%lld fin=",
        (int)getpid(), n_push && n_play && n_deinit && n_make && n_pad && n_probe && n_unref,
        q_running ? "thread" : "edges", s_probes, S.sid, S.ended,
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
    /* at/gap/size/before_frames/before_kib/after_frames/after_kib/key/quiet/step, longest first */
    memcpy(w, S.in.w, sizeof w);
    qsort(w, S.in.n, sizeof *w, by_gap);
    ADD(snprintf(b + at, sizeof b - at, " worst=%s", S.in.n ? "" : "-"));
    for (unsigned i = 0; i < S.in.n; i++)
        ADD(snprintf(b + at, sizeof b - at, "%s%lld/%u/%u/%u/%u/%u/%u/%u/%lld/%lld", i ? "," : "", w[i].at,
                       w[i].gap, w[i].size, w[i].bf, (w[i].bb + 1023) / 1024, w[i].af, (w[i].ab + 1023) / 1024,
                       w[i].key, w[i].quiet, w[i].step));
    memcpy(w, S.out.w, sizeof w);
    qsort(w, S.out.n, sizeof *w, by_gap);
    ADD(snprintf(b + at, sizeof b - at, " oworst=%s", S.out.n ? "" : "-"));
    for (unsigned i = 0; i < S.out.n; i++)
        ADD(snprintf(b + at, sizeof b - at, "%s%lld/%u", i ? "," : "", w[i].at, w[i].gap));
    ADD(snprintf(b + at, sizeof b - at, " burst="));
    for (unsigned i = 0; i < 2; i++) /* minute/at/frames/kib/arrive_ms/phone_ms */
        ADD(snprintf(b + at, sizeof b - at, "%s%lld/%lld/%u/%u/%u/%u", i ? "," : "", S.b[i].minute, S.b[i].at,
                       S.b[i].frames, (S.b[i].bytes + 1023) / 1024, S.b[i].arrive, S.b[i].phone));
#undef ADD
    b[at++] = '\n';
    int fd = open(DIR "/video.tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return;
    int ok = write(fd, b, (size_t)at) == at;
    close(fd);
    if (!ok || rename(DIR "/video.tmp", DIR "/video")) unlink(DIR "/video.tmp");
}

/* p_mx held: everything due, oldest first: an ended record (E), then the current one when its second was not
 * published yet or a play asked. Each pass takes what is due under v_mx and writes it after; a hook that asks while
 * a write runs is seen by the next pass. */
static void publish_due(void)
{
    for (;;) {
        pthread_mutex_lock(&v_mx);
        int due = 1;
        if (e_pending) {
            memcpy(&S, &E, offsetof(struct vstate, recent));
            s_probes = e_probes;
            e_pending = 0;
        } else if (V.sid && (V.sec != V.pub_sec || v_force)) {
            snap_locked();
            v_force = 0;
        } else
            due = 0;
        pthread_mutex_unlock(&v_mx);
        if (!due) return;
        write_snap();
    }
}
/* the publisher: waits for a wake-up, then publishes what is due; blocks every signal (they stay with aap_service's
 * own threads), detached, a small stack; it ends with the process and holds no lock while it waits */
static void *publisher(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&q_mx);
        while (!q_want) pthread_cond_wait(&q_cv, &q_mx);
        q_want = 0;
        pthread_mutex_unlock(&q_mx);
        int e = errno;
        pthread_mutex_lock(&p_mx);
        publish_due();
        pthread_mutex_unlock(&p_mx);
        errno = e;
    }
    return 0;
}
static void start_publisher(void) /* once, at a hook's first request (after any daemon-style fork of aap_service) */
{
    pthread_attr_t a;
    sigset_t all, old;
    pthread_t t;
    struct sched_param sp = {0};
    if (pthread_attr_init(&a)) return;
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 64 * 1024);
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old); /* inherited by the new thread */
    /* SCHED_OTHER, not the scheduling of the thread that asks first (aap_service gives some of its threads real-time
     * priorities: a formatting thread must never run at one); the inherited one only if the explicit one is refused */
    int x = !pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED) && !pthread_attr_setschedpolicy(&a, SCHED_OTHER) &&
            !pthread_attr_setschedparam(&a, &sp);
    q_running = x && !pthread_create(&t, &a, publisher, 0);
    if (!q_running && !pthread_attr_setinheritsched(&a, PTHREAD_INHERIT_SCHED))
        q_running = !pthread_create(&t, &a, publisher, 0);
    pthread_sigmask(SIG_SETMASK, &old, 0);
    pthread_attr_destroy(&a);
}
/* a hook asks for a publication (v_mx not held): it wakes the publisher. Without the thread (its creation failed:
 * the state says pub=edges) only play and deinit (edge) publish, here, with a try-lock, never waiting: a publication
 * running elsewhere sees the request after its write (publish_due), or this loop takes p_mx when that one has let it
 * go. The frames publish nothing then (Codex P1): their counts wait in memory for the next edge. */
static void publish_ask(int edge)
{
    pthread_once(&q_once, start_publisher);
    if (q_running) {
        pthread_mutex_lock(&q_mx);
        q_want = 1;
        pthread_cond_signal(&q_cv);
        pthread_mutex_unlock(&q_mx);
        return;
    }
    if (!edge) return;
    int c; /* Fable F5: aap_service cancels its threads (deferred): never cancelled in the write while p_mx is held */
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &c);
    while (!pthread_mutex_trylock(&p_mx)) {
        publish_due();
        pthread_mutex_unlock(&p_mx);
        pthread_mutex_lock(&v_mx);
        int more = e_pending || v_force;
        pthread_mutex_unlock(&v_mx);
        if (!more) break;
    }
    pthread_setcancelstate(c, 0);
}

static void arrival(const uint8_t *d, size_t n, long long ts)
{
    int key = key_frame(d, n);
    long long now = mono_ms();
    pthread_mutex_lock(&v_mx);
    if (V.ended || !V.sid) begin_locked();
    unsigned s = slot_locked(now / 1000);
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
    struct gap *g = gap_locked(&V.in, now);
    if (g) { /* rare: a gap over 100 ms among the ten longest so far */
        g->size = (unsigned)n, g->key = (unsigned)key, g->af = 1, g->ab = (unsigned)n;
        g->quiet = V.big_ms ? now - V.big_ms : -1;
        g->step = (ts - V.in.prev_ts) / 1000; /* the phone's own time between the two frames (us -> ms) */
        for (unsigned i = 0; i < RECENT; i++)
            if (V.recent[i].t && V.recent[i].t <= V.in.prev && V.recent[i].t > V.in.prev - 1000)
                g->bf++, g->bb += V.recent[i].size;
    }
    /* the 500 ms ending now (entries wi.. of recent): drop what is older, and the oldest before its slot
     * is reused */
    while (V.wframes && (V.recent[V.wi].t <= now - 500 || V.wframes >= RECENT - 1))
        V.wframes--, V.wbytes -= V.recent[V.wi].size, V.wi = (V.wi + 1) % RECENT;
    if (!V.wframes) V.wi = V.ri;
    V.recent[V.ri].t = now, V.recent[V.ri].ts = ts, V.recent[V.ri].size = (unsigned)n;
    V.ri = (V.ri + 1) % RECENT;
    V.wframes++, V.wbytes += (unsigned)n;
    long long minute = now / 60000;
    struct burst *bu = &V.b[minute % 2];
    if (bu->minute != minute) memset(bu, 0, sizeof *bu), bu->minute = minute;
    if (V.wbytes > bu->bytes) {
        bu->at = V.recent[V.wi].t, bu->frames = V.wframes, bu->bytes = V.wbytes;
        bu->arrive = (unsigned)(now - V.recent[V.wi].t), bu->phone = (unsigned)((ts - V.recent[V.wi].ts) / 1000);
    }
    if (n >= BIG) V.big_ms = now;
    V.in.prev = now, V.in.prev_ts = ts;
    pthread_mutex_unlock(&v_mx);
}

EXPORT int gst_media_video_player_appsrc_push_buffer(void *p, int hi, const uint8_t *d, size_t n, uint32_t ts_lo,
                                                     uint32_t ts_hi)
{
    if (!n_push) return 1; /* the stock push's failure */
    int e = errno;
    if (d && n) arrival(d, n, (long long)(((uint64_t)ts_hi << 32) | ts_lo));
    errno = e;
    int r = n_push(p, hi, d, n, ts_lo, ts_hi);
    if (d && n) { /* after the stock push: its failure; at the first frame of a second the publisher is woken */
        e = errno;
        pthread_mutex_lock(&v_mx);
        V.fails += r != 0;
        int due = V.sec != V.pub_sec && V.sec != V.asked;
        if (due) V.asked = V.sec;
        pthread_mutex_unlock(&v_mx);
        if (due) publish_ask(0);
        errno = e;
    }
    return r;
}

EXPORT int gst_media_video_player_play(void *p, int hi, int a, int b)
{
    if (!n_play) return 1;
    int e = errno;
    pthread_mutex_lock(&v_mx);
    if (V.ended || !V.sid) begin_locked();
    V.in.prev = V.out.prev = 0; /* a pause and resume is not a stall */
    pthread_mutex_unlock(&v_mx);
    errno = e;
    int r = n_play(p, hi, a, b);
    e = errno;
    pthread_mutex_lock(&v_mx);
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
    int due = V.sid && !V.ended;
    if (due) { /* this record, before a next frame can start the next one; published by the publisher */
        V.ended = 1;
        memcpy(&E, &V, offsetof(struct vstate, recent));
        e_probes = g_probes;
        e_pending = 1;
        V.pub_sec = V.sec, v_force = 0; /* E is this record's last publication */
    }
    g_probes = 0; /* the next session's pipeline makes its own sink */
    pthread_mutex_unlock(&v_mx);
    if (due) publish_ask(1);
    errno = e;
    return n_deinit(p, hi, a, b);
}

/* The display sink's pad: a decoded frame reaches mfw_v4lsink (sync=FALSE: shown on arrival). Counts only: the
 * arrival side, play and deinit publish them (the display drains within a frame or two after the last arrival). */
static int shown(void *pad, void *buf, void *user)
{
    (void)pad, (void)buf, (void)user;
    int e = errno;
    long long now = mono_ms();
    pthread_mutex_lock(&v_mx);
    if (V.sid && !V.ended) { /* frames still draining after a deinit belong to no record */
        unsigned s = slot_locked(now / 1000);
        V.fout[s]++;
        V.out.frames++;
        gap_locked(&V.out, now);
        V.out.prev = now;
    }
    pthread_mutex_unlock(&v_mx);
    errno = e;
    return 1; /* TRUE: the buffer passes */
}
EXPORT void *gst_element_factory_make(const char *factory, const char *name)
{
    if (!n_make) return 0;
    void *el = n_make(factory, name);
    if (el && factory && !strcmp(factory, "mfw_v4lsink") && n_pad && n_probe && n_unref) {
        int e = errno;
        void *pad = n_pad(el, "sink"); /* a new reference: the probe stays with the pad, the element owns it */
        if (pad) {
            unsigned long id = n_probe(pad, (void *)shown, 0);
            n_unref(pad);
            if (id) {
                pthread_mutex_lock(&v_mx);
                g_probes++;
                pthread_mutex_unlock(&v_mx);
            }
        }
        errno = e;
    }
    return el;
}
