/* Test only. Both children use the same two real, host-owned IPC_PRIVATE queues.
 * Guest code still serializes, sends, receives, dispatches and blocks normally. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/msg.h>

int msgget(key_t key, int flags)
{
    (void)flags;
    unsigned project = (uint32_t)key >> 24;
    const char *value = NULL;
    if (project == 100)
        value = getenv("WAA_REQUEST_Q");
    if (project == (300 & 255))
        value = getenv("WAA_EVENT_Q");
    if (!value) {
        errno = EINVAL;
        return -1;
    }
    return atoi(value);
}

/* The host creates empty queues with mode 0600 and removes them after both
 * processes exit. The OEM startup reset and privileged capacity change are
 * unnecessary here. Fail on unexpected operations. */
int msgctl(int id, int command, struct msqid_ds *settings)
{
    (void)settings;
    if (id >= 0 && (command == IPC_SET || command == IPC_RMID))
        return 0;
    errno = EINVAL;
    return -1;
}

#ifndef WAA_REAL_PLAYER
/* No media streams are opened. Each audio sink gets the empty ARM platform
 * player record that the real deinit can dispose of (both pipelines NULL). */
int aap_plat_aplayer_init(void **handle, const void *config, void *callback, void *user)
{
    (void)config;
    (void)callback;
    (void)user;
    *handle = calloc(1, 24);
    return *handle == NULL;
}

int aap_plat_aplayer_stop(void *handle)
{
    return handle ? 0 : -1;
}
#else
/* The REAL platform audio player runs (-DWAA_REAL_PLAYER: the media cases, media.py). Only its D-Bus link to the CMU audio manager is
 * replaced: the connection succeeds, and the audio manager's AudioActive(stream, 1) follows each play request
 * 150 ms later on its own thread, as the car's rows show it (the phone's Start, the play request, the
 * audio manager's activation about 0.6 s later: cmu-20261123-f7c4 OEM 13342..13775). This definition of
 * gst_media_audio_player_play is preloaded AFTER the AAC adapter, so the adapter's hook runs first. */
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
int AAPAUDIO_dbus_init_connection(void) { return 0; }
int AAPAUDIO_object_register(void) { return 0; }
typedef int (*play_fn)(void *, int, int, int);
static void *activate(void *arg)
{
    usleep(150000);
    void *h = dlopen("libaap_adplayer.so", RTLD_NOW | RTLD_NOLOAD);
    void (*active)(unsigned, int) = h ? (void (*)(unsigned, int))dlsym(h, "AudioActive") : 0;
    unsigned stream = (unsigned)(uintptr_t)arg;
    printf("HARNESS AudioActive(%#x, 1)\n", stream);
    if (active) active(stream, 1);
    return 0;
}
int gst_media_audio_player_play(void *p, int hi, int a, int b)
{
    void *h = dlopen("libaap_adplayer.so", RTLD_NOW | RTLD_NOLOAD);
    play_fn next = h ? (play_fn)dlsym(h, "gst_media_audio_player_play") : 0;
    int r = next ? next(p, hi, a, b) : -1;
    const uint32_t *cfg = p ? *(const uint32_t *const *)((const char *)p + 0x6c) : 0;
    printf("HARNESS play player=%p rc=%d stream=%#x\n", p, r, cfg ? cfg[4] : 0);
    pthread_t t;
    if (!r && cfg && !pthread_create(&t, 0, activate, (void *)(uintptr_t)cfg[4])) pthread_detach(t);
    return r;
}
#endif

/* Expose OEM startup and async completion markers even with redirected logs. */
__attribute__((constructor)) static void line_buffer_logs(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
}
