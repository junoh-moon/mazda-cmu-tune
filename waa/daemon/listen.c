#define _GNU_SOURCE
#include "daemon.h"
#include "netdiag.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if.h>
#include <poll.h>
#include <linux/rtnetlink.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

/* The shim publishes the last command only. Keep its endpoint and sequence
   across daemon restarts, including a death between FIFO write and reply. */
enum listen_phase { FIRST, PENDING, CONFIRMED, RETRY, BLOCKED, WORKER_BUSY };
enum { EDGE_MS = 1000, BUSY_MS = 5000, LONG_HOLD_MS = 15000 };
static struct {
    char gen[64];
    enum listen_phase phase;
    unsigned attempts;
    unsigned long seq;
    long long sent;
    int ready_seen, ready, aap_session, eligible, edge, warned, low_memory;
} l;

static int address, dial_present;
static long long dial_until;
int64_t listen_retry_due;
static struct {
    int watch, result, present, sync_needed, accept_result;
    pid_t child;
} addr = {.watch = -1, .result = -1};

void listen_dial(int present)
{
    dial_present = present;
    dial_until = 0;
    if (listen_retry_due) {
        /* A fresh dial or a surviving edge leaves the long-hold cadence. */
        listen_retry_due = present || l.edge
            ? l.sent + (l.phase == WORKER_BUSY ? BUSY_MS : EDGE_MS) : 0;
    }
}

static const char *ip(void)
{
    return setting("WAA_AP_IP", "192.168.53.1");
}

static int checkpoint(enum listen_phase phase)
{
    char row[256];
    snprintf(row, sizeof row, "%s %s %u %d %u %lu %lld\n", l.gen, ip(), RECEIVER_PORT,
             phase, l.attempts, l.seq, l.sent);
    if (atomic_file("listen.state", row)) {
        l.phase = BLOCKED;
        note("listen_checkpoint_failed listen_boot=0 gen=%s", l.gen);
        return -1;
    }
    l.phase = phase;
    return 0;
}

static void restore(const char *gen)
{
    char row[256], saved[64], addr[16], extra;
    unsigned port, phase, attempts;
    unsigned long seq;
    long long sent;
    memset(&l, 0, sizeof l);
    dial_until = 0;
    strcpy(l.gen, gen);
    if (read_text("listen.state", row, sizeof row) < 0) {
        if (errno != ENOENT)
            l.phase = BLOCKED;
        return;
    }
    if (sscanf(row, "%63s %15s %u %u %u %lu %lld %c", saved, addr, &port, &phase,
               &attempts, &seq, &sent, &extra) != 7 || phase < PENDING || phase > WORKER_BUSY ||
        (!attempts && phase != WORKER_BUSY) || attempts > 3 || sent < 0) {
        l.phase = BLOCKED;
        note("listen_checkpoint_invalid listen_boot=0");
        return;
    }
    if (strcmp(gen, saved))
        return;
    l.phase = !strcmp(addr, ip()) && port == RECEIVER_PORT ? (enum listen_phase)phase : BLOCKED;
    l.attempts = attempts;
    l.seq = seq;
    l.sent = sent;
    note("listen_reconcile gen=%s listen_boot=%d", gen, l.phase == CONFIRMED);
}

int listen_confirmed(const char *gen)
{
    return l.phase == CONFIRMED && !strcmp(l.gen, gen);
}

int listen_pending(const char *gen)
{
    return l.phase == PENDING && !strcmp(l.gen, gen);
}

static int transient(const struct receiver *s)
{
    const char *r = s->reply;
    if (strncmp(r, "listen-refused:", 15))
        return 0;
    r += 15;
    return (!strcmp(r, "pin") && strcmp(s->pin, "failed")) ||
           !strcmp(r, "no-devmgr-registration") || !strcmp(r, "no-cdrp-registration") ||
           !strcmp(r, "blm-init") || !strcmp(r, "no-aap-session") ||
           !strcmp(r, "update-info") || !strncmp(r, "update-info-", 12);
}

static int address_watch(void)
{
    struct sockaddr_nl addr = {.nl_family = AF_NETLINK, .nl_groups = RTMGRP_IPV4_IFADDR | RTMGRP_LINK};
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd >= 0 && bind(fd, (struct sockaddr *)&addr, sizeof addr)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

static int has_address(void)
{
    struct ifreq req = {.ifr_name = "wlan0"};
    struct in_addr want;
    if (inet_pton(AF_INET, ip(), &want) != 1)
        return 0;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int present;
    if (ioctl(fd, SIOCGIFADDR, &req))
        present = errno == EADDRNOTAVAIL || errno == ENODEV ? 0 : -1;
    else
        present = ((struct sockaddr_in *)&req.ifr_addr)->sin_addr.s_addr == want.s_addr;
    close(fd);
    return present;
}

void address_health(void)
{
    if (addr.watch < 0) {
        addr.watch = address_watch();
        addr.sync_needed = 1;
    }
    if (addr.child && waitpid(addr.child, NULL, WNOHANG) == addr.child)
        addr.child = 0;
    if (!addr.sync_needed || addr.child || addr.result >= 0)
        return;
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC | O_NONBLOCK))
        return;
    pid_t parent = getpid();
    pid_t child = fork();
    if (!child) {
        close_inherited(pipefd[1]);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
            _exit(1);
        /* Stock devinet_ioctl takes RTNL, also held by cfg80211 testmode.
           Keep just one helper if a kernel wait delays even its exit. */
        alarm(4);
        int present = has_address();
        _exit(write(pipefd[1], &present, sizeof present) == sizeof present ? 0 : 1);
    }
    close(pipefd[1]);
    if (child < 0) {
        close(pipefd[0]);
        return;
    }
    addr.child = child;
    addr.result = pipefd[0];
    addr.sync_needed = 0;
    addr.accept_result = 1;
}

int address_watch_fd(void) { return addr.watch; }
int address_sync_fd(void) { return addr.result; }

static void carrier_event(const struct nlmsghdr *h)
{
    if (h->nlmsg_len < NLMSG_LENGTH(sizeof(struct ifinfomsg)))
        return;
    const struct ifinfomsg *link = NLMSG_DATA(h);
    if (!(link->ifi_flags & IFF_LOWER_UP))
        return;
    int len = IFLA_PAYLOAD(h);
    for (struct rtattr *r = IFLA_RTA(link); RTA_OK(r, len); r = RTA_NEXT(r, len)) {
        if (r->rta_type == IFLA_IFNAME && RTA_PAYLOAD(r) == sizeof "wlan0" &&
            !memcmp("wlan0", RTA_DATA(r), sizeof "wlan0")) {
            ap_wake_waiter("carrier.wait");
            return;
        }
    }
}

/* The watch is subscribed before the snapshot starts. A matching notification
   after that point is authoritative, including a delete followed by an add. */
static int address_events(void)
{
    union { struct nlmsghdr header; char bytes[8192]; } buf;
    struct sockaddr_nl from = {0};
    struct iovec iov = {.iov_base = buf.bytes, .iov_len = sizeof buf.bytes};
    struct msghdr msg = {.msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &iov, .msg_iovlen = 1};
    int n = recvmsg(addr.watch, &msg, MSG_DONTWAIT);
    if (n < 0)
        return errno == EAGAIN || errno == EINTR ? 0 : -1;
    if (from.nl_pid || from.nl_family != AF_NETLINK)
        return 0;
    if (msg.msg_flags & MSG_TRUNC)
        return -1;
    struct in_addr want;
    if (inet_pton(AF_INET, ip(), &want) != 1)
        return 0;
    for (struct nlmsghdr *h = &buf.header; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
        if (h->nlmsg_type == NLMSG_OVERRUN)
            return -1;
        if (h->nlmsg_type == RTM_NEWLINK) {
            carrier_event(h);
            continue;
        }
        if ((h->nlmsg_type != RTM_NEWADDR && h->nlmsg_type != RTM_DELADDR) ||
            h->nlmsg_len < NLMSG_LENGTH(sizeof(struct ifaddrmsg)))
            continue;
        struct ifaddrmsg *a = NLMSG_DATA(h);
        if (a->ifa_family != AF_INET)
            continue;
        int local = 0, wlan = 0, len = IFA_PAYLOAD(h);
        for (struct rtattr *r = IFA_RTA(a); RTA_OK(r, len); r = RTA_NEXT(r, len)) {
            if (r->rta_type == IFA_LOCAL && RTA_PAYLOAD(r) == sizeof want &&
                !memcmp(&want, RTA_DATA(r), sizeof want))
                local = 1;
            if (r->rta_type == IFA_LABEL && RTA_PAYLOAD(r) == sizeof "wlan0" &&
                !memcmp("wlan0", RTA_DATA(r), sizeof "wlan0"))
                wlan = 1;
        }
        if (local && wlan) {
            addr.present = h->nlmsg_type == RTM_NEWADDR;
            addr.accept_result = 0;
            if (addr.present)
                l.edge = 1;
        }
    }
    return 0;
}

static void address_lost(void)
{
    /* Drop queued events from before the loss. The next snapshot covers
       the gap between the two watches. */
    close(addr.watch);
    addr.watch = -1;
    addr.present = addr.accept_result = 0;
}

void address_update(int watch_ready, int sync_ready)
{
    int lost = watch_ready && address_events();
    if (lost)
        address_lost();
    if (sync_ready) {
        int present;
        ssize_t n = read(addr.result, &present, sizeof present);
        if (n >= 0 || (errno != EINTR && errno != EAGAIN)) {
            close(addr.result);
            addr.result = -1;
            if (addr.accept_result) {
                if (n == sizeof present && present >= 0)
                    addr.present = present;
                else
                    addr.sync_needed = 1;
            }
        }
    }
    if (lost)
        address_health();
}

/* Drain pending IPv4 changes before reusing a proof. The watched snapshot
   and ordered kernel changes identify the address on wlan0 without an
   SIOCGIFADDR on the coordinator (which can block on stock RTNL). */
int address_current(void)
{
    if (addr.watch < 0)
        return 0;
    struct pollfd p = {addr.watch, POLLIN, 0};
    for (int batch = 0;; batch++) {
        int ready = poll(&p, 1, 0);
        if (!ready)
            return addr.present;
        /* Link notifications share this socket. Allow a burst, but keep
           admission bounded even if more notifications keep arriving. */
        if (ready < 0 || batch == 64)
            return 0;
        if (address_events()) {
            address_lost();
            return 0;
        }
    }
}

void address_stop(void)
{
    if (addr.watch >= 0)
        close(addr.watch);
    if (addr.result >= 0)
        close(addr.result);
    if (addr.child) {
        kill(addr.child, SIGKILL);
        waitpid(addr.child, NULL, WNOHANG);
    }
}

void listen_address(int worker)
{
    listen_retry_due = 0; /* Only a still-eligible cooldown can rearm the poll. */
    int present = worker && addr.present;
    if (present != address) {
        address = present;
        netdiag_address(present ? ip() : NULL, RECEIVER_PORT);
        note("listen_address present=%d ip=%s", address, ip());
        if (address)
            l.edge = 1;
    }
}

/* A ready edge or a held dial can outlive the observation that found it. */
void listen_observe(const struct receiver *s, int admit)
{
    if (strcmp(l.gen, s->gen))
        restore(s->gen);
    if (s->ready && !l.ready_seen) {
        l.ready_seen = 1;
        note("listen_ready gen=%s", s->gen);
    }
    if (s->ready && !l.ready)
        l.edge = 1;
    l.ready = s->ready;
    if (s->aap_session == 1 && l.aap_session != 1)
        l.edge = 1;
    l.aap_session = s->aap_session;
    int eligible = l.ready_seen && address && !s->retired && !s->stalled && !s->overflow &&
                   !strcmp(s->pin, "ok") && strcmp(s->why, "blm-init") &&
                   strcmp(s->why, "no-devmgr-registration") && strcmp(s->why, "no-cdrp-registration");
    if (eligible && !l.eligible)
        l.edge = 1;
    l.eligible = eligible;
    long long now = wpp_now_ms();
    if (l.phase == PENDING) {
        if (s->cmd_seq == l.seq) {
            if (!l.warned && now - l.sent >= 8000) {
                note("listen_reply_unknown listen_boot=0 gen=%s", s->gen);
                l.warned = 1;
            }
            return;
        }
        enum listen_phase result = BLOCKED;
        if (s->cmd_seq == l.seq + 1) {
            if (!strcmp(s->reply, "listen-ok"))
                result = CONFIRMED;
            else if (!strcmp(s->reply, "listen-refused:worker-busy")) {
                /* The stock worker never picked up this command. */
                l.attempts--;
                result = WORKER_BUSY;
            } else if (l.attempts < 3 && transient(s))
                result = RETRY;
        }
        note("listen_reply gen=%s reply=%s listen_boot=%d elapsed_ms=%lld", s->gen, s->reply,
             result == CONFIRMED, now - l.sent);
        if (checkpoint(result))
            return;
    }
    int retry = l.phase == RETRY || l.phase == WORKER_BUSY;
    if (retry && s->aap_session == 0)
        return;
    if (!admit || !eligible || (l.phase != FIRST && !retry))
        return;
    int fresh_dial = dial_present && !dial_until;
    int cooldown = l.phase == WORKER_BUSY || (!l.edge && !fresh_dial) ? BUSY_MS : EDGE_MS;
    if (l.sent > INT64_MAX - LONG_HOLD_MS) /* invalid checkpoint timestamp */
        return;
    int64_t due = retry ? l.sent + cooldown : 0;
    int64_t earliest = due > now ? due : now;
    /* A withdrawn request has no outstanding worker. A long-held dial can
       keep trying at most four times a minute. Check the window at the
       earliest possible send so its expiry cannot arm a useless wake. */
    int long_hold = l.phase == WORKER_BUSY && dial_present && dial_until && earliest >= dial_until;
    if (!l.edge && !(retry && (fresh_dial || earliest < dial_until || long_hold)))
        return;
    if (long_hold)
        due = l.sent + LONG_HOLD_MS;
    if (now < due) {
        listen_retry_due = due;
        return;
    }
    long memory = available_kib();
    if (memory < ADMIT_KIB) {
        if (!l.low_memory)
            note("memory_block decision=listen free_buf_cache_kib=%ld", memory);
        l.low_memory = 1;
        return;
    }
    /* An AP or memory wait can precede the first eligible retry. Allow
       the fast cadence across the observed 25 s stock stall. */
    if (retry && fresh_dial)
        dial_until = now + 45000;
    l.low_memory = l.edge = l.warned = 0;
    l.attempts++;
    l.seq = s->cmd_seq;
    l.sent = now;
    if (checkpoint(PENDING))
        return;
    char cmd[64];
    snprintf(cmd, sizeof cmd, "listen %s %u\n", ip(), RECEIVER_PORT);
    if (shim_command(cmd)) {
        checkpoint(l.attempts < 3 ? RETRY : BLOCKED);
        note("listen_unavailable listen_boot=0 gen=%s", s->gen);
    } else
        note("listen_sent gen=%s try=%u", s->gen, l.attempts);
}


/* A cooperative daemon stop can precede an independent SM stop. Acknowledge
   cleanup only after the sole writer's cold command has finished. */
int listen_finish(void)
{
    long long until = wpp_now_ms() + 8000;
    while (l.phase == PENDING) {
        struct receiver s;
        if (!shim_state(&s)) {
            if (s.retired || s.stalled || strcmp(s.gen, l.gen))
                return 0;
            listen_observe(&s, 0);
            if (l.phase != PENDING)
                return 0;
        }
        if (shim_control_gone())
            return 0;
        if (wpp_now_ms() >= until) {
            note("listen_cleanup_unknown gen=%s", l.gen);
            return -1;
        }
        poll(NULL, 0, 100);
    }
    return 0;
}
