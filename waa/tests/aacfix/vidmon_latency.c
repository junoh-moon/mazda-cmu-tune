/* Synthetic input and sink clocks for the real vidmon probes. The owner's drive had
 * post-hole arrival seconds at 66 fps and sink seconds at 60. Only the clock and
 * state-file destination are replaced here. No sleeps determine the expected lag. */
#define _GNU_SOURCE
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static long long stamp;
static long fixture_syscall(long call, ...)
{
    va_list args;
    va_start(args, call);
    if (call == SYS_futex) {
        (void)va_arg(args, int *);
        if (va_arg(args, int) != FUTEX_WAKE_PRIVATE) abort();
        va_end(args);
        return 0; /* the fixture calls the publisher itself */
    }
    if (call != SYS_clock_gettime || va_arg(args, int) != CLOCK_MONOTONIC) abort();
    struct timespec *t = va_arg(args, struct timespec *);
    va_end(args);
    t->tv_sec = stamp / 1000;
    t->tv_nsec = (stamp % 1000) * 1000000;
    return 0;
}
static int before_accounting(pthread_mutex_t *mutex);
#define syscall fixture_syscall
#define pthread_mutex_lock before_accounting
#include "../../aacfix/vidmon.c"
#undef pthread_mutex_lock
#undef syscall

/* Advance to the deadline and let the publisher win the accounting lock. */
static long long publish_at_lock;
static int before_accounting(pthread_mutex_t *mutex)
{
    if (publish_at_lock && mutex == &v_mx) {
        stamp = publish_at_lock;
        publish_at_lock = 0;
        publish_due();
    }
    return pthread_mutex_lock(mutex);
}

static char line[8192], episodes[12288], start_rows[4096], play_rows[1024];
int waa_state_write(const char *name, const char *buf, size_t n)
{
    if (!strcmp(name, "video-play") && n < sizeof play_rows) {
        memcpy(play_rows, buf, n);
        play_rows[n] = 0;
        return 0;
    }
    if (!strcmp(name, "video-starts") && n < sizeof start_rows) {
        memcpy(start_rows, buf, n);
        start_rows[n] = 0;
        return 0;
    }
    if (!strcmp(name, "inputs") && n < sizeof episodes) {
        memcpy(episodes, buf, n);
        episodes[n] = 0;
        return 0;
    }
    if (strcmp(name, "video") || n >= sizeof line) abort();
    memcpy(line, buf, n);
    line[n] = 0;
    return 0;
}
static void snapshot(void)
{
    line[0] = 0;
    snap_locked();
    write_snap();
}
static void start(unsigned drop)
{
    begin_locked();
    g_vdrop = drop;
    g_probes = 1;
    g_probe_failed = 0;
    g_sink_pad = NULL;
}
/* P slice from a synthetic 16x16 black baseline stream (libx264). */
static const uint8_t p_slice[] = {0, 0, 0, 1, 0x41, 0x9a, 0x38, 0x13, 0xea};
static void input(long long t)
{
    stamp = t;
    arrival(p_slice, sizeof p_slice);
}
/* Stock ARM GstBuffer timestamp at +0x18 (vdplayer push and vpudec output). */
static void output_pts(long long t, uint64_t pts)
{
    struct { unsigned char header[24]; uint64_t pts; } buf = {{0}, pts};
    stamp = t;
    if (shown(g_sink_pad, &buf, NULL) != 1) abort();
}
static void output(long long t)
{
    output_pts(t, (uint64_t)t * 1000000);
}
static int expect(const char *label, const char *word)
{
    snapshot();
    int ok = strstr(line, word) != NULL;
    printf("%s %s: %s\n", ok ? "ok" : "FAIL", label, word);
    if (!ok) printf("published: %s", line);
    return ok;
}
static int short_gap_edges(void)
{
    static const int gaps[] = {95, 96, 99, 100, 101, 102, 103, 104, 112,
                               113, 124, 125, 149, 150, 199, 200, 250, 251};
    start(VD_MISS); /* independent of the decoder's sink probe and drop property */
    long long t = 120001;
    input(t);
    for (unsigned i = 0; i < sizeof gaps / sizeof *gaps; i++)
        input(t += gaps[i]);
    return expect("short gap bin edges", " short=2/2/2/2/2/2/2/2/2:");
}

static int short_gap_minute_ring(void)
{
    start(VD_MISS);
    input(179850);
    input(180050); /* the ending minute owns a gap across the boundary */
    int ok = expect("short gap minute boundary",
                    " short=2/0/0/0/0/0/0/0/0:-;3/0/0/0/0/0/0/0/1:180050/200");
    input(240001);
    input(300001);
    input(360001); /* same ring slot as minute 2 in a four-minute ring */
    ok &= expect("short gap minute ring wraps", " short=3/0/0/0/0/0/0/0/1:180050/200;"
                 "4/0/0/0/0/0/0/0/0:-;5/0/0/0/0/0/0/0/0:-;6/0/0/0/0/0/0/0/0:-");
    long long t = 360001 + (1LL << 32) + 101;
    input(t); /* narrowing this interval before testing its range produces 101 */
    char word[96];
    /* The stall-record build publishes pics= after short=, so the histogram is no
       longer the last field. Match its prefix: the minute itself is the 64-bit test. */
    snprintf(word, sizeof word, " short=%lld/0/0/0/0/0/0/0/0:-", t / 60000);
    ok &= expect("short gap large interval does not wrap", word);
    return ok;
}

static int short_gap_samples(void)
{
    start(VD_MISS);
    long long t = 360001;
    input(t);
    input(t += 105);
    input(t += 250);
    int ok = expect("short gap sample below capacity", " short=6/0/0/0/1/0/0/0/1:360106/105,360356/250\n");

    start(VD_MISS);
    long long ends[400];
    t = 360001;
    input(t);
    for (unsigned i = 0; i < sizeof ends / sizeof *ends; i++) {
        ends[i] = t += 101 + i % 40;
        input(t);
    }
    const char *hist = " short=6/0/10/20/90/120/160/0/0:";
    ok &= expect("short gap counts survive sample capacity", hist);
    const char *sample = strstr(line, hist);
    if (!sample) return 0;
    sample += strlen(hist);
    int earlier = 0, smaller = 0;
    long long prev = 0;
    for (unsigned i = 0; i < 4; i++) {
        long long at;
        unsigned gap;
        int n = 0;
        if (sscanf(sample, "%lld/%u%n", &at, &gap, &n) != 2 || at <= prev) {
            puts("FAIL short gap samples are four distinct ordered observations");
            return 0;
        }
        unsigned j = 0;
        while (j < sizeof ends / sizeof *ends && ends[j] != at) j++;
        if (j == sizeof ends / sizeof *ends || gap != 101 + j % 40 ||
            sample[n] != (i == 3 ? '\n' : ',')) {
            puts("FAIL short gap samples retain exact end times and durations");
            return 0;
        }
        prev = at;
        sample += n + 1;
        earlier |= j < 396;
        smaller |= gap < 137;
    }
    printf("%s short gap samples survive overflow without selecting the latest or longest four\n",
           earlier && smaller ? "ok" : "FAIL");
    return ok && earlier && smaller;
}

/* S123b: read the four sample end times the preload published for one minute. */
static int short_sample_ends(long long minute, long long *ends, int cap)
{
    char word[64];
    snprintf(word, sizeof word, " short=%lld/", minute);
    const char *p = strstr(line, word);
    if (!p) return -1;
    const char *sep = strchr(p + strlen(word), ':');
    if (!sep) return -1;
    p = sep + 1;
    if (*p == '-') return 0;
    int n = 0;
    while (*p) {
        long long at;
        unsigned gap;
        int used = 0;
        if (sscanf(p, "%lld/%u%n", &at, &gap, &used) != 2 || n >= cap) return -1;
        ends[n++] = at;
        p += used;
        if (*p != ',') break;
        p++;
    }
    return n;
}

/* S123b: across many early boot minutes every arrival position must have close to the same chance
   of remaining. A minute-seeded xorshift whose first output is always near 0x80000000 kept evicting
   the third arrival; disabling replacement altogether kept only the first four. */
static int short_gap_reservoir_distribution(void)
{
    int ok = 1;
    const int minutes = 80;
    for (unsigned gaps = 5; gaps <= 10; gaps += 5) {
        int seen[10] = {0};
        for (int m = 0; m < minutes; m++) {
            start(VD_MISS);
            long long base = (long long)m * 60000, t = base + 1000;
            input(t);
            for (unsigned g = 0; g < gaps; g++)
                input(t += 105);
            stamp = base + 59000;
            snapshot();
            long long ends[4];
            int n = short_sample_ends(m, ends, 4);
            if (n != 4) {
                printf("FAIL short gap reservoir n=%u minute=%d samples=%d\n", gaps, m, n);
                return 0;
            }
            for (int i = 0; i < n; i++) {
                int g = (int)((ends[i] - (base + 1000)) / 105) - 1;
                if (g < 0 || g >= (int)gaps) {
                    printf("FAIL short gap reservoir unknown arrival n=%u at=%lld\n", gaps, ends[i]);
                    return 0;
                }
                seen[g]++;
            }
        }
        double expected = 4.0 / gaps;
        for (unsigned g = 0; g < gaps; g++) {
            double rate = (double)seen[g] / minutes;
            ok &= rate > expected * 0.6 && rate < expected * 1.4;
        }
        printf("%s short gap reservoir n=%u:", ok ? "ok" : "FAIL", gaps);
        for (unsigned g = 0; g < gaps; g++) printf(" %d", seen[g]);
        printf(" (expected %.1f of %d)\n", expected, minutes);
    }
    return ok;
}

static int ascending(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}
static int burst(void)
{
    enum { N = 192 };
    int a[N], d[N], delays[N], first[6] = {5}, peak = 0, first_high = 0, stretch = 0;
    /* An empty pipeline before the hole. After 132 fast frames, 30 fps allows it to drain. */
    start(VD_OFF);
    input(120000);
    output(120004);
    for (int i = 0; i < N; i++) {
        a[i] = 121000 + (i < 132 ? i * 1000 / 66 : 2000 + (i - 132) * 1000 / 30);
        d[i] = 121004 + i * 1000 / 60;
        if (d[i] < a[i] + 4) d[i] = a[i] + 4;
        delays[i] = d[i] - a[i];
        int sec = d[i] / 1000 - 120;
        if (!first[sec]) first[sec] = delays[i] + 1;
        if (delays[i] > 100) {
            if (!first_high) first_high = d[i];
            stretch = d[i] - first_high;
        }
    }
    for (int i = 0, j = 0; j < N;) {
        if (i < N && a[i] <= d[j]) {
            input(a[i++]);
            if (i - j > peak) peak = i - j;
        } else {
            output(d[j++]);
            if (j == 65 || j == 141) snapshot(); /* append to an already ranked publication */
        }
    }
    printf("66/60 fps: first %d ms, end of burst %d ms, drained %d ms\n",
           delays[0], delays[132], delays[N - 1]);
    int sorted[N + 1];
    sorted[0] = 4; /* pre-hole frame also belongs to this clock minute */
    memcpy(sorted + 1, delays, sizeof delays);
    qsort(sorted, N + 1, sizeof *sorted, ascending);
    char want[120];
    snprintf(want, sizeof want, " lat=2/%d/%d/%d/%d/%d/0/193/193", sorted[N / 2],
             sorted[((N + 1) * 95 + 99) / 100 - 1], sorted[N], stretch, peak);
    int ok = expect("burst p50/p95/max/over100/peak/unmatched", want);
    snprintf(want, sizeof want, " worst=121000/1000/%zu/1/1/", sizeof p_slice);
    ok &= expect("the frame ending the hole", want);
    ok &= expect("gap endpoint delay", "/0/-1/4 ");
    const char *samples = strstr(line, " lnear=");
    int have = samples != NULL;
    if (samples) {
        samples += strlen(" lnear=");
        for (int sec = (int)V.sec - 63; sec <= (int)V.sec; sec++) {
            char *end;
            long value = strtol(samples, &end, 10);
            if (end == samples || (sec >= 120 && value != first[sec - 120])) { have = 0; break; }
            samples = end + 1;
        }
    }
    printf("%s nearest sink frame at each second (lag ms): %d %d %d %d %d\n",
           have ? "ok" : "FAIL", first[0]-1, first[1]-1, first[2]-1, first[3]-1, first[4]-1);
    ok &= have;
    /* Keep an input outstanding over a minute boundary. */
    input(179998);
    output(180002);
    for (int i = 1; i <= 60; i++) {
        input(180000 + i * 16);
        output(180004 + i * 16);
    }
    ok &= expect("queue crosses the minute, steady pipeline", "3/4/4/4/0/1/0");
    return ok;
}
static int fail_push(void *p, int hi, const uint8_t *buf, size_t n, uint32_t lo, uint32_t th)
{
    (void)p; (void)hi; (void)buf; (void)n; (void)lo; (void)th;
    return 1;
}
static int play_ok(void *p, int hi, int a, int b)
{
    (void)p; (void)hi; (void)a; (void)b;
    return 0;
}
static void no_publisher(void) {} /* the tested edge-only publication path */

/* Drive the production push wrapper so the streaming thread can distinguish an
 * accepted input from the one still inside appsrc. Only the display clock and
 * service times below are synthetic (3 ms/decode, up to 17 ms/display slot). */
static int push_ok(void *p, int hi, const uint8_t *d, size_t n, uint32_t lo, uint32_t th)
{
    (void)p; (void)hi; (void)d; (void)n; (void)lo; (void)th;
    return 0;
}
static char sink_pad, second_sink_pad;
static int fail_probe;
static unsigned long install_probe(void *pad, void *cb, void *user)
{
    (void)user;
    return !fail_probe && (pad == &sink_pad || pad == &second_sink_pad) && cb == (void *)shown;
}
static void *make_sink(const char *name, const char *id)
{
    if (strcmp(name, "mfw_v4lsink")) return NULL;
    return id && !strcmp(id, "second") ? &second_sink_pad : &sink_pad;
}
static void *pad_of(void *el, const char *name) { return !strcmp(name, "sink") ? el : NULL; }
static void unref_pad(void *pad) { if (pad != &sink_pad && pad != &second_sink_pad) abort(); }
static void *ref_pad(void *pad) { if (pad != &sink_pad) abort(); return pad; }
static unsigned long install_events(void *pad, void *cb, void *user)
{
    (void)user;
    return (pad == &sink_pad || pad == &second_sink_pad) && cb == (void *)sink_event;
}
/* Only the clock is simulated in the decision tests. Enforce the ARM gate's
 * one-extra-reference contract whenever the sink probe holds a picture. */
static void *pinned;
static void *pin(void *buf) { if (pinned) abort(); return pinned = buf; }
static void unpin(void *buf) { if (pinned != buf) abort(); pinned = NULL; }
static void accepted(long long t)
{
    stamp = t;
    if (gst_media_video_player_appsrc_push_buffer(NULL, 0, p_slice, sizeof p_slice, 0, 0)) abort();
}
static int displayed(long long t)
{
    static uint64_t buffers[2][4] = {{0, 0, 0, 12345}, {0, 0, 0, 67890}};
    void *buf = pinned == buffers[0] ? buffers[1] : buffers[0];
    stamp = t;
    return shown(&sink_pad, buf, NULL);
}
static void cold(void)
{
    static int clock_ready;
    if (!clock_ready) {
        if (pthread_cond_init(&delivery_cv, NULL)) abort();
        clock_ready = 1;
    }
    if (pinned) {
        n_deinit = play_ok;
        gst_media_video_player_deinit(NULL, 0, 0, 0);
        if (pinned) abort();
    }
    start(VD_OFF);
    g_probes = 0;
    delivery_running = 1; /* ARM gate runs both real timers */
    n_make = make_sink; n_pad = pad_of; n_probe = install_probe; n_unref = unref_pad;
    n_event_probe = install_events; n_pad_ref = ref_pad; n_buf_ref = pin; n_buf_unref = unpin;
    gst_element_factory_make("mfw_v4lsink", "sink");
    n_push = push_ok;
}
static void warm(long long t)
{
    cold();
    accepted(t);
    if (!displayed(t + 3)) abort();
}
/* The pinned receiver pushes both a configuration work item and a data work
 * item through the same player entry point. Model a Play that never goes idle. */
static int start_pairing(void)
{
    static const uint8_t sps[] = {0, 0, 0, 1, 0x67, 0x42, 0, 0x1e, 0xf4, 0xf2};
    static const uint8_t pps[] = {0, 0, 1, 0x68, 0xce, 0x3c, 0x80};
    int ok = 1;
    cold();
    n_play = play_ok;
    for (int play = 0; play < 2; play++) {
        long long t = 299650 + 350 * play;
        stamp = t;
        if (gst_media_video_player_play(NULL, 0, 0, 0)) abort();
        if (gst_media_video_player_appsrc_push_buffer(NULL, 0, sps, sizeof sps, 0, 0)) abort();
        stamp = t + 33;
        if (gst_media_video_player_appsrc_push_buffer(NULL, 0, pps, sizeof pps, 0, 0)) abort();
        for (int i = 2; i < 10; i++) {
            accepted(t + i * 33);
            ok &= displayed(t + i * 33 + 4);
        }
        snapshot();
        char want[48];
        snprintf(want, sizeof want, "%u/4/4/4/0/1/0/8/8", 4u + play);
        char *lat = strstr(line, " lat=");
        if (lat) lat[strcspn(lat, "\n")] = 0;
        int paired = lat && strstr(lat, want);
        printf("%s Play %d steady%s\n", paired ? "ok" : "FAIL", play + 1, lat ? lat : " (no lag)");
        unsigned admitted = 0;
        for (int i = 0; i < 4; i++) accepted(t + 330 + i);
        for (int i = 0; i < 4; i++)
            if (displayed(t + 340 + i)) admitted |= 1u << i;
        printf("%s Play %d burst admission mask=%#x at +343 ms\n",
               admitted == 8 ? "ok" : "FAIL", play + 1, admitted);
        ok &= paired && admitted == 8;
    }
    return ok;
}

static const uint8_t sets[] = {0,0,1,0x67,0x42,0,0,3,1,0x20,0,0,0,1,0x68,0xce};
static void config(long long t)
{
    stamp = t;
    if (gst_media_video_player_appsrc_push_buffer(NULL, 0, sets, sizeof sets, 0, 0)) abort();
}
/* The stock work item is one Annex B message. Simulate callback order, including
 * one decoded buffer during Play itself and an IDR after a long configuration. */
static int during_play(void *p, int hi, int a, int b)
{
    displayed(stamp);
    return play_ok(p, hi, a, b);
}
static int refused_play(void *p, int hi, int a, int b)
{
    return !play_ok(p, hi, a, b);
}
static int stop_ok(void *p, int hi) { (void)p; (void)hi; return 0; }
static int refused_stop(void *p, int hi) { return !stop_ok(p, hi); }

static void trace_play(long long at)
{
    cold();
    stamp = at;
    n_play = play_ok;
    if (gst_media_video_player_play(NULL, 0, 0, 0)) abort();
}

static int play_interval_rows(void)
{
    trace_play(58856);
    input(58945);
    publish_due();
    char before_stop[sizeof line];
    strcpy(before_stop, line);
    int ok = strstr(play_rows, " 58856/0\n") != NULL;
    stamp = 108605;
    n_stop = stop_ok;
    gst_media_video_player_stop(NULL, 0);
    publish_due(); /* the Stop must publish even without a later frame or deinit */
    ok &= strstr(play_rows, " 58856/108605\n") != NULL;
    ok &= !strcmp(before_stop, line); /* Stop must not refresh the video-window policy's frame record */
    stamp = 115000;
    n_play = refused_play;
    gst_media_video_player_play(NULL, 0, 0, 0);
    ok &= strstr(play_rows, " 58856/108605\n") != NULL;
    stamp = 120001;
    n_play = play_ok;
    gst_media_video_player_play(NULL, 0, 0, 0);
    ok &= strstr(play_rows, " 58856/108605,120001/0\n") != NULL;
    stamp = 120200;
    n_stop = refused_stop;
    ok &= gst_media_video_player_stop(NULL, 0) != 0;
    publish_due();
    ok &= strstr(play_rows, " 58856/108605,120001/0\n") != NULL;
    stamp = 120400; /* no measurable pause between these two stock calls */
    n_stop = stop_ok;
    gst_media_video_player_stop(NULL, 0);
    gst_media_video_player_play(NULL, 0, 0, 0);
    ok &= strstr(play_rows, " 58856/108605,120001/0\n") != NULL;
    stamp = 121000;
    n_deinit = play_ok;
    gst_media_video_player_deinit(NULL, 0, 0, 0);
    ok &= strstr(play_rows, " 58856/108605,120001/121000\n") != NULL;
    printf("%s accepted Play, Stop, resume and deinit intervals\n", ok ? "ok" : "FAIL");
    return ok;
}

static int trace_row(const char *label, long long at, const char *expected)
{
    publish_due();
    char key[32];
    snprintf(key, sizeof key, "%lld ", at);
    const char *row = strstr(start_rows, key);
    if (row) row += strlen(key);
    size_t len = row ? strcspn(row, "\n") : 0;
    int ok = row && strlen(expected) == len && !strncmp(row, expected, len);
    printf("%s %s: %.*s\n", ok ? "ok" : "FAIL", label,
           row ? (int)len : 6, row ? row : "absent");
    return ok;
}

/* Feed the real push and probe in clock order. One decoder takes 10 or 80 ms
 * for the IDR and 4 ms per P slice. A P slice arrives every 33 ms. */
static int startup_decode_table(void)
{
    static const uint8_t sps[] = {0,0,1,0x67}, pps[] = {0,0,1,0x68}, sei[] = {0,0,1,6};
    static const uint8_t idr[4096] = {0,0,1,0x65}, mixed[4096] = {0,0,1,7,0,0,1,8,0,0,1,5};
    static const uint8_t slice[256] = {0,0,1,0x41};
    enum { PAIR, EXTRA_SEI, SPLIT_SETS, MIXED_IDR };
    enum { HEALTHY, MISSING_IDR, ONE_LATE };
    static const struct {
        const char *name;
        int config, decoder, pre, callbacks;
        const char *slots[2];
    } cases[] = {
        {"healthy", PAIR, HEALTHY, 0, 7, {"s7+8,L5,M1,M1,M1,M1,M1,M1", "s7+8,l5,m1,M1,M1,M1,M1,M1"}},
        {"missing IDR", PAIR, MISSING_IDR, 0, 6, {"s7+8,l5,M1,M1,M1,M1,M1,M1", "s7+8,l5,m1,M1,M1,M1,M1,M1"}},
        {"one picture late", PAIR, ONE_LATE, 0, 6, {"s7+8,l5,M1,M1,M1,M1,M1,M1", "s7+8,l5,m1,M1,M1,M1,M1,M1"}},
        {"SEI before IDR", EXTRA_SEI, HEALTHY, 0, 6, {"s7+8,s6,L5,M1,M1,M1,M1,M1", "s7+8,s6,l5,m1,M1,M1,M1,M1"}},
        {"split sets", SPLIT_SETS, HEALTHY, 0, 6, {"s7,s8,L5,M1,M1,M1,M1,M1", "s7,s8,l5,m1,M1,M1,M1,M1"}},
        {"sets with IDR", MIXED_IDR, HEALTHY, 0, 7, {"s7+8,L5+7+8,M1,M1,M1,M1,M1,M1", "s7+8,l5+7+8,m1,M1,M1,M1,M1,M1"}},
        {"pre-input picture", PAIR, HEALTHY, 1, 7, {"s7+8,L5,M1,M1,M1,M1,M1,M1", "s7+8,l5,m1,M1,M1,M1,M1,M1"}},
        {"pre-input and missing IDR", PAIR, MISSING_IDR, 1, 6, {"s7+8,l5,M1,M1,M1,M1,M1,M1", "s7+8,l5,m1,M1,M1,M1,M1,M1"}},
    };
    int ok = 1;
    long long at = 620000;
    for (int col = 0; col < 2; col++) {
        int first_ms = col ? 80 : 10;
        for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++, at += 1000) {
            trace_play(at);
            if (cases[i].pre) displayed(at + 50);
            stamp = at + 200;
            if (cases[i].config == SPLIT_SETS) {
                gst_media_video_player_appsrc_push_buffer(NULL, 0, sps, sizeof sps, 0, 0);
                stamp++;
                gst_media_video_player_appsrc_push_buffer(NULL, 0, pps, sizeof pps, 0, 0);
            } else {
                config(stamp);
                if (cases[i].config == EXTRA_SEI) {
                    stamp++;
                    gst_media_video_player_appsrc_push_buffer(NULL, 0, sei, sizeof sei, 0, 0);
                }
            }
            long long idr_at = ++stamp;
            gst_media_video_player_appsrc_push_buffer(NULL, 0, cases[i].config == MIXED_IDR ? mixed : idr,
                                                     sizeof idr, 0, 0);
            long long done = idr_at + first_ms;
            int decoded = 0;
            for (int p = 1; p <= 7; p++) {
                long long next = idr_at + p * 33;
                while (done < next) {
                    int picture = decoded - (cases[i].decoder == ONE_LATE);
                    if (picture >= 0 && !(picture == 0 && cases[i].decoder == MISSING_IDR)) displayed(done);
                    long long queued = idr_at + ++decoded * 33;
                    done = (done > queued ? done : queued) + 4;
                }
                stamp = next;
                gst_media_video_player_appsrc_push_buffer(NULL, 0, slice, sizeof slice, 0, 0);
            }
            char label[64], expected[100];
            snprintf(label, sizeof label, "%s, first decode %d ms", cases[i].name, first_ms);
            snprintf(expected, sizeof expected, "%d %s %d", cases[i].pre, cases[i].slots[col], cases[i].callbacks);
            ok &= trace_row(label, at, expected);
        }
    }
    return ok;
}

static int startup_trace(void)
{
    cold();
    stamp = 610000;
    accepted(stamp);                  /* before Play, outside its observation */
    n_play = during_play;
    gst_media_video_player_play(NULL, 0, 0, 0);
    config(610001);                   /* no intervening output */
    uint8_t mixed[4096] = {0};
    memcpy(mixed, sets, sizeof sets);
    memcpy(mixed + 4090, (uint8_t[]){0,0,1,0x65,0xac,0x80}, 6);
    arrival(mixed, sizeof mixed);
    displayed(610009);
    uint8_t mid[256] = {0,0,1,0x41,0x9a,0,0,1,0x41};
    arrival(mid, sizeof mid);
    input(610020);                    /* input three had no output */
    displayed(610021);
    for (int i = 0; i < 4; i++) input(610030+i);
    publish_due();                    /* eighth interval is still open */
    int ok = !strstr(start_rows, "610000 ");
    input(610080);                    /* closes the eighth interval */
    displayed(610081);                /* belongs to input nine */
    n_play = play_ok;
    stamp = 611000;
    gst_media_video_player_play(NULL, 0, 0, 0);
    arrival((uint8_t[]){0x40}, 1);   /* unknown framing, then a short play */
    stamp = 612000;
    n_play = refused_play;
    gst_media_video_player_play(NULL, 0, 0, 0);
    stamp = 613000;
    n_play = play_ok;
    gst_media_video_player_play(NULL, 0, 0, 0);
    /* A length prefix/payload can contain the bytes of a start code. */
    const uint8_t unknown[] = {0x46,0,0,1,0x68,1};
    arrival(unknown, sizeof unknown);
    const uint8_t dense[] = {0,0,1,9,0x10, 0,0,1,6,0x80, 0,0,1,7,0x42, 0,0,1,8,0xce};
    arrival(dense, sizeof dense);     /* AUD, SEI and both sets */
    for (int i = 2; i < 8; i++) input(613000+i);
    input(613009);                    /* ninth arrival closes the eighth zero */
    n_deinit = play_ok;
    gst_media_video_player_deinit(NULL, 0, 0, 0);
    publish_due();
    ok &= strstr(start_rows, "610000 1 s7+8,L5+7+8,m1,S1,s1,s1,s1,s1 2\n") != NULL;
    ok &= strstr(start_rows, "613000 0 s-,s000003c0,s1,s1,s1,s1,s1,s1 0\n") != NULL;
    ok &= strstr(start_rows, "611000 0 u- 0\n") != NULL && !strstr(start_rows, "612000 ");
    printf("%s first eight Play inputs, pre-input decode, partial and refused Play\n",
           ok ? "ok" : "FAIL");
    if (!ok) printf("published video-starts: %s\n", start_rows);

    trace_play(614000);
    config(614020);
    accepted(614021);
    n_stop = stop_ok;
    gst_media_video_player_stop(NULL, 0);
    ok &= trace_row("Stop before decode", 614000, "0 s7+8,u1 0");

    trace_play(615000);
    accepted(615010);
    ok &= displayed(615014);
    for (int i = 0; i < 4; i++) accepted(615030 + i);
    ok &= !displayed(615040);         /* first of the bunch is held */
    accepted(615045);
    if (!pinned) return 0;
    stamp = held.until;
    held.chaining = delivery_busy = 1;
    delivery_thread = pthread_self();
    ok &= shown(&sink_pad, pinned, NULL);
    release_picture(held.refs);       /* the worker's chain consumed the reference */
    memset(&held, 0, sizeof held);
    delivery_busy = 0;
    accepted(stamp + 1);
    gst_media_video_player_stop(NULL, 0);
    ok &= trace_row("timed redelivery", 615000, "0 S1,s1,s1,s1,S1,s1,u1 2");

    trace_play(616000);
    accepted(616010);
    ok &= displayed(616014);
    accepted(616043);
    gst_element_factory_make("mfw_v4lsink", "second");
    accepted(616076);
    output(616080);                   /* callback on the second pad, ambiguous coverage */
    accepted(616109);
    gst_media_video_player_stop(NULL, 0);
    ok &= trace_row("second sink during trace", 616000, "0 S1,u1,u1,u1 1");
    return ok;
}

static int parameter_sets(void)
{
    /* A slice beyond the key-frame observer's 64-byte window still makes
     * this a picture. Unknown framing keeps its ordinary pairing too. */
    uint8_t mixed[96];
    memset(mixed, 0x55, sizeof mixed);
    memcpy(mixed, sets, sizeof sets);
    memcpy(mixed + 90, (uint8_t[]){0,0,1,0x65,0xac,0x80}, 6);
    static const uint8_t unknown[] = {0x40,0,0,1,0x67,1};
    const uint8_t *sample[] = {mixed, unknown};
    size_t size[] = {sizeof mixed, sizeof unknown};
    cold();
    config(240000);
    config(240003);
    config(240006);
    for (unsigned i = 0; i < 2; i++) {
        stamp = 240020 + 20*i;
        if (gst_media_video_player_appsrc_push_buffer(NULL, 0, sample[i], size[i], 0, 0) ||
            !displayed(stamp + 4)) abort();
    }
    int ok = expect("mixed and unknown messages still pair", " lat=4/4/4/4/0/1/0/2/2");
    ok &= expect("configuration still counted on the wire", " frames=5 out=2 ");

    warm(240000);
    accepted(240016);
    accepted(240033);
    accepted(240050);
    if (!displayed(240051)) abort();
    config(240060);
    config(240061);
    accepted(240066);
    accepted(240083);
    int pass = displayed(240085);
    printf("%s configuration cannot turn two new pictures into four\n", pass ? "ok" : "FAIL");
    ok &= pass;

    warm(240000);
    accepted(240016);
    config(240900); /* first message after both probes went quiet */
    accepted(240930);
    ok &= displayed(240934);
    ok &= expect("configuration at the quiet boundary clears the old picture", " lat=4/3/4/4/0/1/1/2/2");

    warm(240000);
    for (int i = 0; i < 4; i++) accepted(240010 + i);
    for (int i = 0; i < 4; i++) ok &= displayed(240020 + i) == (i == 3);
    config(240040); /* a static display does not owe a decode for these sets */
    accepted(240200);
    ok &= displayed(240204);
    ok &= expect("configuration does not start the recovery timer", ":3/3/4/1\n");
    accepted(240220);
    stamp = 240230;
    n_push = fail_push;
    if (!gst_media_video_player_appsrc_push_buffer(NULL, 0, sets, sizeof sets, 0, 0)) abort();
    ok &= displayed(240240);
    ok &= expect("failed configuration preserves pending picture and fallback",
                 "4/4/20/20/0/4/0/4/4:3/3/4/1!p");
    return ok;
}

static int catchup(void)
{
    int ok = 1;
    cold();
    accepted(300000); /* an unidentified input has not produced a picture */
    for (int i = 0; i < 8; i++) accepted(300050 + i);
    unsigned passed = 0;
    for (int i = 0; i < 8; i++) passed += displayed(300060 + 3*i);
    printf("%s startup before a clean hand-off: %u/8 admitted\n", passed == 8 ? "ok" : "FAIL", passed);
    ok &= passed == 8;
    for (int hz = 30; hz <= 60; hz += 30) {
        long long t = 300000;
        warm(t);
        for (int i = 1; i <= 3; i++) accepted(t + i * 1000 / hz);
        int first = displayed(t + 3 * 1000 / hz + 1);
        for (int i = 4; i <= 5; i++) accepted(t + i * 1000 / hz);
        unsigned pending = V.queue_count;
        int second = displayed(t + 5 * 1000 / hz + 1);
        int pass = pending == 4 && first && second;
        printf("%s even %d Hz, %u pending, two arrivals since callback: admitted=%d,%d\n",
               pass ? "ok" : "FAIL", hz, pending, first, second);
        ok &= pass;
    }
    /* Exercise each half of the burst trigger alone. Drain each run. */
    for (int spaced = 0; spaced <= 1; spaced++) {
        long long t = 300000;
        int interval = spaced ? 34 : 2;
        warm(t);
        for (int i = 1; i <= 3; i++) accepted(t + i * interval);
        if (!spaced) ok &= displayed(t + 3 * interval + 1);
        accepted(t + 4 * interval);
        if (!spaced) accepted(t + 5 * interval);
        long long decode = t + (spaced ? 4 : 5) * interval + 1;
        int first = displayed(decode);
        printf("%s catch-up on %s alone\n", first ? "FAIL" : "ok",
               spaced ? "four since callback" : "four within 33 ms");
        ok &= !first;
        for (int i = 1; i < 4; i++) ok &= displayed(decode + i) == (i == 3);
    }
    warm(178000);
    for (int i = 1; i <= 60; i++) {
        long long at = 178000 + i * 1000 / 60;
        accepted(at);
        if (!displayed(at + 3)) ok = 0;
    }
    /* The next refresh can release the streaming thread up to 16 ms later.
     * The first three decoded outputs arrive in the preceding clock minute.
     * The third becomes discardable only on the next minute's first decode. */
    for (int i = 0; i < 8; i++) accepted(179975 + i);
    long long t = 179991;
    unsigned kept = 0;
    for (int i = 0; i < 8; i++) {
        if (displayed(t)) {
            kept++;
            if (i != 7) ok = 0;
            if (i != 7) t += 17;
        }
        if (i != 7) t += 3;
    }
    printf("%s catch-up newest at +%lld ms from first arrival (+%lld from bunch completion), kept=%u\n",
           ok && kept == 1 && t - 179982 <= 34 ? "ok" : "FAIL", t - 179975, t - 179982, kept);
    ok &= kept == 1 && t - 179982 <= 34;
    ok &= expect("two confirmed successors before the minute edge", ":2/2/8/6");
    ok &= expect("five confirmed successors after the minute edge", ":5/5/6/1");
    ok &= V.out.frames == 62; /* warm, sixty steady and the newest of eight */

    warm(240000);
    for (int i = 0; i < 3; i++) accepted(240050 + i);
    input(240054); /* stock has not accepted the fourth input yet */
    ok &= displayed(240055);
    ok &= expect("three accepted and one in push: pass", " out=2 ");

    warm(240000);
    for (int i = 0; i < 8; i++) accepted(240050 + i);
    ok &= !displayed(240060);
    int pending_only = V.lat[V.lag_slot].drops == 0;
    printf("%s first held output has no confirmed discard\n", pending_only ? "ok" : "FAIL");
    ok &= pending_only;
    for (int i = 0; i < 3; i++) accepted(240061 + i); /* grows beyond entry depth */
    unsigned growing = 0, again = 0;
    for (int i = 0; i < 10; i++) growing += displayed(240065 + i);
    for (int i = 0; i < 8; i++) accepted(240100 + i);
    for (int i = 0; i < 8; i++) again += displayed(240110 + i);
    int resumed = growing == 4 && again == 1 && !V.disabled;
    printf("%s growing queue: admitted=%u, next bunch=%u\n", resumed ? "ok" : "FAIL", growing, again);
    ok &= resumed;

    warm(240000);
    for (int i = 0; i < 8; i++) accepted(240050 + i);
    ok &= !displayed(240060);
    stamp = 240061;
    n_push = fail_push;
    ok &= gst_media_video_player_appsrc_push_buffer(NULL, 0, (const uint8_t *)"x", 1, 0, 0) != 0;
    int pass_after_failure = displayed(240062) && expect("failed push cause", ":1/1/8/7!p");
    printf("%s failed push restores passage before either deadline\n", pass_after_failure ? "ok" : "FAIL");
    ok &= pass_after_failure;

    warm(240000);
    for (int i = 0; i < 8; i++) accepted(240050 + i);
    for (int i = 0; i < 8; i++) ok &= displayed(240060 + i) == (i == 7);
    accepted(240500); /* silence was fine; this input now needs a hand-off */
    ok &= displayed(240601);
    ok &= expect("late successor after the admitted target latches pass-through", ":7/7/8/1!t");

    warm(240000);
    for (int i = 0; i < 8; i++) accepted(240050 + i);
    for (int i = 0; i < 8; i++) {
        ok &= displayed(240060 + 2*i) == (i == 7);
        if (i < 2) accepted(240061 + 2*i);
    }
    ok &= displayed(240076) && displayed(240079);
    ok &= expect("newer arrivals leave the original target in place", ":7/7/8/3");
    ok &= displayed(240082); /* no matching input */
    ok &= expect("loss of pairing after catch-up latches pass-through", ":7/7/8/3!u");

    warm(240000);
    for (int i = 0; i < 8; i++) accepted(240050 + i);
    int first = displayed(240060), early = displayed(240093), next = displayed(240094);
    int bound = !first && !early && !next && held.until == 240128 && !V.disabled;
    printf("%s per-picture deadline: admitted=%d,%d,%d due=%lld\n",
           bound ? "ok" : "FAIL", first, early, next, held.until);
    ok &= bound;

    warm(240000);
    for (int i = 0; i < 4; i++) accepted(240050 + i);
    ok &= !displayed(240060);
    n_deinit = play_ok;
    gst_media_video_player_deinit(NULL, 0, 0, 0);
    int ended = strstr(line, " ended=1 ") && strstr(line, "4/3/3/3/0/4/4/1/1") && !strstr(line, "fallback=");
    printf("%s end retires the held pair and three unpaired inputs\n", ended ? "ok" : "FAIL");
    ok &= ended;
    warm(240000);
    for (int i = 0; i < 4; i++) accepted(240050 + i);
    ok &= !displayed(240060);
    n_play = play_ok;
    gst_media_video_player_play(NULL, 0, 0, 0);
    printf("%s Play without Stop keeps the last decoded picture deliverable\n", pinned ? "ok" : "FAIL");
    ok &= pinned != NULL;
    ok &= displayed(240064); /* its successor wins */
    return ok;
}

/* The worker owns both references from entry to n_chain through its probe.
 * Stop can invalidate the token in this window without taking the stream lock. */
static int cancelled_delivery(void)
{
    warm(250000);
    for (int i = 0; i < 4; i++) accepted(250010 + i);
    if (displayed(250020)) return 0;
    void *buf = pinned;
    held.chaining = delivery_busy = 1;
    delivery_thread = pthread_self();
    n_stop = stop_ok;
    gst_media_video_player_stop(NULL, 0);
    int owned = pinned == buf;
    int admitted = shown(&sink_pad, buf, NULL);
    printf("%s worker keeps reference through cancellation: owned=%d\n", owned ? "ok" : "FAIL", owned);
    printf("%s cancelled worker probe: admitted=%d\n", !admitted ? "ok" : "FAIL", admitted);
    if (pinned) unpin(buf); /* the chain consumes the reference even on probe FALSE */
    memset(&held, 0, sizeof held);
    delivery_busy = 0;
    return owned && !admitted;
}

static int guarded_bunches(void)
{
    static const char *const guard[] = {"worker busy", "stopped", "flushing", "no event probe"};
    int ok = 1;
    for (int k = 0; k < 4; k++) {
        warm(260000);
        if (k == 0) delivery_busy = 1; /* worker still inside another sink */
        if (k == 1) { n_stop = stop_ok; gst_media_video_player_stop(NULL, 0); }
        if (k == 2) {
            unsigned event[5] = {0, 0, 0, 0, 0x13};
            sink_event(&sink_pad, event, NULL);
        }
        if (k == 3) { /* same factory as cold(), with no flush probe available */
            g_probes = 0;
            n_event_probe = NULL;
            gst_element_factory_make("mfw_v4lsink", "sink");
        }
        accepted(260020);
        displayed(260023); /* a clean callback while this guard is active */
        for (int i = 0; i < 4; i++) accepted(260030 + i);
        unsigned pass = 0;
        for (int i = 0; i < 4; i++) pass += displayed(260040 + i);
        printf("%s %s: admitted=%u/4\n", pass == 4 ? "ok" : "FAIL", guard[k], pass);
        ok &= pass == 4;
        delivery_busy = 0;
    }
    return ok;
}

static int fallback_rows(void)
{
    start(VD_OFF);
    input(240000); output(240004);
    stamp = 240010;
    V.tried = 1;
    n_push = fail_push;
    gst_media_video_player_appsrc_push_buffer(NULL, 0, (const uint8_t *)"x", 1, 0, 0);
    input(300000); output(300004);
    snapshot();
    int once = strstr(line, "4/4/4/4/0/1/1/1/1:!p,5/") && !strstr(line, "5/4/4/4/0/1/0/1/1:!");
    printf("%s only the fallback minute has !\n", once ? "ok" : "FAIL");
    input(480000); output(480004); /* the fallback minute has left the publication ring */
    n_deinit = play_ok;
    if (gst_media_video_player_deinit(NULL, 0, 0, 0)) abort();
    int end = strstr(line, " ended=1 ") && strstr(line, " fallback=p") && !strstr(line, ":!");
    printf("%s ended record keeps fallback after the minute expires\n", end ? "ok" : "FAIL");
    start(VD_OFF);
    snapshot();
    return once && end && !strstr(line, " fallback=p");
}

static int mismatch(void)
{
    start(VD_OFF);
    input(240000); /* no corresponding output before both probes go quiet */
    input(241000);
    output(241004);
    int ok = expect("unpaired input excluded at the quiet boundary", " lat=4/4/4/4/0/1/1/1/1");
    start(VD_OFF);
    input(299900);                 /* the decoder holds N until N+1 arrives */
    input(300900); output(300904); /* FIFO now pairs N's hand-off with N+1 */
    ok &= expect("quiet reset charges the new minute and labels the 4 ms order estimate",
                 "5/4/4/4/0/1/1/1/1");
    start(VD_OFF);
    input(240000);                 /* silently swallowed by the decoder */
    input(240016); output_pts(240020, 0); /* zero is present on the stock first buffer */
    input(240032); output_pts(240036, UINT64_MAX);
    ok &= expect("silent loss: both 20 ms pairs ordered, one output restamped",
                 " lat=4/20/20/20/0/2/0/2/1");
    start(VD_OFF);
    input(240000); output(240004);
    output(240100);                /* unmatched, then a farther match this second */
    input(240470); output(240500);
    ok &= expect("closest hand-off survives an unmatched output", ",5 lat=");
    start(VD_OFF);
    input(240000); output(240004);
    n_play = play_ok;
    pthread_once(&q_once, no_publisher);
    if (gst_media_video_player_play(NULL, 0, 0, 0)) abort();
    input(240470); output(240500);
    ok &= expect("closest hand-off survives play", ",5 lat=");
    start(VD_OFF);
    input(240000);
    output(243021); /* sink wakes first: the queued frame really did take 3.021 seconds */
    ok &= expect("a long hand-off with known order", " lat=4/3021/3021/3021/0/1/0");
    output(243100); /* no arrival */
    input(244000);
    output(244006);
    ok &= expect("extra output never invents an arrival", " lat=4/6/3021/3021/0/1/1");
    start(VD_OFF);
    for (int i = 0; i < 150; i++) input(240000 + i);
    for (int i = 0; i < 150; i++) output(240200 + i);
    ok &= expect("128 timestamps: overwritten frames skipped in order",
                 " lat=4/200/200/200/127/150/22");
    start(VD_OFF);
    input(240900); output(240998);
    input(241010); output(241033);
    snapshot();
    /* The sink frame two ms before second 241 is nearer than the one 33 ms after. */
    const char *near = strstr(line, ",99,99");
    int nearest = near && (near[6] == ' ' || near[6] == '\n');
    printf("%s nearest hand-off across a second boundary\n", nearest ? "ok" : "FAIL");
    ok &= nearest;
    start(VD_OFF);
    input(240000);
    V.pub_sec = V.sec; /* no new second: this test publishes synchronously */
    stamp = 240006;
    n_push = fail_push;
    if (gst_media_video_player_appsrc_push_buffer(NULL, 0, (const uint8_t *)"x", 1, 0, 0) != 1) abort();
    output(240009);
    input(240010); output(240014);
    ok &= expect("failed push removed without shifting its neighbour", " lat=4/4/9/9/0/2/1");
    start(VD_OFF);
    input(299870); input(299880); input(299900); input(299940);
    output(299990); output(300010); output(300030); output(300040);
    ok &= expect("late stretch before minute boundary", " lat=4/120/120/120/10/4/0");
    ok &= expect("late stretch after boundary ends at the 100 ms hand-off",
                 "5/130/130/130/30/3/0");
    start(VD_OFF);
    for (int i = 0; i < 4097; i++) {
        input(240000 + 8 * i);
        output(240004 + 8 * i);
    }
    ok &= expect("over 4096 hand-offs: quantiles unavailable, maximum retained",
                 " lat=4/-1/-1/4/0/1/0");
    start(VD_MISS);
    input(300000);
    output(300004);
    snapshot();
    int off_only = !strstr(line, " lat=");
    printf("%s drop unconfirmed: no ordinal latency\n", off_only ? "ok" : "FAIL");
    return ok && off_only;
}
/* The same observation the stock InputReport serializer triggers. */
static void press(long long t)
{
    stamp = t;
    waa_driver_input();
}
static int catchup_press(void)
{
    warm(700000);
    press(700010);
    for (int i = 0; i < 4; i++) accepted(700020 + i);
    for (int i = 0; i < 4; i++) if (displayed(700030 + i) != (i == 3)) return 0;
    accepted(700040);
    displayed(700045);
    stamp = 701010;
    publish_due();
    int ok = strstr(episodes, "700010 10 23 5 2 970 965\n") != NULL;
    printf("%s discarded first arrival: hand=%d shown=%d\n", ok ? "ok" : "FAIL",
           inputs[input_head - 1].hand, inputs[input_head - 1].count[1]);

    press(702000);
    accepted(702010);
    gst_media_video_player_deinit(NULL, 0, 0, 0);
    warm(702020);
    for (int i = 0; i < 8; i++) { accepted(702040 + 2*i); displayed(702041 + 2*i); }
    int isolated = inputs[input_head - 1].hand == -1;
    printf("%s next player cannot supply the missing hand-off\n", isolated ? "ok" : "FAIL");
    return ok && isolated;
}
static int driver_episodes(void)
{
    start(VD_OFF);
    stamp = 400000;
    publish_due();
    int ok = !episodes[0];
    input(400050); /* already queued before the first press */
    press(400100);
    output(400130);
    input(400181); output(400185);
    for (int i = 0; i < 136; i++) press(400200 + i * 2);
    input(400700); output(400720);
    press(401200);
    press(401750); /* distinct but overlaps the previous window */
    input(402000); output(402005); /* inside both windows */
    press(402250); /* exactly 500 ms after the previous report */
    input(402300); output(402305);
    stamp = 403250;
    publish_due();
    const char *want[] = {
        "400100 81 85 2 3 519 535\n",
        "401200 800 805 1 1 800 805\n",
        "401750 250 255 2 2 450 445\n"
    };
    for (unsigned i = 0; i < sizeof want / sizeof *want; i++) {
        int found = strstr(episodes, want[i]) != NULL;
        printf("%s input episode %s", found ? "ok" : "FAIL", want[i]);
        ok &= found;
    }
    unsigned lines = 0;
    for (const char *p = episodes; *p; p++) lines += *p == '\n';
    printf("%s 137 sends coalesce, both windows see overlap, 500 ms stays grouped: %u episodes\n",
           lines == 4 ? "ok" : "FAIL", lines ? lines - 1 : 0);
    return ok && lines == 4;
}
struct input_contention {
    sem_t locked, returned;
    int timed_out;
};

/* A different thread holds the real mutex until the observer returns. */
static void *hold_video_lock(void *arg)
{
    struct input_contention *test = arg;
    struct timespec deadline;
    if (pthread_mutex_lock(&v_mx) || clock_gettime(CLOCK_REALTIME, &deadline)) abort();
    deadline.tv_sec += 2;
    if (sem_post(&test->locked)) abort();
    if (sem_timedwait(&test->returned, &deadline)) {
        if (errno != ETIMEDOUT) abort();
        test->timed_out = 1;
    }
    if (pthread_mutex_unlock(&v_mx)) abort();
    return NULL;
}

static int contended_input(void)
{
    struct input_contention test = {0};
    pthread_t holder;
    if (sem_init(&test.locked, 0, 0) || sem_init(&test.returned, 0, 0) ||
        pthread_create(&holder, NULL, hold_video_lock, &test) || sem_wait(&test.locked)) abort();
    press(500000);
    if (sem_post(&test.returned) || pthread_join(holder, NULL) ||
        sem_destroy(&test.locked) || sem_destroy(&test.returned)) abort();
    if (test.timed_out) {
        puts("FAIL driver input did not return before video lock timeout");
        return 0;
    }
    stamp = 501000;
    publish_due();
    char want[64];
    snprintf(want, sizeof want, "input1 %d 1\n", (int)getpid());
    int ok = !strcmp(episodes, want);
    printf("%s contended input reported as missed only: %s", ok ? "ok" : "FAIL", episodes);
    return ok;
}
static int input_deadline(long long at, int sink, int publish_first)
{
    start(VD_OFF);
    press(at);
    if (sink) input(at + 500);
    if (publish_first) publish_at_lock = at + 1000;
    if (sink) output(at + 999);
    else input(at + 999);
    stamp = at + 1000;
    publish_due();

    const struct input_episode *e = &inputs[(input_head + INPUT_KEEP - 1) % INPUT_KEEP];
    int first = sink ? 500 : publish_first ? -1 : 999;
    int hand = sink && !publish_first ? 999 : -1;
    char want[80];
    snprintf(want, sizeof want, "%lld %d %d %d %d %d %d\n", at, first, hand,
             first >= 0, hand >= 0, sink ? 500 : publish_first ? 1000 : 999, hand >= 0 ? 999 : 1000);
    int ok = strstr(episodes, want) && e->first == first && e->hand == hand &&
             e->count[0] == (first >= 0) && e->count[1] == (hand >= 0);
    printf("%s %s deadline, %s first: first=%d hand=%d frames=%d shown=%d\n",
           ok ? "ok" : "FAIL", sink ? "sink" : "arrival", publish_first ? "publisher" : "frame",
           e->first, e->hand, e->count[0], e->count[1]);
    return ok;
}
/* The factory and probe signatures match the stock calls in vidmon.c.
 * Use the actual hook to move from absent sink to installed/failed probe. */
static int cold_input_sink(long long at, int fail)
{
    start(VD_OFF);
    g_probes = 0;
    n_make = make_sink;
    n_pad = pad_of;
    n_probe = install_probe;
    n_unref = unref_pad;
    press(at);
    stamp = at + 100;
    fail_probe = fail;
    if (gst_element_factory_make("mfw_v4lsink", NULL) != &sink_pad) abort();
    if (fail) {
        /* A later probe can see a hand-off without recovering full coverage. */
        fail_probe = 0;
        if (gst_element_factory_make("mfw_v4lsink", NULL) != &sink_pad) abort();
    }
    input(at + 200);
    output(at + 204);
    stamp = at + 1000;
    publish_due();

    char want[80];
    snprintf(want, sizeof want, "%lld 200 204 1 %d 800 %d\n", at, fail ? -1 : 1, fail ? -1 : 796);
    int ok = strstr(episodes, want) != NULL;
    printf("%s cold sink, probe %s: %s", ok ? "ok" : "FAIL", fail ? "failed" : "installed", want);
    if (!ok) printf("published: %s", episodes);
    return ok;
}
static long long cpu_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (long long)t.tv_sec * 1000000000 + t.tv_nsec;
}
static long long cost(unsigned drop)
{
    enum { PAIRS = 300000 };
    start(drop);
    long long before = cpu_ns();
    for (int i = 0; i < PAIRS; i++) {
        input(1000 + (long long)i * 16);
        output(1004 + (long long)i * 16);
    }
    return (cpu_ns() - before) / PAIRS;
}
int main(void)
{
    int ok = short_gap_edges();
    ok &= short_gap_minute_ring();
    ok &= short_gap_samples();
    ok &= short_gap_reservoir_distribution();
    ok &= burst();
    ok &= mismatch();
    ok &= fallback_rows();
    ok &= startup_trace();
    ok &= startup_decode_table();
    ok &= start_pairing();
    ok &= play_interval_rows();
    ok &= parameter_sets();
    ok &= catchup();
    ok &= cancelled_delivery();
    ok &= guarded_bunches();
    ok &= driver_episodes();
    ok &= contended_input();
    ok &= input_deadline(600000, 0, 1);
    ok &= input_deadline(602000, 1, 1);
    ok &= input_deadline(604000, 0, 0);
    ok &= input_deadline(606000, 1, 0);
    ok &= cold_input_sink(608000, 0);
    ok &= cold_input_sink(610000, 1);
    ok &= catchup_press();
    long long disabled = 0, enabled = 0;
    /* Alternate order. MacBook arm64 quick pod, -O2: 18 ns/pair disabled,
     * 24 ns enabled. The simulated clock excludes syscall and publisher time.
     * Print each run's thread CPU measurement, independent of wall scheduling. */
    for (int i = 0; i < 6; i++) {
        if (i % 2) { enabled += cost(VD_OFF); disabled += cost(VD_MISS); }
        else { disabled += cost(VD_MISS); enabled += cost(VD_OFF); }
    }
    disabled /= 6;
    enabled /= 6;
    printf("vidmon host thread CPU ns per input+sink pair: disabled %lld, enabled %lld, delta %+lld\n",
           disabled, enabled, enabled - disabled);
    start(VD_OFF);
    input(700000);
    for (int i = 1; i <= 11; i++) {
        stamp = 700000 + i * 1000 - 200;
        arrival(sets, sizeof sets); /* parameter sets do not end a picture gap */
        input(700000 + i * 1000);
    }
    snapshot();
    int pictures = strstr(line, " pics=701000/1000,") && strstr(line, ",711000/1000");
    printf("%s picture recoveries survive the top ten and ignore parameter sets\n", pictures ? "ok" : "FAIL");
    ok &= pictures;
    return !ok;
}
