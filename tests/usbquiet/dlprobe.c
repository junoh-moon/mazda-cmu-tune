/* dlprobe: loads a svcjciusbmgr.so copy as the service manager does (dlopen, every symbol bound now,
 * against the stock root's libraries under qemu-user) and finds its service entry GetServiceInterfaces.
 * No symbol of the library is replaced here (item usbquiet, tests/usbquiet_test.py).
 * usage: dlprobe <lib>   prints "loaded <entry offset>" and exits 0, or the loader's error and exits 1 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: dlprobe <lib>\n"); return 2; }
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
    if (!h) { printf("dlopen: %s\n", dlerror()); return 1; }
    void *entry = dlsym(h, "GetServiceInterfaces");
    struct link_map *lm = 0;
    if (!entry || dlinfo(h, RTLD_DI_LINKMAP, &lm) || !lm) { printf("no GetServiceInterfaces\n"); return 1; }
    printf("loaded %#lx\n", (unsigned long)((char *)entry - (char *)lm->l_addr));
    return 0;
}
