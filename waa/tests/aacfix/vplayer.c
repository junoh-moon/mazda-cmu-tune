/* Test only (ARM, under qemu-user on the stock rootfs). Drives the STOCK libaap_vdplayer.so video push
 * the way aap_service does: aap_plat_vplayer_process_data(handle, data, size, timestamp) -> the
 * library's own PLT call of gst_media_video_player_appsrc_push_buffer -> gst_buffer_new_and_alloc,
 * memcpy, gst_app_src_push_buffer.
 * The stock gst_media_video_player_init cannot run here (it creates the i.MX elements vpudec and
 * mfw_v4lsink), so the player record is ours: its word 1 is the appsrc, the only field the stock push
 * reads (its load at +4). The appsrc feeds a stand-in display sink: GStreamer's filesink registered under
 * the stock sink's factory name "mfw_v4lsink" and made by that name, so a preload that hooks the making
 * of that sink sees the call and the bytes the stock push delivered can be compared.
 * AAPVIDEO_NotifyEnable_svc sets the flag the stock process_data checks first (on the car the D-Bus
 * enable).
 *
 *   vplayer <records> <out> <copy>
 *     records: repeated [u32le size][u32le sleep ms before it][bytes]; size 0xffffffff (no bytes) calls
 *     gst_media_video_player_play(NULL, 0), 0xfffffffe gst_media_video_player_deinit(NULL, 0): the
 *     stock functions reject the null handle (return 1, nothing touched), so a preload's hooks of
 *     them run on the real stock call; 0xfffffffd copies /tmp/waa-aac/video to <copy>; 0xfffffffc only sleeps.
 * Prints "TEST ..." lines. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern void gst_init(int *argc, char ***argv);
extern void *gst_pipeline_new(const char *name);
extern void *gst_element_factory_make(const char *factory, const char *name);
extern unsigned long g_type_from_name(const char *name);
extern int gst_element_register(void *plugin, const char *name, unsigned rank, unsigned long type);
extern void g_object_set(void *object, const char *first, ...);
extern void gst_bin_add_many(void *bin, void *first, ...);
extern int gst_element_link(void *a, void *b);
extern int gst_element_set_state(void *element, int state);
extern void *gst_element_get_bus(void *element);
extern void *gst_bus_timed_pop_filtered(void *bus, uint64_t timeout, int types);
extern int gst_app_src_end_of_stream(void *appsrc);
extern int aap_plat_vplayer_process_data(void *h, const uint8_t *d, size_t n, uint32_t x, uint32_t ts_lo,
                                         uint32_t ts_hi);
extern int gst_media_video_player_play(void *p, int hi);
extern int gst_media_video_player_deinit(void *p, int hi);
extern void AAPVIDEO_NotifyEnable_svc(void);

int main(int argc, char **argv)
{
    if (argc < 4) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    gst_init(NULL, NULL);
    void *pipe = gst_pipeline_new("pipeline"), *src = gst_element_factory_make("appsrc", "source");
    if (!gst_element_factory_make("filesink", NULL) || /* loads the type */
        !gst_element_register(NULL, "mfw_v4lsink", 0, g_type_from_name("GstFileSink"))) {
        printf("TEST stand-in sink not registered\n");
        return 1;
    }
    void *sink = gst_element_factory_make("mfw_v4lsink", "sink");
    if (!pipe || !src || !sink) { printf("TEST elements missing\n"); return 1; }
    g_object_set(sink, "location", argv[2], NULL);
    gst_bin_add_many(pipe, src, sink, NULL);
    if (!gst_element_link(src, sink)) { printf("TEST link failed\n"); return 1; }
    gst_element_set_state(pipe, 4 /* PLAYING */);
    AAPVIDEO_NotifyEnable_svc();
    void *player[16] = {pipe, src};
    void *handle[2] = {player, (void *)1};
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 1;
    uint32_t head[2], n = 0, fails = 0;
    static uint8_t buf[262144];
    while (fread(head, 4, 2, f) == 2) {
        if (head[1]) usleep(head[1] * 1000);
        if (head[0] == 0xffffffffu) { printf("TEST play rc=%d\n", gst_media_video_player_play(NULL, 0)); continue; }
        if (head[0] == 0xfffffffeu) { printf("TEST deinit rc=%d\n", gst_media_video_player_deinit(NULL, 0)); continue; }
        if (head[0] == 0xfffffffcu) continue;
        if (head[0] == 0xfffffffdu) {
            FILE *in = fopen("/tmp/waa-aac/video", "rb"), *out = fopen(argv[3], "wb");
            size_t k = in ? fread(buf, 1, sizeof buf, in) : 0;
            if (out) { fwrite(buf, 1, k, out); fclose(out); }
            if (in) fclose(in);
            continue;
        }
        if (head[0] > sizeof buf || fread(buf, 1, head[0], f) != head[0]) break;
        int rc = aap_plat_vplayer_process_data(handle, buf, head[0], 0, n * 33333u, 0);
        memset(buf, 0x5a, head[0]); /* the caller's buffer is reused at once, as aap_service frees its work item */
        if (rc) fails++;
        n++;
    }
    fclose(f);
    printf("TEST pushed=%u failed=%u\n", n, fails);
    gst_app_src_end_of_stream(src);
    gst_bus_timed_pop_filtered(gst_element_get_bus(pipe), 10000000000ull, 1 /* EOS */);
    gst_element_set_state(pipe, 1 /* NULL */);
    printf("TEST stop\n");
    return 0;
}
