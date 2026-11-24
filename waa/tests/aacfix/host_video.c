/* Test only (host): the video measurement (waa/aacfix/vidmon.c, compiled into this program with its state directory
 * moved into a temporary one) in front of vstandin.c. Run by gate.py:
 *   host_video <state dir> [small|nothread]   (small: built with -DVIDMON_LINE=1024; nothread: no thread can be made)
 * The car's two video threads are two threads here: the arrival hook (aap_service's video worker, the stock push;
 * the receiver acknowledges the frame to the phone only after it returns) and the display probe (the sink's
 * streaming thread). The state directory can be made slow: mkdir, the first call of every publication, is this
 * program's own (the preload's call lands here) and, when asked, sleeps in every thread but the test's main one, as
 * a stalled write would.
 * Prints "ok ..." per check and "VIDEO PASS". */
#define _GNU_SOURCE
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

extern int gst_media_video_player_appsrc_push_buffer(void *p, int hi, const uint8_t *d, size_t n, uint32_t lo,
                                                     uint32_t th);
extern int gst_media_video_player_deinit(void *p, int hi, int a, int b);
extern int gst_media_video_player_play(void *p, int hi, int a, int b);
extern void vstandin_play_ret(int r);
extern void *gst_element_factory_make(const char *factory, const char *name);
extern void *vstandin_probe(void);
extern void vstandin_drop_prop(int has);
extern unsigned vstandin_sets(void);
extern void *vstandin_set_on(void);
typedef int (*probe_cb)(void *pad, void *buf, void *user);

static const char *dir;
static volatile int slow_ms, in_slow;
static volatile pid_t main_tid, arr_tid, count_tid;
static volatile unsigned counted, arr_io; /* mkdir calls of the state directory from count_tid, from arr_tid */
static volatile long long arr_max; /* the longest arrival hook call (us) */
static int fails;
static char *pub_lo; /* the publisher thread's stack (its first mkdir records it) */
static size_t pub_size;
static int pub_policy = -1; /* the publisher's scheduling policy */
#define CHECK(c, ...) do { if (c) break; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; return; } while (0)

static pid_t tid(void) { return (pid_t)syscall(SYS_gettid); }
static long long now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
int mkdir(const char *path, mode_t mode) /* the preload's publication starts here */
{
    if (dir && !strcmp(path, dir)) {
        if (count_tid && tid() == count_tid) counted++;
        if (arr_tid && tid() == arr_tid) arr_io++;
        if (!pub_lo && tid() != main_tid && tid() != arr_tid) { /* no other thread of this program publishes */
            pthread_attr_t a;
            void *lo;
            pub_policy = sched_getscheduler(0);
            if (!pthread_getattr_np(pthread_self(), &a)) {
                if (!pthread_attr_getstack(&a, &lo, &pub_size)) pub_lo = lo;
                pthread_attr_destroy(&a);
            }
        }
        if (slow_ms && tid() != main_tid) {
            in_slow = 1;
            usleep((useconds_t)slow_ms * 1000);
            in_slow = 0;
        }
    }
    return (int)syscall(SYS_mkdirat, AT_FDCWD, path, mode); /* arm64 hosts have no SYS_mkdir */
}

static uint8_t frame[3000];
static void push(uint64_t ts) { gst_media_video_player_appsrc_push_buffer((void *)1, 0, frame, sizeof frame, (uint32_t)ts, (uint32_t)(ts >> 32)); }

/* the video state, key=<n>; -1 when absent */
static long long state(const char *key)
{
    char path[512], buf[8192], pat[64];
    snprintf(path, sizeof path, "%s/video", dir);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    snprintf(pat, sizeof pat, " %s=", key);
    const char *at = strstr(buf, pat);
    return at ? atoll(at + strlen(pat)) : -1;
}

/* the deinit's publication is the publisher's: wait (up to 3 s) until the file shows record sid ended */
static long long next_sid = 1; /* the record the next test makes (each test ends its records with a deinit) */
static void ended(long long sid)
{
    for (long long until = now_us() + 3000000; !(state("sid") == sid && state("ended") == 1) && now_us() < until;)
        usleep(2000);
}

static volatile int stop;
static void *arrivals(void *arg)
{
    (void)arg;
    arr_tid = tid();
    struct sched_param sp = {0};
    pthread_setschedparam(pthread_self(), SCHED_BATCH, &sp); /* as the car's real-time threads: not for the publisher */
    for (int i = 0; !stop && i < 1000; i++) {
        long long t0 = now_us();
        push((uint64_t)i * 33333);
        if (now_us() - t0 > arr_max) arr_max = now_us() - t0;
        usleep(5000);
    }
    arr_tid = 0;
    return 0;
}

/* a slow state directory holds up neither video thread (hy4 R1, Codex A03: the publication ran under the mutex both
 * hooks take, so a frame reaching the display waited for the whole file write; and on the arrival thread, so the
 * receiver's acknowledgement of that frame to the phone waited too): the arrival hook never writes the file */
static void probe_not_held(probe_cb shown)
{
    pthread_t t;
    slow_ms = 400;
    stop = 0;
    pthread_create(&t, 0, arrivals, 0);
    long long until = now_us() + 3000000;
    while (!in_slow && now_us() < until) usleep(500);
    int seen = in_slow;
    long long t0 = now_us();
    shown(0, 0, 0);
    long long waited = now_us() - t0;
    stop = 1;
    pthread_join(t, 0);
    slow_ms = 0;
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    ended(next_sid++);
    CHECK(seen, "no publication within 3 s of the first arrival");
    CHECK(waited < 200000, "the display probe waited %lld us for a slow publication (400 ms)", waited);
    CHECK(arr_io == 0 && arr_max < 200000, "the arrival hook made %u publications and took up to %lld us while a "
          "publication was stalled 400 ms", arr_io, arr_max);
    printf("ok while a publication is stalled 400 ms the display probe returns in %lld us and the arrival hook in at "
           "most %lld us; the arrival hook writes nothing\n", waited, arr_max);
}

/* the display probe never writes the file: the arrival side (and play, deinit) publish for it */
static void probe_no_io(probe_cb shown)
{
    long long sid = next_sid++;
    push(0); /* a new record */
    count_tid = tid();
    counted = 0;
    unsigned n = 0;
    for (long long until = now_us() + 1300000; now_us() < until; n++) { /* across a second boundary */
        shown(0, 0, 0);
        usleep(10000);
    }
    unsigned io = counted;
    count_tid = 0;
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    ended(sid);
    CHECK(io == 0, "the display probe started %u publications", io);
    CHECK(state("ended") == 1 && state("frames") == 1 && state("out") == n, "the deinit did not publish the display "
          "side's %u frames: ended=%lld frames=%lld out=%lld", n, state("ended"), state("frames"), state("out"));
    printf("ok the display probe makes no publication (%u frames over 1.3 s); the deinit publishes its counts\n", n);
}

/* the entries of list `key` and the fields of each: 1 when there are `n` entries of `fields` fields each */
static int shape(const char *text, const char *key, int n, int fields)
{
    char pat[32];
    snprintf(pat, sizeof pat, " %s=", key);
    const char *p = strstr(text, pat);
    if (!p) return 0;
    p += strlen(pat);
    int entries = 1, f = 1;
    for (; *p && *p != ' ' && *p != '\n'; p++) {
        if (*p == '/') f++;
        if (*p == ',') {
            if (f != fields) return 0;
            entries++, f = 1;
        }
    }
    return entries == n && f == fields;
}

/* ten long gaps make the longest line a session has. The timestamp argument of the push (the receiver's own dequeue
 * time, not the phone's: unused) is ignored: the extreme values given here appear nowhere; worst= has 9 fields per
 * gap and burst= 5 per minute. Built with the line's buffer as on the car (4096) the deinit writes all of it; built
 * with a smaller buffer (VIDMON_LINE, argv[2] "small") the line does not fit and NOTHING is written (no cut line, no
 * write past the buffer: AddressSanitizer) */
static void extreme(int small)
{
    char path[512], buf[8192];
    long long sid = next_sid++;
    push(0); /* a new record */
    for (int i = 1; i <= 11; i++) {
        usleep(130000); /* a gap over 100 ms: one of the ten longest */
        push(i % 2 ? 0x8000000000000000ull : 0);
    }
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    if (!small) ended(sid);
    else usleep(300000); /* nothing will be written: give the publisher time to try */
    snprintf(path, sizeof path, "%s/video", dir);
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    int whole = n && buf[n - 1] == '\n' && strstr(buf, " burst=") && !strchr(buf, '\n')[1];
    CHECK(whole, "the state is not one whole line (%zu bytes): %s", n, buf);
    if (small) {
        CHECK(!(state("sid") == sid && state("ended") == 1), "a line longer than the buffer was written (%zu bytes)", n);
        printf("ok a line longer than the buffer is not written: the previous whole line stays (%zu bytes)\n", n);
    } else {
        CHECK(state("sid") == sid && state("ended") == 1 && n < 4096 && !strstr(buf, "922337") &&
              shape(buf, "worst", 10, 9) && shape(buf, "burst", 2, 5) && shape(buf, "oworst", 1, 1),
              "the longest line was not written whole, or carries the push's timestamp (%zu bytes): %s", n, buf);
        printf("ok ten long gaps: the line is written whole (%zu of 4096 bytes), 9 fields per gap, 5 per burst, no "
               "timestamp of the push\n", n);
    }
}

/* hy4 F4: play and deinit (the stock threads of an app transition and of the session's end) never wait for a
 * publication: while the publisher's write is stalled 400 ms both return at once, and the session's end with its
 * last frames and its start reaches the file after the stall */
static void play_deinit_not_held(void)
{
    long long sid = next_sid++;
    slow_ms = 400;
    unsigned n = 0;
    for (long long until = now_us() + 3000000; !in_slow && now_us() < until; n++) { /* the next second's first frame */
        push(0);
        usleep(10000);
    }
    int seen = in_slow;
    push(0), n++; /* the session's last frame, right before its end */
    long long t0 = now_us();
    gst_media_video_player_play((void *)1, 0, 0, 0);
    long long t1 = now_us();
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    long long t2 = now_us();
    slow_ms = 0;
    ended(sid);
    CHECK(seen, "no publication within 3 s");
    CHECK(t1 - t0 < 50000 && t2 - t1 < 50000, "while a publication was stalled 400 ms the play took %lld us and the "
          "deinit %lld us", t1 - t0, t2 - t1);
    CHECK(state("sid") == sid && state("ended") == 1 && state("frames") == n && state("starts") == 1,
          "the session's end did not reach the file after the stall: sid=%lld (want %lld) ended=%lld frames=%lld "
          "(want %u) starts=%lld", state("sid"), sid, state("ended"), state("frames"), n, state("starts"));
    printf("ok while a publication is stalled 400 ms the play returns in %lld us and the deinit in %lld us; the "
           "ended record (%u frames, 1 start) reaches the file after the stall\n", t1 - t0, t2 - t1, n);
}

/* Codex A1: a play the stock refuses is no start; the display probe count is the session's (a sink made for an
 * earlier session does not count for the next one) */
static void play_and_probe(probe_cb shown)
{
    (void)shown;
    long long sid = next_sid++;
    push(0); /* a new record (the sink of main's factory call belongs to the earlier sessions) */
    vstandin_play_ret(1);
    gst_media_video_player_play((void *)1, 0, 0, 0);
    vstandin_play_ret(0);
    gst_media_video_player_play((void *)1, 0, 0, 0);
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    ended(sid);
    CHECK(state("starts") == 1 && state("probe") == 0, "a refused play counted, or an earlier session's sink: "
          "starts=%lld probe=%lld", state("starts"), state("probe"));
    gst_element_factory_make("mfw_v4lsink", "sink"); /* the next session's pipeline */
    push(0);
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    ended(next_sid++);
    CHECK(state("probe") == 1, "the session's own sink: probe=%lld", state("probe"));
    printf("ok a refused play is no start; the probe count is the session's own sink's\n");
}

/* the decoder's display drop (README "Decoder display drop"): the factory "vpudec" gets framedrop=FALSE, set once on
 * that element, and no other element is touched; a decoder whose class has no such property is left alone; the
 * session's record names the outcome (vdrop=off, miss; "-" when the session made no decoder) */
static const char *line(void);
static void decoder_drop(void)
{
    long long sid = next_sid++;
    unsigned before = vstandin_sets();
    gst_element_factory_make("appsrc", "src"), gst_element_factory_make("queue", "q");
    gst_element_factory_make("capsfilter", "caps");
    unsigned others = vstandin_sets() - before;
    struct { void *cls; int framedrop; } *dec = gst_element_factory_make("vpudec", "dec");
    push(0);
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    ended(sid);
    CHECK(others == 0 && vstandin_sets() - before == 1 && vstandin_set_on() == (void *)dec && dec->framedrop == 0,
          "framedrop not set FALSE on vpudec only: %u sets on other elements, %u in all, framedrop=%d", others,
          vstandin_sets() - before, dec->framedrop);
    CHECK(strstr(line(), " vdrop=off "), "the session's record does not say vdrop=off: %s", line());
    sid = next_sid++;
    vstandin_drop_prop(0);
    before = vstandin_sets();
    dec = gst_element_factory_make("vpudec", "dec");
    push(0);
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    ended(sid);
    vstandin_drop_prop(1);
    CHECK(vstandin_sets() == before && dec->framedrop == 1, "a decoder without the property was touched: %u sets",
          vstandin_sets() - before);
    CHECK(strstr(line(), " vdrop=miss "), "the session's record does not say vdrop=miss: %s", line());
    sid = next_sid++;
    push(0);
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    ended(sid);
    CHECK(strstr(line(), " vdrop=- "), "a session without a decoder of its own: %s", line());
    printf("ok framedrop=FALSE on vpudec only (vdrop=off); a decoder without the property untouched (vdrop=miss); a "
           "session without a decoder says vdrop=-\n");
}

/* the frames of the publisher's stack stay in its pages (detect_stack_use_after_return would move them to the heap) */
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_stack_use_after_return=0"; }
/* the deepest the publisher's stack has been: a new thread's stack is zero pages, so the lowest nonzero byte marks
 * it (read without AddressSanitizer's checks: the publisher's live frame has its redzones) */
__attribute__((no_sanitize_address)) static size_t stack_high_water(void)
{
    const volatile char *p = pub_lo;
    size_t i = 0;
    while (i < pub_size && !p[i]) i++;
    return pub_size - i;
}
/* the deepest publication is the line of ten gaps (extreme); the thread has 64 KiB (vidmon.c start_publisher) */
static void stack_margin(void)
{
    CHECK(pub_policy == SCHED_OTHER, "the publisher runs with policy %d, the creating thread's (SCHED_BATCH %d), not "
          "SCHED_OTHER", pub_policy, SCHED_BATCH);
    /* what vidmon.c asks for: 64 KiB, or the host's minimum where that is larger (arm64: 128 KiB) */
    size_t want = 65536 > PTHREAD_STACK_MIN ? 65536 : (size_t)PTHREAD_STACK_MIN;
    CHECK(pub_lo && pub_size == want, "the publisher's stack: %p, %zu bytes (asked %zu)", (void *)pub_lo, pub_size, want);
    size_t hw = stack_high_water();
    CHECK(hw <= 16384, "the publisher used %zu of its %zu stack bytes (more than 16 KiB)", hw, pub_size);
    printf("ok the publisher runs SCHED_OTHER although made by a SCHED_BATCH thread; it used at most %zu of its %zu "
           "stack bytes (AddressSanitizer build)\n", hw, pub_size);
}

/* a process that exited during a write leaves video.tmp behind: the next process's first publication replaces it */
static void leftover_tmp(void)
{
    char path[512];
    snprintf(path, sizeof path, "%s/video.tmp", dir);
    CHECK(access(path, F_OK) && state("sid") >= 1, "video.tmp stays, or no publication over it: sid=%lld",
          state("sid"));
    printf("ok a video.tmp left behind (5000 bytes) does not stop the first publication\n");
}
static void leave_tmp(void)
{
    char path[512], junk[5000];
    snprintf(path, sizeof path, "%s/video.tmp", dir);
    memset(junk, 'x', sizeof junk);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        if (write(fd, junk, sizeof junk) != (ssize_t)sizeof junk) printf("FAIL write video.tmp\n"), fails++;
        close(fd);
    }
}

/* aap_service calls system(): its child holds a copy of every lock as the fork found it. Forked while the publisher
 * is inside a stalled write (holding p_mx), a child whose hooks ran before its exec does not wait: no hook takes p_mx
 * (only a try-lock without the thread), and v_mx and q_mx are held only for a copy or a flag */
static void forked_child(void)
{
    long long sid = next_sid++;
    slow_ms = 400;
    for (long long until = now_us() + 3000000; !in_slow && now_us() < until;) {
        push(0);
        usleep(10000);
    }
    int seen = in_slow, st = -1;
    long long t0 = now_us();
    pid_t c = fork();
    if (!c) {
        alarm(2);
        push(0);
        gst_media_video_player_play((void *)1, 0, 0, 0);
        gst_media_video_player_deinit((void *)1, 0, 0, 0);
        _exit(0);
    }
    if (c > 0) waitpid(c, &st, 0);
    long long took = now_us() - t0;
    slow_ms = 0;
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    ended(sid);
    CHECK(seen && c > 0, "no stalled publication to fork in, or no fork");
    CHECK(WIFEXITED(st) && !WEXITSTATUS(st) && took < 1000000, "the child's hooks waited: status %#x after %lld us",
          st, took);
    printf("ok a child forked during a stalled write runs push, play and deinit at once (%lld us)\n", took);
}

/* the state file's text ("" when absent) */
static const char *line(void)
{
    static char buf[8192];
    char path[512];
    snprintf(path, sizeof path, "%s/video", dir);
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    return buf;
}

/* Codex V1: a play on a fresh record and no frame: published complete (gate.py checks every key the daemon reads in
 * the "line" outputs), and its deinit keeps starts=1 and ends it */
static void play_only(void)
{
    long long sid = next_sid++;
    gst_media_video_player_play((void *)1, 0, 0, 0);
    for (long long until = now_us() + 3000000; state("sid") != sid && now_us() < until;) usleep(2000);
    printf("line play-only: %s", line());
    CHECK(state("sid") == sid && state("ended") == 0 && state("starts") == 1 && state("frames") == 0 &&
          strstr(line(), " pub=thread "), "the play-only record: %s", line());
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    ended(sid);
    printf("line play-only ended: %s", line());
    CHECK(state("sid") == sid && state("ended") == 1 && state("starts") == 1 && state("frames") == 0,
          "the play-only record's end: %s", line());
    printf("ok a play without a frame is published whole (starts=1 frames=0), its deinit ends it with starts=1\n");
}

/* a stock thread (aap_service cancels its threads with deferred cancellation: Fable F5) that publishes a play
 * without the publisher thread and is cancelled inside the stalled write */
static volatile int go;
static void *cancelled_play(void *arg)
{
    (void)arg;
    while (!go) usleep(1000);
    gst_media_video_player_play((void *)1, 0, 0, 0);
    for (;;) usleep(1000);
    return 0;
}
/* the publisher thread could not be made (RLIMIT_NPROC 0: every thread creation fails): the frames publish nothing
 * (Codex P1: no formatting or file write on the frame path), the play and the deinit publish the session's edges
 * themselves (a try-lock) and are in the file when they return, with pub=edges; a thread cancelled while it
 * publishes leaves no lock behind and its publication whole */
static int no_thread(void)
{
    struct rlimit r = {0, 0};
    pthread_t t, x;
    pthread_create(&t, 0, cancelled_play, 0);
    if (setrlimit(RLIMIT_NPROC, &r) || !pthread_create(&x, 0, arrivals, 0)) {
        printf("FAIL a thread can still be made\nVIDEO FAIL\n");
        return 1;
    }
    slow_ms = 400;
    go = 1;
    for (long long until = now_us() + 3000000; !in_slow && now_us() < until;) usleep(1000);
    pthread_cancel(t);
    pthread_join(t, 0);
    slow_ms = 0;
    long long c_starts = state("starts"), c_frames = state("frames");
    count_tid = tid();
    for (long long until = now_us() + 1300000; now_us() < until;) push(0), usleep(50000); /* across a second */
    unsigned io = counted;
    count_tid = 0;
    gst_media_video_player_play((void *)1, 0, 0, 0);
    long long starts = state("starts"), frames = state("frames");
    push(0);
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
    long long all = state("frames");
    if (!(c_starts == 1 && c_frames == 0 && io == 0 && starts == 2 && frames >= 20 && state("sid") == 1 &&
          state("ended") == 1 && all == frames + 1 && strstr(line(), " pub=edges "))) {
        printf("FAIL no_thread: cancelled play starts=%lld frames=%lld; %u publications from frames; play starts=%lld "
               "frames=%lld; deinit: %s\nVIDEO FAIL\n", c_starts, c_frames, io, starts, frames, line());
        return 1;
    }
    printf("ok without the publisher thread frames publish nothing, the play and the deinit publish themselves "
           "(pub=edges), also after a thread was cancelled inside a publication\nVIDEO PASS\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    dir = argv[1];
    setvbuf(stdout, NULL, _IOLBF, 0);
    main_tid = tid();
    if (argc > 2 && !strcmp(argv[2], "nothread")) return no_thread();
    memcpy(frame, "\0\0\0\1\x41", 5);
    gst_element_factory_make("mfw_v4lsink", "sink");
    probe_cb shown = (probe_cb)vstandin_probe();
    if (!shown) { printf("FAIL no display probe registered\nVIDEO FAIL\n"); return 1; }
    leave_tmp();
    probe_not_held(shown);
    leftover_tmp();
    probe_no_io(shown);
    play_deinit_not_held();
    forked_child();
    play_and_probe(shown);
    decoder_drop();
    play_only();
    extreme(argc > 2 && !strcmp(argv[2], "small"));
    stack_margin();
    printf(fails ? "VIDEO FAIL\n" : "VIDEO PASS\n");
    return fails != 0;
}
