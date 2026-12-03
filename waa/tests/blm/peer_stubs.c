/* Test only (ARM preload, last in the BLM process' LD_PRELOAD). Stands in for the *peers* of
 * jciAAPA that are not under test, at their client-library boundary:
 *   - service manager (SM_SVC_*): no args (UCP XML, as sm.conf), always running; times every
 *     ping job the BLM worker executes (L5 worker-stall measurement);
 *   - logging tap (COMMON_Log_*): prints the BLM's own log lines (observation only);
 *   - usbmgr (hub scheme 4, empty device lists), updatea (version), BLM system (factory reset 0),
 *     settings (SerialID_AA store, vehicle type, LHD/RHD, day/night): answered asynchronously
 *     from a peer thread with success, the way the D-Bus client libraries call back;
 *   - a control FIFO (/tmp/peer.ctl) to inject devmgr and CDRP events into the replacement
 *     peer libraries (peer_devmgr.c, peer_cdrp.c).
 * Nothing here touches the shim, libaap_interface or aap_service. The BLM's own state is touched only by
 * the recovery chain's stand-ins on the BLM worker (`blm-state`, `blm-media`, see below). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/msg.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
static long now_ms(void) /* monotonic */
{
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

/* ---- test clock: the BLM process' time() can be made to jump (S4 negative control) ------- */
static volatile long clock_offset;
EXPORT time_t time(time_t *t)
{
    struct timeval tv;
    gettimeofday(&tv, 0);
    time_t v = tv.tv_sec + clock_offset;
    if (t) *t = v;
    return v;
}

/* ---- async peer replies --------------------------------------------------------------- */
struct job { long due; int kind; void *fn; uintptr_t a[5]; char s[4096]; };
static struct job q[32];
static int qn;
static pthread_mutex_t qm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qc = PTHREAD_COND_INITIALIZER;
static void later(int kind, void *fn, uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3, const char *s)
{
    pthread_mutex_lock(&qm);
    if (qn < 32) {
        struct job *j = &q[qn++];
        j->due = now_ms() + 50;
        j->kind = kind; j->fn = fn;
        j->a[0] = a0; j->a[1] = a1; j->a[2] = a2; j->a[3] = a3;
        snprintf(j->s, sizeof j->s, "%s", s ? s : "");
    }
    pthread_cond_signal(&qc);
    pthread_mutex_unlock(&qm);
}
enum { K_V_U, K_P_U, K_P_U_U_P, K_P_P_P_U_P, K_P_I_P, K_S_U, K_P_U_S_U, K_SHORT_U, K_UCHAR_U, K_TIME };
static void *peer_thread(void *u)
{
    (void)u;
    for (;;) {
        pthread_mutex_lock(&qm);
        while (!qn) pthread_cond_wait(&qc, &qm);
        struct job j = q[0];
        memmove(q, q + 1, sizeof *q * (size_t)--qn);
        pthread_mutex_unlock(&qm);
        long w = j.due - now_ms();
        if (w > 0) usleep((useconds_t)w * 1000);
        static uint8_t zero[4096];
        switch (j.kind) {
        case K_V_U: ((void (*)(uint32_t))j.fn)((uint32_t)j.a[0]); break;
        case K_P_U: ((void (*)(void *, uint32_t))j.fn)((void *)j.a[0], (uint32_t)j.a[1]); break;
        case K_P_U_U_P: ((void (*)(void *, uint32_t, uint32_t, void *))j.fn)((void *)j.a[0], (uint32_t)j.a[1], (uint32_t)j.a[2], (void *)j.a[3]); break;
        case K_P_P_P_U_P: ((void (*)(void *, void *, void *, uint32_t, void *))j.fn)((void *)j.a[0], zero, zero, (uint32_t)j.a[1], (void *)j.a[2]); break;
        case K_P_I_P: ((void (*)(void *, int, void *))j.fn)((void *)j.a[0], (int)j.a[1], (void *)j.a[2]); break;
        case K_S_U: ((void (*)(const char *, uint32_t))j.fn)(j.s, (uint32_t)j.a[0]); break;
        case K_P_U_S_U: ((void (*)(void *, uint32_t, const char *, uint32_t))j.fn)((void *)j.a[0], (uint32_t)j.a[1], j.s, (uint32_t)j.a[2]); break;
        case K_SHORT_U: ((void (*)(short, uint32_t))j.fn)((short)j.a[0], (uint32_t)j.a[1]); break;
        case K_TIME: ((void (*)(void *, char *, uint32_t, short, unsigned char, uint32_t, void *))j.fn)(
                (void *)j.a[0], j.s, (uint32_t)time(0), 0, 0, 100, (void *)j.a[1]); break;
        case K_UCHAR_U: ((void (*)(unsigned char, uint32_t))j.fn)((unsigned char)j.a[0], (uint32_t)j.a[1]); break;
        }
    }
    return 0;
}

#ifdef WAA_BLOCKTRACE /* stall capture, opt-in: the gate builds it only with WAA_BLOCKTRACE=1 */
#include "blocktrace.h"
#endif
#ifdef WAA_BLOCKTRACE
/* Positive identification of the stock teardown double free (stalls/NOTES.md): ServiceRun destroys the
 * D-Bus conn_poll through a local copy of Dbus's pointer, then Dbus::UnInit destroys the same object
 * again. Every destroy is logged, and a pointer this process already destroyed is reported BEFORE the
 * second free runs (that free may abort, fault or hang) and again when the stock call returns: it frees
 * the stale object's inner pointer, then the object, so an abort before "returned" happened inside it.
 * Pass-through otherwise. */
static void *cp_destroyed[8];
static long cp_destroyed_ms[8];
static unsigned cp_n;
EXPORT void *JCIDBUS_create_conn_poll(void)
{
    static void *(*real)(void);
    if (!real) {
        void *h = dlopen("libjcidbus.so", RTLD_NOW | RTLD_NOLOAD);
        real = h ? (void *(*)(void))dlsym(h, "JCIDBUS_create_conn_poll") : 0;
    }
    void *p = real ? real() : 0;
    for (unsigned k = 0; p && k < cp_n && k < 8; k++)
        if (cp_destroyed[k] == p) cp_destroyed[k] = 0; /* a new object at a recycled address */
    return p;
}
EXPORT int JCIDBUS_destroy_conn_poll(void **pp)
{
    static int (*real)(void **);
    if (!real) {
        void *h = dlopen("libjcidbus.so", RTLD_NOW | RTLD_NOLOAD);
        real = h ? (int (*)(void **))dlsym(h, "JCIDBUS_destroy_conn_poll") : 0;
    }
    void *p = pp ? *pp : 0;
    Dl_info i;
    void *ra = __builtin_return_address(0);
    unsigned long off = dladdr(ra, &i) && i.dli_fbase ? (unsigned long)ra - (unsigned long)i.dli_fbase : 0;
    const char *lib = i.dli_fname && strrchr(i.dli_fname, '/') ? strrchr(i.dli_fname, '/') + 1 : "?";
    long t = now_ms();
    int again = -1;
    for (unsigned k = 0; p && k < cp_n && k < 8; k++)
        if (cp_destroyed[k] == p) again = (int)k;
    if (again >= 0)
        printf("PEER stock-double-free JCIDBUS_destroy_conn_poll ptr=%p again from %s+%#lx (first @%ld)  @%ld\n",
               p, lib, off, cp_destroyed_ms[again], t);
    else {
        printf("PEER conn_poll destroy ptr=%p from %s+%#lx  @%ld\n", p, lib, off, t);
        if (p && cp_n < 8) { cp_destroyed[cp_n] = p; cp_destroyed_ms[cp_n] = t; cp_n++; }
    }
    fflush(stdout);
    int r = real ? real(pp) : 0;
    if (again >= 0) { /* the repeated destroy came back (its inner free and object free did not abort) */
        printf("PEER stock-double-free JCIDBUS_destroy_conn_poll ptr=%p returned  @%ld\n", p, now_ms());
        fflush(stdout);
    }
    return r;
}
#endif

/* ---- service manager, and the L5 worker probe --------------------------------------------
 * ServiceRun loops: JCIDBUS_conn_poll(<=1 s) -> dispatch -> post a ping job -> SM_SVC_IsRunning.
 * The post time is taken when conn_poll returns (before the post; conservative by the dispatch
 * time). Exactly one ping job is posted per iteration and the worker queue is FIFO, so the n-th
 * SM_SVC_HandlePing completes the n-th post. A watchdog thread checks the age of the oldest
 * outstanding ping independently, so a ping that never completes is seen. */
static long posted[1024];
static unsigned pw, pr;
static long max_lat, max_age;
static pthread_mutex_t pm = PTHREAD_MUTEX_INITIALIZER;
static volatile int running = 1;
static pthread_t svc_thread;
static volatile int svc_known;
/* blm_host links like sm_svclauncher (no libjcidbus): resolve on ServiceRun's first poll, which
 * happens before any other client (RM's dispatch thread) starts polling. */
static int (*real_conn_poll)(void *, int);
EXPORT int JCIDBUS_conn_poll(void *poll, int timeout)
{
    if (!real_conn_poll) {
        void *h = dlopen("libjcidbus.so", RTLD_NOW | RTLD_NOLOAD);
        real_conn_poll = h ? (int (*)(void *, int))dlsym(h, "JCIDBUS_conn_poll") : 0;
    }
    int r = real_conn_poll ? real_conn_poll(poll, timeout) : 4;
    if (svc_known && pthread_equal(pthread_self(), svc_thread)) { /* other clients poll too (RM) */
        pthread_mutex_lock(&pm);
        posted[pw++ & 1023] = now_ms();
        pthread_mutex_unlock(&pm);
    }
    return r;
}
EXPORT const char *SM_SVC_GetServiceArgs(void *ctx) { (void)ctx; return 0; }
EXPORT int SM_SVC_IsRunning(void *ctx)
{
    (void)ctx;
    if (!svc_known) { /* first iteration: its ping was posted just before this call */
        pthread_mutex_lock(&pm);
        svc_thread = pthread_self();
#ifdef WAA_BLOCKTRACE
        bt_service_tid = syscall(SYS_gettid);
#endif
        svc_known = 1;
        posted[pw++ & 1023] = now_ms();
        pthread_mutex_unlock(&pm);
    }
    return running;
}
#ifdef WAA_BLOCKTRACE
/* "hang-worker <ms>": gate negative control. The next ping blocks the BLM worker on a mutex held by
 * another thread for <ms>: a genuine worker hang that is not the stock libdbus reply race. */
static volatile unsigned hang_ms;
static pthread_mutex_t hang_mx = PTHREAD_MUTEX_INITIALIZER;
static void *hang_holder(void *a)
{
    usleep((unsigned)(uintptr_t)a * 1000u);
    pthread_mutex_unlock(&hang_mx);
    return 0;
}
#endif
/* ---- recovery chain (CONTROL.md v3.7): the BLM's focus state, on its worker ---------------------------
 * Offsets of the pinned BLM (waa/shim/waa_abi.h): Singleton<AapProc>::GetInstance 0x62670; AapProc +0x98
 * AapConnectionManager, +0x364 AudioManager, +0x424 VideoManager, +0x198 Bluetooth.
 * `blm-state`: prints what the stock getters read (VideoManager +4 == 4, AudioManager +0x14 / +0x18) and the
 *   manager's resume inputs (+0x14 audio manager enabled, +0xe deferred PLAY, +0xf media status seen, +0xfc ACC).
 * `blm-media <focus> <playing>`: stands in for the audio manager service and the phone's media stream, which
 *   this rig does not have (README "Not covered"): AudioManager +0x14 (media focus, written by
 *   NotifyAudioFocusStatus on the AM's grant) and +0x18 (playing, written by ReceiveAudioState). Both are
 *   applied by the next ping job, i.e. on the BLM worker, the thread that writes them on the car.
 * `blm-projection-on`: stands in for the receiver's AAP_PROJECTION_ON (0x401: its video player showed the first
 *   picture; this rig renders no video): the BLM's own VideoManager::ReceiveProjectionStatus (0xb4978), on the
 *   worker as its WVideoManagerReceiveProjectionStatus job runs it (0xb5670). From state 3 (the phone's video
 *   focus request, then the HMI's VideoProjectionEventToMD(3)) the stock moves to 4 (IsAAVideoInFocus). */
static volatile int blm_req; /* bits: 1 state, 2 media, 4 projection on (each request runs once) */
static volatile int blm_focus, blm_playing;
static int blm_find(struct dl_phdr_info *i, size_t n, void *d)
{
    (void)n;
    const char *s = i->dlpi_name ? strrchr(i->dlpi_name, '/') : 0;
    if (s && !strcmp(s + 1, "blmjciaapa.so")) { *(uintptr_t *)d = i->dlpi_addr; return 1; }
    return 0;
}
static void blm_worker(void)
{
    int req = __sync_lock_test_and_set(&blm_req, 0);
    if (!req) return;
    uintptr_t base = 0;
    dl_iterate_phdr(blm_find, &base);
    if (!base) { printf("PEER blm-state no-blm\n"); return; }
    uint8_t *p = ((uint8_t *(*)(void))(base + 0x62670))();
    uint8_t *cm = p + 0x98, *am = p + 0x364, *vm = p + 0x424, *bt = p + 0x198;
    if (req & 4) ((void (*)(void *, unsigned))(base + 0xb4978))(vm, 0x401);
    if (req & 2) {
        *(volatile uint32_t *)(am + 0x14) = (uint32_t)blm_focus;
        *(volatile uint32_t *)(am + 0x18) = (uint32_t)blm_playing;
    }
    printf("PEER blm-state video=%u media_focus=%u playing=%u am_enable=%u deferred=%u media_status=%u acc=%u call=%u\n",
           *(volatile uint32_t *)(vm + 4), *(volatile uint32_t *)(am + 0x14), *(volatile uint32_t *)(am + 0x18),
           *(volatile uint32_t *)(cm + 0x14), cm[0xe], cm[0xf], *(volatile uint32_t *)(cm + 0xfc),
           *(volatile uint32_t *)(bt + 0xc));
}
EXPORT int SM_SVC_HandlePing(void *ctx)
{
    (void)ctx;
    blm_worker();
#ifdef WAA_BLOCKTRACE
    if (!bt_worker_tid) bt_worker_tid = syscall(SYS_gettid); /* pings run on the BLM worker */
    unsigned h = __sync_lock_test_and_set(&hang_ms, 0);
    if (h) {
        pthread_t t;
        printf("PEER hang-worker %u ms (negative control)\n", h);
        pthread_mutex_lock(&hang_mx);                     /* held; released by hang_holder after h ms */
        pthread_create(&t, 0, hang_holder, (void *)(uintptr_t)h);
        pthread_detach(t);
        pthread_mutex_t *m = &hang_mx;                    /* PTHREAD_MUTEX_NORMAL: relock blocks */
        pthread_mutex_lock(m);
        pthread_mutex_unlock(m);
    }
#endif
    long t = now_ms(), lat = -1;
    unsigned done;
    pthread_mutex_lock(&pm);
    if (pr != pw) lat = t - posted[pr++ & 1023];
    done = pr;
    if (lat > max_lat) max_lat = lat;
    pthread_mutex_unlock(&pm);
    printf("PEER ping done=%u lat=%ldms max=%ldms\n", done, lat, max_lat);
    return 0;
}
static void *watchdog(void *u)
{
    (void)u;
#ifdef WAA_BLOCKTRACE
    int dumped = 0;
#endif
    for (;;) {
        usleep(100000);
        pthread_mutex_lock(&pm);
        long age = pr != pw ? now_ms() - posted[pr & 1023] : 0;
        unsigned n = pw;
        pthread_mutex_unlock(&pm);
        if (age > max_age) {
            max_age = age;
            if (age >= 1000) printf("PEER ping-outstanding age=%ldms posted=%u\n", age, n);
        }
#ifdef WAA_BLOCKTRACE
        if (age >= 5000 && !dumped) { dumped = 1; bt_dump("worker ping outstanding 5 s"); }
        if (age == 0) dumped = 0; /* re-arm for the next stall */
#endif
    }
    return 0;
}
EXPORT int SM_SVC_SignalPing(void *ctx) { (void)ctx; return 0; }
EXPORT int SM_SVC_SignalStop(void *ctx) { (void)ctx; running = 0; return 0; }

/* ---- the AAP IPC boundary (BLM process -> aap_service SysV queue) ------------------------
 * Every request libaap_interface sends goes through msgsnd. Start (StartInfo, DeviceInfo at +0x14)
 * and device-connection-status (status word, DeviceInfo at +4) requests are recognised by a
 * DeviceInfo serial and printed with the transport word 0x44 bytes before it. */
static void scan_update_info(const uint8_t *b, size_t n)
{
    /* request 0x201a (aap_update_info), its AAP_WifiInfo 16 bytes after the request word: ip[0x80],
     * port at +0x80, recv window at +0x2b4 (the message buffer is reused, so match the request id) */
    for (size_t i = 16; i + 0x2b8 <= n; i += 4) {
        uint32_t req, port, win;
        memcpy(&req, b + i - 16, 4);
        if (req != 0x201a || b[i] < '1' || b[i] > '9' || !memchr(b + i, 0, 16)) continue;
        memcpy(&port, b + i + 0x80, 4);
        memcpy(&win, b + i + 0x2b4, 4);
        if (!port || port > 65535 || win != 262144) continue;
        /* adv6 fable-a: bssid, ssid, psk, security, channel count and channels (+0x84 .. +0x2b4) must stay
         * zero: the stock receiver logs BSSID/SSID/password at info level once they are set */
        int wifi_zero = 1;
        for (size_t k = 0x84; k < 0x2b4 && wifi_zero; k++) wifi_zero = !b[i + k];
        printf("IPC update-info ip=%.15s port=%u wifi=%s\n", (const char *)b + i, port, wifi_zero ? "zero" : "set");
        return;
    }
}
/* aap_send_key_input's request carries the BLM's AAP_KeyEvent (waa/shim/waa_abi.h): u32 type 0xe00, u32 key
 * code, u8 down; printed once per request (recovery chain: what reaches the receiver) */
static void scan_key(const uint8_t *b, size_t n)
{
    for (size_t i = 16; i + 9 <= n; i += 4) {
        uint32_t type, code;
        memcpy(&type, b + i, 4);
        memcpy(&code, b + i + 4, 4);
        if (type != 0xe00 || !code || code > 0x20000 || b[i + 8] > 1) continue;
        printf("IPC key code=%u down=%u\n", code, b[i + 8]);
        return;
    }
}
static void scan_devinfo(const uint8_t *b, size_t n)
{
    static const char *const marks[] = {"WAA-", "USBAOA"};
    for (size_t i = 0x48; i + 8 < n; i++) {
        for (unsigned m = 0; m < sizeof marks / sizeof *marks; m++) {
            size_t k = strlen(marks[m]);
            if (memcmp(b + i, marks[m], k)) continue;
            uint32_t transport, word0;
            memcpy(&transport, b + i - 0x44, 4);
            memcpy(&word0, b + i - 0x48, 4);
            if (word0 == 0x100 || word0 == 0x101)
                printf("IPC devconn status=%#x transport=%u serial=%.63s\n", word0, transport, (const char *)b + i);
            else
                printf("IPC devinfo transport=%u serial=%.63s\n", transport, (const char *)b + i);
            i += 0x40;
            break;
        }
    }
}
EXPORT int msgsnd(int id, const void *msg, size_t size, int flags)
{
    static int (*real)(int, const void *, size_t, int);
    if (!real) real = (int (*)(int, const void *, size_t, int))dlsym(RTLD_NEXT, "msgsnd");
    if (getenv("WAA_PEERS") && msg && size > 0x60) {
        /* the client reuses one fixed-size message buffer: scan only the request's own bytes
         * (header word +4 = length after the 16-byte header prefix), never stale ones behind it */
        const uint8_t *b = (const uint8_t *)msg + sizeof(long);
        uint32_t len;
        memcpy(&len, b + 4, 4);
        size_t used = len && 16 + (size_t)len < size ? 16 + (size_t)len : size;
        scan_devinfo(b, used);
        scan_key(b, used);
        if (used >= 0x2c8) scan_update_info(b, used);
    }
    return real(id, msg, size, flags);
}

/* ---- log tap ---------------------------------------------------------------------------- */
/* "on-log <pattern> <command>": run <command> once, synchronously on the logging thread, when the
 * BLM logs a line containing <pattern> (drives a hook-side event into a chosen window). Up to four are
 * armed at once, each for its own pattern (a new one for the same pattern replaces it); a line fires
 * every armed entry it matches, in the order they were armed. */
static void command(char *l);
enum { ONLOG_SLOTS = 4 };
static char onlog_pat[ONLOG_SLOTS][64], onlog_cmd[ONLOG_SLOTS][64];
static unsigned onlog_seq[ONLOG_SLOTS], onlog_next;
static pthread_mutex_t onlog_mx = PTHREAD_MUTEX_INITIALIZER;
EXPORT int COMMON_Log_Acceptable(int level) { return level <= 6; }
/* Two call shapes occur in the BLM: (lvl, mask, module, file, func, line, fmt, ...) and
 * (lvl, mask, module, file, func, line, "BLM_AAPA", fmt, ...). */
EXPORT int COMMON_Log_Write(int level, int mask, const void *module, const char *file, const char *func,
                            int line, const char *f6, ...)
{
    char b[600];
    va_list ap;
    (void)mask; (void)module; (void)file; (void)line;
    if (!f6) return 0;
    va_start(ap, f6);
    const char *fmt = f6;
    if (!strcmp(f6, "BLM_AAPA")) fmt = va_arg(ap, const char *);
    if (fmt) vsnprintf(b, sizeof b, fmt, ap); else b[0] = 0;
    va_end(ap);
    b[strcspn(b, "\n")] = 0;
    printf("LOG %d %s: %s  @%ld\n", level, func ? func : "", b, now_ms());
    char run[ONLOG_SLOTS][64];
    int n = 0;
    pthread_mutex_lock(&onlog_mx);
    for (;;) { /* the matching entries, oldest first */
        int at = -1;
        for (int i = 0; i < ONLOG_SLOTS; i++)
            if (onlog_pat[i][0] && strstr(b, onlog_pat[i]) && (at < 0 || onlog_seq[i] < onlog_seq[at])) at = i;
        if (at < 0) break;
        snprintf(run[n++], sizeof run[0], "%s", onlog_cmd[at]);
        onlog_pat[at][0] = 0;
    }
    pthread_mutex_unlock(&onlog_mx);
    for (int i = 0; i < n; i++) {
        printf("PEER on-log fired in %s: %s\n", func ? func : "", run[i]);
        command(run[i]);
    }
    return 0;
}

/* ---- usbmgr ----------------------------------------------------------------------------- */
EXPORT int USBMGR_USBGetHubScheme(void *conn, void *cb, void *user)
{
    later(K_P_U_U_P, cb, (uintptr_t)conn, 4, 1, (uintptr_t)user, 0); /* scheme 4, result OK */
    return 0;
}
EXPORT int USBMGR_USBHubScheme_enable(void *conn, uint32_t en, void *cb, void *user)
{
    (void)conn; (void)en; (void)cb; (void)user;
    return 0;
}
EXPORT int USBMGR_USBDevGetDevList(void *conn, uint32_t mask, void *cb, void *user)
{
    (void)mask;
    later(K_P_P_P_U_P, cb, (uintptr_t)conn, 1, (uintptr_t)user, 0, 0);
    return 0;
}

/* ---- updatea / BLM system ---------------------------------------------------------------- */
static void *upd_cfg[14]; /* the caller frees its config right after Connect: keep a copy */
EXPORT int UPDATEA_SYS_Connect(void **cfg, void **conn_out)
{
    static int conn;
    memcpy(upd_cfg, cfg, sizeof upd_cfg);
    if (conn_out) *conn_out = &conn;
    later(K_P_U, cfg[0], (uintptr_t)&conn, 100, 0, 0, 0); /* connect callback */
    return 100;
}
EXPORT int UPDATEA_SYS_GetVersion(void *conn, uint32_t type)
{
    later(K_P_U_S_U, upd_cfg[2], (uintptr_t)conn, type, 100, 0, "74.00.324A NA");
    return 100;
}
EXPORT int BLMSYSTEM_INTERFACE_GetFactoryResetNum(void *conn, void *cb, void *user)
{
    later(K_P_I_P, cb, (uintptr_t)conn, 0, (uintptr_t)user, 0, 0);
    return 0;
}

/* ---- time service: the host clock, as the CMU time service would report it ----------------- */
EXPORT int TIME_GetDatetime(void *conn, int type, void *cb, void *user)
{
    (void)type;
    later(K_TIME, cb, (uintptr_t)conn, (uintptr_t)user, 0, 0, "");
    return 0;
}

/* ---- LDS (location) peer: no fix is ever reported ---------------------------------------- */
EXPORT int LDS_DATA_GetPosition_AA(void *a, void *b, void *c, void *d)
{
    (void)a; (void)b; (void)c; (void)d;
    return 0;
}

/* ---- audio manager (com.xsembedded.service.AudioManagement client API) ---------------------- */
struct am_result { int code; char *a, *b; };
EXPORT void AUDIO_AM_object_bind_WithService(const char *s) { (void)s; }
EXPORT int AUDIO_AMSERVICE_Notify_enable(void *conn, int en, void *cb) { (void)conn; (void)en; (void)cb; return 0; }
EXPORT int AUDIO_AM_object_register_Client(void *conn, const char *path, int x) { (void)conn; (void)path; (void)x; return 0; }
EXPORT int initAMClient(void *conn, void *cfg) { (void)conn; (void)cfg; return 0; }
EXPORT int AUDIO_AMSERVICE_openSession(void *conn, const char *bus, const char *path, int x, int *session,
                                       struct am_result *r)
{
    static int next = 101;
    (void)conn; (void)bus; (void)x;
    if (session) *session = next++;
    if (r) memset(r, 0, sizeof *r);
    printf("PEER audio openSession %s\n", path ? path : "");
    return 0;
}
EXPORT int AUDIO_AMSERVICE_registerAudioStream(void *conn, int session, const char *a, const char *b,
                                               const char *c, int x, struct am_result *r)
{
    (void)conn; (void)a; (void)b; (void)c; (void)x;
    if (r) memset(r, 0, sizeof *r);
    printf("PEER audio registerAudioStream session=%d\n", session);
    return 0;
}

/* The BLM zeroes its result records before these calls; success = untouched (code 0). */
EXPORT int AUDIO_AMSERVICE_closeSession(void) { return 0; }
EXPORT int AUDIO_AMSERVICE_abandonAudioFocus(void) { return 0; }
EXPORT int AUDIO_AMSERVICE_requestAudioFocus(void) { return 0; }
EXPORT int AUDIO_AMSERVICE_audioActive(void) { return 0; }

/* ---- settings ------------------------------------------------------------------------------ */
/* Factory SerialID_AA (jci/settings/configurations/blm_settings-system.xml: ten AndroidAuto
 * records strId,strIdSize,connectMode,lastVideo,lastAudio) as the BLM itself serialises it, with
 * record 1 holding a previously paired USB phone. WAA_SETTINGS_SEED overrides. */
static char serial_aa[4096] =
    "PAIREDUSB00000001,0017,0001,0001,0001,"
    ",0000,0000,0000,0000,,0000,0000,0000,0000,,0000,0000,0000,0000,,0000,0000,0000,0000,"
    ",0000,0000,0000,0000,,0000,0000,0000,0000,,0000,0000,0000,0000,,0000,0000,0000,0000,"
    ",0000,0000,0000,0000,";
static void *serial_change_cb;
static int handle_dummy;
EXPORT int BLM_SETTINGS_Client_ExtConnect(const char *client, void *connect_cb, void *disconnect_cb, void **handle)
{
    (void)disconnect_cb;
    printf("PEER settings connect %s\n", client ? client : "");
    const char *fail = getenv("WAA_PEER_SETTINGS_FAIL"); /* e.g. ACM::Init stops before its CDRP enable */
    if (fail && client && !strcmp(fail, client)) return 101;
    if (handle) *handle = &handle_dummy;
    later(K_V_U, connect_cb, 100, 0, 0, 0, 0);
    return 100;
}
EXPORT int SETTINGS_Client_ExtOnChange_SerialID_AA(void *h, void *cb, void *cb2)
{
    (void)h; (void)cb2;
    serial_change_cb = cb;
    return 100;
}
EXPORT int SETTINGS_Client_ExtGet_SerialID_AA(void *h, void *cb)
{
    (void)h;
    later(K_S_U, cb, 100, 0, 0, 0, serial_aa);
    return 100;
}
EXPORT int SETTINGS_Client_ExtSet_SerialID_AA(void *h, const char *s, void *cb)
{
    (void)h;
    snprintf(serial_aa, sizeof serial_aa, "%s", s ? s : "");
    printf("PEER settings SerialID_AA=%s|end\n", serial_aa);
    if (cb) later(K_S_U, cb, 100, 0, 0, 0, serial_aa);
    if (serial_change_cb) later(K_S_U, serial_change_cb, 100, 0, 0, 0, serial_aa);
    return 100;
}
EXPORT int SETTINGS_Client_ExtOnChange_DisplayDayNight(void *h, void *cb, void *cb2) { (void)h; (void)cb; (void)cb2; return 100; }
EXPORT int SETTINGS_Client_ExtGet_DisplayDayNight(void *h, void *cb) { (void)h; later(K_SHORT_U, cb, 0, 100, 0, 0, 0); return 100; }
EXPORT int SETTINGS_Client_ExtGet_LhdRhd(void *h, void *cb) { (void)h; later(K_UCHAR_U, cb, 0, 100, 0, 0, 0); return 100; }
EXPORT int SETTINGS_Client_ExtGet_VehicleType(void *h, void *cb) { (void)h; later(K_SHORT_U, cb, 0, 100, 0, 0, 0); return 100; }

/* ---- event injection ------------------------------------------------------------------------ */
static void *peer_fn(const char *lib, const char *name)
{
    void *h = dlopen(lib, RTLD_NOW | RTLD_NOLOAD);
    return h ? dlsym(h, name) : 0;
}
#ifdef WAA_BLOCKTRACE
static void *lock_holder(void *m)
{
    pthread_mutex_lock((pthread_mutex_t *)m);
    usleep(7000000);
    pthread_mutex_unlock((pthread_mutex_t *)m);
    return 0;
}
#endif
static unsigned blm_scan;
static void command(char *l)
{
    int (*dev)(int) = (int (*)(int))peer_fn("libdevmgr_interface.so", "peer_devmgr_inject");
    int (*cdrp)(uint32_t, const char *) = (int (*)(uint32_t, const char *))peer_fn("libjcicdrp_client.so", "peer_cdrp_inject");
    unsigned type;
    char serial[64];
    int r = -2;
    if (!strcmp(l, "usb-aa-attach") && dev) r = dev(1);
    else if (!strcmp(l, "usb-aa-detach") && dev) r = dev(2);
    else if (!strcmp(l, "usb-mtp-attach") && dev) r = dev(3);
    else if (!strcmp(l, "usb-mtp-detach") && dev) r = dev(4);
    else if (sscanf(l, "cdrp %u %63s", &type, serial) == 2 && cdrp) r = cdrp(type, serial);
    else if (sscanf(l, "clock-jump %u", &type) == 1) { clock_offset += (long)type; r = 0; }
    else if (!strcmp(l, "blm-state")) { __sync_fetch_and_or(&blm_req, 1); r = 0; }
    else if (!strcmp(l, "blm-projection-on")) { __sync_fetch_and_or(&blm_req, 4); r = 0; }
    else if (sscanf(l, "blm-media %u %u", &type, &blm_scan) == 2) {
        blm_focus = (int)type; blm_playing = (int)blm_scan; __sync_fetch_and_or(&blm_req, 2); r = 0;
    }
    else if (!strcmp(l, "stop")) { printf("PEER stop requested  @%ld\n", now_ms()); running = 0; r = 0; }
    else if (sscanf(l, "sleep %u", &type) == 1) { /* use from on-log */
        printf("PEER sleep %u ms begin  @%ld\n", type, now_ms());
        for (unsigned k = 0; k < type / 100; k++) usleep(100000);
        printf("PEER sleep %u ms end  @%ld\n", type, now_ms());
        r = 0;
    }
#ifdef WAA_BLOCKTRACE
    else if (sscanf(l, "hang-worker %u", &type) == 1) {
        hang_ms = type;
        r = 0;
    }
    else if (sscanf(l, "lock-hold %u", &type) == 1) { /* capture self-test: block the calling thread on a held lock */
        static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
        static unsigned hold_ms;
        hold_ms = type;
        pthread_t t;
        pthread_create(&t, 0, lock_holder, &lk);
        pthread_detach(t);
        usleep(100000);
        (void)hold_ms;
        pthread_mutex_lock(&lk);
        pthread_mutex_unlock(&lk);
        r = 0;
    }
#endif
    else if (!strncmp(l, "on-log ", 7)) {
        char pat[64], c[64];
        if (sscanf(l + 7, "%63s %63[^\n]", pat, c) == 2) {
            pthread_mutex_lock(&onlog_mx);
            int at = -1;
            for (int i = 0; i < ONLOG_SLOTS && at < 0; i++)
                if (!strcmp(onlog_pat[i], pat)) at = i; /* the same pattern: replaced */
            for (int i = 0; i < ONLOG_SLOTS && at < 0; i++)
                if (!onlog_pat[i][0]) at = i;
            if (at >= 0) {
                snprintf(onlog_cmd[at], sizeof onlog_cmd[at], "%s", c);
                snprintf(onlog_pat[at], sizeof onlog_pat[at], "%s", pat);
                onlog_seq[at] = ++onlog_next;
                r = 0;
            } else
                r = -3; /* all slots armed */
            pthread_mutex_unlock(&onlog_mx);
        }
    }
    else if (!strcmp(l, "ping-mark")) {
        pthread_mutex_lock(&pm);
        unsigned want = pw;
        pthread_mutex_unlock(&pm);
        printf("PEER ping-mark want=%u\n", want);
        r = 0;
    }
    printf("PEER ctl '%s' -> %d\n", l, r);
}
static void *ctl_thread(void *u)
{
    char b[256];
    (void)u;
    mkfifo("/tmp/peer.ctl", 0600);
    /* Opened read-write: the FIFO always has a writer (this one), so the reader never sees EOF and never closes
     * between two gate writes. Reopening at each EOF let a gate write that opened just before the close fail with
     * EPIPE (seen once with the recovery chain's frequent `blm-state` polls). */
    for (;;) {
        int fd = open("/tmp/peer.ctl", O_RDWR);
        FILE *f = fd >= 0 ? fdopen(fd, "r") : 0;
        if (!f) { if (fd >= 0) close(fd); sleep(1); continue; }
        while (fgets(b, sizeof b, f)) {
            b[strcspn(b, "\n")] = 0;
            command(b);
        }
        fclose(f);
    }
    return 0;
}
#include <signal.h>
#include <ucontext.h>
static void where(const char *what, unsigned long a)
{
    Dl_info i;
    if (dladdr((void *)a, &i) && i.dli_fname)
        printf("PEER crash %s=%#lx %s+%#lx (%s)\n", what, a, i.dli_fname, a - (unsigned long)i.dli_fbase,
               i.dli_sname ? i.dli_sname : "?");
    else
        printf("PEER crash %s=%#lx\n", what, a);
}
static void on_segv(int sig, siginfo_t *si, void *uc)
{
    ucontext_t *u = uc;
    printf("PEER crash signal %d addr=%p\n", sig, si->si_addr);
    where("pc", u->uc_mcontext.arm_pc);
    where("lr", u->uc_mcontext.arm_lr);
    fflush(stdout);
    signal(sig, SIG_DFL);
    raise(sig);
}
/* Under PRoot the process's exit status is no evidence (it reports 0 for a guest killed by a signal once
 * any thread has exited), so every exit()/_exit() call through a PLT is recorded with its caller. */
static int peers_on;
static void (*real_exit)(int), (*real__exit)(int); /* resolved at load: no dlsym on a corrupted heap */
static void exit_record(const char *fn, int status, void *from)
{
    if (!peers_on) return;
    Dl_info i;
    if (dladdr(from, &i) && i.dli_fname)
        printf("PEER %s(%d) from %s+%#lx (%s)\n", fn, status, i.dli_fname,
               (unsigned long)from - (unsigned long)i.dli_fbase, i.dli_sname ? i.dli_sname : "?");
    else
        printf("PEER %s(%d) from %p\n", fn, status, from);
    fflush(stdout);
}
EXPORT void exit(int status)
{
    exit_record("exit", status, __builtin_return_address(0));
    real_exit(status);
    __builtin_unreachable();
}
EXPORT void _exit(int status)
{
    exit_record("_exit", status, __builtin_return_address(0));
    real__exit(status);
    __builtin_unreachable();
}
__attribute__((constructor)) static void peer_init(void)
{
    real_exit = (void (*)(int))dlsym(RTLD_NEXT, "exit");
    real__exit = (void (*)(int))dlsym(RTLD_NEXT, "_exit");
    pthread_t t;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO;
    if (getenv("WAA_PEERS")) { sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGABRT, &sa, 0);
        int more[] = {SIGPIPE, SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGFPE, SIGTRAP, SIGSYS, SIGUSR1, SIGUSR2,
                      SIGALRM, SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF};
        for (unsigned i = 0; i < sizeof more / sizeof *more; i++) sigaction(more[i], &sa, 0); }
#ifdef WAA_BLOCKTRACE
    const char *ol = getenv("WAA_PEER_ONLOG"); /* experiments: "<pattern>|<command>" armed from the start */
    if (ol && strchr(ol, '|')) {
        snprintf(onlog_pat[0], sizeof onlog_pat[0], "%.*s", (int)(strchr(ol, '|') - ol), ol);
        snprintf(onlog_cmd[0], sizeof onlog_cmd[0], "%s", strchr(ol, '|') + 1);
        onlog_seq[0] = ++onlog_next;
    }
#endif
    const char *seed = getenv("WAA_SETTINGS_SEED");
    if (seed) snprintf(serial_aa, sizeof serial_aa, "%s", seed);
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!getenv("WAA_PEERS")) return; /* only the BLM host process runs peers */
    peers_on = 1;
    pthread_create(&t, 0, peer_thread, 0);
    pthread_create(&t, 0, ctl_thread, 0);
    pthread_create(&t, 0, watchdog, 0);
}
