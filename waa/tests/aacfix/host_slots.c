/* Test only (host): the adapter (waa/aacfix/aacfix.c, built for the host with its state directory moved
 * into a temporary one) in front of standin.c, with the player object at a fixed address, so that a
 * replacement player at the SAME address (the stock player allocates a new object per session; the gate
 * cannot make the allocator reuse an address) is deterministic. Run by gate.py:
 *   host_slots <state dir> <derived attribute file> <its live file>
 * (the adapter is built with its stream and /etc directories moved to where those two files are).
 * Prints "ok ..." per check and "SLOTS PASS". */
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

extern int gst_media_audio_player_play(void *p, int hi, int a, int b);
extern int gst_media_audio_player_push_buffer(void *p, int hi, const uint8_t *d, size_t n, uint32_t lo, uint32_t th);
extern int gst_media_audio_player_deinit(void *p, int hi);
extern void standin_construct(void *player);
extern size_t standin_last(void);
extern unsigned standin_pushes(void);
extern void standin_ret(int r);
extern void standin_play_ret(int r);
extern uint8_t standin_byte(unsigned i);

static uint32_t aac_cfg[5] = {2, 48000, 16, 1, 0xa03}; /* channels rate bits codec(AAC) stream */
static uint32_t pcm_cfg[5] = {2, 48000, 16, 3, 0xa03}; /* PCM media */
static uint8_t obj[0x80] __attribute__((aligned(8))), pcm_obj[0x80] __attribute__((aligned(8)));
/* aac-mode start: cc_audiosink_init (aap_service 0x45b14) builds the PCM and then the AAC media player from ONE
 * configuration block, writing its codec word (3, then 1) before each construction; both keep its pointer */
static uint32_t shared_cfg[5] = {2, 48000, 16, 3, 0xa03};
static uint8_t sh_pcm[0x80] __attribute__((aligned(8))), sh_aac[0x80] __attribute__((aligned(8)));
static const char *dir; /* the adapter's state directory (argv[1]) */
static const char *derived_xml, *live_xml; /* argv[2], argv[3] */
static unsigned mkdirs; /* the adapter's publication attempts: each starts with mkdir of its directory */
static volatile int slow, in_slow; /* a stalled publication: mkdir sleeps (a cancellation point) in other threads */
static pid_t main_tid;
int mkdir(const char *path, mode_t mode) /* exported (-rdynamic): the adapter's call lands here */
{
    if (dir && !strcmp(path, dir)) {
        mkdirs++;
        if (slow && (pid_t)syscall(SYS_gettid) != main_tid) {
            in_slow = 1;
            usleep(400000);
        }
    }
    return (int)syscall(SYS_mkdirat, AT_FDCWD, path, mode); /* arm64 hosts have no SYS_mkdir */
}
/* exported (-rdynamic): the adapter's constructor asks for a priority-inheritance mutex here and is refused (ENOTSUP,
 * as a C library or kernel without PI futexes answers): it keeps the static normal mutex and says pi=0 (the qemu gate
 * shows pi=1, where the call succeeds) */
int pthread_mutexattr_setprotocol(pthread_mutexattr_t *a, int protocol)
{
    (void)a; (void)protocol;
    return 95; /* ENOTSUP */
}
static const uint8_t asc[2] = {0x11, 0x90}; /* AAC-LC 48 kHz stereo */
static uint8_t unit[100];
static int fails;
#define CHECK(c, ...) do { if (c) break; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; return; } while (0)

/* key=<n> of the adapter's state, -1 when absent */
static long long state(const char *key)
{
    char path[512], buf[2048], pat[64];
    snprintf(path, sizeof path, "%s/state", dir);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    snprintf(pat, sizeof pat, " %s=", key);
    const char *at = strstr(buf, pat);
    return at ? atoll(at + strlen(pat)) : -1;
}

static size_t push(const uint8_t *d, size_t n)
{
    gst_media_audio_player_push_buffer(obj, 0, d, n, 0, 0);
    return standin_last();
}

/* An old player can finish after a replacement was constructed. Its deinit
 * must never certify that replacement's partial minute. No playback is needed. */
static void delayed_deinit(void)
{
    memcpy(sh_aac + 0x6c, &(uint32_t *){aac_cfg}, sizeof(uint32_t *));
    standin_construct(sh_aac);
    standin_construct(obj);
    long long current = state("sess");
    CHECK(current > 0, "replacement session missing");
    char path[512], header[128];
    snprintf(path, sizeof path, "%s/gaps", dir);
    CHECK(!gst_media_audio_player_deinit(sh_aac, 0), "first deinit failed");
    FILE *f = fopen(path, "r");
    CHECK(f && fgets(header, sizeof header, f), "deinit did not publish its closure witness");
    fclose(f);
    CHECK(strstr(header, " closed=0 live=0/0 live_at=0 live_to=0\n"), "previous player's deinit closed the current session: %s", header);
    CHECK(!gst_media_audio_player_deinit(obj, 0), "second deinit failed");
    f = fopen(path, "r");
    CHECK(f && fgets(header, sizeof header, f), "second deinit did not publish");
    fclose(f);
    char expected[64];
    snprintf(expected, sizeof expected, " closed=%lld live=0/0 live_at=0 live_to=0\n", current);
    CHECK(strstr(header, expected), "current player's deinit did not close its session: %s", header);
    puts("ok a late deinit only closes its own media session");
}

/* a replacement player at the same address starts without the old one's configuration: the old player's 44.1 kHz
 * configuration (ADTS byte 2 = 0x50) is kept across its own Stop/Start; the new player frames with the advertised
 * default, 48 kHz (0x4c) */
static void replacement(void)
{
    static const uint8_t asc441[2] = {0x12, 0x10};
    standin_construct(obj);
    gst_media_audio_player_play(obj, 0, 0, 0);
    push(asc441, sizeof asc441);
    CHECK(push(unit, sizeof unit) == sizeof unit + 7 && standin_byte(2) == 0x50, "the first player's unit not wrapped "
          "with its 44.1 kHz configuration: byte 2 = %#x", standin_byte(2));
    gst_media_audio_player_play(obj, 0, 0, 0); /* Stop ... Start of the same object, no new configuration */
    CHECK(push(unit, sizeof unit) == sizeof unit + 7 && standin_byte(2) == 0x50, "the configuration was not kept "
          "across Start: byte 2 = %#x", standin_byte(2));
    standin_construct(obj); /* a new player object at the old address */
    gst_media_audio_player_play(obj, 0, 0, 0);
    CHECK(push(unit, sizeof unit) == sizeof unit + 7 && standin_byte(2) == 0x4c, "the replacement player did not "
          "frame with the advertised default (48 kHz) but byte 2 = %#x (0x50: the old player's configuration)",
          standin_byte(2));
    printf("ok a replacement player at the same address has no configuration (it frames with the advertised default); "
           "the same object keeps its own across Start\n");
}

/* a codec configuration is taken wherever it comes (Fable F3): no AAC-LC access unit begins with the five bits of
 * object type 2, 5 or 29, so a 2..5-byte AudioSpecificConfig after some units, or a second, different one mid-stream,
 * is taken (never pushed as a 2..5-byte frame) and the units after it are framed with it */
static void late_config(void)
{
    static const uint8_t asc441[2] = {0x12, 0x10};
    standin_construct(obj);
    gst_media_audio_player_play(obj, 0, 0, 0);
    for (int i = 0; i < 3; i++)
        CHECK(push(unit, sizeof unit) == sizeof unit + 7 && standin_byte(2) == 0x4c, "a unit before any configuration "
              "not framed with the advertised default (48 kHz): byte 2 = %#x", standin_byte(2));
    unsigned before = standin_pushes();
    gst_media_audio_player_push_buffer(obj, 0, asc441, sizeof asc441, 0, 0);
    CHECK(standin_pushes() == before, "a configuration after three units was pushed as a %zu-byte frame",
          standin_last());
    CHECK(push(unit, sizeof unit) == sizeof unit + 7 && standin_byte(2) == 0x50, "the unit after a late 44.1 kHz "
          "configuration not framed with it: byte 2 = %#x", standin_byte(2));
    before = standin_pushes();
    gst_media_audio_player_push_buffer(obj, 0, asc, sizeof asc, 0, 0); /* a different one mid-stream: 48 kHz */
    CHECK(standin_pushes() == before, "a second configuration mid-stream was pushed as a %zu-byte frame",
          standin_last());
    CHECK(push(unit, sizeof unit) == sizeof unit + 7 && standin_byte(2) == 0x4c, "the unit after the mid-stream 48 kHz "
          "configuration not framed with it: byte 2 = %#x", standin_byte(2));
    printf("ok a configuration after units and a second, different one mid-stream are taken, never pushed; the units "
           "after each are framed with it\n");
}

/* the stock push's -2 (kept for later, or no buffer) is counted apart, with the run of them since the
 * last accepted push; it is no failure */
static void waits(void)
{
    standin_construct(obj);
    gst_media_audio_player_play(obj, 0, 0, 0);
    push(asc, sizeof asc);
    standin_ret(-2);
    for (int i = 0; i < 5; i++) push(unit, sizeof unit);
    gst_media_audio_player_play(obj, 0, 0, 0); /* a Start publishes */
    CHECK(state("push_wait") == 5 && state("wait_run") == 5 && state("push_fail") == 0,
          "five -2 answers: push_wait=%lld wait_run=%lld push_fail=%lld", state("push_wait"), state("wait_run"),
          state("push_fail"));
    standin_ret(0);
    push(unit, sizeof unit);
    standin_ret(-2);
    push(unit, sizeof unit);
    standin_ret(0);
    gst_media_audio_player_play(obj, 0, 0, 0);
    CHECK(state("push_wait") == 6 && state("wait_run") == 1, "after an accepted push and one more -2: push_wait=%lld "
          "wait_run=%lld", state("push_wait"), state("wait_run"));
    push(unit, sizeof unit);
    gst_media_audio_player_play(obj, 0, 0, 0);
    CHECK(state("wait_run") == 0, "an accepted push ends the run: wait_run=%lld", state("wait_run"));
    printf("ok the stock push's -2 is counted apart (push_wait) with the run since the last accepted push (wait_run)\n");
}

/* Codex A01: a push the stock refuses otherwise than -2 counts the same on the wrapped and the ADTS path (push_fail;
 * the pinned stock push returns only 0 or -2, so it stays 0 on the car); a failed play is no AAC Start; a Start whose
 * audio arrived but never reached PLAYING within 5 s is kept as unplayed when a later (quiet) Start replaces it */
static void verdicts(void)
{
    static const uint8_t adts[9] = {0xff, 0xf1, 0x4c, 0x80, 0x01, 0x3f, 0xfc, 0x21, 0x21};
    standin_construct(obj);
    gst_media_audio_player_play(obj, 0, 0, 0);
    long long fail0 = state("push_fail"), starts0 = state("starts"), unplayed0 = state("unplayed");
    standin_ret(-1);
    push(unit, sizeof unit);
    gst_media_audio_player_push_buffer(obj, 0, adts, sizeof adts, 0, 0);
    standin_ret(0);
    standin_play_ret(1);
    gst_media_audio_player_play(obj, 0, 0, 0); /* refused: no Start */
    standin_play_ret(0);
    usleep(1100000);
    push(unit, sizeof unit); /* publishes (a second since the last publication) */
    CHECK(state("push_fail") == fail0 + 2, "a refused push on the wrapped and the ADTS path: push_fail %lld -> %lld",
          fail0, state("push_fail"));
    CHECK(state("starts") == starts0, "a refused play counted as an AAC Start: starts %lld -> %lld", starts0,
          state("starts"));
    usleep(5100000); /* the audio of this Start is over 5 s old and PLAYING never came */
    gst_media_audio_player_play(obj, 0, 0, 0); /* a quiet Start: no audio follows */
    CHECK(state("unplayed") == (unplayed0 < 0 ? 0 : unplayed0) + 1 && state("unit_ms") == 0, "a quiet Start erased the "
          "earlier unmet PLAYING: unplayed %lld -> %lld, unit_ms=%lld", unplayed0, state("unplayed"), state("unit_ms"));
    printf("ok refused pushes count alike on both framing paths; a refused play is no Start; an unmet PLAYING is kept "
           "over a later quiet Start (unplayed)\n");
}

/* the state cannot be published (here: the directory is not private): the adapter tries again at most about
 * once a second, not on every push, and keeps the counts for the next publication */
static void unpublishable(void)
{
    standin_construct(pcm_obj);
    gst_media_audio_player_play(pcm_obj, 0, 0, 0);
    long long before = state("pcm_media_pushes");
    chmod(dir, 0755);
    usleep(1100000); /* over a second since the last publication */
    mkdirs = 0;
    for (int i = 0; i < 300; i++) gst_media_audio_player_push_buffer(pcm_obj, 0, unit, sizeof unit, 0, 0);
    unsigned tries = mkdirs;
    chmod(dir, 0700);
    usleep(1100000);
    gst_media_audio_player_push_buffer(pcm_obj, 0, unit, sizeof unit, 0, 0);
    CHECK(tries <= 2, "300 pushes made %u publication attempts on an unusable state directory", tries);
    CHECK(state("pcm_media_pushes") == before + 301, "the counts were not kept for the next publication: "
          "pcm_media_pushes %lld -> %lld", before, state("pcm_media_pushes"));
    printf("ok an unusable state directory: %u publication attempts for 300 pushes, the counts published later\n", tries);
}

/* Fable F5: aap_service cancels its threads (deferred cancellation, e.g. AAPTransport::abortReads,
 * CoreController::cc_stop_session). A stock thread cancelled while the adapter writes its state (a cancellation point
 * under g_mx) must not leave g_mx locked: every later audio hook would wait for good */
static volatile int played;
static void *play_thread(void *arg)
{
    gst_media_audio_player_play(arg, 0, 0, 0); /* an AAC Start publishes its state under g_mx */
    played = 1;
    for (;;) usleep(1000);
    return 0;
}
static void cancelled(void)
{
    pthread_t t, u;
    standin_construct(obj);
    slow = 1;
    pthread_create(&t, 0, play_thread, obj);
    for (int i = 0; i < 300 && !in_slow; i++) usleep(10000);
    pthread_cancel(t);
    pthread_join(t, 0);
    slow = 0;
    played = 0;
    pthread_create(&u, 0, play_thread, obj); /* the next Start, on another stock thread */
    for (int i = 0; i < 200 && !played; i++) usleep(10000);
    CHECK(in_slow && played, "a thread cancelled in the state write left the adapter's mutex locked: the next play "
          "did not return in 2 s (stalled write seen: %d)", in_slow);
    pthread_cancel(u);
    pthread_join(u, 0);
    printf("ok a thread cancelled during the state write leaves no lock behind: the next play returns\n");
}

/* the phone's PCM media in an aac-mode start: the PCM player's buffers are never touched, its play is no AAC
 * Start, and they count as PCM media (the owner's car, 2026-11-23: 2,664 PCM buffers counted as AAC) */
static void shared_block(void)
{
    static uint8_t frame[8192];
    static const uint8_t looks_like_asc[2] = {0x11, 0x90};
    memcpy(sh_pcm + 0x6c, &(uint32_t *){shared_cfg}, sizeof(uint32_t *));
    memcpy(sh_aac + 0x6c, &(uint32_t *){shared_cfg}, sizeof(uint32_t *));
    shared_cfg[3] = 3;
    standin_construct(sh_pcm);
    shared_cfg[3] = 1; /* the block now says AAC for both */
    standin_construct(sh_aac);
    long long starts = state("starts"), pushes = state("pcm_media_pushes"), raw = state("no_config");
    gst_media_audio_player_play(sh_pcm, 0, 0, 0);
    gst_media_audio_player_push_buffer(sh_pcm, 0, looks_like_asc, sizeof looks_like_asc, 0, 0);
    CHECK(standin_last() == sizeof looks_like_asc, "the PCM player's first buffer was taken as a configuration");
    memset(frame, 0x21, sizeof frame);
    gst_media_audio_player_push_buffer(sh_pcm, 0, frame, 100, 0, 0);
    CHECK(standin_last() == 100, "a PCM buffer was changed: %zu bytes pushed", standin_last());
    gst_media_audio_player_push_buffer(sh_pcm, 0, frame, sizeof frame, 0, 0);
    CHECK(standin_last() == sizeof frame, "an 8192-byte PCM buffer was changed");
    gst_media_audio_player_play(sh_aac, 0, 0, 0); /* an AAC Start publishes */
    CHECK(state("starts") == starts + 1 && state("pcm_media_pushes") == pushes + 3 && state("no_config") == raw,
          "the PCM player counted as AAC: starts %lld -> %lld (one AAC Start), pcm_media_pushes %lld -> %lld, "
          "no_config %lld -> %lld", starts, state("starts"), pushes, state("pcm_media_pushes"), raw, state("no_config"));
    CHECK(state("pi") == 0, "the priority-inheritance protocol was refused, yet pi=%lld", state("pi"));
    CHECK(state("armed") == 0 && state("slot_moved") == 0,
          "the slot repair is armed on a library that is not the pinned one: armed=%lld slot_moved=%lld",
          state("armed"), state("slot_moved"));
    printf("ok two media players on one configuration block: the PCM player's buffers untouched and counted as PCM; "
           "the slot repair stays unarmed on the stand-in library; the refused PI protocol shows as pi=0\n");
}

/* the offer guard on a library that is not the pinned one (the slot repair unarmed): opening the derived
 * attribute file opens the live file it was derived from, and the state says offer=stock; any other path is
 * opened as asked */
static void offer_guard(void)
{
    char line[64] = "";
    FILE *f = fopen(derived_xml, "r");
    CHECK(f, "the derived path could not be opened at all");
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    CHECK(!strcmp(line, "LIVE\n"), "an unarmed adapter let the derived file be read: %s", line);
    char path[512], buf[1024];
    snprintf(path, sizeof path, "%s/state", dir);
    f = fopen(path, "r");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    CHECK(strstr(buf, " offer=stock first=-") != 0 && strstr(buf, " offer_why=slot-unarmed") != 0, "the state does not say offer=stock offer_why=slot-unarmed: %s", buf);
    f = fopen(live_xml, "r");
    CHECK(f && fgets(line, sizeof line, f) && !strcmp(line, "LIVE\n"), "the live file itself");
    fclose(f);
    printf("ok the offer guard, unarmed: the derived attribute file is never opened, its live source is (offer=stock)\n");
}

int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    dir = argv[1];
    derived_xml = argv[2];
    live_xml = argv[3];
    setvbuf(stdout, NULL, _IOLBF, 0);
    main_tid = (pid_t)syscall(SYS_gettid);
    memcpy(obj + 0x6c, &(uint32_t *){aac_cfg}, sizeof(uint32_t *));
    memset(unit, 0x21, sizeof unit);
    memcpy(pcm_obj + 0x6c, &(uint32_t *){pcm_cfg}, sizeof(uint32_t *));
    delayed_deinit();
    replacement();
    late_config();
    shared_block();
    waits();
    verdicts();
    unpublishable();
    offer_guard();
    cancelled();
    printf(fails ? "SLOTS FAIL\n" : "SLOTS PASS\n");
    return fails != 0;
}
