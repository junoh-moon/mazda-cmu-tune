/* Retained stock push, successful ALSA writes and Stop crossing a returned write. */
#define dlsym review_dlsym
#define syscall review_syscall
#define pthread_mutex_lock review_mutex_lock
#include "../../aacfix/aacfix.c"
#undef dlsym
#undef syscall
#undef pthread_mutex_lock
#include <stdarg.h>

extern int pthread_mutex_lock(pthread_mutex_t *);
static long long clock_ms = 1000;
enum { CONTROL, HANDOFF, WRITE };
static int interleave, phase, locks[3], device_calls;
static const void *input;
static int bad_call;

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

/* Count only locks acquired on the two measured paths. */
int review_mutex_lock(pthread_mutex_t *mx)
{
    locks[phase]++;
    return pthread_mutex_lock(mx);
}
/* Both direct calls receive the original buffer with the adapter lock free. */
static void check_call(const void *data)
{
    if (data != input) bad_call++;
    if (pthread_mutex_trylock(&g_mx)) bad_call++;
    else pthread_mutex_unlock(&g_mx);
}
static long put(void *pcm, const void *data, unsigned long frames)
{
    (void)pcm;
    check_call(data);
    device_calls++;
    return (long)frames;
}
static const char *dev(void *pcm) { (void)pcm; return "androidautoMainAudio"; }
static long size(void *pcm, long frames)
{
    (void)pcm;
    if (interleave) {
        interleave = 0;
        phase = CONTROL;
        meter_stop(++clock_ms); /* Stop after acceptance, before the observation is recorded */
        phase = WRITE;
    }
    return frames * 4;
}
static int delay_queries;
static long delay_value = 4800;
static int delay_rc;
static int delay(void *pcm, long *frames)
{
    (void)pcm;
    if (++delay_queries == 1 && phase == WRITE) usleep(300000);
    if (!delay_rc) *frames = delay_value;
    errno = EAGAIN;
    return delay_rc;
}

extern void *dlsym(void *, const char *);
void *review_dlsym(void *scope, const char *name)
{
    if (!strcmp(name, "snd_pcm_writei")) return put;
    if (!strcmp(name, "snd_pcm_name")) return dev;
    if (!strcmp(name, "snd_pcm_frames_to_bytes")) return size;
    if (!strcmp(name, "snd_pcm_delay")) return delay;
    return dlsym(scope, name);
}

static int calls;
static int accept_pcm(void *player, int handle, const uint8_t *data, size_t n, uint32_t a, uint32_t b)
{
    (void)player; (void)handle; (void)a; (void)b;
    check_call(data);
    if (n != 480 * 4) bad_call++;
    return ++calls == 1 ? -2 : 0;
}

static void send_frames(const uint32_t *frames)
{
    phase = HANDOFF;
    input = frames;
    handoff_pcm((const uint8_t *)frames, 480 * 4, clock_ms);
    phase = CONTROL;
}
static void write_frames(const uint32_t *frames)
{
    input = frames;
    phase = WRITE;
    snd_pcm_writei((void *)1, frames, 480);
    phase = CONTROL;
}

static int stock_sample(void)
{
    long frames = 0;
    int before = delay_queries;
    int rc = snd_pcm_delay((void *)1, &frames);
    int failed = rc || frames != 4800 || errno != EAGAIN;
    delay_value = 9600;
    failed |= snd_pcm_delay((void *)2, &frames) != 0 || frames != 9600; /* another sink */
    pthread_mutex_lock(&g_mx);
    failed |= snd_pcm_delay((void *)1, &frames) != 0 || frames != 9600; /* busy observer */
    pthread_mutex_unlock(&g_mx);
    delay_rc = -EPIPE;
    failed |= snd_pcm_delay((void *)1, &frames) != -EPIPE || errno != EAGAIN;
    /* A failed query or another handle must not replace the last good sample. */
    struct gap_play play = {.cur_b=clock_ms / 60000, .cur_ms=10};
    memcpy(play.audio, meter.minute, sizeof play.audio);
    struct gap_pub pub = {0};
    gap_fold(&pub, NULL, 0, 0, &play, clock_ms, clock_ms);
    char want[64];
    snprintf(want, sizeof want, " ad=%lld/4800", clock_ms % 60000);
    int found = pub.keep_n && strstr(pub.keep[0], want);
    printf("stock delay: calls=%d, last media sample %s (expected%s)\n",
           delay_queries - before, found ? "present" : "absent", want);
    return failed || delay_queries - before != 4 || !found;
}

int main(void)
{
    uint32_t frames[480];
    memset(frames, 1, sizeof frames);
    M.pcm[0] = (void *)1;
    n_push = accept_pcm;
    S.open = 1;
    S.push_ms = clock_ms - 1;
    S.first_write_ms = 1;
    g_published = 1LL << 60;
    C.rescued = 1;

    send_frames(frames);
    unsigned pending = playback_lead(clock_ms);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 200; i++) {
        clock_ms += 10;
        write_frames(frames);
        if (i == 0) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
            if (device_calls != 1) bad_call++;
            printf("300 ms delay fault: write returned in %ld ms, device writes=%d, delay calls=%d (expected 0)\n",
                   ms, device_calls, delay_queries);
        }
        if (i != 199) send_frames(frames);
    }
    unsigned drained = playback_lead(clock_ms);
    send_frames(frames);
    interleave = 1;
    write_frames(frames);
    playback_lead(clock_ms);
    unsigned tail = audio_minute(clock_ms)->tail;
    printf("retry pending=%u drained=%u delay queries=%d in 2s tail=%u\n",
           pending, drained, delay_queries, tail);
    printf("direct hand-offs=%d locks=%d (master %d), sink locks=%d, changed calls=%d\n",
           calls, locks[HANDOFF], 2 * calls, locks[WRITE], bad_call);
    int failed = locks[WRITE] || locks[HANDOFF] != 2 * calls || bad_call ||
                 pending != 0 || drained != 1 || delay_queries != 0 || tail != 0;

    meter_reset();
    send_frames(frames);
    long long stop_entry = clock_ms;
    clock_ms += 7;
    write_frames(frames); /* Stop entered earlier, then took the stock teardown lock */
    meter_stop(stop_entry);
    unsigned crossed = audio_minute(stop_entry)->tail;
    printf("write after Stop entry: tail=%u (expected 7)\n", crossed);

    meter_reset();
    clock_ms += 60000; /* a fresh minute cannot inherit the preceding Stop's tail */
    send_frames(frames);
    meter_stop(clock_ms);
    clock_ms += 7;
    write_frames(frames);
    playback_lead(clock_ms);
    unsigned late = audio_minute(clock_ms)->tail;
    printf("write accepted after Stop took lock: tail=%u (expected 7)\n", late);

    meter_reset();
    send_frames(frames);
    int before = device_calls;
    /* The normal 1 Hz publisher drains about 100 writes. Stall the observer
     * for 3 s. The sink must still submit all 300 periods without a lock. */
    for (int i = 0; i < 300; i++) {
        clock_ms += 10;
        write_frames(frames);
    }
    playback_lead(clock_ms);
    int missing = audio_minute(clock_ms)->incomplete;
    meter_reset();
    clock_ms += 60000;
    send_frames(frames);
    write_frames(frames);
    unsigned fresh = playback_lead(clock_ms);
    printf("stalled observer: writes=%d incomplete=%d next Start lead=%u\n",
           device_calls - before - 1, missing, fresh);
    failed |= stock_sample();
    return failed || crossed != 7 || late != 7 || device_calls - before != 301 || !missing ||
           audio_minute(clock_ms)->incomplete || fresh != 1 || locks[WRITE] || bad_call;
}
