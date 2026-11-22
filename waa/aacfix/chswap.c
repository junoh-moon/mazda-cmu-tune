/* chswap: the AAC media sink listed first by the stock aap_service (NA 74.00.324A only), part of
 * libwaa-aacfix.so. Contract: README.md "AAC first".
 *
 * In an aac-mode start the receiver's media codec list is [PCM_48KHZ_2, AAC_LC_48KHZ_2] and
 * CCAudioSink::cc_audiosink_init (0x45b14) registers one media sink per entry on a channel fixed by its codec:
 *   0x46238  e3a0600f  mov r6,#15   AAC_LC_48KHZ_2 (6)  -> channel 15
 *   0x4623c  eafffe83  b 0x45c50
 *   0x46240  e3a06004  mov r6,#4    PCM_48KHZ_2 (0x12)  -> channel 4
 *   0x46244  eafffe81  b 0x45c50
 * (r6 becomes the endpoint's service id, AudioSink + 0xc). The ServiceDiscoveryResponse lists the services by
 * channel id, so the stock order is PCM (4) before AAC (15). Exchanging the two immediates lists the AAC sink
 * first (channel 4) and the PCM sink on 15; everything else of both sinks (stream type MEDIA, 48 kHz/16/2, the
 * players) is unchanged. The guidance sink (channel 5, from 0x45c4c) is not touched.
 *
 * waa_chswap() is called once per process by aacfix's fopen hook, when aap_service opens the installer's derived
 * attribute file and the slot repair is armed: the parse (create session) comes long before any session builds
 * its sinks (the owner's car: 49.1 s and 75.8 s), so no thread runs cc_audiosink_init meanwhile.
 *   1. not /usr/bin/aap_service -> "skip why=exe", 0;
 *   2. the executable must be the pinned build mapped where it was linked (its first PT_LOAD at 0x8000, R+X,
 *      file size 0x1e3668, load bias 0, ET_EXEC, entry 0x16d10) and the words of FP exactly (the media codec
 *      branch and both channel assignments) -> else "mismatch", 0;
 *   3. mprotect of the page to RWX, the two aligned 32-bit stores, back to R+X, __clear_cache -> "aac-first", 1;
 *      a failed mprotect -> "error why=mprotect", 0, nothing changed; a failed restore -> the stock words are
 *      written back, "error why=restore", 0.
 * State: /tmp/waa-aac/chswap, one line "<state> [why=<..>] pid=<pid>", replaced by rename. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef WAA_AAC_DIR
#define WAA_AAC_DIR "/tmp/waa-aac"
#endif
#define EXE "/usr/bin/aap_service"
enum { WAA_PATCHED, WAA_PATCH_PAGE, WAA_PATCH_MPROTECT, WAA_PATCH_RESTORE }; /* waa_patch; the same in vwin.c */
#define AAC_AT 0x46238u
#define PCM_AT 0x46240u
/* the media codec branch (0x461fc..0x4620b) and the two channel assignments (0x46238..0x46247) */
static const struct { uint32_t at, w[4]; } FP[2] = {
    {0x461fcu, {0xe35c0006,   /* cmp ip,#6     AAC_LC_48KHZ_2 */
                0x0a00000c,   /* beq 0x46238 */
                0xe35c0012,   /* cmp ip,#18    PCM_48KHZ_2 */
                0x0a00000c}}, /* beq 0x46240 */
    {AAC_AT, {0xe3a0600f,     /* mov r6,#15    AAC -> channel 15 */
              0xeafffe83,     /* b 0x45c50 */
              0xe3a06004,     /* mov r6,#4     PCM -> channel 4 */
              0xeafffe81}},   /* b 0x45c50 */
};

/* under aacfix's g_mx on a stock thread: cancellation is off for the write (Fable F5, see aacfix.c publish_locked) */
static void chswap_publish(const char *line)
{
    struct stat st;
    char b[96];
    int c;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &c);
    if (mkdir(WAA_AAC_DIR, 0700) && errno != EEXIST) goto out;
    if (lstat(WAA_AAC_DIR, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) goto out;
    int n = snprintf(b, sizeof b, "%s pid=%d\n", line, (int)getpid());
    int fd = open(WAA_AAC_DIR "/chswap.tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) goto out;
    int ok = write(fd, b, (size_t)n) == n;
    close(fd);
    if (!ok || rename(WAA_AAC_DIR "/chswap.tmp", WAA_AAC_DIR "/chswap")) unlink(WAA_AAC_DIR "/chswap.tmp");
out:
    pthread_setcancelstate(c, 0);
}

/* ---- shared with vwin.c (hidden: -fvisibility=hidden): the pinned build and the patch of its code ---------- */
/* 1 when this process is /usr/bin/aap_service (/proc/self/exe) */
int waa_aap_exe(void)
{
    char p[sizeof EXE + 1];
    ssize_t n = readlink("/proc/self/exe", p, sizeof p);
    return n == (ssize_t)strlen(EXE) && !memcmp(p, EXE, (size_t)n);
}

/* dl_iterate_phdr lists the main program first: its first PT_LOAD is the pinned text mapping */
static int first_object(struct dl_phdr_info *i, size_t size, void *ok)
{
    (void)size;
    for (int k = 0; k < i->dlpi_phnum; k++) {
        const ElfW(Phdr) *h = &i->dlpi_phdr[k];
        if (h->p_type != PT_LOAD) continue;
        *(int *)ok = i->dlpi_addr == 0 && h->p_vaddr == 0x8000 && h->p_offset == 0 && h->p_filesz == 0x1e3668 &&
                     (h->p_flags & (PF_R | PF_W | PF_X)) == (PF_R | PF_X);
        break;
    }
    return 1; /* the first object only */
}

/* 1 when the main program is the pinned aap_service text mapped where it was linked: its first PT_LOAD at 0x8000,
 * R+X, file size 0x1e3668, load bias 0, and its ELF header ET_EXEC with the entry 0x16d10 (README.md "Video window").
 * The caller then compares its own fingerprint words. */
int waa_pinned_text(void)
{
    int same = 0;
    dl_iterate_phdr(first_object, &same);
    const ElfW(Ehdr) *eh = (const ElfW(Ehdr) *)0x8000;
    return same && eh->e_type == ET_EXEC && eh->e_entry == 0x16d10; /* only read once the mapping is known */
}

/* The n aligned 32-bit words at[i] (all in one page) become now[i]: mprotect of the page to RWX, the stores, back
 * to R+X, __clear_cache over the words. WAA_PATCH_PAGE: not one page, nothing done; WAA_PATCH_MPROTECT: nothing
 * changed; WAA_PATCH_RESTORE: R+X refused, the words old[i] written back (the page stays writable). */
int waa_patch(const uintptr_t *at, const uint32_t *now, const uint32_t *old, unsigned n)
{
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t page = at[0] & ~(uintptr_t)(pg - 1), lo = at[0], hi = at[0];
    for (unsigned i = 0; i < n; i++) {
        if ((at[i] & ~(uintptr_t)(pg - 1)) != page) return WAA_PATCH_PAGE;
        if (at[i] < lo) lo = at[i];
        if (at[i] > hi) hi = at[i];
    }
    if (mprotect((void *)page, (size_t)pg, PROT_READ | PROT_WRITE | PROT_EXEC)) return WAA_PATCH_MPROTECT;
    for (unsigned i = 0; i < n; i++) *(volatile uint32_t *)at[i] = now[i];
    int r = WAA_PATCHED;
    if (mprotect((void *)page, (size_t)pg, PROT_READ | PROT_EXEC)) {
        for (unsigned i = 0; i < n; i++) *(volatile uint32_t *)at[i] = old[i]; /* still writable */
        r = WAA_PATCH_RESTORE;
    }
    __builtin___clear_cache((char *)lo, (char *)hi + 4);
    return r;
}

int waa_chswap(void)
{
    int e = errno, done = 0;
    if (!waa_aap_exe()) {
        chswap_publish("skip why=exe");
        goto out;
    }
    int same = waa_pinned_text();
    for (unsigned r = 0; same && r < 2; r++)
        for (unsigned k = 0; same && k < 4; k++) same = ((const volatile uint32_t *)(uintptr_t)FP[r].at)[k] == FP[r].w[k];
    if (!same) {
        chswap_publish("mismatch");
        goto out;
    }
    static const uintptr_t at[2] = {AAC_AT, PCM_AT};
    static const uint32_t now[2] = {0xe3a06004u,  /* mov r6,#4:  the AAC sink on channel 4, listed first */
                                    0xe3a0600fu}; /* mov r6,#15: the PCM sink on channel 15 */
    const uint32_t old[2] = {FP[1].w[0], FP[1].w[2]};
    switch (waa_patch(at, now, old, 2)) { /* both words in one page (0x46000 with 4 KiB pages) */
    case WAA_PATCHED: chswap_publish("aac-first"), done = 1; break;
    case WAA_PATCH_PAGE: chswap_publish("mismatch why=page"); break;
    case WAA_PATCH_MPROTECT: chswap_publish("error why=mprotect"); break;
    default: chswap_publish("error why=restore");
    }
out:
    errno = e;
    return done;
}
