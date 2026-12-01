/* Long-lived AP helper mode. Sleep between native read-only checks. The shell
 * owns all mutations, with its normal journal and EXIT trap on every result. */
#define _GNU_SOURCE
#include "daemon.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <linux/if.h>
#include <linux/netfilter/xt_tcpudp.h>
#include <linux/netfilter_ipv4/ip_tables.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <fcntl.h>
#include <time.h>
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
 * releases the AP conservatively. Traffic counters must never trigger release.
 */
#define TABLE_CAP (64 * 1024)
static union {
    struct ipt_get_entries align;
    char bytes[sizeof(struct ipt_get_entries) + TABLE_CAP];
} table;

/* Packet count of the receiver rule ap.sh adds (lib.sh tcp_rule), read before
   the counters are masked: "did a SYN reach 5288" without another fork. */
static long long receiver_packets = -1;
static in_addr_t receiver_ip;
static int receiver_rule(const struct ipt_entry *e)
{
    if (e->ip.proto != IPPROTO_TCP || e->ip.dst.s_addr != receiver_ip ||
        strcmp(e->ip.iniface, "wlan0") || e->target_offset > e->next_offset)
        return 0;
    for (size_t at = sizeof *e; at + sizeof(struct xt_entry_match) <= e->target_offset;) {
        const struct xt_entry_match *m = (const void *)((const char *)e + at);
        size_t size = m->u.match_size;
        if (size < sizeof *m || size > e->target_offset - at)
            return 0;
        if (!strcmp(m->u.user.name, "tcp") && size >= sizeof *m + sizeof(struct xt_tcp)) {
            const struct xt_tcp *t = (const void *)m->data;
            return t->dpts[0] == RECEIVER_PORT && t->dpts[1] == RECEIVER_PORT;
        }
        at += size;
    }
    return 0;
}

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
    long long packets = -1;
    while (pos < info.size) {
        struct ipt_entry *e = (void *)((char *)t->entrytable + pos);
        if (info.size - pos < sizeof *e || e->next_offset < sizeof *e ||
            e->next_offset > info.size - pos)
            return 0;
        if (receiver_rule(e))
            packets = (packets < 0 ? 0 : packets) + (long long)e->counters.pcnt;
        memset(&e->counters, 0, sizeof e->counters);
        pos += e->next_offset;
    }
    receiver_packets = packets;
    return n;
}

static int hostapd_socket(const char *dir)
{
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_un local = {.sun_family = AF_UNIX}, peer = {.sun_family = AF_UNIX};
    /* Private abstract return address; no filesystem entry to recover. */
    /* Linux autobind assigns a fresh abstract name, including after a timeout. */
    if (snprintf(peer.sun_path, sizeof peer.sun_path, "%s/control/wlan0", dir) >=
            (int)sizeof peer.sun_path ||
        bind(fd, (struct sockaddr *)&local, (socklen_t)sizeof local.sun_family) ||
        connect(fd, (struct sockaddr *)&peer, sizeof peer)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int beacon(int fd, const char *mac, const char *freq, int *stations)
{
    char buf[4096], wanted[64];
    struct pollfd p = {fd, POLLIN, 0};
    if (fd < 0 || send(fd, "STATUS", 6, 0) != 6 || poll(&p, 1, 700) <= 0)
        return -1;
    ssize_t n = recv(fd, buf + 1, sizeof buf - 2, 0);
    if (n <= 0 || n == (ssize_t)sizeof buf - 2)
        return -1;
    buf[0] = '\n';
    buf[n + 1] = 0;
    if (!strstr(buf, "\nstate="))
        return -1;
    char *sta = strstr(buf, "\nnum_sta[0]=");
    int count;
    char end;
    if (sta && sscanf(sta, "\nnum_sta[0]=%d%c", &count, &end) == 2 && end == '\n' && count >= 0 &&
        count != *stations) {
        const char *change = *stations < 0 ? "baseline" : count > *stations ? "join" : "leave";
        fprintf(stderr, "waa-ap: stations=%d change=%s\n", count, change);
        *stations = count;
    }
    snprintf(wanted, sizeof wanted, "\nbssid[0]=%s\n", mac);
    if (!strstr(buf, "\nstate=ENABLED\n"))
        return 0;
    if (!strstr(buf, "\nbssid[0]=") || !strstr(buf, "\nfreq="))
        return -1;
    if (!strstr(buf, wanted))
        return 0;
    snprintf(wanted, sizeof wanted, "\nfreq=%s\n", freq);
    return strstr(buf, wanted) != NULL;
}

static int read_line(const char *path, char *line, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    int ok = fgets(line, cap, f) && strchr(line, '\n');
    fclose(f);
    return ok;
}

int process_generation_live(long long pid, unsigned long long generation)
{
    char path[64], buf[512], *pos;
    if (pid <= 1 || pid > INT_MAX || !generation)
        return 0;
    snprintf(path, sizeof path, "/proc/%lld/stat", pid);
    if (!read_line(path, buf, sizeof buf) || !(pos = strrchr(buf, ')')) || strncmp(pos, ") ", 2) ||
        (pos[2] == 'Z' || pos[2] == 'X'))
        return 0;
    for (int field = 3; field <= 22; field++) {
        pos = strchr(pos, ' ');
        if (!pos)
            return 0;
        pos++;
    }
    return strtoull(pos, NULL, 10) == generation;
}

/* Adopt the worker's replacement only after the pinned child loses its socket.
 * The firewall and owner observations remain tied to this AP generation. */
static DIR *dhcp_replacement(const char *dir, long long *current)
{
    char state[512], line[64], path[64], tail;
    long long pid;
    unsigned long long born;
    if (snprintf(state, sizeof state, "%s/dhcp.child", dir) >= (int)sizeof state ||
        !read_line(state, line, sizeof line) ||
        sscanf(line, "%lld %llu%c", &pid, &born, &tail) != 3 || tail != '\n' ||
        pid == *current || !process_generation_live(pid, born))
        return NULL;
    snprintf(path, sizeof path, "/proc/%lld/fd", pid);
    DIR *next = opendir(path);
    if (next && !process_generation_live(pid, born)) {
        closedir(next);
        return NULL;
    }
    if (next)
        *current = pid;
    return next;
}

static int dhcp_socket(DIR *d)
{
    char line[512];
    FILE *udp = fopen("/proc/net/udp", "r");
    int alive = 0;
    if (!udp)
        return -1;
    int unknown = 0;
    while (!alive && fgets(line, sizeof line, udp)) {
        unsigned port;
        unsigned long inode;
        if (sscanf(line, " %*u: %*x:%x %*s %*s %*s %*s %*s %*s %*s %lu", &port, &inode) != 2 ||
            port != 67 || !inode)
            continue;
        rewinddir(d);
        struct dirent *e;
        while ((e = readdir(d))) {
            struct stat st;
            if (e->d_name[0] == '.')
                continue;
            if (fstatat(dirfd(d), e->d_name, &st, 0)) {
                if (errno != ENOENT)
                    unknown = 1;
                continue;
            }
            if (S_ISSOCK(st.st_mode) && st.st_ino == inode) {
                alive = 1;
                break;
            }
        }
    }
    unknown |= ferror(udp);
    fclose(udp);
    return alive ? 1 : unknown ? -1 : 0;
}

static int lost(int result, unsigned *misses, unsigned limit, const char *name)
{
    if (result >= 0) {
        *misses = 0;
        return !result;
    }
    if (!(*misses)++)
        fprintf(stderr, "waa-ap: %s sample unknown\n", name);
    return *misses >= limit;
}

/* hostapd 2.6 as built for the CMU has stdout logging compiled out and sends
   AP-STA-* only to attached control-interface monitors (adv1 opus-b F1). A
   second socket on the same private endpoint receives them; STATUS keeps its
   own socket so a late event can never be read as a reply. */
static int hostapd_events(const char *dir)
{
    int fd = hostapd_socket(dir);
    char reply[16];
    struct pollfd p = {fd, POLLIN, 0};
    if (fd < 0)
        return -1;
    if (send(fd, "ATTACH", 6, 0) != 6 || poll(&p, 1, 700) <= 0 ||
        recv(fd, reply, sizeof reply, 0) != 3 || memcmp(reply, "OK\n", 3)) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Phone Wi-Fi addresses are identifiers: rows carry a per-guard ordinal, never
   the address. At most 8 rows in a burst, then one per 4 s; the count of
   withheld events is carried by the next row and by the release summary. */
static struct {
    char mac[8][18];
    unsigned macs, count[5], suppressed, tokens;
    int64_t refill;
} sta = {.tokens = 8};

static void sta_event(char *msg)
{
    static const struct { const char *prefix, *name; } kinds[] = {
        {"AP-STA-CONNECTED ", "connected"}, {"AP-STA-DISCONNECTED ", "disconnected"},
        {"AP-STA-POSSIBLE-PSK-MISMATCH ", "psk-mismatch"}, {"AP-REJECTED-MAX-STA ", "rejected-max-sta"},
        {"AP-DISABLED", "ap-disabled"}};
    if (*msg == '<' && strchr(msg, '>'))
        msg = strchr(msg, '>') + 1;
    unsigned k;
    for (k = 0; k < sizeof kinds / sizeof *kinds; k++)
        if (!strncmp(msg, kinds[k].prefix, strlen(kinds[k].prefix)))
            break;
    if (k == sizeof kinds / sizeof *kinds)
        return;
    sta.count[k]++;
    char mac[18] = "";
    sscanf(msg + strlen(kinds[k].prefix), "%17[0-9a-fA-F:]", mac);
    unsigned id = 0;
    for (unsigned i = 0; *mac && i < sta.macs && !id; i++)
        if (!strcasecmp(sta.mac[i], mac))
            id = i + 1;
    if (*mac && !id && sta.macs < 8) {
        strcpy(sta.mac[sta.macs++], mac);
        id = sta.macs;
    }
    int64_t now = wpp_now_ms();
    if (!sta.refill)
        sta.refill = now;
    while (now - sta.refill >= 4000 && sta.tokens < 8) {
        sta.tokens++;
        sta.refill += 4000;
    }
    if (sta.tokens >= 8)
        sta.refill = now;
    if (!sta.tokens) {
        sta.suppressed++;
        return;
    }
    sta.tokens--;
    fprintf(stderr, "waa-ap: sta event=%s sta=%u suppressed=%u\n", kinds[k].name, id, sta.suppressed);
}

static void read_events(int *ev)
{
    char buf[512];
    for (;;) {
        ssize_t n = recv(*ev, buf, sizeof buf - 1, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (n <= 0) {
            close(*ev); /* reattached on the next sample */
            *ev = -1;
            return;
        }
        buf[n] = 0;
        buf[strcspn(buf, "\n")] = 0;
        sta_event(buf);
    }
}

/* The first AP-subnet neighbour means the phone has an address and talks IP
   (DHCP done). Read only until it is seen; the address is ours, not the MAC. */
static int arp_seen;
static void arp_sample(const char *ip)
{
    char prefix[16], line[256], addr[16];
    unsigned flags;
    snprintf(prefix, sizeof prefix, "%.*s.", (int)(strrchr(ip, '.') - ip), ip);
    FILE *f = fopen("/proc/net/arp", "r");
    if (!f)
        return;
    while (!arp_seen && fgets(line, sizeof line, f))
        if (sscanf(line, "%15s %*s %x", addr, &flags) == 2 && !strncmp(addr, prefix, strlen(prefix)) &&
            strcmp(addr, ip) && (flags & 2) && strstr(line, " wlan0")) {
            /* H14: the peer's address is identifying data; a neighbour seen is enough. */
            fprintf(stderr, "waa-ap: arp_first seen=1 flags=0x%x\n", flags);
            arp_seen = 1;
        }
    fclose(f);
}

/* Children append to their logs on the /tmp RAM disk (ap.sh start_child).
   Past LOG_CAP keep the newest LOG_KEEP bytes from a line start, behind a
   count of what was dropped; checked at each sample (opus-a F2, codex-b #7). */
enum { LOG_CAP = 64 * 1024, LOG_KEEP = 16 * 1024 };
static unsigned long long discarded[2];
static void cap_log(const char *dir, unsigned which)
{
    static const char *const names[] = {"hostapd.log", "dhcp.log"};
    static char keep[LOG_KEEP];
    char path[512];
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", dir, names[which]);
    int fd = open(path, O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > LOG_CAP) {
        ssize_t got = pread(fd, keep, sizeof keep, st.st_size - (off_t)sizeof keep);
        char *line = got > 0 ? memchr(keep, '\n', (size_t)got) : NULL;
        size_t kept = line ? (size_t)(keep + got - (line + 1)) : 0;
        discarded[which] += (unsigned long long)(st.st_size - (off_t)kept);
        char head[96];
        int n = snprintf(head, sizeof head, "waa-ap: discarded_bytes=%llu\n", discarded[which]);
        /* Children append (O_APPEND): their next line lands after this tail. */
        if (!ftruncate(fd, 0) && pwrite(fd, head, (size_t)n, 0) == n && kept)
            (void)!pwrite(fd, line + 1, kept, n);
        fprintf(stderr, "waa-ap: child_log_capped file=%s discarded_bytes=%llu\n", names[which],
                discarded[which]);
    }
    close(fd);
}

static void receiver_row(const char *when)
{
    fprintf(stderr, "waa-ap: receiver_rule packets=%lld at=%s\n", receiver_packets, when);
}

/* The daemon is gone and its pipe has no reader: leave one durable line in
   the state directory (adv2 E6), at most 4 KiB in all, one fsync. */
/* daemon.died stays bounded (4 KiB) without going silent for ever (adv3
   D5): at guard start, records of other Linux boots are dropped (a SAVE LOGS
   in their boot already exported them; otherwise their boot is over). */
static void prune_died(void)
{
    char path[512], tmp[520], boot[40] = "", text[4097], keep[4097];
    snprintf(path, sizeof path, "%s/daemon.died", setting("WAA_STATE", "/data_persist/waa"));
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, boot, sizeof boot - 1);
        boot[n > 0 ? n : 0] = 0;
        boot[strcspn(boot, "\n")] = 0;
        close(fd);
    }
    struct stat st;
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 || !*boot)
        goto out;
    ssize_t n = fstat(fd, &st) || !S_ISREG(st.st_mode) ? -1 : read(fd, text, sizeof text - 1);
    if (n < 0)
        goto out;
    text[n] = 0;
    char want[64];
    snprintf(want, sizeof want, "daemon_gone boot=%s ", boot);
    size_t k = 0;
    for (char *line = text, *nl; *line; line = nl + 1) {
        if (!(nl = strchr(line, '\n')))
            break;
        if (!strncmp(line, want, strlen(want))) {
            memcpy(keep + k, line, (size_t)(nl + 1 - line));
            k += (size_t)(nl + 1 - line);
        }
    }
    if (k == (size_t)n)
        goto out;
    close(fd);
    fd = -1;
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out < 0)
        return;
    int ok = write(out, keep, k) == (ssize_t)k && !fsync(out);
    close(out);
    if (!ok || rename(tmp, path))
        unlink(tmp);
out:
    if (fd >= 0)
        close(fd);
}

static void record_owner_gone(void)
{
#ifndef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME 7
#endif
    char path[512], boot[40] = "unknown", line[256];
    snprintf(path, sizeof path, "%s/daemon.died", setting("WAA_STATE", "/data_persist/waa"));
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, boot, sizeof boot - 1);
        boot[n > 0 ? n : 0] = 0;
        boot[strcspn(boot, "\n")] = 0;
        close(fd);
    }
    struct timespec mono, since_boot, wall;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    if (clock_gettime(CLOCK_BOOTTIME, &since_boot))
        since_boot.tv_sec = since_boot.tv_nsec = 0;
    clock_gettime(CLOCK_REALTIME, &wall);
    int n = snprintf(line, sizeof line,
                     "daemon_gone boot=%s mono_ms=%lld boottime_ms=%lld realtime_ms=%lld guard_pid=%ld\n",
                     boot, (long long)mono.tv_sec * 1000 + mono.tv_nsec / 1000000,
                     (long long)since_boot.tv_sec * 1000 + since_boot.tv_nsec / 1000000,
                     (long long)wall.tv_sec * 1000 + wall.tv_nsec / 1000000, (long)getpid());
    struct stat st;
    fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size + n <= 4096 && write(fd, line, (size_t)n) == n)
            fsync(fd);
        close(fd);
    }
    /* The daemon cannot keep the OEM segments around its own death: the
       guard takes the last look, with the same bounds and rows (adv4 opus-a
       E1), also when the persistent record cannot be created (adv5 codex-b
       2b). The daemon gone, nothing waits for it; its keeps since the last
       look are one or two segments. */
    (void)keep_oem_archives("daemon-gone", boot); /* an unusable directory: the daemon's row */
}

/* On stop: is the owner's pipe without a reader, i.e. the daemon gone? The
   supervisor's parent-death signal can touch stop while the dying daemon's
   descriptors are still being closed (adv5 E11: EPIPE 1.6 ms after stop on
   ARM), so wait a bounded moment; a living owner costs that moment once per
   orderly stop. A death is recorded whichever the guard saw first; returns
   the release reason, NULL for an orderly stop. */
enum { OWNER_LOSS_MS = 300 };
static const char *owner_gone(int owner)
{
    struct pollfd p = {owner, 0, 0};
    if (owner < 0 || poll(&p, 1, OWNER_LOSS_MS) != 1 || !(p.revents & (POLLERR | POLLHUP)))
        return NULL;
    record_owner_gone();
    return "owner gone";
}

/* The fast process is the FIFO's only writer, including during SIGKILL. */
static int dhcp_watch(const char *dir)
{
    char path[512];
    struct stat st;
    if (snprintf(path, sizeof path, "%s/dhcp.life", dir) >= (int)sizeof path)
        return -1;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0 && (fstat(fd, &st) || !S_ISFIFO(st.st_mode))) {
        close(fd);
        return -1;
    }
    return fd;
}

static int start_dhcp_fallback(int *life, int64_t *deadline, const char *reason)
{
    if (*life >= 0) {
        close(*life);
        *life = -1;
    }
    char line[24];
    int size = snprintf(line, sizeof line, "fallback %s\n", reason);
    if (size < 0 || (size_t)size >= sizeof line ||
        write(STDOUT_FILENO, line, (size_t)size) != size)
        return -1;
    *deadline = wpp_now_ms() + 4000;
    return 0;
}

static int next_sample(const char *session, int64_t deadline)
{
    if (!deadline)
        return access(session, F_OK) ? 16000 : 4000;
    int remaining = (int)(deadline - wpp_now_ms());
    return remaining > 0 ? remaining : 0;
}

/* Stop promptly on down; sample early only on a session marker transition.
   POLLERR on stderr, a pipe whose only reader is the daemon, means the daemon
   is gone (opus-b F7): returns 1 so the guard releases the AP. */
static int guard_wait(int fd, int *ev, int owner, int life, int ms)
{
    int64_t until = wpp_now_ms() + ms;
    while (ms > 0) {
        struct pollfd p[] = {{fd, POLLIN, 0}, {*ev, POLLIN, 0}, {owner, 0, 0}, {life, 0, 0}};
        if (poll(p, 4, ms) < 0 && errno != EINTR)
            break;
        if (p[2].revents & (POLLERR | POLLHUP))
            return 1;
        if (p[3].revents & (POLLERR | POLLHUP))
            return 2;
        if (p[1].revents)
            read_events(ev);
        if (p[0].revents) {
            union {
                struct inotify_event event;
                char buf[2048];
            } events;
            ssize_t n = read(fd, events.buf, sizeof events.buf);
            if (n <= 0)
                break;
            for (ssize_t i = 0; i < n;) {
                struct inotify_event *e = (void *)(events.buf + i);
                if ((e->mask & IN_Q_OVERFLOW) ||
                    (e->len && (!strcmp(e->name, "stop") || !strcmp(e->name, "session") ||
                                ((e->mask & IN_MOVED_TO) && !strcmp(e->name, "dhcp.child")))))
                    return 0;
                i += sizeof *e + e->len;
            }
        }
        ms = (int)(until - wpp_now_ms());
    }
    return 0;
}

int ap_guard(int argc, char **argv)
{
    if (argc != 7)
        return 64;
    const char *dir = argv[2], *owner = argv[3], *mac = argv[4], *freq = argv[5], *pid = argv[6];
    char stop[512], session[512], ip[16], actual[18];
    prune_died();
    /* The chain's CPU placement row identifies this guard by pid and start
     * ticks, as the worker journals hostapd and the DHCP child. Best effort:
     * a missing file reads in that row as a guard not yet journalled. */
    {
        char identity[512], me[512], line[64];
        if (snprintf(identity, sizeof identity, "%s/guard.child", dir) < (int)sizeof identity &&
            read_line("/proc/self/stat", me, sizeof me)) {
            char *pos = strrchr(me, ')');
            for (int field = 3; pos && field <= 22; field++) {
                pos = strchr(pos, ' ');
                if (pos)
                    pos++;
            }
            snprintf(line, sizeof line, "%d %llu\n", (int)getpid(),
                     pos ? strtoull(pos, NULL, 10) : 0);
            int fd = open(identity, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (fd >= 0) {
                if (write(fd, line, strlen(line)) < 0) {}
                close(fd);
            }
        }
    }
    if (snprintf(stop, sizeof stop, "%s/stop", dir) >= (int)sizeof stop ||
        snprintf(session, sizeof session, "%s/session", dir) >= (int)sizeof session)
        return 1;
    unsigned mhz, expected_mhz = (unsigned)atoi(freq);
    int net = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_RAW);
    int ctrl = hostapd_socket(dir), ev = hostapd_events(dir);
    /* Only a pipe reports a vanished reader; never poll a closed descriptor. */
    struct stat err;
    int parent = !fstat(2, &err) && S_ISFIFO(err.st_mode) ? 2 : -1;
    /* Keep the original proc inode pinned across checks, including PID reuse. */
    char fds[128];
    snprintf(fds, sizeof fds, "/proc/%s/fd", pid);
    DIR *dhcp = opendir(fds);
    const long long initial_dhcp = strtoll(pid, NULL, 10);
    long long dhcp_pid = initial_dhcp;
    int fast_dhcp = !strcmp(setting("WAA_DHCP_FAST", "no"), "yes");
    if (fast_dhcp)
        signal(SIGPIPE, SIG_IGN);
    int life = fast_dhcp ? dhcp_watch(dir) : -1;
    int64_t dhcp_deadline = 0;
    const char *address = setting("WAA_SERVICE_BUS", "unix:path=/tmp/dbus_service_socket");
    DBusConnection *bus = bus_open(address);
    int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watch >= 0 && inotify_add_watch(watch, dir, IN_CREATE | IN_DELETE | (fast_dhcp ? IN_MOVED_TO : 0)) < 0) {
        close(watch);
        watch = -1;
    }
    static char baseline[sizeof table.bytes];
    size_t size = filter_snapshot(net);
    const char *why = NULL;
    if (net < 0 || !size)
        why = "filter snapshot unavailable";
    else if (!dhcp && !fast_dhcp)
        why = "DHCP process unavailable";
    if (why)
        goto done;
    memcpy(baseline, table.bytes, size);
    unsigned dhcp_misses = 0;
    unsigned initial = 0;
    int counted = 0;
    while (ap_status(ip, actual, &mhz, AP_STATUS_GUARD_MS, expected_mhz)) {
        if (++initial >= 3) {
            why = "initial AP facts unavailable";
            goto done;
        }
        /* A definite loss (the FIFO hung up, the child gone) falls back at
           once; an unreadable sample gets the stock-mode tolerance of three
           consecutive misses before it replaces a healthy child. The
           request names the cause in one word: hup for the lifetime FIFO,
           socket for a socket that is definitely gone (the child's fd
           directory included), unknown for an unreadable sample or a streak
           that reached the limit. The word costs nothing at run time. */
        const char *dwhy = "unknown";
        if (fast_dhcp && !dhcp_deadline) {
            int gone = 0, live = -1;
            if (life < 0) {
                dwhy = "hup";
                gone = 1;
            } else if (!dhcp) {
                dwhy = "socket";
                gone = 1;
            } else {
                live = dhcp_socket(dhcp);
                if (live == 0) {
                    dwhy = "socket";
                    dhcp_misses = 0;
                    gone = 1;
                }
            }
            if ((gone || lost(live, &dhcp_misses, 3, "DHCP")) &&
                start_dhcp_fallback(&life, &dhcp_deadline, dwhy)) {
                why = "DHCP supervisor unavailable";
                goto done;
            }
        }
        int initial_event = guard_wait(watch, &ev, parent, life, next_sample(session, dhcp_deadline));
        if (initial_event == 2 && start_dhcp_fallback(&life, &dhcp_deadline, "hup")) {
            why = "DHCP supervisor unavailable";
            goto done;
        }
        if (initial_event == 1) {
            why = "owner gone";
            record_owner_gone();
            goto done;
        }
        if (!access(stop, F_OK)) {
            why = owner_gone(parent);
            goto done;
        }
    }
    receiver_ip = inet_addr(ip);
    if (strcmp(actual, mac) || mhz != expected_mhz) {
        why = "initial AP facts mismatch";
        goto done;
    }
    unsigned nms_misses = 0, beacon_misses = 0, addr_misses = 0, filter_misses = 0;
    int stations = -1;
    for (;;) {
        if (!access(stop, F_OK)) {
            why = owner_gone(parent);
            break;
        }
        int socket_live = dhcp ? dhcp_socket(dhcp) : 0;
        if (fast_dhcp && !dhcp_deadline) {
            /* The same tolerance as the stock-mode check below: a definite
               loss (the socket gone, the lifetime FIFO hung up) falls back
               at once, an unreadable sample only on the third consecutive
               miss, and a valid sample resets the streak. The request names
               the cause: hup, socket or unknown. */
            const char *dwhy = "unknown";
            int gone = 0;
            if (life < 0) {
                dwhy = "hup";
                gone = 1;
            } else if (socket_live == 0) {
                dwhy = "socket";
                dhcp_misses = 0;
                gone = 1;
            }
            if ((gone || lost(socket_live, &dhcp_misses, 3, "DHCP")) &&
                start_dhcp_fallback(&life, &dhcp_deadline, dwhy)) {
                why = "DHCP supervisor unavailable";
                break;
            }
        } else if (dhcp_deadline) {
            DIR *next = dhcp_replacement(dir, &dhcp_pid);
            if (next) {
                if (dhcp)
                    closedir(dhcp);
                dhcp = next;
                socket_live = dhcp_socket(dhcp);
            }
            if (dhcp_pid != initial_dhcp && socket_live == 1) {
                if (write(STDOUT_FILENO, "ready\n", 6) != 6) {
                    why = "DHCP supervisor unavailable";
                    break;
                }
                dhcp_deadline = 0;
                fast_dhcp = 0;
            } else if (wpp_now_ms() >= dhcp_deadline) {
                why = "DHCP fallback timeout";
                break;
            }
        } else if (lost(socket_live, &dhcp_misses, 3, "DHCP")) {
            why = "DHCP socket";
            break;
        }
        if (!bus)
            bus = bus_open(address);
        int idle = bus ? idle_owner(bus, owner) : -1;
        if (bus && !dbus_connection_get_is_connected(bus)) {
            bus_close(bus);
            bus = NULL;
        }
        if (lost(idle, &nms_misses, 9, "NMS")) {
            why = idle < 0 ? "NMS unknown limit" : "NMS owner or mode";
            break;
        }
        if (ctrl < 0)
            ctrl = hostapd_socket(dir);
        if (ev < 0)
            ev = hostapd_events(dir);
        int enabled = beacon(ctrl, mac, freq, &stations);
        if (enabled < 0 && ctrl >= 0) {
            close(ctrl); /* discard a late datagram from this sample */
            ctrl = -1;
        }
        if (lost(enabled, &beacon_misses, 3, "hostapd")) {
            why = enabled < 0 ? "hostapd unknown limit" : "hostapd STATUS";
            break;
        }
        struct ifreq ifr;
        memset(&ifr, 0, sizeof ifr);
        strcpy(ifr.ifr_name, "wlan0");
        int addr = ioctl(net, SIOCGIFADDR, &ifr)
                       ? -1
                       : ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr == inet_addr(ip);
        if (addr == 1)
            addr = ioctl(net, SIOCGIFNETMASK, &ifr)
                       ? -1
                       : ((struct sockaddr_in *)&ifr.ifr_netmask)->sin_addr.s_addr ==
                             inet_addr("255.255.255.0");
        if (lost(addr, &addr_misses, 3, "AP address")) {
            why = "AP address";
            break;
        }
        size_t current = filter_snapshot(net);
        if (lost(current ? current == size && !memcmp(table.bytes, baseline, size) : -1,
                 &filter_misses, 3, "filter")) {
            why = "filter table changed or unavailable";
            break;
        }
        if (!counted && receiver_packets > 0) {
            receiver_row("first-nonzero");
            counted = 1;
        }
        if (!arp_seen)
            arp_sample(ip);
        cap_log(dir, 0);
        cap_log(dir, 1);
        int event = guard_wait(watch, &ev, parent, life, next_sample(session, dhcp_deadline));
        if (event == 2 && access(stop, F_OK) &&
            start_dhcp_fallback(&life, &dhcp_deadline, "hup")) {
            why = "DHCP supervisor unavailable";
            break;
        }
        if (event == 1) {
            why = "owner gone";
            record_owner_gone();
            break;
        }
    }
    filter_snapshot(net);
    receiver_row("release");
    fprintf(stderr, "waa-ap: sta_summary connected=%u disconnected=%u psk_mismatch=%u "
            "rejected=%u ap_disabled=%u suppressed=%u stations=%u events=%s\n", sta.count[0],
            sta.count[1], sta.count[2], sta.count[3], sta.count[4], sta.suppressed, sta.macs,
            ev >= 0 ? "attached" : "detached");
done:
    if (watch >= 0)
        close(watch);
    if (dhcp)
        closedir(dhcp);
    bus_close(bus);
    if (ctrl >= 0)
        close(ctrl);
    if (ev >= 0)
        close(ev);
    if (net >= 0)
        close(net);
    if (why)
        fprintf(stderr, "waa-ap: guard releasing AP: %s\n", why);
    return why != NULL;
}
