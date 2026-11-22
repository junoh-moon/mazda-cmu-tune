/* Test only (host): a stand-in for the stock video entry points vidmon.c wraps (libaap_vdplayer.so's push, play,
 * deinit) and the four GStreamer calls its display probe needs (gst_element_factory_make, gst_element_get_static_pad,
 * gst_pad_add_buffer_probe, gst_object_unref), for host_video.c. The probe callback vidmon registers is kept so the
 * test can call it from its own thread, as the display sink's streaming thread does on the car. Everything that
 * needs the real player runs in gate.py's qemu case V. */
#include <stddef.h>
#include <stdint.h>

static void *g_probe;
static char g_el, g_pad;

int gst_media_video_player_appsrc_push_buffer(void *p, int hi, const uint8_t *d, size_t n, uint32_t lo, uint32_t th)
{
    (void)p; (void)hi; (void)d; (void)n; (void)lo; (void)th;
    return 0;
}
static int g_play_ret;
int gst_media_video_player_play(void *p, int hi, int a, int b) { (void)p; (void)hi; (void)a; (void)b; return g_play_ret; }
void vstandin_play_ret(int r) { g_play_ret = r; }
int gst_media_video_player_deinit(void *p, int hi, int a, int b) { (void)p; (void)hi; (void)a; (void)b; return 0; }
void *gst_element_factory_make(const char *f, const char *n) { (void)f; (void)n; return &g_el; }
void *gst_element_get_static_pad(void *el, const char *name) { (void)el; (void)name; return &g_pad; }
unsigned long gst_pad_add_buffer_probe(void *pad, void *cb, void *user) { (void)pad; (void)user; g_probe = cb; return 1; }
void gst_object_unref(void *o) { (void)o; }
void *vstandin_probe(void) { return g_probe; }
