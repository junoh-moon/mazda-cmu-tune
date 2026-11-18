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

/* Expose OEM startup and async completion markers even with redirected logs. */
__attribute__((constructor)) static void line_buffer_logs(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
}
