/* `waa-daemon --ch-switch-probe IFNAME FREQ COUNT [WAIT_MS]`: ask TI's kernel
 * once for its own AP channel switch and report, in one line, what came back
 * (see chsw.h for the numbers and where they were checked). ap.sh runs it once
 * at an owner's stop with the phone joined (waa/ap/README.md). */
#define _GNU_SOURCE
#include "chsw.h"
#include <errno.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <linux/netlink.h>

#ifndef SOL_NETLINK
#define SOL_NETLINK 270 /* the m3 toolchain's glibc 2.11 headers lack it */
#endif
/* Generic netlink controller (linux/genetlink.h, stable since 2.6.23). */
enum {
    GENL_CTRL = 0x10,
    CTRL_GETFAMILY = 3,
    CTRL_NEWFAMILY = 1,
    CTRL_FAMILY_ID = 1,
    CTRL_FAMILY_NAME = 2,
    CTRL_MCAST_GROUPS = 7,
    CTRL_GRP_NAME = 1,
    CTRL_GRP_ID = 2,
    MSG_ERROR = 2,          /* NLMSG_ERROR */
    F_REQUEST = 1,          /* NLM_F_REQUEST */
    F_ACK = 4,              /* NLM_F_ACK */
    HDR = 16,               /* struct nlmsghdr */
    GENL = 4,               /* struct genlmsghdr */
    TYPE_MASK = 0x3fff,     /* without NLA_F_NESTED / NLA_F_NET_BYTEORDER */
};
enum { SEQ_FAMILY = 1, SEQ_SWITCH = 2 };

static unsigned get16(const uint8_t *p)
{
    return (unsigned)p[0] | (unsigned)p[1] << 8;
}
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)get16(p) | (uint32_t)get16(p + 2) << 16;
}
static void put16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v & 0xffff);
    put16(p + 2, v >> 16);
}
static size_t align4(size_t n)
{
    return (n + 3) & ~(size_t)3;
}

static size_t header(uint8_t *p, size_t len, unsigned type, unsigned flags, uint32_t seq, unsigned cmd,
                     unsigned version)
{
    put32(p, (uint32_t)len);
    put16(p + 4, type);
    put16(p + 6, flags);
    put32(p + 8, seq);
    put32(p + 12, 0); /* the kernel */
    p[16] = (uint8_t)cmd;
    p[17] = (uint8_t)version;
    p[18] = p[19] = 0;
    return HDR + GENL;
}

static size_t attr32(uint8_t *p, unsigned type, uint32_t v)
{
    put16(p, 8);
    put16(p + 2, type);
    put32(p + 4, v);
    return 8;
}

size_t chsw_family_request(uint8_t *buf, size_t cap, uint32_t seq)
{
    static const char name[] = "nl80211";
    size_t len = HDR + GENL + 4 + sizeof name;
    if (cap < len)
        return 0;
    size_t at = header(buf, len, GENL_CTRL, F_REQUEST, seq, CTRL_GETFAMILY, 1);
    put16(buf + at, 4 + sizeof name);
    put16(buf + at + 2, CTRL_FAMILY_NAME);
    memcpy(buf + at + 4, name, sizeof name);
    return len;
}

size_t chsw_switch_request(uint8_t *buf, size_t cap, uint16_t family, uint32_t seq, uint32_t ifindex,
                           uint32_t freq, uint32_t count)
{
    size_t len = HDR + GENL + 4 * 8;
    if (cap < len)
        return 0;
    /* Version 0, as hostapd's libnl sends; the kernel does not check it. */
    size_t at = header(buf, len, family, F_REQUEST | F_ACK, seq, CHSW_CMD_AP_CH_SWITCH, 0);
    at += attr32(buf + at, CHSW_ATTR_IFINDEX, ifindex);
    at += attr32(buf + at, CHSW_ATTR_WIPHY_FREQ, freq);
    at += attr32(buf + at, CHSW_ATTR_CHANNEL_TYPE, CHSW_CHAN_HT20);
    attr32(buf + at, CHSW_ATTR_COUNT, count);
    return len;
}

/* Walks attributes in [p, p + len); calls fn for each well-formed one. */
typedef void (*attr_fn)(unsigned type, const uint8_t *data, size_t len, void *arg);
static void attrs(const uint8_t *p, size_t len, attr_fn fn, void *arg)
{
    size_t at = 0;
    while (len - at >= 4) {
        size_t alen = get16(p + at);
        if (alen < 4 || alen > len - at)
            return;
        fn(get16(p + at + 2) & TYPE_MASK, p + at + 4, alen - 4, arg);
        at += align4(alen);
        if (at > len)
            return;
    }
}

struct group {
    int mlme;
    uint32_t id;
};
static void group_attr(unsigned type, const uint8_t *d, size_t len, void *arg)
{
    struct group *g = arg;
    if (type == CTRL_GRP_NAME && len >= 5 && !memcmp(d, "mlme", 5))
        g->mlme = 1;
    else if (type == CTRL_GRP_ID && len == 4)
        g->id = get32(d);
}
static void groups_attr(unsigned type, const uint8_t *d, size_t len, void *arg)
{
    (void)type;
    struct group g = {0, 0};
    attrs(d, len, group_attr, &g);
    if (g.mlme && g.id)
        *(uint32_t *)arg = g.id;
}
struct family {
    uint16_t id;
    uint32_t mlme;
};
static void family_attr(unsigned type, const uint8_t *d, size_t len, void *arg)
{
    struct family *f = arg;
    if (type == CTRL_FAMILY_ID && len >= 2)
        f->id = (uint16_t)get16(d);
    else if (type == CTRL_MCAST_GROUPS)
        attrs(d, len, groups_attr, &f->mlme);
}

/* Each whole netlink message of a datagram; a length past its end stops the walk. */
typedef int (*msg_fn)(const uint8_t *m, size_t len, void *arg);
static int messages(const uint8_t *buf, size_t len, msg_fn fn, void *arg)
{
    size_t at = 0;
    while (len - at >= HDR) {
        size_t mlen = get32(buf + at);
        if (mlen < HDR || mlen > len - at)
            return -1;
        int rc = fn(buf + at, mlen, arg);
        if (rc != -1)
            return rc;
        at += align4(mlen);
        if (at > len)
            return -1;
    }
    return -1;
}

/* The kernel's answer to seq: 0 or its positive errno; -1 not that answer. */
static int error_of(const uint8_t *m, size_t len, uint32_t seq)
{
    if (get16(m + 4) != MSG_ERROR || len < HDR + 4 || get32(m + 8) != seq)
        return -1;
    int32_t err = (int32_t)get32(m + HDR);
    return err > 0 || err < -4095 ? -1 : -err;
}

struct family_query {
    uint32_t seq;
    struct family f;
};
static int family_msg(const uint8_t *m, size_t len, void *arg)
{
    struct family_query *q = arg;
    int err = error_of(m, len, q->seq);
    if (err > 0)
        return err;
    if (get16(m + 4) != GENL_CTRL || get32(m + 8) != q->seq || len < HDR + GENL || m[16] != CTRL_NEWFAMILY)
        return -1;
    attrs(m + HDR + GENL, len - HDR - GENL, family_attr, &q->f);
    return q->f.id && q->f.mlme ? 0 : ENOENT;
}

int chsw_family_answer(const uint8_t *buf, size_t len, uint32_t seq, uint16_t *family, uint32_t *mlme)
{
    struct family_query q = {seq, {0, 0}};
    int rc = messages(buf, len, family_msg, &q);
    if (!rc) {
        *family = q.f.id;
        *mlme = q.f.mlme;
    }
    return rc;
}

struct watch {
    uint16_t family;
    uint32_t ifindex, freq;
    int acked;
    struct chsw_result *r;
    int64_t sent_at, now;
};
struct event {
    uint32_t ifindex, freq;
};
static void event_attr(unsigned type, const uint8_t *d, size_t len, void *arg)
{
    struct event *e = arg;
    if (len != 4)
        return;
    if (type == CHSW_ATTR_IFINDEX)
        e->ifindex = get32(d);
    else if (type == CHSW_ATTR_WIPHY_FREQ)
        e->freq = get32(d);
}
static int watch_msg(const uint8_t *m, size_t len, void *arg)
{
    struct watch *w = arg;
    int err = error_of(m, len, SEQ_SWITCH);
    if (err >= 0) {
        w->acked = 1;
        w->r->req = err;
    } else if (get16(m + 4) == w->family && len >= HDR + GENL && m[16] == CHSW_CMD_CH_SWITCH_NOTIFY &&
               w->r->event != 1) {
        struct event e = {0, 0};
        attrs(m + HDR + GENL, len - HDR - GENL, event_attr, &e);
        if (e.ifindex == w->ifindex) {
            /* Only the requested frequency completes this switch; another (or none) is 2. */
            w->r->event = e.freq == w->freq ? 1 : 2;
            w->r->event_ms = w->now - w->sent_at;
            w->r->event_freq = e.freq;
        }
    }
    return -1; /* every message of the datagram */
}

static int failed(void)
{
    return errno ? errno : EIO;
}

void chsw_run(const struct chsw_io *io, uint32_t ifindex, uint32_t freq, uint32_t count, int wait_ms,
              struct chsw_result *r)
{
    static uint8_t buf[16384];
    r->sent = r->event = 0;
    r->req = -1;
    r->event_ms = -1;
    r->event_freq = 0;
    int64_t end = io->now(io->ctx) + wait_ms;
    size_t n = chsw_family_request(buf, sizeof buf, SEQ_FAMILY);
    if (io->send(io->ctx, buf, n)) {
        r->req = failed();
        return;
    }
    uint16_t family = 0;
    uint32_t mlme = 0;
    for (;;) {
        int64_t left = end - io->now(io->ctx);
        if (left <= 0)
            return;
        ssize_t got = io->recv(io->ctx, buf, sizeof buf, (int)left);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0) {
            r->req = failed();
            return;
        }
        int rc = got ? chsw_family_answer(buf, (size_t)got, SEQ_FAMILY, &family, &mlme) : -1;
        if (rc > 0) {
            r->req = rc;
            return;
        }
        if (!rc)
            break;
    }
    /* Without the event nobody could tell a switch that never completes
       (its transmit queues stay stopped): no request then. */
    if (io->join(io->ctx, mlme)) {
        r->req = failed();
        return;
    }
    struct watch w = {family, ifindex, freq, 0, r, io->now(io->ctx), 0};
    n = chsw_switch_request(buf, sizeof buf, family, SEQ_SWITCH, ifindex, freq, count);
    if (io->send(io->ctx, buf, n)) {
        r->req = failed();
        return;
    }
    r->sent = 1;
    while (!(w.acked && (r->req || r->event == 1))) {
        int64_t left = end - io->now(io->ctx);
        if (left <= 0)
            return;
        ssize_t got = io->recv(io->ctx, buf, sizeof buf, (int)left);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0)
            return; /* what came so far stands */
        w.now = io->now(io->ctx);
        if (got)
            messages(buf, (size_t)got, watch_msg, &w);
    }
}

int chsw_format(const struct chsw_result *r, char *out, size_t cap)
{
    return snprintf(out, cap, "chsw sent=%d req=%d event=%d event_ms=%lld event_freq=%u", r->sent, r->req,
                    r->event, r->event_ms, r->event_freq);
}

/* ---- the kernel ------------------------------------------------------- */
static int nl_send(void *ctx, const void *buf, size_t len)
{
    /* Never waits for socket space (the receive has its own deadline; the kernel's own
       handling of the request runs inside this call either way). */
    return send(*(int *)ctx, buf, len, MSG_DONTWAIT) == (ssize_t)len ? 0 : -1;
}
static ssize_t nl_recv(void *ctx, void *buf, size_t cap, int timeout_ms)
{
    struct pollfd p = {*(int *)ctx, POLLIN, 0};
    int rc = poll(&p, 1, timeout_ms);
    if (rc <= 0)
        return rc;
    ssize_t n = recv(*(int *)ctx, buf, cap, MSG_DONTWAIT);
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : n;
}
static int nl_join(void *ctx, uint32_t group)
{
    unsigned g = group;
    return setsockopt(*(int *)ctx, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &g, sizeof g);
}
static int64_t nl_now(void *ctx)
{
    (void)ctx;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static long number(const char *s, long lo, long hi)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    return errno || end == s || *end || v < lo || v > hi ? -1 : v;
}

int ch_switch_probe(int argc, char **argv)
{
    if (argc != 5 && argc != 6)
        return 64;
    long freq = number(argv[3], 2412, 2484), count = number(argv[4], 1, 255);
    long wait = argc == 6 ? number(argv[5], 100, 10000) : 2500;
    if (freq < 0 || count < 0 || wait < 0)
        return 64;
    struct chsw_result r = {0, -1, 0, -1, 0};
    unsigned ifindex = if_nametoindex(argv[2]);
    int fd = -1;
    if (!ifindex)
        r.req = failed();
    else if ((fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0x10 /* NETLINK_GENERIC */)) < 0)
        r.req = failed();
    else {
        struct sockaddr_nl local;
        memset(&local, 0, sizeof local);
        local.nl_family = AF_NETLINK;
        if (bind(fd, (struct sockaddr *)&local, sizeof local))
            r.req = failed();
        else {
            struct chsw_io io = {&fd, nl_send, nl_recv, nl_join, nl_now};
            chsw_run(&io, ifindex, (uint32_t)freq, (uint32_t)count, (int)wait, &r);
        }
        close(fd);
    }
    char line[160];
    chsw_format(&r, line, sizeof line);
    puts(line);
    return fflush(stdout) ? 1 : 0;
}
