/* chswap: the media advert of the stock aap_service (NA 74.00.324A only), part of libwaa-aacfix.so: AAC only, or PCM
 * only after a verdict (README.md "AAC-only advert", waa_advert below), and the patch helpers vwin.c and ping.c share.
 *
 * Channel words (CCAudioSink::cc_audiosink_init 0x45b14 registers a media sink on a channel fixed by its codec):
 *   0x46238  e3a0600f  mov r6,#15   AAC_LC_48KHZ_2 (6)  -> channel 15
 *   0x4623c  eafffe83  b 0x45c50
 *   0x46240  e3a06004  mov r6,#4    PCM_48KHZ_2 (0x12)  -> channel 4
 *   0x46244  eafffe81  b 0x45c50
 * The AAC-only advert exchanges the two immediates (the one media sink on channel 4, the stock media channel); PCM only
 * puts them back. State: /tmp/waa-aac/chswap, one line "<state> [why=<..>] pid=<pid>", replaced by rename. */
#define _GNU_SOURCE
#include <errno.h>
#include <link.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define EXE "/usr/bin/aap_service"
enum { WAA_PATCHED, WAA_PATCH_PAGE, WAA_PATCH_MPROTECT, WAA_PATCH_RESTORE }; /* waa_patch; the same in vwin.c */
enum { WAA_ADVERT_STOCK, WAA_ADVERT_AAC, WAA_ADVERT_PCM }; /* waa_advert; the same in aacfix.c */
#include <stdio.h>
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

void waa_state_line(const char *name, const char *text); /* state.c */
static void chswap_publish(const char *line) { waa_state_line("chswap", line); }

/* ---- shared with vwin.c and ping.c (hidden: -fvisibility=hidden): the pinned build and the patch of its code ---------- */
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

/* The media codec list (support/REPORT-1.md): CoreController::cc_init zeroes a two-word array on its stack
 * (0x390b0/0x390b4), fills it through the configuration object's virtual getter
 * AAPConfigurations::aap_config_get_audio_config (0x1757c; its media case ends at 0x177c4..0x177d4 with
 * ldm r8,{r0,r1} / stm r5,{r0,r1}: r8 the attribute list, [PCM_48KHZ_2, AAC_LC_48KHZ_2] in an aac start, r5 that
 * array) and hands it to cc_audiosink_init (0x39160), which stops at the first zero entry, as for a stock one-entry
 * list. Per session, so a change applies to every later session of the process.
 *   AAC only: 0x177c8 e8980003 ldm r8,{r0,r1} -> e5980004 ldr r0,[r8,#4];  0x177d4 e8850003 -> e5850000 str r0,[r5]
 *   PCM only: 0x177c8 stays (or is put back to) e8980003;                  0x177d4 -> e5850000 str r0,[r5]
 * with the channel words: AAC only puts the AAC sink on channel 4 (the stock media channel), PCM only puts both
 * words back to stock (PCM on 4). */
#define GET_AT 0x177c4u
static const uint32_t GET[5] = {
    0xe59f4278, /* 0x177c4 ldr r4,[pc,#632] */
    0xe8980003, /* 0x177c8 ldm r8,{r0,r1}   <- the list's two entries */
    0xe59fc274, /* 0x177cc ldr ip,[pc,#628] */
    0xe08f4004, /* 0x177d0 add r4,pc,r4 */
    0xe8850003, /* 0x177d4 stm r5,{r0,r1}   -> the caller's codec array */
};
#define LDR_SECOND 0xe5980004u /* ldr r0,[r8,#4] */
#define STR_ONE 0xe5850000u    /* str r0,[r5] */
static int g_advert; /* WAA_ADVERT_*: what the getter and the channel words make this process advertise for media */

/* 1 when the getter is the stock one or one of ours (aac only, pcm only), and the channel words are stock or ours */
static int advert_fingerprint(void)
{
    const volatile uint32_t *g = (const volatile uint32_t *)(uintptr_t)GET_AT;
    if (g[0] != GET[0] || g[2] != GET[2] || g[3] != GET[3]) return 0;
    if (g[1] != GET[1] && g[1] != LDR_SECOND) return 0;
    if (g[4] != GET[4] && g[4] != STR_ONE) return 0;
    const volatile uint32_t *f = (const volatile uint32_t *)(uintptr_t)FP[0].at, *c = (const volatile uint32_t *)(uintptr_t)AAC_AT;
    for (unsigned k = 0; k < 4; k++) if (f[k] != FP[0].w[k]) return 0;
    if (c[1] != FP[1].w[1] || c[3] != FP[1].w[3]) return 0;
    return (c[0] == FP[1].w[0] && c[2] == FP[1].w[2]) || (c[0] == 0xe3a06004u && c[2] == 0xe3a0600fu);
}

/* mode WAA_ADVERT_AAC (the offer guard, before the first session) or WAA_ADVERT_PCM (a verdict: every later
 * session). Returns the advert now in force (WAA_ADVERT_STOCK: nothing changed). State file chswap: "aac-only",
 * "pcm-only", "skip why=exe", "mismatch", "error why=<mprotect|restore|page>[ step=<list|channel>]". */
int waa_advert(int mode)
{
    int e = errno;
    if (!waa_aap_exe()) {
        chswap_publish("skip why=exe");
        goto out;
    }
    if (!waa_pinned_text() || !advert_fingerprint()) {
        chswap_publish("mismatch");
        goto out;
    }
    const uintptr_t lat[2] = {GET_AT + 4, GET_AT + 16};
    const uint32_t lold[2] = {((const volatile uint32_t *)(uintptr_t)GET_AT)[1], ((const volatile uint32_t *)(uintptr_t)GET_AT)[4]};
    const uint32_t lnow[2] = {mode == WAA_ADVERT_AAC ? LDR_SECOND : GET[1], STR_ONE};
    static const uintptr_t cat[2] = {AAC_AT, PCM_AT};
    const uint32_t cold[2] = {((const volatile uint32_t *)(uintptr_t)AAC_AT)[0], ((const volatile uint32_t *)(uintptr_t)AAC_AT)[2]};
    const uint32_t cnow[2] = {mode == WAA_ADVERT_AAC ? 0xe3a06004u : FP[1].w[0], mode == WAA_ADVERT_AAC ? 0xe3a0600fu : FP[1].w[2]};
    static const char *const why[] = {"", "page", "mprotect", "restore"};
    char line[64];
    /* the list first: without it nothing is advertised differently; the channel words only place the sinks */
    int r = waa_patch(lat, lnow, lold, 2);
    if (r != WAA_PATCHED) {
        snprintf(line, sizeof line, "error why=%s step=list", why[r]);
        chswap_publish(line);
        goto out;
    }
    g_advert = mode;
    r = waa_patch(cat, cnow, cold, 2);
    if (r != WAA_PATCHED) {
        snprintf(line, sizeof line, "%s error why=%s step=channel", mode == WAA_ADVERT_AAC ? "aac-only" : "pcm-only", why[r]);
        chswap_publish(line);
        goto out;
    }
    chswap_publish(mode == WAA_ADVERT_AAC ? "aac-only" : "pcm-only");
out:
    errno = e;
    return g_advert;
}
