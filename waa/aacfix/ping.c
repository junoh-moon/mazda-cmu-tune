/* ping: the ping and receive timeouts of the stock aap_service (NA 74.00.324A only), part of libwaa-aacfix.so
 * (preloaded only in wireless starts). Contract: README.md "Ping timeout".
 *
 * Ping: the receiver's ping thread (CoreController::run 0x361bc) sends a PingRequest every 700 ms and ends the session
 * (status detail 0x10f) when timeout/700+1 requests are unanswered; CoreController::ping_resp_from_md (0x36998) ends
 * it when an answer is older than the timeout. The timeout (ms, 64 bits at the controller +0x1f8) is stored once per
 * session by ControllerCallbacks::serviceDiscoveryRequestCallback: `ldr r2,[pc,#300]` at 0x3c6b4 loads 3000 from the
 * literal at 0x3c7e8 (no other instruction reads it), `str r2,[r5,#504]` at 0x3c6bc. That load becomes
 * `movw r2,#10000`: 15 unanswered requests (about 10.5 s) and a 10 s age limit.
 *
 * Receive: WiFiAccessory::prepare_device (0x32608) sets the session socket's receive timeout (SO_RCVTIMEO through
 * ales_osal_socket_set_receive_timeout 0x5d2e4, its only caller): `ldr r1,[pc,#68]` at 0x32614 loads 5000 from the
 * literal at 0x32660 (no other instruction reads it). Any failed read, that timeout included, ends the session (detail
 * 0x118), so a link silent for 5 s ended it before the ping check could. That load becomes `movw r1,#14000`: a backstop
 * behind the ping check, which ends a silent link about 11.2 s after its last message, at worst about 12.2 s (11.5 s
 * after its first unanswered request plus up to 0.7 s before it; 12 s left that case to this timeout's 0x118). The
 * USB transport does not use it (its reads poll libusb with 500 ms and their own 5000 ms error budget).
 *
 * The constructor (before main, single-threaded) does it once per process, as vwin.c; each site on its own:
 *   1. not aap_service (/proc/self/exe) -> nothing at all, no state;
 *   2. the pinned build (chswap.c waa_pinned_text), the site's 8 fingerprint words and its literal exactly -> else
 *      that site "mismatch";
 *   3. the site's word becomes movw (waa_patch: mprotect RWX, one aligned store, R+X, __clear_cache); a failed
 *      mprotect -> "error" with nothing changed; a failed restore -> the old word back, "error" too.
 * State: /tmp/waa-aac/ping, one line, replaced by rename:
 *   "<timeout=10000|mismatch at=0x3c6b4|error why=<mprotect|restore>> recv=<14000|mismatch|error-<why>> pid=<pid>" */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>

/* chswap.c (hidden): the process, the pinned text, the patch sequence */
int waa_aap_exe(void);
int waa_pinned_text(void);
int waa_patch(const uintptr_t *at, const uint32_t *now, const uint32_t *old, unsigned n);
enum { WAA_PATCHED, WAA_PATCH_PAGE, WAA_PATCH_MPROTECT, WAA_PATCH_RESTORE };
enum { SITE_PATCHED, SITE_MISMATCH, SITE_MPROTECT, SITE_RESTORE };

struct site {
    uintptr_t fp_at, at, literal_at; /* at: the patched word, fp[word] its stock value */
    uint32_t literal, now;
    unsigned word;
    uint32_t fp[8];
};

static const struct site PING = {
    0x3c6a4u, 0x3c6b4u, 0x3c7e8u, 3000u, 0xe3022710u /* movw r2,#10000 (imm4 2, imm12 0x710) */, 4,
    {0xe5945008,  /* ldr r5,[r4,#8]       r5 = the CoreController */
     0xe5d532bc,  /* ldrb r3,[r5,#700]    its stop flag (cc_stop_session sets it; then no ping thread) */
     0xe3530000,  /* cmp r3,#0 */
     0x1a00000a,  /* bne 0x3c6e0 */
     0xe59f212c,  /* ldr r2,[pc,#300]     <- at: r2 = the literal at 0x3c7e8 (3000) */
     0xe3a03000,  /* mov r3,#0 */
     0xe58521f8,  /* str r2,[r5,#504]     timeout, low word */
     0xe58531fc}, /* str r3,[r5,#508]     timeout, high word */
};

static const struct site RECV = {
    0x32608u, 0x32614u, 0x32660u, 5000u, 0xe30316b0u /* movw r1,#14000 (imm4 3, imm12 0x6b0) */, 3,
    {0xe52de004,  /* push {lr}            WiFiAccessory::prepare_device */
     0xe5900064,  /* ldr r0,[r0,#100]     r0 = the session socket */
     0xe24dd00c,  /* sub sp,sp,#12 */
     0xe59f1044,  /* ldr r1,[pc,#68]      <- at: r1 = the literal at 0x32660 (5000 ms) */
     0xeb00ab31,  /* bl 0x5d2e4           ales_osal_socket_set_receive_timeout (setsockopt SO_RCVTIMEO) */
     0xe3500000,  /* cmp r0,#0 */
     0x03a00c05,  /* moveq r0,#0x500 */
     0x1a000002}, /* bne 0x32634          (the failure log) */
};

static int patch(const struct site *s)
{
    const volatile uint32_t *fp = (const volatile uint32_t *)s->fp_at;
    int same = waa_pinned_text() && *(const volatile uint32_t *)s->literal_at == s->literal;
    for (unsigned k = 0; same && k < sizeof s->fp / sizeof *s->fp; k++) same = fp[k] == s->fp[k];
    if (!same) return SITE_MISMATCH;
    switch (waa_patch(&s->at, &s->now, &s->fp[s->word], 1)) {
    case WAA_PATCHED: return SITE_PATCHED;
    case WAA_PATCH_MPROTECT: return SITE_MPROTECT;
    default: return SITE_RESTORE; /* the stock word is back */
    }
}

void waa_state_line(const char *name, const char *text); /* state.c */

__attribute__((constructor)) static void ping(void)
{
    int e = errno;
    if (!waa_aap_exe()) goto out;
    static const char *const ping_word[] = {"timeout=10000", "mismatch at=0x3c6b4", "error why=mprotect",
                                            "error why=restore"};
    static const char *const recv_word[] = {"14000", "mismatch", "error-mprotect", "error-restore"};
    int p = patch(&PING), r = patch(&RECV);
    char line[64];
    snprintf(line, sizeof line, "%s recv=%s", ping_word[p], recv_word[r]);
    waa_state_line("ping", line);
out:
    errno = e;
}
