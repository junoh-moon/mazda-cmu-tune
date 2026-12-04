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
 *   H9 SM_SVC_IsRunning                  the service loop's stop: retires (sticky before activation)
 *   H10 SM_SVC_HandlePing                runs as a job on jciAAPA's single worker thread (the thread of
 *                                        every BLM aap_* request): the shim's own receiver request
 *                                        (listener) runs here, never concurrently with a BLM request;
 *                                        also samples the AAP session's availability
 *   H4b (data) session pairing-request callback word (+0x34), chained: the phone's in-session
 *                                        Bluetooth pairing request reached jciAAPA (`pairreq`)
 *   H11 JCIDBUS_signal_create            the BLM's NotifyBTConnectionComplete signal: jciAAPA
 *                                        activated the session (`activated`)
 *   H12 aap_create_session               stream mode: the installer's derived attribute XML (30/60 fps and AAC-LC
 *                                        media advertised) instead of the stock path, when safe
 *   H13 aap_send_key_input               recovery (R, CONTROL.md v3.7): one MEDIA_PLAY pair past a later
 *                                        preloaded key filter after the shim's ResumeLastMode call (H10)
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
#include "receiver_pin.h"
#include "waa_abi.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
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
       END_START_TIMEOUT, END_WIRED, END_OVERFLOW, END_SERVICE_STOP, END_START_ERROR, END_COUNT };
static const char *const end_name[] = {"none", "control", "usb-aa-attach", "connect-mode-mtp",
    "disconnected", "session-stopped", "start-timeout", "wired-session", "hold-overflow", "service-stop",
    "start-error"};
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
    char serial[WAA_DEVINFO_FIELD];
    void *obs_session;         /* session the observer was installed on (retired at the boundary) */
    int activated, pairreq;    /* latest attempt: jciAAPA activated it / the phone's pairing request seen */
    int btstart;               /* latest attempt: jciAAPA emitted StartBtConnection (asks BCA for the BT link) */
    int aap_session;           /* the stock AAP session exists and is connected to aap_service */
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
       EV_DROP_STALE, EV_START_ERROR, EV_DIRECT, EV_START_RESULT, EV_PAIRREQ, EV_ACTIVATED, EV_REQUEST,
       EV_START_ENDED, EV_BT_SIGNAL, EV_CREATE_UNRESOLVED };
static const char *const ev_name[] = {"", "fake-attach", "fake-detach", "start-transport-2",
    "devconn-transport-2", "cdrp-set-swallowed", "settings-answered", "hold", "replay", "status",
    "devmgr-registered", "cdrp-registered", "observer-installed", "held-cancelled", "hold-overflow",
    "wired-start", "cdrp-confirm-swallowed", "retired", "held-stale-dropped", "start-error", "direct",
    "start-result", "pairing-request", "activated", "receiver-request", "attempt-start-error", "bt-signal",
    "create-session-unresolved"};
/* t: the event's own monotonic ms (low 32 bits), taken when it happened, not when it is logged */
struct ev { volatile uint32_t seq; uint32_t t, code, a, b; };
static struct ev g_ring[64];
static volatile uint32_t g_ring_w;
static void push(uint32_t code, uint32_t a, uint32_t b)
{
    uint32_t i = __sync_fetch_and_add(&g_ring_w, 1);
    struct ev *e = &g_ring[i & 63];
    e->t = (uint32_t)mono_ms();
    e->code = code; e->a = a; e->b = b;
    __sync_synchronize();
    e->seq = i + 1;
}

/* ---- real functions --------------------------------------------------------------------- */
enum { R_REGISTER, R_SETTINGS, R_START, R_DEVCONN, R_CDRP_SET, R_CDRP_CONFIRM, R_CDRP_ENABLE,
       R_RM_UNSUB, R_UPDATE, R_SIGNAL, R_CREATE, R_KEY, R_COUNT };
static void *volatile g_real[R_COUNT];
static const char *const r_lib[R_COUNT] = {"libdevmgr_interface.so", "libdevmgr_interface.so",
    "libaap_interface.so", "libaap_interface.so", "libjcicdrp_client.so", "libjcicdrp_client.so",
    "libjcicdrp_client.so", "libjcirm_consumer.so", "libaap_interface.so", "libjcidbus.so", "libaap_interface.so",
    "libaap_interface.so"};
static const char *const r_name[R_COUNT] = {"eDevMgrRegisterProcess", "eDevMgrGetDeviceSettings",
    "aap_start_session", "aap_device_connection_status", "CDRP_SetDeviceSettings",
    "CDRP_SetConfirmationDialogResult", "CDRP_ConnectedDeviceSignal_enable", "RM_CONS_UnsubscribeFromEvent",
    "aap_update_info", "JCIDBUS_signal_create", "aap_create_session", "aap_send_key_input"};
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
static uintptr_t g_blm_lo, g_blm_hi;       /* its loaded segments [lo, hi) (0 = unknown) */
/* The caller is the pinned BLM. Hot hooks (every service ping, every signal the BLM builds) test the cached
 * segment range (adv2 fable-a: no symbol-table walk per ping); dladdr's object base is the fallback. */
static int from_blm(void *ra)
{
    if (g_blm_hi) return (uintptr_t)ra >= g_blm_lo && (uintptr_t)ra < g_blm_hi;
    Dl_info i;
    return g_blm_base && dladdr(ra, &i) && (uintptr_t)i.dli_fbase == g_blm_base;
}
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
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

static void fill_fake(sDevMgrDeviceInfo *d, const char *serial)
{
    memset(d, 0, sizeof *d);
    d->type = WAA_DEVTYPE_AA;
    d->handle = FAKE_HANDLE;
    d->transport = WAA_TRANSPORT_WIFI;
    d->vendor_id = 0x18d1;
    d->product_id = 0x2d00;
    memcpy(d->name, "Android", sizeof "Android");
    snprintf(d->usb_serial, WAA_DEVINFO_FIELD, "%s", serial);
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
 * (they are what ends the hold), so they overtake held physical events and nothing else.
 * After retirement nothing is queued or delivered by the shim any more: the backlog is discarded
 * and native events go straight to their OEM callback (F2). */
enum { K_ATTACH = 1, K_DETACH, K_CDRP, K_FAKE_ATTACH, K_FAKE_DETACH };
#define PHYS(k) ((k) <= K_CDRP)
#define HOLDING_LOCKED() (O.state >= ST_STARTING || O.teardown)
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
static unsigned g_fake_detach_owed; /* fake detaches queued or in flight (F3a) */
static pthread_cond_t g_done;      /* CLOCK_MONOTONIC (F3d) */
static pthread_once_t g_cond_once = PTHREAD_ONCE_INIT;
static void cond_init(void)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&g_done, &a);
    pthread_condattr_destroy(&a);
}

/* Published physical identities (F4): a devmgr device whose enable crossed the dispatch boundary
 * (until its disable crossed it), and CDRP serials whose type-4 store crossed it (until type 0). */
#define PUB_SLOTS 8
static struct { int used, aa; unsigned gen; uint32_t handle; char serial[SERIAL_MAX + 1]; } g_pub_dev[PUB_SLOTS];
static struct { int used; unsigned gen; char serial[SERIAL_MAX + 1]; } g_pub_store[PUB_SLOTS];
/* Same physical device: same registration and handle, and the same serial when both have one. */
static int same_dev(unsigned g1, uint32_t h1, const char *s1, unsigned g2, uint32_t h2, const char *s2)
{
    return g1 == g2 && h1 == h2 && (!s1[0] || !s2[0] || !strncmp(s1, s2, SERIAL_MAX));
}
static int g_pub_unsure; /* a publication table was full once: no departure is swallowed any more */
/* Certain identity: same registration and handle, and both serials present and equal. */
static int certain_same_dev(unsigned g1, uint32_t h1, const char *s1, unsigned g2, uint32_t h2, const char *s2)
{
    return g1 == g2 && h1 == h2 && s1[0] && s2[0] && !strncmp(s1, s2, SERIAL_MAX);
}
static int dev_published_locked(unsigned gen, uint32_t handle, const char *serial)
{
    for (int i = 0; i < PUB_SLOTS; i++)
        if (g_pub_dev[i].used && same_dev(g_pub_dev[i].gen, g_pub_dev[i].handle, g_pub_dev[i].serial, gen, handle, serial))
            return 1;
    return 0;
}
static int store_published_locked(unsigned gen, const char *serial)
{
    for (int i = 0; i < PUB_SLOTS; i++)
        if (g_pub_store[i].used && g_pub_store[i].gen == gen && !strcmp(g_pub_store[i].serial, serial)) return 1;
    return 0;
}
/* Record that an event crossed the dispatch boundary (g_mx held, just before delivery). */
static void published_locked(const struct held *h)
{
    char s[SERIAL_MAX + 1];
    if (h->kind == K_ATTACH || h->kind == K_DETACH) {
        snprintf(s, sizeof s, "%.*s", SERIAL_MAX, h->info.usb_serial);
        /* a delivered event of this identity ends the recorded lifetime; an ambiguous one (no serial on
         * either side and more than one candidate) makes the record unreliable (R5-3) */
        int cand = 0, at = -1;
        for (int i = 0; i < PUB_SLOTS; i++)
            if (g_pub_dev[i].used && same_dev(g_pub_dev[i].gen, g_pub_dev[i].handle, g_pub_dev[i].serial, h->gen, h->info.handle, s)) {
                cand++;
                if (certain_same_dev(g_pub_dev[i].gen, g_pub_dev[i].handle, g_pub_dev[i].serial, h->gen, h->info.handle, s) || at < 0) at = i;
            }
        if (cand > 1 && !s[0]) g_pub_unsure = 1;
        else if (at >= 0) g_pub_dev[at].used = 0;
        if (h->kind == K_ATTACH) {
            int i = 0;
            while (i < PUB_SLOTS && g_pub_dev[i].used) i++;
            if (i == PUB_SLOTS) g_pub_unsure = 1; /* not recorded: identity knowledge is incomplete */
            else {
                g_pub_dev[i].used = 1; g_pub_dev[i].gen = h->gen; g_pub_dev[i].handle = h->info.handle;
                g_pub_dev[i].aa = h->info.type == WAA_DEVTYPE_AA;
                memcpy(g_pub_dev[i].serial, s, sizeof s);
            }
        }
    } else if (h->kind == K_CDRP && (h->type == 4 || h->type == 0)) {
        for (int i = 0; i < PUB_SLOTS; i++)
            if (g_pub_store[i].used && g_pub_store[i].gen == h->gen && !strcmp(g_pub_store[i].serial, h->serial))
                g_pub_store[i].used = 0;
        if (h->type == 4) {
            int i = 0;
            while (i < PUB_SLOTS && g_pub_store[i].used) i++;
            if (i == PUB_SLOTS) g_pub_unsure = 1;
            else {
                g_pub_store[i].used = 1; g_pub_store[i].gen = h->gen;
                memcpy(g_pub_store[i].serial, h->serial, sizeof h->serial);
            }
        }
    }
}

/* A3: a USB AA phone whose attach reached the BLM and has not left: its wired start may still be
 * queued on the worker (before H3 records the wired owner), so no wireless arm may win meanwhile. */
static int usb_aa_present_locked(void)
{
    for (int i = 0; i < PUB_SLOTS; i++)
        if (g_pub_dev[i].used && g_pub_dev[i].aa && g_pub_dev[i].gen == g_reg_gen) return 1;
    return 0;
}
static int live_locked(void)
{
    while (g_hold_r != g_hold_w && g_hold[g_hold_r % HOLD_SLOTS].dead) g_hold_r++;
    return g_hold_r != g_hold_w;
}
/* A4: room is counted in live entries; dead entries behind a live one are squeezed out (order kept). */
static unsigned live_count_locked(void)
{
    unsigned n = 0;
    for (unsigned i = g_hold_r; i != g_hold_w; i++) n += !g_hold[i % HOLD_SLOTS].dead;
    return n;
}
static void compact_locked(void)
{
    unsigned w = g_hold_r;
    for (unsigned i = g_hold_r; i != g_hold_w; i++)
        if (!g_hold[i % HOLD_SLOTS].dead) {
            if (w != i) g_hold[w % HOLD_SLOTS] = g_hold[i % HOLD_SLOTS];
            w++;
        }
    g_hold_w = w;
}
/* A4: serials whose unpublished CDRP store a devmgr departure cancelled: their later CDRP type 0 has
 * nothing left to undo in the BLM and is swallowed too (one entry per serial, oldest overwritten). */
#define CANCELLED_SLOTS 8
static struct { int used; unsigned gen; char serial[SERIAL_MAX + 1]; } g_cancelled[CANCELLED_SLOTS];
static unsigned g_cancelled_w;
static void remember_cancelled_locked(unsigned gen, const char *serial)
{
    for (int i = 0; i < CANCELLED_SLOTS; i++)
        if (g_cancelled[i].used && g_cancelled[i].gen == gen && !strcmp(g_cancelled[i].serial, serial)) return;
    unsigned i = g_cancelled_w++ % CANCELLED_SLOTS;
    g_cancelled[i].used = 1; g_cancelled[i].gen = gen;
    snprintf(g_cancelled[i].serial, sizeof g_cancelled[i].serial, "%s", serial);
}
static int take_cancelled_locked(unsigned gen, const char *serial)
{
    for (int i = 0; i < CANCELLED_SLOTS; i++)
        if (g_cancelled[i].used && g_cancelled[i].gen == gen && !strcmp(g_cancelled[i].serial, serial)) {
            g_cancelled[i].used = 0;
            return 1;
        }
    return 0;
}
static void kill_locked(struct held *h)
{
    if (h->dead) return;
    h->dead = 1;
    if (h->kind == K_FAKE_DETACH && g_fake_detach_owed) {
        g_fake_detach_owed--;
        pthread_once(&g_cond_once, cond_init);
        pthread_cond_broadcast(&g_done); /* a status may be waiting for it */
    }
}
/* Wait until the predicate holds or the monotonic deadline passes (g_mx held). ms < 0: no deadline. */
static int wait_until_locked(int (*pred)(void), long long ms)
{
    pthread_once(&g_cond_once, cond_init);
    struct timespec now;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &now);
    long long end = (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000 + (ms < 0 ? 0 : ms);
    while (!pred()) {
        struct timespec t;
        syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
        long long cur = (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
        if (ms >= 0 && cur >= end) return 0;
        long long until = ms < 0 ? cur + 1000 : end;
        t.tv_sec = until / 1000;
        t.tv_nsec = (long)(until % 1000) * 1000000L;
        pthread_cond_timedwait(&g_done, &g_mx, &t);
    }
    return 1;
}
static int slot_free(void) { return !g_in_flight; }
static int detach_done_or_retired(void) { return !g_fake_detach_owed || O.retired; }
/* Slot transitions change readiness (held-events): advance the sequence; caller wakes after unlock. */
static void take_slot_locked(void) { g_in_flight = 1; O.seq++; }
static void flight_done(int kind)
{
    pthread_once(&g_cond_once, cond_init);
    LOCK();
    g_in_flight = 0;
    if (kind == K_FAKE_DETACH && g_fake_detach_owed) g_fake_detach_owed--;
    O.seq++;
    pthread_cond_broadcast(&g_done);
    UNLOCK();
    wake();
}
static int append_locked(const struct held *h)
{
    unsigned room = PHYS(h->kind) ? HOLD_PHYS : HOLD_SLOTS; /* fake events keep a reserve */
    live_locked();
    if (live_count_locked() >= room) return 0;
    if (g_hold_w - g_hold_r >= HOLD_SLOTS) compact_locked(); /* the ring is full of gaps */
    g_hold[g_hold_w % HOLD_SLOTS] = *h;
    g_hold_w++;
    if (h->kind == K_FAKE_DETACH) g_fake_detach_owed++;
    O.seq++;
    push(EV_HOLD, h->kind, PHYS(h->kind) ? h->info.handle : h->token);
    return 1;
}
/* The shim's own device for the current identity, delivered in queue order. */
static void enqueue_fake_locked(int kind, unsigned token)
{
    struct held h;
    if (O.retired) return;
    memset(&h, 0, sizeof h);
    h.kind = kind;
    h.token = token;
    fill_fake(&h.info, O.serial);
    if (!append_locked(&h)) { O.overflow = 1; O.seq++; push(EV_OVERFLOW, kind, token); }
}

static void rx_cancel_locked(const char *why); /* R (recovery), below */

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

static void deliver(const struct held *h, waa_enabled_cb en, waa_disabled_cb dis, waa_cdrp_device_cb cd,
                    void *proc, void *user)
{
    if ((h->kind == K_ATTACH || h->kind == K_FAKE_ATTACH) && en) en(proc, (sDevMgrDeviceInfo *)&h->info, user);
    else if ((h->kind == K_DETACH || h->kind == K_FAKE_DETACH) && dis)
        dis(proc, (sDevMgrDeviceInfo *)&h->info, (void *)h->cause, user);
    else if (h->kind == K_CDRP && cd) cd(h->conn, h->type, h->serial, h->len, h->user);
}
/* Deliver one entry. Returns 1 if an entry was consumed, 0 if none is deliverable or the in-flight
 * slot is taken. */
static int dispatch_one(void)
{
    struct held h;
    void *proc = 0, *user = 0;
    LOCK();
    struct held *p = 0;
    if (!g_in_flight && !O.retired && live_locked()) {
        int hold = HOLDING_LOCKED();
        for (unsigned i = g_hold_r; i != g_hold_w && !p; i++) {
            struct held *q = &g_hold[i % HOLD_SLOTS];
            if (!q->dead && (!PHYS(q->kind) || !hold)) p = q;
        }
    }
    if (!p) { UNLOCK(); return 0; }
    h = *p;
    p->dead = 1; /* consumed; a fake detach stays owed until its delivery completes */
    int go;
    if (PHYS(h.kind)) {
        proc = h.proc; user = h.user;
        go = h.kind == K_CDRP ? O.cdrp_registered && h.gen == g_cdrp_gen : h.gen == g_reg_gen;
    } else {
        proc = g_devmgr_proc; user = g_devmgr_user;
        go = h.kind == K_FAKE_DETACH || (O.state == ST_STARTING && O.attempt == h.token);
        if (go && h.kind == K_FAKE_ATTACH) O.attach_posted = 1; /* re-validated, now handed over */
    }
    waa_enabled_cb en = g_orig.enabled;
    waa_disabled_cb dis = g_orig.disabled;
    waa_cdrp_device_cb cd = g_cdrp_cb; /* callback paired with the decision */
    if (go) { take_slot_locked(); if (PHYS(h.kind)) published_locked(&h); }
    else {
        if (h.kind == K_FAKE_DETACH && g_fake_detach_owed) {
            g_fake_detach_owed--;
            pthread_cond_broadcast(&g_done);
        }
        O.seq++;
    }
    UNLOCK();
    wake(); /* the slot change is published (why=held-events while in flight) */
    if (!go) { push(EV_DROP_STALE, h.kind, h.token); return 1; }
    push(h.kind == K_FAKE_ATTACH ? EV_FAKE_ATTACH : h.kind == K_FAKE_DETACH ? EV_FAKE_DETACH : EV_REPLAY,
         h.kind, h.token);
    deliver(&h, en, dis, cd, proc, user);
    flight_done(h.kind);
    return 1;
}
static void dispatch_all(void) { while (dispatch_one()) {} }

/* A physical event (g_mx held on entry, released on return). After retirement: straight to its OEM
 * callback, untouched. Otherwise delivered now through the in-flight slot if nothing is queued, in
 * flight or held, else queued. Overflow: delivered at once anyway (never dropped), but only after the
 * slot is free (never claimed twice), the attempt ends and wireless stays off for this process. */
static void physical_unlock(struct held *h)
{
    waa_enabled_cb en = g_orig.enabled;
    waa_disabled_cb dis = g_orig.disabled;
    waa_cdrp_device_cb cd = g_cdrp_cb;
    if (O.retired) {
        UNLOCK();
        deliver(h, en, dis, cd, h->proc, h->user);
        return;
    }
    int direct = !live_locked() && !g_in_flight && !HOLDING_LOCKED();
    if (!direct && !append_locked(h)) {
        O.overflow = 1;
        O.seq++;
        push(EV_OVERFLOW, h->kind, h->info.handle);
        end_locked(END_OVERFLOW, h->info.handle);
        wait_until_locked(slot_free, -1); /* a BLM queue post: wait for it, never share the slot */
        /* R5-1: re-check under the reservation lock. A retained event whose generation retired (or
         * whose registration target changed) meanwhile belongs to the discarded backlog (F2). */
        if (O.retired || (h->kind == K_CDRP ? !O.cdrp_registered || h->gen != g_cdrp_gen : h->gen != g_reg_gen)) {
            push(EV_DROP_STALE, h->kind, h->gen);
            UNLOCK();
            wake();
            return;
        }
        direct = 1;
    }
    if (direct) {
        take_slot_locked();
        published_locked(h);
        en = g_orig.enabled; dis = g_orig.disabled; cd = g_cdrp_cb;
        /* A5: one line per physical event delivered directly: kind | type << 8, devmgr handle */
        push(EV_DIRECT, (uint32_t)h->kind | (h->kind == K_CDRP ? h->type : h->info.type) << 8,
             h->kind == K_CDRP ? 0 : h->info.handle);
    }
    UNLOCK();
    if (direct) {
        wake();
        deliver(h, en, dis, cd, h->proc, h->user);
        flight_done(h->kind);
    }
    wake();
}

/* Departure (F4): swallowed only for a wholly unpublished lifetime, i.e. no enable of this device
 * crossed the dispatch boundary and its queued attach(es) are cancelled now (with the queued CDRP
 * stores of its serial that were never published either). Otherwise it is delivered in order. */
static int cancel_unpublished_locked(unsigned gen, uint32_t handle, const char *serial)
{
    if (g_pub_unsure || !serial[0] || dev_published_locked(gen, handle, serial)) return 0; /* R5-3 */
    int n = 0;
    for (unsigned i = g_hold_r; i != g_hold_w; i++) {
        struct held *h = &g_hold[i % HOLD_SLOTS];
        char s[SERIAL_MAX + 1];
        snprintf(s, sizeof s, "%.*s", SERIAL_MAX, h->info.usb_serial);
        if (!h->dead && h->kind == K_ATTACH && certain_same_dev(h->gen, h->info.handle, s, gen, handle, serial)) {
            kill_locked(h);
            n++;
        }
    }
    for (unsigned i = g_hold_r; n && serial[0] && i != g_hold_w; i++) {
        struct held *h = &g_hold[i % HOLD_SLOTS];
        if (!h->dead && h->kind == K_CDRP && h->type == 4 && !strcmp(h->serial, serial) &&
            !store_published_locked(h->gen, serial)) {
            kill_locked(h);
            remember_cancelled_locked(h->gen, serial);
        }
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
    if (!O.retired && info->type == WAA_DEVTYPE_AA && O.state != ST_IDLE) end_locked(END_USB_AA, info->handle);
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
    if (!O.retired && cancel_unpublished_locked(h.gen, info->handle, serial)) { UNLOCK(); wake(); return; }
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
static volatile waa_btpair_cb g_prev_btpair;
static int status_observer(void *user, void *info);
static int btpair_observer(void *user, void *event);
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
    waa_btpair_cb *pb = (waa_btpair_cb *)(s + WAA_SESS_BTPAIR_CB);
    waa_btpair_cb pcur = *pb;
    if (pcur && pcur != btpair_observer) { /* same rule: never over a NULL (no NULL check in the dispatcher) */
        g_prev_btpair = pcur;
        __sync_synchronize();
        *pb = btpair_observer;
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
                rx_cancel_locked("wired");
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
    if (tracked) push(EV_START_RESULT, (uint32_t)r, (uint32_t)mine); /* A5 */
    if (r && tracked) { /* an immediate failure starts no session: undo the claim */
        int ended = 0;
        LOCK();
        if ((mine && O.owner == OWN_WIRELESS) || (!mine && O.owner == OWN_WIRED)) {
            O.owner = prev_owner;
            O.owner_attempt = prev_attempt;
            O.wired_progress = prev_wp;
            O.wired_down = prev_wd;
            O.seq++;
        }
        /* A2: the attempt's own start failed synchronously: no receiver session exists, so no status
         * (and no terminal status) will come for it. End it now; the fake detach takes the BLM out of
         * "start requested"; nothing is owed. */
        if (mine && !O.retired && O.state == ST_STARTING) {
            O.state = ST_IDLE;
            O.end_reason = END_START_ERROR;
            O.end_detail = (uint32_t)r;
            O.ended++;
            O.teardown = 0;
            O.detach_pending = 0;
            if (O.attach_posted) enqueue_fake_locked(K_FAKE_DETACH, O.attempt);
            O.seq++;
            ended = 1;
        }
        UNLOCK();
        push(ended ? EV_START_ENDED : EV_START_ERROR, (uint32_t)r, 0);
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
    /* type 0: swallowed only if no store of this serial crossed the dispatch boundary; then its
     * queued stores vanish with it (F4) */
    if (type == 0 && !O.retired && !g_pub_unsure && h.serial[0] && !store_published_locked(h.gen, h.serial)) {
        int gone = 0;
        for (unsigned i = g_hold_r; i != g_hold_w; i++) {
            struct held *q = &g_hold[i % HOLD_SLOTS];
            if (!q->dead && q->kind == K_CDRP && q->type == 4 && q->gen == h.gen && !strcmp(q->serial, h.serial)) {
                kill_locked(q);
                gone++;
            }
        }
        if (gone || take_cancelled_locked(h.gen, h.serial)) {
            O.seq++; push(EV_CANCEL_HELD, 0, (uint32_t)gone); UNLOCK(); wake(); return;
        }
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
            g_acm = 0; /* deregistered: never read the object again */
            g_cdrp_gen++; /* held entries for the old target go stale */
            O.seq++;
            UNLOCK();
            wake();
        }
        return r;
    }
    if (!cb) return real_(conn, enable, cb, user);
    int blm_caller = from_blm(__builtin_return_address(0));
    LOCK();
    int first = !O.cdrp_registered;
    if (first) g_cdrp_cb = cb; /* no older live wrapper to protect */
    UNLOCK();
    int r = real_(conn, enable, w_cdrp, user);
    LOCK();
    if (r == 0) {
        if (!first) { g_cdrp_cb = cb; g_cdrp_gen++; } /* held entries of the old target go stale */
        if (blm_caller && !O.retired) g_acm = user; /* readiness waits for its initialised byte (T4) */
        O.cdrp_registered = 1;
        O.seq++;
    }
    UNLOCK();
    push(EV_CDRP_REGISTERED, enable, (uint32_t)r);
    wake();
    return r;
}

/* The shim's receiver request, executed on jciAAPA's worker (H10, A1). g_mx. */
static struct { int pending, running, done, rc; char ip[64]; unsigned port; long long posted, ms; } g_req;
static int req_not_running(void) { return !g_req.running; }

/* ---- H8: lifecycle boundary ------------------------------------------------------------- */
static int write_state_from(const char *tmpname);
static volatile int g_drain_stalled;
static void retire(void)
{
    if (g_pin != PIN_OK) return;
    /* An `arm` holds g_arm_mx only while it installs the observer on the live session (no IPC). */
    pthread_mutex_lock(&g_arm_mx);
    LOCK();
    int first = !O.retired;
    if (first) {
        O.retired = 1;                   /* first: nothing is queued or delivered from now on */
        end_locked(END_SERVICE_STOP, 0);
        O.teardown = 0;
        O.detach_pending = 0;
        O.obs_session = 0; /* a new session at a recycled address must be re-observed */
        g_acm = 0;         /* the BLM's manager is being torn down: never read it again */
        rx_cancel_locked("retired");
        for (unsigned i = g_hold_r; i != g_hold_w; i++) kill_locked(&g_hold[i % HOLD_SLOTS]); /* backlog dropped */
        O.seq++;
    }
    /* A receiver request not yet picked up by the worker is withdrawn; one running on the worker uses
     * the session and is waited for (bounded by libaap_interface's own 6 s reply wait). */
    if (g_req.pending) { g_req.pending = 0; g_req.done = 1; g_req.rc = -3; }
    wait_until_locked(req_not_running, -1);
    /* Drain: the one delivery already inside a BLM callback (a worker-queue post) must return before
     * the BLM tears down. A stall is reported, never treated as permission to go on into a target
     * that is being destroyed: we keep waiting (the BLM itself is then wedged; its own stop fails). */
    int drained = wait_until_locked(slot_free, 1000);
    if (!drained) { g_drain_stalled = 1; O.seq++; }
    UNLOCK();
    if (!drained) {
        write_state_from("state.tmp.r"); /* publish retired + drain=stalled from this thread */
        LOCK();
        wait_until_locked(slot_free, -1);
        g_drain_stalled = 0;
        O.seq++;
        UNLOCK();
    }
    pthread_mutex_unlock(&g_arm_mx);
    if (first) push(EV_RETIRED, 0, 0);
    write_state_from("state.tmp.r"); /* the control thread may be the one that was stalled */
    wake();
}
EXPORT int RM_CONS_UnsubscribeFromEvent(void *a, void *b, void *c, void *d)
{
    typedef int (*fn)(void *, void *, void *, void *);
    /* Only the BLM's own call is the boundary (AapConnectionManager::UnInit -> UnsubscribeFromRMEvent,
     * before RaceAap::UnInit's destroy). No other DSO of the process references this symbol, but an
     * unsubscribe from anywhere else must never retire the shim. */
    if (g_pin == PIN_OK && from_blm(__builtin_return_address(0))) retire();
    fn real_ = (fn)real(R_RM_UNSUB);
    return real_ ? real_(a, b, c, d) : -1;
}

/* ---- H9: the service-stop boundary that every ServiceTerm path after ServiceRun crosses ------
 * ServiceRun (0x61a38) loops until SM_SVC_IsRunning (its only call site, 0x61bf8) returns 0; the
 * launcher calls ServiceTerm only after ServiceRun returned (sm_svclauncher ThreadHandler 0x1a69c).
 * This precedes AapProc::UnInit whether or not the connection manager set its initialised byte. */
static int g_early_stop; /* the BLM's service loop saw the stop before the shim was activated (g_mx) */
static void publish_pin_ok(void)
{
    LOCK();
    g_pin = PIN_OK; /* only now: the control thread exists */
    if (g_early_stop && !O.retired) {
        O.retired = 1; /* nothing was admitted yet: no session use, no queue, no manager pointer */
        g_acm = 0;
    }
    O.seq++;
    UNLOCK();
    wake();
}
EXPORT int SM_SVC_IsRunning(void *ctx)
{
    static int (*next)(void *);
    if (!next) {
        int e = errno;
        next = (int (*)(void *))dlsym(RTLD_NEXT, "SM_SVC_IsRunning");
        errno = e;
    }
    int r = next ? next(ctx) : 0;
    if (!r) {
        Dl_info i;
        const char *b = 0;
        int blm = dladdr(__builtin_return_address(0), &i) && i.dli_fname &&
                  ((g_blm_base && (uintptr_t)i.dli_fbase == g_blm_base) ||
                   ((b = strrchr(i.dli_fname, '/')) && !strcmp(b + 1, "blmjciaapa.so")));
        if (blm) {
            LOCK();
            int now = g_pin == PIN_OK;
            if (!now) g_early_stop = 1; /* R5-4: an activation after this comes up retired */
            UNLOCK();
            if (now) retire();
        }
    }
    return r;
}

/* ---- R: recovery after an unexpected end (CONTROL.md v3.7, waa_abi.h) ----------------------
 * The stock BLM erases the resume info (lastVideo = lastAudio = 0) at every end while the ignition is
 * on, so a phone that redials after the receiver's ping watchdog ended its session (status 0x300,
 * detail 0x10f) comes back without its picture or music. The shim notes at that end what the stock
 * would have kept (V: the projection had the screen, A: Android Auto media had the focus and played)
 * and, when the same phone's next session is activated within RESUME_MS, makes on jciAAPA's worker
 * the stock call the activation made with 0/0: ResumeLastMode(manager, V, A, false). With A it opens
 * a process-wide window that lets ONE MEDIA_PLAY pair from the BLM reach libaap_interface directly,
 * past a filter preloaded after the shim (oem-aa-mod's block_headunit_media_play); every other key
 * event goes to the next definition, as without the shim. Off unless every word of g_rx_pins matches.
 * Only the ping end is taken: 0x118 is also the phone's own close and the receive timeout. */
#define RESUME_MS 45000          /* end -> the same phone's next activation (observed redials 7.5/8.1 s) */
#define PLAY_WINDOW_MS 15000     /* resume call -> the PLAY pair (the stock may defer it to a timer) */
#define END_PING_TIMEOUT 0x10f   /* aap_service CoreController: unanswered pings */
static int current_wireless_locked(void);
static const struct { uint32_t at, word; } g_rx_pins[] = {
    {WAA_BLM_GET_PROC, 0xe92d4830}, {0x7f678, 0xe2833e42}, {0x7f650, 0xe2833fd9}, {0x7f600, 0xe2833f66},
    {0xb3b18, 0xe5933004}, {0xb3b1c, 0xe3530004}, {0xac3c4, 0xe5933014}, {0xac40c, 0xe5933018},
    {WAA_BLM_RESUME, 0xe92d4800}, {0x79570, 0xeb00fa1c}, {0x78f70, 0xeb00013e}, {0xb88bc, 0xe3a03c0e},
    {0xb8700, 0xe3a0307e}, {0x792c4, 0xe59330fc}, {0x897e4, 0xe583200c}};
typedef void *(*rx_obj_fn)(void *);
typedef unsigned (*rx_get_fn)(void *);
static struct {
    void *(*proc)(void);
    rx_obj_fn video, audio, bt;
    rx_get_fn video_focus, media_focus, media_playing;
    void (*resume)(void *, unsigned, unsigned, int);
} g_rx; /* all set or all zero (the feature is off) */
static const char *g_rx_off = "pending";
static void rx_resolve(uintptr_t base)
{
    for (unsigned i = 0; i < sizeof g_rx_pins / sizeof *g_rx_pins; i++)
        if (*(const uint32_t *)(base + g_rx_pins[i].at) != g_rx_pins[i].word) { g_rx_off = "fingerprint"; return; }
    g_rx.proc = (void *(*)(void))(base + WAA_BLM_GET_PROC);
    g_rx.video = (rx_obj_fn)(base + WAA_BLM_GET_VIDEO);
    g_rx.audio = (rx_obj_fn)(base + WAA_BLM_GET_AUDIO);
    g_rx.bt = (rx_obj_fn)(base + WAA_BLM_GET_BT);
    g_rx.video_focus = (rx_get_fn)(base + WAA_BLM_VIDEO_FOCUS);
    g_rx.media_focus = (rx_get_fn)(base + WAA_BLM_MEDIA_FOCUS);
    g_rx.media_playing = (rx_get_fn)(base + WAA_BLM_MEDIA_PLAYING);
    g_rx.resume = (void (*)(void *, unsigned, unsigned, int))(base + WAA_BLM_RESUME);
    g_rx_off = 0;
}
enum { W_CLOSED, W_OPEN, W_DOWN };
static struct {               /* g_mx */
    int latched;              /* a resume is owed to the attempt below's phone */
    int v, a, focus, playing, acc;
    unsigned attempt;
    long long t;              /* monotonic ms of the end */
    char serial[WAA_DEVINFO_FIELD], name[64];
    char cur_name[64];        /* the phone's device name at CONNECTED of attempt cur_attempt */
    unsigned cur_attempt;
    uint8_t *bt;              /* the BLM's Bluetooth object (call status) */
    volatile int win;         /* W_*: the PLAY window */
    long long win_until;
    int passed, rc[2];
    /* rows for the control thread: latch, resume (called or why not), play (window closed) */
    int row_latch, row_resume, row_play;
    const char *resume_why, *play_why, *end_why; /* end_why: the latch's end, ping or redial */
    long long after;
    int same, res_v, res_a;
} R;
static int same_phone_locked(void)
{
    return !strcmp(R.serial, O.serial) && (!R.name[0] || !R.cur_name[0] || R.cur_attempt != O.attempt ||
                                           !strcmp(R.name, R.cur_name));
}
static void rx_close_locked(const char *why)
{
    if (R.win != W_OPEN) return; /* a passed down edge keeps the window for its up edge */
    R.win = W_CLOSED;
    R.play_why = why;
    R.row_play = 1;
    O.seq++;
}
/* Cancel what is owed (g_mx): the latch, and an open window that no PLAY has used yet. */
static void rx_cancel_locked(const char *why)
{
    if (R.latched) {
        R.latched = 0;
        R.resume_why = why;
        R.after = mono_ms() - R.t;
        R.same = -1;
        R.row_resume = 1;
        O.seq++;
    }
    rx_close_locked(why);
}
static int call_active(uint8_t *bt) { return bt && *(volatile uint32_t *)(bt + WAA_BT_HF_CALL) == 1; }
/* A ping end (status observer, before the lock, so before this end's fake detach is queued and before the BLM
 * sees the status): the stock getters' values now. Plain field reads (waa_abi.h) on this thread; the BLM's own
 * Deactivate and focus release run later on its worker. */
struct rx_snap { int v, focus, playing; uint8_t *bt; };
static void rx_snapshot(struct rx_snap *n)
{
    void *p = g_rx.proc();
    void *vm = g_rx.video(p), *am = g_rx.audio(p);
    n->v = (g_rx.video_focus(vm) & 0xff) != 0;
    n->focus = (g_rx.media_focus(am) & 0xff) != 0;
    n->playing = (g_rx.media_playing(am) & 0xff) != 0;
    n->bt = g_rx.bt(p);
}
/* g_mx: the current wireless attempt's session ended by the ping watchdog (decided by the observer) */
static void rx_latch_locked(const struct rx_snap *n, int acc)
{
    rx_cancel_locked("superseded");
    R.v = n->v; R.focus = n->focus; R.playing = n->playing; R.a = n->focus && n->playing; R.acc = acc;
    R.attempt = O.attempt;
    R.t = mono_ms();
    R.bt = n->bt;
    snprintf(R.serial, sizeof R.serial, "%s", O.serial);
    snprintf(R.name, sizeof R.name, "%s", R.cur_attempt == O.attempt ? R.cur_name : "");
    R.latched = R.v || R.a;
    R.end_why = "ping";
    R.row_latch = 1;
    O.seq++;
}
/* jciAAPA's worker (H10, after the service manager's ping): the resume, once per latch, after the stock
 * activation's own ResumeLastMode(0, 0, false). */
static void rx_worker(void)
{
    LOCK();
    if (!R.latched || !g_rx.resume || !current_wireless_locked() || !O.activated || O.attempt == R.attempt ||
        !g_acm) { UNLOCK(); return; }
    int same = same_phone_locked();
    long long after = mono_ms() - R.t;
    int acc = *(volatile int *)(g_acm + WAA_ACM_ACC);
    const char *why = !same ? "other-phone" : after > RESUME_MS ? "timeout" : acc != R.acc ? "ignition"
                    : call_active(R.bt) ? "call" : 0;
    if (why) { rx_cancel_locked(why); R.same = same; UNLOCK(); wake(); return; }
    void *acm = g_acm;
    int v = R.v, a = R.a;
    R.latched = 0;
    R.resume_why = 0;
    R.after = after;
    R.same = 1;
    R.res_v = v; R.res_a = a;
    R.row_resume = 1;
    if (a) { R.win = W_OPEN; R.win_until = mono_ms() + PLAY_WINDOW_MS; R.passed = 0; R.rc[0] = R.rc[1] = -1; }
    O.seq++;
    UNLOCK();
    g_rx.resume(acm, (unsigned)v, (unsigned)a, 0);
    wake();
}
/* Control thread, g_mx held: the bounds and the cancels it can observe. */
static void rx_tick_locked(long long now)
{
    if (R.latched) {
        if (now - R.t > RESUME_MS) rx_cancel_locked("timeout");
        else if (g_acm && *(volatile int *)(g_acm + WAA_ACM_ACC) != R.acc) rx_cancel_locked("ignition");
        else if (call_active(R.bt)) rx_cancel_locked("call");
    }
    if (R.win == W_OPEN) {
        if (now >= R.win_until) rx_close_locked("timeout");
        else if (g_acm && *(volatile int *)(g_acm + WAA_ACM_ACC) != R.acc) rx_close_locked("ignition");
        else if (call_active(R.bt)) rx_close_locked("call");
    }
}
/* H13: aap_send_key_input. Inside the window ONE MEDIA_PLAY pair (down, then up) from the pinned BLM goes to
 * libaap_interface itself; everything else, always, to the next definition (oem-aa-mod's filter when it is
 * preloaded after the shim, else libaap_interface). */
typedef int (*waa_key_fn)(void **, void *);
EXPORT int aap_send_key_input(void **session, void *event)
{
    static waa_key_fn next;
    if (!next) {
        int e = errno;
        next = (waa_key_fn)dlsym(RTLD_NEXT, "aap_send_key_input");
        errno = e;
        if (!next) next = (waa_key_fn)real(R_KEY);
    }
    int pass = 0;
    const uint32_t *ev = event;
    if (R.win != W_CLOSED && g_pin == PIN_OK && ev && ev[0] == WAA_KEY_TYPE && ev[1] == WAA_KEY_MEDIA_PLAY &&
        from_blm(__builtin_return_address(0))) {
        int down = ((const uint8_t *)ev)[WAA_KEY_DOWN] != 0;
        LOCK();
        if (R.win == W_OPEN && down && mono_ms() < R.win_until) { R.win = W_DOWN; pass = 1; }
        else if (R.win == W_DOWN && !down) { R.win = W_CLOSED; pass = 2; }
        UNLOCK();
    }
    waa_key_fn f = pass ? (waa_key_fn)real(R_KEY) : next;
    int r = f ? f(session, event) : -1;
    if (pass) {
        LOCK();
        R.passed = pass;
        R.rc[pass - 1] = r;
        if (pass == 2) { R.play_why = "pair"; R.row_play = 1; }
        O.seq++;
        UNLOCK();
        wake();
    }
    return r;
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
    int down_status = st == WAA_ST_DISCONNECTED || st == WAA_ST_INVALID;
    struct rx_snap snap = {0, 0, 0, 0};
    int snapped = g_rx.resume && g_pin == PIN_OK && !O.retired && st == WAA_ST_DISCONNECTED && detail == END_PING_TIMEOUT;
    if (snapped) rx_snapshot(&snap); /* R: before this end's detach can reach the BLM */
    push(EV_STATUS, st, detail);
    LOCK();
    if (!O.retired) {
        int cur = O.owner == OWN_WIRELESS ? O.owner_attempt == O.attempt
                : O.owner == OWN_NONE && O.state >= ST_STARTING; /* current attempt's session */
        /* R: the phone's name at CONNECTED; at the session's end the latch (before the BLM sees the end) */
        if (cur && O.owner == OWN_WIRELESS && st == WAA_ST_CONNECTED && info) {
            snprintf(R.cur_name, sizeof R.cur_name, "%.63s", (const char *)info + WAA_SESSINFO_NAME);
            R.cur_attempt = O.attempt;
        }
        if (cur && O.owner == OWN_WIRELESS && down_status && O.state >= ST_STARTING) {
            rx_close_locked("end"); /* the resumed session ended */
            int acc = g_acm ? *(volatile int *)(g_acm + WAA_ACM_ACC) : WAA_ACC_KEEPS_RESUME;
            if (snapped && O.state == ST_ACTIVE && O.activated && acc != WAA_ACC_KEEPS_RESUME) rx_latch_locked(&snap, acc);
        }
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
                    O.activated = O.pairreq = O.btstart = 0; /* A8: describe this attempt from now on */
                    O.seq++;
                    /* worker: StoreDeviceInfo + StartSession; the dispatcher re-validates the token */
                    enqueue_fake_locked(K_FAKE_ATTACH, O.attempt);
                }
            }
        } else if (O.owner == OWN_WIRED) {
            if (st == WAA_ST_CONNECTING || st == WAA_ST_CONNECTED) {
                O.wired_progress = 1;
                /* A2: the receiver runs one session at a time: a later session that makes progress
                 * proves the unconfirmed wireless session is gone */
                if (O.unconfirmed) { O.unconfirmed = 0; O.seq++; }
            }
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
            if (down_status && O.state >= ST_STARTING) {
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
    /* F3a: every fake detach owed so far (decided by this status, or queued earlier by another end)
     * must have been posted to the BLM before this status is forwarded; otherwise the BLM takes its
     * not-responding path. The dispatcher runs here, in queue order; the predicate is checked under
     * the same lock as the slot. A post that stalls for 2 s: the status is forwarded anyway (late
     * order), which is the stock behaviour of a session that ends without a cable pull. */
    int owed = g_fake_detach_owed && (pre || down_status);
    UNLOCK();
    if (owed) {
        /* R5-2: this thread never runs the (possibly blocking) post itself: the dispatcher (control
         * thread) does, and this status waits for its completion with its own monotonic deadline */
        wake();
        LOCK();
        if (!wait_until_locked(detach_done_or_retired, 2000)) push(EV_DROP_STALE, 7, 0);
        UNLOCK();
    }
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

/* ---- A8: pairing request and activation of the current wireless attempt ------------------ */
/* g_mx held: the receiver session belongs to the current wireless attempt */
static int current_wireless_locked(void)
{
    return !O.retired && O.state >= ST_STARTING && O.owner == OWN_WIRELESS && O.owner_attempt == O.attempt;
}
/* g_mx held: set a latch of the current wireless attempt once; 1 iff this call set it */
static int latch_locked(int *flag)
{
    int mine = current_wireless_locked() && !*flag;
    if (mine) { *flag = 1; O.seq++; }
    return mine;
}
/* H4b (libaap_interface callback thread): the phone's in-session Bluetooth pairing request. */
static int btpair_observer(void *user, void *event)
{
    LOCK();
    int mine = latch_locked(&O.pairreq);
    UNLOCK();
    push(EV_PAIRREQ, (uint32_t)mine, 0);
    if (mine) wake();
    waa_btpair_cb prev = g_prev_btpair;
    return prev ? prev(user, event) : 0;
}
/* H11: the BLM's only NotifyBTConnectionComplete signal is built in ActivateAapSession. Its pairing signals
 * to BCA are logged (bt-signal) so one trip shows the order of request, fallback and activation. */
EXPORT void *JCIDBUS_signal_create(const char *path, const char *iface, const char *member)
{
    typedef void *(*fn)(const char *, const char *, const char *);
    if (g_pin == PIN_OK && member && member[0] == 'N' && !strcmp(member, WAA_ACTIVATION_SIGNAL)) {
        if (from_blm(__builtin_return_address(0))) {
            LOCK();
            int mine = latch_locked(&O.activated);
            UNLOCK();
            push(EV_ACTIVATED, (uint32_t)mine, 0);
            if (mine) wake();
        }
    } else if (g_pin == PIN_OK && member && (member[0] == 'B' || member[0] == 'S') &&
               (!strcmp(member, "BTPairingRequest") || !strcmp(member, "StartBtConnection")) &&
               from_blm(__builtin_return_address(0))) {
        /* the BLM handed a pairing request to BCA (1) or started the BT connection (2). StartBtConnection
         * (Bluetooth::StartBTConnection, after the video sink setup or on an already-paired request) is what
         * BTPairingResult answers: v3.5 publishes it for the current wireless attempt (`btstart`) */
        int start = member[0] == 'S', mine = 0;
        if (start) {
            LOCK();
            mine = latch_locked(&O.btstart);
            UNLOCK();
        }
        push(EV_BT_SIGNAL, start ? 2 : 1, (uint32_t)mine);
        if (mine) wake();
    }
    fn real_ = (fn)real(R_SIGNAL);
    return real_ ? real_(path, iface, member) : 0;
}

/* ---- H10: jciAAPA's worker (A1, A6) --------------------------------------------------------
 * libaap_interface serves one synchronous request per session at a time: its request function holds
 * the session mutex only until it waits for the reply (the condition wait releases it), and a second
 * requester that finds the pending-reply slot taken gets 0x109 at once (comm_create_send_req_and_
 * wait_for_response 0x132f0 -> aap_send_reqmsg_and_await_resp 0x12e44). jciAAPA issues every request
 * from its single worker thread (CWorkThread, AapProc+8), so the shim's own request runs there too:
 * ServiceRun posts SendPing -> SM_SVC_HandlePing as a worker job on every loop pass (<= 1 s). */
static int request_listener(uint8_t *s, const char *ip, unsigned port);
static void worker_service(void)
{
    char ip[64];
    unsigned port = 0;
    LOCK();
    if (O.retired) { UNLOCK(); return; }
    uint8_t *s = g_iface_bias ? *(uint8_t **)(g_iface_bias + WAA_IFACE_G_SESSION) : 0;
    int up = s && s[WAA_SESS_CONNECTED];
    int changed = up != O.aap_session;
    if (changed) { O.aap_session = up; O.seq++; }
    int go = g_req.pending;
    if (go) {
        g_req.pending = 0;
        g_req.running = 1; /* the retirement boundary waits for it (the session is in use) */
        snprintf(ip, sizeof ip, "%s", g_req.ip);
        port = g_req.port;
    }
    UNLOCK();
    if (go) {
        long long t0 = mono_ms();
        int rc = up ? request_listener(s, ip, port) : -2;
        LOCK();
        g_req.running = 0;
        g_req.done = 1;
        g_req.rc = rc;
        g_req.ms = mono_ms() - t0;
        pthread_once(&g_cond_once, cond_init);
        pthread_cond_broadcast(&g_done);
        UNLOCK();
        push(EV_REQUEST, (uint32_t)rc, (uint32_t)(mono_ms() - t0));
    }
    if (go || changed) wake();
    rx_worker();
}
EXPORT int SM_SVC_HandlePing(void *ctx)
{
    static int (*next)(void *);
    if (!next) {
        int e = errno;
        next = (int (*)(void *))dlsym(RTLD_NEXT, "SM_SVC_HandlePing");
        errno = e;
    }
    int r = next ? next(ctx) : 0; /* the service manager's answer first */
    if (g_pin == PIN_OK && from_blm(__builtin_return_address(0)))
        worker_service();
    return r;
}

/* ---- H12: aap_create_session (stream mode, CONTROL.md v3.6) -------------------------------
 * RaceAap::Init (BLM 0x9c64c) hands one of two constant attribute XML paths to
 * aap_create_session once per jciAAPA lifetime (retried on 0x104); aap_service parses that file
 * once into the attributes of every session of this start. In a wireless start the shim hands
 * on the installer's derived copy (AAC-LC media and this boot's video offer), only when all of
 * this holds, else the caller's own path:
 *   - the caller is the pinned BLM and the path is one of the two stock paths;
 *   - $STREAM/stream-mode is a private regular file whose first line is aac (read once per start:
 *     a change takes effect at the next CMU start);
 *   - $STREAM/<aap-ucp|aap-plain>.<mode>.xml is a private regular file of 256 B..64 KiB whose
 *     header (aa-dr/packaging/common.sh WAA_DERIVE_AWK) names that mode, the SHA-256 of the live stock file
 *     and the SHA-256 of the file without the header line, and both match now;
 *   - undoing the media edit and any 30 fps video edits produces the source hash again.
 * Chaining: RTLD_NEXT first (oem-aa-mod's libpatch-blmjciaapa.so exports the same symbol and is
 * preloaded after the shim), else libaap_interface; exactly one call per call. The first call's
 * decision is kept for the retries and logged once (`create-session ...`) by the control thread. */
#define STREAM_DIR "/data_persist/mx5-aa-dr/waa"
static char g_stream_dir[96] = STREAM_DIR;
static char g_dir[96] = "/tmp/waa";
static struct { const char *stock, *name; } g_xml_map[] = {
    {"/etc/aap_system_attributes_UCP.xml", "aap-ucp"}, {"/etc/aap_system_attributes.xml", "aap-plain"}};
static char g_xml_derived[160];
static struct {
    volatile int state; /* 1 decided, 2 logged */
    const char *use, *rejected60;
    unsigned boot, used_fps;
    int counter_volatile;
    char mode[8], why[24];
} g_cs;
/* The file is ours (the jciAAPA uid, root on the car), regular and not writable by others. */
static int open_private(const char *p, struct stat *st)
{
    int fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? -2 : -1;
    if (fstat(fd, st) || !S_ISREG(st->st_mode) || st->st_uid != geteuid() || (st->st_mode & 022)) { close(fd); return -1; }
    return fd;
}
static unsigned read_trial_count(const char *path)
{
    struct stat st;
    int fd = open_private(path, &st);
    if (fd < 0) return 0;
    char buf[16], *end;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n < 2 || n != st.st_size || buf[0] < '1' || buf[0] > '9' || buf[n - 1] != '\n') return 0;
    buf[n - 1] = 0;
    unsigned long count = strtoul(buf, &end, 10);
    return end == buf + n - 1 && count <= INT_MAX ? (unsigned)count : 0;
}
static int write_trial_count(const char *path, unsigned count, int durable)
{
    char tmp[160], buf[16];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    unlink(tmp); /* private directory, serialized by the boot lock */
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    int n = snprintf(buf, sizeof buf, "%u\n", count);
    int ok = write(fd, buf, (size_t)n) == n && (!durable || fsync(fd) == 0);
    if (close(fd) || !ok || rename(tmp, path)) { unlink(tmp); return 0; }
    return 1;
}
/* The tmpfs marker is published first. If jciAAPA dies between the two renames,
 * the next process repairs the flash copy with the same count. */
static unsigned fps_trial_boot(void)
{
    char marker[128], saved[128];
    snprintf(marker, sizeof marker, "%s/fps-trial-boot", g_dir);
    snprintf(saved, sizeof saved, "%s/fps-trial-count", g_stream_dir);
    int lock = open(g_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (lock < 0 || flock(lock, LOCK_EX)) {
        if (lock >= 0) close(lock);
        g_cs.counter_volatile = 1;
        return 1;
    }
    unsigned boot = read_trial_count(marker);
    unsigned last = read_trial_count(saved);
    if (!boot) {
        boot = last == INT_MAX ? 2 : last + 1;
        if (!write_trial_count(marker, boot, 0)) { boot = 1; g_cs.counter_volatile = 1; }
    }
    if (boot != last && !g_cs.counter_volatile) {
        int dir = open(g_stream_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        if (dir < 0 || fstat(dir, &st) || st.st_uid != geteuid() || (st.st_mode & 022) ||
            !write_trial_count(saved, boot, 1) || fsync(dir)) g_cs.counter_volatile = 1;
        if (dir >= 0) close(dir);
    }
    close(lock);
    return boot;
}
/* The installer counts candidates in comments too, but only edits actual fields.
 * Check the locations before undoing the edits in the scratch buffer. */
static int xml_in_comment(const char *xml, const char *field)
{
    const char *p = xml;
    while ((p = strstr(p, "<!--")) && p < field) {
        const char *end = strstr(p + 4, "-->");
        if (!end || field < end) return 1;
        p = end + 3;
    }
    return 0;
}
static size_t replace_xml(char *xml, size_t size, char *at, size_t len, const char *text)
{
    size_t n = strlen(text);
    memmove(at + n, at + len, (size_t)(xml + size - (at + len)) + 1);
    memcpy(at, text, n);
    return size - len + n;
}
/* A line break in the pattern allows XML whitespace between adjacent fields. */
static int xml_video_matches(const char *xml, const char *pattern)
{
    for (;;) {
        size_t n = strcspn(pattern, "\n");
        xml += strspn(xml, " \t\n");
        if (strncmp(xml, pattern, n)) return 0;
        if (!pattern[n]) return 1;
        xml += n;
        pattern += n + 1;
    }
}
static int derived_matches_source(char *xml, size_t size, const char *src, int media_only)
{
    static const char oem_video[] =
        "<video>\n<resolution>\n<value>800x480</value>\n<density>141</density>\n"
        "<real_density>141</real_density>\n<par>10670</par>\n<fps>60</fps>\n"
        "<decoder_additional_depth>3</decoder_additional_depth>\n</resolution>\n"
        "<codec_profile>\n<value>H.264_BP_L3.1</value>\n</codec_profile>\n</video>";
    static const char factory_video[] =
        "<video>\n<resolution>\n<value>800x480</value>\n<density>160</density>\n<fps>60</fps>\n"
        "<decoder_additional_depth>3</decoder_additional_depth>\n</resolution>\n"
        "<codec_profile>\n<value>H.264_BP_L3.1</value>\n</codec_profile>\n</video>";
    static const char factory_live_video[] =
        "<video>\n<resolution>\n<value>800x480</value>\n<density>141</density>\n</resolution>\n"
        "<codec_profile>\n<value>H.264_BP_L3.1</value>\n<decoder_additional_depth>3</decoder_additional_depth>\n"
        "</codec_profile>\n<fps>60</fps>\n</video>";
    static const char aac[] = "<type>AAC_LC_48KHZ_2</type>", pcm[] = "<type>PCM_48KHZ_2</type>";
    char *app = strstr(xml, "<application>");
    if (!app || xml_in_comment(xml, app)) return 0;
    char *video = app + strlen("<application>");
    char *fps = strstr(video, media_only ? "<fps>60</fps>" : "<fps>30</fps>");
    if (!fps || strstr(xml, "<fps") != fps || strstr(fps + 1, "<fps")) return 0;
    fps[5] = '6'; /* restore the one digit before matching and hashing the live video */
    int oem = xml_video_matches(video, oem_video);
    if (!oem && !xml_video_matches(video, media_only ? factory_live_video : factory_video)) return 0;

    char *res = strstr(video, "<resolution>");
    char *res_end = strstr(res, "</resolution>");
    char *end = strstr(res_end, "</video>");

    char *type = strstr(end, "<stream_media>");
    if (!type) return 0;
    type += strlen("<stream_media>");
    type += strspn(type, " \t\n");
    if (strncmp(type, aac, sizeof aac - 1) || xml_in_comment(xml, type)) return 0;

    size = replace_xml(xml, size, type, sizeof aac - 1, pcm);
    char got[65];
    if (oem || media_only) {
        waa_sha256_bytes(xml, size, got);
        return !strcmp(got, src);
    }

    /* Undo the exact factory-layout translation. The first replacement
     * shrinks the scratch buffer before the second one lengthens it. */
    static const char resolution[] = "<density>160</density>\n                <fps>60</fps>\n"
        "                <decoder_additional_depth>3</decoder_additional_depth>\n            </resolution>";
    static const char codec[] = "\n            </codec_profile>\n        </video>";
    char *line = strstr(res, resolution);
    char *profile = strstr(res_end, codec);
    if (!line || line >= fps || fps >= line + sizeof resolution - 1 ||
        !profile || profile >= end) return 0;
    const char *orig_res = "<density>141</density>\n            </resolution>";
    size = replace_xml(xml, size, line, sizeof resolution - 1, orig_res);
    profile -= sizeof resolution - 1 - strlen(orig_res);
    size = replace_xml(xml, size, profile, sizeof codec - 1,
        "\n                <decoder_additional_depth>3</decoder_additional_depth>\n"
        "            </codec_profile>\n            <fps>60</fps>\n        </video>");
    waa_sha256_bytes(xml, size, got);
    return !strcmp(got, src);
}
static const char *checked_copy(const char *xml, int k, const char *want, const char **why)
{
    snprintf(g_xml_derived, sizeof g_xml_derived, "%s/%s.%s.xml", g_stream_dir, g_xml_map[k].name, want);
    struct stat st;
    int fd = open_private(g_xml_derived, &st);
    if (fd == -2) { *why = "derived-absent"; return xml; }
    if (fd < 0 || st.st_size < 256 || st.st_size > 65536) {
        if (fd >= 0) close(fd);
        *why = "derived-unsafe";
        return xml;
    }
    static char file[65536 + 1];
    ssize_t n;
    size_t have = 0;
    while (have < (size_t)st.st_size && (n = read(fd, file + have, (size_t)st.st_size - have)) > 0) have += (size_t)n;
    close(fd);
    if (have != (size_t)st.st_size || memchr(file, 0, have)) { *why = "derived-corrupt"; return xml; }
    file[have] = 0;
    /* the header: the first line, or the second after the XML declaration */
    char *h = file, *e;
    if (!strncmp(h, "<?xml", 5) && (e = strchr(h, '\n'))) h = e + 1;
    char hm[8], src[65], body[65], tail[8];
    e = strchr(h, '\n');
    if (!e || e - h > 250 ||
        sscanf(h, "<!-- waa-derived mode=%7[a-z0-9] src-sha256=%64[0-9a-f] body-sha256=%64[0-9a-f] %3s", hm, src, body, tail) != 4 ||
        strcmp(tail, "-->") || strlen(src) != 64 || strlen(body) != 64) { *why = "derived-corrupt"; return xml; }
    size_t size = have - (size_t)(e + 1 - h);
    memmove(h, e + 1, have - (size_t)(e + 1 - file)); /* the body: the file without the header line */
    file[size] = 0;
    char got[65];
    waa_sha256_bytes(file, size, got);
    if (strcmp(got, body)) { *why = "derived-corrupt"; return xml; }
    if (strcmp(hm, want)) { *why = "derived-mode"; return xml; }
    if (!waa_sha256_file(xml, got) || strcmp(got, src)) { *why = "source-changed"; return xml; }
    if (!derived_matches_source(file, size, src, !strcmp(want, "aac60"))) { *why = "derived-corrupt"; return xml; }
    *why = "ok";
    return g_xml_derived;
}
static const char *create_choose(const char *xml, char mode[8], const char **why)
{
    char p[160], buf[65];
    struct stat st;
    snprintf(mode, 8, "stock");
    int k = -1;
    for (int i = 0; xml && i < 2; i++) if (!strcmp(xml, g_xml_map[i].stock)) k = i;
    if (k < 0) { *why = "unknown-path"; return xml; }
    snprintf(p, sizeof p, "%s/stream-mode", g_stream_dir);
    int fd = open_private(p, &st);
    if (fd == -2) { *why = "mode-absent"; return xml; }
    ssize_t n = fd < 0 ? -1 : read(fd, buf, 64);
    if (fd >= 0) close(fd);
    if (n < 0 || st.st_size > 64) { *why = "mode-invalid"; return xml; }
    buf[n] = 0;
    buf[strcspn(buf, "\n")] = 0;
    if (!strcmp(buf, "stock")) { *why = "mode-stock"; return xml; }
    if (strcmp(buf, "aac")) { *why = "mode-invalid"; return xml; }
    const char *use = xml;
    if (!(g_cs.boot & 1)) {
        use = checked_copy(xml, k, "aac60", why);
        if (use == g_xml_derived) g_cs.used_fps = 60;
        else g_cs.rejected60 = *why;
    }
    if (use != g_xml_derived) {
        use = checked_copy(xml, k, "aac", why);
        if (use == g_xml_derived) g_cs.used_fps = 30;
    }
    if (use == g_xml_derived) strcpy(mode, "aac");
    return use;
}
typedef int (*waa_create_fn)(const char *, const void *, const void *, void **);
/* No next definition at all (neither a later preload nor libaap_interface, which the BLM links and
 * activation resolved): the BLM gets an error that RaceAap::Init does not retry (it retries 0x104
 * only), so the start goes on without Android Auto exactly as with a missing libaap_interface;
 * logged as `ev create-session-unresolved`. No decision is taken. */
static int create_unresolved(const char *xml)
{
    push(EV_CREATE_UNRESOLVED, xml ? (uint32_t)strlen(xml) : 0, 0);
    wake();
    return -1;
}
EXPORT int aap_create_session(const char *xml, const void *wifi, const void *cbs, void **session)
{
    int e = errno;
    waa_create_fn next = (waa_create_fn)dlsym(RTLD_NEXT, "aap_create_session");
    errno = e;
    if (!next) next = (waa_create_fn)real(R_CREATE);
    if (!next) return create_unresolved(xml);
    const char *use = xml;
    if (g_cs.state) use = g_cs.use == g_xml_derived ? g_xml_derived : xml; /* a retry: the first decision */
    else if (pinned() && from_blm(__builtin_return_address(0))) {
        const char *why = "";
        e = errno;
        g_cs.boot = fps_trial_boot();
        use = create_choose(xml, g_cs.mode, &why);
        errno = e;
        snprintf(g_cs.why, sizeof g_cs.why, "%s", why);
        g_cs.use = use;
        __sync_synchronize();
        g_cs.state = 1;
        wake();
    }
    return next(use, wifi, cbs, session);
}

/* ======================================================================================= */
/* Control thread (all file I/O, hashing, IPC, replay)                                      */
/* ======================================================================================= */
static int g_log = -1;
#define LOG_ROTATE 131072 /* A7: log + log.1, at most 2 x 128 KiB; a session's beginning survives one rotation */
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
    if (!fstat(g_log, &s) && s.st_size > LOG_ROTATE) {
        char p[128], q[128];
        snprintf(p, sizeof p, "%s/log", g_dir);
        snprintf(q, sizeof q, "%s/log.1", g_dir);
        int fd = rename(p, q) ? -1 : open(p, O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) { close(g_log); g_log = fd; }
        else if (ftruncate(g_log, 0)) {} /* cannot rotate: bounded as before */
    }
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
        lg("ev @%u %s a=%#x b=%#x\n", e->t, e->code < sizeof ev_name / sizeof *ev_name ? ev_name[e->code] : "?", e->a, e->b);
        r++;
    }
}

/* first failing readiness condition, or 0 (g_mx held) */
static const char *why_not_ready_locked(void)
{
    return g_pin != PIN_OK ? "pin" : O.retired ? "retired" : O.overflow ? "hold-overflow"
         : O.state != ST_IDLE ? "busy" : O.teardown ? "teardown" : O.unconfirmed ? "cleanup-unconfirmed"
         : O.owner == OWN_WIRED ? "wired-session" : usb_aa_present_locked() ? "usb-aa-attached"
         : !O.registered ? "no-devmgr-registration"
         : !O.cdrp_registered ? "no-cdrp-registration"
         : !g_acm || g_acm[WAA_ACM_INITIALISED] != 1 ? "blm-init" /* ACM::Init sets it last (0x79b00) */
         : live_locked() || g_in_flight ? "held-events" : 0;
}
static int write_state_from(const char *tmpname) /* each writer thread has its own temp name */
{
    char tmp[128], path[128], b[800];
    snprintf(tmp, sizeof tmp, "%s/%s", g_dir, tmpname);
    snprintf(path, sizeof path, "%s/state", g_dir);
    LOCK(); /* one coherent snapshot; formatting happens outside the lock */
    const char *why = why_not_ready_locked();
    __typeof__(O) o = O;
    UNLOCK();
    int cs = g_cs.state != 0; /* H12's decision is published before its state (barrier in H12) */
    __sync_synchronize();
    int er = o.end_reason;
    int n = snprintf(b, sizeof b,
        "gen=%s seq=%u ready=%d why=%s state=%s teardown=%d cleanup=%s pin=%s retired=%d overflow=%d "
        "wired_busy=%d serial=%s ended=%u last_end=%s last_detail=%#x cmd_seq=%u last_cmd=%s drain=%s "
        "aap_session=%d activated=%d pairreq=%d btstart=%d xml=%s stream=%s xml_why=%s\n",
        g_gen, o.seq, !why, why ? why : "-", state_name[o.state], o.teardown,
        o.unconfirmed ? "unconfirmed" : "confirmed", pin_name[g_pin], o.retired, o.overflow,
        o.owner == OWN_WIRED, o.serial[0] ? o.serial : "-", o.ended,
        er >= 0 && er < END_COUNT ? end_name[er] : "?", o.end_detail, g_cmd_seq, g_last_cmd,
        g_drain_stalled ? "stalled" : "ok", o.aap_session, o.activated, o.pairreq, o.btstart,
        !cs ? "-" : g_cs.use == g_xml_derived ? "derived" : "stock", cs ? g_cs.mode : "-", cs ? g_cs.why : "-");
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int ok = write(fd, b, (size_t)n) == n;
    close(fd);
    if (!ok || rename(tmp, path)) { unlink(tmp); return -1; }
    return 0;
}
static int write_state(void) { return write_state_from("state.tmp"); }

struct found { const char *want; uintptr_t bias, lo, hi; char path[256]; };
static int find_cb(struct dl_phdr_info *i, size_t n, void *d)
{
    struct found *f = d;
    (void)n;
    const char *s = i->dlpi_name ? strrchr(i->dlpi_name, '/') : 0;
    if (s && !strcmp(s + 1, f->want)) {
        f->bias = i->dlpi_addr;
        snprintf(f->path, sizeof f->path, "%s", i->dlpi_name);
        for (int k = 0; k < i->dlpi_phnum; k++)
            if (i->dlpi_phdr[k].p_type == PT_LOAD) {
                uintptr_t a = i->dlpi_addr + i->dlpi_phdr[k].p_vaddr, b = a + i->dlpi_phdr[k].p_memsz;
                if (!f->lo || a < f->lo) f->lo = a;
                if (b > f->hi) f->hi = b;
            }
        return 1;
    }
    return 0;
}
static uintptr_t g_found_lo, g_found_hi; /* segment range of the last find_loaded */
static int find_loaded(const char *base, uintptr_t *bias, char *path, size_t len)
{
    struct found f = {base, 0, 0, 0, ""};
    dl_iterate_phdr(find_cb, &f);
    if (!f.bias) return 0;
    *bias = f.bias;
    g_found_lo = f.lo;
    g_found_hi = f.hi;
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
/* Only kind, ip, port and the receive window are set: the Wi-Fi/credential fields (bssid, ssid, psk, security,
 * channel count, channels) must stay zero. The stock receiver's cc_wifi_init logs BSSID, SSID and password at
 * info level (INF::WIFI::141) once they are set; with a zero channel count it stops earlier at its count check
 * (ERR::WIFI::78, non-fatal). The BLM gate asserts the request's Wi-Fi block is all zero (`wifi=zero`). */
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

/* ---- commands that need the receiver (A1) ---------------------------------------------------
 * The listener for ip:port is local if this generation's listener still listens; otherwise the
 * request is handed to jciAAPA's worker (H10) and the command completes when the worker reports, so
 * the control thread never calls into libaap_interface. One command is outstanding at a time (the
 * contract); the FIFO is not read meanwhile. A request the worker has not picked up within 2 s is
 * withdrawn (`worker-busy`); a running one is bounded by libaap_interface's 6 s reply wait. */
#define PICKUP_MS 2000
enum { CMD_NONE, CMD_LISTEN, CMD_ARM };
static struct {
    int kind;
    char ip[64]; unsigned port;
    char serial[WAA_DEVINFO_FIELD];
} g_cmd; /* control thread only */
static char g_reply[96];
static int listener_local(const char *ip, unsigned port)
{
    return g_lst_port == port && !strcmp(g_lst_ip, ip) && listener_alive(ip, port);
}
static void submit_request_locked(const char *ip, unsigned port)
{
    g_req.pending = 1;
    g_req.done = 0;
    snprintf(g_req.ip, sizeof g_req.ip, "%s", ip);
    g_req.port = port;
    g_req.posted = mono_ms();
}
/* rc: 0 ok, > 0 receiver code, -1 no function, -2 no AAP session, -3 retired, -4 not picked up */
static void request_done(int rc)
{
    if (!rc) { snprintf(g_lst_ip, sizeof g_lst_ip, "%s", g_cmd.ip); g_lst_port = g_cmd.port; }
    else g_lst_port = 0;
}
static const char *request_why(int rc)
{
    return rc == -2 ? "no-aap-session" : rc == -3 ? "retired" : rc == -4 ? "worker-busy" : "update-info";
}
static void finish_listen(int rc)
{
    if (!rc) snprintf(g_reply, sizeof g_reply, "listen-ok");
    else if (rc > 0) snprintf(g_reply, sizeof g_reply, "listen-refused:update-info-%#x", (unsigned)rc);
    else snprintf(g_reply, sizeof g_reply, "listen-refused:%s", request_why(rc));
}
/* listen <ip> <port>: create the receiver listener now (F1b). The daemon issues it once right after
 * ready=1 at boot, so that the generation's only cold receiver request happens long before any stop;
 * every later arm for that ip:port is local. Allowed whenever the BLM is initialised and not retired.
 * Returns 1 if the reply is deferred until the worker reports. */
static int cmd_listen(char *args)
{
    g_last_cmd = g_reply;
    g_cmd.kind = CMD_NONE;
    if (sscanf(args, "%63s %u", g_cmd.ip, &g_cmd.port) != 2 || !g_cmd.port || g_cmd.port > 65535) {
        snprintf(g_reply, sizeof g_reply, "listen-refused:bad-args");
        return 0;
    }
    LOCK();
    const char *why = g_pin != PIN_OK ? "pin" : O.retired ? "retired" : !O.registered ? "no-devmgr-registration"
                    : !O.cdrp_registered ? "no-cdrp-registration"
                    : !g_acm || g_acm[WAA_ACM_INITIALISED] != 1 ? "blm-init" : 0;
    uint8_t *s = why ? 0 : *(uint8_t **)(g_iface_bias + WAA_IFACE_G_SESSION);
    if (!why && (!s || !s[WAA_SESS_CONNECTED])) why = "no-aap-session";
    int local = !why && listener_local(g_cmd.ip, g_cmd.port);
    if (!why && !local) { submit_request_locked(g_cmd.ip, g_cmd.port); g_cmd.kind = CMD_LISTEN; }
    O.seq++;
    UNLOCK();
    if (why) snprintf(g_reply, sizeof g_reply, "listen-refused:%s", why);
    if (why || local) {
        if (local) finish_listen(0);
        return 0;
    }
    return 1;
}

/* The arm's decision once its listener is known (rc as in request_done). */
static void finish_arm(int rc)
{
    const char *why = rc ? request_why(rc) : 0;
    LOCK();
    if (!why && O.state == ST_ARMING && !O.retired && O.owner != OWN_WIRED && !usb_aa_present_locked()) {
        /* the arm wins: publish identity and reset the last result together with the state */
        O.state = ST_ARMED;
        snprintf(O.serial, sizeof O.serial, "%s", g_cmd.serial);
        O.end_reason = END_NONE;
        O.end_detail = 0;
        snprintf(g_reply, sizeof g_reply, "arm-ok");
    } else {
        if (O.state == ST_ARMING) O.state = ST_IDLE;
        if (why && rc > 0) snprintf(g_reply, sizeof g_reply, "arm-refused:update-info-%#x", (unsigned)rc);
        else if (why) snprintf(g_reply, sizeof g_reply, "arm-refused:%s", why);
        else snprintf(g_reply, sizeof g_reply, "arm-refused:%s", O.retired ? "retired"
                      : O.arming_lost == END_USB_AA || usb_aa_present_locked() ? "usb-attach" : "wired-session");
    }
    O.seq++;
    UNLOCK();
    wake();
}
/* arm bca:<0..4294967295> <ip> <port>; legacy trailing display text is ignored.
 * Returns 1 if the reply is deferred until the worker reports. */
static int cmd_arm(char *args)
{
    char key[40];
    g_last_cmd = g_reply;
    g_cmd.kind = CMD_NONE;
    if (sscanf(args, "%39s %63s %u", key, g_cmd.ip, &g_cmd.port) != 3 || !g_cmd.port || g_cmd.port > 65535) {
        snprintf(g_reply, sizeof g_reply, "arm-refused:bad-args");
        return 0;
    }
    if (strncmp(key, "bca:", 4)) {
        snprintf(g_reply, sizeof g_reply, "arm-refused:bad-key");
        return 0;
    }
    const char *digits = key + 4;
    size_t len = strspn(digits, "0123456789");
    unsigned long long id = strtoull(digits, NULL, 10);
    if (!len || len > 10 || digits[len] || id > 0xffffffffULL) {
        snprintf(g_reply, sizeof g_reply, "arm-refused:bad-key");
        return 0;
    }
    snprintf(g_cmd.serial, sizeof g_cmd.serial, "WAA-BCA%llu", id);
    pthread_mutex_lock(&g_arm_mx); /* the retirement boundary (and so destroy) waits while we touch the session */
    LOCK();
    const char *why = why_not_ready_locked();
    uint8_t *s = why ? 0 : *(uint8_t **)(g_iface_bias + WAA_IFACE_G_SESSION);
    if (!why && (!s || !s[WAA_SESS_CONNECTED])) why = "no-aap-session";
    if (!why) { O.state = ST_ARMING; O.arming_lost = 0; O.seq++; }
    UNLOCK();
    if (why) {
        pthread_mutex_unlock(&g_arm_mx);
        snprintf(g_reply, sizeof g_reply, "arm-refused:%s", why);
        return 0;
    }
    install_observer(s); /* the BLM's session is live: retirement cannot pass while we hold g_arm_mx */
    pthread_mutex_unlock(&g_arm_mx);
    if (listener_local(g_cmd.ip, g_cmd.port)) { finish_arm(0); return 0; }
    LOCK();
    if (O.retired) { UNLOCK(); finish_arm(-3); return 0; }
    submit_request_locked(g_cmd.ip, g_cmd.port);
    UNLOCK();
    g_cmd.kind = CMD_ARM;
    return 1;
}
/* Control thread: complete the outstanding command once the worker reported (or never picked it up).
 * Returns 1 if a command completed. */
static int poll_command(void)
{
    if (g_cmd.kind == CMD_NONE) return 0;
    int rc = 0, fin = 0;
    long long ms = 0;
    LOCK();
    if (g_req.done) { rc = g_req.rc; ms = g_req.ms; g_req.done = 0; fin = 1; }
    else if (g_req.pending && mono_ms() - g_req.posted >= PICKUP_MS) { g_req.pending = 0; rc = -4; fin = 1; }
    UNLOCK();
    if (!fin) return 0;
    request_done(rc);
    lg("receiver request on the worker -> %d (%lld ms)\n", rc, ms);
    int kind = g_cmd.kind;
    g_cmd.kind = CMD_NONE;
    if (kind == CMD_LISTEN) finish_listen(rc);
    else finish_arm(rc);
    g_last_cmd = g_reply;
    lg("cmd -> %s\n", g_last_cmd);
    g_cmd_seq++;
    LOCK(); O.seq++; UNLOCK();
    return 1;
}

static void handle_line(char *l)
{
    int deferred = 0;
    const char *prev = g_last_cmd;
    if (!strncmp(l, "arm ", 4)) deferred = cmd_arm(l + 4);
    else if (!strncmp(l, "listen ", 7)) deferred = cmd_listen(l + 7);
    else if (!strcmp(l, "end") || !strcmp(l, "end-resume")) {
        /* end-resume: the daemon ends a session whose phone has dialled again over a dead connection (F1);
         * owe the same picture/media resume as the ping watchdog's end would (RX latch), or keep its latch */
        int keep = l[3] == '-';
        struct rx_snap snap = {0, 0, 0, 0};
        int snapped = keep && g_rx.resume && g_pin == PIN_OK && !O.retired;
        if (snapped) rx_snapshot(&snap);
        LOCK();
        int acc = g_acm ? *(volatile int *)(g_acm + WAA_ACM_ACC) : WAA_ACC_KEEPS_RESUME;
        if (snapped && !R.latched && current_wireless_locked() && O.state == ST_ACTIVE && O.activated &&
            acc != WAA_ACC_KEEPS_RESUME)
        {
            rx_latch_locked(&snap, acc);
            R.end_why = "redial";
        }
        end_locked(END_CONTROL, 0);
        if (keep && R.latched) rx_close_locked("end");
        else rx_cancel_locked("end");
        UNLOCK();
        g_last_cmd = keep ? "end-resume" : "end";
    } else if (!strcmp(l, "status")) g_last_cmd = "status";
    else g_last_cmd = "unknown-command";
    if (deferred) { g_last_cmd = prev; lg("cmd -> deferred to the worker\n"); return; }
    g_cmd_seq++;
    lg("cmd -> %s\n", g_last_cmd);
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

/* H12's decision, logged once from the control thread (the hook may run before it exists) */
static void log_create_session(void)
{
    if (g_cs.state != 1) return;
    __sync_synchronize();
    g_cs.state = 2;
    lg("create-session xml=%s mode=%s why=%s\n", g_cs.use == g_xml_derived ? "derived" : "stock", g_cs.mode, g_cs.why);
    lg("fps_trial boot=%u want=%u used=%s reason=%s%s%s%s\n", g_cs.boot, (g_cs.boot & 1) ? 30u : 60u,
       g_cs.used_fps == 60 ? "60" : g_cs.used_fps == 30 ? "30" : "stock",
       g_cs.counter_volatile ? "counter-volatile/" : "",
       g_cs.rejected60 ? g_cs.rejected60 : "", g_cs.rejected60 ? "/" : "", g_cs.why);
    LOCK(); O.seq++; UNLOCK(); /* publish xml/stream */
}
/* R's rows, from the control thread (no phone address: `phone=same|other`) */
static void log_recovery(void)
{
    LOCK();
    int l = R.row_latch, r = R.row_resume, p = R.row_play;
    __typeof__(R) c = R;
    R.row_latch = R.row_resume = R.row_play = 0;
    UNLOCK();
    if (l)
        lg("recover-latch end=%s v=%d a=%d media_focus=%d playing=%d acc=%d -> %s\n", c.end_why ? c.end_why : "ping", c.v, c.a, c.focus, c.playing,
           c.acc, c.v || c.a ? "resume owed" : "nothing to resume");
    if (r && !c.resume_why)
        lg("recover-resume called v=%d a=%d after_ms=%lld phone=same play_window=%s\n", c.res_v, c.res_a, c.after,
           c.res_a ? "open" : "none");
    else if (r)
        lg("recover-resume cancelled why=%s after_ms=%lld phone=%s\n", c.resume_why, c.after,
           c.same < 0 ? "-" : c.same ? "same" : "other");
    if (p)
        lg("recover-play closed=%s passed=%s down_rc=%d up_rc=%d\n", c.play_why,
           c.passed == 2 ? "pair" : c.passed == 1 ? "down-only" : "none", c.rc[0], c.rc[1]);
}
static void *control_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char buf[256];
    size_t have = 0;
    int discarding = 0, last_state = -1, lines_left = 0;
    unsigned written = ~0u;
    lg("control thread up\n");
    for (;;) {
        /* work first, then sleep: every hook-side change writes a wake byte after it is visible */
        drain_ring();
        log_create_session();
        log_recovery();
        LOCK();
        int s = O.state;
        tick_locked(mono_ms());
        /* T4: the BLM sets its initialised byte without calling us: poll it until it is set */
        static int acm_seen;
        int acm_ok = !O.retired && g_acm && g_acm[WAA_ACM_INITIALISED] == 1; /* never after retirement */
        if (acm_ok != acm_seen) { acm_seen = acm_ok; O.seq++; }
        rx_tick_locked(mono_ms());
        int busy = O.wired_down || O.state != ST_IDLE || O.teardown || O.detach_pending || live_locked() ||
                   (!O.retired && g_acm && !acm_ok) || g_cmd.kind != CMD_NONE || R.latched || R.win == W_OPEN;
        UNLOCK();
        /* a command waiting for the worker's receiver request; afterwards lines already read go on */
        if (poll_command()) lines_left = 1;
        dispatch_all(); /* the single dispatcher: fake attach/detach and held events, in order */
        LOCK();
        unsigned seq = O.seq;
        UNLOCK();
        if (s != last_state) { lg("state %s\n", state_name[s]); last_state = s; }
        if (seq != written && !write_state()) written = seq;
        int pending = written != seq;
        /* one outstanding command: the FIFO is not read while a command waits for the worker */
        struct pollfd p[2] = {{g_cmd.kind == CMD_NONE ? fd : -1, POLLIN, 0}, {g_wake_r, POLLIN, 0}};
        int r = poll(p, 2, lines_left ? 0 : busy || pending ? 100 : -1); /* idle: sleep until a command or a hook */
        if (r > 0 && (p[1].revents & POLLIN)) {
            char x[64];
            while (read(g_wake_r, x, sizeof x) > 0) {}
        }
        ssize_t n = 0;
        if (r > 0 && g_cmd.kind == CMD_NONE && (p[0].revents & POLLIN)) n = read(fd, buf + have, sizeof buf - 1 - have);
        if (n > 0 || (lines_left && g_cmd.kind == CMD_NONE)) {
            lines_left = 0;
            {
                if (n > 0) have += (size_t)n;
                char *nl;
                while (g_cmd.kind == CMD_NONE && (nl = memchr(buf, '\n', have))) {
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
    char bp[256], ip[256], verifier[80] = "none";
    uintptr_t bb, ib;
    long long t0 = mono_ms();
    long long hash_ms = -1;
    uintptr_t blo = 0, bhi = 0;
    if (!find_loaded("blmjciaapa.so", &bb, bp, sizeof bp) || (blo = g_found_lo, bhi = g_found_hi, 0) ||
        !find_loaded("libaap_interface.so", &ib, ip, sizeof ip)) {
        g_pin = PIN_FAILED; /* not the jciAAPA process: stay silent and inert */
        return;
    }
    const char *why = 0;
    if (strcmp(bp, WAA_BLM_PATH) || strcmp(ip, WAA_IFACE_PATH)) why = "unexpected path";
    else {
        struct pin_check pin = receiver_pin_check(bb, ib, &hash_ms);
        why = pin.mismatch;
        if (pin.fallback) {
            char h[65];
            long long start = mono_ms();
            if (!waa_sha256_file(bp, h) || strcmp(h, WAA_BLM_SHA256)) why = "blmjciaapa.so sha256 mismatch";
            else if (!waa_sha256_file(ip, h) || strcmp(h, WAA_IFACE_SHA256)) why = "libaap_interface.so sha256 mismatch";
            hash_ms = mono_ms() - start;
            snprintf(verifier, sizeof verifier, "self fallback=%s,", pin.fallback);
        } else strcpy(verifier, "daemon");
    }
    if (!why && (*(uint32_t *)(ib + WAA_IFACE_PIN1_AT) != WAA_IFACE_PIN1_VAL ||
                 *(uint32_t *)(ib + WAA_IFACE_PIN2_AT) != WAA_IFACE_PIN2_VAL))
        why = "libaap_interface.so mapping mismatch";
    long long stock_pin_ms = mono_ms() - t0;
    for (int i = 0; i < R_COUNT; i++) real(i); /* hooks never resolve later */
    if (!why) rx_resolve(bb); /* R: the pinned BLM's words at every offset the recovery calls */
    g_iface_bias = ib;
    g_blm_base = bb;
    g_blm_lo = blo;
    g_blm_hi = bhi;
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
    if (why) {
        g_pin = PIN_FAILED; /* published before any contender leaves the once boundary */
        if (fd >= 0) close(fd);
        if (keep >= 0) close(keep);
        lg("pin failed (%s; blm=%s iface=%s, verifier=%s hashing %lld ms, stock_wait_ms=%lld, activation %lld ms): pass-through for "
           "the life of this process\n", why, bp, ip, verifier, hash_ms, stock_pin_ms, mono_ms() - t0);
        if (dir_ok) write_state(); /* no control thread: single writer */
        return;
    }
    lg("pinned blm bias=%#lx iface bias=%#lx (verifier=%s files=2 hashing %lld ms, stock_wait_ms=%lld, activation %lld ms)\n", (unsigned long)bb,
       (unsigned long)ib, verifier, hash_ms, stock_pin_ms, mono_ms() - t0);
    lg("recover %s\n", g_rx_off ? "off (fingerprint)" : "on");
    publish_pin_ok(); /* the control thread publishes the first state */
}
