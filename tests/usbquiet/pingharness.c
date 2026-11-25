/* pingharness: runs the REAL ping/recovery path of a svcjciusbmgr.so copy (NA 74.00.324A) under qemu-user
 * on a hand-built device tree (item usbquiet, tests/usbquiet_test.py; written for the usb study of
 * 2026-11-25, private/research/cmutune-improve-20261125/usb/fable). The library is read from the stock
 * root at test time; nothing of it is in this file.
 *
 * Built with -DREAL_LOGGER the program leaves COMMON_Log_Acceptable/COMMON_Log_Write to the stock
 * libjcicommon.so and takes only its syslog() calls (the car's syslog-ng reads that socket): the stop
 * line as the real logger renders it.
 *
 * Real code that runs (addresses = file offsets of the pinned stock library):
 *   CUsbMgrUSBDevice::Ping 0x9149c, CUsbMgrUSBDevices::Ping 0xb3808, CUsbMgrUSBLogicalDeviceHubRoot::Ping 0x9ea44 /
 *   PingStop 0x9ef54 (through the real vtable 0x112e60), _RecoveryData::* , Hub::initRecoveryData 0x9ba7c,
 *   CUsbMgrUSBDeviceEventHandlerDefault::OnDeviceRecover 0xc0664, CUsbMgrConnHlthManager ctor 0xcd13c,
 *   SetRecoveryMode 0xcf1a4, AddRecoveryCycle 0xcd7b8, DoRecoveryCycle 0xcdf5c, the UBind strategy 0xd8460.. .
 * Scaffolding (same for every library copy): the device objects (layouts read from the getters), the
 *   root logical device and the child logical devices (fake vtables), OnErrorStatusNotify/OnNormalStatusNotify
 *   (recorded, not executed: they need the D-Bus side), and three entry stubs written into the mapped image:
 *   CUsbMgrUSBDevice::ToStringShort 0x90c74, GetPortString 0xd9610, operator== 0x8bb74 (they read libudev objects),
 *   Singleton<CUsbMgrProc>::GetInstance 0x6d0ac (returns the zeroed manager; the real GetUsbManager 0x6bed8 runs).
 *   COMMON_Log_Acceptable/COMMON_Log_Write, system and __xstat are this program's (logged, nothing is executed).
 *
 * usage: pingharness <lib> <scheme> <script>
 *   script: one character per ping-manager iteration (DoRecoveryCycle if mode 2, then Ping of the whole tree):
 *     u  bus 2 has no device          h  bus 2 has a hub (type 8, Flex2)     d  bus 2 has a non-hub device (type 0x10)
 *     U/H/D the same for bus 1 (sticky, default H: the Flex hub is there)    s  PingStop (ACC off) instead of Ping
 *     r/R recovery mode off/on (USBSetRcvrMode)                              g/G debug file absent/present
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef uint32_t u32;
static uintptr_t base;
#define FN(off) ((void *)(base + (off)))

/* ---- what the library calls in us ---- */
static int dbgfile;
static char evbuf[8192];
static void ev(const char *fmt, ...) { va_list ap; size_t n = strlen(evbuf); va_start(ap, fmt); vsnprintf(evbuf + n, sizeof evbuf - n, fmt, ap); va_end(ap); }
#ifndef REAL_LOGGER
int COMMON_Log_Acceptable(int level) { (void)level; return 1; }
void COMMON_Log_Write(int level, int mask, const char *tag, const char *file, const char *func, int line, const char *fmt, ...) {
    char b[1024]; va_list ap; (void)mask; (void)tag; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    const char *f = strrchr(file, '/'); ev(" | L%d %s:%d %s: %s", level, f ? f + 1 : file, line, func, b);
}
#else
void openlog(const char *ident, int opt, int fac) { (void)ident; (void)opt; (void)fac; }
void vsyslog(int pri, const char *fmt, va_list ap) { char b[1024]; vsnprintf(b, sizeof b, fmt, ap); ev(" | SYSLOG<%d> %s", pri, b); }
void syslog(int pri, const char *fmt, ...) { va_list ap; va_start(ap, fmt); vsyslog(pri, fmt, ap); va_end(ap); }
void __syslog_chk(int pri, int flag, const char *fmt, ...) { va_list ap; (void)flag; va_start(ap, fmt); vsyslog(pri, fmt, ap); va_end(ap); }
#endif
int system(const char *cmd) { ev(" | SYSTEM %s", cmd); return 0; }
int __xstat(int ver, const char *path, struct stat *st) {
    (void)ver; if (strcmp(path, "/tmp/usbmgr.debug") == 0) { if (dbgfile) { memset(st, 0, sizeof *st); return 0; } return -1; }
    return -1;
}

/* ---- object mirrors (32-bit ARM) ---- */
typedef struct { void *p, *pi; } SP;                              /* std::shared_ptr, no control block */
typedef struct Node { struct Node *next, *prev; SP val; } Node;   /* std::list node */
typedef struct { u32 pad[2]; Node *next, *prev; } Devices;        /* CUsbMgrUSBDevices: list at +8 */
typedef struct Dev {                                              /* CUsbMgrUSBDevice */
    u32 w0; void *handler; struct Dev *parent; SP devices; SP *lbeg, *lend, *leos; u32 active; u32 zombie; u32 state; u32 more[8];
    /* ours, behind the real fields */
    const char *name; const char *port; Devices kids; SP ldevsp; Node node;
} Dev;
typedef struct { void **vptr; unsigned char b[0x200]; } LDev;      /* logical device; b[] starts at +4 */

static const char *cur_name(Dev *d) { return d->name; }
static const char *stub_ToStringShort(Dev *d) { return cur_name(d); }
static const char *stub_GetPortString(Dev *d) { return d->port; }
static int stub_DevEq(Dev *a, Dev *b) { return a == b; }
static u32 usbmgr[0x1000];
static void *stub_GetInstance(void) { return (char *)usbmgr - 4; }   /* the real GetUsbManager adds 4 */

static int scheme;
static int root_GetScheme(void *l) { (void)l; return scheme; }
static int kid_GetType(void *l) { return *(int *)((char *)l + 0x100); }
static void nop_Ping(void *l, int *res) { (void)l; (void)res; }
static void *fake_ldev_vt[64];

/* device event handler: slot 0x38 is the REAL OnDeviceRecover; error/normal status are recorded */
static struct { void **vptr; void *usbmgr; } handler;
static void *handler_vt[32];
static int h_err(void *h, Dev *d) { (void)h; ev(" | ErrorStatusNotify(%s)", d->port); return 1; }
static int h_norm(void *h, Dev *d) { (void)h; ev(" | NormalStatusNotify(%s)", d->port); return 1; }
static int h_notify(void *h, Dev *d) { (void)h; ev(" | DeviceNotify(%s)", d->port); return 1; }
static int (*real_OnDeviceRecover)(void *, Dev *);
static int h_recover(void *h, Dev *d) { ev(" | OnDeviceRecover(%s)", d->port); return real_OnDeviceRecover(h, d); }

static void list_init(Devices *k) { k->next = k->prev = (Node *)&k->next; }
static void list_add(Devices *k, Node *n) { Node *h = (Node *)&k->next; n->next = h; n->prev = h->prev; h->prev->next = n; h->prev = n; }
static void list_del(Node *n) { n->prev->next = n->next; n->next->prev = n->prev; }

static LDev *mk_ldev(void **vt, Dev *d, int bus) {
    LDev *l = calloc(1, sizeof *l); l->vptr = vt; ((unsigned char *)l)[4 + 0x11] = bus; *(Dev **)((char *)l + 0x6c) = d; return l;
}
static Dev *mk_dev(const char *name, const char *port, Dev *parent, LDev *l) {
    Dev *d = calloc(1, sizeof *d); d->handler = &handler; d->parent = parent; list_init(&d->kids);
    d->devices.p = &d->kids; d->ldevsp.p = l; d->lbeg = &d->ldevsp; d->lend = d->leos = &d->ldevsp + 1;
    d->name = name; d->port = port; d->node.val.p = d; if (l) *(Dev **)((char *)l + 0x6c) = d;
    if (parent) list_add(&parent->kids, &d->node);
    return d;
}
/* a root hub's logical device: the REAL vtable and the recovery data built as the Hub ctor does (0x9b8b8..0x9b90c) */
static LDev *mk_hubroot(int bus) {
    LDev *l = mk_ldev((void **)FN(0x112e60 + 8), 0, bus);
    ((void (*)(void *, int))FN(0x9f658))((char *)l + 0x7c, 5); *(int *)((char *)l + 0x8c) = -1; ((char *)l)[0x90] = 0;
    ((void (*)(void *, int))FN(0x9f658))((char *)l + 0x94, 3); *(int *)((char *)l + 0xa4) = -1;
    ((void (*)(void *, unsigned))FN(0x9ba7c))(l, 5);
    return l;
}
static unsigned vsize(LDev *l, int off) { u32 *v = (u32 *)((char *)l + off); return (v[1] - v[0]) / 4; }

static void stub_at(u32 off, void *fn) {      /* ldr pc,[pc,#-4] ; .word fn */
    u32 *p = FN(off); uintptr_t pg = (uintptr_t)p & ~4095u;
    if (mprotect((void *)pg, 8192, PROT_READ | PROT_WRITE | PROT_EXEC)) { perror("mprotect"); exit(3); }
    p[0] = 0xe51ff004; p[1] = (u32)(uintptr_t)fn; __builtin___clear_cache((char *)p, (char *)(p + 2));
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: pingharness <lib> <scheme> <script>\n"); return 2; }
    scheme = atoi(argv[2]);
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 1; }
    struct link_map *lm = 0; dlinfo(h, RTLD_DI_LINKMAP, &lm); base = lm->l_addr;
    printf("lib=%s words: 9ec88=%08x 9ed88=%08x 9edf4=%08x fmt=\"%.24s...\"\n", strrchr(argv[1], '/') ? strrchr(argv[1], '/') + 1 : argv[1],
           *(u32 *)FN(0x9ec88), *(u32 *)FN(0x9ed88), *(u32 *)FN(0x9edf4), (char *)FN(0xf499c));
    stub_at(0x90c74, stub_ToStringShort); stub_at(0xd9610, stub_GetPortString); stub_at(0x8bb74, stub_DevEq);
    stub_at(0x6d0ac, stub_GetInstance);
    evbuf[0] = 0;

    /* the manager: a zeroed CUsbManager with the REAL health manager constructed at +0x1b8 */
    static struct { void **vptr; void *mgr; } ceh; static void *ceh_vt[16];
    void *chm = (char *)usbmgr + 0x1b8;
    ceh_vt[2] = ceh_vt[4] = 0;                                                   /* OnACCChange, OnRecovery: not called here */
    ceh_vt[3] = FN(0xd66a4); ceh_vt[5] = FN(0xd684c); ceh_vt[6] = FN(0xd6870); ceh_vt[7] = FN(0xd6894);  /* real, trivial */
    ceh.vptr = ceh_vt; ceh.mgr = chm;
    ((void (*)(void *, void *, void *))FN(0xcd13c))(chm, usbmgr, &ceh);
    ((void (*)(void *, int))FN(0xcf1a4))(chm, 1);                                 /* USBDTC's USBSetRcvrMode(1) */
    real_OnDeviceRecover = FN(0xc0664);
    handler_vt[0x38 / 4] = h_recover; handler_vt[0x44 / 4] = h_notify; handler_vt[0x50 / 4] = h_err; handler_vt[0x54 / 4] = h_norm;
    handler.vptr = handler_vt; handler.usbmgr = usbmgr;

    /* the tree: DeviceRoot -> usb2 (created first on the car), usb1 -> [hub or device] */
    for (int i = 0; i < 64; i++) fake_ldev_vt[i] = 0;
    fake_ldev_vt[0x10 / 4] = kid_GetType; fake_ldev_vt[0x1c / 4] = root_GetScheme; fake_ldev_vt[0x5c / 4] = nop_Ping;
    fake_ldev_vt[0x60 / 4] = nop_Ping; fake_ldev_vt[0x64 / 4] = nop_Ping;
    Dev *root = mk_dev("{DeviceRoot}", "root", 0, mk_ldev(fake_ldev_vt, 0, 0));
    LDev *l2 = mk_hubroot(2), *l1 = mk_hubroot(1);
    Dev *usb2 = mk_dev("{DeviceHubRoot} <0x02000001 <Freescale On-Chip EHCI Host Controller>>", "usb2", root, l2);
    Dev *usb1 = mk_dev("{DeviceHubRoot} <0x01000001 <Freescale On-Chip EHCI Host Controller>>", "usb1", root, l1);
    LDev *k1l = mk_ldev(fake_ldev_vt, 0, 1), *k2l = mk_ldev(fake_ldev_vt, 0, 2);
    Dev *k1 = mk_dev("{DeviceHubFlex2} <0x01010103 <>>", "1-1", 0, k1l), *k2 = mk_dev("{Device} <0x02010101 <>>", "2-1", 0, k2l);
    k1->parent = usb1; k2->parent = usb2;
    int in1 = 0, in2 = 0;
    void (*DevPing)(Dev *, int, int *) = FN(0x9149c);
    int (*DoRecoveryCycle)(void *) = FN(0xcdf5c);
    char c1 = 'H';
    printf("init%s\n", evbuf); evbuf[0] = 0;
    int tick = 0;
    for (const char *s = argv[3]; *s; s++) {
        char c = *s; int stop = 0;
        if (c == 'U' || c == 'H' || c == 'D') { c1 = c; continue; }
        if (c == 'r' || c == 'R') { ((void (*)(void *, int))FN(0xcf1a4))(chm, c == 'R'); continue; }
        if (c == 'g' || c == 'G') { dbgfile = c == 'G'; continue; }
        if (c == 's') stop = 1;
        /* bus 1 */
        if (in1) { list_del(&k1->node); in1 = 0; }
        if (c1 != 'U') { *(int *)((char *)k1l + 0x100) = c1 == 'H' ? 8 : 0x10; list_add(&usb1->kids, &k1->node); in1 = 1; }
        /* bus 2 */
        if (!stop) {
            if (in2) { list_del(&k2->node); in2 = 0; }
            if (c != 'u') { *(int *)((char *)k2l + 0x100) = c == 'h' ? 8 : 0x10; list_add(&usb2->kids, &k2->node); in2 = 1; }
        }
        int res[4] = { -1, 0, 0, 0 };
        if (*(u32 *)((char *)chm + 0xd0) & 2) { ev(" | DoRecoveryCycle"); DoRecoveryCycle(chm); }   /* run(): OnRecovery first */
        DevPing(root, stop ? 2 : 3, res);                                                           /* then the ping */
        printf("%3d %c%c res=%d usb2[C=%u B=%u st=%02x] usb1[C=%u B=%u st=%02x] mode=%x%s\n", ++tick, c1, c, res[0],
               vsize(l2, 0x7c), vsize(l2, 0x94), usb2->state, vsize(l1, 0x7c), vsize(l1, 0x94), usb1->state,
               *(u32 *)((char *)chm + 0xd0), evbuf);
        evbuf[0] = 0;
    }
    fflush(stdout);
    _exit(0);       /* no library destructors: the scaffolding objects are not complete enough for them */
}
