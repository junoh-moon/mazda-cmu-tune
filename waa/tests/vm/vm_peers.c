/* VM-only client-side stand-ins for the three jciAAPA peers whose answers come from CMU hardware the VM
 * lacks. Preloaded into jciAAPA AFTER the shim (sm.conf LD_PRELOAD "shim:vm_peers"). Everything else
 * jciAAPA talks to (settings, time, LDS, audio manager, devicemanager, CDRP, BCA, RM, aap_service) is
 * the real service in the VM.
 *   - USBMGR hub scheme: the real jciUSBMGR answers scheme 0 / result 1 without the CMU USB hub, and
 *     jciAAPA then never creates its AAP session. Answer as a car does (scheme 4, ok); empty device list.
 *   - UPDATEA version and BLMSYSTEM factory-reset number: those two services are stubbed in the VM
 *     (eMMC / VIP power moding), so their client calls get the answers waa/tests/blm/peer_stubs.c gives.
 * Copied from waa/tests/blm/peer_stubs.c (same answers, same async delivery from a peer thread). */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
static long now_ms(void)
{
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}
struct job { long due; int kind; void *fn; uintptr_t a[4]; char s[64]; };
static struct job q[16];
static int qn;
static pthread_mutex_t qm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qc = PTHREAD_COND_INITIALIZER;
static pthread_once_t once = PTHREAD_ONCE_INIT;
enum { K_P_U, K_P_U_U_P, K_P_P_P_U_P, K_P_I_P, K_P_U_S_U };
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
        case K_P_U: ((void (*)(void *, uint32_t))j.fn)((void *)j.a[0], (uint32_t)j.a[1]); break;
        case K_P_U_U_P: ((void (*)(void *, uint32_t, uint32_t, void *))j.fn)((void *)j.a[0], (uint32_t)j.a[1], (uint32_t)j.a[2], (void *)j.a[3]); break;
        case K_P_P_P_U_P: ((void (*)(void *, void *, void *, uint32_t, void *))j.fn)((void *)j.a[0], zero, zero, (uint32_t)j.a[1], (void *)j.a[2]); break;
        case K_P_I_P: ((void (*)(void *, int, void *))j.fn)((void *)j.a[0], (int)j.a[1], (void *)j.a[2]); break;
        case K_P_U_S_U: ((void (*)(void *, uint32_t, const char *, uint32_t))j.fn)((void *)j.a[0], (uint32_t)j.a[1], j.s, (uint32_t)j.a[2]); break;
        }
    }
    return 0;
}
static void start(void)
{
    pthread_t t;
    pthread_create(&t, 0, peer_thread, 0);
}
static void later(int kind, void *fn, uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3, const char *s)
{
    pthread_once(&once, start);
    pthread_mutex_lock(&qm);
    if (qn < 16) {
        struct job *j = &q[qn++];
        j->due = now_ms() + 50;
        j->kind = kind; j->fn = fn;
        j->a[0] = a0; j->a[1] = a1; j->a[2] = a2; j->a[3] = a3;
        snprintf(j->s, sizeof j->s, "%s", s ? s : "");
    }
    pthread_cond_signal(&qc);
    pthread_mutex_unlock(&qm);
}
EXPORT int USBMGR_USBGetHubScheme(void *conn, void *cb, void *user)
{
    later(K_P_U_U_P, cb, (uintptr_t)conn, 4, 1, (uintptr_t)user, 0);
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
static void *upd_cfg[14];
EXPORT int UPDATEA_SYS_Connect(void **cfg, void **conn_out)
{
    static int conn;
    memcpy(upd_cfg, cfg, sizeof upd_cfg);
    if (conn_out) *conn_out = &conn;
    later(K_P_U, cfg[0], (uintptr_t)&conn, 100, 0, 0, 0);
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
