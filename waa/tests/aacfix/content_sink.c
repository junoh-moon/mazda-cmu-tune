/* For decoder-content cases only. Keep the real decoder and ALSA sink.
 * A late emulated playback clock may discard good PCM before it is scored. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *gst_element_factory_make(const char *factory, const char *name)
{
    typedef void *(*make_fn)(const char *, const char *);
    make_fn make = (make_fn)dlsym(RTLD_NEXT, "gst_element_factory_make");
    void *element = make(factory, name);
    if (element && !strcmp(factory, "alsasink")) {
        void (*set)(void *, const char *, ...) = dlsym(RTLD_DEFAULT, "g_object_set");
        int sync = 1;
        void (*get)(void *, const char *, ...) = dlsym(RTLD_DEFAULT, "g_object_get");
        set(element, "sync", getenv("WAA_SYNC_PROBE") != NULL, NULL);
        get(element, "sync", &sync, NULL);
        fprintf(stderr, "TEST content alsasink sync=%d\n", sync);
    }
    return element;
}
