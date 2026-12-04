/* Test only (host build). L0: drives the shim's ownership record, hold ring, wake pipe and
 * lifecycle boundary directly, with fake BLM callbacks and fake real functions, through the windows
 * the BLM chain cannot schedule deterministically (waa/shim/README.md, review round 2 R1-R6).
 * The product source is included unchanged; the gate's negative controls patch a copy of it.
 *   unit_shim <tmpdir> <stream-fixture>   -> prints "ok ..." per case, "UNIT PASS" at the end, exit 0
 * (<stream-fixture>: see h12_create_session; gate.py makes it with the installer's derivation) */
#define _GNU_SOURCE
#include <unistd.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <errno.h>
#include <sys/syscall.h>

/* Only the calling fixture thread opts in. The real wait, clock and listener table
 * are used everywhere else, including the physical status-deadline measurement. */
static __thread void (*on_condition_wait)(void), (*on_listener_probe)(void);
static __thread long long status_clock_ms;
static long unit_clock_syscall(long nr, clockid_t clock, struct timespec *ts)
{
    if (status_clock_ms && nr == SYS_clock_gettime && clock == CLOCK_MONOTONIC) {
        ts->tv_sec = status_clock_ms / 1000;
        ts->tv_nsec = (status_clock_ms % 1000) * 1000000;
        return 0;
    }
    return syscall(nr, clock, ts);
}
static int unit_timedwait(pthread_cond_t *cond, pthread_mutex_t *mx, const struct timespec *deadline)
{
    if (on_condition_wait) on_condition_wait();
    if (status_clock_ms) {
        status_clock_ms = (long long)deadline->tv_sec * 1000 + deadline->tv_nsec / 1000000;
        return ETIMEDOUT;
    }
    return pthread_cond_timedwait(cond, mx, deadline);
}
static FILE *unit_fopen(const char *path, const char *mode);
/* Every read() in the shim goes through unit_read (declared before the product source is included):
 * it lets R4 inject a hook-side change at the exact instant the control thread consumes wake bytes. */
static ssize_t unit_read(int fd, void *buf, size_t n);
#define read unit_read
#define syscall unit_clock_syscall
#define pthread_cond_timedwait unit_timedwait
#define fopen unit_fopen
#include "waa_shim.c"
#undef fopen
#undef pthread_cond_timedwait
#undef syscall
#undef read
#include <sys/mman.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

static FILE *unit_fopen(const char *path, const char *mode)
{
    if (on_listener_probe && !strcmp(path, "/proc/net/tcp")) on_listener_probe();
    return fopen(path, mode);
}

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
static int enabled_sleep_ms, private_descriptor;
static void t_enabled(void *p, sDevMgrDeviceInfo *i, void *u)
{
    (void)p; (void)u;
    if (i->handle == FAKE_HANDLE) private_descriptor = !strcmp(i->name, "Android") && !i->bt_mac[0];
    note("E:%x:%s", i->handle, i->usb_serial);
    void (*f)(void) = in_enabled;
    in_enabled = 0;
    if (f) f();
    if (enabled_sleep_ms) usleep(enabled_sleep_ms * 1000);
    note("Ee:%x", i->handle); /* the BLM callback returned */
}
static void t_disabled(void *p, sDevMgrDeviceInfo *i, void *c, void *u)
{
    (void)p; (void)c; (void)u;
    note("D:%x:%s", i->handle, i->usb_serial);
    note("De:%x", i->handle);
}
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
static int t_btpair(void *u, void *ev) { (void)u; (void)ev; note("BTP"); return 0; }
/* fake real functions */
static int start_rc;
static int f_start(void **s, uint8_t *si) { (void)s; note("S:%u", *(uint32_t *)(si + WAA_STARTINFO_DEVINFO)); return start_rc; }
static int f_devconn(void **s, uint8_t *st) { (void)s; note("DC:%u", *(uint32_t *)(st + WAA_DEVCONN_DEVINFO)); return 0; }
static void (*in_update)(void);
static int f_update(void **s, waa_update_info *i)
{
    (void)s; (void)i;
    note("U");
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
/* The control thread's dispatcher while a status callback runs (the status thread never dispatches). */
static volatile int helper_run;
static void *helper_dispatcher(void *u) { (void)u; while (helper_run) { dispatch_all(); usleep(200); } return 0; }
/* AAP_SessionInfo as provide_callback_to_application hands it on: status, detail, the phone's name */
static uint32_t g_info[WAA_SESSINFO_SIZE / 4];
static const char *dispatch_name = "Fixture phone";
static void *session_info(uint32_t st, uint32_t detail)
{
    memset(g_info, 0, sizeof g_info);
    g_info[0] = st; g_info[1] = detail;
    snprintf((char *)g_info + WAA_SESSINFO_NAME, 64, "%s", dispatch_name);
    return g_info;
}
static void dispatch(uint32_t st, uint32_t detail) /* as provide_callback_to_application does */
{
    void *info = session_info(st, detail);
    waa_status_cb cb = *(waa_status_cb *)(sess + WAA_SESS_STATUS_CB);
    pthread_t t;
    helper_run = 1;
    pthread_create(&t, 0, helper_dispatcher, 0);
    cb(0, info);
    helper_run = 0;
    pthread_join(t, 0);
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
/* the worker (H10) picks the command's receiver request up, then the control thread completes it */
static int worker_off; /* the worker is stalled: nothing is picked up */
static const char *cmd(const char *l)
{
    char b[160];
    snprintf(b, sizeof b, "%s", l);
    handle_line(b);
    if (g_cmd.kind != CMD_NONE && !worker_off) worker_service();
    if (g_cmd.kind != CMD_NONE && worker_off) { LOCK(); g_req.posted -= PICKUP_MS; UNLOCK(); }
    poll_command();
    dispatch_all();
    return g_last_cmd;
}
static uint8_t fake_acm_obj[0x200] __attribute__((aligned(4))) = {[WAA_ACM_INITIALISED] = 1}; /* the BLM's AapConnectionManager */
static void *const fake_acm = fake_acm_obj;
static void noop(void) {}

static void reset(void)
{
    memset(&O, 0, sizeof O);
    memset(&T, 0, sizeof T);
    g_hold_r = g_hold_w = 0;
    g_in_flight = 0;
    g_fake_detach_owed = 0;
    g_early_stop = 0;
    g_pub_unsure = 0;
    memset(g_pub_dev, 0, sizeof g_pub_dev);
    memset(g_pub_store, 0, sizeof g_pub_store);
    g_lst_port = 0;
    g_acm = 0;
    memset(&g_req, 0, sizeof g_req);
    memset(&g_cmd, 0, sizeof g_cmd);
    memset(g_cancelled, 0, sizeof g_cancelled);
    worker_off = 0;
    g_prev_btpair = 0;
    *(waa_btpair_cb *)(sess + WAA_SESS_BTPAIR_CB) = t_btpair;
    fake_acm_obj[WAA_ACM_INITIALISED] = 1;
    rec[0] = 0;
    in_prev = 0; in_update = 0; in_enabled = 0; enabled_sleep_ms = 0; start_rc = 0; reg_rc = WAA_DEVMGR_OK; en_rc = 0;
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
    if (strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok")) return 0;
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    if (!has("E:57414101:WAA-BCA10")) return 0;
    H3(si_wifi);
    dispatch(WAA_ST_CONNECTING, 0);
    dispatch(WAA_ST_CONNECTED, 0);
    return O.state == ST_ACTIVE;
}
static void ok(const char *s) { printf("ok %s\n", s); }
static void control_privacy(void)
{
    reset();
    char path[256], rows[2048] = "";
    snprintf(path, sizeof path, "%s/control-test.log", g_dir);
    g_log = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(g_log >= 0, "control log unavailable");
    private_descriptor = 0;
    int refused = !strcmp(cmd("arm 02:00:00:00:00:0a 192.0.2.7 5288 TestDisplay"), "arm-refused:bad-key");
    cmd("end");
    int armed = !strcmp(cmd("arm bca:10 192.0.2.7 5288 TestDisplay"), "arm-ok");
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    cmd("unknown TestDisplay");
    lseek(g_log, 0, SEEK_SET);
    ssize_t bytes = read(g_log, rows, sizeof rows - 1);
    close(g_log); g_log = -1;
    CHECK(refused && armed && has("E:57414101:WAA-BCA10") && private_descriptor && bytes > 0 &&
          !strstr(rows, "192.0.2.7") && !strstr(rows, "02:00:") && !strstr(rows, "TestDisplay") &&
          !strstr(rows, "02000000000a"), "private control identity reached a descriptor or a log");
    ok("control keeps hardware addresses and display names out of stock identity and command logs");
}

/* ---- R2 ------------------------------------------------------------------------------------ */
static void usb_attach_now(void) { attach(&dev_usb_aa); }
static void wired_start_now(void) { H3(si_usb); }
static void r2_window_usb_attach(void)
{
    reset();
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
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
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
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
    CHECK(O.owner == OWN_NONE && !strcmp(why(), "usb-aa-attached"), "wired terminal, phone still on USB: %s", why());
    detach(&dev_usb_aa);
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
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-refused:hold-overflow"), "%s", g_last_cmd);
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
    CHECK(!strcmp(O.serial, "WAA-BCA10") && O.end_reason == END_CONTROL && O.state == ST_IDLE,
          "losing arm published: serial %s end %d", O.serial, O.end_reason);
    ok("R6 a losing arm leaves serial and last result untouched");
}

/* ---- R1 ------------------------------------------------------------------------------------ */
static sem_t update_entered, update_release;
static void wait_event(sem_t *event)
{
    while (sem_wait(event) < 0) if (errno != EINTR) abort();
}
static void hold_update(void)
{
    sem_post(&update_entered);
    wait_event(&update_release);
    note("IPC-return");
}
static void allow_update(void) { sem_post(&update_release); }
static void *run_receiver_worker(void *unused)
{
    (void)unused;
    worker_service();
    sem_post(&update_entered); /* a worker that skipped the update must fail the order check */
    return 0;
}
static int retire_during_update(char *line)
{
    handle_line(line);
    if (!g_req.pending) return 0;
    if (sem_init(&update_entered, 0, 0) || sem_init(&update_release, 0, 0)) abort();
    in_update = hold_update;
    pthread_t worker;
    if (pthread_create(&worker, 0, run_receiver_worker, 0)) abort();
    wait_event(&update_entered); /* The worker is inside the receiver update. */
    on_condition_wait = allow_update;
    RM_CONS_UnsubscribeFromEvent(0, 0, 0, 0);
    on_condition_wait = 0;
    allow_update(); /* let a skipped wait return its worker and report the wrong order */
    pthread_join(worker, 0);
    sem_destroy(&update_entered);
    sem_destroy(&update_release);
    return before("IPC-return", "UNSUB") && poll_command();
}
static void r1_retire(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    attach(&dev_mtp); /* held */
    retire();         /* boundary during an active session */
    CHECK(O.retired && O.state == ST_IDLE && O.end_reason == END_SERVICE_STOP && !O.teardown, "x");
    CHECK(!has("D:57414101"), "a fake callback went into the retiring BLM: %s", rec);
    dispatch_all();
    CHECK(!has("E:2002"), "the held backlog of the retiring generation was replayed: %s", rec);
    CHECK(!strcmp(why(), "retired") && !O.obs_session && !g_acm, "%s acm %p", why(), (void *)g_acm);
    /* after retirement the session object may be freed: nothing may touch it */
    mprotect(sess, 4096, PROT_NONE);
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-refused:retired"), "%s", g_last_cmd);
    uint32_t info[2] = {WAA_ST_INVALID, 0};
    status_observer(0, info);
    void *dead = sess;
    aap_start_session(&dead, si_usb);
    aap_start_session(&dead, si_wifi);
    attach(&dev_usb_aa);
    mprotect(sess, 4096, PROT_READ | PROT_WRITE);
    CHECK(has("E:2001:USBAOA0001"), "events after retirement pass through: %s", rec);
    CDRP_ConnectedDeviceSignal_enable((void *)5, 1, t_cdrp, fake_acm); /* a late H7 */
    CHECK(!g_acm, "a late CDRP registration reinstalled the manager pointer");
    ok("R1/F2 retirement: attempt ended without fake callbacks, held backlog discarded, arm refused, no session "
       "access afterwards (page protected), manager pointer cleared and not reinstalled by a late H7");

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
    char line[] = "arm bca:10 127.0.0.1 5288 Phone";
    CHECK(retire_during_update(line), "boundary passed before the arm IPC returned: %s", rec);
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
static int state_has(const char *dir, const char *kv)
{
    char p[160], b[800];
    snprintf(p, sizeof p, "%s/state", dir);
    int fd = open(p, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    b[n > 0 ? n : 0] = 0;
    return strstr(b, kv) != 0;
}
static const char *pub_dir;
static void wait_published_held(void)
{
    long long t0 = mono_ms();
    while (mono_ms() - t0 < 1000 && !state_has(pub_dir, " why=held-events ")) usleep(1000);
    note("cb-held-published=%d", state_has(pub_dir, " why=held-events "));
}
/* F3c: a slot transition that changes readiness is published; after the callback the file says ready */
static void f3_publication(const char *dir)
{
    pub_dir = dir;
    in_enabled = wait_published_held;
    reg_table->enabled((void *)7, &dev_mtp2, (void *)3); /* direct delivery through the slot */
    long long t0 = mono_ms();
    while (mono_ms() - t0 < 1000 && !state_has(dir, " ready=1 ")) usleep(1000);
    CHECK(has("cb-held-published=1") && state_has(dir, " ready=1 why=- "),
          "the slot release was not published (state file still not ready): %s", rec);
    ok("F3c the in-flight slot is published (held-events during the callback, ready after it) without another event");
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
static void stop_inside_listener_probe(void)
{
    on_listener_probe = 0;
    /* Stop takes this mutex first. If the local probe retained it, report the failed
     * overlap in the caller instead of deadlocking our nested fixture callback. */
    if (pthread_mutex_trylock(&g_arm_mx)) return;
    pthread_mutex_unlock(&g_arm_mx);
    RM_CONS_UnsubscribeFromEvent(0, 0, 0, 0);
    /* Stop has returned inside the local listener check. */
}
static void t1_listener_once(void)
{
    reset();
    unsigned short port, port2;
    int fd = listen_on(&port);
    CHECK(fd >= 0, "no test listener");
    snprintf(arm_line, sizeof arm_line, "arm bca:10 127.0.0.1 %u Phone", port);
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
    snprintf(arm_line, sizeof arm_line, "arm bca:10 127.0.0.1 %u Phone", port2);
    CHECK(!strcmp(cmd(arm_line), "arm-ok") && count_tok("U") == 3, "new address: %s", rec);
    cmd("end");
    /* a stop while a later arm runs: the arm holds no receiver IPC, so the boundary is not delayed */
    on_listener_probe = stop_inside_listener_probe;
    cmd(arm_line);
    on_listener_probe = 0;
    close(fd2);
    CHECK(has("UNSUB") && O.retired && O.state == ST_IDLE && !strcmp(g_last_cmd, "arm-refused:retired")
          && count_tok("U") == 3, "local arm after stop: %s, IPC %d, %s", g_last_cmd, count_tok("U"), rec);
    ok("T1 one listener IPC per address and generation: later arms are local; a vanished listener gets one new IPC; the stop boundary is not delayed by a later arm");
}
static void raw_status(uint32_t st) /* the receiver's status, without the control thread running */
{
    void *info = session_info(st, 0);
    (*(waa_status_cb *)(sess + WAA_SESS_STATUS_CB))(0, info);
}
static void t2_revalidate(void)
{
    reset();
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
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
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    in_enabled = end_now;
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    CHECK(O.teardown && O.detach_pending, "end during the fake attach owes nothing: td %d dp %d", O.teardown, O.detach_pending);
    tick_locked(1); tick_locked(1 + DETACH_HOLD_MS);
    dispatch_all();
    CHECK(before("Ee:57414101", "D:57414101"), "detach before its attach completed: %s", rec);
    ok("T2 one delivery at a time: an event during a callback waits for it; an end during the fake attach's delivery owes a detach that follows it");
}
static void *dispatch_thread(void *u) { (void)u; dispatch_all(); return 0; }
/* F2 drain, deterministic: retirement is started from inside a BLM callback that is in flight; it
 * must not return before that callback has returned, it reports the stall after 1 s and it keeps
 * waiting (never proceeds into a target that may be being destroyed). */
static volatile int retire_returned, retire_started;
static void *retire_thread(void *u) { (void)u; retire_started = 1; retire(); retire_returned = 1; return 0; }
static pthread_t rt;
static void retire_during_callback(void)
{
    pthread_create(&rt, 0, retire_thread, 0);
    long long t0 = mono_ms();
    while (mono_ms() - t0 < 1500 && !retire_returned) usleep(1000); /* past the 1 s report */
    note("cb-retire-returned=%d drain=%d", retire_returned, g_drain_stalled);
}
static void t2_retire_drain(void)
{
    reset();
    retire_returned = retire_started = 0;
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    raw_status(WAA_ST_TCP_ACCEPTED);
    reg_table->enabled((void *)7, &dev_mtp, (void *)3); /* held behind the session */
    in_enabled = retire_during_callback;              /* stop while the fake attach is in flight */
    dispatch_all();
    pthread_join(rt, 0);
    CHECK(has("cb-retire-returned=0 drain=1"), "retirement passed a delivery in flight or did not report it: %s", rec);
    CHECK(retire_returned && !g_in_flight && !g_drain_stalled, "retire did not finish after the callback");
    dispatch_all();
    reg_table->enabled((void *)7, &dev_mtp2, (void *)3); /* native traffic after retirement */
    CHECK(!has("E:2002:USBMTP0001") && has("E:2003:USBMTP0002") && !has("D:57414101"), "after retirement: %s", rec);
    ok("F2 retirement waits for the delivery in flight (reports drain=stalled after 1 s, keeps waiting), drops "
       "the held backlog, and native events afterwards go straight to the BLM");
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
    CHECK(!strcmp(why(), "blm-init") && !strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-refused:blm-init"),
          "%s %s", why(), g_last_cmd);
    fake_acm_obj[WAA_ACM_INITIALISED] = 1;
    CHECK(!strcmp(why(), "ready"), "%s", why());
    ok("T4 ready waits for the BLM's AapConnectionManager initialised byte");
}

/* ---- round 4 ------------------------------------------------------------------------------ */
static void f1_boundary_and_listen(void)
{
    reset();
    unsigned short port;
    int fd = listen_on(&port);
    char l[96];
    snprintf(l, sizeof l, "listen 127.0.0.1 %u", port);
    fake_acm_obj[WAA_ACM_INITIALISED] = 0;
    CHECK(!strcmp(cmd(l), "listen-refused:blm-init") && count_tok("U") == 0, "%s", g_last_cmd);
    fake_acm_obj[WAA_ACM_INITIALISED] = 1;
    CHECK(!strcmp(cmd(l), "listen-ok") && count_tok("U") == 1, "boot-time listen: %s %s", g_last_cmd, rec);
    snprintf(arm_line, sizeof arm_line, "arm bca:10 127.0.0.1 %u Phone", port);
    CHECK(!strcmp(cmd(arm_line), "arm-ok") && count_tok("U") == 1, "the arm after listen did receiver IPC: %s", rec);
    cmd("end");
    close(fd);
    /* the service-stop boundary in ServiceRun's loop: the BLM's SM_SVC_IsRunning returning 0 */
    reset();
    fake_acm_obj[WAA_ACM_INITIALISED] = 0; /* the manager never finished its init */
    CHECK(SM_SVC_IsRunning(0) == 0 && O.retired, "IsRunning=0 from the BLM did not close admission");
    fake_acm_obj[WAA_ACM_INITIALISED] = 1; /* the worker finishes Init later: still retired */
    CHECK(!strcmp(why(), "retired") && !strcmp(cmd(arm_line), "arm-refused:retired"), "%s", g_last_cmd);
    ok("F1 listen creates the generation's listener at boot (later arms local); the BLM's SM_SVC_IsRunning=0 closes "
       "admission even when the manager never set its initialised byte");
}
static void f3_status_after_owed_detach(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    LOCK(); end_locked(END_CONTROL, 0); UNLOCK();  /* another end queued the detach, not yet dispatched */
    long long t0 = mono_ms();
    dispatch(WAA_ST_DISCONNECTED, 0);               /* the receiver's status for that session */
    note("status-wait=%lld", mono_ms() - t0);
    printf("measured: dependent status forwarded %lld ms after its callback entry (detach posted by the dispatcher)\n", mono_ms() - t0);
    CHECK(before("D:57414101", "P:300"), "the status was forwarded before its owed detach was posted: %s", rec);
    ok("F3a a receiver status waits until every owed fake detach (here queued by another end) has been posted");
}

static long long forwarded_at;
static void record_forward(void) { forwarded_at = mono_ms(); }
static void status_deadline(int physical)
{
    reset();
    CHECK(to_active(), "%s", rec);
    LOCK(); end_locked(END_CONTROL, 0); UNLOCK();
    /* No dispatcher until forwarding. A synchronous detach on the status thread is observable
     * even if that thread is suspended after its return. */
    if (!physical) status_clock_ms = 10000;
    forwarded_at = 0;
    in_prev = record_forward;
    long long start = mono_ms();
    raw_status(WAA_ST_DISCONNECTED);
    status_clock_ms = 0;
    CHECK(forwarded_at && !has("D:57414101"), "status did not forward ahead of the pending detach: %s", rec);
    long long elapsed = forwarded_at - start;
    CHECK(physical || elapsed == 2000, "status deadline %lld ms", elapsed);
    dispatch_all();
    CHECK(before("P:300", "De:57414101"), "missing dispatcher detach after status forward: %s", rec);
    if (physical) printf("status-forward-ms %lld\n", elapsed);
    ok("R5-2 the status thread leaves the post to the dispatcher and forwards on its own 2 s monotonic deadline");
}
static volatile int overflow_delivered;
static void *overflow_thread(void *u) { (void)u; reg_table->enabled((void *)7, &dev_mtp2, (void *)3); overflow_delivered = 1; return 0; }
static void slot_busy_overflow(void)
{
    pthread_t t;
    pthread_create(&t, 0, overflow_thread, 0);
    long long t0 = mono_ms();
    while (mono_ms() - t0 < 1000 && !overflow_delivered) usleep(1000);
    note("cb-overflow-delivered=%d", overflow_delivered);
    pthread_detach(t);
}
static void f3_overflow_slot(void)
{
    reset();
    overflow_delivered = 0;
    CHECK(to_active(), "%s", rec);
    for (int i = 0; i < HOLD_PHYS; i++) cdrp(4, "USBMTP0001"); /* queue full of held events */
    cmd("end");                                     /* fake detach queued */
    in_enabled = 0;
    tick_locked(1);
    /* a physical delivery in flight (retire not involved): occupy the slot with a direct callback */
    LOCK(); O.teardown = 0; UNLOCK();
    in_enabled = slot_busy_overflow;
    LOCK(); struct held h; memset(&h, 0, sizeof h); h.kind = K_ATTACH; h.proc = (void *)7; h.user = (void *)3;
    memcpy(&h.info, &dev_usb_aa, sizeof h.info); h.gen = g_reg_gen;
    take_slot_locked(); UNLOCK();
    t_enabled(0, &h.info, 0);                       /* inside it: an overflowing event arrives */
    flight_done(K_ATTACH);
    long long t0 = mono_ms();
    while (mono_ms() - t0 < 2000 && !overflow_delivered) usleep(1000);
    CHECK(has("cb-overflow-delivered=0") && overflow_delivered && before("Ee:2001", "E:2003"),
          "the overflow path claimed an occupied slot: %s", rec);
    ok("F3b overflow never claims an occupied in-flight slot: the extra event waits for the delivery in flight");
}
static void f4_pairing(void)
{
    /* delivered attach + held duplicate + removal: the removal must reach the BLM */
    reset();
    attach(&dev_mtp);
    CHECK(to_active(), "%s", rec);
    attach(&dev_mtp);                  /* duplicate, held */
    detach(&dev_mtp);
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(has("D:2002:USBMTP0001"), "the only departure of a published device was swallowed: %s", rec);
    /* reused handle, different serial: an old delayed removal does not cancel the new held attach */
    reset();
    attach(&dev_mtp);                  /* handle 0x2002 serial USBMTP0001 published */
    CHECK(to_active(), "%s", rec);
    sDevMgrDeviceInfo other;
    mkdev(&other, WAA_DEVTYPE_MTP, 0x2002, "USBMTP0009"); /* new device on the recycled handle */
    attach(&other);                    /* held */
    detach(&dev_mtp);                  /* the old device's removal, delayed */
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(has("E:2002:USBMTP0009") && has("D:2002:USBMTP0001"), "reused handle: %s", rec);
    /* same serial on another handle (unpublished): its removal cancels only its own attach */
    reset();
    attach(&dev_mtp);                  /* 0x2002/USBMTP0001 published */
    CHECK(to_active(), "%s", rec);
    sDevMgrDeviceInfo twin;
    mkdev(&twin, WAA_DEVTYPE_MTP, 0x2004, "USBMTP0001");
    attach(&twin);
    detach(&twin);                     /* wholly unpublished: both vanish */
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(!has("E:2004") && !has("D:2004"), "unpublished twin: %s", rec);
    /* two unpublished devices on a quickly recycled handle: the first one's removal takes only its own */
    reset();
    CHECK(to_active(), "%s", rec);
    sDevMgrDeviceInfo a1, b1;
    mkdev(&a1, WAA_DEVTYPE_MTP, 0x2006, "USBMTP0006");
    mkdev(&b1, WAA_DEVTYPE_MTP, 0x2006, "USBMTP0007");
    attach(&a1);
    attach(&b1);
    detach(&a1);
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(!has("USBMTP0006") && has("E:2006:USBMTP0007"), "recycled handle, both unpublished: %s", rec);
    /* delivered type 4 + queued repeat + type 0: the 0 must reach the BLM after the repeat */
    reset();
    cdrp(4, "USBMTP0005");             /* idle: delivered */
    CHECK(to_active(), "%s", rec);
    cdrp(4, "USBMTP0005");             /* repeat, held */
    cdrp(0, "USBMTP0005");
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(before("C:4:USBMTP0005 ", "C:0:USBMTP0005") && count_tok("C:4:USBMTP0005") == 2, "type 4/0: %s", rec);
    ok("F4 departures are swallowed only for a wholly unpublished lifetime: delivered duplicate, reused handle, "
       "same serial on another handle, delivered 4 + queued 4 + 0");
}

/* R5-1: a native event waiting for the slot on a full queue when retirement happens is discarded with
 * the backlog (never takes the slot after retirement returned) */
static volatile int r51_retired_seen;
static void *r51_retire_thread(void *u) { (void)u; retire(); return 0; }
static void r51_in_callback(void)
{
    pthread_t t, r;
    overflow_delivered = 0;
    pthread_create(&t, 0, overflow_thread, 0);       /* full queue: it waits for this slot */
    usleep(100 * 1000);
    pthread_create(&r, 0, r51_retire_thread, 0);    /* the stop: marks retired, then drains */
    long long t0 = mono_ms();
    while (mono_ms() - t0 < 500 && !O.retired) usleep(1000);
    r51_retired_seen = O.retired;
    pthread_detach(t);
    pthread_detach(r);
}
static void r5_overflow_waiter_retired(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    for (int i = 0; i < HOLD_PHYS; i++) cdrp(4, "USBMTP0001");
    LOCK(); struct held h; memset(&h, 0, sizeof h); h.kind = K_ATTACH; h.gen = g_reg_gen;
    memcpy(&h.info, &dev_usb_aa, sizeof h.info); take_slot_locked(); UNLOCK();
    in_enabled = r51_in_callback;
    t_enabled(0, &h.info, 0);                        /* an in-flight callback */
    flight_done(K_ATTACH);
    long long t0 = mono_ms();
    while (mono_ms() - t0 < 2000 && !overflow_delivered) usleep(1000);
    usleep(100 * 1000);
    CHECK(r51_retired_seen && overflow_delivered && !has("E:2003"), "a retained event took the slot after retirement: %s", rec);
    ok("R5-1 an overflow waiter re-checks retirement under the reservation lock and is discarded with the backlog");
}
static void r5_ambiguous_identity(void)
{
    /* two queued identities on a recycled handle, a serial-less removal: nothing ambiguous is cancelled */
    reset();
    CHECK(to_active(), "%s", rec);
    sDevMgrDeviceInfo a1, b1, gone;
    mkdev(&a1, WAA_DEVTYPE_MTP, 0x2008, "USBMTP0008");
    mkdev(&b1, WAA_DEVTYPE_MTP, 0x2008, "USBMTP0018");
    mkdev(&gone, WAA_DEVTYPE_MTP, 0x2008, "");
    attach(&a1);
    attach(&b1);
    detach(&gone);
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(has("E:2008:USBMTP0008") && has("E:2008:USBMTP0018") && has("D:2008:"), "serial-less removal: %s", rec);
    /* a full publication table: a later duplicate's removal is delivered */
    reset();
    sDevMgrDeviceInfo d[PUB_SLOTS + 1];
    for (int i = 0; i <= PUB_SLOTS; i++) {
        char sn[16];
        snprintf(sn, sizeof sn, "USBP%04d", i);
        mkdev(&d[i], WAA_DEVTYPE_MTP, 0x3000 + (uint32_t)i, sn);
        attach(&d[i]);                             /* idle: delivered; the ninth is not recorded */
    }
    CHECK(to_active(), "%s", rec);
    attach(&d[PUB_SLOTS]);                          /* duplicate, held */
    detach(&d[PUB_SLOTS]);
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(has("D:3008:USBP0008"), "a full table suppressed a published device's removal: %s", rec);
    ok("R5-3 uncertain identity (no serial) or a full publication table: the departure is delivered, nothing is cancelled");
}
static void r5_early_stop(void)
{
    reset();
    g_pin = PIN_PENDING;                            /* the shim is not activated yet */
    CHECK(SM_SVC_IsRunning(0) == 0 && !O.retired, "x");
    publish_pin_ok();                               /* a later H1/H7 activates it */
    CHECK(O.retired && !strcmp(why(), "retired") && !strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-refused:retired"),
          "activation after an early stop came up live: %s %s", why(), g_last_cmd);
    ok("R5-4 a stop seen by the BLM's service loop before activation is remembered: activation comes up retired");
}


/* ---- adversarial round 1 (adv1/TRIAGE.md A1-A8) ------------------------------------------- */
static void *f_signal(const char *p, const char *i, const char *m) { (void)p; (void)i; note("SIG:%s", m); return (void *)1; }
static unsigned live_entries(void) { unsigned n = 0; LOCK(); for (unsigned i = g_hold_r; i != g_hold_w; i++) n += !g_hold[i % HOLD_SLOTS].dead; UNLOCK(); return n; }
static void *stalled_retire(void *u) { (void)u; retire(); return 0; }
static void a1_request_on_worker(void)
{
    reset();
    unsigned short port;
    int fd = listen_on(&port);
    char l[96];
    snprintf(l, sizeof l, "listen 127.0.0.1 %u", port);
    unsigned seq0 = g_cmd_seq;
    handle_line(l); /* the control thread defers; it makes no receiver call itself */
    CHECK(g_cmd.kind == CMD_LISTEN && g_cmd_seq == seq0 && count_tok("U") == 0, "listen answered or called on the control thread: %s", rec);
    CHECK(!poll_command(), "completed before the worker ran");
    worker_service(); /* jciAAPA's worker (SM_SVC_HandlePing job) */
    CHECK(count_tok("U") == 1 && poll_command() && g_cmd_seq == seq0 + 1 && !strcmp(g_last_cmd, "listen-ok"), "%s %s", g_last_cmd, rec);
    snprintf(arm_line, sizeof arm_line, "arm bca:10 127.0.0.1 %u Phone", port);
    CHECK(!strcmp(cmd(arm_line), "arm-ok") && count_tok("U") == 1, "arm after listen not local: %s", rec);
    cmd("end");
    close(fd);
    /* the worker never picks the request up (stalled): withdrawn after 2 s, a later ping runs nothing */
    reset();
    worker_off = 1;
    CHECK(!strcmp(cmd("listen 127.0.0.1 5288"), "listen-refused:worker-busy") && !g_req.pending, "%s", g_last_cmd);
    worker_off = 0;
    worker_service();
    CHECK(count_tok("U") == 0, "a withdrawn request ran: %s", rec);
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    cmd("end");
    /* retirement withdraws a pending request and waits for a running one */
    reset();
    char b[64] = "listen 127.0.0.1 5288";
    handle_line(b);
    retire();
    CHECK(poll_command() && !strcmp(g_last_cmd, "listen-refused:retired") && count_tok("U") == 0, "%s %s", g_last_cmd, rec);
    reset();
    snprintf(b, sizeof b, "listen 127.0.0.1 5288");
    CHECK(retire_during_update(b) && !strcmp(g_last_cmd, "listen-ok"),
          "boundary passed before the listen IPC returned: %s %s", rec, g_last_cmd);
    /* a request that finds no AAP session (the worker checks it again) */
    reset();
    snprintf(b, sizeof b, "listen 127.0.0.1 5288");
    handle_line(b);
    sess[WAA_SESS_CONNECTED] = 0;
    worker_service();
    CHECK(poll_command() && !strcmp(g_last_cmd, "listen-refused:no-aap-session") && count_tok("U") == 0, "%s", g_last_cmd);
    ok("A1 the receiver request runs on jciAAPA's worker only (the control thread defers the reply); not picked up in 2 s -> "
       "worker-busy and withdrawn; retirement withdraws a pending request and waits for a running one");
}
static void a2_start_error(void)
{
    reset();
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    start_rc = 0x109;
    H3(si_wifi);
    start_rc = 0;
    CHECK(O.state == ST_IDLE && O.end_reason == END_START_ERROR && O.end_detail == 0x109 && !O.teardown && !O.unconfirmed,
          "state %s end %s td %d", state_name[O.state], end_name[O.end_reason], O.teardown);
    dispatch_all();
    CHECK(before("S:2", "D:57414101"), "no fake detach after the failed start: %s", rec);
    CHECK(!strcmp(why(), "ready"), "%s", why());
    for (long long t = 1; t < 60000; t += 500) tick_locked(t);
    CHECK(!strcmp(why(), "ready") && !O.unconfirmed && !strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok"),
          "%s %s", why(), g_last_cmd);
    cmd("end");
    /* an unconfirmed end is cleared by a later session's progress (one receiver session at a time) */
    reset();
    CHECK(to_active(), "%s", rec);
    cmd("end");
    tick_locked(1000); tick_locked(1000 + TEARDOWN_HOLD_MS);
    CHECK(O.unconfirmed, "x");
    attach(&dev_usb_aa); H3(si_usb);
    dispatch(WAA_ST_CONNECTING, 0); dispatch(WAA_ST_CONNECTED, 0);
    detach(&dev_usb_aa);
    dispatch(WAA_ST_INVALID, 0);
    CHECK(!O.unconfirmed && !strcmp(why(), "ready"), "after a full wired session: %s", why());
    ok("A2 a failed own start ends the attempt at once (start-error 0x109), queues the fake detach, owes no status; "
       "cleanup=unconfirmed clears with a later session's progress");
}
static void a3_usb_aa_present(void)
{
    reset();
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    attach(&dev_usb_aa); /* USB wins; its wired start is still queued on the worker */
    CHECK(!strcmp(why(), "usb-aa-attached"), "%s", why());
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-refused:usb-aa-attached"), "%s", g_last_cmd);
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    CHECK(!has("E:57414101"), "a fake device over the pending wired start: %s", rec);
    detach(&dev_usb_aa);
    CHECK(!strcmp(why(), "ready"), "%s", why());
    ok("A3 ready=0 (usb-aa-attached) while a published USB AA device is present: no arm, no fake device over its start");
}
static void a4_hold_compaction(void)
{
    reset();
    CHECK(to_active(), "%s", rec);
    int n = 0;
    for (; n < 40 && !O.overflow; n++) {
        attach(&dev_mtp); cdrp(4, "USBMTP0001");
        detach(&dev_mtp); cdrp(0, "USBMTP0001");
    }
    CHECK(!O.overflow && O.state == ST_ACTIVE && live_entries() == 0, "after %d cycles: overflow %d state %s live %u", n,
          O.overflow, state_name[O.state], live_entries());
    /* a live entry with dead ones behind it: room is counted in live entries */
    for (int i = 0; i < 20; i++) { attach(&dev_mtp2); detach(&dev_mtp2); } /* cancelled pairs */
    attach(&dev_mtp);
    for (int i = 0; i < 40; i++) { attach(&dev_mtp2); detach(&dev_mtp2); }
    CHECK(!O.overflow && live_entries() == 1, "overflow %d live %u", O.overflow, live_entries());
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    dispatch_all();
    CHECK(has("E:2002:USBMTP0001") && !has("E:2003"), "%s", rec);
    ok("A4 40 plug cycles (devmgr detach before CDRP 0) hold nothing; room counts live entries, dead ones are compacted");
}
static void a5_event_time(void)
{
    reset();
    uint32_t w = g_ring_w;
    uint32_t start = (uint32_t)mono_ms();
    g_ring[w & 63].t = start - 1; /* An omitted stamp must fail, including at clock wrap. */
    attach(&dev_mtp); /* idle: delivered directly */
    uint32_t end = (uint32_t)mono_ms();
    int direct = 0, okt = 0;
    for (uint32_t i = w; i != g_ring_w; i++) {
        struct ev *e = &g_ring[i & 63];
        if (e->code == EV_DIRECT && e->a == (K_ATTACH | WAA_DEVTYPE_MTP << 8) && e->b == 0x2002) {
            direct = 1;
            okt = e->t - start <= end - start; /* ring timestamps wrap at 32 bits */
        }
    }
    CHECK(direct && okt, "direct delivery not logged with its own time (direct %d time %d)", direct, okt);
    w = g_ring_w;
    H3(si_usb);
    int res = 0;
    for (uint32_t i = w; i != g_ring_w; i++) res |= g_ring[i & 63].code == EV_START_RESULT;
    CHECK(res, "no start result event");
    ok("A5 ring events carry their own monotonic time; direct physical deliveries and every start result are logged");
}
static void a6_aap_session(void)
{
    reset();
    sess[WAA_SESS_CONNECTED] = 0;
    worker_service();
    CHECK(!O.aap_session && !strcmp(cmd("listen 127.0.0.1 5288"), "listen-refused:no-aap-session"), "%s", g_last_cmd);
    unsigned seq = O.seq;
    sess[WAA_SESS_CONNECTED] = 1;
    worker_service();
    CHECK(O.aap_session && O.seq != seq, "the session's availability edge was not published");
    CHECK(!strcmp(cmd("listen 127.0.0.1 5288"), "listen-ok"), "%s", g_last_cmd);
    ok("A6 aap_session follows the AAP session's availability (sampled on the worker) so a refused listen can be retried on its edge");
}
static void a7_log_rotation(const char *dir)
{
    char p[160];
    snprintf(p, sizeof p, "%s/log", dir);
    unlink(p);
    g_log = open(p, O_WRONLY | O_CREAT | O_APPEND, 0600);
    lg("FIRST-LINE of the session\n");
    char pad[200];
    memset(pad, 'x', sizeof pad - 2); pad[sizeof pad - 2] = '\n'; pad[sizeof pad - 1] = 0;
    for (int i = 0; i < 1000; i++) lg("%s", pad);
    struct stat a, b;
    char q[160];
    snprintf(q, sizeof q, "%s/log.1", dir);
    int fd = open(q, O_RDONLY);
    char head[64] = "";
    if (fd >= 0) { ssize_t n = read(fd, head, sizeof head - 1); head[n > 0 ? n : 0] = 0; close(fd); }
    CHECK(!stat(p, &a) && !stat(q, &b) && a.st_size <= LOG_ROTATE + 400 && b.st_size <= LOG_ROTATE + 400 && strstr(head, "FIRST-LINE"),
          "rotation: log %ld log.1 %ld head '%.30s'", (long)a.st_size, (long)b.st_size, head);
    close(g_log);
    g_log = -1;
    ok("A7 the log rotates once (log.1) at 128 KiB: the session's beginning survives, total stays bounded");
}
static void a8_activation(void)
{
    reset();
    g_real[R_SIGNAL] = (void *)f_signal;
    CHECK(to_active(), "%s", rec);
    CHECK(!O.activated && !O.pairreq && !O.btstart, "x");
    JCIDBUS_signal_create("/com/jci/aapa", "com.jci.aapa", "BTPairingRequest");
    CHECK(!O.btstart, "a pairing-request signal counted as StartBtConnection");
    JCIDBUS_signal_create("/com/jci/aapa", "com.jci.aapa", "StartBtConnection"); /* after the video sink setup */
    CHECK(O.btstart && has("SIG:StartBtConnection"), "StartBtConnection not latched: %s", rec);
    (*(waa_btpair_cb *)(sess + WAA_SESS_BTPAIR_CB))(0, 0); /* the phone's pairing request */
    CHECK(O.pairreq && has("BTP"), "pairing request not seen or not forwarded: %s", rec);
    JCIDBUS_signal_create("/com/jci/aapa", "com.jci.aapa", "NotifyStatusMenuInfo");
    CHECK(!O.activated, "another signal counted as activation");
    JCIDBUS_signal_create("/com/jci/aapa", "com.jci.aapa", "NotifyBTConnectionComplete");
    CHECK(O.activated && has("SIG:NotifyBTConnectionComplete"), "activation not seen: %s", rec);
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    CHECK(O.activated && O.pairreq && O.btstart, "fields must describe the ended attempt until the next one");
    CHECK(!strcmp(cmd("arm bca:10 127.0.0.1 5288 Phone"), "arm-ok"), "%s", g_last_cmd);
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    CHECK(!O.activated && !O.pairreq && !O.btstart, "not reset at the next attempt's start");
    cmd("end");
    dispatch(WAA_ST_INVALID, 0);
    /* a wired session's activation is not the wireless attempt's */
    reset();
    g_real[R_SIGNAL] = (void *)f_signal;
    attach(&dev_usb_aa); H3(si_usb); dispatch(WAA_ST_CONNECTED, 0);
    (*(waa_btpair_cb *)(sess + WAA_SESS_BTPAIR_CB))(0, 0);
    JCIDBUS_signal_create("/com/jci/aapa", "com.jci.aapa", "NotifyBTConnectionComplete");
    JCIDBUS_signal_create("/com/jci/aapa", "com.jci.aapa", "StartBtConnection");
    CHECK(!O.activated && !O.pairreq && !O.btstart, "a wired session set the wireless fields");
    ok("A8 pairreq/activated/btstart: set by the current wireless attempt's pairing request, NotifyBTConnectionComplete and StartBtConnection only, "
       "kept after its end, reset at the next attempt's start, never set by a wired session");
}

/* adv2 J2: the ping hook tests the cached BLM segment range, not dladdr per ping */
static void j2_blm_range(void)
{
    reset();
    Dl_info self;
    CHECK(dladdr((void *)j2_blm_range, &self), "dladdr");
    char b[64] = "listen 127.0.0.1 5288";
    handle_line(b);
    g_blm_lo = (uintptr_t)self.dli_fbase + 0x100000; g_blm_hi = g_blm_lo + 0x1000; /* not the caller */
    SM_SVC_HandlePing(0);
    CHECK(!poll_command() && count_tok("U") == 0, "a ping from outside the BLM range ran the request: %s", rec);
    g_blm_lo = (uintptr_t)self.dli_fbase; g_blm_hi = (uintptr_t)j2_blm_range + 0x10000; /* the caller */
    SM_SVC_HandlePing(0);
    CHECK(poll_command() && count_tok("U") == 1 && !strcmp(g_last_cmd, "listen-ok"), "%s %s", g_last_cmd, rec);
    g_blm_lo = g_blm_hi = 0;
    ok("J2 the worker hook accepts only calls from the BLM's cached segment range");
}

/* ---- R: recovery after an unexpected end (CONTROL.md v3.7) --------------------------------------
 * The BLM's objects and getters are fakes with the stock semantics (waa_abi.h); the real ones run in the
 * BLM chain (chain `recover`). The next aap_send_key_input is the oem stand-in (as libpatch on the car);
 * libaap_interface's is f_key. */
extern char standin_keys[512];
static uint8_t rx_proc_obj[16], rx_vm_obj[16], rx_am_obj[32], rx_bt_obj[32] __attribute__((aligned(4)));
static int rx_vfocus, rx_mfocus, rx_playing;
static void *rx_f_proc(void) { note("PROC"); return rx_proc_obj; }
static void *rx_f_video(void *p) { return p == rx_proc_obj ? rx_vm_obj : 0; }
static void *rx_f_audio(void *p) { return p == rx_proc_obj ? rx_am_obj : 0; }
static void *rx_f_bt(void *p) { return p == rx_proc_obj ? rx_bt_obj : 0; }
static unsigned rx_f_vfocus(void *o) { return o == rx_vm_obj && rx_vfocus; }
static unsigned rx_f_mfocus(void *o) { return o == rx_am_obj && rx_mfocus; }
static unsigned rx_f_playing(void *o) { return o == rx_am_obj && rx_playing; }
static void rx_key(int code, int down)
{
    uint32_t ev[3] = {WAA_KEY_TYPE, (uint32_t)code, 0};
    ((uint8_t *)ev)[WAA_KEY_DOWN] = (uint8_t)down;
    aap_send_key_input(0, ev);
}
static int rx_play_now; /* the stock's immediate PLAY inside ResumeLastMode (+0x14 == 1, +0xf set) */
static void rx_f_resume(void *cm, unsigned v, unsigned a, int b)
{
    note("RES:%u:%u:%d:%s", v, a, b, cm == fake_acm ? "acm" : "?");
    if (a && rx_play_now) { rx_key(WAA_KEY_MEDIA_PLAY, 1); rx_key(WAA_KEY_MEDIA_PLAY, 0); }
}
static int f_key(void **s, void *ev)
{
    (void)s;
    note("K:%u:%u", ((uint32_t *)ev)[1], ((uint8_t *)ev)[WAA_KEY_DOWN]);
    return 0;
}
static void rx_acc(int v) { *(int *)(fake_acm_obj + WAA_ACM_ACC) = v; }
static int rx_count(const char *t)
{
    int n = 0;
    for (const char *p = rec; (p = strstr(p, t)); p++) n++;
    return n;
}
static void rx_on(int vfocus, int mfocus, int playing)
{
    reset();
    g_real[R_SIGNAL] = (void *)f_signal;
    g_real[R_KEY] = (void *)f_key;
    g_rx.proc = rx_f_proc; g_rx.video = rx_f_video; g_rx.audio = rx_f_audio; g_rx.bt = rx_f_bt;
    g_rx.video_focus = rx_f_vfocus; g_rx.media_focus = rx_f_mfocus; g_rx.media_playing = rx_f_playing;
    g_rx.resume = rx_f_resume;
    memset(&R, 0, sizeof R);
    memset(rx_bt_obj, 0, sizeof rx_bt_obj);
    rx_vfocus = vfocus; rx_mfocus = mfocus; rx_playing = playing;
    rx_play_now = 1;
    rx_acc(2); /* ACC on (the constructor's 2; 1 keeps the stock resume info) */
    dispatch_name = "Fixture phone";
    standin_keys[0] = 0;
}
/* one wireless session of `key` up to the BLM's activation (H11), then the worker's next ping (H10) */
static int rx_session(const char *key, int activate)
{
    char l[96];
    snprintf(l, sizeof l, "arm %s 127.0.0.1 5288 Phone", key);
    if (strcmp(cmd(l), "arm-ok")) return 0;
    dispatch(WAA_ST_TCP_ACCEPTED, 0);
    snprintf((char *)si_wifi + WAA_STARTINFO_DEVINFO + WAA_DEVINFO_SERIAL, WAA_DEVINFO_FIELD, "%s", O.serial);
    H3(si_wifi);
    dispatch(WAA_ST_CONNECTING, 0);
    dispatch(WAA_ST_CONNECTED, 0);
    if (activate) JCIDBUS_signal_create("/com/jci/aapa", "com.jci.aapa", "NotifyBTConnectionComplete");
    worker_service();
    return O.state == ST_ACTIVE && O.activated == activate;
}
static void rx_end(uint32_t st, uint32_t detail) /* the receiver ends the session, then its terminal status */
{
    dispatch(st, detail);
    if (st) dispatch(WAA_ST_INVALID, 0);
}
static void rx_resume_and_one_play_pair(void)
{
    rx_on(1, 1, 1);
    CHECK(rx_session("bca:10", 1), "%s", rec);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    CHECK(R.latched && R.v == 1 && R.a == 1 && !strcmp(why(), "ready"), "latch %d v %d a %d why %s", R.latched, R.v, R.a, why());
    CHECK(!has("RES:"), "resumed at the end: %s", rec);
    rec[0] = 0;
    CHECK(rx_session("bca:10", 1), "%s", rec);
    worker_service(); /* later pings: once per latch */
    CHECK(count_tok("RES:1:1:0:acm") == 1 && !R.latched, "resume calls: %s", rec);
    CHECK(count_tok("K:126:1") == 1 && count_tok("K:126:0") == 1 && !standin_keys[0] && R.win == W_CLOSED,
          "the stock's immediate PLAY pair must reach libaap_interface once: %s | next: %s", rec, standin_keys);
    rx_key(WAA_KEY_MEDIA_PLAY, 1); rx_key(WAA_KEY_MEDIA_PLAY, 0); /* a later stock PLAY (retry timer) */
    rx_key(3, 1); rx_key(3, 0);                                   /* HOME */
    CHECK(count_tok("K:126:1") == 1 && !strcmp(standin_keys, "126:1 126:0 3:1 3:0 "),
          "after the pair every key event goes to the next definition: %s | next: %s", rec, standin_keys);
    /* the rows: no phone identity, the latched V/A, the call and the pair */
    char p[200];
    snprintf(p, sizeof p, "%s/rows.log", g_dir);
    unlink(p);
    g_log = open(p, O_WRONLY | O_CREAT | O_APPEND, 0600);
    R.row_latch = 1; /* the latch's row was drained above with the others: write all three */
    R.row_resume = 1; R.row_play = 1;
    log_recovery();
    close(g_log); g_log = -1;
    char rows[1024] = "";
    int fd = open(p, O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, rows, sizeof rows - 1) : -1;
    if (fd >= 0) close(fd);
    rows[n > 0 ? n : 0] = 0;
    CHECK(strstr(rows, "recover-latch end=ping v=1 a=1 media_focus=1 playing=1 acc=2 -> resume owed") &&
          strstr(rows, "recover-resume called v=1 a=1 after_ms=") && strstr(rows, "phone=same play_window=open") &&
          strstr(rows, "recover-play closed=pair passed=pair down_rc=0 up_rc=0") && !strstr(rows, "02:00") &&
          !strstr(rows, "WAA-") && !strstr(rows, "Fixture"), "rows: %s", rows);
    ok("RX1 an activated wireless session ended by the ping watchdog (0x10f) with the picture and playing media: "
       "the same phone's next activation gets ResumeLastMode(manager, 1, 1, false) on the worker once; exactly one "
       "PLAY pair reaches libaap_interface, every later key event the next definition; rows without the phone's identity");
}
static void rx_deferred_play(void)
{
    rx_on(1, 1, 1);
    rx_play_now = 0; /* the stock defers the PLAY (+0x14 != 1 or +0xf == 0) */
    CHECK(rx_session("bca:10", 1), "%s", rec);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    CHECK(rx_session("bca:10", 1) && count_tok("RES:1:1:0:acm") == 1 && R.win == W_OPEN, "%s", rec);
    rx_key(3, 1); rx_key(3, 0);               /* another key first: not the PLAY */
    rx_key(WAA_KEY_MEDIA_PLAY, 0);            /* an up edge alone never opens anything */
    rx_key(WAA_KEY_MEDIA_PLAY, 1); rx_key(WAA_KEY_MEDIA_PLAY, 0); /* the deferred PLAY (timer / media status) */
    rx_key(WAA_KEY_MEDIA_PLAY, 1); rx_key(WAA_KEY_MEDIA_PLAY, 0);
    CHECK(count_tok("K:126:1") == 1 && count_tok("K:126:0") == 1 && !strcmp(standin_keys, "3:1 3:0 126:0 126:1 126:0 "),
          "%s | next: %s", rec, standin_keys);
    /* a PLAY from outside the BLM never uses the window */
    rx_on(1, 1, 1);
    rx_play_now = 0;
    rx_session("bca:10", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    rx_session("bca:10", 1);
    Dl_info self;
    dladdr((void *)rx_deferred_play, &self);
    g_blm_lo = (uintptr_t)self.dli_fbase + 0x100000; g_blm_hi = g_blm_lo + 0x1000;
    rx_key(WAA_KEY_MEDIA_PLAY, 1); rx_key(WAA_KEY_MEDIA_PLAY, 0);
    g_blm_lo = g_blm_hi = 0;
    CHECK(!has("K:126") && !strcmp(standin_keys, "126:1 126:0 ") && R.win == W_OPEN, "%s | next: %s", rec, standin_keys);
    /* the window's 15 s bound */
    R.win_until = mono_ms() - 1;
    rx_key(WAA_KEY_MEDIA_PLAY, 1); rx_key(WAA_KEY_MEDIA_PLAY, 0);
    CHECK(!has("K:126"), "a PLAY after the window's bound passed: %s", rec);
    LOCK(); rx_tick_locked(mono_ms()); UNLOCK();
    CHECK(R.win == W_CLOSED && !strcmp(R.play_why, "timeout"), "the window did not close at its bound");
    ok("RX2 a deferred PLAY (timer or the phone's media status, any later key event first) passes once inside the "
       "window; a PLAY not from the BLM, or after the window's 15 s, goes to the next definition");
}
static void rx_no_play_without_media(void)
{
    const int cases[][3] = {{1, 1, 0}, {1, 0, 1}, {0, 1, 1}, {0, 0, 0}};
    const char *want[] = {"RES:1:0:0:acm", "RES:1:0:0:acm", "RES:0:1:0:acm", 0};
    for (int i = 0; i < 4; i++) {
        rx_on(cases[i][0], cases[i][1], cases[i][2]);
        CHECK(rx_session("bca:10", 1), "%s", rec);
        rx_end(WAA_ST_DISCONNECTED, 0x10f);
        rec[0] = 0;
        rx_session("bca:10", 1);
        rx_key(WAA_KEY_MEDIA_PLAY, 1); rx_key(WAA_KEY_MEDIA_PLAY, 0);
        if (want[i])
            CHECK(count_tok(want[i]) == 1 && rx_count("RES:") == 1, "case %d: %s", i, rec);
        else
            CHECK(!has("RES:") && !R.latched && R.row_latch, "case %d: V=0 A=0 must resume nothing: %s", i, rec);
        if (i < 2) CHECK(!has("K:126") && !strcmp(standin_keys, "126:1 126:0 ") && R.win == W_CLOSED,
                         "case %d: a PLAY without A passed: %s | %s", i, rec, standin_keys);
    }
    ok("RX3 paused media or no media focus: the projection only (ResumeLastMode(1, 0)), no PLAY window; the media alone: "
       "(0, 1); neither: no call");
}
/* codex s203 P1: the daemon ends a dead session for the same phone's redial (F1) with end-resume */
static void rx_redial_end(void)
{
    rx_on(1, 1, 1);
    CHECK(rx_session("bca:10", 1), "%s", rec);
    cmd("end-resume");
    CHECK(R.latched && R.v == 1 && R.a == 1 && !strcmp(R.end_why, "redial"), "latch %d v %d a %d", R.latched, R.v, R.a);
    rx_end(WAA_ST_DISCONNECTED, 0x10f); /* the receiver's late ping end keeps the latch (no second snapshot) */
    CHECK(R.latched && !has("RES:"), "%s", rec);
    rec[0] = 0;
    CHECK(rx_session("bca:10", 1), "%s", rec);
    worker_service();
    CHECK(count_tok("RES:1:1:0:acm") == 1 && !R.latched, "resume calls: %s", rec);
    /* a ping end first, then the daemon's end-resume: the ping's latch stays */
    rx_on(1, 0, 0);
    rx_session("bca:10", 1);
    dispatch(WAA_ST_DISCONNECTED, 0x10f);
    CHECK(R.latched && !strcmp(R.end_why, "ping"), "%s", rec);
    cmd("end-resume");
    dispatch(WAA_ST_INVALID, 0);
    CHECK(R.latched && R.v == 1 && R.a == 0 && !strcmp(R.end_why, "ping"), "ping latch lost: %s", rec);
    /* a plain end still owes nothing */
    rx_on(1, 1, 1);
    rx_session("bca:10", 1);
    cmd("end");
    CHECK(!R.latched, "plain end latched");
    /* ACC state 1 keeps the stock resume info: no latch on end-resume either */
    rx_on(1, 1, 1);
    rx_session("bca:10", 1);
    rx_acc(1);
    cmd("end-resume");
    CHECK(!R.latched, "end-resume latched with ACC 1");
    ok("RX7 the daemon's end-resume (F1 redial) latches like a ping end, keeps an earlier ping latch, resumes once; "
       "plain end and ACC 1 latch nothing");
}
static void rx_only_the_ping_end(void)
{
    struct { uint32_t st, detail; int acc, activated; const char *what; } c[] = {
        {WAA_ST_DISCONNECTED, 0x118, 2, 1, "socket lost (the phone's close or the receive timeout)"},
        {WAA_ST_DISCONNECTED, 0x3, 2, 1, "before authentication"},
        {WAA_ST_INVALID, 0, 2, 1, "session stopped"},
        {WAA_ST_DISCONNECTED, 0x10f, 1, 1, "ACC state 1 (the stock keeps its own resume info)"},
        {WAA_ST_DISCONNECTED, 0x10f, 2, 0, "never activated"}};
    for (unsigned i = 0; i < sizeof c / sizeof *c; i++) {
        rx_on(1, 1, 1);
        CHECK(rx_session("bca:10", c[i].activated), "%s", rec);
        rx_acc(c[i].acc);
        rec[0] = 0;
        rx_end(c[i].st, c[i].detail);
        rx_acc(2);
        rx_session("bca:10", 1);
        /* the getters are read only at a ping end (before the lock: the shim's own state decides afterwards) */
        CHECK(!R.latched && !has("RES:") && (c[i].detail == 0x10f || !has("PROC")), "%s: %s", c[i].what, rec);
    }
    /* the daemon's `end` (and a USB AA phone) ends the attempt first: its later 0x10f is not the attempt's */
    rx_on(1, 1, 1);
    rx_session("bca:10", 1);
    cmd("end");
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    rec[0] = 0;
    rx_session("bca:10", 1);
    CHECK(!has("RES:"), "a controlled end latched: %s", rec);
    ok("RX4 only the ping watchdog's end (0x300/0x10f) of an activated wireless session with ACC state != 1 latches; "
       "0x118, 0x3, a stop, a daemon end, an unactivated session: nothing");
}
static void rx_cancels(void)
{
    /* another phone (another BCA slot), and the same slot reporting another device name */
    rx_on(1, 1, 1);
    rx_session("bca:1", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    rec[0] = 0;
    rx_session("bca:2", 1);
    CHECK(!has("RES:") && !R.latched && R.row_resume && !strcmp(R.resume_why, "other-phone") && !R.same, "%s", rec);
    rx_on(1, 1, 1);
    rx_session("bca:1", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    dispatch_name = "Other phone";
    rec[0] = 0;
    rx_session("bca:1", 1);
    CHECK(!has("RES:") && !strcmp(R.resume_why, "other-phone"), "%s", rec);
    /* a wired session */
    rx_on(1, 1, 1);
    rx_session("bca:10", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    attach(&dev_usb_aa); H3(si_usb);
    CHECK(!R.latched && !strcmp(R.resume_why, "wired"), "a wired start did not cancel");
    /* the ignition (ACC) changes after the end: seen by the control thread, and at the resume */
    rx_on(1, 1, 1);
    rx_session("bca:10", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    rx_acc(3);
    LOCK(); rx_tick_locked(mono_ms()); UNLOCK();
    CHECK(!R.latched && !strcmp(R.resume_why, "ignition"), "tick: %s", R.resume_why ? R.resume_why : "-");
    rx_on(1, 1, 1);
    rx_session("bca:10", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    rx_acc(3);
    rx_session("bca:10", 1);
    CHECK(!has("RES:") && !strcmp(R.resume_why, "ignition"), "resume: %s", rec);
    /* an active hands-free call */
    rx_on(1, 1, 1);
    rx_session("bca:10", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    *(uint32_t *)(rx_bt_obj + WAA_BT_HF_CALL) = 1;
    rx_session("bca:10", 1);
    CHECK(!has("RES:") && !strcmp(R.resume_why, "call"), "%s", rec);
    /* the 45 s bound, at the resume and on the control thread */
    rx_on(1, 1, 1);
    rx_session("bca:10", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    R.t -= RESUME_MS + 1;
    rx_session("bca:10", 1);
    CHECK(!has("RES:") && !strcmp(R.resume_why, "timeout"), "%s", rec);
    rx_on(1, 1, 1);
    rx_session("bca:10", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    R.t -= RESUME_MS + 1;
    LOCK(); rx_tick_locked(mono_ms()); UNLOCK();
    CHECK(!R.latched && !strcmp(R.resume_why, "timeout"), "tick timeout");
    /* the window: closed by the resumed session's end, a wired start or the daemon's end before any PLAY; a down
     * edge that passed keeps it for its up edge */
    rx_on(1, 1, 1);
    rx_play_now = 0;
    rx_session("bca:10", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    rx_session("bca:10", 1);
    cmd("end");
    rx_key(WAA_KEY_MEDIA_PLAY, 1); rx_key(WAA_KEY_MEDIA_PLAY, 0);
    CHECK(!has("K:126") && R.win == W_CLOSED && !strcmp(R.play_why, "end"), "%s", rec);
    rx_on(1, 1, 1);
    rx_play_now = 0;
    rx_session("bca:10", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    rx_session("bca:10", 1);
    rx_key(WAA_KEY_MEDIA_PLAY, 1);
    cmd("end");
    rx_key(WAA_KEY_MEDIA_PLAY, 0);
    CHECK(count_tok("K:126:1") == 1 && count_tok("K:126:0") == 1, "the up edge of a passed down edge: %s", rec);
    ok("RX5 cancelled: another BCA slot or device name (phone=other), a wired start, an ACC change (control thread or "
       "resume), a hands-free call, more than 45 s; the window closes before its PLAY on the session's end, a daemon end "
       "or a wired start, never between the down and the up edge");
}
static void rx_fingerprint(void)
{
    static uint32_t image[0xc0000 / 4];
    for (unsigned i = 0; i < sizeof g_rx_pins / sizeof *g_rx_pins; i++) image[g_rx_pins[i].at / 4] = g_rx_pins[i].word;
    rx_on(1, 1, 1);
    memset(&g_rx, 0, sizeof g_rx);
    rx_resolve((uintptr_t)image);
    CHECK(g_rx.resume == (void *)((uintptr_t)image + WAA_BLM_RESUME) && !g_rx_off, "the pinned words did not resolve");
    image[0x79570 / 4] ^= 1;
    memset(&g_rx, 0, sizeof g_rx);
    rx_resolve((uintptr_t)image);
    CHECK(!g_rx.resume && !g_rx.proc && g_rx_off && !strcmp(g_rx_off, "fingerprint"), "a changed word left the feature on");
    rx_session("bca:10", 1);
    rx_end(WAA_ST_DISCONNECTED, 0x10f);
    rx_session("bca:10", 1);
    rx_key(WAA_KEY_MEDIA_PLAY, 1); rx_key(WAA_KEY_MEDIA_PLAY, 0);
    CHECK(!R.latched && !has("RES:") && !has("PROC") && !has("K:126") && !strcmp(standin_keys, "126:1 126:0 "),
          "feature off: %s | %s", rec, standin_keys);
    ok("RX6 any changed instruction word at the offsets the recovery uses: the feature is off (no getter, no resume, "
       "every key event to the next definition)");
}

/* ---- H12: the stream-mode decision table (CONTROL.md v3.6) ------------------------------------
 * dir: a fixture made by the gate with the REAL installer derivation (waa/tests/stream_derive.py):
 * live.xml (the stock UCP attribute file) and aap-ucp.aac.xml derived from it. */
extern int standin_calls, standin_rc;
extern char standin_path[256];
static char h12_dir[160], h12_live[192];
static void h12_put(const char *name, const char *from, mode_t mode)
{
    char a[256], b[256], buf[70000];
    snprintf(a, sizeof a, "%s/%s", h12_dir, from);
    snprintf(b, sizeof b, "%s/persist/%s", h12_dir, name);
    unlink(b);
    int in = open(a, O_RDONLY), out = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ssize_t n = in >= 0 ? read(in, buf, sizeof buf) : -1;
    if (n > 0 && write(out, buf, (size_t)n) != n) n = -1;
    close(in); close(out);
    chmod(b, mode);
    if (n <= 0) { printf("FAIL h12 fixture %s\n", a); g_fail = 1; }
}
static void h12_write(const char *path, const char *data, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write(fd, data, n) != (ssize_t)n) g_fail = 1;
    if (fd >= 0) close(fd);
}
/* Recompute the body hash without touching the recorded live source hash. */
static void h12_rehash(char *file)
{
    char *header = strstr(file, "<!-- waa-derived ");
    char *end = strchr(header, '\n') + 1;
    char *digest = strstr(header, "body-sha256=") + strlen("body-sha256=");
    char body[70000], hash[65];
    size_t before = (size_t)(header - file);
    memcpy(body, file, before);
    strcpy(body + before, end);
    waa_sha256_bytes(body, strlen(body), hash);
    memcpy(digest, hash, 64);
}
static void h12_mode(const char *text)
{
    char p[256];
    snprintf(p, sizeof p, "%s/persist/stream-mode", h12_dir);
    unlink(p);
    if (text) h12_write(p, text, strlen(text));
}
static void h12_clear(void)
{
    char p[256];
    const char *names[] = {"aap-ucp.aac.xml", "aap-ucp.aac60.xml", "stream-mode"};
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) { snprintf(p, sizeof p, "%s/persist/%s", h12_dir, names[i]); unlink(p); }
}
/* One decision through the exported hook, as the BLM makes it: the path the oem stand-in (the next
 * object, as libpatch on the car) received, and the decision's reason. */
static const char *h12_call(const char *xml, const char **why)
{
    memset(&g_cs, 0, sizeof g_cs);
    standin_calls = 0;
    standin_path[0] = 0;
    void *s = 0;
    int r = aap_create_session(xml, 0, (void *)1, &s);
    *why = g_cs.state ? g_cs.why : "(none)";
    return standin_calls == 1 && r == 0 ? standin_path : "(not chained once)";
}
/* A new jciAAPA decision goes through H12 and the normal log writer. A retry must
 * keep the chosen path and must not produce a second trial row. */
static void h12_trial_case(const char *path, const char *expected_row)
{
    const char *why;
    const char *got = h12_call(h12_live, &why);
    CHECK(!strcmp(got, path), "got %s (%s), expected %s for %s", got, why, path, expected_row);
    FILE *log = tmpfile();
    CHECK(log, "trial log");
    g_log = fileno(log);
    log_create_session();
    void *s = NULL;
    aap_create_session(h12_live, 0, NULL, &s);
    log_create_session();
    g_log = -1;
    rewind(log);
    char row[512] = "";
    int rows = 0, matched = 0;
    while (fgets(row, sizeof row, log)) {
        if (strstr(row, " fps_trial ")) rows++;
        if (strstr(row, expected_row)) matched++;
    }
    fclose(log);
    CHECK(rows == 1 && matched == 1 && !strcmp(standin_path, path), "expected one %s", expected_row);
}

static void h12_fps_trial(const char *dir, const char *persist, const char *aac)
{
    char marker[160], count[256], aac60[256];
    snprintf(marker, sizeof marker, "%s/fps-trial-boot", g_dir);
    snprintf(count, sizeof count, "%s/fps-trial-count", persist);
    snprintf(aac60, sizeof aac60, "%s/aap-ucp.aac60.xml", persist);
    unlink(marker);
    unlink(count);
    snprintf(h12_live, sizeof h12_live, "%s/live.xml", dir);
    h12_mode("aac\n");
    h12_put("aap-ucp.aac.xml", "aap-ucp.aac.xml", 0600);
    h12_put("aap-ucp.aac60.xml", "aap-ucp.aac60.xml", 0600);
    h12_trial_case(aac, " fps_trial boot=1 want=30 used=30 reason=ok\n");
    h12_trial_case(aac, " fps_trial boot=1 want=30 used=30 reason=ok\n");
    unlink(marker); /* a CMU reboot clears tmpfs but keeps the installed files */
    h12_trial_case(aac60, " fps_trial boot=2 want=60 used=60 reason=ok\n");
    h12_trial_case(aac60, " fps_trial boot=2 want=60 used=60 reason=ok\n");
    h12_mode("stock\n");
    h12_trial_case(h12_live, " fps_trial boot=2 want=60 used=stock reason=mode-stock\n");
    h12_mode("aac\n");
    chmod(aac60, 0620);
    h12_trial_case(aac, " fps_trial boot=2 want=60 used=30 reason=derived-unsafe/ok\n");
    h12_put("aap-ucp.aac60.xml", "aap-ucp.aac.xml", 0600);
    h12_trial_case(aac, " fps_trial boot=2 want=60 used=30 reason=derived-mode/ok\n");
    h12_put("aap-ucp.aac60.xml", "30-as-60.xml", 0600);
    h12_trial_case(aac, " fps_trial boot=2 want=60 used=30 reason=derived-corrupt/ok\n");
    unlink(aac60);
    h12_trial_case(aac, " fps_trial boot=2 want=60 used=30 reason=derived-absent/ok\n");
    unlink(aac);
    h12_trial_case(h12_live, " fps_trial boot=2 want=60 used=stock reason=derived-absent/derived-absent\n");

    snprintf(h12_live, sizeof h12_live, "%s/oem-live.xml", dir);
    h12_put("aap-ucp.aac.xml", "oem-derived.xml", 0600);
    h12_put("aap-ucp.aac60.xml", "aap-ucp.aac60.xml", 0600); /* different live source */
    h12_trial_case(aac, " fps_trial boot=2 want=60 used=30 reason=source-changed/ok\n");
    h12_put("aap-ucp.aac60.xml", "oem-60.xml", 0600);
    h12_trial_case(aac60, " fps_trial boot=2 want=60 used=60 reason=ok\n");
    h12_put("aap-ucp.aac60.xml", "oem-60-rehashed.xml", 0600);
    h12_trial_case(aac, " fps_trial boot=2 want=60 used=30 reason=derived-corrupt/ok\n");
    snprintf(h12_live, sizeof h12_live, "%s/nested-fps-live.xml", dir);
    h12_put("aap-ucp.aac60.xml", "nested-fps-60.xml", 0600);
    h12_trial_case(h12_live, " fps_trial boot=2 want=60 used=stock reason=derived-corrupt/source-changed\n");
    snprintf(h12_live, sizeof h12_live, "%s/nested-depth-live.xml", dir);
    h12_put("aap-ucp.aac60.xml", "nested-depth-60.xml", 0600);
    h12_trial_case(h12_live, " fps_trial boot=2 want=60 used=stock reason=derived-corrupt/source-changed\n");

    snprintf(h12_live, sizeof h12_live, "%s/oem-live.xml", dir);
    h12_put("aap-ucp.aac60.xml", "oem-60.xml", 0600);
    /* A process killed after publishing its tmpfs marker still owes the flash write. */
    h12_write(count, "1\n", 2);
    h12_trial_case(aac60, " fps_trial boot=2 want=60 used=60 reason=ok\n");
    unlink(marker);
    h12_trial_case(aac, " fps_trial boot=3 want=30 used=30 reason=ok\n");
    unlink(aac);
    h12_trial_case(h12_live, " fps_trial boot=3 want=30 used=stock reason=derived-absent\n");
    h12_put("aap-ucp.aac.xml", "oem-derived.xml", 0600);
    unlink(marker);
    h12_write(count, "12x\n", 4);
    h12_trial_case(aac, " fps_trial boot=1 want=30 used=30 reason=ok\n");
    unlink(marker);
    h12_trial_case(aac60, " fps_trial boot=2 want=60 used=60 reason=ok\n");
    unlink(marker);
    unlink(count);
    if (!g_fail) ok("H12 fps_trial: 30/60/30 across boots, stable on restart, verified 60 -> 30 -> stock, corrupt counter recovers");
}
static void h12_create_session(const char *dir)
{
    reset();
    snprintf(h12_dir, sizeof h12_dir, "%s", dir);
    snprintf(h12_live, sizeof h12_live, "%s/live.xml", dir);
    char persist[200], d_aac[256], p[256];
    snprintf(persist, sizeof persist, "%s/persist", dir);
    mkdir(persist, 0700);
    snprintf(g_stream_dir, sizeof g_stream_dir, "%s", persist);
    g_xml_map[0].stock = h12_live;
    snprintf(d_aac, sizeof d_aac, "%s/aap-ucp.aac.xml", persist);
    const char *why, *got;
    struct { const char *mode; int put; const char *want_path, *want_why; const char *what; } rows[] = {
        {0, 1, h12_live, "mode-absent", "no stream-mode file (TURN OFF, REMOVE, an older install): stock"},
        {"stock\n", 1, h12_live, "mode-stock", "stream-mode stock (the daemon's fallback): stock"},
        {"aac30\n", 1, h12_live, "mode-invalid", "an unknown mode: stock"},
        {"aac\n", 0, h12_live, "derived-absent", "aac without its derived file: stock"},
        {"aac\n", 1, d_aac, "ok", "aac with its valid derived file: the derived path"},
        {"aac", 1, d_aac, "ok", "aac without a newline"},
        {"aac\nmisses=1\n", 1, d_aac, "ok", "a second line (the daemon's own record) does not change the mode"},
    };
    for (unsigned i = 0; i < sizeof rows / sizeof *rows; i++) {
        h12_clear();
        h12_mode(rows[i].mode);
        if (rows[i].put) h12_put("aap-ucp.aac.xml", "aap-ucp.aac.xml", 0600);
        got = h12_call(h12_live, &why);
        CHECK(!strcmp(got, rows[i].want_path) && !strcmp(why, rows[i].want_why), "row %u (%s): got %s why=%s", i, rows[i].what, got, why);
    }
    {   /* the mode file: group/other-writable, a symbolic link, a FIFO (must not block the BLM's init) */
        char m[256], t[256];
        snprintf(m, sizeof m, "%s/stream-mode", persist);
        h12_clear(); h12_put("aap-ucp.aac.xml", "aap-ucp.aac.xml", 0600);
        h12_mode("aac\n"); chmod(m, 0620);
        got = h12_call(h12_live, &why);
        CHECK(!strcmp(got, h12_live) && !strcmp(why, "mode-invalid"), "group-writable mode file: %s %s", got, why);
        h12_mode(0);
        snprintf(t, sizeof t, "%s/mode-target", dir);
        h12_write(t, "aac\n", 4);
        CHECK(!symlink(t, m), "symlink");
        got = h12_call(h12_live, &why);
        CHECK(!strcmp(got, h12_live) && !strcmp(why, "mode-invalid"), "linked mode file: %s %s", got, why);
        unlink(m);
        CHECK(!mkfifo(m, 0600), "mkfifo");
        long long t0 = mono_ms();
        got = h12_call(h12_live, &why);
        CHECK(!strcmp(got, h12_live) && !strcmp(why, "mode-invalid") && mono_ms() - t0 < 200,
              "FIFO mode file: %s %s after %lld ms", got, why, mono_ms() - t0);
        unlink(m);
        h12_mode("aac\n");
        CHECK(!mkfifo(d_aac, 0600) || (unlink(d_aac), !mkfifo(d_aac, 0600)), "mkfifo");
        t0 = mono_ms();
        got = h12_call(h12_live, &why);
        CHECK(!strcmp(got, h12_live) && !strcmp(why, "derived-unsafe") && mono_ms() - t0 < 200,
              "FIFO derived file: %s %s after %lld ms", got, why, mono_ms() - t0);
        unlink(d_aac);
    }
    /* unsafe or damaged derived files and a changed live file: stock */
    {   /* the damaged variants, made from the real derived file */
        char a[256], b[256], buf[70000];
        snprintf(a, sizeof a, "%s/aap-ucp.aac.xml", dir);
        int in = open(a, O_RDONLY);
        ssize_t n = read(in, buf, sizeof buf);
        close(in);
        CHECK(n > 600 && n < (ssize_t)sizeof buf, "fixture size %zd", n);
        buf[n] = 0;
        char *media = strstr(buf, "<bps>16</bps>");
        CHECK(media != NULL, "no audio sample depth in the derived fixture");
        media[6] = '4'; /* change an unrelated setting without changing the layout */
        h12_rehash(buf);
        snprintf(b, sizeof b, "%s/changed-body.xml", dir);
        h12_write(b, buf, (size_t)n);
        /* Reload the genuine installer output for the existing damage cases. */
        in = open(a, O_RDONLY);
        CHECK(read(in, buf, sizeof buf) == n, "reload derived fixture");
        close(in);
        snprintf(b, sizeof b, "%s/truncated.xml", dir);
        h12_write(b, buf, (size_t)n - 40);
        snprintf(b, sizeof b, "%s/small.xml", dir);
        h12_write(b, buf, 200);
        char *m = strstr(buf, "<!-- waa-derived mode=aac ");
        CHECK(m != 0, "no header in the derived fixture");
        memcpy(m + 22, "pcm", 3); /* the header says another mode; the body is intact */
        snprintf(b, sizeof b, "%s/othermode.xml", dir);
        h12_write(b, buf, (size_t)n);
        memcpy(m + 22, "aac", 3);
        buf[n - 100] ^= 0x20;
        snprintf(b, sizeof b, "%s/flipped.xml", dir);
        h12_write(b, buf, (size_t)n);
    }
    struct { const char *from; mode_t mode; int link; const char *want_why; } bad[] = {
        {"aap-ucp.aac.xml", 0620, 0, "derived-unsafe"},  /* group-writable */
        {"aap-ucp.aac.xml", 0602, 0, "derived-unsafe"},  /* other-writable */
        {"aap-ucp.aac.xml", 0600, 1, "derived-unsafe"},  /* a symbolic link to a valid file */
        {"truncated.xml", 0600, 0, "derived-corrupt"},   /* a power cut while it was written */
        {"flipped.xml", 0600, 0, "derived-corrupt"},     /* one body byte changed */
        {"small.xml", 0600, 0, "derived-unsafe"},        /* below 256 bytes */
        {"v166.xml", 0600, 0, "derived-corrupt"},        /* valid old header and hashes, 60 fps */
        {"changed-body.xml", 0600, 0, "derived-corrupt"}, /* recomputed hash after another edit */
        {"othermode.xml", 0600, 0, "derived-mode"},      /* its header names another mode */
    };
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
        h12_clear();
        h12_mode("aac\n");
        if (bad[i].link) {
            snprintf(p, sizeof p, "%s/aap-ucp.aac.xml", dir);
            CHECK(!symlink(p, d_aac), "symlink");
        } else h12_put("aap-ucp.aac.xml", bad[i].from, bad[i].mode);
        got = h12_call(h12_live, &why);
        CHECK(!strcmp(got, h12_live) && !strcmp(why, bad[i].want_why), "bad %u (%s): got %s why=%s", i, bad[i].from, got, why);
    }
    h12_clear();
    h12_mode("aac\n");
    h12_put("aap-ucp.aac.xml", "aap-ucp.aac.xml", 0600);
    {   /* an AA touch reinstall rewrote /etc: the header's source hash no longer matches */
        char keep[256];
        snprintf(keep, sizeof keep, "%s.keep", h12_live);
        CHECK(!link(h12_live, keep), "link");
        unlink(h12_live);
        int in = open(keep, O_RDONLY), out = open(h12_live, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        char buf[70000];
        ssize_t n = read(in, buf, sizeof buf);
        CHECK(n > 0 && write(out, buf, (size_t)n) == n && write(out, "\n", 1) == 1, "copy");
        close(in); close(out);
        got = h12_call(h12_live, &why);
        rename(keep, h12_live);
        CHECK(!strcmp(got, h12_live) && !strcmp(why, "source-changed"), "changed live file: got %s why=%s", got, why);
    }
    got = h12_call("/etc/aap_system_attributes_OTHER.xml", &why);
    CHECK(!strcmp(got, "/etc/aap_system_attributes_OTHER.xml") && !strcmp(why, "unknown-path"), "unknown path: %s %s", got, why);
    /* the semantics of the chain: the bytes the next object can open are the derived file's */
    got = h12_call(h12_live, &why);
    {
        char a[256], x[70000], y[70000];
        snprintf(a, sizeof a, "%s/aap-ucp.aac.xml", dir);
        int f1 = open(got, O_RDONLY), f2 = open(a, O_RDONLY);
        ssize_t n1 = read(f1, x, sizeof x), n2 = read(f2, y, sizeof y);
        close(f1); close(f2);
        CHECK(n1 > 0 && n1 == n2 && !memcmp(x, y, (size_t)n1) && strstr(x, "AAC_LC_48KHZ_2"),
              "the next object did not receive the derived bytes (%s)", got);
    }
    /* the decision is taken once per process (= per CMU start): a retry (0x104) reuses it, and a
     * mode change inside the start changes nothing */
    memset(&g_cs, 0, sizeof g_cs);
    void *s = 0;
    standin_calls = 0;
    aap_create_session(h12_live, 0, (void *)1, &s);
    h12_mode("stock\n");
    aap_create_session(h12_live, 0, (void *)1, &s);
    CHECK(standin_calls == 2 && !strcmp(standin_path, d_aac), "retry: calls %d path %s", standin_calls, standin_path);
    /* one log row per decision */
    snprintf(p, sizeof p, "%s/h12.log", dir);
    g_log = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    log_create_session();
    log_create_session();
    close(g_log);
    g_log = -1;
    char row[512] = "";
    int fd = open(p, O_RDONLY);
    ssize_t n = read(fd, row, sizeof row - 1);
    close(fd);
    row[n > 0 ? n : 0] = 0;
    CHECK(strstr(row, "create-session xml=derived mode=aac why=ok\n") && !strstr(strstr(row, "create-session") + 1, "create-session"),
          "log rows: %s", row);
    /* not the pinned BLM's call: the caller's path, no decision */
    Dl_info self;
    dladdr((void *)h12_create_session, &self);
    g_blm_lo = (uintptr_t)self.dli_fbase + 0x100000; g_blm_hi = g_blm_lo + 0x1000;
    got = h12_call(h12_live, &why);
    g_blm_lo = g_blm_hi = 0;
    CHECK(!strcmp(got, h12_live) && !strcmp(why, "(none)"), "a call from outside the BLM: %s %s", got, why);
    g_pin = PIN_FAILED;
    got = h12_call(h12_live, &why);
    g_pin = PIN_OK;
    CHECK(!strcmp(got, h12_live) && !strcmp(why, "(none)"), "failed pin: %s %s", got, why);
    standin_rc = 0x104;
    memset(&g_cs, 0, sizeof g_cs);
    CHECK(aap_create_session(h12_live, 0, 0, &s) == 0x104, "the next result is returned unchanged");
    standin_rc = 0;
    /* fail open: with no next definition at all the BLM gets an error it does not retry (it retries
     * only 0x104), never a hang or an endless retry; the decision is not taken */
    memset(&g_cs, 0, sizeof g_cs);
    int r = create_unresolved(h12_live);
    CHECK(r != 0x104 && r != 0 && !g_cs.state, "unresolved next: %#x", r);
    /* H12 independently checks the OEM layout even when both recorded hashes match. */
    const struct { const char *live, *derived, *why; } oem[] = {
        {"oem-live.xml", "oem-derived.xml", "ok"},
        {"oem-live.xml", "oem-rehashed-audio.xml", "derived-corrupt"},
        {"nested-fps-live.xml", "nested-fps-derived.xml", "derived-corrupt"},
        {"nested-depth-live.xml", "nested-depth-derived.xml", "derived-corrupt"},
    };
    for (unsigned i = 0; i < sizeof oem / sizeof *oem; i++) {
        h12_clear();
        snprintf(h12_live, sizeof h12_live, "%s/%s", dir, oem[i].live);
        h12_mode("aac\n");
        h12_put("aap-ucp.aac.xml", oem[i].derived, 0600);
        got = h12_call(h12_live, &why);
        const char *want = i == 0 ? d_aac : h12_live;
        CHECK(!strcmp(got, want) && !strcmp(why, oem[i].why),
              "H12 OEM %s: got %s why=%s, expected %s", oem[i].derived, got, why, oem[i].why);
    }
    ok("H12 OEM layout: direct fields accepted, nested fps/depth and rehashed 24-bit audio rejected");
    h12_fps_trial(dir, persist, d_aac);
    h12_clear();
    memset(&g_cs, 0, sizeof g_cs);
    g_xml_map[0].stock = "/etc/aap_system_attributes_UCP.xml";
    snprintf(g_stream_dir, sizeof g_stream_dir, "%s", STREAM_DIR);
    ok("H12 aap_create_session: the derived path only for the pinned BLM's stock path with stream-mode aac and a "
       "private, intact derived file of that mode made from the live file as it is now; otherwise the caller's path "
       "(mode absent/stock/invalid/unsafe/linked/FIFO without blocking, derived absent/unsafe/linked/FIFO/truncated/"
       "altered/other mode, live file changed, unknown path, other caller, failed pin); oem-aa-mod's hook (the next "
       "object) called exactly once per call, receives the derived bytes, its result returned; the first decision "
       "kept for the start; one log row; no next definition: a non-retried error");
}

int main(int argc, char **argv)
{
    if (argc != 3 && !(argc == 4 && !strcmp(argv[3], "--status-deadline"))) return 2;
    snprintf(g_dir, sizeof g_dir, "%s", argv[1]); /* retirement publishes from its own thread */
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
    strcpy((char *)si_wifi + WAA_STARTINFO_DEVINFO + WAA_DEVINFO_SERIAL, "WAA-BCA10");
    *(uint32_t *)(si_wifi + WAA_STARTINFO_DEVINFO) = 1;
    mkdev(&dev_usb_aa, WAA_DEVTYPE_AA, 0x2001, "USBAOA0001");
    mkdev(&dev_mtp, WAA_DEVTYPE_MTP, 0x2002, "USBMTP0001");
    mkdev(&dev_mtp2, WAA_DEVTYPE_MTP, 0x2003, "USBMTP0002");

    if (argc == 4) { status_deadline(1); return g_fail; }
    control_privacy();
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
    f1_boundary_and_listen();
    f3_status_after_owed_detach();
    status_deadline(0);
    f3_overflow_slot();
    f4_pairing();
    r5_overflow_waiter_retired();
    r5_ambiguous_identity();
    r5_early_stop();
    a1_request_on_worker();
    a2_start_error();
    a3_usb_aa_present();
    a4_hold_compaction();
    a5_event_time();
    a6_aap_session();
    a7_log_rotation(argv[1]);
    a8_activation();
    j2_blm_range();
    rx_resume_and_one_play_pair();
    rx_deferred_play();
    rx_no_play_without_media();
    rx_only_the_ping_end();
    rx_redial_end();
    rx_cancels();
    rx_fingerprint();
    memset(&g_rx, 0, sizeof g_rx); /* the cases below run with the feature off */
    memset(&R, 0, sizeof R);
    h12_create_session(argv[2]);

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
    f3_publication(g_dir);
    r4_drain_window(g_dir);
    r4_wake(g_dir);

    if (g_fail) { printf("UNIT FAIL\n"); return 1; }
    printf("UNIT PASS\n");
    return 0;
}
