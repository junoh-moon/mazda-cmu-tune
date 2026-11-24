/* ping: the ping timeout of the stock aap_service (NA 74.00.324A only), part of libwaa-aacfix.so (preloaded only in
 * wireless starts). Contract: README.md "Ping timeout".
 *
 * The receiver's ping thread (CoreController::run 0x361bc) sends a PingRequest every 700 ms and ends the session
 * (status detail 0x10f) when timeout/700+1 requests are unanswered; CoreController::ping_resp_from_md (0x36998) ends
 * it when an answer is older than the timeout. The timeout (ms, 64 bits at the controller +0x1f8) is stored once per
 * session by ControllerCallbacks::serviceDiscoveryRequestCallback: `ldr r2,[pc,#300]` at 0x3c6b4 loads 3000 from the
 * literal at 0x3c7e8 (no other instruction reads it), `str r2,[r5,#504]` at 0x3c6bc. That load becomes
 * `movw r2,#10000`: 15 unanswered requests (about 10.5 s) and a 10 s age limit.
 *
 * The constructor (before main, single-threaded) does it once per process, as vwin.c:
 *   1. not aap_service (/proc/self/exe) -> nothing at all, no state;
 *   2. the pinned build (chswap.c waa_pinned_text), the 8 words 0x3c6a4..0x3c6c3 (FP) and the literal 3000 at
 *      0x3c7e8 exactly -> else "mismatch at=0x3c6b4";
 *   3. the word at 0x3c6b4 becomes movw (waa_patch: mprotect RWX, one aligned store, R+X, __clear_cache)
 *      -> "timeout=10000"; a failed mprotect -> "error why=mprotect" with nothing changed; a failed restore -> the
 *      old word back, "error why=restore".
 * State: /tmp/waa-aac/ping, one line "<state> [why=<..>|at=<..>] pid=<pid>", replaced by rename. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>

/* chswap.c (hidden): the process, the pinned text, the patch sequence */
int waa_aap_exe(void);
int waa_pinned_text(void);
int waa_patch(const uintptr_t *at, const uint32_t *now, const uint32_t *old, unsigned n);
enum { WAA_PATCHED, WAA_PATCH_PAGE, WAA_PATCH_MPROTECT, WAA_PATCH_RESTORE };
#define AT 0x3c6b4u
#define FP_AT 0x3c6a4u
#define LITERAL_AT 0x3c7e8u
#define STOCK_MS 3000u
#define NOW 0xe3022710u /* movw r2,#10000 (imm4 2, imm12 0x710) */
static const uint32_t FP[8] = {
    0xe5945008, /* ldr r5,[r4,#8]       r5 = the CoreController */
    0xe5d532bc, /* ldrb r3,[r5,#700]    its stop flag (cc_stop_session sets it; then no ping thread) */
    0xe3530000, /* cmp r3,#0 */
    0x1a00000a, /* bne 0x3c6e0 */
    0xe59f212c, /* ldr r2,[pc,#300]     <- AT: r2 = the literal at 0x3c7e8 (3000) */
    0xe3a03000, /* mov r3,#0 */
    0xe58521f8, /* str r2,[r5,#504]     timeout, low word */
    0xe58531fc, /* str r3,[r5,#508]     timeout, high word */
};

void waa_state_line(const char *name, const char *text); /* state.c */
static void publish(const char *line) { waa_state_line("ping", line); }

__attribute__((constructor)) static void ping(void)
{
    int e = errno;
    if (!waa_aap_exe()) goto out;
    const volatile uint32_t *fp = (const volatile uint32_t *)FP_AT;
    int same = waa_pinned_text() && *(const volatile uint32_t *)LITERAL_AT == STOCK_MS;
    for (unsigned k = 0; same && k < sizeof FP / sizeof *FP; k++) same = fp[k] == FP[k];
    if (!same) {
        publish("mismatch at=0x3c6b4");
        goto out;
    }
    const uintptr_t at = AT;
    const uint32_t old = FP[4], now = NOW;
    switch (waa_patch(&at, &now, &old, 1)) {
    case WAA_PATCHED: publish("timeout=10000"); break;
    case WAA_PATCH_MPROTECT: publish("error why=mprotect"); break;
    default: publish("error why=restore"); /* the stock word is back */
    }
out:
    errno = e;
}
