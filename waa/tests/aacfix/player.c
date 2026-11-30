/* Test only (ARM, under qemu-user on the stock rootfs). Drives the STOCK libaap_adplayer.so media
 * player the way aap_service does (aap_plat_aplayer_process_data -> the library's own PLT call of
 * gst_media_audio_player_push_buffer), with what an Android Auto media stream delivers per message.
 * Only the D-Bus part of aap_plat_aplayer_init is skipped: the library's own
 * gst_media_audio_player_init gets the arguments aap_plat_aplayer_init passes; AudioActive (the
 * audio manager's D-Bus call once its path is open) follows the play request.
 *
 *   player <frames> <device> <codec> [<stream> [shared|shared-before|alone] [late] [offer] [noactive]]
 *     frames: repeated [u32le size][bytes] records, pushed in order, one every 21.333 ms of wall time (1024 samples
 *     at 48 kHz; paced by the clock: a sleep of 21.333 ms after each push fed 22.3 ms per unit under qemu, 4 % slower
 *     than the device consumed, and the rescue player's sink underran every 0.3 s); a record of size 0xffffffff (no bytes) is a media Stop followed by a Start, as a
 *     pause and resume on the phone gives; 0xfffffffe is the same without the audio manager's
 *     AudioActive, which then comes with a 0xfffffffd record (data can arrive before it); 0xfffffffc
 *     followed by a u32le n: the pause after the next push is n ms instead of the usual one (a known
 *     arrival gap); 0xfffffffb followed by a u32le n: the next n pushes follow each other without a pause (a
 *     burst); 0xfffffffa: a media Stop with no Start after it (the receiver's queue may still deliver data behind
 *     it); 0xfffffff9: two Stops at once (the session thread's and the media work thread's, as at a session end
 *     inside the phone's Stop), then a Start with AudioActive; 0xfffffff7: the two Stops at once, the deinit, a NEW
 *     session's player (init, play, AudioActive) that the following data goes to (Fable N1, s5/s6);
 *     codec: the player config's codec word (1 AAC, 3 PCM); stream default 0xa03.
 *     shared: as aap_service's cc_audiosink_init (0x45b14) in an aac-mode start, a second media player of the
 *     other codec (AAC for codec 3, PCM for codec 1) is built from the SAME configuration block after the
 *     player the data goes to (the sink the phone opened); the player started last holds the stock library's
 *     one activation slot per stream type (gst_media_audio_player_start), which AudioActive activates.
 *     shared-before: the other player is built first, from the same block (the data player started last).
 *     noactive: no AudioActive after the first play (the audio manager withholds the stream until a 0xfffffffd or
 *     0xffffffff record): every push of the stream's players is refused by the stock push (-2, kept for later).
 *     alone: the data player only (as without the word). late: the audio manager's AudioActive comes before the
 *     play request. offer: first opens the installer's derived attribute file at its car path, as aap_service does
 *     at create session (the adapter's offer guard: an AAC offer when the self-test marker says pass), and at the end
 *     deinits the data player as the stock receiver does at a session's end. deinitrace: the last unit keeps being
 *     pushed from another thread every 2 ms through the final Stop and the deinit.
 * Prints "TEST ..." lines; the decoded audio goes to the ALSA stand-in (asound.conf). Writes
 * pushes.txt in the working directory: "p <before> <after> <size>" per push (CLOCK_MONOTONIC us just
 * before and after the call, the clock the adapter reads inside it) and "r" at each Stop/Start. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct player_config { /* the layout the stock library reads (codec word 3, stream word 4, device) */
    uint32_t channels, rate, bits, codec, stream;
    char device[64];
};
extern int gst_media_audio_player_init(void **out, void *cb, struct player_config *cfg, void *user);
extern int gst_media_audio_player_play(void *p, int hi);
extern int gst_media_audio_player_stop(void *p, int hi);
extern int gst_media_audio_player_deinit(void *p, int hi);
extern int aap_plat_aplayer_process_data(void *h, const uint8_t *d, size_t n, uint32_t x, uint32_t ts_lo,
                                         uint32_t ts_hi);
extern void AudioActive(uint32_t stream, int active);

static int callback(void *a, void *b, void *c) { (void)a; (void)b; (void)c; return 0; }
#include "../physical_clock.h"

static long long mono_us(void);

/* Wait for accepted writes before Stop flushes the pipeline. The gate scores
 * the closed ALSA file and checks the frequency independently. */
static void wait_content(unsigned goal)
{
    FILE *capture = NULL;
    unsigned heard = 0;
    long long until = mono_us() + 35000000;
    while (heard < goal && mono_us() < until) {
        if (!capture) capture = fopen(getenv("WAA_CAPTURE"), "rb");
        if (capture) {
            int16_t stereo[1024][2];
            size_t n;
            while ((n = fread(stereo, sizeof stereo[0], 1024, capture)) != 0)
                for (size_t i = 0; i < n; ++i) heard += stereo[i][0] != 0;
            clearerr(capture);
        }
        if (heard < goal) usleep(20000);
    }
    if (capture) fclose(capture);
    printf("TEST content frames=%u goal=%u\n", heard, goal);
}

static void *g_h[2]; /* the data player for the threads below */
static void *stop_thread(void *a) /* the other of two Stops at once */
{
    (void)a;
    long long t0 = mono_us();
    int rc = gst_media_audio_player_stop(g_h[0], (int)(intptr_t)g_h[1]);
    printf("TEST race stop(thread) rc=%d ms=%lld\n", rc, (mono_us() - t0) / 1000);
    return 0;
}
static void race_stops(void *p, void *hi) /* two Stops at once: this thread's and stop_thread's */
{
    pthread_t t;
    g_h[0] = p, g_h[1] = hi;
    pthread_create(&t, 0, stop_thread, 0);
    long long t0 = mono_us();
    int rc = gst_media_audio_player_stop(p, (int)(intptr_t)hi);
    printf("TEST race stop(main) rc=%d ms=%lld\n", rc, (mono_us() - t0) / 1000);
    pthread_join(t, 0);
}
static uint8_t g_unit[4096];
static size_t g_unit_n;
static volatile int g_pusher_run;
static void *push_thread(void *a) /* deinitrace: the last unit again and again */
{
    (void)a;
    void *handle[6] = {g_h[0], g_h[1], 0, 0, 0, 0};
    unsigned n = 0;
    while (g_pusher_run) {
        uint8_t b[sizeof g_unit];
        memcpy(b, g_unit, g_unit_n);
        aap_plat_aplayer_process_data(handle, b, g_unit_n, 0, 0, 0);
        n++;
        usleep(2000);
    }
    printf("TEST pusher pushed=%u\n", n);
    return 0;
}
#include "../physical_clock.h"

static long long mono_us(void)
{
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    uint32_t stream = argc > 4 ? (uint32_t)strtoul(argv[4], 0, 0) : 0xa03;
    struct player_config cfg = {2, 48000, 16, (uint32_t)atoi(argv[3]), stream, ""};
    strncpy(cfg.device, argv[2], sizeof cfg.device - 1);
    void *out[2] = {0, 0}, *other[2] = {0, 0};
    int shared = argc > 5 && !strcmp(argv[5], "shared"), before = argc > 5 && !strcmp(argv[5], "shared-before");
    int late = 0, offer = 0, noactive = 0;
    for (int i = 5; i < argc; i++)
        late |= !strcmp(argv[i], "late"), offer |= !strcmp(argv[i], "offer"), noactive |= !strcmp(argv[i], "noactive");
    if (offer) { /* aap_service's create session: the attribute file (twice: size, then parse) */
        for (int i = 0; i < 2; i++) {
            FILE *x = fopen("/data_persist/mx5-aa-dr/waa/aap-ucp.aac.xml", "r");
            if (x) fclose(x);
        }
    }
    uint32_t codec = cfg.codec, other_codec = codec == 1 ? 3 : 1;
    int rc;
    if (before) { /* the other player first, from the block the data player then reuses */
        cfg.codec = other_codec;
        rc = gst_media_audio_player_init(other, (void *)callback, &cfg, NULL);
        printf("TEST shared other init codec=%u rc=%d\n", other_codec, rc);
        if (rc || !other[0]) return 1;
        cfg.codec = codec;
    }
    rc = gst_media_audio_player_init(out, (void *)callback, &cfg, NULL);
    printf("TEST init rc=%d\n", rc);
    if (rc || !out[0]) return 1;
    if (shared) {
        cfg.codec = other_codec;
        rc = gst_media_audio_player_init(other, (void *)callback, &cfg, NULL);
        printf("TEST shared other init codec=%u rc=%d\n", other_codec, rc);
        if (rc || !other[0]) return 1;
    }
    if (late) { /* the audio manager's activation first */
        AudioActive(stream, 1);
        usleep(300000);
    }
    rc = gst_media_audio_player_play(out[0], (int)(intptr_t)out[1]);
    printf("TEST play rc=%d\n", rc);
    usleep(100000);
    if (!late && !noactive) AudioActive(stream, 1);
    printf("TEST aac pipeline=%p\n", *(void **)out[0]); /* the player's pipeline: its first word (gate case W0) */
    void *handle[6] = {out[0], out[1], 0, 0, 0, 0}; /* aap_plat_aplayer_init's record */
    FILE *f = fopen(argv[1], "rb");
    FILE *log = fopen("pushes.txt", "w");
    if (!f || !log) return 1;
    uint32_t size, n = 0, fails = 0, pause_ms = 0, burst = 0;
    static uint8_t buf[65536];
    int sync_probe = getenv("WAA_SYNC_PROBE") != NULL;
    int stop_probe = getenv("WAA_CAPTURE_STOP") != NULL;
    long long wait_from = sync_probe || stop_probe ? mono_us() : 0;
    long long wait_us = 0;
    struct { unsigned offers; long long wall, wait; } passages[2] = {{0}};
    unsigned passage = 0;
    long long gap_from = 0, gap_wall = 0, gap_wait = 0;
    int gap_sample = 0;
    while (fread(&size, 4, 1, f) == 1) {
        if (size == 0xfffffffdu) { AudioActive(stream, 1); continue; }
        if (size == 0xfffffffcu) { if (fread(&pause_ms, 4, 1, f) != 1) break; continue; }
        if (size == 0xfffffffbu) { if (fread(&burst, 4, 1, f) != 1) break; continue; }
        if (size == 0xfffffffau) { /* a Stop without a Start after it (data queued behind it may follow) */
            struct stat st;
            if (stop_probe) {
                if (stat("/tmp/capture.raw", &st)) return 1;
            } else usleep(300000);
            long long stop_cpu = stop_probe ? physical_cpu_us() : 0;
            long long stop_at = stop_probe ? mono_us() : 0;
            rc = gst_media_audio_player_stop(out[0], (int)(intptr_t)out[1]);
            if (stop_probe)
                printf("TEST capture at Stop %lld time_us=%lld cpu_us=%lld\n",
                       (long long)st.st_size, stop_at, stop_cpu);
            printf("TEST stop-only rc=%d\n", rc);
            usleep(300000);
            continue;
        }
        if (size == 0xfffffff9u || size == 0xfffffff7u) { /* two Stops at once; f7: deinit and a new session */
            race_stops(out[0], out[1]);
            fprintf(log, "r\n");
            usleep(300000);
            if (size == 0xfffffff7u) {
                printf("TEST session-end deinit rc=%d\n", gst_media_audio_player_deinit(out[0], (int)(intptr_t)out[1]));
                usleep(300000);
                out[0] = out[1] = 0;
                rc = gst_media_audio_player_init(out, (void *)callback, &cfg, NULL);
                printf("TEST session 2 init rc=%d\n", rc);
                if (rc || !out[0]) return 1;
                printf("TEST aac pipeline=%p\n", *(void **)out[0]); /* the new player's (the latest line counts) */
                handle[0] = out[0], handle[1] = out[1];
            }
            rc = gst_media_audio_player_play(out[0], (int)(intptr_t)out[1]);
            printf("TEST restart play rc=%d\n", rc);
            usleep(100000);
            AudioActive(stream, 1);
            n = 0;
            continue;
        }
        if (size == 0xffffffffu || size == 0xfffffffeu) { /* Stop, then Start again on the same player */
            usleep(300000);
            long long t0 = mono_us();
            rc = gst_media_audio_player_stop(out[0], (int)(intptr_t)out[1]);
            printf("TEST restart stop rc=%d ms=%lld\n", rc, (mono_us() - t0) / 1000);
            fprintf(log, "r\n");
            usleep(300000);
            rc = gst_media_audio_player_play(out[0], (int)(intptr_t)out[1]);
            printf("TEST restart play rc=%d\n", rc);
            usleep(100000);
            if (size == 0xffffffffu) AudioActive(stream, 1);
            n = 0;
            continue;
        }
        if (size > sizeof buf || fread(buf, 1, size, f) != size) break;
        int first_w37_offer = stop_probe && !n;
        long long before = mono_us();
        long long product_cpu = first_w37_offer ? physical_clock_us(CLOCK_THREAD_CPUTIME_ID) : 0;
        rc = aap_plat_aplayer_process_data(handle, buf, size, 0, 0, 0);
        long long after = mono_us();
        if (first_w37_offer) {
            long long cost = physical_clock_us(CLOCK_THREAD_CPUTIME_ID) - product_cpu;
            printf("TEST first W37 offer wall_us=%lld cpu_us=%lld\n", after - before, cost);
            wait_from += cost;
        }
        if (gap_sample) {
            gap_from = wait_from;
            gap_wall = after - wait_from;
            gap_wait = wait_us;
            gap_sample = 0;
            passage = 1;
        }
        if (sync_probe || stop_probe) {
            long long wall = after - wait_from;
            if (!passages[passage].offers ||
                wall - wait_us > passages[passage].wall - passages[passage].wait) {
                passages[passage].wall = wall;
                passages[passage].wait = wait_us;
            }
            passages[passage].offers++;
        }
        if (sync_probe || stop_probe) {
            wait_from = after;
            wait_us = 0;
        }
        fprintf(log, "p %lld %lld %u\n", before, after, size);
        if (size <= sizeof g_unit) memcpy(g_unit, buf, size), g_unit_n = size;
        memset(buf, 0x5a, size); /* the caller's buffer is reused at once, as aap_service frees its work item */
        if (rc) fails++;
        n++;
        static long long due; /* when the next push is due (0: from now) */
        if (burst) burst--, due = 0;
        else {
            long long now = mono_us();
            due = pause_ms || n == 1 || !due ? now + (pause_ms ? pause_ms * 1000 : n == 1 ? 200000 : 21333) : due + 21333;
            gap_sample = stop_probe && pause_ms > 0;
            /* Credit the requested driver wait only if it completed. */
            if (due > now && !usleep((useconds_t)(due - now)) && (sync_probe || stop_probe))
                wait_us = due - now;
        }
        pause_ms = 0;
    }
    if (sync_probe || stop_probe)
        for (unsigned i = 0; i <= passage; i++)
            printf("TEST paced passage=%u offers=%u wall_us=%lld wait_us=%lld\n",
                   i + 1, passages[i].offers, passages[i].wall, passages[i].wait);
    if (stop_probe)
        printf("TEST starvation start_us=%lld wall_us=%lld wait_us=%lld\n",
               gap_from, gap_wall, gap_wait);
    fclose(f);
    fclose(log);
    printf("TEST pushed=%u failed=%u\n", n, fails);
    int deinit_race = 0;
    for (int i = 5; i < argc; i++) deinit_race |= !strcmp(argv[i], "deinitrace");
    pthread_t pt;
    if (deinit_race && g_unit_n) { /* units keep arriving on another thread through the Stop and the deinit */
        g_h[0] = out[0], g_h[1] = out[1];
        g_pusher_run = 1;
        pthread_create(&pt, 0, push_thread, 0);
        usleep(300000);
    } else if (getenv("WAA_CONTENT_FRAMES")) {
        wait_content((unsigned)atoi(getenv("WAA_CONTENT_FRAMES")));
    } else {
        deinit_race = 0;
        sleep(2);
    }
    long long t0 = mono_us();
    rc = gst_media_audio_player_stop(out[0], (int)(intptr_t)out[1]);
    printf("TEST stop rc=%d ms=%lld\n", rc, (mono_us() - t0) / 1000);
    if (deinit_race) usleep(50000);
    else sleep(1);
    if (offer) printf("TEST deinit rc=%d\n", gst_media_audio_player_deinit(out[0], (int)(intptr_t)out[1]));
    if (deinit_race) g_pusher_run = 0, pthread_join(pt, 0), sleep(1);
    return 0;
}
