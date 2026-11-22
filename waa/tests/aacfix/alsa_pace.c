/* Test only (aacfix gate): makes the ALSA null/file stand-in consume audio in real time (48 kHz), like a
 * real device, so the decoded stream is not drowned in underrun silence. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <time.h>
typedef long (*wfn)(void *, const void *, unsigned long);
long snd_pcm_writei(void *pcm, const void *buf, unsigned long frames)
{
    static wfn next;
    if (!next) next = (wfn)dlsym(RTLD_NEXT, "snd_pcm_writei");
    if (!next) { void *h = dlopen("libasound.so.2", RTLD_NOW | RTLD_NOLOAD); if (h) next = (wfn)dlsym(h, "snd_pcm_writei"); }
    if (!next) return -1;
    struct timespec t = {(time_t)(frames / 48000), (long)(frames % 48000) * 20833L};
    nanosleep(&t, 0);
    return next(pcm, buf, frames);
}
