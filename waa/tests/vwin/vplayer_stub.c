/* Test only: stand-ins for the platform video player (libaap_vdplayer.so) so the stock aap_service's
 * video path runs without a VPU. Interposed by LD_PRELOAD in front of the real library. The argument
 * lists are the stock aap_service's own calls (AAPVideoPlayer, NA 74.00.324A): init(&handle, callback,
 * user, config) stores the handle through its first argument and returns 0 on success (0x4c244..0x4c254);
 * process_data(handle, data, size, u64 timestamp) returns 0 when the frame is taken (0x4c554: the
 * stock VideoDataWorkItem::run acknowledges the frame only then, 0x41ab4..0x41bac); play, stop,
 * deinit take the handle; update_info(handle, info, size).
 * Every call prints one line ("vplayer <call> ...") that the gate counts: a stock change that stops
 * calling a stand-in fails the gate instead of passing silently. */
#include <stdint.h>
#include <stdio.h>

#define HANDLE 0x5eed

int aap_plat_vplayer_init(unsigned *handle, void *callback, void *user, const void *config)
{
    (void)callback;
    (void)user;
    (void)config;
    *handle = HANDLE;
    printf("vplayer init\n");
    fflush(stdout);
    return 0;
}

int aap_plat_vplayer_process_data(unsigned handle, const uint8_t *data, unsigned size, uint64_t ts)
{
    (void)ts;
    /* Receiver gate compares each small startup payload after its stock Ack. */
    char hex[2 * 64 + 1] = "";
    if (data && size <= 64)
        for (unsigned i = 0; i < size; i++) sprintf(hex + 2 * i, "%02x", data[i]);
    printf("vplayer push handle=%#x size=%u first=%02x data=%s\n",
           handle, size, data && size ? data[0] : 0, hex);
    fflush(stdout);
    return handle == HANDLE ? 0 : -1;
}

static int call(const char *what, unsigned handle)
{
    printf("vplayer %s handle=%#x\n", what, handle);
    fflush(stdout);
    return handle == HANDLE ? 0 : -1;
}

int aap_plat_vplayer_play(unsigned handle) { return call("play", handle); }
int aap_plat_vplayer_stop(unsigned handle) { return call("stop", handle); }
int aap_plat_vplayer_deinit(unsigned handle) { return call("deinit", handle); }

int aap_plat_vplayer_update_info(unsigned handle, const void *info, unsigned size)
{
    (void)info;
    (void)size;
    return call("update_info", handle);
}
