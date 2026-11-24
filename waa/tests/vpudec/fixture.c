/* Test only (ARM, under qemu-user on the stock rootfs): the STOCK i.MX decoder element (vpudec, gst-fsl-plugins 3.0.5,
 * usr/lib/gstreamer-0.10/libmfw_vpu.so, pinned by stock.sha256) between a QoS event and its output step, for gate.py.
 *
 * What runs is the stock code: the plugin registers itself (gst_plugin_load_file), the element is made by its factory
 * name through gst_element_factory_make (so a preload's hook of that call sees it, as the stock player's
 * gst_media_video_player_init makes it), the QoS event goes in through the element's own src pad (gst_pad_send_event:
 * its upstream event handler), and each picture leaves through its own src pad (gst_pad_push) to a sink pad of this
 * program linked to it, which counts them. What is not the car's:
 *   - no VPU: there is no decoder hardware under qemu (the plugin's VPU initialisation crashes there), so this program
 *     defines the three VPU wrapper calls the path reaches (VPU_DecLoad in the element's init: 0; VPU_DecConfig, which
 *     the QoS handler calls to set the decoder's skip mode: counted, the mode recorded) and the two timestamp-manager
 *     calls of the output step (TSManagerSend2 on the push path: a timestamp; TSManagerSend on the drop path, which
 *     only consumes a timestamp: counted with the picture's number). Exported (-rdynamic), they come before the
 *     plugin's libraries in its symbol lookup.
 *   - no decode: the output step (the function the decode loop calls for each decoded picture, at OUTPUT_AT in the
 *     pinned build) is called directly with a fresh 32-byte buffer per picture. A decode would need the VPU's whole
 *     memory and frame-buffer protocol (physically contiguous buffers, frame-buffer registration, the display sink's
 *     hardware buffers): a stand-in for that would be far larger than the code under test, which is the drop decision
 *     downstream of it.
 *
 *   fixture <n> <lateness_us>...   for each lateness: one QoS event (proportion 1.0, that difference), then n pictures
 * Prints "TEST made framedrop=<0|1> mask=<hex>", per lateness "TEST qos lateness_us=<l> sent=<0|1> pushed=<p>
 * dropped=<d> config=<calls> mode=<last mode|-1> at=<numbers of the dropped pictures, 1-based over the run>", "TEST end". */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PLUGIN "/usr/lib/gstreamer-0.10/libmfw_vpu.so"
#define OUTPUT_AT 0x3524u /* the output step: (element, GstBuffer **, frame) -> 0 */

extern void gst_init(int *argc, char ***argv);
extern void *gst_plugin_load_file(const char *file, void **error);
extern void *gst_element_factory_make(const char *factory, const char *name);
extern void *gst_element_get_static_pad(void *element, const char *name);
extern void *gst_caps_new_any(void);
extern void *gst_pad_template_new(const char *name, int direction, int presence, void *caps);
extern void *gst_pad_new_from_template(void *templ, const char *name);
extern void gst_pad_set_chain_function(void *pad, int (*chain)(void *pad, void *buf));
extern int gst_pad_set_active(void *pad, int active);
extern int gst_pad_link(void *src, void *sink);
extern int gst_pad_send_event(void *pad, void *event);
extern void *gst_event_new_qos(double proportion, int64_t diff, uint64_t timestamp);
extern void *gst_buffer_new_and_alloc(unsigned size);
extern void gst_mini_object_unref(void *object);
extern void g_object_get(void *object, const char *first, ...);

/* the VPU wrapper and timestamp manager calls the path reaches (see above) */
static unsigned picture, pushed, dropped, configs;
static int mode = -1;
static char at[4096];
int VPU_DecLoad(void) { return 0; }
int VPU_DecConfig(void *handle, int what, void *param)
{
    (void)handle, (void)what;
    configs++;
    mode = param ? *(int *)param : -1;
    return 0;
}
int64_t TSManagerSend2(void *tsm, void *frame) { (void)tsm, (void)frame; return (int64_t)picture * 16666667; }
int64_t TSManagerSend(void *tsm)
{
    (void)tsm;
    size_t n = strlen(at);
    if (n < sizeof at - 16) snprintf(at + n, sizeof at - n, "%s%u", n ? "," : "", picture);
    dropped++;
    return 0;
}
static int counted(void *pad, void *buf)
{
    (void)pad;
    pushed++;
    gst_mini_object_unref(buf);
    return 0; /* GST_FLOW_OK */
}

int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    unsigned n = (unsigned)atoi(argv[1]);
    gst_init(NULL, NULL);
    if (!gst_plugin_load_file(PLUGIN, NULL)) { printf("TEST plugin not loaded\n"); return 1; }
    void *h = dlopen(PLUGIN, RTLD_LAZY | RTLD_NOLOAD);
    void *type_fn = h ? dlsym(h, "gst_vpudec_get_type") : NULL;
    Dl_info info;
    if (!type_fn || !dladdr(type_fn, &info)) { printf("TEST plugin not mapped\n"); return 1; }
    int (*output)(void *, void **, void *) = (int (*)(void *, void **, void *))((char *)info.dli_fbase + OUTPUT_AT);
    void *dec = gst_element_factory_make("vpudec", "dec");
    if (!dec) { printf("TEST no vpudec\n"); return 1; }
    int framedrop = -1;
    unsigned mask = 0;
    g_object_get(dec, "framedrop", &framedrop, "framedrop-level-mask", &mask, NULL);
    printf("TEST made framedrop=%d mask=%#x\n", framedrop, mask);
    void *src = gst_element_get_static_pad(dec, "src"), *in = gst_pad_new_from_template(
        gst_pad_template_new("in", 2 /* GST_PAD_SINK */, 0 /* GST_PAD_ALWAYS */, gst_caps_new_any()), "in");
    gst_pad_set_chain_function(in, counted);
    int link = src && in ? gst_pad_link(src, in) : -99, a_in = in && gst_pad_set_active(in, 1);
    int a_src = src && gst_pad_set_active(src, 1);
    if (link || !a_in || !a_src) {
        printf("TEST pads not linked: link=%d active in=%d src=%d\n", link, a_in, a_src);
        return 1;
    }
    for (int k = 2; k < argc; k++) {
        long long late = atoll(argv[k]);
        pushed = dropped = configs = 0, mode = -1, at[0] = 0;
        /* the event's result: the handler passes it on upstream, where nothing is linked (FALSE either way) */
        int sent = gst_pad_send_event(src, gst_event_new_qos(1.0, late * 1000, (uint64_t)picture * 16666667));
        for (unsigned i = 0; i < n; i++) {
            void *buf = gst_buffer_new_and_alloc(32);
            picture++;
            output(dec, &buf, NULL);
            gst_mini_object_unref(buf);
        }
        printf("TEST qos lateness_us=%lld sent=%d pushed=%u dropped=%u config=%u mode=%d at=%s\n", late, sent != 0,
               pushed, dropped, configs, mode, at[0] ? at : "-");
    }
    printf("TEST end\n");
    return 0;
}
