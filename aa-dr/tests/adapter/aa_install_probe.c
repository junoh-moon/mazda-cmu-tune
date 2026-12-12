/* Offline probe for tests/adapter/run_aa_install_probe.sh: loads the real AA BLM the way
 * sm_svclauncher does (dlopen RTLD_NOW) so the preloaded product's dlopen interposer and installer
 * run, then lingers so the worker thread can write the boot row. Linked against the same stock
 * libraries as the launcher so the BLM's undefined symbols resolve as they do on the CMU.
 *
 * Arguments: BLM offsets (hex); the word found in memory at each is printed as "WORD offset word"
 * (the FM hold words, validation/FM_HOLD_2026-12-12.md).
 * MX5DR_PROBE_FM_FAIL=write|restore: the kernel's refusal of a permission change of the BLM page that
 * holds the FM hold routines (offset 0xa7000), write = the change to read+write, restore = every
 * change back to read+execute. The product reaches mprotect through its PLT, so the definition in
 * this executable (linked -rdynamic) is the one it calls. No other BLM page is refused. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
static const char *fm_fail;
int mprotect(void *p, size_t n, int prot) {
    Dl_info info;
    if (fm_fail && dladdr(p, &info) && info.dli_fname && strstr(info.dli_fname, "/blmjciaapa.so") &&
        (uintptr_t)p - (uintptr_t)info.dli_fbase == 0xa7000 &&
        !strcmp(fm_fail, prot & PROT_EXEC ? "restore" : "write")) {
        printf("probe refused mprotect of BLM page a7000 prot=%d\n", prot);
        fflush(stdout);
        errno = EACCES;
        return -1;
    }
    return syscall(SYS_mprotect, p, n, prot);
}
int main(int argc, char **argv) {
    fm_fail = getenv("MX5DR_PROBE_FM_FAIL");
    void *h = dlopen("/jci/aapa/blmjciaapa.so", RTLD_NOW);
    printf("probe dlopen=%s\n", h ? "ok" : dlerror());
    Dl_info blm;
    void *entry = h ? dlsym(h, "GetServiceInterfaces") : 0;
    if (entry && dladdr(entry, &blm))
        for (int i = 1; i < argc; i++) {
            unsigned long offset = strtoul(argv[i], 0, 16);
            printf("WORD %lx %08x\n", offset, *(const uint32_t *)((uintptr_t)blm.dli_fbase + offset));
        }
    fflush(stdout);
    sleep(5);
    return h ? 0 : 3;
}
