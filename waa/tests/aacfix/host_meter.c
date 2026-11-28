/* Retained stock push, successful ALSA writes and Stop crossing a returned write. */
#define syscall review_syscall
#define pthread_mutex_lock review_mutex_lock
#include "../../aacfix/aacfix.c"
#undef syscall
#undef pthread_mutex_lock
#include <stdarg.h>

extern int pthread_mutex_lock(pthread_mutex_t *);
static long long clock_ms = 1000;
static int interleave;

long review_syscall(long no, ...)
{
    if (no != SYS_clock_gettime) abort();
    va_list va;
    va_start(va, no);
    (void)va_arg(va, int);
    struct timespec *out = va_arg(va, struct timespec *);
    va_end(va);
    *out = (struct timespec){.tv_sec = clock_ms / 1000, .tv_nsec = (clock_ms % 1000) * 1000000};
    return 0;
}

int review_mutex_lock(pthread_mutex_t *mx)
{
    if (interleave && mx == &meter_mx) {
        interleave = 0;
        clock_ms++;
        meter_stop(clock_ms); /* other core enters Stop before the writer gets the mutex */
    }
    return pthread_mutex_lock(mx);
}
static long put(void *pcm, const void *data, unsigned long frames)
{
    (void)pcm; (void)data; return (long)frames;
}
static const char *dev(void *pcm) { (void)pcm; return "androidautoMainAudio"; }
static long size(void *pcm, long frames) { (void)pcm; return frames * 4; }
static int delay_queries;
static int delay(void *pcm, long *frames) { (void)pcm; delay_queries++; *frames = 4800; return 0; }

static int calls;
static int accept_pcm(void *player, int handle, const uint8_t *data, size_t n, uint32_t a, uint32_t b)
{
    (void)player; (void)handle; (void)data; (void)n; (void)a; (void)b;
    return ++calls == 1 ? -2 : 0;
}

int main(void)
{
    uint32_t frames[480];
    memset(frames, 1, sizeof frames);
    M.pcm[0] = (void *)1;
    n_push = accept_pcm;
    n_writei = put;
    n_pcm_name = dev;
    n_f2b = size;
    n_delay = delay;
    S.open = 1;
    S.push_ms = clock_ms - 1;
    S.first_write_ms = 1;
    g_published = 1LL << 60;
    C.rescued = 1;

    handoff_pcm((const uint8_t *)frames, sizeof frames, clock_ms);
    unsigned pending = playback_lead(clock_ms);
    for (int i = 0; i < 200; i++) {
        clock_ms += 10;
        snd_pcm_writei((void *)1, frames, 480);
        if (i != 199) handoff_pcm((const uint8_t *)frames, sizeof frames, clock_ms);
    }
    unsigned drained = playback_lead(clock_ms);
    handoff_pcm((const uint8_t *)frames, sizeof frames, clock_ms);
    interleave = 1;
    snd_pcm_writei((void *)1, frames, 480);
    unsigned tail = audio_minute(clock_ms)->tail;
    printf("retry pending=%u drained=%u delay queries=%d in 2s tail=%u\n",
           pending, drained, delay_queries, tail);
    return pending != 0 || drained != 6 || delay_queries > 20 || tail != 0;
}
