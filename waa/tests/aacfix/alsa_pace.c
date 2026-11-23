/* Test only (aacfix gate, receiver gate): makes the ALSA null/file stand-in consume audio in real time (48 kHz), like a
 * real device, so the decoded stream is not drowned in underrun silence. With WAA_CAPTURE set, every write to the
 * media device (androidautoMainAudio) is also APPENDED to that file: the ALSA file plugin starts its file again at
 * each open of the device, so it keeps only the last player's audio (a pause, a switch) */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
typedef long (*wfn)(void *, const void *, unsigned long);
typedef const char *(*nfn)(void *);
typedef long (*bfn)(void *, long);
long snd_pcm_writei(void *pcm, const void *buf, unsigned long frames)
{
    static wfn next;
    static nfn name;
    static bfn bytes;
    static int fd = -2;
    if (!next) next = (wfn)dlsym(RTLD_NEXT, "snd_pcm_writei");
    if (!next) { void *h = dlopen("libasound.so.2", RTLD_NOW | RTLD_NOLOAD); if (h) next = (wfn)dlsym(h, "snd_pcm_writei"); }
    if (!next) return -1;
    if (fd == -2) {
        const char *c = getenv("WAA_CAPTURE");
        fd = c && *c ? open(c, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;
        name = (nfn)dlsym(RTLD_DEFAULT, "snd_pcm_name");
        bytes = (bfn)dlsym(RTLD_DEFAULT, "snd_pcm_frames_to_bytes");
    }
    struct timespec t = {(time_t)(frames / 48000), (long)(frames % 48000) * 20833L};
    nanosleep(&t, 0);
    long r = next(pcm, buf, frames);
    if (fd >= 0 && r > 0 && name && bytes && buf) {
        const char *nm = name(pcm);
        long b = bytes(pcm, r);
        if (nm && !strcmp(nm, "androidautoMainAudio") && b > 0 && write(fd, buf, (size_t)b) < 0) { /* best effort */ }
    }
    return r;
}
