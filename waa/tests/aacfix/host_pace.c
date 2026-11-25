/* Test only (host, gate case AP): alsa_pace.c paces each handle at the rate it is set up with. A handle address
 * that is reused with another rate (a player closed and a new one opened at the same address, adv17b codex P2)
 * must be paced at the NEW rate. Built twice: with -DBACKEND as the libasound stand-in (a handle is its rate),
 * and as the driver, which runs with alsa_pace.so preloaded. Then a pause of the writer (the whole qemu process
 * stopped for 150 ms, as the cushion cases met): by default the device catches up (the late write returns at once),
 * with WAA_PAUSE_MS=25 its clock stops for the pause instead (the late write takes its own 100 ms) and the pause is
 * reported. Prints "PACE PASS". */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#ifdef BACKEND
unsigned long snd_pcm_hw_params_sizeof(void) { return sizeof(unsigned); }
int snd_pcm_hw_params_current(void *h, void *p) { *(unsigned *)p = *(unsigned *)h; return 0; }
int snd_pcm_hw_params_get_rate(const void *p, unsigned *r, int *d) { *r = *(const unsigned *)p; *d = 0; return 0; }
long snd_pcm_writei(void *h, const void *b, unsigned long n) { (void)h; (void)b; return (long)n; }
#else
extern long snd_pcm_writei(void *, const void *, unsigned long);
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
    printf("a write 150 ms late: %.0f ms by default (want 0: caught up), %.0f ms with WAA_PAUSE_MS=25 (want 100: the "
           "clock stopped)\n", late[0], late[1]);
    ok = ok && late[0] < 20 && late[1] > 85 && late[1] < 130;
    printf(ok ? "PACE PASS\n" : "PACE FAIL\n");
    return !ok;
}
#endif
