/* The daemon's reader of the hands-free voice link (daemon/calllink.c) beside the stock ARM Bluetooth stack.
   Cross-built and run under qemu-arm on the stock root (tests/daemon/run_arm.sh): the fixture loads the
   stock /jci/lib/libbluego.so itself, stands in for the stack's operating-system, log and radio edges
   (the functions below, found first because the fixture is linked -rdynamic), seeds one established ACL
   link, and hands synthetic HCI events to the stock handlers: a connection request, its completion, a
   changed link, role and mode changes, a disconnection, then a plain SCO link. Every field carries a value
   of its own, so a row proves where the stack keeps it.
   After each event the fixture copies what the stack now holds (the voice-link slot and the seven ACL
   entries, at their own addresses) into <work>/proc/<pid>/mem beside a copy of its real maps; the reader
   runs on that tree through WAA_PROC (user-mode qemu gives no /proc/<pid>/mem of the guest's addresses).
   The library file is the stock one and the hash is computed for real: the pin in calllink.c is checked here.
   Usage: calllink_stack <work directory>   (LD_LIBRARY_PATH names the stock library directories) */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int passed, failed;
#define CHECK(name, cond) do { if (cond) { passed++; printf("ok   %s\n", name); } \
    else { failed++; printf("FAIL %s (line %d)\n", name, __LINE__); } } while (0)

/* ---- the daemon's services calllink.c uses */
static char rows[32][400];
static int nrows;
int note(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (nrows < 32)
        vsnprintf(rows[nrows++], sizeof rows[0], fmt, ap);
    va_end(ap);
    return 1;
}
const char *setting(const char *name, const char *fallback)
{
    const char *v = getenv(name);
    return v && *v ? v : fallback;
}
static int64_t now_ms = 100000;
int64_t wpp_now_ms(void) { return now_ms; }
void close_inherited(int keep) { (void)keep; }

/* ---- the stack's edges: no lock, no log, no listeners, no radio */
void OS_LockStack(void) {}
void OS_UnlockStack(void) {}
int CMGR_InitTypes(void) { return 0; }
int ME_RegisterGlobalHandler(void *handler) { (void)handler; return 0; }
int ME_SetEventMask(void *handler, unsigned mask) { (void)handler; (void)mask; return 0; }
int ME_SetConnectionRole(unsigned role) { (void)role; return 0; }
int XLOG_Test(void *zone, unsigned level) { (void)zone; (void)level; return 0; }
void BGLOG_Log() {}
void MeReportResults(unsigned mask) { (void)mask; }
void MeCallLinkHandlers(void *device) { (void)device; }
int MeSendHciCommand(unsigned opcode, unsigned length) { (void)opcode; (void)length; return 2; }
int HCI_RequestToSend(void *connection) { (void)connection; return 0; }
void EvmStartTimer(void *timer, unsigned ms) { (void)timer; (void)ms; }
void EvmCancelTimer(void *timer) { (void)timer; }
static void quiet_callback(void *event) { (void)event; }
static struct { void *next, *previous; void (*callback)(void *); unsigned spare[16]; } quiet = {0, 0, quiet_callback, {0}};

enum { SLOT = 0x274, ACL = 0x2ec, ACL_SIZE = 0x230 };
static unsigned char *bt, *base;
static char mem[400];
static void *sym(void *handle, const char *name)
{
    void *p = dlsym(handle, name);
    if (!p) {
        printf("FAIL symbol %s: %s\n", name, dlerror());
        exit(2);
    }
    return p;
}
static void put(int fd, const unsigned char *from, size_t n)
{
    if (pwrite64(fd, from, n, (off64_t)(uintptr_t)from) != (ssize_t)n)
        abort();
}
/* What another process would read at these addresses now. */
static void publish(void)
{
    int fd = open(mem, O_WRONLY | O_CREAT | O_LARGEFILE, 0600);
    if (fd < 0)
        abort();
    put(fd, base, 4);
    put(fd, bt + SLOT, ACL - SLOT);
    put(fd, bt + ACL, 7 * ACL_SIZE);
    close(fd);
}
static void look(void)
{
    publish();
    for (int i = 0; i < 2; i++) {
        now_ms += 1000;
        calllink_tick(getpid(), 1);
    }
}
static const char *last(void) { return nrows ? rows[nrows - 1] : ""; }

int main(int argc, char **argv)
{
    char path[400], line[1024];
    if (argc != 2)
        return 2;
    void *stack = dlopen("libbluego.so", RTLD_LAZY | RTLD_GLOBAL);
    if (!stack) {
        printf("FAIL %s\n", dlerror());
        return 2;
    }
    bt = sym(stack, "bt");
    unsigned char *manager = sym(stack, "cmgrContext");
    void (*manager_init)(void) = sym(stack, "CMGR_Init");
    unsigned (*accept_mode)(void) = sym(stack, "CMGR_GetAudioDefaultParms");
    int (*request)(unsigned, void *) = sym(stack, "ScoHandleLinkConnectReq");
    void (*accept_status)(unsigned, void *) = sym(stack, "ScoHandleLinkAcceptOp");
    void (*complete)(unsigned, void *) = sym(stack, "ScoHandleConnectComplete");
    void (*changed)(unsigned, void *) = sym(stack, "ScoHandleConnChanged");
    void (*disconnected)(unsigned, void *) = sym(stack, "ScoHandleDisconnectComplete");
    void (*role_changed)(unsigned, void *) = sym(stack, "MeHandleRoleChange");
    void (*mode_changed)(unsigned, void *) = sym(stack, "MeHandleModeChange");
    Dl_info info;
    if (!dladdr(bt, &info))
        return 2;
    base = info.dli_fbase;

    /* the tree the reader sees: this process's own maps, and its memory as published */
    snprintf(path, sizeof path, "%s/proc", argv[1]);
    mkdir(path, 0700);
    setenv("WAA_PROC", path, 1);
    snprintf(path, sizeof path, "%s/proc/%ld", argv[1], (long)getpid());
    mkdir(path, 0700);
    snprintf(mem, sizeof mem, "%s/mem", path);
    snprintf(path, sizeof path, "%s/proc/%ld/maps", argv[1], (long)getpid());
    FILE *in = fopen("/proc/self/maps", "r"), *out = fopen(path, "w");
    if (!in || !out)
        return 2;
    while (fgets(line, sizeof line, in))
        fputs(line, out);
    fclose(in);
    if (fclose(out))
        return 2;

    /* a controller with 2-EV3 (version and feature bytes as the stack caches them), the stock accept
       defaults, one established ACL link in entry 0 with the manager's own listener, empty queues */
    const unsigned char peer[6] = {0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6};
    manager_init();
    bt[0x452e] = 5;
    bt[0x4539] = 0x28;
    bt[0x453b] = 0x80;
    bt[0x453d] = 0x20;
    CHECK("the stock accept mode for a 2-EV3 controller", accept_mode() == 5);
    unsigned char *acl = bt + ACL;
    memcpy(acl + 0x13, peer, 6);
    acl[0x24] = 7;
    acl[0x26] = 3;
    *(void **)(manager + 0x24) = *(void **)(manager + 8);
    *(void **)(acl + 0xb0) = manager + 0x1c;
    for (unsigned q = 8; q <= 0x20; q += 8) {
        *(void **)(bt + q) = bt + q;
        *(void **)(bt + q + 4) = bt + q;
    }
    bt[0x271] = 1;

    /* the library's hash is computed by a helper process: look until the reader has an answer */
    for (int i = 0; i < 600 && !nrows; i++) {
        look();
        if (!nrows)
            usleep(50000);
    }
    CHECK("idle stack, the stock library accepted by its pinned hash", nrows == 1 && !strcmp(last(), "call_link st=0"));

    /* an incoming eSCO request: address, device class c1 c2 c3, link type 2 */
    unsigned char ask[10] = {0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xc1, 0xc2, 0xc3, 2};
    CHECK("the stock stack takes the request", request(sizeof ask, ask) == 1);
    look();
    CHECK("a pending request is the state alone", nrows == 2 && !strcmp(last(), "call_link st=2"));
    bt[0x31] = 0;
    accept_status(3, NULL);
    /* Synchronous Connection Complete: status, handle, address, type 2, interval 12, window 2,
       receive length 0x1234, transmit length 0x5678, air mode 2 */
    unsigned char done[17] = {0, 0x41, 0x01, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 2, 12, 2, 0x34, 0x12, 0x78, 0x56, 2};
    complete(sizeof done, done);
    look();
    CHECK("completion: interval and window of the event, the car's accept values",
          nrows == 3 && !strcmp(last(), "call_link st=3 lt=2 ti=12 w=2 lat=12 eff=2 pk=038d role=0 mode=0"));
    CHECK("completion leaves the request's bytes after the window (lengths and air mode are not kept)",
          !memcmp(bt + SLOT + 0x6a, "\xa6\xc1\xc2\xc3", 4));
    /* Synchronous Connection Changed: status, handle, interval 12, window 4, receive 60, transmit 30 */
    unsigned char change[9] = {0, 0x41, 0x01, 12, 4, 60, 0, 30, 0};
    changed(sizeof change, change);
    look();
    CHECK("changed: the new window", nrows == 4 &&
          !strcmp(last(), "call_link st=3 lt=2 ti=12 w=4 lat=12 eff=2 pk=038d role=0 mode=0"));
    CHECK("changed stores interval, window, receive and transmit length in this order",
          bt[SLOT + 0x68] == 12 && bt[SLOT + 0x69] == 4 && bt[SLOT + 0x6a] == 60 && bt[SLOT + 0x6b] == 0 &&
          bt[SLOT + 0x6c] == 30 && bt[SLOT + 0x6d] == 0);
    /* Role Change: status, address, role 1 */
    unsigned char role[8] = {0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 1};
    role_changed(sizeof role, role);
    look();
    CHECK("role change: the entry's role", nrows == 5 &&
          !strcmp(last(), "call_link st=3 lt=2 ti=12 w=4 lat=12 eff=2 pk=038d role=1 mode=0"));
    /* Mode Change: status, ACL handle 7, mode 2 (sniff), interval */
    unsigned char mode[6] = {0, 7, 0, 2, 0, 3};
    mode_changed(sizeof mode, mode);
    look();
    CHECK("mode change: the entry's mode", nrows == 6 &&
          !strcmp(last(), "call_link st=3 lt=2 ti=12 w=4 lat=12 eff=2 pk=038d role=1 mode=2"));
    /* Disconnection Complete of the voice handle: status, handle, reason (our listener takes the report) */
    void *listener = *(void **)(acl + 0xb0);
    *(void **)(acl + 0xb0) = &quiet;
    unsigned char gone[4] = {0, 0x41, 0x01, 0x13};
    disconnected(sizeof gone, gone);
    look();
    CHECK("disconnection: the slot is free", nrows == 7 && !strcmp(last(), "call_link st=0"));
    *(void **)(acl + 0xb0) = listener;
    /* a plain SCO request and the older Connection Complete: status, handle, address, type 0, encryption 1 */
    ask[9] = 0;
    CHECK("the stock stack takes the plain request", request(sizeof ask, ask) == 1);
    bt[0x31] = 0;
    accept_status(3, NULL);
    unsigned char plain[11] = {0, 0x42, 0x01, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0, 1};
    complete(sizeof plain, plain);
    look();
    CHECK("plain SCO: no interval and window (the stack stores other event bytes there)", nrows == 8 &&
          !strcmp(last(), "call_link st=3 lt=0 lat=7 eff=0 pk=03c5 role=1 mode=2") && bt[SLOT + 0x68] == 1);
    for (int i = 0; i < nrows; i++)
        printf("     row %d: %s\n", i, rows[i]);
    printf("%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
