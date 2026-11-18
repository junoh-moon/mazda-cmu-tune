/* Long-lived AP helper mode. Sleep between native read-only checks. The shell
 * owns all mutations, with its normal journal and EXIT trap on every result. */
#define _GNU_SOURCE
#include "daemon.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <linux/if.h>
#include <linux/netfilter_ipv4/ip_tables.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int idle_owner(DBusConnection *bus, const char *owner)
{
    DBusMessage *m = dbus_message_new_method_call("com.jci.blm_nms", "/com/jci/blm_nms",
                                                  "com.jci.blm_nms", "WIFI_GetMode");
    if (!m)
        return -1;
    dbus_int32_t interface = 100, rc = -1, mode = -1;
    dbus_message_append_args(m, DBUS_TYPE_INT32, &interface, DBUS_TYPE_INVALID);
    DBusMessage *r = bus_call(bus, m);
    int result = -1; /* unknown until the BLM returns a definite answer */
    if (r && !dbus_message_has_sender(r, owner))
        result = 0;
    else if (r &&
             dbus_message_get_args(r, NULL, DBUS_TYPE_INT32, &rc, DBUS_TYPE_INT32, &mode,
                                   DBUS_TYPE_INVALID) &&
             rc == 0 && mode >= 0 && mode <= 2)
        result = mode == 0;
    if (r)
        dbus_message_unref(r);
    return result;
}

/* The shell checks both exact rules after this snapshot. Any later rule edit
 * releases the AP conservatively. Traffic counters must never trigger release. */
#define TABLE_CAP (64 * 1024)
static union {
    struct ipt_get_entries align;
    char bytes[sizeof(struct ipt_get_entries) + TABLE_CAP];
} table;
static size_t filter_snapshot(int fd)
{
    struct ipt_getinfo info;
    memset(&info, 0, sizeof info);
    strcpy(info.name, "filter");
    socklen_t n = sizeof info;
    if (getsockopt(fd, IPPROTO_IP, IPT_SO_GET_INFO, &info, &n) || !info.size ||
        info.size > TABLE_CAP)
        return 0;
    struct ipt_get_entries *t = (void *)table.bytes;
    memset(t, 0, sizeof *t + info.size);
    strcpy(t->name, "filter");
    t->size = info.size;
    n = (socklen_t)sizeof *t + info.size;
    if (getsockopt(fd, IPPROTO_IP, IPT_SO_GET_ENTRIES, t, &n))
        return 0;
    size_t pos = 0;
    while (pos < info.size) {
        struct ipt_entry *e = (void *)((char *)t->entrytable + pos);
        if (info.size - pos < sizeof *e || e->next_offset < sizeof *e ||
            e->next_offset > info.size - pos)
            return 0;
        memset(&e->counters, 0, sizeof e->counters);
        pos += e->next_offset;
    }
    return n;
}

static int hostapd_socket(const char *dir)
{
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un local = {.sun_family = AF_UNIX}, peer = {.sun_family = AF_UNIX};
    /* Private abstract return address; no filesystem entry to recover. */
    snprintf(local.sun_path + 1, sizeof local.sun_path - 1, "waa-ap-%ld", (long)getpid());
    if (snprintf(peer.sun_path, sizeof peer.sun_path, "%s/control/wlan0", dir) >=
            (int)sizeof peer.sun_path ||
        bind(fd, (struct sockaddr *)&local,
             (socklen_t)(sizeof local.sun_family + 1 + strlen(local.sun_path + 1))) ||
        connect(fd, (struct sockaddr *)&peer, sizeof peer)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int beacon(int fd, const char *mac, const char *freq)
{
    char buf[4096], wanted[64];
    struct pollfd p = {fd, POLLIN, 0};
    if (send(fd, "STATUS", 6, 0) != 6 || poll(&p, 1, 700) <= 0)
        return 0;
    ssize_t n = recv(fd, buf + 1, sizeof buf - 2, 0);
    if (n <= 0)
        return 0;
    buf[0] = '\n';
    buf[n + 1] = 0;
    snprintf(wanted, sizeof wanted, "\nbssid[0]=%s\n", mac);
    if (!strstr(buf, "\nstate=ENABLED\n") || !strstr(buf, wanted))
        return 0;
    snprintf(wanted, sizeof wanted, "\nfreq=%s\n", freq);
    return strstr(buf, wanted) != NULL;
}

static int dhcp_socket(DIR *d)
{
    char line[512];
    FILE *udp = fopen("/proc/net/udp", "r");
    int alive = 0;
    while (udp && !alive && fgets(line, sizeof line, udp)) {
        unsigned port;
        unsigned long inode;
        if (sscanf(line, " %*u: %*x:%x %*s %*s %*s %*s %*s %*s %*s %lu", &port, &inode) != 2 ||
            port != 67 || !inode)
            continue;
        rewinddir(d);
        struct dirent *e;
        while ((e = readdir(d))) {
            struct stat st;
            if (e->d_name[0] != '.' && !fstatat(dirfd(d), e->d_name, &st, 0) &&
                S_ISSOCK(st.st_mode) && st.st_ino == inode) {
                alive = 1;
                break;
            }
        }
    }
    if (udp)
        fclose(udp);
    return alive;
}

int ap_guard(int argc, char **argv)
{
    if (argc != 7)
        return 64;
    const char *dir = argv[2], *owner = argv[3], *mac = argv[4], *freq = argv[5], *pid = argv[6];
    char stop[512], ip[16], actual[18];
    unsigned mhz;
    if (snprintf(stop, sizeof stop, "%s/stop", dir) >= (int)sizeof stop)
        return 1;
    int net = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_RAW);
    int ctrl = hostapd_socket(dir);
    /* Keep the original proc inode pinned across checks, including PID reuse. */
    char fds[128];
    snprintf(fds, sizeof fds, "/proc/%s/fd", pid);
    DIR *dhcp = opendir(fds);
    DBusConnection *bus = bus_open("unix:path=/tmp/dbus_service_socket");
    static char baseline[sizeof table.bytes];
    size_t size = filter_snapshot(net);
    const char *why = NULL;
    if (net < 0 || !size)
        why = "filter snapshot unavailable";
    else if (ctrl < 0)
        why = "hostapd control unavailable";
    else if (!bus)
        why = "NMS service bus unavailable";
    else if (!dhcp)
        why = "DHCP process unavailable";
    if (why)
        goto done;
    memcpy(baseline, table.bytes, size);
    if (ap_status(ip, actual, &mhz) || strcmp(actual, mac)) {
        why = "initial AP facts";
        goto done;
    }
    unsigned unknown = 0;
    for (;;) {
        if (!access(stop, F_OK)) {
            why = NULL;
            break;
        }
        int idle = idle_owner(bus, owner);
        if (idle < 0) {
            if (!unknown++)
                fprintf(stderr, "waa-ap: NMS sample unknown\n");
            if (unknown >= 9) {
                why = "NMS unknown for 32 s";
                break;
            }
        } else
            unknown = 0;
        if (idle == 0) {
            why = "NMS owner or mode";
            break;
        }
        if (!beacon(ctrl, mac, freq)) {
            why = "hostapd STATUS";
            break;
        }
        if (!dhcp_socket(dhcp)) {
            why = "DHCP socket";
            break;
        }
        struct ifreq ifr;
        memset(&ifr, 0, sizeof ifr);
        strcpy(ifr.ifr_name, "wlan0");
        if (ioctl(net, SIOCGIFADDR, &ifr) ||
            ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr != inet_addr(ip) ||
            ioctl(net, SIOCGIFNETMASK, &ifr) ||
            ((struct sockaddr_in *)&ifr.ifr_netmask)->sin_addr.s_addr !=
                inet_addr("255.255.255.0")) {
            why = "AP address";
            break;
        }
        if (filter_snapshot(net) != size || memcmp(table.bytes, baseline, size)) {
            why = "filter table changed";
            break;
        }
        poll(NULL, 0, 4000);
    }
done:
    if (dhcp)
        closedir(dhcp);
    bus_close(bus);
    if (ctrl >= 0)
        close(ctrl);
    if (net >= 0)
        close(net);
    if (why)
        fprintf(stderr, "waa-ap: guard releasing AP: %s\n", why);
    return why != NULL;
}
