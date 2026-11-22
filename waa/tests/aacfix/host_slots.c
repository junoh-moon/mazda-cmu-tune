/* Test only (host): the adapter (waa/aacfix/aacfix.c, built for the host with its state directory moved
 * into a temporary one) in front of standin.c, with the player object at a fixed address, so that a
 * replacement player at the SAME address (the stock player allocates a new object per session; the gate
 * cannot make the allocator reuse an address) is deterministic. Run by gate.py: host_slots <state dir>.
 * Prints "ok ..." per check and "SLOTS PASS". */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

extern int gst_media_audio_player_play(void *p, int hi, int a, int b);
extern int gst_media_audio_player_push_buffer(void *p, int hi, const uint8_t *d, size_t n, uint32_t lo, uint32_t th);
extern void standin_construct(void *player);
extern size_t standin_last(void);
extern void standin_ret(int r);

static uint32_t aac_cfg[5] = {2, 48000, 16, 1, 0xa03}; /* channels rate bits codec(AAC) stream */
static uint32_t pcm_cfg[5] = {2, 48000, 16, 3, 0xa03}; /* PCM media */
static uint8_t obj[0x80] __attribute__((aligned(8))), pcm_obj[0x80] __attribute__((aligned(8)));
static const char *dir; /* the adapter's state directory (argv[1]) */
static unsigned mkdirs; /* the adapter's publication attempts: each starts with mkdir of its directory */
int mkdir(const char *path, mode_t mode) /* exported (-rdynamic): the adapter's call lands here */
{
    if (dir && !strcmp(path, dir)) mkdirs++;
    return (int)syscall(SYS_mkdir, path, mode);
}
static const uint8_t asc[2] = {0x11, 0x90}; /* AAC-LC 48 kHz stereo */
static uint8_t unit[100];
static int fails;
#define CHECK(c, ...) do { if (c) break; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; return; } while (0)

/* key=<n> of the adapter's state, -1 when absent */
static long long state(const char *key)
{
    char path[512], buf[1024], pat[64];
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

/* a replacement player at the same address starts without the old one's configuration */
static void replacement(void)
{
    standin_construct(obj);
    gst_media_audio_player_play(obj, 0, 0, 0);
    push(asc, sizeof asc);
    CHECK(push(unit, sizeof unit) == sizeof unit + 7, "the first player's unit not wrapped");
    gst_media_audio_player_play(obj, 0, 0, 0); /* Stop ... Start of the same object, no new configuration */
    CHECK(push(unit, sizeof unit) == sizeof unit + 7, "the configuration was not kept across Start");
    standin_construct(obj); /* a new player object at the old address */
    gst_media_audio_player_play(obj, 0, 0, 0);
    CHECK(push(unit, sizeof unit) == sizeof unit, "the replacement player wrapped a unit with the old player's configuration");
    printf("ok a replacement player at the same address has no configuration; the same object keeps it across Start\n");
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

/* the state cannot be published (here: the directory is not private): the adapter tries again at most about
 * once a second, not on every push, and keeps the counts for the next publication */
static void unpublishable(void)
{
    standin_construct(pcm_obj);
    gst_media_audio_player_play(pcm_obj, 0, 0, 0);
    chmod(dir, 0755);
    usleep(1100000); /* over a second since the last publication */
    mkdirs = 0;
    for (int i = 0; i < 300; i++) gst_media_audio_player_push_buffer(pcm_obj, 0, unit, sizeof unit, 0, 0);
    unsigned tries = mkdirs;
    chmod(dir, 0700);
    usleep(1100000);
    gst_media_audio_player_push_buffer(pcm_obj, 0, unit, sizeof unit, 0, 0);
    CHECK(tries <= 2, "300 pushes made %u publication attempts on an unusable state directory", tries);
    CHECK(state("pcm_media_pushes") == 301, "the counts were not kept for the next publication: pcm_media_pushes=%lld",
          state("pcm_media_pushes"));
    printf("ok an unusable state directory: %u publication attempts for 300 pushes, the counts published later\n", tries);
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    dir = argv[1];
    setvbuf(stdout, NULL, _IOLBF, 0);
    memcpy(obj + 0x6c, &(uint32_t *){aac_cfg}, sizeof(uint32_t *));
    memset(unit, 0x21, sizeof unit);
    memcpy(pcm_obj + 0x6c, &(uint32_t *){pcm_cfg}, sizeof(uint32_t *));
    replacement();
    waits();
    unpublishable();
    printf(fails ? "SLOTS FAIL\n" : "SLOTS PASS\n");
    return fails != 0;
}
