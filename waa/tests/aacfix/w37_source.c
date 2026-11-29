/* W37 needs an independently identifiable source frame. Keep the tone on
 * the left and set the least significant bit of every right-channel sample.
 * Only the stock sink can then supply completely zero stereo frames. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

void *gst_app_sink_pull_buffer(void *sink)
{
    typedef void *(*buffer_fn)(void *);
    static buffer_fn pull, writable;
    if (!pull) {
        pull = (buffer_fn)dlsym(RTLD_NEXT, "gst_app_sink_pull_buffer");
        writable = (buffer_fn)dlsym(RTLD_DEFAULT, "gst_mini_object_make_writable");
        if (!pull || !writable) abort();
        fprintf(stderr, "TEST W37 marked source PCM\n");
    }
    void *buf = pull(sink);
    if (!buf) return NULL;
    buf = writable(buf);
    /* GstBuffer 0.10 ARM layout, also read in aacfix.c own_buffer. */
    unsigned char *data = *(unsigned char **)((char *)buf + 0x10);
    unsigned size = *(unsigned *)((char *)buf + 0x14);
    if (size % 4) abort();
    for (unsigned i = 2; i < size; i += 4) data[i] |= 1;
    return buf;
}
