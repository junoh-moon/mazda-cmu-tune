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

int __real_socket(int, int, int);
int __wrap_socket(int family, int type, int protocol)
{
    if (family == AF_INET && protocol == IPPROTO_RAW)
        return __real_socket(family, SOCK_DGRAM, 0);
    return __real_socket(family, type, protocol);
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    (void)fd;
    if (request != SIOCGIFADDR && request != SIOCGIFNETMASK)
        return -1;
    va_list args;
    va_start(args, request);
    struct ifreq *r = va_arg(args, struct ifreq *);
    va_end(args);
    ((struct sockaddr_in *)&r->ifr_addr)->sin_addr.s_addr =
        inet_addr(request == SIOCGIFADDR ? "192.168.53.1" : "255.255.255.0");
    return 0;
}

int __wrap_getsockopt(int fd, int level, int opt, void *out, socklen_t *len)
{
    (void)fd;
    (void)len;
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

FILE *__real_fopen(const char *, const char *);
FILE *__wrap_fopen(const char *path, const char *mode)
{
    return __real_fopen(!strcmp(path, "/proc/net/udp") ? "udp" : path, mode);
}

DBusConnection *bus_open(const char *address)
{
    (void)address;
    return (DBusConnection *)1;
}
void bus_close(DBusConnection *c)
{
    (void)c;
}
DBusMessage *bus_call(DBusConnection *c, DBusMessage *m)
{
    (void)c;
    if (!dbus_message_is_method_call(m, "com.jci.blm_nms", "WIFI_GetMode"))
        abort();
    dbus_message_unref(m);
    if (!access("unknown", F_OK))
        return NULL;
    DBusMessage *r = dbus_message_new(DBUS_MESSAGE_TYPE_METHOD_RETURN);
    dbus_message_set_sender(r, access("new-owner", F_OK) ? ":1.22" : ":1.8");
    dbus_int32_t zero = 0;
    dbus_message_append_args(r, DBUS_TYPE_INT32, &zero, DBUS_TYPE_INT32, &zero, DBUS_TYPE_INVALID);
    return r;
}
int ap_status(char ip[16], char mac[18], unsigned *freq)
{
    strcpy(ip, "192.168.53.1");
    strcpy(mac, "02:10:20:30:40:50");
    *freq = 2437;
    return 0;
}
int main(int argc, char **argv)
{
    return ap_guard(argc, argv);
}
