/* Test only (host, gate case AP): alsa_pace.c paces each handle at the rate it is set up with. A handle address
 * that is reused with another rate (a player closed and a new one opened at the same address, adv17b codex P2)
 * must be paced at the NEW rate. Built twice: with -DBACKEND as the libasound stand-in (a handle is its rate),
 * and as the driver, which runs with alsa_pace.so preloaded. Then a pause of the writer (the whole qemu process
 * stopped for 150 ms, as the cushion cases met): by default the device catches up (the late write returns at once),
 * with WAA_PAUSE_MS=25 its clock stops for the pause instead (the late write takes its own 100 ms) and the pause is
 * reported, and waa_pace_paused_ns() (what player.c follows) has grown by that pause, the media device's only.
 * Prints "PACE PASS". */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#ifdef BACKEND
const char *snd_pcm_name(void *h) { (void)h; return "androidautoMainAudio"; } /* the media device */
long snd_pcm_frames_to_bytes(void *h, long n) { (void)h; return n * 4; }
unsigned long snd_pcm_hw_params_sizeof(void) { return sizeof(unsigned); }
int snd_pcm_hw_params_current(void *h, void *p) { *(unsigned *)p = *(unsigned *)h; return 0; }
int snd_pcm_hw_params_get_rate(const void *p, unsigned *r, int *d) { *r = *(const unsigned *)p; *d = 0; return 0; }
long snd_pcm_writei(void *h, const void *b, unsigned long n) { (void)h; (void)b; return (long)n; }
int snd_pcm_drop(void *h) { (void)h; return 0; }
int snd_pcm_close(void *h) { (void)h; return 0; }
#else
#include <dlfcn.h>
extern long snd_pcm_writei(void *, const void *, unsigned long);
extern int snd_pcm_drop(void *);
extern int snd_pcm_close(void *);
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000. + t.tv_nsec / 1e6;
}
int main(void)
{
    static unsigned handle; /* one address, two rates */
    handle = 44100;
    double t = now();
    snd_pcm_writei(&handle, 0, 4410);
    snd_pcm_writei(&handle, 0, 44100); /* 1.1 s at 44.1 kHz */
    double a = now() - t;
    usleep(300000);
    handle = 48000;
    t = now();
    snd_pcm_writei(&handle, 0, 4800);
    snd_pcm_writei(&handle, 0, 48000); /* 1.1 s at 48 kHz; 1.197 s if paced at the old 44.1 kHz */
    double b = now() - t;
    printf("44100 Hz: %.0f ms, the same address at 48000 Hz: %.0f ms (want 1100)\n", a, b);
    int ok = a > 1080 && b > 1080 && b < 1150;
    double late[2];
    long long (*paused)(void) = (long long (*)(void))dlsym(RTLD_DEFAULT, "waa_pace_paused_ns");
    long long p0 = paused ? paused() : -1;
    for (int k = 0; k < 2; k++) { /* a 150 ms pause between two 100 ms writes: caught up, then (WAA_PAUSE_MS) not */
        if (k) setenv("WAA_PAUSE_MS", "25", 1);
        handle = 44100 + k; /* a new rate: a fresh clock */
        snd_pcm_writei(&handle, 0, 4410);
        usleep(150000);
        t = now();
        fflush(stdout);
        snd_pcm_writei(&handle, 0, 4410);
        late[k] = now() - t;
    }
    long long p1 = paused ? paused() : -1;
    printf("a write 150 ms late: %.0f ms by default (want 0: caught up), %.0f ms with WAA_PAUSE_MS=25 (want 100: the "
           "clock stopped); the media device's stopped time %lld ms before, %lld ms after (want 0, about 150)\n",
           late[0], late[1], p0 / 1000000, p1 / 1000000);
    ok = ok && late[0] < 20 && late[1] > 85 && late[1] < 130 && p0 == 0 && p1 > 140000000 && p1 < 200000000;
    usleep(250000);
    snd_pcm_writei(&handle, 0, 4410);
    long long p2 = paused ? paused() - p1 : -1;
    printf("same media handle 250 ms late: credited %lld ms (want about 250)\n", p2 / 1000000);
    ok = ok && p2 >= 240000000 && p2 < 330000000;
    long long paused_before = paused ? paused() : -1;
    snd_pcm_drop(&handle);
    usleep(250000);
    snd_pcm_writei(&handle, 0, 4410);
    snd_pcm_close(&handle);
    usleep(250000);
    snd_pcm_writei(&handle, 0, 4410);
    long long idle = paused ? paused() - paused_before : -1;
    printf("dropped and reopened media handle: credited %lld ms (want 0)\n", idle / 1000000);
    ok = ok && idle == 0;
    printf(ok ? "PACE PASS\n" : "PACE FAIL\n");
    return !ok;
}
#endif
