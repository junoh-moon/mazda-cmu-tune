/* Test only (host): a stand-in for the stock libaap_adplayer.so (built under that name, so the adapter's
 * gst_bus_add_watch hook sees its own library's call) for host_slots.c. It stands for the stock
 * library's entry points the adapter wraps, with the calls and arguments the gate's qemu cases show the
 * real one making: gst_media_audio_player_init registers the player's bus watch with the player as user
 * data (aac_players counts it in every qemu case); play, push and the bus watch take the player object,
 * whose config pointer sits at +0x6c (the stock push's own read). Only what the adapter reads is here;
 * everything that needs the real player runs in gate.py's qemu cases. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static size_t g_last;
static unsigned g_pushes;
static int g_ret, g_play_ret;
static uint8_t g_first, g_head[8];

int gst_media_audio_player_play(void *p, int hi, int a, int b) { (void)p; (void)hi; (void)a; (void)b; return g_play_ret; }
/* The stock deinit returns zero after releasing a constructed player (gate W3). */
int gst_media_audio_player_deinit(void *p, int hi) { (void)p; (void)hi; return 0; }
int gst_media_audio_player_push_buffer(void *p, int hi, const uint8_t *d, size_t n, uint32_t lo, uint32_t th)
{
    (void)p; (void)hi; (void)lo; (void)th;
    g_last = n;
    g_pushes++;
    g_first = n ? d[0] : 0;
    memset(g_head, 0, sizeof g_head);
    memcpy(g_head, d, n < sizeof g_head ? n : sizeof g_head);
    return g_ret;
}
unsigned gst_bus_add_watch(void *bus, void *func, void *user) { (void)bus; (void)func; (void)user; return 1; }
void gst_message_parse_state_changed(void *m, int *o, int *n, int *p) { (void)m; *o = *n = *p = 0; }

static int bus_cb(void *bus, void *msg, void *user) { (void)bus; (void)msg; (void)user; return 1; }
/* the stock gst_media_audio_player_init's bus watch registration for a new player object */
void standin_construct(void *player) { gst_bus_add_watch((void *)1, (void *)bus_cb, player); }
size_t standin_last(void) { return g_last; }
unsigned standin_pushes(void) { return g_pushes; }
uint8_t standin_first(void) { return g_first; }
uint8_t standin_byte(unsigned i) { return i < sizeof g_head ? g_head[i] : 0; }
void standin_ret(int r) { g_ret = r; }
/* the stock play's 1: a null handle or a player without a pipeline (its only failures) */
void standin_play_ret(int r) { g_play_ret = r; }
