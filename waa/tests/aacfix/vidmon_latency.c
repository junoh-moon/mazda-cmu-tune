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

static char line[4096], episodes[12288];
int waa_state_write(const char *name, const char *buf, size_t n)
{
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
static int sink_element, sink_pad, fail_probe;
static void *make_sink(const char *factory, const char *name)
{
    if (strcmp(factory, "mfw_v4lsink") || name) abort();
    return &sink_element;
}
static void *get_sink_pad(void *element, const char *name)
{
    if (element != &sink_element || strcmp(name, "sink")) abort();
    return &sink_pad;
}
static unsigned long install_sink_probe(void *pad, void *cb, void *user)
{
    if (pad != &sink_pad || cb != (void *)shown || user) abort();
    return !fail_probe;
}
static void unref_sink_pad(void *pad)
{
    if (pad != &sink_pad) abort();
}
static int cold_input_sink(long long at, int fail)
{
    start(VD_OFF);
    g_probes = 0;
    n_make = make_sink;
    n_pad = get_sink_pad;
    n_probe = install_sink_probe;
    n_unref = unref_sink_pad;
    press(at);
    stamp = at + 100;
    fail_probe = fail;
    if (gst_element_factory_make("mfw_v4lsink", NULL) != &sink_element) abort();
    if (fail) {
        /* A later probe can see a hand-off without recovering full coverage. */
        fail_probe = 0;
        if (gst_element_factory_make("mfw_v4lsink", NULL) != &sink_element) abort();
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
    int ok = burst();
    ok &= mismatch();
    ok &= driver_episodes();
    ok &= contended_input();
    ok &= input_deadline(600000, 0, 1);
    ok &= input_deadline(602000, 1, 1);
    ok &= input_deadline(604000, 0, 0);
    ok &= input_deadline(606000, 1, 0);
    ok &= cold_input_sink(608000, 0);
    ok &= cold_input_sink(610000, 1);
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
