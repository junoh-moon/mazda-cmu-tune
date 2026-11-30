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
 *   fixture <scenario>             stock arrivals, numbered decoded outputs and the real display sink pad
 * Prints "TEST made framedrop=<0|1> mask=<hex>", per lateness "TEST qos lateness_us=<l> sent=<0|1> pushed=<p>
 * dropped=<d> config=<calls> mode=<last mode|-1> at=<numbers of the dropped pictures, 1-based over the run>", "TEST end". */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../physical_clock.h"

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
extern int gst_pad_link_full(void *src, void *sink, int checks);
extern int gst_pad_send_event(void *pad, void *event);
extern void *gst_event_new_qos(double proportion, int64_t diff, uint64_t timestamp);
extern void *gst_buffer_new_and_alloc(unsigned size);
extern void gst_mini_object_unref(void *object);
extern int gst_mini_object_is_writable(void *object);
extern void g_object_get(void *object, const char *first, ...);
extern int gst_media_video_player_appsrc_push_buffer(void *, int, const uint8_t *, size_t, uint32_t, uint32_t);

extern int gst_media_video_player_play(void *, int);
extern int gst_media_video_player_stop(void *, int);
extern int gst_media_video_player_deinit(void *, int);
extern void *gst_pipeline_new(const char *);
extern void *g_main_loop_new(void *, int);
extern void *gst_event_new_flush_start(void);
extern void *gst_event_new_flush_stop(void);
extern void *gst_event_new_tag(void *);
extern void *gst_tag_list_new(void);
extern void gst_pad_set_event_function(void *, int (*)(void *, void *));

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

typedef int (*output_fn)(void *, void **, void *);
static unsigned flow_errors;
static void *pool[128]; /* Keep the decoder's own reference until all downstream paths have returned it. */
static pthread_mutex_t display_mx = PTHREAD_MUTEX_INITIALIZER;
struct display { unsigned count, latest; long long at, cpu, device_us; };
static struct display panel;
/* Only the tail driver's thread updates this while issuing a measured burst. */
static int timed_drive;
static long long handover_us;
static struct display displayed(void)
{
    pthread_mutex_lock(&display_mx);
    struct display state = panel;
    pthread_mutex_unlock(&display_mx);
    return state;
}
static unsigned busy_buffers(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < sizeof pool / sizeof *pool; i++)
        if (pool[i] && !gst_mini_object_is_writable(pool[i])) n++;
    return n;
}
static long long clock_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

/* Count admissions to the real sink pad and read the picture number at chain entry. */
static int display_slot(void *pad, void *buf)
{
    long long begin = physical_clock_us(CLOCK_MONOTONIC);
    uint8_t *data;
    memcpy(&data, (const char *)buf + 0x10, sizeof data); /* pinned ARM GstBuffer.data, stock player 0x429c */
    (void)pad;
    unsigned latest = *data;
    long long accepted = clock_ms();
    long long cpu = physical_cpu_us();
    pthread_mutex_lock(&display_mx);
    panel.latest = latest;
    panel.count++;
    panel.at = accepted;
    panel.cpu = cpu;
    gst_mini_object_unref(buf);
    long long elapsed = physical_clock_us(CLOCK_MONOTONIC) - begin;
    if (elapsed > panel.device_us) panel.device_us = elapsed;
    pthread_mutex_unlock(&display_mx);
    return 0;
}

static void decoded(output_fn output, void *dec, uint8_t number)
{
    void *buf = gst_buffer_new_and_alloc(32);
    uint8_t *data;
    memcpy(&data, (const char *)buf + 0x10, sizeof data);
    *data = number;
    picture++;
    long long offer = timed_drive ? physical_clock_us(CLOCK_MONOTONIC) : 0;
    if (output(dec, &buf, NULL)) flow_errors++;
    if (timed_drive) handover_us += physical_clock_us(CLOCK_MONOTONIC) - offer;
    /* The decoder uses this predicate on each older frame pool slot at 0x4904,
     * before passing its frame to VPU_DecOutFrameDisplayed at 0x493c. */
    pool[number] = buf;
}

static int arrive(void *player)
{
    const uint8_t slice[] = {0, 0, 0, 1, 0x41, 0x9a, 0x38, 0x13, 0xea};
    long long offer = timed_drive ? physical_clock_us(CLOCK_MONOTONIC) : 0;
    int rc = gst_media_video_player_appsrc_push_buffer(player, 0, slice, sizeof slice, 0, 0);
    if (timed_drive) handover_us += physical_clock_us(CLOCK_MONOTONIC) - offer;
    return rc;
}

static int wait_state(const char *field)
{
    char line[4096], identity[48];
    snprintf(identity, sizeof identity, " pid=%d ", getpid());
    /* No input, output, play or deinit during this wait. Only the preload's
     * publisher can make its first failure visible while the real pad is silent. */
    for (unsigned i = 0; i < 200; i++) {
        FILE *state = fopen("/tmp/waa-aac/video", "r");
        if (state) {
            int read_line = fgets(line, sizeof line, state) != NULL;
            fclose(state);
            if (read_line && strstr(line, identity)) {
                char *lag = strstr(line, " lat=");
                if (field && strstr(line, field)) {
                    if (!strcmp(field, " ended=1 ") && lag) {
                        lag += 5;
                        lag[strcspn(lag, " \n")] = 0;
                        printf("\nTEST ended lat=%s\n", lag);
                    }
                    return 1;
                }
                if (!field && lag) {
                    lag += 5;
                    lag[strcspn(lag, " \n")] = 0;
                    if (strchr(lag, '!')) {
                        printf("\nTEST lat_at_silence=%s\n", lag);
                        return 1;
                    }
                }
            }
        }
        usleep(10000);
    }
    return 0;
}

/* The serialized tag's stock send_event owns the recursive pad stream lock.
 * While its handler runs, a timeout can request delivery but cannot enter this
 * pad. A recursive decoder callback or lifecycle edge can win the race first. */
static struct {
    output_fn output;
    void *dec, *player, *marker;
    const char *action;
    int held, wait_for_timer, timed, edge_ok;
} edge;

static int event(void *pad, void *ev)
{
    if (ev == edge.marker) {
        decoded(edge.output, edge.dec, 61);
        edge.held = !gst_mini_object_is_writable(pool[61]) && busy_buffers() == 1;
        if (edge.wait_for_timer) edge.timed = wait_state(NULL);
        if (!strcmp(edge.action, "published")) {
            edge.edge_ok = displayed().latest == 60; /* the timeout publication preceded the hand-off */
        } else if (!strcmp(edge.action, "successor")) {
            decoded(edge.output, edge.dec, 62);
            edge.edge_ok = displayed().latest == 62;
        } else if (!strcmp(edge.action, "flush")) {
            edge.edge_ok = gst_pad_send_event(pad, gst_event_new_flush_start()) &&
                           gst_pad_send_event(pad, gst_event_new_flush_stop());
        } else if (!strcmp(edge.action, "stop")) {
            edge.edge_ok = !gst_media_video_player_stop(edge.player, 0);
        } else {
            edge.edge_ok = !gst_media_video_player_deinit(edge.player, 0);
        }
        /* Still inside the stream lock. No old pool reference may be left
         * waiting behind the newer output or behind a completed teardown. */
        if (strcmp(edge.action, "published"))
            edge.edge_ok &= gst_mini_object_is_writable(pool[61]);
    }
    gst_mini_object_unref(ev);
    return 1;
}

/* Run the failing input and its decoded successor under the serialized tag's
 * stream lock. The stock failure can take longer than the timer on a busy CPU.
 * In C, picture 70 must reach the pad before the worker can replay picture 69. */
static int interrupted_event(void *pad, void *ev)
{
    (void)pad;
    if (ev == edge.marker) {
        decoded(edge.output, edge.dec, 69);
        edge.held = !gst_mini_object_is_writable(pool[69]) && busy_buffers() == 1;
        edge.edge_ok = arrive(NULL) != 0;
        decoded(edge.output, edge.dec, 70);
        edge.edge_ok &= displayed().latest == 70 && gst_mini_object_is_writable(pool[69]);
    }
    gst_mini_object_unref(ev);
    return 1;
}

static void last_picture(output_fn output, void *dec, void *pad, void *player, const char *scenario)
{
    unsigned bad_push = 0, held = 0, returned = 0;
    int tail = !strcmp(scenario, "tail");
    timed_drive = tail;
    handover_us = 0;
    long long first_driver_start = tail ? physical_clock_us(CLOCK_MONOTONIC) : 0;
    long long first_input_start = tail ? clock_ms() : 0;
    long long first_input_start_cpu = tail ? physical_cpu_us() : 0;
    for (unsigned i = 0; i < 4; i++) bad_push += arrive(player) != 0;
    if (tail) {
        long long start = clock_ms(), start_cpu = physical_cpu_us();
        long long first_input = start - first_input_start;
        long long first_input_cpu = start_cpu - first_input_start_cpu;
        long long decode_gap = 0, decode_cpu = 0;
        long long returned_at = start, returned_cpu = start_cpu;
        for (unsigned i = 61; i <= 63; i++) {
            long long gap = clock_ms() - returned_at;
            if (i > 61) {
                long long cpu = physical_cpu_us() - returned_cpu;
                if (gap * 1000 - cpu > decode_gap * 1000 - decode_cpu) {
                    decode_gap = gap;
                    decode_cpu = cpu;
                }
            }
            decoded(output, dec, i);
            returned_at = clock_ms();
            returned_cpu = physical_cpu_us();
            if (!gst_mini_object_is_writable(pool[i]) && busy_buffers() == 1) held++;
        }
        struct display before_timeout = displayed();
        long long first_driver = physical_clock_us(CLOCK_MONOTONIC) - first_driver_start - handover_us;
        timed_drive = 0;
        /* Three decoded pictures for four accepted messages. No fourth picture
         * or further input ever arrives. Only timeout delivery can show 63. */
        int published = wait_state(" out=61 ");
        while (busy_buffers() && clock_ms() - start < 2000) usleep(1000);
        struct display after = displayed();
        long long tail_wall = (after.count > 60 ? after.at : clock_ms()) - start;
        long long tail_cpu = (after.count > 60 ? after.cpu : physical_cpu_us()) - start_cpu;
        /* Only three pictures so far. An idle screen may outlast the recovery
         * interval. Complete the old queue, then exercise catch-up again. */
        usleep(125000);
        decoded(output, dec, 64);
        pthread_mutex_lock(&display_mx);
        unsigned before = panel.count;
        panel.device_us = 0;
        pthread_mutex_unlock(&display_mx);
        timed_drive = 1;
        handover_us = 0;
        long long next_driver_start = physical_clock_us(CLOCK_MONOTONIC);
        long long next_start = clock_ms(), next_start_cpu = physical_cpu_us();
        for (unsigned i = 0; i < 4; i++) bad_push += arrive(player) != 0;
        for (unsigned i = 65; i <= 68; i++) decoded(output, dec, i);
        struct display successor = displayed();
        long long next_driver = physical_clock_us(CLOCK_MONOTONIC) - next_driver_start - handover_us;
        timed_drive = 0;
        int shown = successor.count > before;
        long long next_wall = (shown ? successor.at : clock_ms()) - next_start;
        long long next_cpu = (shown ? successor.cpu : physical_cpu_us()) - next_start_cpu;
        printf("\nTEST tail held=%u before=%u count=%u newest=%u busy=%u badpush=%u published=%d next=%u"
               " next_newest=%u first_input_ms=%lld first_decode_ms=%lld"
               " first_input_cpu_us=%lld first_decode_cpu_us=%lld"
               " tail_wall_ms=%lld tail_cpu_us=%lld next_wall_ms=%lld next_cpu_us=%lld"
               " first_driver_us=%lld tail_device_us=%lld next_driver_us=%lld next_device_us=%lld\n",
               held, before_timeout.latest, after.count - 60, after.latest, busy_buffers(), bad_push, published,
               successor.count - before, successor.latest, first_input, decode_gap,
               first_input_cpu, decode_cpu, tail_wall, tail_cpu, next_wall, next_cpu,
               first_driver, after.device_us, next_driver, successor.device_us);
    } else {
        edge.output = output;
        edge.dec = dec;
        edge.player = player;
        edge.wait_for_timer = strncmp(scenario, "held-", 5) != 0;
        edge.action = edge.wait_for_timer ? scenario : scenario + 5;
        gst_pad_set_event_function(pad, event);
        edge.marker = gst_event_new_tag(gst_tag_list_new());
        int sent = gst_pad_send_event(pad, edge.marker);
        for (unsigned i = 0; i < 200; i++) {
            if (!busy_buffers()) { returned = 1; break; }
            usleep(1000);
        }
        struct display after = displayed();
        if (!strcmp(scenario, "published")) edge.edge_ok &= wait_state(" out=61 ");
        printf("\nTEST %s sent=%d held=%d timed=%d edge=%d count=%u newest=%u returned=%u badpush=%u\n",
               scenario, sent, edge.held, edge.timed, edge.edge_ok, after.count - 60, after.latest, returned, bad_push);
    }
}

/* Boot 85 had two excess inputs per Play. Supply synthetic Annex B parameter
 * sets through the stock push, then call the stock output step only for pictures.
 * The real VPU and display hardware are absent (see file header). */
static int player_start(output_fn output, void *dec, void *player)
{
    const uint8_t sps[] = {0, 0, 0, 1, 0x67, 0x42, 0, 0x1e, 0xf4, 0xf2};
    const uint8_t pps[] = {0, 0, 1, 0x68, 0xce, 0x3c, 0x80};
    /* One picture push. Annex B trailing zeros put its IDR past byte 64. */
    const uint8_t first_picture[] = {
        0, 0, 0, 1, 0x67, 0x42, 0, 0x1e, 0xf4, 0xf2,
        0, 0, 1, 0x68, 0xce, 0x3c, 0x80,
        [80] = 1, 0x65, 0xac, 0x80
    };
    if (gst_media_video_player_play(player, 0) ||
        gst_media_video_player_appsrc_push_buffer(player, 0, sps, sizeof sps, 0, 0)) return 1;
    usleep(33000);
    if (gst_media_video_player_appsrc_push_buffer(player, 0, pps, sizeof pps, 0, 0)) return 1;
    long long bound = 0;
    for (unsigned i = 1; i <= 13; i++) {
        usleep(33000);
        long long begin = clock_ms();
        if (i == 1) {
            if (gst_media_video_player_appsrc_push_buffer(player, 0, first_picture, sizeof first_picture, 0, 0)) return 1;
        } else if (arrive(player)) return 1;
        decoded(output, dec, i);
        long long elapsed = clock_ms() - begin;
        if (elapsed > bound) bound = elapsed;
    }
    unsigned before = displayed().count;
    for (unsigned i = 0; i < 4; i++) if (arrive(player)) return 1;
    for (unsigned i = 14; i <= 17; i++) decoded(output, dec, i);
    struct display after = displayed();
    if (gst_media_video_player_deinit(player, 0) || !wait_state(" ended=1 ")) return 1;
    printf("TEST start steady=%u bound_ms=%lld burst=%u newest=%u busy=%u flow=%u\n",
           before, bound, after.count - before, after.latest, busy_buffers(), flow_errors);
    puts("TEST end");
    return 0;
}

static int catchup(output_fn output, void *dec, void *src, const char *scenario)
{
    if (!gst_plugin_load_file("/usr/lib/gstreamer-0.10/libmfw_gst_v4lsink.so", NULL) ||
        !gst_plugin_load_file("/usr/lib/gstreamer-0.10/libgstapp.so", NULL)) return 1;
    void *sink = gst_element_factory_make("mfw_v4lsink", "display");
    void *app = gst_element_factory_make("appsrc", "input");
    if (!sink || !app) return 1;
    void *pad = gst_element_get_static_pad(sink, "sink");
    if (!pad) return 1;
    gst_pad_set_chain_function(pad, display_slot);
    if (gst_pad_link_full(src, pad, 0) || !gst_pad_set_active(pad, 1) || !gst_pad_set_active(src, 1)) return 1;
    /* The stock player reads its appsrc at +4. Stop sets the pipeline (+0) NULL
     * if a main loop (+0x1c) exists. Deinit frees its record at 0x535c. */
    void **player = calloc(1, 0x68);
    if (!player) return 1;
    player[0] = gst_pipeline_new("stock-stop");
    player[1] = app;
    if (!strcmp(scenario, "start")) return player_start(output, dec, player);
    if (!strcmp(scenario, "stop") || !strcmp(scenario, "held-stop")) player[7] = g_main_loop_new(NULL, 0);
    unsigned bad_push = 0;
    for (unsigned i = 1; i <= 60; i++) {
        bad_push += arrive(player) != 0;
        decoded(output, dec, i);
        usleep(16667);
    }
    int watchdog = !strcmp(scenario, "watchdog");
    if (!watchdog && strcmp(scenario, "catchup")) {
        last_picture(output, dec, pad, player, scenario);
        puts("TEST end");
        return 0;
    }
    unsigned even = displayed().count, first = 0, newest = 0, interrupted = 0, fallback = 0;
    int disabled = 0;
    /* One healthy bunch, one interrupted after the first stale decoded picture,
     * then one more to establish the rest of the session runs normally. */
    for (unsigned batch = 0; batch < 3; batch++) {
        unsigned before = displayed().count;
        for (unsigned i = 1; i <= 8; i++) bad_push += arrive(player) != 0;
        unsigned next = 1;
        if (batch == 1 && !watchdog) {
            edge.output = output;
            edge.dec = dec;
            edge.marker = gst_event_new_tag(gst_tag_list_new());
            gst_pad_set_event_function(pad, interrupted_event);
            bad_push += !gst_pad_send_event(pad, edge.marker) || !edge.held || !edge.edge_ok;
            next = 3;
        } else if (batch == 1) {
            /* The previous newest reached the sink. Inputs now wait with no
             * decoded callback and no held picture. Only the 100 ms watchdog
             * can publish this fallback. */
            disabled = wait_state(" fallback=t ");
        }
        for (unsigned i = next; i <= 8; i++)
            decoded(output, dec, 60 + batch * 8 + i);
        struct display after = displayed();
        if (!batch) first = after.count - before, newest = after.latest;
        else if (batch == 1) interrupted = after.count - before;
        else fallback = after.count - before;
    }
    printf("\nTEST %s even=%u burst=%u newest=%u interrupted=%u fallback=%u flow=%u busy=%u badpush=%u silent_record=%d\n",
           watchdog ? "watchdog" : "catchup", even, first, newest, interrupted, fallback, flow_errors, busy_buffers(),
           bad_push, disabled);
    puts("TEST end");
    return 0;
}

static int fixture_main(int argc, char **argv)
{
    if (argc < 2) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    unsigned n = (unsigned)atoi(argv[1]);
    gst_init(NULL, NULL);
    if (!gst_plugin_load_file(PLUGIN, NULL)) { printf("TEST plugin not loaded\n"); return 1; }
    void *h = dlopen(PLUGIN, RTLD_LAZY | RTLD_NOLOAD);
    void *type_fn = h ? dlsym(h, "gst_vpudec_get_type") : NULL;
    Dl_info info;
    if (!type_fn || !dladdr(type_fn, &info)) { printf("TEST plugin not mapped\n"); return 1; }
    output_fn output = (output_fn)((char *)info.dli_fbase + OUTPUT_AT);
    void *dec = gst_element_factory_make("vpudec", "dec");
    if (!dec) { printf("TEST no vpudec\n"); return 1; }
    int framedrop = -1;
    unsigned mask = 0;
    g_object_get(dec, "framedrop", &framedrop, "framedrop-level-mask", &mask, NULL);
    printf("TEST made framedrop=%d mask=%#x\n", framedrop, mask);
    void *src = gst_element_get_static_pad(dec, "src");
    if (!n) {
        int rc = src ? catchup(output, dec, src, argv[1]) : 1;
        for (unsigned i = 0; i < sizeof pool / sizeof *pool; i++)
            if (pool[i]) gst_mini_object_unref(pool[i]);
        return rc;
    }
    void *in = gst_pad_new_from_template(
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

#ifdef IN_RECEIVER
/* The pinned receiver enables the input observer from a preload constructor.
 * Exercise its real initialization order before starting hardware services. */
__attribute__((constructor)) static void receiver_scenario(void)
{
    char *args[] = {"fixture", getenv("VPUDEC_SCENARIO"), NULL};
    int rc = fixture_main(2, args);
    fflush(stdout);
    _exit(rc);
}
#else
int main(int argc, char **argv)
{
    return fixture_main(argc, argv);
}
#endif
