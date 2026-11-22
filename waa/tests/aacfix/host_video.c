/* Test only (host): the video measurement (waa/aacfix/vidmon.c, compiled into this program with its state directory
 * moved into a temporary one) in front of vstandin.c. Run by gate.py:
 *   host_video <state dir> [small]   (small: built with -DVIDMON_LINE=1024)
 * The car's two video threads are two threads here: the arrival hook (aap_service's video worker, the stock push)
 * and the display probe (the sink's streaming thread). The state directory can be made slow: mkdir, the first call
 * of every publication, is this program's own (the preload's call lands here) and sleeps when asked, as a stalled
 * write would.
 * Prints "ok ..." per check and "VIDEO PASS". */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

extern int gst_media_video_player_appsrc_push_buffer(void *p, int hi, const uint8_t *d, size_t n, uint32_t lo,
                                                     uint32_t th);
extern int gst_media_video_player_deinit(void *p, int hi, int a, int b);
extern void *gst_element_factory_make(const char *factory, const char *name);
extern void *vstandin_probe(void);
typedef int (*probe_cb)(void *pad, void *buf, void *user);

static const char *dir;
static volatile int slow_ms, in_slow;
static volatile pid_t slow_tid, count_tid;
static volatile unsigned counted; /* mkdir calls of the state directory from count_tid */
static int fails;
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
        if (slow_ms && tid() == slow_tid) {
            in_slow = 1;
            usleep((useconds_t)slow_ms * 1000);
            in_slow = 0;
        }
    }
    return (int)syscall(SYS_mkdir, path, mode);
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

static volatile int stop;
static void *arrivals(void *arg)
{
    (void)arg;
    slow_tid = tid();
    for (int i = 0; !stop && i < 1000; i++) {
        push((uint64_t)i * 33333);
        usleep(5000);
    }
    return 0;
}

/* a slow state directory on the arrival side does not hold up the display probe (hy4 R1: the publication ran under
 * the mutex both hooks take, so a frame reaching the display waited for the whole file write) */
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
    CHECK(seen, "the arrival side never published within 3 s");
    CHECK(waited < 200000, "the display probe waited %lld us for the arrival side's slow publication (400 ms)", waited);
    printf("ok the display probe returns in %lld us while the arrival side's publication is stalled 400 ms\n", waited);
}

/* the display probe never writes the file: the arrival side (and play, deinit) publish for it */
static void probe_no_io(probe_cb shown)
{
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
    CHECK(io == 0, "the display probe started %u publications", io);
    CHECK(state("ended") == 1 && state("frames") == 1 && state("out") == n, "the deinit did not publish the display "
          "side's %u frames: ended=%lld frames=%lld out=%lld", n, state("ended"), state("frames"), state("out"));
    printf("ok the display probe makes no publication (%u frames over 1.3 s); the deinit publishes its counts\n", n);
}

/* the phone's timestamps are untrusted: ten long gaps whose phone steps are 17-digit numbers make the longest line
 * the record can have. Built with the line's buffer as on the car (4096) the deinit writes all of it; built with a
 * smaller buffer (VIDMON_LINE, argv[2] "small") the line does not fit and NOTHING is written (no cut line, no write
 * past the buffer: AddressSanitizer) */
static void extreme(int small)
{
    char path[512], buf[8192];
    push(0); /* a new record */
    long long sid = state("sid");
    for (int i = 1; i <= 11; i++) {
        usleep(130000); /* a gap over 100 ms: one of the ten longest */
        push(i % 2 ? 0x8000000000000000ull : 0);
    }
    gst_media_video_player_deinit((void *)1, 0, 0, 0);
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
        CHECK(state("sid") == sid && state("ended") == 1 && n < 4096 && strstr(buf, "/-9223372036854775"),
              "the longest line was not written whole (%zu bytes): %s", n, buf);
        printf("ok ten gaps with extreme phone steps: the line is written whole (%zu of 4096 bytes)\n", n);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    dir = argv[1];
    setvbuf(stdout, NULL, _IOLBF, 0);
    memcpy(frame, "\0\0\0\1\x41", 5);
    gst_element_factory_make("mfw_v4lsink", "sink");
    probe_cb shown = (probe_cb)vstandin_probe();
    if (!shown) { printf("FAIL no display probe registered\nVIDEO FAIL\n"); return 1; }
    probe_not_held(shown);
    probe_no_io(shown);
    extreme(argc > 2 && !strcmp(argv[2], "small"));
    printf(fails ? "VIDEO FAIL\n" : "VIDEO PASS\n");
    return fails != 0;
}
