/* Test only (host): a stand-in for the stock video entry points vidmon.c wraps (libaap_vdplayer.so's push, play,
 * deinit) and the four GStreamer calls its display probe needs (gst_element_factory_make, gst_element_get_static_pad,
 * gst_pad_add_buffer_probe, gst_object_unref), for host_video.c. The probe callback vidmon registers is kept so the
 * test can call it from its own thread, as the display sink's streaming thread does on the car. Everything that
 * needs the real player runs in gate.py's qemu case V.
 * The decoder's display drop (vidmon.c, README "Decoder display drop"): the three GObject calls it uses
 * (g_object_class_find_property, g_object_set, g_object_get) on a decoder element ("vpudec") whose class has a
 * boolean "framedrop" (TRUE when made) unless vstandin_drop_prop(0); every g_object_set is counted with its element.
 * The real element under the stock GStreamer is waa/tests/vpudec's. */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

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
/* GParamSpec's head (GLib 2.x): its instance's class, the name, the flags, the value type */
struct pspec { void *cls; const char *name; int flags; unsigned long type; };
static struct pspec g_framedrop = {0, "framedrop", 3 /* G_PARAM_READWRITE */, 5 << 2 /* G_TYPE_BOOLEAN */};
static int g_has_prop = 1;
struct dec { void *cls; int framedrop; };
static char g_dec_class;
static struct dec g_dec;
static unsigned g_sets;
static void *g_set_on;
void vstandin_drop_prop(int has) { g_has_prop = has; }
unsigned vstandin_sets(void) { return g_sets; }
void *vstandin_set_on(void) { return g_set_on; }
void *gst_element_factory_make(const char *f, const char *n)
{
    (void)n;
    if (f && !strcmp(f, "vpudec")) {
        g_dec.cls = &g_dec_class, g_dec.framedrop = 1;
        return &g_dec;
    }
    return &g_el;
}
void *g_object_class_find_property(void *cls, const char *name)
{
    return cls == &g_dec_class && g_has_prop && !strcmp(name, "framedrop") ? &g_framedrop : 0;
}
/* one property per call, as vidmon.c sets it */
void g_object_set(void *o, const char *name, ...)
{
    va_list a;
    va_start(a, name);
    int v = va_arg(a, int);
    va_end(a);
    g_sets++, g_set_on = o;
    if (o == &g_dec && !strcmp(name, "framedrop") && g_has_prop) g_dec.framedrop = v;
}
void g_object_get(void *o, const char *name, ...)
{
    va_list a;
    va_start(a, name);
    int *v = va_arg(a, int *);
    va_end(a);
    if (o == &g_dec && !strcmp(name, "framedrop")) *v = g_dec.framedrop;
}
void *gst_element_get_static_pad(void *el, const char *name) { (void)el; (void)name; return &g_pad; }
unsigned long gst_pad_add_buffer_probe(void *pad, void *cb, void *user) { (void)pad; (void)user; g_probe = cb; return 1; }
void gst_object_unref(void *o) { (void)o; }
void *vstandin_probe(void) { return g_probe; }
