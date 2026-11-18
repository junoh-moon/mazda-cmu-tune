/* waa_shim: LD_PRELOAD shim for the stock jciAAPA process (NA 74.00.324A only) that lets a phone
 * which reached aap_service over TCP run jciAAPA's ordinary wired session state machine.
 * Daemon contract: waa/shim/CONTROL.md. Overview and review decisions: waa/shim/README.md.
 *
 * Hooks (exported symbols the BLM binds to; real functions come from the defining library's
 * handle because the BLM's dependencies are not in the global scope):
 *   H1 eDevMgrRegisterProcess            wrap the mirror-ctl callbacks (pin OK only)
 *   H2 eDevMgrGetDeviceSettings          answer for the fake handle; the real devmgr never sees it
 *   H3 aap_start_session                 start record transport 1 -> 2 for the wireless start;
 *                                        installs the status observer on the live session;
 *                                        marks wired sessions
 *   H4 (data) libaap_interface session status callback word (+0x24), chained
 *   H5 aap_device_connection_status      transport 1 -> 2 for the pseudo serial
 *   H6 CDRP_SetDeviceSettings            the pseudo serial never reaches jciCDRP
 *   H6b CDRP_SetConfirmationDialogResult same, for a late HMI dialog reply
 *   H7 CDRP_ConnectedDeviceSignal_enable wrap the CDRP device callback (pin OK only)
 *
 * Activation: nothing happens at load. The first hook that needs layout knowledge (H1/H7, called
 * from the BLM's init path) pins both files synchronously (whole-file SHA-256); only a process in
 * which /jci/aapa/blmjciaapa.so is loaded and pinned creates the control directory and thread.
 * Until then, and forever after a failed pin, every hook forwards the caller's own arguments.
 *
 * Threads: hooks run on BLM threads. They do no file I/O, take no locks and never sleep. Allowed:
 * the BLM's own callbacks (which post to its worker queue) and one nonblocking 1-byte write to a
 * private pipe that wakes the shim's control thread. Physical device events that arrive while a
 * wireless session or its teardown owns the BLM are queued in single-producer rings and replayed by
 * the control thread in order once the previous session's terminal status has been forwarded.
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

#ifndef WAA_MUTATION /* test-only negative controls, see waa/tests/blm/README.md */
#define WAA_MUTATION 0
#endif

#define EXPORT __attribute__((visibility("default")))
#define FAKE_HANDLE 0x57414101u /* "WAA\1" */
#define START_TIMEOUT_MS 30000   /* TCP accept -> CONNECTED */
#define DETACH_HOLD_MS 3000      /* stop held while the receiver has not answered the start */
#define TEARDOWN_HOLD_MS 10000   /* wait for the old session's terminal status */
#define SERIAL_MAX 63            /* BLM serial fields are 64 bytes */

enum { ST_IDLE, ST_ARMING, ST_ARMED, ST_STARTING, ST_ACTIVE };
static const char *const state_name[] = {"idle", "arming", "armed", "starting", "active"};
enum { PIN_PENDING, PIN_OK, PIN_FAILED };
static const char *const pin_name[] = {"pending", "ok", "failed"};
enum { END_NONE, END_CONTROL, END_USB_AA, END_MODE_MTP, END_DISCONNECTED, END_SESSION_GONE,
       END_START_TIMEOUT, END_WIRED, END_COUNT };
static const char *const end_name[] = {"none", "control", "usb-aa-attach", "connect-mode-mtp",
    "disconnected", "session-stopped", "start-timeout", "wired-session"};

static volatile int g_state = ST_IDLE;
static volatile int g_pin = PIN_PENDING;
static volatile unsigned g_seq;
static volatile int g_end_reason;
static volatile uint32_t g_end_detail;
static volatile unsigned g_ended;
static volatile int g_wired_busy;     /* a non-wireless AA start was seen and has not ended */
static volatile int g_teardown;       /* an ended wireless session's terminal status is outstanding */
static volatile int g_unconfirmed;    /* a teardown timed out: wireless refused until a status 0 */
static volatile int g_detach_pending; /* fake detach owed (held until the receiver answered) */
static volatile int g_progress;       /* receiver reported 0x301/0x302 for this wireless start */
static char g_serial[WAA_DEVINFO_FIELD], g_name[WAA_DEVINFO_FIELD], g_mac[18];

static long long mono_ms(void)
{
#if WAA_MUTATION == 6
    return (long long)time(0) * 1000; /* negative control: wall clock */
#else
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t); /* glibc's clock_gettime needs librt here */
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
#endif
}

/* ---- wake-up pipe and diagnostic ring ------------------------------------------------- */
static int g_wake_r = -1, g_wake_w = -1;
static volatile int g_wake_pending;
static void wake(void)
{
    __sync_fetch_and_add(&g_seq, 1);
    if (g_wake_w >= 0 && __sync_bool_compare_and_swap(&g_wake_pending, 0, 1)) {
        int e = errno;
        if (write(g_wake_w, "w", 1) < 0) {} /* O_NONBLOCK: never blocks */
        errno = e;
    }
}
/* Diagnostic only: may lose or reorder entries under contention; nothing decides on it. */
enum { EV_FAKE_ATTACH = 1, EV_FAKE_DETACH, EV_START_WIFI, EV_DEVCONN_WIFI, EV_CDRP_SWALLOW,
       EV_SETTINGS_FAKE, EV_HOLD_DEVMGR, EV_HOLD_CDRP, EV_REPLAY_DEVMGR, EV_REPLAY_CDRP,
       EV_STATUS, EV_REGISTERED, EV_CDRP_REGISTERED, EV_OBSERVER, EV_CANCEL_HELD, EV_HOLD_FULL,
       EV_WIRED_START, EV_CONFIRM_SWALLOW };
static const char *const ev_name[] = {"", "fake-attach", "fake-detach", "start-transport-2",
    "devconn-transport-2", "cdrp-set-swallowed", "settings-answered", "hold-devmgr", "hold-cdrp",
    "replay-devmgr", "replay-cdrp", "status", "devmgr-registered", "cdrp-registered",
    "observer-installed", "held-attach-cancelled", "hold-ring-full", "wired-start",
    "cdrp-confirm-swallowed"};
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
enum { R_REGISTER, R_SETTINGS, R_START, R_DEVCONN, R_CDRP_SET, R_CDRP_CONFIRM, R_CDRP_ENABLE, R_COUNT };
static void *volatile g_real[R_COUNT];
static const char *const r_lib[R_COUNT] = {"libdevmgr_interface.so", "libdevmgr_interface.so",
    "libaap_interface.so", "libaap_interface.so", "libjcicdrp_client.so", "libjcicdrp_client.so",
    "libjcicdrp_client.so"};
static const char *const r_name[R_COUNT] = {"eDevMgrRegisterProcess", "eDevMgrGetDeviceSettings",
    "aap_start_session", "aap_device_connection_status", "CDRP_SetDeviceSettings",
    "CDRP_SetConfirmationDialogResult", "CDRP_ConnectedDeviceSignal_enable"};
/* errno-preserving; normally runs once during activation */
static void *real(int i)
{
    void *p = g_real[i];
    if (!p) {
        int e = errno;
        void *h = dlopen(r_lib[i], RTLD_NOW | RTLD_NOLOAD);
        p = h ? dlsym(h, r_name[i]) : 0;
        if (h) dlclose(h);
        if (p == dlsym(RTLD_DEFAULT, r_name[i])) {
            Dl_info me, it;
            if (dladdr((void *)real, &me) && dladdr(p, &it) && me.dli_fbase == it.dli_fbase) p = 0;
        }
        if (p) g_real[i] = p;
        errno = e;
    }
    return p;
}

/* ---- activation (pin) -------------------------------------------------------------------- */
static uintptr_t g_iface_bias;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void activate_once(void);
static int pinned(void)
{
    if (g_pin == PIN_PENDING) {
        int e = errno;
        pthread_once(&g_once, activate_once);
        errno = e;
    }
    return g_pin == PIN_OK;
}

/* ---- devmgr: registration and held events ----------------------------------------------- */
static waa_mirror_cbs g_orig;          /* the BLM's table (copied: the BLM passes a stack copy) */
static waa_mirror_cbs g_wrap_cbs;
static volatile int g_registered;      /* a substituted mirror registration succeeded */
static void *g_devmgr_user, *g_devmgr_proc;

static void fill_fake(sDevMgrDeviceInfo *d)
{
    memset(d, 0, sizeof *d);
    d->type = WAA_DEVTYPE_AA;
    d->handle = FAKE_HANDLE;
    d->transport = WAA_TRANSPORT_WIFI;
    d->vendor_id = 0x18d1;
    d->product_id = 0x2d00;
    memcpy(d->name, g_name, sizeof g_name);
    memcpy(d->usb_serial, g_serial, sizeof g_serial);
    memcpy(d->bt_mac, g_mac, sizeof g_mac);
}
static void post_fake(int attach)
{
    sDevMgrDeviceInfo d;
    uint32_t cause[2] = {0, 0};
    fill_fake(&d);
    push(attach ? EV_FAKE_ATTACH : EV_FAKE_DETACH, 0, 0);
    if (attach && g_orig.enabled) g_orig.enabled(g_devmgr_proc, &d, g_devmgr_user);
    if (!attach && g_orig.disabled) g_orig.disabled(g_devmgr_proc, &d, cause, g_devmgr_user);
}

/* Held while a wireless session (accepted TCP onwards) or its teardown owns the BLM's device
 * record. While merely armed there is no wireless record to protect. */
#define HOLDING() (g_state >= ST_STARTING || g_teardown)
enum { HOLD_SLOTS = 8 };
struct held_dev { int attach; void *proc, *user; uint32_t cause[2]; sDevMgrDeviceInfo info; };
static struct held_dev g_hd[HOLD_SLOTS];
static volatile int g_hd_dead[HOLD_SLOTS];          /* cancelled before replay */
static volatile uint32_t g_hd_w, g_hd_r;            /* producer: devmgr thread; consumer: control */
struct held_cdrp { void *conn, *user; uint32_t type, len; char serial[SERIAL_MAX + 1]; };
static struct held_cdrp g_hc[HOLD_SLOTS];
static volatile uint32_t g_hc_w, g_hc_r;            /* producer: D-Bus thread; consumer: control */
static volatile int g_hold_overflow;
static waa_cdrp_device_cb g_cdrp_cb;
static void *g_cdrp_user;
static volatile int g_cdrp_registered;

static void hold_dev(int attach, void *proc, sDevMgrDeviceInfo *info, void *cause, void *user)
{
    uint32_t w = g_hd_w;
    if (w - g_hd_r >= HOLD_SLOTS) { g_hold_overflow = 1; push(EV_HOLD_FULL, info->type, info->handle); return; }
    struct held_dev *h = &g_hd[w % HOLD_SLOTS];
    h->attach = attach; h->proc = proc; h->user = user;
    h->cause[0] = h->cause[1] = 0;
    if (cause) memcpy(h->cause, cause, sizeof h->cause);
    memcpy(&h->info, info, sizeof h->info);
    g_hd_dead[w % HOLD_SLOTS] = 0;
    __sync_synchronize();
    g_hd_w = w + 1;
    push(EV_HOLD_DEVMGR, info->type | (attach ? 0x10000u : 0), info->handle);
    wake();
}

/* End the wireless session exactly like a cable pull. Any thread; idempotent. */
static void flush_detach(void)
{
    if (__sync_bool_compare_and_swap(&g_detach_pending, 1, 0)) post_fake(0);
}
static void end_wireless(int reason, uint32_t detail)
{
    int prev;
    do {
        prev = g_state;
        if (prev == ST_IDLE) return;
    } while (!__sync_bool_compare_and_swap(&g_state, prev, ST_IDLE));
    g_end_reason = reason;
    g_end_detail = detail;
    if (prev >= ST_ARMED) __sync_fetch_and_add(&g_ended, 1);
    if (prev >= ST_STARTING) {
#if WAA_MUTATION != 5
        g_teardown = 1; /* successors wait for the old session's terminal status */
#endif
        g_detach_pending = 1;
        __sync_synchronize();
        /* the receiver rejects a stop during its start (0x109, not retried by the BLM) */
        if (prev == ST_ACTIVE || g_progress) flush_detach();
    }
    wake();
}

static void w_enabled(void *proc, sDevMgrDeviceInfo *info, void *user)
{
    if (info && info->type == WAA_DEVTYPE_AA && g_state != ST_IDLE)
        end_wireless(END_USB_AA, info->handle); /* USB wins */
    if (info && (HOLDING() || g_hd_w != g_hd_r)) { hold_dev(1, proc, info, 0, user); return; }
    g_orig.enabled(proc, info, user);
}
static void w_disabled(void *proc, sDevMgrDeviceInfo *info, void *cause, void *user)
{
    if (info) {
        /* a device that leaves while its attach is held: both events vanish */
        for (uint32_t i = g_hd_r; i != g_hd_w; i++) {
            struct held_dev *h = &g_hd[i % HOLD_SLOTS];
            if (h->attach && h->info.handle == info->handle && !g_hd_dead[i % HOLD_SLOTS] &&
                __sync_bool_compare_and_swap(&g_hd_dead[i % HOLD_SLOTS], 0, 1)) {
                push(EV_CANCEL_HELD, info->type, info->handle);
                return;
            }
        }
        if (HOLDING() || g_hd_w != g_hd_r) { hold_dev(0, proc, info, cause, user); return; }
    }
    g_orig.disabled(proc, info, cause, user);
}
static void w_notify(void *proc, sDevMgrDeviceInfo *info, uint32_t up, void *user)
{
    g_orig.notify(proc, info, up, user);
}

EXPORT int eDevMgrRegisterProcess(uint32_t *proc_out, uint32_t mask, waa_devmgr_reg *reg, void *user)
{
    typedef int (*fn)(uint32_t *, uint32_t, waa_devmgr_reg *, void *);
    int sub = (mask & WAA_DEVMGR_MIRROR_CTL) && reg && reg->mirror_ctl && pinned();
#if WAA_MUTATION == 4
    sub = (mask & WAA_DEVMGR_MIRROR_CTL) && reg && reg->mirror_ctl; /* negative control */
#endif
    fn real_ = (fn)real(R_REGISTER);
    if (!real_) return 0x47;
    if (!sub) return real_(proc_out, mask, reg, user);
    waa_devmgr_reg copy = *reg; /* never write into the caller's structures */
    g_orig = *reg->mirror_ctl;
    g_wrap_cbs.enabled = g_orig.enabled ? w_enabled : 0;
    g_wrap_cbs.disabled = g_orig.disabled ? w_disabled : 0;
    g_wrap_cbs.notify = g_orig.notify ? w_notify : 0;
    copy.mirror_ctl = &g_wrap_cbs;
    g_devmgr_user = user;
    int r = real_(proc_out, mask, &copy, user);
    if (r == WAA_DEVMGR_OK) {
        if (proc_out) g_devmgr_proc = (void *)(uintptr_t)*proc_out;
        g_registered = 1;
    }
    push(EV_REGISTERED, mask, (uint32_t)r);
    wake();
    return r;
}

/* ---- H2: the fake handle is always ours ------------------------------------------------- */
EXPORT int eDevMgrGetDeviceSettings(uint32_t proc, uint32_t handle, uint32_t *out)
{
    typedef int (*fn)(uint32_t, uint32_t, uint32_t *);
    int ours = handle == FAKE_HANDLE && out && g_pin == PIN_OK;
#if WAA_MUTATION == 2
    ours = 0; /* negative control: the fake handle goes to the real devmgr */
#endif
    if (ours) {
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

/* ---- H4: the status observer and its installation -------------------------------------- */
static volatile waa_status_cb g_prev_status;
static void *volatile g_obs_session;   /* session object the observer was installed on */
static int status_observer(void *user, void *info);
/* Only called with a session that is known to be live (from H3, or at `arm`). */
static void install_observer(uint8_t *s)
{
    if (!s || s == g_obs_session) return;
    waa_status_cb *cb = (waa_status_cb *)(s + WAA_SESS_STATUS_CB);
    waa_status_cb cur = *cb;
    if (cur != status_observer) {
        if (!cur) return;
        g_prev_status = cur;
        __sync_synchronize();
        *cb = status_observer; /* one aligned word; the dispatcher reads it per callback */
        __sync_synchronize();
    }
    g_obs_session = s;
    push(EV_OBSERVER, (uint32_t)(uintptr_t)s, (uint32_t)(uintptr_t)cur);
}

/* ---- H3 / H5 ---------------------------------------------------------------------------- */
static int is_pseudo(const char *s)
{
    return s && g_serial[0] && !strncmp(s, g_serial, WAA_DEVINFO_FIELD);
}
EXPORT int aap_start_session(void **session, uint8_t *start_info)
{
    typedef int (*fn)(void **, uint8_t *);
    if (g_pin == PIN_OK) {
        if (session && *session) install_observer(*session); /* the BLM uses this session now */
        if (start_info && g_state == ST_STARTING &&
            is_pseudo((const char *)start_info + WAA_STARTINFO_DEVINFO + WAA_DEVINFO_SERIAL)) {
            *(uint32_t *)(start_info + WAA_STARTINFO_DEVINFO + WAA_DEVINFO_TRANSPORT) = WAA_TRANSPORT_WIFI;
            push(EV_START_WIFI, 0, 0);
        } else if (start_info) {
            g_wired_busy = 1;
            push(EV_WIRED_START, 0, 0);
            wake();
        }
    }
    fn real_ = (fn)real(R_START);
    return real_ ? real_(session, start_info) : -1;
}
EXPORT int aap_device_connection_status(void **session, uint8_t *st)
{
    typedef int (*fn)(void **, uint8_t *);
    /* Runs from StopSession, usually after the shim went idle: match the serial only. */
    if (st && g_pin == PIN_OK && is_pseudo((const char *)st + WAA_DEVCONN_DEVINFO + WAA_DEVINFO_SERIAL)) {
#if WAA_MUTATION != 1
        *(uint32_t *)(st + WAA_DEVCONN_DEVINFO + WAA_DEVINFO_TRANSPORT) = WAA_TRANSPORT_WIFI;
#endif
        push(EV_DEVCONN_WIFI, *(uint32_t *)st, 0);
#if WAA_MUTATION == 3
        sleep(5); /* negative control: block the BLM worker (StopSession) past the L5 budget */
#endif
    }
    fn real_ = (fn)real(R_DEVCONN);
    return real_ ? real_(session, st) : -1;
}

/* ---- H6 / H6b / H7 ---------------------------------------------------------------------- */
EXPORT int CDRP_SetDeviceSettings(void *conn, uint32_t mode, const char *serial, uint32_t len, void *cb, void *user)
{
    typedef int (*fn)(void *, uint32_t, const char *, uint32_t, void *, void *);
    if (g_pin == PIN_OK && is_pseudo(serial)) {
        push(EV_CDRP_SWALLOW, mode, 0);
        if (mode == 4) end_wireless(END_MODE_MTP, mode);
        return 0; /* SwitchConnectMode ignores the result; its callback only logs */
    }
    fn real_ = (fn)real(R_CDRP_SET);
    return real_ ? real_(conn, mode, serial, len, cb, user) : -1;
}
EXPORT int CDRP_SetConfirmationDialogResult(void *conn, uint32_t mode, const char *serial, uint32_t len,
                                            void *cb, void *user)
{
    typedef int (*fn)(void *, uint32_t, const char *, uint32_t, void *, void *);
    if (g_pin == PIN_OK && is_pseudo(serial)) {
        push(EV_CONFIRM_SWALLOW, mode, 0);
        if (mode == 4) end_wireless(END_MODE_MTP, mode);
        return 0; /* same log-only completion callback as SetDeviceSettings */
    }
    fn real_ = (fn)real(R_CDRP_CONFIRM);
    return real_ ? real_(conn, mode, serial, len, cb, user) : -1;
}
static void w_cdrp(void *conn, uint32_t type, const char *serial, uint32_t len, void *user)
{
    if (HOLDING() || g_hc_w != g_hc_r) {
        uint32_t w = g_hc_w;
        if (w - g_hc_r >= HOLD_SLOTS) { g_hold_overflow = 1; push(EV_HOLD_FULL, type, 0xcd); return; }
        struct held_cdrp *h = &g_hc[w % HOLD_SLOTS];
        uint32_t n = 0;
        if (serial) while (n < len && n < SERIAL_MAX && serial[n]) n++;
        h->conn = conn; h->user = user; h->type = type; h->len = n;
        memcpy(h->serial, serial ? serial : "", n);
        h->serial[n] = 0;
        __sync_synchronize();
        g_hc_w = w + 1;
        push(EV_HOLD_CDRP, type, n);
        wake();
        return;
    }
    g_cdrp_cb(conn, type, serial, len, user);
}
EXPORT int CDRP_ConnectedDeviceSignal_enable(void *conn, uint32_t enable, waa_cdrp_device_cb cb, void *user)
{
    typedef int (*fn)(void *, uint32_t, waa_cdrp_device_cb, void *);
    int sub = cb && pinned();
#if WAA_MUTATION == 4
    sub = cb != 0;
#endif
    fn real_ = (fn)real(R_CDRP_ENABLE);
    if (!real_) return -1;
    if (!sub) return real_(conn, enable, cb, user);
    if (!enable) { /* disable: hand back the pointer the client knows */
        int r = real_(conn, enable, cb == g_cdrp_cb ? w_cdrp : cb, user);
        if (cb == g_cdrp_cb && r == 0) g_cdrp_registered = 0;
        return r;
    }
    g_cdrp_cb = cb;
    g_cdrp_user = user;
    int r = real_(conn, enable, w_cdrp, user);
    if (r == 0) g_cdrp_registered = 1;
    push(EV_CDRP_REGISTERED, enable, (uint32_t)r);
    wake();
    return r;
}

/* ---- H4 observer (libaap_interface callback thread) ------------------------------------ */
static int status_observer(void *user, void *info)
{
    uint32_t st = info ? ((uint32_t *)info)[0] : 0xffffffffu;
    uint32_t detail = info ? ((uint32_t *)info)[1] : 0;
    int s = g_state, terminal = 0;
    push(EV_STATUS, st, detail);
    if (g_detach_pending && st != WAA_ST_TCP_ACCEPTED) flush_detach(); /* receiver answered the start */
    if ((st == WAA_ST_CONNECTING || st == WAA_ST_CONNECTED) && s >= ST_STARTING) g_progress = 1;
    if (st == WAA_ST_TCP_ACCEPTED && s == ST_ARMED) {
        if (g_wired_busy) {
            end_wireless(END_WIRED, 0); /* a wired session owns the BLM: never start over it */
        } else if (__sync_bool_compare_and_swap(&g_state, ST_ARMED, ST_STARTING)) {
            g_progress = 0;
            wake();
            post_fake(1); /* worker: StoreDeviceInfo + StartSession */
        }
    } else if (st == WAA_ST_CONNECTED && s == ST_STARTING) {
        if (__sync_bool_compare_and_swap(&g_state, ST_STARTING, ST_ACTIVE)) wake();
    } else if ((st == WAA_ST_DISCONNECTED || st == WAA_ST_INVALID) && s >= ST_STARTING) {
        end_wireless(st ? END_DISCONNECTED : END_SESSION_GONE, st ? detail : 0);
        flush_detach(); /* queued before this status' own worker */
        terminal = st == WAA_ST_INVALID;
    } else if (st == WAA_ST_INVALID && g_teardown) {
        terminal = 1;
    } else if (s == ST_IDLE && !g_teardown && (st == WAA_ST_INVALID || st == WAA_ST_DISCONNECTED)) {
        if (g_wired_busy) { g_wired_busy = 0; wake(); }
        if (st == WAA_ST_INVALID && g_unconfirmed) { g_unconfirmed = 0; wake(); }
    }
    waa_status_cb prev = g_prev_status;
    int r = prev ? prev(user, info) : 0;
    /* The terminal status' own BLM job (DeactivateAapSession -> ClearDeviceInfo) is queued now:
     * successors held behind it may be replayed. */
    if (terminal) {
        g_teardown = 0;
        g_unconfirmed = 0;
        wake();
    }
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
static long long g_pin_ms = -1;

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

static int ready(void)
{
    return g_pin == PIN_OK && g_state == ST_IDLE && !g_teardown && !g_unconfirmed && !g_wired_busy &&
           g_registered && g_hd_w == g_hd_r && g_hc_w == g_hc_r;
}
/* Returns 0 when the state file was published. */
static int write_state(void)
{
    char tmp[128], path[128], b[640];
    snprintf(tmp, sizeof tmp, "%s/state.tmp", g_dir);
    snprintf(path, sizeof path, "%s/state", g_dir);
    int er = g_end_reason;
    int n = snprintf(b, sizeof b,
        "gen=%s seq=%u ready=%d state=%s teardown=%d cleanup=%s pin=%s wired_busy=%d serial=%s ended=%u "
        "last_end=%s last_detail=%#x held_overflow=%d cmd_seq=%u last_cmd=%s\n",
        g_gen, g_seq, ready(), state_name[g_state], g_teardown, g_unconfirmed ? "unconfirmed" : "confirmed",
        pin_name[g_pin], g_wired_busy, g_serial[0] ? g_serial : "-", g_ended,
        er >= 0 && er < END_COUNT ? end_name[er] : "?", g_end_detail, g_hold_overflow, g_cmd_seq, g_last_cmd);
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

static uint8_t *iface_session_value(void)
{
    return *(uint8_t **)(g_iface_bias + WAA_IFACE_G_SESSION); /* reading the global is safe */
}
static int request_listener(uint8_t *s, const char *ip, unsigned port)
{
    static waa_update_info info;
    void *h = dlopen("libaap_interface.so", RTLD_NOW | RTLD_NOLOAD);
    waa_update_info_fn upd = h ? (waa_update_info_fn)dlsym(h, "aap_update_info") : 0;
    if (h) dlclose(h);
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
        unsigned long long id = ok ? strtoull(d, 0, 10) : 0;
        if (!ok || id > 0xffffffffULL) { snprintf(reply, sizeof reply, "arm-refused:bad-key"); return; }
        snprintf(serial, sizeof serial, "WAA-BCA%llu", id);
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
        snprintf(mac, sizeof mac, "%s", key);
    }
    uint8_t *s = iface_session_value();
    const char *why = g_pin != PIN_OK ? (g_pin == PIN_FAILED ? "pin-failed" : "pin-pending")
                    : g_state != ST_IDLE || g_teardown ? "busy"
                    : g_unconfirmed ? "cleanup-unconfirmed"
                    : g_wired_busy ? "wired-session"
                    : !g_registered ? "no-devmgr-registration"
                    : g_hd_w != g_hd_r || g_hc_w != g_hc_r ? "busy"
                    : !s || !s[WAA_SESS_CONNECTED] ? "no-aap-session" : 0;
    if (why) { snprintf(reply, sizeof reply, "arm-refused:%s", why); return; }
    install_observer(s); /* at arm: the BLM's session is live */
    if (!__sync_bool_compare_and_swap(&g_state, ST_IDLE, ST_ARMING)) { snprintf(reply, sizeof reply, "arm-refused:busy"); return; }
    int rc = request_listener(s, ip, port);
    if (rc || g_wired_busy) {
        __sync_bool_compare_and_swap(&g_state, ST_ARMING, ST_IDLE);
        snprintf(reply, sizeof reply, rc ? "arm-refused:update-info-%#x" : "arm-refused:wired-session", (unsigned)rc);
        wake();
        return;
    }
    /* publish the identity only now; a USB attach during the IPC ended the arming */
    snprintf(g_serial, sizeof g_serial, "%s", serial);
    snprintf(g_mac, sizeof g_mac, "%s", mac);
    snprintf(g_name, sizeof g_name, "%s", name[0] ? name : "Android");
    g_end_reason = END_NONE;
    g_end_detail = 0;
    if (!__sync_bool_compare_and_swap(&g_state, ST_ARMING, ST_ARMED)) {
        snprintf(reply, sizeof reply, "arm-refused:usb-attach");
        wake();
        return;
    }
    wake();
    snprintf(reply, sizeof reply, "arm-ok");
    lg("armed %s %s:%u name=%s\n", serial, ip, port, g_name);
}

static void handle_line(char *l)
{
    g_cmd_seq++;
    if (!strncmp(l, "arm ", 4)) cmd_arm(l + 4);
    else if (!strcmp(l, "end")) { end_wireless(END_CONTROL, 0); g_last_cmd = "end"; }
    else if (!strcmp(l, "status")) g_last_cmd = "status";
    else g_last_cmd = "unknown-command";
    lg("cmd '%.60s' -> %s\n", l, g_last_cmd);
    wake();
}

/* Replay held physical events once nothing owns the BLM any more. Control thread only. */
static void replay_held(void)
{
    while (!HOLDING() && g_hd_r != g_hd_w) {
        uint32_t i = g_hd_r % HOLD_SLOTS;
        struct held_dev *h = &g_hd[i];
        if (__sync_bool_compare_and_swap(&g_hd_dead[i], 0, 1)) { /* claim: a late detach can no longer cancel it */
            push(EV_REPLAY_DEVMGR, h->info.type | (h->attach ? 0x10000u : 0), h->info.handle);
            if (h->attach) g_orig.enabled(h->proc, &h->info, h->user);
            else g_orig.disabled(h->proc, &h->info, h->cause, h->user);
        }
        __sync_synchronize();
        g_hd_r++;
    }
    while (!HOLDING() && g_hc_r != g_hc_w) {
        struct held_cdrp *h = &g_hc[g_hc_r % HOLD_SLOTS];
        push(EV_REPLAY_CDRP, h->type, h->len);
        g_cdrp_cb(h->conn, h->type, h->serial, h->len, h->user);
        __sync_synchronize();
        g_hc_r++;
    }
}

static void *control_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char buf[256];
    size_t have = 0;
    int discarding = 0, last_state = -1;
    unsigned written = ~0u;
    long long starting_since = 0, teardown_since = 0, pending_since = 0;
    lg("control thread up (pin %lld ms)\n", g_pin_ms);
    for (;;) {
        int busy = g_state != ST_IDLE || g_teardown || g_detach_pending || g_hd_w != g_hd_r ||
                   g_hc_w != g_hc_r || written != g_seq;
        struct pollfd p[2] = {{fd, POLLIN, 0}, {g_wake_r, POLLIN, 0}};
        int r = poll(p, 2, busy ? 100 : -1); /* idle: sleep until a command or a hook wakes us */
        if (r > 0 && (p[1].revents & POLLIN)) {
            char x[16];
            g_wake_pending = 0;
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
                    else if (!discarding) { g_cmd_seq++; g_last_cmd = "bad-command"; wake(); }
                    discarding = 0;
                    have -= (size_t)(nl + 1 - buf);
                    memmove(buf, nl + 1, have);
                }
                if (have == sizeof buf - 1) { /* over-long line: drop it through its newline */
                    if (!discarding) { g_cmd_seq++; g_last_cmd = "bad-command"; wake(); }
                    discarding = 1;
                    have = 0;
                }
            }
        }
        drain_ring();
        long long now = mono_ms();
        int s = g_state;
        if (s == ST_STARTING && last_state != ST_STARTING) starting_since = now;
        if (s == ST_STARTING && now - starting_since > START_TIMEOUT_MS) end_wireless(END_START_TIMEOUT, 0);
        if (!g_detach_pending) pending_since = 0;
        else if (!pending_since) pending_since = now;
        else if (now - pending_since >= DETACH_HOLD_MS) { lg("releasing held detach (no receiver status)\n"); flush_detach(); }
        if (!g_teardown) teardown_since = 0;
        else if (!teardown_since) teardown_since = now;
        else if (now - teardown_since >= TEARDOWN_HOLD_MS) {
            /* the old session never reported its end: a plugged-in phone must not be lost, but
             * wireless stays refused until the receiver reports a session end again */
            lg("teardown not confirmed by the receiver: replaying held events, wireless refused\n");
            g_unconfirmed = 1;
            g_teardown = 0;
            wake();
        }
        replay_held();
        if (s != last_state) { lg("state %s\n", state_name[s]); last_state = s; }
        unsigned seq = g_seq;
        if (seq != written && !write_state()) written = seq;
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
    g_pin_ms = mono_ms() - t0;
    for (int i = 0; i < R_COUNT; i++) real(i); /* hooks never resolve later */
    g_iface_bias = ib;
    /* control directory (also for a failed pin, so the daemon can see pin=failed) */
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
            for (int i = 0; i < 2 && pipefd[i] >= 0; i++) { /* pipe2 would need GLIBC_2.9 */
                fcntl(pipefd[i], F_SETFL, O_NONBLOCK);
                fcntl(pipefd[i], F_SETFD, FD_CLOEXEC);
            }
        }
    } else if (!why) {
        why = "control directory is not private";
    }
    if (why) {
        g_pin = PIN_FAILED;
        if (fd >= 0) close(fd);
        if (keep >= 0) close(keep);
        lg("pin failed (%s; blm=%s iface=%s, %lld ms): pass-through for the life of this process\n", why, bp, ip, g_pin_ms);
        if (dir_ok) write_state();
        return;
    }
    g_wake_r = pipefd[0];
    g_wake_w = pipefd[1];
    g_pin = PIN_OK;
    lg("pinned blm bias=%#lx iface bias=%#lx in %lld ms\n", (unsigned long)bb, (unsigned long)ib, g_pin_ms);
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 64 * 1024);
    if (pthread_create(&t, &a, control_thread, (void *)(intptr_t)fd)) {
        g_pin = PIN_FAILED; /* nothing armed can ever be controlled: stay a pass-through */
        lg("no control thread: pass-through\n");
    }
    pthread_attr_destroy(&a);
    write_state();
}
