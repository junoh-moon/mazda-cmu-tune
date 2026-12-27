/* The automatic BT Sniff controller (daemon/btsniff.c) without a radio, HMI bus or real clock. */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int passed, failed;
#define CHECK(name, cond) do { if (cond) { passed++; printf("ok   %s\n", name); } \
    else { failed++; printf("FAIL %s (line %d)\n", name, __LINE__); } } while (0)

static char rows[8192][400];
static int nrows;
int note(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (nrows < 8192)
        vsnprintf(rows[nrows++], sizeof rows[0], fmt, ap);
    va_end(ap);
    return 1;
}
static const char *sniff_setting = "1";
const char *setting(const char *name, const char *fallback)
{
    return !strcmp(name, "WAA_BT_SNIFF") ? sniff_setting : fallback;
}
static struct acl_now acl;
static long long g_now;
void calllink_acl(struct acl_now *out) { *out = acl; }
int calllink_acl_fresh(struct acl_now *out)
{
    *out = acl;
    return out->valid && out->pid > 0;
}
static int hmi_pending;
int hmi_bus_pending(void) { return hmi_pending; }
static void (*before_guard)(void);
static int calls[64], ncalls, reqs[64], nreq, next_ret = 1;
int bds_req_sniff(int on, int (*guard)(void *), void *ctx)
{
    if (ncalls < 64)
        calls[ncalls++] = on;
    if (before_guard) {
        void (*f)(void) = before_guard;
        before_guard = NULL;
        f();
    }
    if (!guard || !guard(ctx))
        return 0;
    int rc = next_ret;
    if (rc != 0 && nreq < 64)
        reqs[nreq++] = on;
    return rc;
}
long long bds_req_sent_at(void) { return g_now; }
int64_t wpp_now_ms(void) { return g_now; }

static int has(const char *s)
{
    for (int i = 0; i < nrows; i++)
        if (strstr(rows[i], s))
            return 1;
    return 0;
}
static int count_has(const char *s)
{
    int n = 0;
    for (int i = 0; i < nrows; i++)
        if (strstr(rows[i], s))
            n++;
    return n;
}
static void set_acl(long long t, int role, int mode, int links, int busy, int voice)
{
    acl = (struct acl_now){1, links, busy, links == 1 ? 2 : -1, role, mode, voice, 77, 88, t};
}
static void set_acl_id(long long t, int pid, unsigned long long born, int slot, int role, int mode)
{
    acl = (struct acl_now){1, 1, 0, slot, role, mode, 0, pid, born, t};
}
static void bus_open_4s(void) { g_now += 4100; acl.at = g_now; }
static void mutate_to_active(void) { acl.mode = 0; acl.at = g_now; }
static void tick_at(long long t)
{
    g_now = t;
    btsniff_tick(t);
}
static long long base;
#define BT_RETRY_MS 60000
#define BT_REWAKE_MS 6000
#define BT_ON_MIN_INTERVAL_MS 30000
static void bus_delay_1900(void) { g_now += 1900; acl.at = g_now; }

static void fresh(void)
{
    btsniff_reset();
    nrows = ncalls = nreq = 0;
    next_ret = 1;
    hmi_pending = 0;
    before_guard = NULL;
    sniff_setting = "1";
    base = 600000;
    memset(&acl, 0, sizeof acl);
    g_now = base;
}

static void setup_full(long long hfp_ago, long long a2dp_ago)
{
    fresh();
    btsniff_bca(base - hfp_ago, 1, 3);
    btsniff_bca(base - a2dp_ago, 2, 6);
    btsniff_bca(base - 200000, 4, 6);
    btsniff_bca(base - 200000, 6, 7);
    btsniff_bthf(base - 200000, 0, 0, 0);
    btsniff_session_start(base);
}

/* Run Active from base+1s until a request; return the tick of that request, or 0. */
static long long run_to_on(long long limit_ms)
{
    for (long long t = base + 1000; t <= base + limit_ms; t += 1000) {
        set_acl(t, 0, 0, 1, 0, 0);
        tick_at(t);
        if (nreq)
            return t;
    }
    return 0;
}

static long long make_on(void)
{
    setup_full(200000, 200000);
    long long t = run_to_on(200000);
    if (!t)
        return 0;
    set_acl(t + 1000, 0, 2, 1, 0, 0);
    tick_at(t + 1000);
    set_acl(t + 2000, 0, 2, 1, 0, 0);
    tick_at(t + 2000);
    return t + 2000;
}

static void happy_case(void)
{
    setup_full(200000, 200000);
    long long t = 0;
    for (long long u = base + 1000; u <= base + 70000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
        if (nreq && !t)
            t = u;
    }
    CHECK("Active for a minute sends one Sniff request", t == base + 61000 && nreq == 1 && reqs[0] == 1);
    CHECK("request row says sent=1", has("bt_sniff phase=on sent=1"));
    set_acl(t + 1000, 0, 2, 1, 0, 0);
    tick_at(t + 1000);
    set_acl(t + 2000, 0, 2, 1, 0, 0);
    tick_at(t + 2000);
    CHECK("two Sniff samples confirm", has("bt_sniff phase=confirmed"));
    for (long long u = t + 3000; u <= t + 30000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("confirmed Sniff sends no more requests", nreq == 1 && ncalls == 1);
    /* A natural 5 s Active wake returns to Idle; it is not a new request immediately. */
    for (long long u = t + 31000; u <= t + 35000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
    }
    for (long long u = t + 36000; u <= t + 50000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("a natural Active wake does not resend in the retry window", nreq == 1);
    /* The natural wake must not forget the applied Sniff: a later hazard still restores it. */
    btsniff_bthf(t + 51000, 2, 1, 0);
    btsniff_bthf(t + 51300, 0, 0, 0);
    for (long long u = t + 52000; u < t + 81000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("a hazard after a natural wake still records restore", has("bt_sniff phase=restore reason=guard"));
    set_acl(t + 81000, 0, 2, 1, 0, 0);
    tick_at(t + 81000);
    CHECK("a hazard after a natural wake sends one release", nreq == 2 && reqs[1] == 0);
}

static void block_case(void)
{
    fresh();
    btsniff_bca(base - 200000, 1, 3);
    btsniff_bca(base - 200000, 2, 6);
    btsniff_bca(base - 200000, 4, 6);
    btsniff_bca(base - 200000, 6, 7);
    btsniff_session_start(base);
    CHECK("no BTHF CallStatus ever seen blocks", run_to_on(80000) == 0 && nreq == 0);

    setup_full(200000, 200000);
    long long tcall = 0;
    for (long long u = base + 1000; u <= base + 70000; u += 1000) {
        if (u == base + 10000) {
            btsniff_bthf(u, 2, 1, 0);
            btsniff_bthf(u + 100, 0, 0, 0);
        }
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
        if (nreq)
            tcall = u;
    }
    CHECK("a transient call blocks until 60 s after its hazard", tcall == base + 70000);

    setup_full(10000, 200000);
    CHECK("HFP connected under 180 s blocks", run_to_on(80000) == 0 && nreq == 0);

    setup_full(200000, 200000);
    for (long long t = base + 1000; t <= base + 60000; t += 1000) {
        set_acl(t, 0, 0, t == base + 30000 ? 2 : 1, t == base + 40000 ? 1 : 0, t == base + 50000 ? 3 : 0);
        tick_at(t);
    }
    CHECK("second link, busy or voice blocks", nreq == 0);

    setup_full(200000, 200000);
    btsniff_bca(base - 1000, 4, 3);
    CHECK("PBAP connected blocks", run_to_on(80000) == 0 && nreq == 0);

    setup_full(200000, 200000);
    btsniff_bca(base - 1000, 6, 2);
    CHECK("MAP connecting blocks", run_to_on(80000) == 0 && nreq == 0);

    setup_full(200000, 200000);
    btsniff_bca(base - 1000, 2, 3);
    CHECK("A2DP connected blocks", run_to_on(80000) == 0 && nreq == 0);

    setup_full(200000, 200000);
    for (long long t = base + 1000; t <= base + 80000; t += 1000) {
        set_acl(t, 0, 2, 1, 0, 0);
        tick_at(t);
    }
    CHECK("already Sniff blocks a redundant request", ncalls == 0 && nreq == 0);
}

static void timestamp_trace_case(void)
{
    /* A2DP is first observed closed at 50 s; the last unsafe sample was at 49 s, so the 60 s Active
       hold and 30 s safe window both run from there (the 15 s closed delay is also met). */
    fresh();
    btsniff_bca(base - 200000, 1, 3);
    btsniff_bca(base - 200000, 4, 6);
    btsniff_bca(base - 200000, 6, 7);
    btsniff_bthf(base - 200000, 0, 0, 0);
    btsniff_session_start(base);
    long long t = 0;
    for (long long u = base + 1000; u <= base + 120000; u += 1000) {
        if (u == base + 50000)
            btsniff_bca(u, 2, 6);
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
        if (nreq) { t = u; break; }
    }
    CHECK("A2DP closure plus the Active hold sets the request at 109 s", t == base + 109000 && nreq == 1);
}

static void mutate_links(void) { acl.links = 2; acl.slot = -1; }

static void race_case(void)
{
    setup_full(200000, 200000);
    long long t = base + 61000;
    for (long long u = base + 1000; u < t; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
    }
    set_acl(t, 0, 0, 1, 0, 0);
    before_guard = mutate_links;
    tick_at(t);
    CHECK("a link change during bus open refuses the send", ncalls == 1 && nreq == 0 &&
          has("bt_sniff phase=fail reason=on-not-sent"));

    setup_full(200000, 200000);
    for (long long u = base + 1000; u < t; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
    }
    set_acl(t, 0, 0, 1, 0, 0);
    hmi_pending = 1;
    tick_at(t);
    CHECK("unread HMI input refuses the send", ncalls == 1 && nreq == 0);
    hmi_pending = 0;
}

static void confirm_failure_case(void)
{
    setup_full(200000, 200000);
    next_ret = BDS_SNIFF_UNKNOWN;
    long long t = run_to_on(70000);
    CHECK("unknown reply logs sent=unknown", t == base + 61000 && has("bt_sniff phase=on sent=unknown"));
    set_acl(t + 1000, 0, 0, 1, 0, 0);
    tick_at(t + 1000);
    CHECK("no confirmation means no Sniff assumption", has("bt_sniff phase=confirmed") == 0);
    for (long long u = t + 1000; u <= t + 11000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
    }
    CHECK("a request without a mode change fails", nreq == 1 && has("bt_sniff phase=fail reason=no-mode"));
    for (long long u = t + 12000; u <= t + 200000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
    }
    CHECK("a timed-out request is never resent in the session", nreq == 1);
}

static void transient_call_restore_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    CHECK("trial is on before the transient call", t && nreq == 1 && has("bt_sniff phase=confirmed"));
    btsniff_bthf(t + 1000, 2, 1, 0);
    btsniff_bthf(t + 1300, 0, 0, 0);
    for (long long u = t + 2000; u < t + 31000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("a call between checks still starts restore", has("bt_sniff phase=restore reason=guard") && nreq == 1);
    CHECK("no release is sent before the 30 s safe window", nreq == 1 && ncalls == 1);
    set_acl(t + 31000, 0, 2, 1, 0, 0);
    tick_at(t + 31000);
    CHECK("one release is sent after the safe window", nreq == 2 && reqs[1] == 0 && has("bt_sniff phase=off sent=1"));
}

static void hfp_restore_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    btsniff_bca(t + 1000, 1, 6);
    btsniff_bca(t + 1300, 1, 3);
    for (long long u = t + 2000; u <= t + 33000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("HFP reconnect between checks starts restore", has("bt_sniff phase=restore reason=guard"));
    CHECK("HFP reconnect causes one release after safety", nreq == 2 && reqs[1] == 0);
}

static void profile_restore_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    btsniff_bca(t + 1000, 6, 3);
    btsniff_bca(t + 1300, 6, 6);
    for (long long u = t + 2000; u <= t + 33000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("MAP reopen between checks starts restore", has("bt_sniff phase=restore reason=guard"));
    CHECK("MAP reopen causes one release after safety", nreq == 2 && reqs[1] == 0);
}

static void state_lost_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    btsniff_state_lost();
    btsniff_bca(t + 1000, 1, 3);
    btsniff_bca(t + 1000, 2, 6);
    btsniff_bca(t + 1000, 4, 6);
    btsniff_bca(t + 1000, 6, 7);
    btsniff_bthf(t + 1000, 0, 0, 0);
    for (long long u = t + 2000; u <= t + 33000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("state loss during Sniff starts restore", has("bt_sniff phase=restore reason=guard"));
    CHECK("state loss causes one release after the safe window", nreq == 2 && reqs[1] == 0);
}

static void gap_restore_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    /* Skip 4 seconds: the next tick is a sample gap and must restore. */
    set_acl(t + 5000, 0, 2, 1, 0, 0);
    tick_at(t + 5000);
    for (long long u = t + 6000; u <= t + 36000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("a >3 s sample gap during Sniff starts restore", has("bt_sniff phase=restore reason=guard"));
    CHECK("a sample gap causes one release", nreq == 2 && reqs[1] == 0);
}

static void voice_restore_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    CHECK("voice call begins after Sniff confirmation", t && nreq == 1);
    btsniff_bthf(t + 1000, 2, 1, 0);
    for (long long u = t + 2000; u <= t + 20000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 3); /* voice slot occupied during the call */
        tick_at(u);
    }
    btsniff_bthf(t + 21000, 0, 0, 0);
    for (long long u = t + 21000; u < t + 50000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("a voice call does not abandon restore", nreq == 1 && has("bt_sniff phase=restore reason="));
    set_acl(t + 50000, 0, 2, 1, 0, 0);
    tick_at(t + 50000);
    CHECK("release is sent 30 s after the call's last unsafe tick", nreq == 2 && reqs[1] == 0);
}

static void busy_invalid_restore_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    btsniff_bthf(t + 1000, 2, 1, 0);
    btsniff_bthf(t + 1300, 0, 0, 0);
    for (long long u = t + 2000; u < t + 4000; u += 1000) {
        set_acl(u, 0, 2, 1, 1, 0); /* two busy ACL samples */
        tick_at(u);
    }
    acl.valid = 0;
    tick_at(t + 4000);
    tick_at(t + 5000);
    for (long long u = t + 6000; u < t + 35000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("busy/stale samples keep the restore pending", nreq == 1 && has("bt_sniff phase=restore reason="));
    set_acl(t + 35000, 0, 2, 1, 0, 0);
    tick_at(t + 35000);
    CHECK("restore succeeds after busy/stale samples clear", nreq == 2 && reqs[1] == 0);
}

static void refused_off_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    btsniff_bthf(t + 1000, 2, 1, 0);
    btsniff_bthf(t + 1300, 0, 0, 0);
    for (long long u = t + 2000; u < t + 31000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    hmi_pending = 1;
    set_acl(t + 31000, 0, 2, 1, 0, 0);
    tick_at(t + 31000);
    CHECK("a refused release is logged and stays pending", nreq == 1 && has("bt_sniff phase=fail reason=off-not-sent"));
    hmi_pending = 0;
    long long off_at = 0;
    for (long long u = t + 32000; u <= t + 100000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
        if (nreq == 2) { off_at = u; break; }
    }
    CHECK("the refused release is retried and delivered once", nreq == 2 && reqs[1] == 0 && off_at >= t + 31000 + BT_RETRY_MS);
}

static void unknown_off_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    next_ret = BDS_SNIFF_UNKNOWN;
    btsniff_bthf(t + 1000, 2, 1, 0);
    btsniff_bthf(t + 1300, 0, 0, 0);
    for (long long u = t + 2000; u <= t + 120000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("a timed-out release is sent once and never repeated",
          nreq == 2 && reqs[1] == 0 && has("bt_sniff phase=off sent=unknown"));
}

static void refused_on_attempts_case(void)
{
    setup_full(200000, 200000);
    hmi_pending = 1;
    int at = 0;
    for (long long u = base + 1000; u <= base + 300000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
        if (ncalls >= 3 && hmi_pending) {
            hmi_pending = 0;
            at = (int)((u - base) / 1000);
        }
        if (nreq)
            break;
    }
    CHECK("three refused sends do not exhaust the session's attempts",
          hmi_pending == 0 && at > 0 && nreq == 1 && ncalls == 4);
}

static void late_mode_restore_case(void)
{
    setup_full(200000, 200000);
    long long t = 0;
    for (long long u = base + 1000; u <= base + 70000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
        if (nreq) { t = u; break; }
    }
    CHECK("request sent before the late-mode hazard", t == base + 61000 && nreq == 1);
    btsniff_bthf(t + 500, 2, 1, 0);
    btsniff_bthf(t + 800, 0, 0, 0);
    for (long long u = t + 1000; u <= t + 5000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0); /* mode 0 lingers after the hazard */
        tick_at(u);
    }
    CHECK("mode 0 inside the confirmation window does not finish restore", has("bt_sniff phase=done reason=active") == 0);
    for (long long u = t + 6000; u <= t + 31000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0); /* late Sniff transition */
        tick_at(u);
    }
    CHECK("a late Sniff transition is released", nreq == 2 && reqs[1] == 0);
}

static void call_lost_preserves_services_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    btsniff_call_lost();
    btsniff_bthf(t + 1000, 0, 0, 0);
    for (long long u = t + 2000; u <= t + 33000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("BTHF loss keeps BCA service state and releases later", nreq == 2 && reqs[1] == 0);
}

static void link_loss_restore_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    btsniff_bthf(t + 1000, 2, 1, 0);
    btsniff_bthf(t + 1300, 0, 0, 0);
    for (long long u = t + 2000; u <= t + 22000; u += 1000) {
        set_acl(u, 0, 0, 0, 0, 0); /* the old link is gone for 20 s */
        tick_at(u);
    }
    CHECK("link disappearance ends restore without a command", has("bt_sniff phase=done reason=link") && nreq == 1);
    for (long long u = t + 23000; u <= t + 120000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0); /* a new link reuses the same slot */
        tick_at(u);
    }
    CHECK("a new link in the same slot is never sent a release", nreq == 1);
}

static void link_loss_during_retry_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    btsniff_bthf(t + 1000, 2, 1, 0);
    btsniff_bthf(t + 1300, 0, 0, 0);
    for (long long u = t + 2000; u < t + 31000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    hmi_pending = 1;
    set_acl(t + 31000, 0, 2, 1, 0, 0);
    tick_at(t + 31000);
    hmi_pending = 0;
    CHECK("refused release waits for retry", nreq == 1 && has("bt_sniff phase=fail reason=off-not-sent"));
    set_acl(t + 32000, 0, 0, 0, 0, 0);
    tick_at(t + 32000);
    CHECK("link loss during retry wait ends restore", has("bt_sniff phase=done reason=link"));
    for (long long u = t + 33000; u <= t + 120000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0); /* new link in the same slot */
        tick_at(u);
    }
    CHECK("no release reaches a replacement link after retry wait", nreq == 1);
}

static void identity_hold_case(void)
{
    setup_full(200000, 200000);
    long long req = 0;
    for (long long u = base + 1000; u <= base + 59000; u += 1000) {
        set_acl_id(u, 77, 88, 2, 0, 0);
        tick_at(u);
    }
    for (long long u = base + 60000; u <= base + 130000; u += 1000) {
        set_acl_id(u, 77, 88, 3, 0, 0); /* the same stack and birth, a different slot */
        tick_at(u);
        if (nreq) { req = u; break; }
    }
    CHECK("a slot change before the first request starts a new Active hold", req == base + 120000 && nreq == 1);

    setup_full(200000, 200000);
    req = 0;
    for (long long u = base + 1000; u <= base + 59000; u += 1000) {
        set_acl_id(u, 77, 88, 2, 0, 0);
        tick_at(u);
    }
    for (long long u = base + 60000; u <= base + 130000; u += 1000) {
        set_acl_id(u, 78, 88, 2, 0, 0); /* a new stack process */
        tick_at(u);
        if (nreq) { req = u; break; }
    }
    CHECK("a process change before the first request starts a new Active hold", req == base + 120000 && nreq == 1);

    setup_full(200000, 200000);
    req = 0;
    for (long long u = base + 1000; u <= base + 59000; u += 1000) {
        set_acl_id(u, 77, 88, 2, 0, 0);
        tick_at(u);
    }
    set_acl_id(base + 60000, 77, 88, 2, 0, 0);
    acl.links = 0; acl.slot = -1; tick_at(base + 60000);
    for (long long u = base + 61000; u <= base + 130000; u += 1000) {
        set_acl_id(u, 77, 88, 2, 0, 0); /* same pid, birth and slot after link loss */
        tick_at(u);
        if (nreq) { req = u; break; }
    }
    CHECK("a replacement link in the same slot cannot inherit the old hold", req == base + 121000 && nreq == 1);
}

static void bus_gap_guard_case(void)
{
    setup_full(200000, 200000);
    for (long long u = base + 1000; u <= base + 60000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
    }
    set_acl(base + 61000, 0, 0, 1, 0, 0);
    before_guard = bus_open_4s;
    tick_at(base + 61000);
    CHECK("a >3 s sample gap while the bus opens refuses the request", ncalls == 1 && nreq == 0 &&
          has("bt_sniff phase=fail reason=on-not-sent"));
    CHECK("a hazard recorded at the real clock never reports a negative age", !has("hazard_ms=-4100"));
}

static void confirm_timeout_case(void)
{
    setup_full(200000, 200000);
    long long t = run_to_on(70000);
    CHECK("request before the confirmation timeout test", t == base + 61000 && nreq == 1);
    set_acl(t + 1000, 0, 2, 1, 0, 0);
    tick_at(t + 1000);
    for (long long u = t + 2000; u <= t + 10000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0); /* one Sniff sample, then Active, without a sample gap */
        tick_at(u);
    }
    set_acl(t + 11000, 0, 2, 1, 0, 0); /* second Sniff sample after the 10 s window */
    tick_at(t + 11000);
    CHECK("a second Sniff sample after 10 s fails instead of confirming",
          has("bt_sniff phase=confirmed") == 0 && has("bt_sniff phase=fail reason=no-mode") && nreq == 1);
}

static void active_release_guard_case(void)
{
    setup_full(200000, 200000);
    long long t = make_on();
    btsniff_bthf(t + 1000, 2, 1, 0);
    btsniff_bthf(t + 1300, 0, 0, 0);
    for (long long u = t + 2000; u < t + 31000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    CHECK("restore is pending before the mode-change guard", nreq == 1 && has("bt_sniff phase=restore reason=guard"));
    set_acl(t + 31000, 0, 2, 1, 0, 0);
    before_guard = mutate_to_active;
    tick_at(t + 31000); /* link became mode 0 while the bus opened */
    CHECK("an Active link at send time receives no release", nreq == 1 && ncalls == 2 &&
          has("bt_sniff phase=fail reason=off-not-sent"));
}

static void state_row_case(void)
{
    fresh();
    setup_full(200000, 200000);
    for (long long t = base + 1000; t <= base + 65000; t += 1000) {
        set_acl(t, 0, 2, 1, 0, 0);
        tick_at(t);
    }
    CHECK("idle state row names the mode block and BTHF observation",
          has("bt_state mode=2") && has("block=mode") && has("call_seen=1") && has("call=0/0/0"));
    CHECK("idle state row repeats once a minute while unchanged", count_has("bt_state ") >= 2);

    fresh();
    btsniff_bca(base - 200000, 1, 3);
    btsniff_bca(base - 200000, 2, 6);
    btsniff_bca(base - 200000, 4, 6);
    btsniff_bca(base - 200000, 6, 7);
    btsniff_session_start(base);
    set_acl(base + 1000, 0, 0, 1, 0, 0);
    tick_at(base + 1000);
    CHECK("state row tells a missing BTHF CallStatus from a mode block",
          has("bt_state mode=0") && has("call_seen=0") && has("block=call-unknown"));
}

static void fast_rearm_case(void)
{
    setup_full(200000, 200000);
    long long r = run_to_on(70000);
    CHECK("initial request before fast rearm test", r == base + 61000 && nreq == 1);
    set_acl(r + 1000, 0, 2, 1, 0, 0);
    tick_at(r + 1000);
    set_acl(r + 2000, 0, 2, 1, 0, 0);
    tick_at(r + 2000);
    CHECK("Sniff confirmed before fast rearm test", has("bt_sniff phase=confirmed"));

    for (long long u = r + 3000; u <= r + 30000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    for (long long u = r + 31000; u <= r + 36000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0); /* 5 s natural wake */
        tick_at(u);
    }
    CHECK("a 5 s Active wake after confirmed Sniff does not re-request", nreq == 1);
    long long t = 0;
    for (long long u = r + 37000; u <= r + 45000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
        if (nreq == 2) { t = u; break; }
    }
    CHECK("a 6 s Active wake after confirmed Sniff re-requests", t == r + 37000 && reqs[1] == 1 &&
          has("bt_sniff phase=on sent=1 attempt=2"));
    set_acl(t + 1000, 0, 2, 1, 0, 0);
    tick_at(t + 1000);
    set_acl(t + 2000, 0, 2, 1, 0, 0);
    tick_at(t + 2000);
    CHECK("re-request is confirmed within two Sniff samples", count_has("bt_sniff phase=confirmed") >= 2);
}

static void rearm_min_interval_case(void)
{
    setup_full(200000, 200000);
    long long r = run_to_on(70000);
    set_acl(r + 1000, 0, 2, 1, 0, 0);
    tick_at(r + 1000);
    set_acl(r + 2000, 0, 2, 1, 0, 0);
    tick_at(r + 2000);
    for (long long u = r + 3000; u <= r + 9000; u += 1000) {
        set_acl(u, 0, 2, 1, 0, 0);
        tick_at(u);
    }
    for (long long u = r + 10000; u <= r + 29000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0); /* >6 s Active but under the 30 s request interval */
        tick_at(u);
    }
    CHECK("a re-request waits for the 30 s minimum request interval", nreq == 1);
    set_acl(r + 30000, 0, 0, 1, 0, 0);
    tick_at(r + 30000);
    CHECK("the re-request is sent at the 30 s interval", nreq == 2 && reqs[1] == 1);
}

static void repeated_rearm_case(void)
{
    setup_full(200000, 200000);
    long long r = run_to_on(70000);
    long long on = r;
    set_acl(r + 1000, 0, 2, 1, 0, 0);
    tick_at(r + 1000);
    set_acl(r + 2000, 0, 2, 1, 0, 0);
    tick_at(r + 2000);
    int ok = nreq == 1;
    for (int k = 0; k < 4 && ok; k++) {
        for (long long u = on + 3000; u <= on + 30000; u += 1000) {
            set_acl(u, 0, 2, 1, 0, 0);
            tick_at(u);
        }
        long long nxt = 0;
        for (long long u = on + 31000; u <= on + 38000; u += 1000) {
            set_acl(u, 0, 0, 1, 0, 0);
            tick_at(u);
            if (nreq == k + 2) { nxt = u; break; }
        }
        if (!nxt) { ok = 0; break; }
        set_acl(nxt + 1000, 0, 2, 1, 0, 0);
        tick_at(nxt + 1000);
        set_acl(nxt + 2000, 0, 2, 1, 0, 0);
        tick_at(nxt + 2000);
        on = nxt;
    }
    CHECK("successful re-requests are not capped at three per session", ok && nreq == 5 &&
          count_has("bt_sniff phase=confirmed") >= 5);
}

static void send_clock_case(void)
{
    setup_full(200000, 200000);
    for (long long u = base + 1000; u <= base + 60000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
    }
    set_acl(base + 61000, 0, 0, 1, 0, 0);
    before_guard = bus_delay_1900;
    tick_at(base + 61000); /* actual send at base + 62900 */
    CHECK("a request sent after a 1.9 s bus open is recorded once", nreq == 1 && ncalls == 1);
    for (long long u = base + 63000; u <= base + 72000; u += 1000) {
        int mode = u >= base + 71000 ? 2 : 0; /* two Sniff samples 9.1 s after the real send */
        set_acl(u, 0, mode, 1, 0, 0);
        tick_at(u);
    }
    CHECK("the 10 s confirmation clock starts at the actual send time",
          has("bt_sniff phase=confirmed") && !has("bt_sniff phase=fail reason=no-mode"));
}

static void failure_limit_case(void)
{
    setup_full(200000, 200000);
    long long r = run_to_on(70000);
    CHECK("first request before the failure limit test", r == base + 61000 && nreq == 1);
    for (long long u = r + 1000; u <= r + 400000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0); /* every request is left unconfirmed and times out */
        tick_at(u);
    }
    CHECK("three consecutive failed confirmations stop further requests",
          nreq == 3 && has("bt_sniff phase=fail reason=attempts") && has("block=attempts"));
    int rows = count_has("bt_state ");
    set_acl(r + 461000, 0, 0, 1, 0, 0);
    tick_at(r + 461000);
    CHECK("state reporting continues after the failure limit", count_has("bt_state ") > rows);
}

static void failure_reset_case(void)
{
    setup_full(200000, 200000);
    long long r = run_to_on(70000);
    long long t = 0;
    for (long long u = r + 1000; u <= r + 200000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
        if (nreq == 2) { t = u; break; }
    }
    CHECK("a request follows one unconfirmed failure", t > 0 && nreq == 2);
    set_acl(t + 1000, 0, 2, 1, 0, 0);
    tick_at(t + 1000);
    set_acl(t + 2000, 0, 2, 1, 0, 0);
    tick_at(t + 2000);
    CHECK("a successful confirmation is recorded before the reset check",
          has("bt_sniff phase=confirmed"));
    long long last_on = t;
    int ok = 1;
    for (int f = 0; f < 2; f++) {
        long long nxt = 0;
        long long expect = 3 + f;
        for (long long u = last_on + 3000; u <= last_on + 200000; u += 1000) {
            set_acl(u, 0, 0, 1, 0, 0);
            tick_at(u);
            if (nreq == expect) { nxt = u; break; }
        }
        if (!nxt) { ok = 0; break; }
        last_on = nxt;
    }
    CHECK("a confirmation resets the consecutive failure count", ok && nreq == 4 &&
          !has("bt_sniff phase=fail reason=attempts"));
    long long fifth = 0;
    for (long long u = last_on + 1000; u <= last_on + 200000; u += 1000) {
        set_acl(u, 0, 0, 1, 0, 0);
        tick_at(u);
        if (nreq == 5) { fifth = u; break; }
    }
    CHECK("two failures after a success still allow another request", fifth > 0 && nreq == 5);
}

static void duplicate_sample_case(void)
{
    setup_full(200000, 200000);
    long long r = run_to_on(70000);
    set_acl(r + 1000, 0, 2, 1, 0, 0);
    tick_at(r + 1000);
    tick_at(r + 2000); /* the same cached ACL sample (a.at unchanged) */
    CHECK("a repeated cached Sniff sample is not counted twice", has("bt_sniff phase=confirmed") == 0);
    set_acl(r + 3000, 0, 2, 1, 0, 0);
    tick_at(r + 3000);
    CHECK("a fresh second Sniff sample confirms", has("bt_sniff phase=confirmed"));
}

static void disabled_case(void)
{
    fresh();
    sniff_setting = "0";
    btsniff_bca(base - 200000, 1, 3);
    btsniff_bca(base - 200000, 2, 6);
    btsniff_bca(base - 200000, 4, 6);
    btsniff_bca(base - 200000, 6, 7);
    btsniff_bthf(base - 200000, 0, 0, 0);
    btsniff_session_start(base);
    CHECK("WAA_BT_SNIFF=0 disables the controller", run_to_on(80000) == 0 && nreq == 0 && nrows == 0);
}

int main(void)
{
    happy_case();
    block_case();
    timestamp_trace_case();
    race_case();
    confirm_failure_case();
    transient_call_restore_case();
    hfp_restore_case();
    profile_restore_case();
    state_lost_case();
    gap_restore_case();
    voice_restore_case();
    busy_invalid_restore_case();
    refused_off_case();
    unknown_off_case();
    refused_on_attempts_case();
    late_mode_restore_case();
    call_lost_preserves_services_case();
    link_loss_restore_case();
    link_loss_during_retry_case();
    identity_hold_case();
    bus_gap_guard_case();
    confirm_timeout_case();
    active_release_guard_case();
    state_row_case();
    fast_rearm_case();
    rearm_min_interval_case();
    repeated_rearm_case();
    send_clock_case();
    failure_limit_case();
    failure_reset_case();
    duplicate_sample_case();
    disabled_case();
    printf("%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
