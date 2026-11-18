/* Offline kernel boundaries for the AP guard. The real Unix datagrams and the
 * guard's read-only filtering/counter handling run as the unprivileged tester. */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include <arpa/inet.h>
#include <limits.h>
#include <linux/if.h>
#include <linux/netfilter_ipv4/ip_tables.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef TEST_PRELOAD
#include <dlfcn.h>
/* Limit the substitutions to this product guard process. Its AP status
   subprocesses should inherit their normal host or guest loader settings. */
__attribute__((constructor)) static void private_fixture(void)
{
    unsetenv("LD_PRELOAD");
}
#define __wrap_socket socket
#define __wrap_getsockopt getsockopt
#define __wrap_ioctl ioctl
#define __wrap_fopen fopen
#define __real_socket ((int (*)(int, int, int))dlsym(RTLD_NEXT, "socket"))
#define __real_fopen ((FILE * (*)(const char *, const char *)) dlsym(RTLD_NEXT, "fopen"))
#else
int __real_socket(int, int, int);
FILE *__real_fopen(const char *, const char *);
#endif
int __wrap_socket(int family, int type, int protocol)
{
    if (family == AF_INET && protocol == IPPROTO_RAW)
        return __real_socket(family, SOCK_DGRAM, 0);
    return __real_socket(family, type, protocol);
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    (void)fd;
    va_list args;
    va_start(args, request);
    struct ifreq *r = va_arg(args, struct ifreq *);
    va_end(args);
    if (request != SIOCGIFADDR && request != SIOCGIFNETMASK) {
#ifdef TEST_PRELOAD
        int (*real)(int, unsigned long, ...) = dlsym(RTLD_NEXT, "ioctl");
        return real(fd, request, r);
#else
        return -1;
#endif
    }
    const char *assigned = getenv("WAA_FIXTURE_ADDR");
    if (assigned && access(assigned, F_OK))
        return -1;
    const char *ip = getenv("WAA_AP_IP");
    ((struct sockaddr_in *)&r->ifr_addr)->sin_addr.s_addr =
        inet_addr(request == SIOCGIFADDR ? (ip ? ip : "192.168.53.1") : "255.255.255.0");
    return 0;
}

int __wrap_getsockopt(int fd, int level, int opt, void *out, socklen_t *len)
{
#ifdef TEST_PRELOAD
    if (level != IPPROTO_IP || (opt != IPT_SO_GET_INFO && opt != IPT_SO_GET_ENTRIES)) {
        int (*real)(int, int, int, void *, socklen_t *) = dlsym(RTLD_NEXT, "getsockopt");
        return real(fd, level, opt, out, len);
    }
#else
    (void)fd;
    (void)len;
#endif
    static unsigned counter;
    if (level != IPPROTO_IP)
        return -1;
    if (opt == IPT_SO_GET_INFO) {
        ((struct ipt_getinfo *)out)->size = sizeof(struct ipt_entry);
    } else if (opt == IPT_SO_GET_ENTRIES) {
        struct ipt_entry *e = ((struct ipt_get_entries *)out)->entrytable;
        e->next_offset = sizeof *e;
        e->counters.pcnt = ++counter;
        if (!access("changed", F_OK))
            e->ip.proto = 6;
    } else
        return -1;
    return 0;
}

FILE *__wrap_fopen(const char *path, const char *mode)
{
    return __real_fopen(!strcmp(path, "/proc/net/udp") ? "udp" : path, mode);
}
