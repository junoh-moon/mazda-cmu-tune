/* Test only (ARM). Stands in for sm_svclauncher: loads the real jciAAPA BLM with RTLD_NOW (as the
 * launcher does, so preloaded products see the same load), reports which object each relevant
 * BLM GOT slot is bound to, checks idle pass-through, and in "run" mode starts the service through
 * its own GetServiceInterfaces table (ServiceInit, then ServiceRun on this thread).
 *   blm_host bind   -> L1 report, exit
 *   blm_host run    -> L1 report, then the service; ends when the gate kills the process group */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct slot { const char *name; uintptr_t off; };
/* JUMP_SLOT relocation addresses in blmjciaapa.so (sha256 10e7235b...3b71). */
static const struct slot slots[] = {
    {"eDevMgrRegisterProcess", 0xf87a8}, {"eDevMgrGetDeviceSettings", 0xf7bf0},
    {"aap_start_session", 0xf8acc}, {"aap_device_connection_status", 0xf7e4c},
    {"CDRP_SetDeviceSettings", 0xf8b40}, {"CDRP_ConnectedDeviceSignal_enable", 0xf8ba4},
    {"aap_create_session", 0xf8988}, {"aap_destroy_session", 0xf7f6c},
    {"aap_send_vehicle_data", 0xf88bc}, {"CDRP_SetConfirmationDialogResult", 0xf7ea4},
    {"RM_CONS_UnsubscribeFromEvent", 0xf8448}, {"SM_SVC_IsRunning", 0xf7e78},
    {"aap_send_key_input", 0xf7c6c},
};
/* Service entry points (local symbols) used only to identify the interface table entries. */
enum { SERVICE_INIT = 0x61834, SERVICE_RUN = 0x61a38, SERVICE_TERM = 0x61c88, PING_HANDLER = 0x61dbc };

static const char *owner(void *p, const char **sym)
{
    Dl_info i;
    if (!dladdr(p, &i) || !i.dli_fname) { *sym = "?"; return "?"; }
    *sym = i.dli_sname ? i.dli_sname : "?";
    const char *s = strrchr(i.dli_fname, '/');
    return s ? s + 1 : i.dli_fname;
}

static void *lib_sym(const char *lib, const char *name)
{
    void *h = dlopen(lib, RTLD_NOW | RTLD_NOLOAD);
    return h ? dlsym(h, name) : 0;
}

/* Idle pass-through: call through the BLM's slot and directly into the defining library with
 * identical arguments; both results must match. Only calls that do not need a live peer. */
static int passthrough(uintptr_t bias)
{
    int bad = 0;
#define SLOT(off) (*(void **)(bias + (off)))
    {
        typedef int (*fn)(uint32_t, uint32_t, uint32_t *);
        uint32_t a[70] = {1}, b[70] = {1};
        int via = ((fn)SLOT(0xf7bf0))(7, 0x1001, a);
        int direct = ((fn)lib_sym("libdevmgr_interface.so", "eDevMgrGetDeviceSettings"))(7, 0x1001, b);
        printf("PASS-THROUGH eDevMgrGetDeviceSettings via=%d direct=%d same_out=%d\n", via, direct, !memcmp(a, b, sizeof a));
        bad |= via != direct || memcmp(a, b, sizeof a);
        uint32_t c[70] = {1}, d[70] = {1};
        via = ((fn)SLOT(0xf7bf0))(7, 0x57414101, c); /* the fake handle while idle: must forward */
        direct = ((fn)lib_sym("libdevmgr_interface.so", "eDevMgrGetDeviceSettings"))(7, 0x57414101, d);
        printf("PASS-THROUGH eDevMgrGetDeviceSettings(fake handle, idle) via=%d direct=%d\n", via, direct);
        bad |= via != direct || memcmp(c, d, sizeof c);
    }
    {
        typedef int (*fn)(void **, void *);
        int via = ((fn)SLOT(0xf8acc))(0, 0), direct = ((fn)lib_sym("libaap_interface.so", "aap_start_session"))(0, 0);
        printf("PASS-THROUGH aap_start_session(NULL) via=%#x direct=%#x\n", via, direct);
        bad |= via != direct;
        via = ((fn)SLOT(0xf7e4c))(0, 0);
        direct = ((fn)lib_sym("libaap_interface.so", "aap_device_connection_status"))(0, 0);
        printf("PASS-THROUGH aap_device_connection_status(NULL) via=%#x direct=%#x\n", via, direct);
        bad |= via != direct;
    }
    {
        typedef int (*fn)(void *, uint32_t, const char *, uint32_t, void *, void *);
        int via = ((fn)SLOT(0xf8b40))(0, 4, "WAA-0123456789ab", 16, 0, 0);
        int direct = ((fn)lib_sym("libjcicdrp_client.so", "CDRP_SetDeviceSettings"))(0, 4, "WAA-0123456789ab", 16, 0, 0);
        printf("PASS-THROUGH CDRP_SetDeviceSettings(pseudo-looking serial, idle) via=%d direct=%d\n", via, direct);
        bad |= via != direct;
    }
    {
        /* identity: what the peer library receives from the slot vs from a direct call */
        typedef int (*fn)(void *, uint32_t, void *, void *);
        void *(*last)(void) = (void *(*)(void))lib_sym("libjcicdrp_client.so", "peer_cdrp_last_cb");
        ((fn)SLOT(0xf8ba4))(0, 1, (void *)passthrough, (void *)2);
        const char *sym, *who = owner(last(), &sym);
        printf("IDENTITY CDRP_ConnectedDeviceSignal_enable cb same=%d owner=%s\n", last() == (void *)passthrough, who);
        typedef int (*rf)(uint32_t *, uint32_t, void *, void *);
        void *tbl[3] = {(void *)passthrough, (void *)passthrough, (void *)passthrough};
        void *reg[4] = {0, 0, 0, tbl};
        uint32_t pa = 0;
        void **(*mirror)(void) = (void **(*)(void))lib_sym("libdevmgr_interface.so", "peer_devmgr_last_mirror");
        int r = ((rf)SLOT(0xf87a8))(&pa, 8, reg, (void *)3);
        void **got = mirror();
        who = owner(got ? got[0] : 0, &sym);
        printf("IDENTITY eDevMgrRegisterProcess(mask 8) r=%d enabled same=%d owner=%s\n", r,
               got && got[0] == (void *)passthrough, who);
    }
    {
        typedef int (*fn)(uint32_t *, uint32_t, void *, void *);
        uint32_t pa = 0, pb = 0;
        void *reg[4] = {0, 0, 0, 0};
        int via = ((fn)SLOT(0xf87a8))(&pa, 1, reg, (void *)1); /* device-ctl only: not the mirror table */
        int direct = ((fn)lib_sym("libdevmgr_interface.so", "eDevMgrRegisterProcess"))(&pb, 1, reg, (void *)1);
        printf("PASS-THROUGH eDevMgrRegisterProcess(mask 1) via=%d direct=%d proc %u/%u\n", via, direct, pa, pb);
        bad |= via != direct || pa != pb;
    }
    return bad;
}

int main(int argc, char **argv)
{
    int run = argc > 1 && !strcmp(argv[1], "run");
    setvbuf(stdout, NULL, _IOLBF, 0);
    void *h = dlopen("/jci/aapa/blmjciaapa.so", RTLD_NOW);
    if (!h) { printf("dlopen failed: %s\n", dlerror()); return 3; }
    void *(*gsi)(void) = (void *(*)(void))dlsym(h, "GetServiceInterfaces");
    Dl_info bi;
    if (!gsi || !dladdr((void *)gsi, &bi)) { printf("no GetServiceInterfaces\n"); return 3; }
    uintptr_t bias = (uintptr_t)bi.dli_fbase;
    printf("dlopen ok bias=%#lx\n", (unsigned long)bias);
    for (unsigned i = 0; i < sizeof slots / sizeof *slots; i++) {
        const char *sym, *file = owner(*(void **)(bias + slots[i].off), &sym);
        printf("SLOT %s %s %s\n", slots[i].name, file, sym);
    }
    if (!run) {
        /* The verifier saw /tmp/pin-good. Map the other inode, then put the verified
         * directory back before the hook. Neither regular file's ctime changes. */
        if (argc > 1 && !strcmp(argv[1], "bind-restored") &&
            (rename("/tmp/pin-live", "/tmp/pin-old") || rename("/tmp/pin-good", "/tmp/pin-live"))) return 5;
        int bad = passthrough(bias);
        printf("PASS-THROUGH %s\n", bad ? "MISMATCH" : "ok");
        sleep(argc > 2 ? atoi(argv[2]) : 0); /* let a product worker write its boot row */
        return bad ? 4 : 0;
    }
    /* GetServiceInterfaces returns a pointer to {char name[0x24]; init, run, term, ping, ...}. */
    void **table = *(void ***)gsi();
    int (*init)(void *) = 0, (*svc_run)(void *) = 0, (*term)(void *) = 0;
    for (int i = 0; i < 16; i++) {
        uintptr_t v = (uintptr_t)table[i];
        if (v == bias + SERVICE_INIT) init = (int (*)(void *))v;
        if (v == bias + SERVICE_RUN) svc_run = (int (*)(void *))v;
        if (v == bias + SERVICE_TERM) term = (int (*)(void *))v;
    }
    if (!init || !svc_run || !term) {
        printf("service table not recognised:");
        for (int i = 0; i < 16; i++) printf(" %#lx", (unsigned long)((uintptr_t)table[i] - bias));
        printf("\n");
        return 3;
    }
    static char ctx[256]; /* opaque sm_svc_ctx_s; only the SM_SVC_* peer stubs see it */
    printf("ServiceInit -> %d\n", init(ctx));
    printf("ServiceRun -> %d\n", svc_run(ctx)); /* returns once SM_SVC_IsRunning says stop */
    printf("ServiceTerm -> %d\n", term(ctx));    /* the BLM's real shutdown: UnInit, destroy */
    fflush(stdout);
    /* The session object is freed now. Stay alive while the shim's control thread keeps working
     * (the gate floods its FIFO), then leave like the launcher's process end: the BLM's own static
     * destructors disconnect D-Bus from the wrong thread ("Expect to see big crash"), stock. */
    sleep(3);
    printf("blm_host exit\n");
    fflush(stdout);
    _exit(0);
}
