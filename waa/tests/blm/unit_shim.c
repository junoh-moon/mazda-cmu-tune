/* Test only (host build). L0: drives the shim's ownership record, hold ring, wake pipe and
 * lifecycle boundary directly, with fake BLM callbacks and fake real functions, through the windows
 * the BLM chain cannot schedule deterministically (waa/shim/README.md, review round 2 R1-R6).
 * The product source is included unchanged; the gate's negative controls patch a copy of it.
 *   unit_shim <tmpdir>   -> prints "ok ..." per case, "UNIT PASS" at the end, exit 0 */
#define _GNU_SOURCE
#include <unistd.h>
/* Every read() in the shim goes through unit_read (declared before the product source is included):
 * it lets R4 inject a hook-side change at the exact instant the control thread consumes wake bytes. */
static ssize_t unit_read(int fd, void *buf, size_t n);
#define read unit_read
#include "waa_shim.c"
#undef read
#include <sys/mman.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d %s: ", __func__, __LINE__, #c); printf(__VA_ARGS__); printf("\n"); g_fail = 1; return; } } while (0)

/* ---- recorded BLM-side effects ---------------------------------------------------------- */
static char rec[8192];
static pthread_mutex_t rec_mx = PTHREAD_MUTEX_INITIALIZER;
static void note(const char *fmt, ...)
{
    char b[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&rec_mx);
    if (strlen(rec) + strlen(b) + 2 < sizeof rec) { strcat(rec, b); strcat(rec, " "); }
    pthread_mutex_unlock(&rec_mx);
}
static int has(const char *s) { return strstr(rec, s) != 0; }
static int before(const char *a, const char *b)
{
    const char *x = strstr(rec, a), *y = strstr(rec, b);
    return x && y && x < y;
}
static void (*in_enabled)(void);
static int enabled_sleep_ms;
static void t_enabled(void *p, sDevMgrDeviceInfo *i, void *u)
{
    (void)p; (void)u;
    note("E:%x:%s", i->handle, i->usb_serial);
    void (*f)(void) = in_enabled;
    in_enabled = 0;
    if (f) f();
    if (enabled_sleep_ms) usleep(enabled_sleep_ms * 1000);
    note("Ee:%x", i->handle); /* the BLM callback returned */
}
static void t_disabled(void *p, sDevMgrDeviceInfo *i, void *c, void *u) { (void)p; (void)c; (void)u; note("D:%x:%s", i->handle, i->usb_serial); }
static void t_notify(void *p, sDevMgrDeviceInfo *i, uint32_t up, void *u) { (void)p; (void)i; (void)up; (void)u; }
static void t_cdrp(void *c, uint32_t type, const char *s, uint32_t l, void *u) { (void)c; (void)l; (void)u; note("C:%u:%s", type, s); }
static void t_cdrp2(void *c, uint32_t type, const char *s, uint32_t l, void *u) { (void)c; (void)l; (void)u; note("C2:%u:%s", type, s); }
static void (*in_prev)(void);
static int t_prev(void *u, void *info)
{
    (void)u;
    note("P:%x", ((uint32_t *)info)[0]);
    void (*f)(void) = in_prev;
    in_prev = 0;
    if (f) f();
    return 0;
}
/* fake real functions */
static int start_rc;
static int f_start(void **s, uint8_t *si) { (void)s; note("S:%u", *(uint32_t *)(si + WAA_STARTINFO_DEVINFO)); return start_rc; }
static int f_devconn(void **s, uint8_t *st) { (void)s; note("DC:%u", *(uint32_t *)(st + WAA_DEVCONN_DEVINFO)); return 0; }
static void (*in_update)(void);
static int update_ms;
static int f_update(void **s, waa_update_info *i)
{
    (void)s; (void)i;
    note("U");
    if (update_ms) usleep(update_ms * 1000);
    void (*f)(void) = in_update;
    in_update = 0;
    if (f) f();
    return 0;
}
static int reg_rc = WAA_DEVMGR_OK, en_rc;
static const waa_mirror_cbs *reg_table;
static waa_cdrp_device_cb en_cb;
static int f_register(uint32_t *po, uint32_t m, waa_devmgr_reg *r, void *u) { (void)m; (void)u; if (!reg_rc || reg_rc == WAA_DEVMGR_OK) { reg_table = r->mirror_ctl; *po = 7; } return reg_rc; }
static int f_enable(void *c, uint32_t e, waa_cdrp_device_cb cb, void *u) { (void)c; (void)u; if (!en_rc && e) en_cb = cb; return en_rc; }
static int f_unsub(void *a, void *b, void *c, void *d) { (void)a; (void)b; (void)c; (void)d; note("UNSUB"); return 100; }
static int f_cdrp_set(void *c, uint32_t m, const char *s, uint32_t l, void *cb, void *u) { (void)c; (void)l; (void)cb; (void)u; note("CS:%u:%s", m, s); return 0; }

/* fake libaap_interface session and its global */
static uint8_t *sess;
static uint8_t *volatile g_session_word;
static void dispatch(uint32_t st, uint32_t detail) /* as provide_callback_to_application does */
{
    uint32_t info[2] = {st, detail};
    waa_status_cb cb = *(waa_status_cb *)(sess + WAA_SESS_STATUS_CB);
    cb(0, info);
    dispatch_all(); /* the control thread runs the dispatcher promptly after every change */
}
static uint8_t si_wifi[0x130], si_usb[0x130];
static void *blm_session_storage;
static int H3(uint8_t *si) { blm_session_storage = sess; return aap_start_session(&blm_session_storage, si); }
static sDevMgrDeviceInfo dev_usb_aa, dev_mtp, dev_mtp2;
static void mkdev(sDevMgrDeviceInfo *d, uint32_t type, uint32_t handle, const char *serial)
{
    memset(d, 0, sizeof *d);
    d->type = type; d->handle = handle;
    snprintf(d->usb_serial, sizeof d->usb_serial, "%s", serial);
}
static void attach(sDevMgrDeviceInfo *d) { reg_table->enabled((void *)7, d, (void *)3); dispatch_all(); }
static void detach(sDevMgrDeviceInfo *d) { uint32_t c[2] = {0, 0}; reg_table->disabled((void *)7, d, c, (void *)3); dispatch_all(); }
static void cdrp(uint32_t type, const char *s) { en_cb((void *)5, type, s, (uint32_t)strlen(s), (void *)6); dispatch_all(); }
static const char *why(void) { LOCK(); const char *w = why_not_ready_locked(); UNLOCK(); return w ? w : "ready"; }
static const char *cmd(const char *l) { char b[160]; snprintf(b, sizeof b, "%s", l); handle_line(b); dispatch_all(); return g_last_cmd; }
static uint8_t fake_acm_obj[64] = {[WAA_ACM_INITIALISED] = 1}; /* the BLM's AapConnectionManager */
static void *const fake_acm = fake_acm_obj;
static void noop(void) {}

static void reset(void)
{
    memset(&O, 0, sizeof O);
    memset(&T, 0, sizeof T);
    g_hold_r = g_hold_w = 0;
    g_in_flight = 0;
    g_lst_port = 0;
    g_acm = 0;
    fake_acm_obj[WAA_ACM_INITIALISED] = 1;
    rec[0] = 0;
    in_prev = 0; in_update = 0; update_ms = 0; in_enabled = 0; enabled_sleep_ms = 0; start_rc = 0; reg_rc = WAA_DEVMGR_OK; en_rc = 0;
    g_reg_gen = g_cdrp_gen = 0;
    memset(&g_orig, 0, sizeof g_orig);
    g_cdrp_cb = 0;
    g_prev_status = 0;
    *(waa_status_cb *)(sess + WAA_SESS_STATUS_CB) = t_prev;
    sess[WAA_SESS_CONNECTED] = 1;
    g_session_word = sess;
    waa_mirror_cbs t = {t_enabled, t_disabled, t_notify};
    waa_devmgr_reg r = {0, 0, 0, &t};
    uint32_t proc;
    eDevMgrRegisterProcess(&proc, WAA_DEVMGR_MIRROR_CTL, &r, (void *)3);
    CDRP_ConnectedDeviceSignal_enable((void *)5, 1, t_cdrp, fake_acm);
    rec[0] = 0;
}
/* armed -> accepted -> fake attach -> synthetic start -> CONNECTED */
static int to_active(void)
{
    if (strcmp(cmd("arm 02:00:00:00:00:0a 127.0.0.1 5288 Phone"), "arm-ok")) return 0;
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    if (!has("E:57414101:WAA-02000000000a")) return 0;
    H3(si_wifi);
    dispatch(WAA_ST_CONNECTING, 0);
    dispatch(WAA_ST_CONNECTED, 0);
    return O.state == ST_ACTIVE;
}
static void ok(const char *s) { printf("ok %s\n", s); }

/* ---- R2 ------------------------------------------------------------------------------------ */
static void usb_attach_now(void) { attach(&dev_usb_aa); }
static void wired_start_now(void) { H3(si_usb); }
static void r2_window_usb_attach(void)
{
    reset();
    CHECK(!strcmp(cmd("arm 02:00:00:00:00:0a 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    in_prev = usb_attach_now; /* a USB AA attach between the accept decision and the fake attach */
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    CHECK(!has("E:57414101"), "fake attach posted after a USB attach won: %s", rec);
    CHECK(has("E:2001:USBAOA0001"), "USB attach not delivered: %s", rec);
    CHECK(O.state == ST_IDLE && !O.teardown && !O.detach_pending && O.end_reason == END_USB_AA, "state %d td %d", O.state, O.teardown);
    dispatch_all();
    tick_locked(1); tick_locked(100000);
    CHECK(!has("D:57414101"), "a fake detach followed an attach that never happened: %s", rec);
    ok("R2 USB attach between accept and fake attach: no fake attach, no teardown, USB delivered");
}
static void r2_window_wired_start(void)
{
    reset();
    CHECK(!strcmp(cmd("arm 02:00:00:00:00:0a 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    in_prev = wired_start_now; /* a wired start on the worker between accept and fake attach */
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    CHECK(!has("E:57414101"), "fake attach posted over a wired start: %s", rec);
    CHECK(has("S:1"), "wired start transport: %s", rec);
    CHECK(O.state == ST_IDLE && O.owner == OWN_WIRED && !O.teardown && O.end_reason == END_WIRED, "state %d owner %d", O.state, O.owner);
    CHECK(!strcmp(why(), "wired-session"), "%s", why());
    ok("R2 wired start between accept and fake attach: no fake attach, wired owns, ready=0 (wired-session)");
}
static void r2_late_zero(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    cmd("end");
    CHECK(O.teardown && has("D:57414101"), "end: %s", rec);
    tick_locked(1000); tick_locked(1000 + TEARDOWN_HOLD_MS); /* the old session never answered */
    CHECK(O.unconfirmed && !O.teardown, "unconfirmed %d", O.unconfirmed);
    attach(&dev_usb_aa); /* delivered: wired priority */
    CHECK(has("E:2001:USBAOA0001"), "%s", rec);
    H3(si_usb);
    CHECK(O.owner == OWN_WIRED, "owner %d", O.owner);
    dispatch(WAA_ST_INVALID, 0); /* the earlier wireless session's late terminal status */
    CHECK(O.owner == OWN_WIRED && !O.unconfirmed, "late 0: owner %d unconfirmed %d", O.owner, O.unconfirmed);
    CHECK(!strcmp(why(), "wired-session"), "%s", why());
    dispatch(WAA_ST_CONNECTING, 0);
    dispatch(WAA_ST_CONNECTED, 0);
    dispatch(WAA_ST_DISCONNECTED, 0x118);
    CHECK(O.owner == OWN_WIRED && !strcmp(why(), "wired-session"), "0x300 released the wired record: %s", why());
    dispatch(WAA_ST_INVALID, 0);
    CHECK(O.owner == OWN_NONE && !strcmp(why(), "ready"), "wired terminal: %s", why());
    /* a stray 0 in idle with no unconfirmed attempt changes nothing */
    dispatch(WAA_ST_INVALID, 0);
    CHECK(!strcmp(why(), "ready"), "%s", why());
    /* a 0 while a wired session is up and nothing is unconfirmed: the wired terminal */
    H3(si_usb);
    dispatch(WAA_ST_CONNECTED, 0);
    dispatch(WAA_ST_INVALID, 0);
    CHECK(O.owner == OWN_NONE, "owner %d", O.owner);
    /* a wired session that reports 0x300 but never 0 is released by the fallback timer */
    H3(si_usb);
    dispatch(WAA_ST_DISCONNECTED, 3);
    tick_locked(5000); tick_locked(5000 + TEARDOWN_HOLD_MS);
    CHECK(O.owner == OWN_NONE, "owner %d", O.owner);
    ok("R2 late status 0 during a wired session clears only the unconfirmed flag; 0x300 keeps the wired "
       "record until its 0 (or 10 s)");
}
static void r2_unconfirmed_only_own_attempt(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    cmd("end");
    tick_locked(1000); tick_locked(1000 + TEARDOWN_HOLD_MS);
    CHECK(O.unconfirmed, "x");
    dispatch(WAA_ST_DISCONNECTED, 0x118); /* not terminal */
    CHECK(O.unconfirmed, "0x300 cleared unconfirmed");
    dispatch(WAA_ST_INVALID, 0);
    CHECK(!O.unconfirmed && !strcmp(why(), "ready"), "%s", why());
    ok("R2 unconfirmed cleared only by the attempt's own terminal status");
}
static void r2_wired_during_active(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    attach(&dev_usb_aa); /* USB AA wins: attempt ends, USB attach held until the terminal status */
    CHECK(O.state == ST_IDLE && O.teardown && !has("E:2001"), "%s", rec);
    dispatch(WAA_ST_DISCONNECTED, 0x118);
    dispatch_all();
    CHECK(!has("E:2001"), "USB attach released before the terminal status: %s", rec);
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(before("P:0", "E:2001:USBAOA0001"), "USB attach must follow the old terminal status: %s", rec);
    ok("R2/R3 USB AA during an active session: held until the old session's terminal status, then delivered");
}

/* ---- R3 ------------------------------------------------------------------------------------ */
static void r3_order_and_cancel(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    attach(&dev_mtp);
    cdrp(4, "USBMTP0001");
    attach(&dev_mtp2);
    cdrp(4, "USBMTP0002");
    CHECK(!has("E:2002") && !has("C:4"), "delivered while holding: %s", rec);
    detach(&dev_mtp2);                     /* departs while held: its attach and CDRP store vanish */
    cmd("end");
    dispatch(WAA_ST_DISCONNECTED, 0x118);
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(before("P:0", "E:2002:USBMTP0001") && before("E:2002:USBMTP0001", "C:4:USBMTP0001"),
          "arrival order across sources: %s", rec);
    CHECK(!has("USBMTP0002"), "departed device leaked: %s", rec);
    ok("R3 one ring: devmgr/CDRP arrival order kept; a departed device's attach and CDRP store both cancelled");
}
static void r3_cdrp_cancel_and_reregister(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    cdrp(4, "USBMTP0001");
    cdrp(0, "USBMTP0001");
    cdrp(4, "USBMTP0003");
    CDRP_ConnectedDeviceSignal_enable((void *)5, 1, t_cdrp2, fake_acm); /* re-registration */
    cdrp(4, "USBMTP0004");                                              /* new target */
    en_rc = -1;
    CDRP_ConnectedDeviceSignal_enable((void *)5, 1, t_cdrp, fake_acm);  /* failed: no change */
    en_rc = 0;
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(!has("USBMTP0001"), "CDRP 4+0 must vanish: %s", rec);
    CHECK(!has("USBMTP0003"), "an entry for the old target was delivered: %s", rec);
    CHECK(has("C2:4:USBMTP0004") && !has("C:4:USBMTP0004"), "new target / failed re-registration: %s", rec);
    /* failed second devmgr registration keeps the old target */
    reg_rc = 0x47;
    waa_mirror_cbs t = {0, 0, 0};
    waa_devmgr_reg r = {0, 0, 0, &t};
    uint32_t proc;
    eDevMgrRegisterProcess(&proc, WAA_DEVMGR_MIRROR_CTL, &r, (void *)3);
    CHECK(g_orig.enabled == t_enabled, "a failed registration replaced the target");
    reg_rc = WAA_DEVMGR_OK;
    /* disable deregisters: readiness says so */
    CDRP_ConnectedDeviceSignal_enable((void *)5, 0, t_cdrp2, fake_acm);
    CHECK(!strcmp(why(), "no-cdrp-registration"), "%s", why());
    ok("R3/R5 CDRP 4 then 0 cancel; re-registration invalidates old entries; failed registrations change "
       "nothing; disable is visible in readiness");
}
static void r3_overflow(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    for (int i = 0; i < HOLD_PHYS; i++) cdrp(4, "USBMTP0001");
    CHECK(!has("C:4") && O.state == ST_ACTIVE, "%s", rec);
    attach(&dev_mtp); /* one more: delivered now, attempt ends, wireless unavailable for this boot */
    CHECK(has("E:2002:USBMTP0001") && O.overflow && O.end_reason == END_OVERFLOW, "%s", rec);
    CHECK(has("D:57414101"), "overflow must end the attempt as a cable pull: %s", rec);
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    int n = 0;
    for (const char *p = rec; (p = strstr(p, "C:4:USBMTP0001")); p++) n++;
    CHECK(n == HOLD_PHYS, "held entries delivered %d", n);
    CHECK(!strcmp(why(), "hold-overflow"), "%s", why());
    CHECK(!strcmp(cmd("arm 02:00:00:00:00:0a 127.0.0.1 5288 Phone"), "arm-refused:hold-overflow"), "%s", g_last_cmd);
    ok("R3 overflow: the extra event is delivered (not dropped), the attempt ends, held events follow in "
       "order, ready=0 (hold-overflow) for the rest of the process");
}

/* ---- R5 / R6 ------------------------------------------------------------------------------- */
static void r5_start_error(void)
{
    reset();
    start_rc = 5;
    H3(si_usb);
    CHECK(O.owner == OWN_NONE && !strcmp(why(), "ready"), "immediate error kept the wired claim: %s", why());
    start_rc = 0;
    ok("R5 an immediate aap_start_session error undoes the wired claim");
}
static void lose_to_usb(void) { attach(&dev_usb_aa); }
static void r6_losing_arm(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(!strcmp(why(), "ready") && O.end_reason == END_CONTROL, "%s", why());
    in_update = lose_to_usb; /* a USB AA attach while the IPC runs */
    CHECK(!strcmp(cmd("arm bca:7 127.0.0.1 5288 Other"), "arm-refused:usb-attach"), "%s", g_last_cmd);
    CHECK(!strcmp(O.serial, "WAA-02000000000a") && O.end_reason == END_CONTROL && O.state == ST_IDLE,
          "losing arm published: serial %s end %d", O.serial, O.end_reason);
    ok("R6 a losing arm leaves serial and last result untouched");
}

/* ---- R1 ------------------------------------------------------------------------------------ */
static void *arm_thread(void *u) { (void)u; cmd("arm 02:00:00:00:00:0a 127.0.0.1 5288 Phone"); return 0; }
static void r1_retire(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    attach(&dev_mtp); /* held */
    retire();         /* boundary during an active session */
    CHECK(O.retired && O.state == ST_IDLE && O.end_reason == END_SERVICE_STOP && !O.teardown, "x");
    CHECK(!has("D:57414101"), "a fake callback went into the retiring BLM: %s", rec);
    dispatch_all();
    CHECK(has("E:2002:USBMTP0001"), "held events must flow straight through: %s", rec);
    CHECK(!strcmp(why(), "retired") && !O.obs_session, "%s", why());
    /* after retirement the session object may be freed: nothing may touch it */
    mprotect(sess, 4096, PROT_NONE);
    CHECK(!strcmp(cmd("arm 02:00:00:00:00:0a 127.0.0.1 5288 Phone"), "arm-refused:retired"), "%s", g_last_cmd);
    uint32_t info[2] = {WAA_ST_INVALID, 0};
    status_observer(0, info);
    void *dead = sess;
    aap_start_session(&dead, si_usb);
    aap_start_session(&dead, si_wifi);
    attach(&dev_usb_aa);
    mprotect(sess, 4096, PROT_READ | PROT_WRITE);
    CHECK(has("E:2001:USBAOA0001"), "events after retirement pass through: %s", rec);
    ok("R1 retirement: attempt ended without fake callbacks, held events flushed, arm refused, no session "
       "access afterwards (page protected)");

    /* an unsubscribe that does not come from the BLM's text is forwarded and retires nothing */
    reset();
    uintptr_t blm = g_blm_base;
    g_blm_base = blm + 0x1000;
    RM_CONS_UnsubscribeFromEvent(0, 0, 0, 0);
    g_blm_base = blm;
    CHECK(has("UNSUB") && !O.retired && !strcmp(why(), "ready"), "foreign unsubscribe retired the shim: %s", why());
    ok("R1 an RM_CONS_UnsubscribeFromEvent call from outside the BLM is forwarded and does not retire");

    /* an arm in flight holds the boundary until its IPC returned */
    reset();
    update_ms = 300;
    pthread_t t;
    pthread_create(&t, 0, arm_thread, 0);
    usleep(50 * 1000);
    long long t0 = mono_ms();
    RM_CONS_UnsubscribeFromEvent(0, 0, 0, 0);
    long long waited = mono_ms() - t0;
    pthread_join(t, 0);
    CHECK(waited >= 200 && has("U") && before("U", "UNSUB"), "boundary did not wait for the arm (%lld ms): %s", waited, rec);
    CHECK(!strcmp(why(), "retired") && O.state == ST_IDLE, "%s state %d", why(), O.state);
    ok("R1 an arm in flight completes before the boundary passes; afterwards ready=0 (retired)");
}

/* ---- R4: wake pipe under concurrent changes ------------------------------------------------ */
static volatile int stress_run;
static void *changer(void *u)
{
    unsigned n = (unsigned)(uintptr_t)u;
    for (unsigned i = 0; i < n; i++) {
        LOCK(); O.seq++; UNLOCK();
        wake();
        if (i % 7 == 0) sched_yield();
    }
    return 0;
}
static unsigned state_seq(const char *dir)
{
    char p[160], b[800];
    snprintf(p, sizeof p, "%s/state", dir);
    int fd = open(p, O_RDONLY);
    if (fd < 0) return ~0u;
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    b[n > 0 ? n : 0] = 0;
    const char *s = strstr(b, " seq=");
    return s ? (unsigned)strtoul(s + 5, 0, 10) : ~0u;
}
/* R4, deterministic: a producer change lands exactly while the control thread drains the wake pipe
 * (after it consumed the pending byte(s), before it re-checks its work). The control thread must then
 * still publish a later change that has no other help. The round-1 scheme (a suppression flag cleared
 * before the drain) swallows the injected change's byte in the same drain and keeps the flag set, so
 * the later change writes no byte and the idle thread never wakes: strands every time. */
static volatile int inject_armed;
static ssize_t unit_read(int fd, void *buf, size_t n)
{
    ssize_t r = read(fd, buf, n);
    if (fd == g_wake_r && r > 0 && __sync_bool_compare_and_swap(&inject_armed, 1, 0)) {
        LOCK(); O.seq++; UNLOCK();
        wake();
    }
    return r;
}
static unsigned state_seq(const char *dir);
static int published(const char *dir, int ms_)
{
    long long t0 = mono_ms();
    for (;;) {
        LOCK(); unsigned want = O.seq; UNLOCK();
        if (state_seq(dir) == want) return 1;
        if (mono_ms() - t0 > ms_) return 0;
        usleep(1000);
    }
}
static void r4_drain_window(const char *dir)
{
    for (int round = 0; round < 20; round++) {
        CHECK(published(dir, 2000), "round %d: not idle at start", round);
        usleep(20000);                   /* the control thread is asleep in poll(-1) */
        inject_armed = 1;
        LOCK(); O.seq++; UNLOCK();       /* change A wakes it; change B is injected inside its drain */
        wake();
        CHECK(published(dir, 2000), "round %d: A+B not published", round);
        CHECK(!inject_armed, "round %d: the injection point was not reached", round);
        usleep(20000);
        LOCK(); O.seq++; UNLOCK();       /* change C: only its own wake byte can wake the thread */
        wake();
        CHECK(published(dir, 1000), "round %d: a change after a drain-window change was never published "
              "(lost wakeup)", round);
    }
    ok("R4 a change injected at the drain instant, then one more change: published every time (20 rounds, deterministic)");
}
static void r4_wake(const char *dir)
{
    reset();
    int rounds = 400, stuck = 0;
    for (int r = 0; r < rounds && !stuck; r++) {
        pthread_t a, b;
        pthread_create(&a, 0, changer, (void *)(uintptr_t)(1 + r % 5));
        pthread_create(&b, 0, changer, (void *)(uintptr_t)(1 + r % 3));
        pthread_join(a, 0);
        pthread_join(b, 0);
        LOCK(); unsigned want = O.seq; UNLOCK();
        long long t0 = mono_ms();
        while (state_seq(dir) != want && mono_ms() - t0 < 1000) usleep(200);
        if (state_seq(dir) != want) stuck = r + 1;
    }
    CHECK(!stuck, "round %d: the idle control thread did not publish the last change within 1 s", stuck);
    printf("ok R4 %d rounds of concurrent hook-side changes: the idle control thread published each final "
           "state within 1 s\n", rounds);
}

/* ---- round 3 ------------------------------------------------------------------------------ */
static int count_tok(const char *t)
{
    int n = 0;
    size_t k = strlen(t);
    for (const char *p = rec; (p = strstr(p, t)); p += k)
        if ((p == rec || p[-1] == ' ') && p[k] == ' ') n++;
    return n;
}
static int listen_on(unsigned short *port)
{
    struct sockaddr_in a;
    socklen_t l = sizeof a;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 1) || getsockname(fd, (struct sockaddr *)&a, &l)) return -1;
    *port = ntohs(a.sin_port);
    return fd;
}
static char arm_line[96];
static void *arm_line_thread(void *u) { (void)u; cmd(arm_line); return 0; }
static void t1_listener_once(void)
{
    reset();
    unsigned short port, port2;
    int fd = listen_on(&port);
    CHECK(fd >= 0, "no test listener");
    snprintf(arm_line, sizeof arm_line, "arm 02:00:00:00:00:0a 127.0.0.1 %u Phone", port);
    CHECK(!strcmp(cmd(arm_line), "arm-ok") && count_tok("U") == 1, "first arm: %s %s", g_last_cmd, rec);
    cmd("end");
    for (int i = 0; i < 3; i++) {
        CHECK(!strcmp(cmd(arm_line), "arm-ok"), "%s", g_last_cmd);
        cmd("end");
    }
    CHECK(count_tok("U") == 1, "later arms for the same listener did receiver IPC: %s", rec);
    close(fd); /* the listener is gone: one new IPC */
    CHECK(!strcmp(cmd(arm_line), "arm-ok") && count_tok("U") == 2, "no fallback IPC after the listener vanished: %s", rec);
    cmd("end");
    int fd2 = listen_on(&port2);
    snprintf(arm_line, sizeof arm_line, "arm 02:00:00:00:00:0a 127.0.0.1 %u Phone", port2);
    CHECK(!strcmp(cmd(arm_line), "arm-ok") && count_tok("U") == 3, "new address: %s", rec);
    cmd("end");
    /* a stop while a later arm runs: the arm holds no receiver IPC, so the boundary is not delayed */
    update_ms = 3000;
    pthread_t t;
    pthread_create(&t, 0, arm_line_thread, 0);
    usleep(20 * 1000);
    long long t0 = mono_ms();
    RM_CONS_UnsubscribeFromEvent(0, 0, 0, 0);
    long long waited = mono_ms() - t0;
    pthread_join(t, 0);
    close(fd2);
    CHECK(waited < 500 && count_tok("U") == 3, "the boundary waited %lld ms (IPC %d)", waited, count_tok("U"));
    ok("T1 one listener IPC per address and generation: later arms are local; a vanished listener gets one new IPC; the stop boundary is not delayed by a later arm");
}
static void raw_status(uint32_t st) /* the receiver's status, without the control thread running */
{
    uint32_t info[2] = {st, 0};
    (*(waa_status_cb *)(sess + WAA_SESS_STATUS_CB))(0, info);
}
static void t2_revalidate(void)
{
    reset();
    CHECK(!strcmp(cmd("arm 02:00:00:00:00:0a 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    raw_status(WAA_ST_TCP_ACCEPTED); /* fake attach decided and queued, not yet dispatched */
    reg_table->enabled((void *)7, &dev_usb_aa, (void *)3); /* USB AA phone before the dispatcher runs */
    CHECK(!has("E:2001"), "the USB attach overtook the queued fake attach: %s", rec);
    dispatch_all();
    CHECK(!has("E:57414101") && has("E:2001:USBAOA0001") && !O.teardown && O.state == ST_IDLE,
          "stale fake attach delivered or USB lost: %s", rec);
    ok("T2 a queued fake attach is re-validated at delivery: a USB attach that won meanwhile is delivered in order, the fake one never");
}
static void nested_cdrp(void) { en_cb((void *)5, 4, "USBMTP0003", 10, (void *)6); }
static void end_now(void) { char b[8] = "end"; handle_line(b); }
static void t2_in_flight(void)
{
    reset();
    in_enabled = nested_cdrp; /* a CDRP event arrives while the MTP attach is inside the BLM's callback */
    attach(&dev_mtp);
    CHECK(before("Ee:2002", "C:4:USBMTP0003"), "an event overtook a delivery in flight: %s", rec);
    /* the window after the attach is handed over: an end then owes a detach, delivered after it */
    reset();
    CHECK(!strcmp(cmd("arm 02:00:00:00:00:0a 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    in_enabled = end_now;
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    CHECK(O.teardown && O.detach_pending, "end during the fake attach owes nothing: td %d dp %d", O.teardown, O.detach_pending);
    tick_locked(1); tick_locked(1 + DETACH_HOLD_MS);
    dispatch_all();
    CHECK(before("Ee:57414101", "D:57414101"), "detach before its attach completed: %s", rec);
    ok("T2 one delivery at a time: an event during a callback waits for it; an end during the fake attach's delivery owes a detach that follows it");
}
static void *dispatch_thread(void *u) { (void)u; dispatch_all(); return 0; }
static void t2_retire_drain(void)
{
    reset();
    CHECK(!strcmp(cmd("arm 02:00:00:00:00:0a 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    raw_status(WAA_ST_TCP_ACCEPTED);
    reg_table->enabled((void *)7, &dev_mtp, (void *)3); /* held behind the session */
    enabled_sleep_ms = 300;           /* the fake attach's BLM callback takes 300 ms */
    pthread_t t;
    pthread_create(&t, 0, dispatch_thread, 0);
    usleep(50 * 1000);
    long long t0 = mono_ms();
    retire();
    long long waited = mono_ms() - t0;
    CHECK(waited >= 150 && waited < 1100 && !g_in_flight, "retire did not drain the delivery in flight (%lld ms)", waited);
    pthread_join(t, 0);
    enabled_sleep_ms = 0;
    dispatch_all();
    CHECK(has("E:2002:USBMTP0001") && !has("D:57414101"), "after retirement: %s", rec);
    ok("T2 retirement drains the single delivery in flight (bounded 1 s), drops the shim's own pending events and delivers held physical ones");
}
static void t3_departure_after_delivery(void)
{
    reset();
    attach(&dev_mtp);                 /* idle: delivered */
    CHECK(to_active(), "%s", rec);
    cdrp(4, "USBMTP0001");            /* its CDRP store is held */
    detach(&dev_mtp);                 /* the device leaves: its attach already reached the BLM */
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(has("D:2002:USBMTP0001") && before("C:4:USBMTP0001", "D:2002:USBMTP0001"),
          "a departure of a delivered device was swallowed: %s", rec);
    ok("T3 a departure is swallowed only with a still-queued attach; after a delivered attach it follows the queued CDRP store");
}
static void t4_blm_init(void)
{
    reset();
    fake_acm_obj[WAA_ACM_INITIALISED] = 0; /* ACM::Init has not finished (timers after the CDRP enable) */
    CHECK(!strcmp(why(), "blm-init") && !strcmp(cmd("arm 02:00:00:00:00:0a 127.0.0.1 5288 Phone"), "arm-refused:blm-init"),
          "%s %s", why(), g_last_cmd);
    fake_acm_obj[WAA_ACM_INITIALISED] = 1;
    CHECK(!strcmp(why(), "ready"), "%s", why());
    ok("T4 ready waits for the BLM's AapConnectionManager initialised byte");
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    setvbuf(stdout, 0, _IOLBF, 0);
    pthread_once(&g_once, noop); /* no activation: the harness sets the pinned state itself */
    g_pin = PIN_OK;
    sess = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_iface_bias = (uintptr_t)&g_session_word - WAA_IFACE_G_SESSION;
    Dl_info self; /* the harness plays the BLM: calls from this executable are the BLM's */
    if (!dladdr((void *)main, &self)) return 1;
    g_blm_base = (uintptr_t)self.dli_fbase;
    g_real[R_REGISTER] = (void *)f_register; g_real[R_START] = (void *)f_start; g_real[R_DEVCONN] = (void *)f_devconn;
    g_real[R_CDRP_SET] = (void *)f_cdrp_set; g_real[R_CDRP_CONFIRM] = (void *)f_cdrp_set;
    g_real[R_CDRP_ENABLE] = (void *)f_enable; g_real[R_RM_UNSUB] = (void *)f_unsub; g_real[R_UPDATE] = (void *)f_update;
    g_real[R_SETTINGS] = (void *)f_unsub;
    strcpy((char *)si_usb + WAA_STARTINFO_DEVINFO + WAA_DEVINFO_SERIAL, "USBAOA0001");
    *(uint32_t *)(si_usb + WAA_STARTINFO_DEVINFO) = 1;
    strcpy((char *)si_wifi + WAA_STARTINFO_DEVINFO + WAA_DEVINFO_SERIAL, "WAA-02000000000a");
    *(uint32_t *)(si_wifi + WAA_STARTINFO_DEVINFO) = 1;
    mkdev(&dev_usb_aa, WAA_DEVTYPE_AA, 0x2001, "USBAOA0001");
    mkdev(&dev_mtp, WAA_DEVTYPE_MTP, 0x2002, "USBMTP0001");
    mkdev(&dev_mtp2, WAA_DEVTYPE_MTP, 0x2003, "USBMTP0002");

    r2_window_usb_attach();
    r2_window_wired_start();
    r2_late_zero();
    r2_unconfirmed_only_own_attempt();
    r2_wired_during_active();
    r3_order_and_cancel();
    r3_cdrp_cancel_and_reregister();
    r3_overflow();
    r5_start_error();
    r6_losing_arm();
    r1_retire();
    t1_listener_once();
    t2_revalidate();
    t2_in_flight();
    t2_retire_drain();
    t3_departure_after_delivery();
    t4_blm_init();

    /* R4 with the real control thread on a private directory */
    snprintf(g_dir, sizeof g_dir, "%s", argv[1]);
    int pipefd[2];
    if (pipe(pipefd)) return 1;
    for (int i = 0; i < 2; i++) fcntl(pipefd[i], F_SETFL, O_NONBLOCK);
    char ctl[160];
    snprintf(ctl, sizeof ctl, "%s/ctl", g_dir);
    mkfifo(ctl, 0600);
    int fd = open(ctl, O_RDONLY | O_NONBLOCK), keep = open(ctl, O_WRONLY | O_NONBLOCK);
    (void)keep;
    g_wake_r = pipefd[0];
    g_wake_w = pipefd[1];
    reset();
    pthread_t t;
    pthread_create(&t, 0, control_thread, (void *)(intptr_t)fd);
    r4_drain_window(g_dir);
    r4_wake(g_dir);

    if (g_fail) { printf("UNIT FAIL\n"); return 1; }
    printf("UNIT PASS\n");
    return 0;
}
