/* waa_shim: LD_PRELOAD shim for the stock jciAAPA process (NA 74.00.324A only) that lets a phone
 * which reached aap_service over TCP run jciAAPA's ordinary wired session state machine.
 * Daemon contract: waa/shim/CONTROL.md. Overview and review decisions: waa/shim/README.md.
 *
 * Hooks (exported symbols the BLM binds to; real functions come from the defining library's
 * handle because the BLM's dependencies are not in the global scope):
 *   H1 eDevMgrRegisterProcess            wrap the mirror-ctl callbacks (pin OK only)
 *   H2 eDevMgrGetDeviceSettings          answer for the fake handle; the real devmgr never sees it
 *   H3 aap_start_session                 records who owns the receiver session (wireless attempt
 *                                        or wired), start transport 1 -> 2 for the pseudo serial,
 *                                        installs the status observer on the live session
 *   H4 (data) libaap_interface session status callback word (+0x24), chained
 *   H5 aap_device_connection_status      transport 1 -> 2 for the pseudo serial
 *   H6 CDRP_SetDeviceSettings            the pseudo serial never reaches jciCDRP
 *   H6b CDRP_SetConfirmationDialogResult same, for a late HMI dialog reply
 *   H7 CDRP_ConnectedDeviceSignal_enable wrap the CDRP device callback (pin OK only)
 *   H8 RM_CONS_UnsubscribeFromEvent      lifecycle boundary: AapConnectionManager::UnInit calls it
 *                                        (via UnsubscribeFromRMEvent) before RaceAap::UnInit calls
 *                                        aap_destroy_session; the shim retires here.
 *
 * Ownership: one mutex (g_mx) protects the ownership record (attempt state and token, receiver
 * session owner, teardown, held-event ring, identity, readiness inputs). Critical sections only
 * assign and copy; the mutex is never held across a call into the BLM, a real function or any I/O.
 * Decisions are taken under the lock and executed after it is released. A second mutex (g_arm_mx)
 * excludes the control thread's `arm` (which touches the live session and runs one IPC) from the
 * retirement boundary on the BLM's shutdown thread.
 */
#define _GNU_SOURCE
#include "sha256.h"
#include "waa_abi.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
#define FAKE_HANDLE 0x57414101u /* "WAA\1" */
#define START_TIMEOUT_MS 30000   /* TCP accept -> CONNECTED */
#define DETACH_HOLD_MS 3000      /* stop held while the receiver has not answered the start */
#define TEARDOWN_HOLD_MS 10000   /* wait for the old session's terminal status */
#define SERIAL_MAX 63            /* BLM serial fields are 64 bytes */
#define HOLD_SLOTS 32            /* see README: one phone + one USB device need at most a few */
#define HOLD_PHYS (HOLD_SLOTS - 4) /* physical events; the rest is reserved for the shim's own */

enum { ST_IDLE, ST_ARMING, ST_ARMED, ST_STARTING, ST_ACTIVE };
static const char *const state_name[] = {"idle", "arming", "armed", "starting", "active"};
enum { PIN_PENDING, PIN_OK, PIN_FAILED };
static const char *const pin_name[] = {"pending", "ok", "failed"};
enum { END_NONE, END_CONTROL, END_USB_AA, END_MODE_MTP, END_DISCONNECTED, END_SESSION_GONE,
       END_START_TIMEOUT, END_WIRED, END_OVERFLOW, END_SERVICE_STOP, END_COUNT };
static const char *const end_name[] = {"none", "control", "usb-aa-attach", "connect-mode-mtp",
    "disconnected", "session-stopped", "start-timeout", "wired-session", "hold-overflow", "service-stop"};
enum { OWN_NONE, OWN_WIRELESS, OWN_WIRED };

/* ---- ownership record (g_mx) ------------------------------------------------------------ */
static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_arm_mx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int state;
    unsigned attempt;          /* token of the latest accepted TCP connection (STARTING onwards) */
    int teardown;              /* the ended attempt's terminal status 0 is outstanding */
    int unconfirmed;           /* teardown timed out (attempt token below) */
    unsigned unconfirmed_attempt;
    int detach_pending, progress;
    int attach_posted;         /* the current attempt's fake attach was handed to the BLM */
    int owner;                 /* who started the receiver's current session (H3) */
    unsigned owner_attempt;
    int wired_progress;        /* the wired session reported CONNECTING/CONNECTED */
    int wired_down;            /* the wired session reported DISCONNECTED; its terminal 0 is due */
    int retired;               /* service stop boundary passed: nothing touches the session again */
    int overflow;              /* sticky for this boot */
    int registered, cdrp_registered;
    int end_reason, arming_lost;
    uint32_t end_detail;
    unsigned ended, seq;
    char serial[WAA_DEVINFO_FIELD], name[WAA_DEVINFO_FIELD], mac[18];
    void *obs_session;         /* session the observer was installed on (retired at the boundary) */
} O;
static volatile int g_pin = PIN_PENDING;

static long long mono_ms(void)
{
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t); /* glibc's clock_gettime needs librt here */
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---- wake-up pipe: one nonblocking byte per relevant change ----------------------------- */
static int g_wake_r = -1, g_wake_w = -1;
static void wake(void)
{
    int e = errno;
    if (g_wake_w >= 0)
        while (write(g_wake_w, "w", 1) < 0 && errno == EINTR) {} /* EAGAIN: already readable */
    errno = e;
}

/* ---- diagnostic ring (lossy; nothing decides on it) ------------------------------------- */
enum { EV_FAKE_ATTACH = 1, EV_FAKE_DETACH, EV_START_WIFI, EV_DEVCONN_WIFI, EV_CDRP_SWALLOW,
       EV_SETTINGS_FAKE, EV_HOLD, EV_REPLAY, EV_STATUS, EV_REGISTERED, EV_CDRP_REGISTERED,
       EV_OBSERVER, EV_CANCEL_HELD, EV_OVERFLOW, EV_WIRED_START, EV_CONFIRM_SWALLOW, EV_RETIRED,
       EV_DROP_STALE, EV_START_ERROR };
static const char *const ev_name[] = {"", "fake-attach", "fake-detach", "start-transport-2",
    "devconn-transport-2", "cdrp-set-swallowed", "settings-answered", "hold", "replay", "status",
    "devmgr-registered", "cdrp-registered", "observer-installed", "held-cancelled", "hold-overflow",
    "wired-start", "cdrp-confirm-swallowed", "retired", "held-stale-dropped", "start-error"};
struct ev { volatile uint32_t seq; uint32_t code, a, b; };
static struct ev g_ring[64];
static volatile uint32_t g_ring_w;
static void push(uint32_t code, uint32_t a, uint32_t b)
{
    uint32_t i = __sync_fetch_and_add(&g_ring_w, 1);
    struct ev *e = &g_ring[i & 63];
    e->code = code; e->a = a; e->b = b;
    __sync_synchronize();
    e->seq = i + 1;
}

/* ---- real functions --------------------------------------------------------------------- */
enum { R_REGISTER, R_SETTINGS, R_START, R_DEVCONN, R_CDRP_SET, R_CDRP_CONFIRM, R_CDRP_ENABLE,
       R_RM_UNSUB, R_UPDATE, R_COUNT };
static void *volatile g_real[R_COUNT];
static const char *const r_lib[R_COUNT] = {"libdevmgr_interface.so", "libdevmgr_interface.so",
    "libaap_interface.so", "libaap_interface.so", "libjcicdrp_client.so", "libjcicdrp_client.so",
    "libjcicdrp_client.so", "libjcirm_consumer.so", "libaap_interface.so"};
static const char *const r_name[R_COUNT] = {"eDevMgrRegisterProcess", "eDevMgrGetDeviceSettings",
    "aap_start_session", "aap_device_connection_status", "CDRP_SetDeviceSettings",
    "CDRP_SetConfirmationDialogResult", "CDRP_ConnectedDeviceSignal_enable", "RM_CONS_UnsubscribeFromEvent",
    "aap_update_info"};
static void *real(int i) /* errno-preserving; resolved during activation */
{
    void *p = g_real[i];
    if (!p) {
        int e = errno;
        void *h = dlopen(r_lib[i], RTLD_NOW | RTLD_NOLOAD);
        p = h ? dlsym(h, r_name[i]) : 0;
        if (h) dlclose(h);
        Dl_info me, it;
        if (p && dladdr((void *)real, &me) && dladdr(p, &it) && me.dli_fbase == it.dli_fbase) p = 0;
        if (p) g_real[i] = p;
        errno = e;
    }
    return p;
}

/* ---- activation ------------------------------------------------------------------------- */
static uintptr_t g_iface_bias, g_blm_base; /* load base of the pinned BLM (0 = unknown) */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static long long g_act_ms = -1, g_hash_ms = -1;
static void activate_once(void);
static int pinned(void) /* every caller crosses the once boundary; PIN_OK only after it completed */
{
    int e = errno;
    pthread_once(&g_once, activate_once);
    errno = e;
    return g_pin == PIN_OK;
}

/* ---- devmgr registration ----------------------------------------------------------------- */
static waa_mirror_cbs g_orig;            /* current BLM table (copy) */
static void w_enabled_(void *proc, sDevMgrDeviceInfo *info, void *user);
static void w_disabled_(void *proc, sDevMgrDeviceInfo *info, void *cause, void *user);
static void w_notify_(void *proc, sDevMgrDeviceInfo *info, uint32_t up, void *user);
static const waa_mirror_cbs g_wrap_cbs ={w_enabled_, w_disabled_, w_notify_}; /* never changes */
static void *g_devmgr_user, *g_devmgr_proc;
static unsigned g_reg_gen, g_cdrp_gen;   /* bumped when a registration's target changes */
static waa_cdrp_device_cb g_cdrp_cb;

static void fill_fake(sDevMgrDeviceInfo *d, const char *serial, const char *name, const char *mac)
{
    memset(d, 0, sizeof *d);
    d->type = WAA_DEVTYPE_AA;
    d->handle = FAKE_HANDLE;
    d->transport = WAA_TRANSPORT_WIFI;
    d->vendor_id = 0x18d1;
    d->product_id = 0x2d00;
    snprintf(d->name, WAA_DEVINFO_FIELD, "%s", name);
    snprintf(d->usb_serial, WAA_DEVINFO_FIELD, "%s", serial);
    snprintf(d->bt_mac, sizeof d->bt_mac, "%s", mac);
}
#define LOCK() pthread_mutex_lock(&g_mx)
#define UNLOCK() pthread_mutex_unlock(&g_mx)

/* ---- the delivery queue: one FIFO and one in-flight slot (g_mx) ---------------------------
 * Everything the shim hands to the BLM's device callbacks goes through here: physical devmgr/CDRP
 * events that must wait (a wireless session or its teardown owns the device record) or are merely
 * ordered behind a pending delivery, and the shim's own fake attach/detach. Producers only record
 * under the lock. Delivery is serialised by one in-flight slot: the dispatcher (normally the control
 * thread) takes the first deliverable entry, re-validates it and snapshots the callback under the
 * lock, marks the slot in flight, delivers outside the lock, then frees the slot. A physical event
 * that finds the queue empty, nothing in flight and no hold is delivered by its own thread through
 * the same slot. Held physical events are not deliverable while HOLDING; the shim's fake events are
 * (they are what ends the hold), so they overtake held physical events and nothing else. */
enum { K_ATTACH = 1, K_DETACH, K_CDRP, K_FAKE_ATTACH, K_FAKE_DETACH };
#define PHYS(k) ((k) <= K_CDRP)
#define HOLDING_LOCKED() (!O.retired && (O.state >= ST_STARTING || O.teardown))
struct held {
    int kind, dead;
    unsigned gen, token;           /* registration generation (physical) / attempt (fake) */
    void *proc, *user, *conn;
    uint32_t cause[2], type, len;
    char serial[SERIAL_MAX + 1];   /* CDRP */
    sDevMgrDeviceInfo info;        /* devmgr, or the fake device */
};
static struct held g_hold[HOLD_SLOTS];
static unsigned g_hold_r, g_hold_w;
static int g_in_flight;            /* one delivery is outside the lock */
static pthread_cond_t g_done = PTHREAD_COND_INITIALIZER;
static int live_locked(void)
{
    while (g_hold_r != g_hold_w && g_hold[g_hold_r % HOLD_SLOTS].dead) g_hold_r++;
    return g_hold_r != g_hold_w;
}
/* Wait (bounded) until no delivery is in flight. g_mx held; returns 1 if the slot is free. */
static int wait_flight_locked(long long ms)
{
    while (g_in_flight && ms > 0) {
        struct timespec t;
        syscall(SYS_clock_gettime, CLOCK_REALTIME, &t); /* pthread_cond_timedwait's clock */
        t.tv_nsec += 20 * 1000000L;
        if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_done, &g_mx, &t);
        ms -= 20;
    }
    return !g_in_flight;
}
static void flight_done(void)
{
    LOCK();
    g_in_flight = 0;
    pthread_cond_broadcast(&g_done);
    UNLOCK();
}
static int append_locked(const struct held *h)
{
    unsigned room = PHYS(h->kind) ? HOLD_PHYS : HOLD_SLOTS; /* fake events keep a reserve */
    live_locked();
    if (g_hold_w - g_hold_r >= room) return 0;
    g_hold[g_hold_w % HOLD_SLOTS] = *h;
    g_hold_w++;
    O.seq++;
    push(EV_HOLD, h->kind, PHYS(h->kind) ? h->info.handle : h->token);
    return 1;
}
/* The shim's own device for the current identity, delivered in queue order. */
static void enqueue_fake_locked(int kind, unsigned token)
{
    struct held h;
    memset(&h, 0, sizeof h);
    h.kind = kind;
    h.token = token;
    fill_fake(&h.info, O.serial, O.name, O.mac);
    if (!append_locked(&h)) { O.overflow = 1; O.seq++; push(EV_OVERFLOW, kind, token); }
}

/* End the current attempt as a cable pull (the fake detach is queued, never posted here). */
static void end_locked(int reason, uint32_t detail)
{
    int prev = O.state;
    if (prev == ST_IDLE) return;
    O.state = ST_IDLE;
    O.seq++;
    if (prev == ST_ARMING) { O.arming_lost = reason; return; } /* the arm never won */
    O.end_reason = reason;
    O.end_detail = detail;
    O.ended++;
    if (prev < ST_STARTING || O.retired || !O.attach_posted) return; /* nothing reached the BLM */
    O.teardown = 1;           /* successors wait for the attempt's terminal status */
    O.detach_pending = 1;
    /* the receiver rejects a stop during its start (0x109, not retried by the BLM) */
    if (prev == ST_ACTIVE || O.progress) { O.detach_pending = 0; enqueue_fake_locked(K_FAKE_DETACH, O.attempt); }
}

/* Deliver one entry. Returns 1 if an entry was consumed, 0 if none is deliverable or the in-flight
 * slot is taken. */
static int dispatch_one(void)
{
    struct held h;
    waa_enabled_cb en = 0;
    waa_disabled_cb dis = 0;
    waa_cdrp_device_cb cd = 0;
    void *proc = 0, *user = 0;
    LOCK();
    struct held *p = 0;
    if (!g_in_flight && live_locked()) {
        int hold = HOLDING_LOCKED();
        for (unsigned i = g_hold_r; i != g_hold_w && !p; i++) {
            struct held *q = &g_hold[i % HOLD_SLOTS];
            if (!q->dead && (!PHYS(q->kind) || !hold)) p = q;
        }
    }
    if (!p) { UNLOCK(); return 0; }
    h = *p;
    p->dead = 1;
    int go;
    if (PHYS(h.kind)) {
        proc = h.proc; user = h.user;
        go = h.kind == K_CDRP ? O.cdrp_registered && h.gen == g_cdrp_gen : h.gen == g_reg_gen;
    } else {
        proc = g_devmgr_proc; user = g_devmgr_user;
        go = !O.retired && (h.kind == K_FAKE_DETACH || (O.state == ST_STARTING && O.attempt == h.token));
        if (go && h.kind == K_FAKE_ATTACH) O.attach_posted = 1; /* re-validated, now handed over */
    }
    en = g_orig.enabled; dis = g_orig.disabled; cd = g_cdrp_cb; /* callback paired with the decision */
    if (go) g_in_flight = 1;
    O.seq++;
    UNLOCK();
    if (!go) { push(EV_DROP_STALE, h.kind, h.token); return 1; }
    push(h.kind == K_FAKE_ATTACH ? EV_FAKE_ATTACH : h.kind == K_FAKE_DETACH ? EV_FAKE_DETACH : EV_REPLAY,
         h.kind, h.token);
    if ((h.kind == K_ATTACH || h.kind == K_FAKE_ATTACH) && en) en(proc, &h.info, user);
    else if ((h.kind == K_DETACH || h.kind == K_FAKE_DETACH) && dis) dis(proc, &h.info, h.cause, user);
    else if (h.kind == K_CDRP && cd) cd(h.conn, h.type, h.serial, h.len, h.user);
    flight_done();
    return 1;
}
static void dispatch_all(void) { while (dispatch_one()) {} }
/* Deliver everything deliverable now, waiting (bounded) for a delivery in flight on another thread. */
static void dispatch_sync(void)
{
    for (int i = 0; i < 50; i++) {
        dispatch_all();
        LOCK();
        int more = g_in_flight;
        if (more) wait_flight_locked(20);
        UNLOCK();
        if (!more) return;
    }
}

/* A physical event: delivered now through the in-flight slot if nothing is queued, in flight or
 * held; otherwise queued. Overflow: delivered at once anyway (never dropped, after the delivery in
 * flight), the attempt ends and wireless stays unavailable for this process. g_mx held on entry,
 * released on return. */
static void physical_unlock(struct held *h)
{
    int direct = !live_locked() && !g_in_flight && !HOLDING_LOCKED();
    if (!direct && !append_locked(h)) {
        O.overflow = 1;
        O.seq++;
        push(EV_OVERFLOW, h->kind, h->info.handle);
        end_locked(END_OVERFLOW, h->info.handle);
        direct = 1;
        wait_flight_locked(1000);
    }
    waa_enabled_cb en = g_orig.enabled;
    waa_disabled_cb dis = g_orig.disabled;
    waa_cdrp_device_cb cd = g_cdrp_cb;
    if (direct) g_in_flight = 1;
    UNLOCK();
    if (direct) {
        if (h->kind == K_ATTACH && en) en(h->proc, &h->info, h->user);
        else if (h->kind == K_DETACH && dis) dis(h->proc, &h->info, h->cause, h->user);
        else if (h->kind == K_CDRP && cd) cd(h->conn, h->type, h->serial, h->len, h->user);
        flight_done();
    }
    wake();
}

/* Departure: a device whose attach is still queued (not yet delivered) vanishes with it, together
 * with its queued CDRP store; the departure itself is then swallowed. If its attach already reached
 * the BLM, nothing is cancelled and the departure is delivered in order. */
static int cancel_attach_locked(uint32_t handle, const char *serial)
{
    int n = 0;
    for (unsigned i = g_hold_r; i != g_hold_w; i++) {
        struct held *h = &g_hold[i % HOLD_SLOTS];
        if (!h->dead && h->kind == K_ATTACH &&
            (h->info.handle == handle || (serial[0] && !strncmp(h->info.usb_serial, serial, SERIAL_MAX)))) {
            h->dead = 1;
            n++;
        }
    }
    for (unsigned i = g_hold_r; n && serial[0] && i != g_hold_w; i++) {
        struct held *h = &g_hold[i % HOLD_SLOTS];
        if (!h->dead && h->kind == K_CDRP && h->type == 4 && !strcmp(h->serial, serial)) h->dead = 1;
    }
    if (n) { O.seq++; push(EV_CANCEL_HELD, handle, (uint32_t)n); }
    return n;
}

static void w_enabled_(void *proc, sDevMgrDeviceInfo *info, void *user)
{
    if (!info) { if (g_orig.enabled) g_orig.enabled(proc, info, user); return; }
    struct held h;
    memset(&h, 0, sizeof h);
    h.kind = K_ATTACH; h.proc = proc; h.user = user;
    memcpy(&h.info, info, sizeof h.info);
    LOCK();
    h.gen = g_reg_gen;
    if (info->type == WAA_DEVTYPE_AA && O.state != ST_IDLE) end_locked(END_USB_AA, info->handle);
    physical_unlock(&h);
}
static void w_disabled_(void *proc, sDevMgrDeviceInfo *info, void *cause, void *user)
{
    if (!info) { if (g_orig.disabled) g_orig.disabled(proc, info, cause, user); return; }
    struct held h;
    memset(&h, 0, sizeof h);
    h.kind = K_DETACH; h.proc = proc; h.user = user;
    if (cause) memcpy(h.cause, cause, sizeof h.cause);
    memcpy(&h.info, info, sizeof h.info);
    char serial[SERIAL_MAX + 1];
    snprintf(serial, sizeof serial, "%.*s", SERIAL_MAX, info->usb_serial);
    LOCK();
    h.gen = g_reg_gen;
    if (cancel_attach_locked(info->handle, serial)) { UNLOCK(); wake(); return; }
    physical_unlock(&h);
}
static void w_notify_(void *proc, sDevMgrDeviceInfo *info, uint32_t up, void *user)
{
    if (g_orig.notify) g_orig.notify(proc, info, up, user);
}

EXPORT int eDevMgrRegisterProcess(uint32_t *proc_out, uint32_t mask, waa_devmgr_reg *reg, void *user)
{
    typedef int (*fn)(uint32_t *, uint32_t, waa_devmgr_reg *, void *);
    int sub = (mask & WAA_DEVMGR_MIRROR_CTL) && reg && reg->mirror_ctl && pinned();
    fn real_ = (fn)real(R_REGISTER);
    if (!real_) return 0x47;
    if (!sub) return real_(proc_out, mask, reg, user);
    waa_mirror_cbs want = *reg->mirror_ctl; /* never write into the caller's structures */
    waa_devmgr_reg copy = *reg;
    LOCK();
    int first = !O.registered;
    if (first) { g_orig = want; g_devmgr_user = user; } /* no older live wrapper to protect */
    UNLOCK();
    copy.mirror_ctl = &g_wrap_cbs; /* wrappers forward only to non-null originals */
    int r = real_(proc_out, mask, &copy, user);
    LOCK();
    if (r == WAA_DEVMGR_OK) {
        if (!first) { g_orig = want; g_devmgr_user = user; g_reg_gen++; } /* held entries of the old target go stale */
        if (proc_out) g_devmgr_proc = (void *)(uintptr_t)*proc_out;
        O.registered = 1;
        O.seq++;
    }
    UNLOCK();
    push(EV_REGISTERED, mask, (uint32_t)r);
    wake();
    return r;
}

/* ---- H2: the fake handle is always ours ------------------------------------------------- */
EXPORT int eDevMgrGetDeviceSettings(uint32_t proc, uint32_t handle, uint32_t *out)
{
    typedef int (*fn)(uint32_t, uint32_t, uint32_t *);
    if (handle == FAKE_HANDLE && out && g_pin == PIN_OK) {
        out[0] = WAA_TRANSPORT_USB;     /* SelectConnectMode insists on 1 */
        out[1] = WAA_DEVTYPE_AA;
        out[2] = WAA_SETTINGS_KNOWN_AA; /* known AA device: no first-connect dialog */
        out[3] = WAA_SETTINGS_KNOWN_AA;
        push(EV_SETTINGS_FAKE, 0, 0);
        return WAA_DEVMGR_OK;
    }
    fn real_ = (fn)real(R_SETTINGS);
    return real_ ? real_(proc, handle, out) : 0;
}

/* ---- H4: observer ----------------------------------------------------------------------- */
static volatile waa_status_cb g_prev_status;
static int status_observer(void *user, void *info);
/* Only with a session known to be live: from H3 (the BLM is using it) or at `arm` (g_arm_mx held,
 * so the retirement boundary, and with it destroy, cannot run). */
static void install_observer(uint8_t *s)
{
    waa_status_cb *cb = (waa_status_cb *)(s + WAA_SESS_STATUS_CB);
    waa_status_cb cur = *cb;
    if (cur != status_observer) {
        if (!cur) return;
        g_prev_status = cur;
        __sync_synchronize();
        *cb = status_observer; /* one aligned word; the dispatcher reads it per callback */
        __sync_synchronize();
    }
    LOCK();
    O.obs_session = s;
    UNLOCK();
    push(EV_OBSERVER, (uint32_t)(uintptr_t)s, (uint32_t)(uintptr_t)cur);
}

/* ---- H3 / H5 ---------------------------------------------------------------------------- */
static int is_pseudo_locked(const char *s)
{
    return s && O.serial[0] && !strncmp(s, O.serial, WAA_DEVINFO_FIELD);
}
EXPORT int aap_start_session(void **session, uint8_t *start_info)
{
    typedef int (*fn)(void **, uint8_t *);
    int install = 0, mine = 0, tracked = 0, prev_owner = 0, prev_wp = 0, prev_wd = 0;
    unsigned prev_attempt = 0;
    if (g_pin == PIN_OK) {
        LOCK();
        if (!O.retired && start_info) {
            tracked = 1;
            prev_owner = O.owner;
            prev_attempt = O.owner_attempt;
            prev_wp = O.wired_progress;
            prev_wd = O.wired_down;
            if (is_pseudo_locked((const char *)start_info + WAA_STARTINFO_DEVINFO + WAA_DEVINFO_SERIAL)) {
                mine = 1;  /* the queued synthetic start: always Wi-Fi, owned by the current attempt */
                O.owner = OWN_WIRELESS;
                O.owner_attempt = O.attempt;
            } else {
                O.owner = OWN_WIRED; /* a wired start never runs under a live attempt */
                O.owner_attempt = 0;
                O.wired_progress = O.wired_down = 0;
                if (O.state != ST_IDLE) end_locked(END_WIRED, 0);
            }
            O.seq++;
            install = session && *session && *session != O.obs_session;
        }
        UNLOCK();
        if (install) install_observer(*session); /* the BLM uses this session now */
        if (mine) {
            *(uint32_t *)(start_info + WAA_STARTINFO_DEVINFO + WAA_DEVINFO_TRANSPORT) = WAA_TRANSPORT_WIFI;
            push(EV_START_WIFI, 0, 0);
        } else if (start_info) {
            push(EV_WIRED_START, 0, 0);
        }
        wake();
    }
    fn real_ = (fn)real(R_START);
    int r = real_ ? real_(session, start_info) : -1;
    if (r && tracked) { /* an immediate failure starts no session: undo the claim */
        LOCK();
        if ((mine && O.owner == OWN_WIRELESS) || (!mine && O.owner == OWN_WIRED)) {
            O.owner = prev_owner;
            O.owner_attempt = prev_attempt;
            O.wired_progress = prev_wp;
            O.wired_down = prev_wd;
            O.seq++;
        }
        UNLOCK();
        push(EV_START_ERROR, (uint32_t)r, 0);
        wake();
    }
    return r;
}
EXPORT int aap_device_connection_status(void **session, uint8_t *st)
{
    typedef int (*fn)(void **, uint8_t *);
    /* Runs from StopSession, usually after the attempt ended: match the serial only. */
    int mine = 0;
    if (st && g_pin == PIN_OK) {
        LOCK();
        mine = is_pseudo_locked((const char *)st + WAA_DEVCONN_DEVINFO + WAA_DEVINFO_SERIAL);
        UNLOCK();
    }
    if (mine) {
        *(uint32_t *)(st + WAA_DEVCONN_DEVINFO + WAA_DEVINFO_TRANSPORT) = WAA_TRANSPORT_WIFI;
        push(EV_DEVCONN_WIFI, *(uint32_t *)st, 0);
    }
    fn real_ = (fn)real(R_DEVCONN);
    return real_ ? real_(session, st) : -1;
}

/* ---- H6 / H6b / H7 ---------------------------------------------------------------------- */
static int cdrp_pseudo(uint32_t mode, const char *serial)
{
    int mine = 0;
    if (g_pin != PIN_OK) return 0;
    LOCK();
    mine = is_pseudo_locked(serial);
    if (mine && mode == 4) end_locked(END_MODE_MTP, mode);
    UNLOCK();
    if (mine) wake();
    return mine;
}
EXPORT int CDRP_SetDeviceSettings(void *conn, uint32_t mode, const char *serial, uint32_t len, void *cb, void *user)
{
    typedef int (*fn)(void *, uint32_t, const char *, uint32_t, void *, void *);
    if (cdrp_pseudo(mode, serial)) { push(EV_CDRP_SWALLOW, mode, 0); return 0; } /* callback only logs */
    fn real_ = (fn)real(R_CDRP_SET);
    return real_ ? real_(conn, mode, serial, len, cb, user) : -1;
}
EXPORT int CDRP_SetConfirmationDialogResult(void *conn, uint32_t mode, const char *serial, uint32_t len,
                                            void *cb, void *user)
{
    typedef int (*fn)(void *, uint32_t, const char *, uint32_t, void *, void *);
    if (cdrp_pseudo(mode, serial)) { push(EV_CONFIRM_SWALLOW, mode, 0); return 0; }
    fn real_ = (fn)real(R_CDRP_CONFIRM);
    return real_ ? real_(conn, mode, serial, len, cb, user) : -1;
}
static void w_cdrp(void *conn, uint32_t type, const char *serial, uint32_t len, void *user)
{
    struct held h;
    uint32_t n = 0;
    if (serial) while (n < len && n < SERIAL_MAX && serial[n]) n++;
    memset(&h, 0, sizeof h);
    h.kind = K_CDRP; h.conn = conn; h.user = user; h.type = type; h.len = n;
    memcpy(h.serial, serial ? serial : "", n);
    LOCK();
    h.gen = g_cdrp_gen;
    if (type == 0) { /* the MTP device left while its store is still queued: both vanish */
        int gone = 0;
        for (unsigned i = g_hold_r; i != g_hold_w; i++) {
            struct held *q = &g_hold[i % HOLD_SLOTS];
            if (!q->dead && q->kind == K_CDRP && q->type == 4 && !strcmp(q->serial, h.serial)) { q->dead = 1; gone++; }
        }
        if (gone) { O.seq++; push(EV_CANCEL_HELD, 0, (uint32_t)gone); UNLOCK(); wake(); return; }
    }
    physical_unlock(&h);
}
/* The BLM's AapConnectionManager: the `user` of its own CDRP registration (ACM::Init 0x79ad4). */
static uint8_t *g_acm;
EXPORT int CDRP_ConnectedDeviceSignal_enable(void *conn, uint32_t enable, waa_cdrp_device_cb cb, void *user)
{
    typedef int (*fn)(void *, uint32_t, waa_cdrp_device_cb, void *);
    int sub = pinned();
    fn real_ = (fn)real(R_CDRP_ENABLE);
    if (!real_) return -1;
    if (!sub) return real_(conn, enable, cb, user);
    if (!enable) { /* disable: hand back the pointer the client knows */
        int ours = O.cdrp_registered && (!cb || cb == g_cdrp_cb);
        int r = real_(conn, enable, ours ? w_cdrp : cb, user);
        if (ours && r == 0) {
            LOCK();
            O.cdrp_registered = 0;
            g_cdrp_gen++; /* held entries for the old target go stale */
            O.seq++;
            UNLOCK();
            wake();
        }
        return r;
    }
    if (!cb) return real_(conn, enable, cb, user);
    Dl_info ci;
    int from_blm = g_blm_base && dladdr(__builtin_return_address(0), &ci) && (uintptr_t)ci.dli_fbase == g_blm_base;
    LOCK();
    int first = !O.cdrp_registered;
    if (first) g_cdrp_cb = cb; /* no older live wrapper to protect */
    UNLOCK();
    int r = real_(conn, enable, w_cdrp, user);
    LOCK();
    if (r == 0) {
        if (!first) { g_cdrp_cb = cb; g_cdrp_gen++; } /* held entries of the old target go stale */
        if (from_blm) g_acm = user; /* readiness waits for its initialised byte (T4) */
        O.cdrp_registered = 1;
        O.seq++;
    }
    UNLOCK();
    push(EV_CDRP_REGISTERED, enable, (uint32_t)r);
    wake();
    return r;
}

/* ---- H8: lifecycle boundary ------------------------------------------------------------- */
static void retire(void)
{
    if (g_pin != PIN_OK) return;
    /* An `arm` in flight: after the first arm of a generation this is local admission only (no
     * receiver IPC, see cmd_arm); the first one can take one IPC (<= 6 s if the receiver hangs). */
    pthread_mutex_lock(&g_arm_mx);
    LOCK();
    if (!O.retired) {
        O.retired = 1;                   /* first: end_locked then queues nothing */
        end_locked(END_SERVICE_STOP, 0);
        O.teardown = 0;
        O.detach_pending = 0;
        O.obs_session = 0; /* a new session at a recycled address must be re-observed */
        for (unsigned i = g_hold_r; i != g_hold_w; i++) /* the shim's own pending deliveries are dropped */
            if (!PHYS(g_hold[i % HOLD_SLOTS].kind)) g_hold[i % HOLD_SLOTS].dead = 1;
        O.seq++;
    }
    wait_flight_locked(1000); /* drain: the single delivery in flight completes (a BLM queue post) */
    UNLOCK();
    pthread_mutex_unlock(&g_arm_mx);
    push(EV_RETIRED, 0, 0);
    wake(); /* the control thread now delivers held physical events straight through, in order */
}
EXPORT int RM_CONS_UnsubscribeFromEvent(void *a, void *b, void *c, void *d)
{
    typedef int (*fn)(void *, void *, void *, void *);
    /* Only the BLM's own call is the boundary (AapConnectionManager::UnInit -> UnsubscribeFromRMEvent,
     * before RaceAap::UnInit's destroy). No other DSO of the process references this symbol, but an
     * unsubscribe from anywhere else must never retire the shim. */
    Dl_info i;
    void *ra = __builtin_return_address(0);
    if (g_pin == PIN_OK && g_blm_base && dladdr(ra, &i) && (uintptr_t)i.dli_fbase == g_blm_base) retire();
    fn real_ = (fn)real(R_RM_UNSUB);
    return real_ ? real_(a, b, c, d) : -1;
}

/* ---- H4 observer (libaap_interface callback thread) ------------------------------------ */
/* Attribution: a status belongs to the session the receiver currently runs, i.e. to O.owner and,
 * for a wireless session, to attempt O.owner_attempt. Before the attempt's start reached H3 the
 * receiver still holds the accepted TCP connection of attempt O.attempt (owner none). */
static int status_observer(void *user, void *info)
{
    uint32_t st = info ? ((uint32_t *)info)[0] : 0xffffffffu;
    uint32_t detail = info ? ((uint32_t *)info)[1] : 0;
    int pre = 0, terminal_wireless = 0;
    push(EV_STATUS, st, detail);
    LOCK();
    if (!O.retired) {
        int cur = O.owner == OWN_WIRELESS ? O.owner_attempt == O.attempt
                : O.owner == OWN_NONE && O.state >= ST_STARTING; /* current attempt's session */
        int down = st == WAA_ST_DISCONNECTED || st == WAA_ST_INVALID;
        if (O.detach_pending && cur && st != WAA_ST_TCP_ACCEPTED && O.owner == OWN_WIRELESS) {
            O.detach_pending = 0; /* the receiver answered the attempt's start */
            enqueue_fake_locked(K_FAKE_DETACH, O.attempt);
            pre = 1;
        }
        if (st == WAA_ST_TCP_ACCEPTED) {
            if (O.state == ST_ARMED) {
                if (O.owner == OWN_WIRED) {
                    end_locked(END_WIRED, 0); /* never start over a wired session */
                } else {
                    O.state = ST_STARTING;
                    O.attempt++;
                    O.progress = 0;
                    O.attach_posted = 0;
                    O.seq++;
                    /* worker: StoreDeviceInfo + StartSession; the dispatcher re-validates the token */
                    enqueue_fake_locked(K_FAKE_ATTACH, O.attempt);
                }
            }
        } else if (O.owner == OWN_WIRED) {
            if (st == WAA_ST_CONNECTING || st == WAA_ST_CONNECTED) O.wired_progress = 1;
            else if (st == WAA_ST_DISCONNECTED) { O.wired_down = 1; O.seq++; }
            else if (st == WAA_ST_INVALID) {
                if (O.unconfirmed && !O.wired_progress && !O.wired_down) {
                    O.unconfirmed = 0; /* the earlier wireless session's late terminal status */
                } else {
                    O.owner = OWN_NONE; /* the wired session's own terminal status */
                    O.wired_down = 0;
                }
                O.seq++;
            }
        } else if (cur) {
            if ((st == WAA_ST_CONNECTING || st == WAA_ST_CONNECTED) && O.owner == OWN_WIRELESS) O.progress = 1;
            if (st == WAA_ST_CONNECTED && O.state == ST_STARTING && O.owner == OWN_WIRELESS) { O.state = ST_ACTIVE; O.seq++; }
            if (down && O.state >= ST_STARTING) {
                end_locked(st ? END_DISCONNECTED : END_SESSION_GONE, st ? detail : 0);
                if (O.detach_pending) { O.detach_pending = 0; enqueue_fake_locked(K_FAKE_DETACH, O.attempt); }
                pre = 1;
            }
            if (st == WAA_ST_INVALID) {
                terminal_wireless = O.teardown;
                if (O.unconfirmed && O.owner_attempt == O.unconfirmed_attempt) O.unconfirmed = 0; /* late */
                if (O.owner == OWN_WIRELESS) O.owner = OWN_NONE;
                O.seq++;
            }
        } else if (st == WAA_ST_INVALID && (O.teardown || O.unconfirmed) && O.owner != OWN_WIRED) {
            /* the ended attempt's terminal status (its start may never have reached H3) */
            terminal_wireless = O.teardown;
            O.unconfirmed = 0;
            O.owner = OWN_NONE;
            O.seq++;
        }
    }
    UNLOCK();
    /* A fake detach decided by this status must reach the BLM's queue before this status' own job
     * (otherwise the BLM takes its not-responding path): run the dispatcher here, in queue order. */
    if (pre) dispatch_sync();
    waa_status_cb prev = g_prev_status;
    int r = prev ? prev(user, info) : 0;
    if (terminal_wireless) {
        /* the terminal status' own BLM job (Deactivate -> ClearDeviceInfo) is queued now */
        LOCK();
        O.teardown = 0;
        O.seq++;
        UNLOCK();
    }
    wake();
    return r;
}

/* ======================================================================================= */
/* Control thread (all file I/O, hashing, IPC, replay)                                      */
/* ======================================================================================= */
static char g_dir[96] = "/tmp/waa";
static int g_log = -1;
static const char *g_last_cmd = "none";
static unsigned g_cmd_seq;
static char g_gen[64];

static void lg(const char *fmt, ...)
{
    char b[300];
    va_list ap;
    if (g_log < 0) return;
    int n = snprintf(b, sizeof b, "%lld ", mono_ms());
    va_start(ap, fmt);
    n += vsnprintf(b + n, sizeof b - (size_t)n, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof b - 1) n = sizeof b - 1;
    struct stat s;
    if (!fstat(g_log, &s) && s.st_size > 256 * 1024 && ftruncate(g_log, 0)) {}
    if (write(g_log, b, (size_t)n) < 0) {}
}
static void drain_ring(void)
{
    static uint32_t r;
    while (r != g_ring_w) {
        struct ev *e = &g_ring[r & 63];
        if (e->seq != r + 1) {
            if ((int32_t)(g_ring_w - r) > 64) { lg("event ring overrun\n"); r = g_ring_w - 64; continue; }
            break;
        }
        lg("ev %s a=%#x b=%#x\n", e->code < sizeof ev_name / sizeof *ev_name ? ev_name[e->code] : "?", e->a, e->b);
        r++;
    }
}

/* first failing readiness condition, or 0 (g_mx held) */
static const char *why_not_ready_locked(void)
{
    return g_pin != PIN_OK ? "pin" : O.retired ? "retired" : O.overflow ? "hold-overflow"
         : O.state != ST_IDLE ? "busy" : O.teardown ? "teardown" : O.unconfirmed ? "cleanup-unconfirmed"
         : O.owner == OWN_WIRED ? "wired-session" : !O.registered ? "no-devmgr-registration"
         : !O.cdrp_registered ? "no-cdrp-registration"
         : !g_acm || g_acm[WAA_ACM_INITIALISED] != 1 ? "blm-init" /* ACM::Init sets it last (0x79b00) */
         : live_locked() || g_in_flight ? "held-events" : 0;
}
static int write_state(void)
{
    char tmp[128], path[128], b[720];
    snprintf(tmp, sizeof tmp, "%s/state.tmp", g_dir);
    snprintf(path, sizeof path, "%s/state", g_dir);
    LOCK(); /* one coherent snapshot; formatting happens outside the lock */
    const char *why = why_not_ready_locked();
    __typeof__(O) o = O;
    UNLOCK();
    int er = o.end_reason;
    int n = snprintf(b, sizeof b,
        "gen=%s seq=%u ready=%d why=%s state=%s teardown=%d cleanup=%s pin=%s retired=%d overflow=%d "
        "wired_busy=%d serial=%s ended=%u last_end=%s last_detail=%#x cmd_seq=%u last_cmd=%s\n",
        g_gen, o.seq, !why, why ? why : "-", state_name[o.state], o.teardown,
        o.unconfirmed ? "unconfirmed" : "confirmed", pin_name[g_pin], o.retired, o.overflow,
        o.owner == OWN_WIRED, o.serial[0] ? o.serial : "-", o.ended,
        er >= 0 && er < END_COUNT ? end_name[er] : "?", o.end_detail, g_cmd_seq, g_last_cmd);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int ok = write(fd, b, (size_t)n) == n;
    close(fd);
    if (!ok || rename(tmp, path)) { unlink(tmp); return -1; }
    return 0;
}

struct found { const char *want; uintptr_t bias; char path[256]; };
static int find_cb(struct dl_phdr_info *i, size_t n, void *d)
{
    struct found *f = d;
    (void)n;
    const char *s = i->dlpi_name ? strrchr(i->dlpi_name, '/') : 0;
    if (s && !strcmp(s + 1, f->want)) {
        f->bias = i->dlpi_addr;
        snprintf(f->path, sizeof f->path, "%s", i->dlpi_name);
        return 1;
    }
    return 0;
}
static int find_loaded(const char *base, uintptr_t *bias, char *path, size_t len)
{
    struct found f = {base, 0, ""};
    dl_iterate_phdr(find_cb, &f);
    if (!f.bias) return 0;
    *bias = f.bias;
    snprintf(path, len, "%s", f.path);
    return 1;
}
/* S8: use an existing object only if it is ours, of the right type and private. */
static int private_obj(const char *p, mode_t type)
{
    struct stat s;
    return !lstat(p, &s) && (s.st_mode & S_IFMT) == type && s.st_uid == geteuid() && !(s.st_mode & 077);
}

/* T1: the receiver keeps its TCP listener for the life of its session (it is destroyed only by
 * aap_service_destroy_session, replaced by an update with another address, and its accept thread
 * stops only after 20 consecutive accept failures). The first successful update for an ip:port is
 * the only receiver IPC an `arm` needs in this generation; later arms for the same ip:port only check
 * locally that the listening socket still exists (kernel table), and fall back to one IPC if not. */
static char g_lst_ip[64];
static unsigned g_lst_port;
static int listener_alive(const char *ip, unsigned port)
{
    unsigned a, b, c, d;
    char tail;
    if (sscanf(ip, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 || b > 255 || c > 255 || d > 255) return 0;
    unsigned want = a | b << 8 | c << 16 | d << 24; /* /proc/net/tcp prints the address in host order */
    FILE *f = fopen("/proc/net/tcp", "r");
    if (!f) return 0;
    char line[256];
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        unsigned la, lp, st;
        if (sscanf(line, " %*u: %8X:%4X %*8X:%*4X %2X", &la, &lp, &st) == 3 && st == 0x0a && lp == port &&
            (la == want || la == 0)) found = 1;
    }
    fclose(f);
    return found;
}
static int request_listener(uint8_t *s, const char *ip, unsigned port)
{
    static waa_update_info info;
    waa_update_info_fn upd = (waa_update_info_fn)real(R_UPDATE);
    if (!upd) return -1;
    memset(&info, 0, sizeof info);
    info.kind = 1;
    snprintf(info.ip, sizeof info.ip, "%s", ip);
    info.port = port;
    info.recv_window = 262144;
    void *session = s;
    return upd(&session, &info);
}

/* arm <key> <ip> <port> [name...]; key = BT MAC (aa:bb:cc:dd:ee:ff) or bca:<0..4294967295>. */
static void cmd_arm(char *args)
{
    char key[40], ip[64], name[WAA_DEVINFO_FIELD] = "";
    unsigned port;
    static char reply[96];
    g_last_cmd = reply;
    if (sscanf(args, "%39s %63s %u %63[^\n]", key, ip, &port, name) < 3 || !port || port > 65535) {
        snprintf(reply, sizeof reply, "arm-refused:bad-args");
        return;
    }
    char serial[WAA_DEVINFO_FIELD], mac[18] = "";
    if (!strncmp(key, "bca:", 4)) {
        const char *d = key + 4;
        size_t k = strlen(d);
        int ok = k >= 1 && k <= 10 && strspn(d, "0123456789") == k;
        unsigned long long idn = ok ? strtoull(d, 0, 10) : 0;
        if (!ok || idn > 0xffffffffULL) { snprintf(reply, sizeof reply, "arm-refused:bad-key"); return; }
        snprintf(serial, sizeof serial, "WAA-BCA%llu", idn);
    } else {
        char hex[13];
        int k = 0, bad = strlen(key) != 17;
        for (const char *p = key; *p && !bad; ++p) {
            int sep = (p - key) % 3 == 2;
            if (sep ? *p != ':' : !((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F'))) bad = 1;
            else if (!sep) hex[k++] = *p >= 'A' && *p <= 'F' ? (char)(*p + 32) : *p;
        }
        hex[k] = 0;
        if (bad || k != 12) { snprintf(reply, sizeof reply, "arm-refused:bad-key"); return; }
        snprintf(serial, sizeof serial, "WAA-%s", hex);
        memcpy(mac, key, 17); /* validated: exactly 17 characters */
        mac[17] = 0;
    }
    pthread_mutex_lock(&g_arm_mx); /* the retirement boundary (and so destroy) waits for us */
    LOCK();
    const char *why = why_not_ready_locked();
    uint8_t *s = why ? 0 : *(uint8_t **)(g_iface_bias + WAA_IFACE_G_SESSION);
    if (!why && !s) why = "no-aap-session";
    if (!why) { O.state = ST_ARMING; O.arming_lost = 0; O.seq++; }
    UNLOCK();
    if (why) {
        pthread_mutex_unlock(&g_arm_mx);
        snprintf(reply, sizeof reply, "arm-refused:%s", why);
        return;
    }
    int rc = -1;
    if (!s[WAA_SESS_CONNECTED]) why = "no-aap-session";
    else {
        install_observer(s); /* the BLM's session is live: retirement cannot pass while we hold g_arm_mx */
        if (g_lst_port == port && !strcmp(g_lst_ip, ip) && listener_alive(ip, port)) {
            rc = 0; /* local admission: the listener of this generation still listens */
        } else {
            g_lst_port = 0;
            rc = request_listener(s, ip, port);
            if (rc) why = "update-info";
            else { snprintf(g_lst_ip, sizeof g_lst_ip, "%s", ip); g_lst_port = port; }
        }
    }
    LOCK();
    if (!why && O.state == ST_ARMING && !O.retired && O.owner != OWN_WIRED) {
        /* the arm wins: publish identity and reset the last result together with the state */
        O.state = ST_ARMED;
        snprintf(O.serial, sizeof O.serial, "%s", serial);
        snprintf(O.mac, sizeof O.mac, "%s", mac);
        snprintf(O.name, sizeof O.name, "%s", name[0] ? name : "Android");
        O.end_reason = END_NONE;
        O.end_detail = 0;
        snprintf(reply, sizeof reply, "arm-ok");
    } else {
        if (O.state == ST_ARMING) O.state = ST_IDLE;
        if (why && rc > 0) snprintf(reply, sizeof reply, "arm-refused:update-info-%#x", (unsigned)rc);
        else if (why) snprintf(reply, sizeof reply, "arm-refused:%s", why);
        else snprintf(reply, sizeof reply, "arm-refused:%s", O.retired ? "retired"
                      : O.arming_lost == END_USB_AA ? "usb-attach" : "wired-session");
    }
    O.seq++;
    UNLOCK();
    pthread_mutex_unlock(&g_arm_mx);
    wake();
    lg("arm %s %s:%u -> %s\n", serial, ip, port, reply);
}

static void handle_line(char *l)
{
    g_cmd_seq++;
    if (!strncmp(l, "arm ", 4)) cmd_arm(l + 4);
    else if (!strcmp(l, "end")) {
        LOCK();
        end_locked(END_CONTROL, 0);
        UNLOCK();
        g_last_cmd = "end";
    } else if (!strcmp(l, "status")) g_last_cmd = "status";
    else g_last_cmd = "unknown-command";
    lg("cmd '%.60s' -> %s\n", l, g_last_cmd);
}

/* Control-thread deadlines (monotonic ms; 0 = not running). Called with g_mx held. */
static struct { long long starting, teardown, pending, wired_down; unsigned attempt; } T;
static void tick_locked(long long now)
{
    if (O.state != ST_STARTING) T.starting = 0;
    else if (!T.starting || T.attempt != O.attempt) { T.starting = now; T.attempt = O.attempt; }
    else if (now - T.starting > START_TIMEOUT_MS) end_locked(END_START_TIMEOUT, 0);
    if (!O.detach_pending) T.pending = 0;
    else if (!T.pending) T.pending = now;
    else if (now - T.pending >= DETACH_HOLD_MS) { O.detach_pending = 0; enqueue_fake_locked(K_FAKE_DETACH, O.attempt); }
    if (!O.teardown) T.teardown = 0;
    else if (!T.teardown) T.teardown = now;
    else if (now - T.teardown >= TEARDOWN_HOLD_MS) {
        /* the old session never reported its end: a plugged-in phone must not be lost, but
         * wireless stays refused until that attempt's terminal status arrives late */
        O.unconfirmed = 1;
        O.unconfirmed_attempt = O.attempt;
        O.teardown = 0;
        O.seq++;
    }
    if (!O.wired_down || O.owner != OWN_WIRED) T.wired_down = 0;
    else if (!T.wired_down) T.wired_down = now;
    else if (now - T.wired_down >= TEARDOWN_HOLD_MS) {
        O.owner = OWN_NONE; /* the wired session ended without a terminal status */
        O.wired_down = 0;
        O.seq++;
    }
}

static void *control_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char buf[256];
    size_t have = 0;
    int discarding = 0, last_state = -1;
    unsigned written = ~0u;
    lg("control thread up (activation %lld ms, hashing %lld ms)\n", g_act_ms, g_hash_ms);
    for (;;) {
        /* work first, then sleep: every hook-side change writes a wake byte after it is visible */
        drain_ring();
        LOCK();
        int s = O.state;
        tick_locked(mono_ms());
        /* T4: the BLM sets its initialised byte without calling us: poll it until it is set */
        static int acm_seen;
        int acm_ok = g_acm && g_acm[WAA_ACM_INITIALISED] == 1;
        if (acm_ok != acm_seen) { acm_seen = acm_ok; O.seq++; }
        int busy = O.wired_down || O.state != ST_IDLE || O.teardown || O.detach_pending || live_locked() ||
                   (g_acm && !acm_ok);
        UNLOCK();
        dispatch_all(); /* the single dispatcher: fake attach/detach and held events, in order */
        LOCK();
        unsigned seq = O.seq;
        UNLOCK();
        if (s != last_state) { lg("state %s\n", state_name[s]); last_state = s; }
        if (seq != written && !write_state()) written = seq;
        int pending = written != seq;
        struct pollfd p[2] = {{fd, POLLIN, 0}, {g_wake_r, POLLIN, 0}};
        int r = poll(p, 2, busy || pending ? 100 : -1); /* idle: sleep until a command or a hook */
        if (r > 0 && (p[1].revents & POLLIN)) {
            char x[64];
            while (read(g_wake_r, x, sizeof x) > 0) {}
        }
        if (r > 0 && (p[0].revents & POLLIN)) {
            ssize_t n = read(fd, buf + have, sizeof buf - 1 - have);
            if (n > 0) {
                have += (size_t)n;
                char *nl;
                while ((nl = memchr(buf, '\n', have))) {
                    *nl = 0;
                    if (!discarding && !memchr(buf, 0, (size_t)(nl - buf))) handle_line(buf);
                    else if (!discarding) { g_cmd_seq++; g_last_cmd = "bad-command"; }
                    discarding = 0;
                    have -= (size_t)(nl + 1 - buf);
                    memmove(buf, nl + 1, have);
                    LOCK(); O.seq++; UNLOCK();
                }
                if (have == sizeof buf - 1) { /* over-long line: drop it through its newline */
                    if (!discarding) { g_cmd_seq++; g_last_cmd = "bad-command"; LOCK(); O.seq++; UNLOCK(); }
                    discarding = 1;
                    have = 0;
                }
            }
        }
    }
    return 0;
}

static void activate_once(void)
{
    char bp[256], ip[256], h[65];
    uintptr_t bb, ib;
    long long t0 = mono_ms();
    if (!find_loaded("blmjciaapa.so", &bb, bp, sizeof bp) || !find_loaded("libaap_interface.so", &ib, ip, sizeof ip)) {
        g_pin = PIN_FAILED; /* not the jciAAPA process: stay silent and inert */
        return;
    }
    const char *why = 0;
    if (strcmp(bp, WAA_BLM_PATH) || strcmp(ip, WAA_IFACE_PATH)) why = "unexpected path";
    else if (!waa_sha256_file(bp, h) || strcmp(h, WAA_BLM_SHA256)) why = "blmjciaapa.so sha256 mismatch";
    else if (!waa_sha256_file(ip, h) || strcmp(h, WAA_IFACE_SHA256)) why = "libaap_interface.so sha256 mismatch";
    else if (*(uint32_t *)(ib + WAA_IFACE_PIN1_AT) != WAA_IFACE_PIN1_VAL ||
             *(uint32_t *)(ib + WAA_IFACE_PIN2_AT) != WAA_IFACE_PIN2_VAL)
        why = "libaap_interface.so mapping mismatch";
    g_hash_ms = mono_ms() - t0;
    for (int i = 0; i < R_COUNT; i++) real(i); /* hooks never resolve later */
    g_iface_bias = ib;
    g_blm_base = bb;
    const char *d = getenv("WAA_DIR");
    if (d && *d && strlen(d) < sizeof g_dir) snprintf(g_dir, sizeof g_dir, "%s", d);
    char p[128];
    if (mkdir(g_dir, 0700) && errno != EEXIST) why = why ? why : "no control directory";
    int dir_ok = private_obj(g_dir, S_IFDIR);
    snprintf(p, sizeof p, "%s/log", g_dir);
    if (dir_ok && (access(p, F_OK) || private_obj(p, S_IFREG)))
        g_log = open(p, O_WRONLY | O_CREAT | O_APPEND | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC, 0600);
    {
        char boot[40] = "";
        int b = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
        if (b >= 0) { ssize_t n = read(b, boot, 8); boot[n > 0 ? n : 0] = 0; close(b); }
        snprintf(g_gen, sizeof g_gen, "%s-%d-%lld", boot[0] ? boot : "x", (int)getpid(), mono_ms());
    }
    int fd = -1, keep = -1, pipefd[2] = {-1, -1};
    if (!why && dir_ok) {
        snprintf(p, sizeof p, "%s/ctl", g_dir);
        if (mkfifo(p, 0600) && errno != EEXIST) why = "mkfifo failed";
        else if (!private_obj(p, S_IFIFO)) why = "control FIFO is not a private FIFO";
        else {
            fd = open(p, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
            keep = open(p, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC); /* no EOF storms */
            if (fd < 0 || keep < 0 || pipe(pipefd)) why = "control FIFO open failed";
            for (int i = 0; i < 2 && !why; i++) /* pipe2 would need GLIBC_2.9 */
                if (fcntl(pipefd[i], F_SETFL, O_NONBLOCK) || fcntl(pipefd[i], F_SETFD, FD_CLOEXEC)) why = "pipe setup failed";
        }
    } else if (!why) {
        why = "control directory is not private";
    }
    pthread_t t;
    pthread_attr_t a;
    if (!why) {
        g_wake_r = pipefd[0];
        g_wake_w = pipefd[1];
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&a, 512 * 1024); /* it runs the BLM's device callbacks (dispatcher) */
        if (pthread_create(&t, &a, control_thread, (void *)(intptr_t)fd)) why = "no control thread";
        pthread_attr_destroy(&a);
    }
    g_act_ms = mono_ms() - t0;
    if (why) {
        g_pin = PIN_FAILED; /* published before any contender leaves the once boundary */
        if (fd >= 0) close(fd);
        if (keep >= 0) close(keep);
        lg("pin failed (%s; blm=%s iface=%s, hashing %lld ms, activation %lld ms): pass-through for "
           "the life of this process\n", why, bp, ip, g_hash_ms, g_act_ms);
        if (dir_ok) write_state(); /* no control thread: single writer */
        return;
    }
    lg("pinned blm bias=%#lx iface bias=%#lx (hashing %lld ms, activation %lld ms)\n", (unsigned long)bb,
       (unsigned long)ib, g_hash_ms, g_act_ms);
    g_pin = PIN_OK; /* only now: the control thread exists */
    LOCK(); O.seq++; UNLOCK();
    wake();         /* the control thread publishes the first state */
}
