/* Synthetic input and sink clocks for the real vidmon probes. The owner's drive had
 * post-hole arrival seconds at 66 fps and sink seconds at 60. Only the clock and
 * state-file destination are replaced here. No sleeps determine the expected lag. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static long long stamp;
static long fixture_clock(long call, int clock, struct timespec *t)
{
    if (call != SYS_clock_gettime || clock != CLOCK_MONOTONIC) abort();
    t->tv_sec = stamp / 1000;
    t->tv_nsec = (stamp % 1000) * 1000000;
    return 0;
}
#define syscall fixture_clock
#include "../../aacfix/vidmon.c"
#undef syscall

static char line[4096];
int waa_state_write(const char *name, const char *buf, size_t n)
{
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
    g_sink_pad = NULL;
}
static void input(long long t)
{
    static const uint8_t slice[] = {0, 0, 1, 0x41};
    stamp = t;
    arrival(slice, sizeof slice);
}
/* Stock ARM GstBuffer timestamp at +0x18 (vdplayer push and vpudec output). */
static void output_pts(long long t, uint64_t pts)
{
    struct { unsigned char header[24]; uint64_t pts; } buf = {{0}, pts};
    stamp = t;
    if (shown(NULL, &buf, NULL) != 1) abort();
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
    ok &= expect("the frame ending the hole", " worst=121000/1000/4/1/1/");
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
static char sink_pad;
static unsigned long install_probe(void *pad, void *cb, void *user)
{
    (void)user;
    return pad == &sink_pad && cb == (void *)shown;
}
static void *make_sink(const char *name, const char *id)
{
    (void)id;
    return !strcmp(name, "mfw_v4lsink") ? &sink_pad : NULL;
}
static void *pad_of(void *el, const char *name) { return !strcmp(name, "sink") ? el : NULL; }
static void unref_pad(void *pad) { if (pad != &sink_pad) abort(); }
static void *ref_pad(void *pad) { if (pad != &sink_pad) abort(); return pad; }
static unsigned long install_events(void *pad, void *cb, void *user)
{
    (void)user;
    return pad == &sink_pad && cb == (void *)sink_event;
}
/* Only the clock is simulated in the decision tests. Enforce the ARM gate's
 * one-extra-reference contract whenever the sink probe holds a picture. */
static void *pinned;
static void *pin(void *buf) { if (pinned) abort(); return pinned = buf; }
static void unpin(void *buf) { if (pinned != buf) abort(); pinned = NULL; }
static void accepted(long long t)
{
    stamp = t;
    if (gst_media_video_player_appsrc_push_buffer(NULL, 0, (const uint8_t *)"x", 1, 0, 0)) abort();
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
    q_timed = delivery_running = 1; /* ARM gate runs both real timers */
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
static int catchup(void)
{
    int ok = 1;
    cold();
    accepted(300000); /* codec configuration can enter the FIFO before any picture */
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
    for (int i = 0; i < 10; i++) ok &= displayed(240065 + i);
    for (int i = 0; i < 8; i++) accepted(240100 + i);
    for (int i = 0; i < 8; i++) ok &= displayed(240110 + i);
    ok &= expect("growing queue latches pass-through", ":1/1/8/7!");

    warm(240000);
    for (int i = 0; i < 8; i++) accepted(240050 + i);
    ok &= !displayed(240060);
    stamp = 240061;
    n_push = fail_push;
    ok &= gst_media_video_player_appsrc_push_buffer(NULL, 0, (const uint8_t *)"x", 1, 0, 0) != 0;
    int pass_after_failure = displayed(240062) && V.disabled;
    printf("%s failed push restores passage before either deadline\n", pass_after_failure ? "ok" : "FAIL");
    ok &= pass_after_failure;

    warm(240000);
    for (int i = 0; i < 8; i++) accepted(240050 + i);
    for (int i = 0; i < 8; i++) ok &= displayed(240060 + i) == (i == 7);
    accepted(240500); /* silence was fine; this input now needs a hand-off */
    ok &= displayed(240601);
    ok &= expect("late successor after the admitted target latches pass-through", ":7/7/8/1!");

    warm(240000);
    for (int i = 0; i < 8; i++) accepted(240050 + i);
    for (int i = 0; i < 8; i++) {
        ok &= displayed(240060 + 2*i) == (i == 7);
        if (i < 2) accepted(240061 + 2*i);
    }
    ok &= displayed(240076) && displayed(240079);
    ok &= expect("newer arrivals leave the original target in place", ":7/7/8/3");
    ok &= displayed(240082); /* no matching input */
    ok &= expect("loss of pairing after catch-up latches pass-through", ":7/7/8/3!");

    warm(240000);
    for (int i = 0; i < 8; i++) accepted(240050 + i);
    int first = displayed(240060), early = displayed(240093), due = displayed(240094);
    int bound = !first && !early && due && V.disabled;
    printf("%s entire run has one 34 ms deadline: admitted=%d,%d,%d\n",
           bound ? "ok" : "FAIL", first, early, due);
    ok &= bound;

    warm(240000);
    for (int i = 0; i < 4; i++) accepted(240050 + i);
    ok &= !displayed(240060);
    n_deinit = play_ok;
    gst_media_video_player_deinit(NULL, 0, 0, 0);
    int ended = strstr(line, " ended=1 ") && strstr(line, "4/3/3/3/0/4/4/1/1:!");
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

static int fallback_rows(void)
{
    start(VD_OFF);
    input(240000); output(240004);
    stop_catchup(lag_minute(stamp));
    input(300000); output(300004);
    snapshot();
    int once = strstr(line, "4/4/4/4/0/1/0/1/1:!,5/") && !strstr(line, "5/4/4/4/0/1/0/1/1:!");
    printf("%s only the fallback minute has !\n", once ? "ok" : "FAIL");
    input(480000); output(480004); /* the fallback minute has left the publication ring */
    n_deinit = play_ok;
    if (gst_media_video_player_deinit(NULL, 0, 0, 0)) abort();
    int end = strstr(line, " ended=1 ") && strstr(line, " fallback=1") && !strstr(line, ":!");
    printf("%s ended record keeps fallback after the minute expires\n", end ? "ok" : "FAIL");
    start(VD_OFF);
    snapshot();
    return once && end && !strstr(line, " fallback=1");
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
    int ok = burst();
    ok &= mismatch();
    ok &= fallback_rows();
    ok &= catchup();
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
    return !ok;
}
