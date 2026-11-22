/* Test only (host): the adapter (waa/aacfix/aacfix.c, built for the host with its state directory moved
 * into a temporary one) in front of standin.c, with the player object at a fixed address, so that a
 * replacement player at the SAME address (the stock player allocates a new object per session; the gate
 * cannot make the allocator reuse an address) is deterministic. Run by gate.py: host_slots <state dir>.
 * Prints "ok ..." per check and "SLOTS PASS". */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int gst_media_audio_player_play(void *p, int hi, int a, int b);
extern int gst_media_audio_player_push_buffer(void *p, int hi, const uint8_t *d, size_t n, uint32_t lo, uint32_t th);
extern void standin_construct(void *player);
extern size_t standin_last(void);
extern void standin_ret(int r);

static uint32_t aac_cfg[5] = {2, 48000, 16, 1, 0xa03}; /* channels rate bits codec(AAC) stream */
static uint8_t obj[0x80] __attribute__((aligned(8)));
static const uint8_t asc[2] = {0x11, 0x90}; /* AAC-LC 48 kHz stereo */
static uint8_t unit[100];
static int fails;
#define CHECK(c, ...) do { if (c) break; printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; return; } while (0)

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

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    (void)argv; /* the state directory (argv[1]): read by the checks of its counters */
    setvbuf(stdout, NULL, _IOLBF, 0);
    memcpy(obj + 0x6c, &(uint32_t *){aac_cfg}, sizeof(uint32_t *));
    memset(unit, 0x21, sizeof unit);
    replacement();
    printf(fails ? "SLOTS FAIL\n" : "SLOTS PASS\n");
    return fails != 0;
}
