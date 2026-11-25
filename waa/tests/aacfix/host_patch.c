/* Test only (host): the patch sequence chswap.c, vwin.c and ping.c share (waa_patch in waa/aacfix/chswap.c, compiled into
 * this program) on a page of this program's own, with mprotect made to fail on request: the failure paths the qemu
 * gates cannot reach (the stock aap_service's mprotect never fails there). Run by gate.py (case VH):
 *   host_patch
 * Prints "ok ..." per check and "PATCH PASS". */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

int waa_patch(const uintptr_t *at, const uint32_t *now, const uint32_t *old, unsigned n);
#ifndef WAA_RECV_WORD
#error "WAA_RECV_WORD: gate.py passes the receive timeout word of waa/aacfix/ping.c"
#endif
enum { WAA_PATCHED, WAA_PATCH_PAGE, WAA_PATCH_MPROTECT, WAA_PATCH_RESTORE }; /* as in chswap.c */

static int calls, fail_at; /* mprotect calls; the call (1-based) that fails, 0 none */
int mprotect(void *addr, size_t len, int prot) /* chswap.c's call lands here */
{
    if (++calls == fail_at) return -1;
    return (int)syscall(SYS_mprotect, addr, len, prot);
}

static int fails;
/* "ok <what>" or "FAIL <what>" */
#define REPORT(c, ...) do { printf((c) ? "ok " : "FAIL "); printf(__VA_ARGS__); printf("\n"); fails += !(c); } while (0)

/* the protection of the page holding p, from /proc/self/maps ("r-xp" ...) */
static void prot_of(const void *p, char out[5])
{
    char line[256];
    FILE *f = fopen("/proc/self/maps", "r");
    strcpy(out, "?");
    while (f && fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        char perm[5];
        if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perm) == 3 && (uintptr_t)p >= lo && (uintptr_t)p < hi) {
            strcpy(out, perm);
            break;
        }
    }
    if (f) fclose(f);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    long pg = sysconf(_SC_PAGESIZE);
    uint32_t *page = mmap(0, (size_t)pg * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) { printf("FAIL mmap\nPATCH FAIL\n"); return 1; }
    const uint32_t stock[2] = {0xe3a0600fu, 0xe3a06004u}, mine[2] = {0xe3a06004u, 0xe3a0600fu};
    const uintptr_t at[2] = {(uintptr_t)&page[2], (uintptr_t)&page[4]};
    char perm[5];
    struct { int fail; int want; uint32_t w0, w1; const char *perm, *what; } cases[] = {
        {1, WAA_PATCH_MPROTECT, 0xe3a0600fu, 0xe3a06004u, "r-xp", "RWX refused: nothing changed"},
        {2, WAA_PATCH_RESTORE, 0xe3a0600fu, 0xe3a06004u, "rwxp", "R+X refused: the stock words back"},
        {0, WAA_PATCHED, 0xe3a06004u, 0xe3a0600fu, "r-xp", "patched, R+X again"},
    };
    for (unsigned k = 0; k < sizeof cases / sizeof *cases; k++) {
        syscall(SYS_mprotect, page, (size_t)pg, PROT_READ | PROT_WRITE);
        page[2] = stock[0], page[4] = stock[1];
        syscall(SYS_mprotect, page, (size_t)pg, PROT_READ | PROT_EXEC);
        calls = 0, fail_at = cases[k].fail;
        int r = waa_patch(at, mine, stock, 2);
        prot_of(page, perm);
        REPORT(r == cases[k].want && page[2] == cases[k].w0 && page[4] == cases[k].w1 && !strcmp(perm, cases[k].perm),
               "%s: rc %d (want %d), words %08x %08x, %s", cases[k].what, r, cases[k].want, page[2], page[4], perm);
    }
    /* the codec-list words of the AAC-only advert (chswap.c waa_advert: getter 0x177c8 and 0x177d4) */
    const uint32_t lstock[2] = {0xe8980003u, 0xe8850003u}, laac[2] = {0xe5980004u, 0xe5850000u};
    const uintptr_t lat[2] = {(uintptr_t)&page[9], (uintptr_t)&page[12]};
    for (int fail = 0; fail <= 2; fail++) {
        syscall(SYS_mprotect, page, (size_t)pg, PROT_READ | PROT_WRITE);
        page[9] = lstock[0], page[12] = lstock[1];
        syscall(SYS_mprotect, page, (size_t)pg, PROT_READ | PROT_EXEC);
        calls = 0, fail_at = fail;
        int want = fail == 1 ? WAA_PATCH_MPROTECT : fail == 2 ? WAA_PATCH_RESTORE : WAA_PATCHED;
        int r = waa_patch(lat, laac, lstock, 2);
        const uint32_t *w = fail ? lstock : laac;
        REPORT(r == want && page[9] == w[0] && page[12] == w[1],
               "codec list AAC-only, mprotect call %d refused: rc %d (want %d), words %08x %08x", fail, r, want,
               page[9], page[12]);
    }
    /* the ping timeout (ping.c: the load of the 3000 ms literal at 0x3c6b4 becomes movw r2,#10000) */
    const uint32_t pstock = 0xe59f212cu, pnow = 0xe3022710u;
    const unsigned rd = (pnow >> 12) & 15, imm = ((pnow >> 4) & 0xf000) | (pnow & 0xfff);
    REPORT((pnow & 0x0ff00000u) == 0x03000000u && pnow >> 28 == 14 && rd == 2 && imm == 10000 && imm / 700 + 1 == 15,
           "ping word %08x is movw r%u,#%u (always): %u unanswered requests end a session", pnow, rd, imm, imm / 700 + 1);
    /* the receive timeout (ping.c: the load of the 5000 ms literal at 0x32614 becomes movw r1,#14000): at least 1 s
     * behind the ping check's latest end of a silent link (11.5 s after its first unanswered request, up to 0.7 s
     * after the phone's last message; waa/tests/ping/gate.py Q2); gate.py passes ping.c's own word */
    const uint32_t rnow = WAA_RECV_WORD;
    const unsigned rrd = (rnow >> 12) & 15, rimm = ((rnow >> 4) & 0xf000) | (rnow & 0xfff);
    REPORT((rnow & 0x0ff00000u) == 0x03000000u && rnow >> 28 == 14 && rrd == 1 &&
           11500 + 700 + 1000 <= rimm,
           "receive word %08x is movw r%u,#%u (always): %d ms after the ping check's latest end", rnow, rrd, rimm,
           (int)rimm - 11500 - 700);
    const uintptr_t pat = (uintptr_t)&page[7];
    for (int fail = 0; fail <= 2; fail++) {
        syscall(SYS_mprotect, page, (size_t)pg, PROT_READ | PROT_WRITE);
        page[7] = pstock;
        syscall(SYS_mprotect, page, (size_t)pg, PROT_READ | PROT_EXEC);
        calls = 0, fail_at = fail;
        int want = fail == 1 ? WAA_PATCH_MPROTECT : fail == 2 ? WAA_PATCH_RESTORE : WAA_PATCHED;
        int r = waa_patch(&pat, &pnow, &pstock, 1);
        REPORT(r == want && page[7] == (fail ? pstock : pnow),
               "ping timeout, mprotect call %d refused: rc %d (want %d), word %08x", fail, r, want, page[7]);
    }
    const uintptr_t split[2] = {(uintptr_t)&page[2], (uintptr_t)((char *)page + pg)};
    calls = 0, fail_at = 0;
    int r = waa_patch(split, mine, stock, 2);
    REPORT(r == WAA_PATCH_PAGE && calls == 0, "words in two pages: nothing done (rc %d, %d mprotect calls)", r, calls);
    printf(fails ? "PATCH FAIL\n" : "PATCH PASS\n");
    return fails != 0;
}
