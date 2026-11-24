/* `waa-daemon --ch-switch-probe IFNAME FREQ COUNT CONTROL PEER|- ADDR:PORT|-`: TI's own AP
 * channel switch, the announcement in the beacon first (chsw.h: why), once, with what came back
 * and what the phone and the projection's connection did around it in one line. ap.sh runs it
 * once per CMU start at an owner's stop with the phone joined (waa/ap/README.md). */
#define _GNU_SOURCE
#include "chsw.h"
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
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

int chsw_element_command(char *out, size_t cap, uint32_t freq, uint32_t count)
{
    /* 2.4 GHz channels 1-13 (channel 14 has no 5 MHz step and is not ours) */
    if (freq < 2412 || freq > 2472 || (freq - 2407) % 5 || count > 255)
        return 0;
    int n = snprintf(out, cap, "SET vendor_elements 250300%02x%02x", (unsigned)(freq - 2407) / 5, (unsigned)count);
    return n > 0 && (size_t)n < cap;
}

int chsw_deadline_ms(uint32_t count)
{
    return CHSW_FLUSH_MS + (int)(count + 2) * CHSW_BEACON_MS + 1000;
}

enum { CTL_MS = 400 };

/* 1 "OK", 0 anything else, -1 no answer */
static int ctl_ok(const struct chsw_io *io, const char *cmd)
{
    char reply[64];
    int n = io->ctl(io->ctx, cmd, reply, sizeof reply, CTL_MS);
    return n < 0 ? -1 : n == 3 && !memcmp(reply, "OK\n", 3);
}

/* One field of hostapd's STATUS, -1 without it. */
static long status_field(const struct chsw_io *io, const char *name)
{
    char reply[2048], want[32];
    reply[0] = '\n'; /* every field starts a line */
    int n = io->ctl(io->ctx, "STATUS", reply + 1, sizeof reply - 1, CTL_MS);
    if (n <= 0 || (size_t)n >= sizeof reply - 1)
        return -1;
    reply[n + 1] = 0;
    int w = snprintf(want, sizeof want, "\n%s=", name);
    const char *at = strstr(reply, want);
    if (!at)
        return -1;
    char *end;
    long v = strtol(at + w, &end, 10);
    return end == at + w || *end != '\n' || v < 0 ? -1 : v;
}

/* The element out and the beacon rebuilt; ieee80211n set back first when hostapd's
   switch event changed it (hostapd 2.6 hostapd_event_ch_switch sets it from the event). */
static void clear_element(const struct chsw_io *io, long ht_start, struct chsw_result *r)
{
    int out = ctl_ok(io, "SET vendor_elements ");
    if (out != 1) {
        /* An UPDATE_BEACON now would put the element back into the beacon. */
        r->clear = 0;
        return;
    }
    if (ht_start >= 0 && r->event) {
        long ht = status_field(io, "ieee80211n");
        if (ht == ht_start)
            r->ht = 1;
        else if (ht >= 0) {
            char cmd[48];
            snprintf(cmd, sizeof cmd, "SET ieee80211n %ld", ht_start);
            r->ht = ctl_ok(io, cmd) == 1 ? 2 : 0;
        }
    }
    r->clear = ctl_ok(io, "UPDATE_BEACON") == 1;
}

void chsw_run(const struct chsw_io *io, const struct chsw_plan *plan, struct chsw_result *r)
{
    static uint8_t buf[16384];
    r->setup = -1;
    r->set = r->update = r->clear = -2;
    r->sent = r->event = 0;
    r->req = r->ht = -1;
    r->req_ms = r->event_ms = -1;
    r->event_freq = r->hostapd_freq = 0;
    char element[64];
    if (!chsw_element_command(element, sizeof element, plan->freq, plan->count)) {
        r->setup = EINVAL;
        return;
    }
    /* nl80211 and its "mlme" group first: without the completion event nobody could tell a
       switch that never completes (its transmit queues stay stopped), so then nothing at all. */
    int64_t end = io->now(io->ctx) + 1000;
    size_t n = chsw_family_request(buf, sizeof buf, SEQ_FAMILY);
    if (io->send(io->ctx, buf, n)) {
        r->setup = failed();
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
            r->setup = failed();
            return;
        }
        int rc = got ? chsw_family_answer(buf, (size_t)got, SEQ_FAMILY, &family, &mlme) : -1;
        if (rc > 0) {
            r->setup = rc;
            return;
        }
        if (!rc)
            break;
    }
    if (io->join(io->ctx, mlme)) {
        r->setup = failed();
        return;
    }
    r->setup = 0;
    long ht_start = status_field(io, "ieee80211n");
    io->idle(io->ctx, plan->lead_ms);
    /* The announcement into the beacon: both answers OK, else the beacon as it was and no request. */
    r->set = ctl_ok(io, element);
    if (r->set == 1)
        r->update = ctl_ok(io, "UPDATE_BEACON");
    if (r->set != 1 || r->update != 1) {
        int out = ctl_ok(io, "SET vendor_elements ");
        r->clear = out == 1 && ctl_ok(io, "UPDATE_BEACON") == 1;
        return;
    }
    /* At once the request: the firmware looks for the element at its next beacon update. */
    n = chsw_switch_request(buf, sizeof buf, family, SEQ_SWITCH, plan->ifindex, plan->freq, plan->count);
    int64_t asked = io->now(io->ctx);
    if (io->send(io->ctx, buf, n)) {
        /* Never reached the kernel: nothing armed, the element out again. */
        r->req = failed();
        clear_element(io, -1, r);
        return;
    }
    r->sent = 1;
    int64_t sent = io->now(io->ctx);
    r->req_ms = sent - asked;
    /* The deadline counts from here: the kernel's TX flush and the firmware command ran
       inside the send. */
    end = sent + chsw_deadline_ms(plan->count);
    struct watch w = {family, plan->ifindex, plan->freq, 0, r, asked, 0};
    while (!(w.acked && (r->req || r->event))) {
        int64_t left = end - io->now(io->ctx);
        if (left <= 0)
            break;
        ssize_t got = io->recv(io->ctx, buf, sizeof buf, (int)left);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0)
            break; /* what came so far stands */
        w.now = io->now(io->ctx);
        if (got)
            messages(buf, (size_t)got, watch_msg, &w);
    }
    if (r->event) {
        /* Command 88 for wlan0: mac80211 has committed the channel and woken the queues; the
           firmware took the element out of its template at the last count. Out of hostapd's
           beacon too, or its next rebuild announces the switch again. */
        /* hostapd reads command 88 from its own socket and takes the channel from it (its STATUS
           then names the new frequency); a beacon rebuilt before that would keep the old DS and HT
           channel. */
        int64_t until = io->now(io->ctx) + 500;
        while (status_field(io, "freq") != (long)r->event_freq && io->now(io->ctx) < until)
            io->idle(io->ctx, 20);
        clear_element(io, ht_start, r);
        long freq = status_field(io, "freq");
        r->hostapd_freq = freq > 0 ? (unsigned)freq : 0;
        io->idle(io->ctx, plan->tail_ms);
    } else if (w.acked && r->req > 0) {
        /* Refused: mac80211 never called the driver, the firmware is not armed by it. Left in,
           the element would announce a switch that never comes. */
        clear_element(io, -1, r);
    }
    /* Accepted (or unanswered) without a completion: nothing more. The firmware may still be
       counting on the element; the stop that follows ends the AP. */
}

int chsw_format(const struct chsw_result *r, char *out, size_t cap)
{
    return snprintf(out, cap,
                    "chsw setup=%d set=%d update=%d sent=%d req=%d req_ms=%lld event=%d event_ms=%lld event_freq=%u "
                    "clear=%d ht=%d hostapd_freq=%u",
                    r->setup, r->set, r->update, r->sent, r->req, r->req_ms, r->event, r->event_ms, r->event_freq,
                    r->clear, r->ht, r->hostapd_freq);
}

/* ---- the measurements ------------------------------------------------- */
void chsw_ping_summary(const struct chsw_pings *p, long long *gap_ms, int *lost)
{
    static int64_t at[CHSW_PINGS];
    int got = 0, sent = p->sent < CHSW_PINGS ? p->sent : CHSW_PINGS;
    for (int i = 0; i < sent; i++)
        if (p->answered[i] >= 0) {
            int64_t t = p->answered[i];
            int j = got++;
            for (; j > 0 && at[j - 1] > t; j--)
                at[j] = at[j - 1];
            at[j] = t;
        }
    int64_t last = p->start, gap = 0;
    for (int i = 0; i < got; i++) {
        if (at[i] - last > gap)
            gap = at[i] - last;
        if (at[i] > last)
            last = at[i];
    }
    if (p->end - last > gap)
        gap = p->end - last;
    *gap_ms = gap;
    *lost = sent - got;
}

static uint16_t checksum(const uint8_t *b, size_t len)
{
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2)
        sum += (uint32_t)b[i] << 8 | b[i + 1];
    if (len & 1)
        sum += (uint32_t)b[len - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

size_t chsw_echo_request(uint8_t *buf, size_t cap, uint16_t id, uint16_t seq)
{
    if (cap < 16)
        return 0;
    memset(buf, 0, 16);
    buf[0] = 8; /* echo request */
    buf[4] = (uint8_t)(id >> 8), buf[5] = (uint8_t)id;
    buf[6] = (uint8_t)(seq >> 8), buf[7] = (uint8_t)seq;
    memcpy(buf + 8, "waa-chsw", 8);
    uint16_t sum = checksum(buf, 16);
    buf[2] = (uint8_t)(sum >> 8), buf[3] = (uint8_t)sum;
    return 16;
}

int chsw_echo_reply(const uint8_t *ip, size_t len, uint16_t id)
{
    if (len < 20 || ip[0] >> 4 != 4)
        return -1;
    size_t hl = (size_t)(ip[0] & 15) * 4;
    if (hl < 20 || len < hl + 8)
        return -1;
    const uint8_t *icmp = ip + hl;
    if (icmp[0] != 0 || icmp[1] != 0 || ((unsigned)icmp[4] << 8 | icmp[5]) != id)
        return -1;
    return (int)((unsigned)icmp[6] << 8 | icmp[7]);
}

/* inet_diag on linux 3.0: TCPDIAG_GETSOCK (18) answers, struct inet_diag_msg (72 bytes: family,
   state, timer, retrans, then sport, dport (network order), src[4], dst[4], ...), then attributes;
   INET_DIAG_INFO (2) holds struct tcp_info: 8 bytes (state, ca_state, retransmits, probes, backoff,
   options, wscale) and u32s from tcpi_rto: last_data_recv is the 12th, total_retrans the 24th. */
enum { DIAG_GETSOCK = 18, DIAG_MSG = 72, DIAG_INFO = 2, MSG_DONE = 3 };
struct diag_query {
    uint32_t ip;
    uint16_t port;
    struct chsw_tcp *t;
    int filled;
};
static void info_attr(unsigned type, const uint8_t *d, size_t len, void *arg)
{
    struct chsw_tcp *t = arg;
    if (type != DIAG_INFO || len < 8 + 4 * 24)
        return;
    t->retransmits = d[2];
    t->backoff = d[4];
    t->last_data_recv = get32(d + 8 + 4 * 11);
    t->total_retrans = get32(d + 8 + 4 * 23);
}
static int diag_msg(const uint8_t *m, size_t len, void *arg)
{
    struct diag_query *q = arg;
    unsigned type = get16(m + 4);
    if (type == MSG_DONE || type == MSG_ERROR)
        return q->filled ? 1 : -2;
    if (type != DIAG_GETSOCK || len < HDR + DIAG_MSG)
        return -1;
    const uint8_t *d = m + HDR;
    uint16_t sport;
    uint32_t src;
    memcpy(&sport, d + 4, 2);
    memcpy(&src, d + 8, 4);
    if (d[0] != AF_INET || sport != q->port || src != q->ip)
        return -1;
    /* the established connection before any other record of the same address */
    if (q->t->found && (q->t->state == 1 || d[1] != 1))
        return -1;
    struct chsw_tcp t = {1, d[1], 0, 0, 0, 0};
    attrs(d + DIAG_MSG, len - HDR - DIAG_MSG, info_attr, &t);
    *q->t = t;
    q->filled = 1;
    return -1;
}

int chsw_tcp_answer(const uint8_t *buf, size_t len, uint32_t local_ip, uint16_t local_port, struct chsw_tcp *t)
{
    struct diag_query q = {local_ip, local_port, t, 0};
    int rc = messages(buf, len, diag_msg, &q);
    return rc == 1 || rc == -2 ? -1 : q.filled;
}

/* ---- the kernel, hostapd and the phone -------------------------------- */
/* While the sequence waits on one descriptor, the pings go out every 20 ms and their answers and
   hostapd's station events are counted. */
enum { PING_MS = 20 };
struct real {
    int nl, ctl, ev, icmp;
    struct sockaddr_in peer;
    uint16_t id;
    int pinging;
    int64_t next_ping;
    struct chsw_pings pings;
    int joined, left; /* AP-STA-CONNECTED, AP-STA-DISCONNECTED */
};

static int64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void take_events(struct real *x)
{
    char msg[512];
    ssize_t n;
    while ((n = recv(x->ev, msg, sizeof msg - 1, MSG_DONTWAIT)) > 0) {
        msg[n] = 0;
        const char *m = msg[0] == '<' && strchr(msg, '>') ? strchr(msg, '>') + 1 : msg;
        if (!strncmp(m, "AP-STA-CONNECTED ", 17))
            x->joined++;
        else if (!strncmp(m, "AP-STA-DISCONNECTED ", 20))
            x->left++;
    }
}

static void take_answers(struct real *x)
{
    uint8_t ip[256];
    ssize_t n;
    while ((n = recv(x->icmp, ip, sizeof ip, MSG_DONTWAIT)) > 0) {
        int seq = chsw_echo_reply(ip, (size_t)n, x->id);
        if (seq >= 0 && seq < x->pings.sent && x->pings.answered[seq] < 0)
            x->pings.answered[seq] = mono_ms();
    }
}

static void ping_due(struct real *x)
{
    int64_t now = mono_ms();
    if (!x->pinging || x->icmp < 0 || now < x->next_ping || x->pings.sent >= CHSW_PINGS)
        return;
    uint8_t req[16];
    size_t n = chsw_echo_request(req, sizeof req, x->id, (uint16_t)x->pings.sent);
    x->pings.answered[x->pings.sent++] = -1;
    /* A full queue (the stopped queues hold the frames) is a ping that is not answered. */
    (void)sendto(x->icmp, req, n, MSG_DONTWAIT, (struct sockaddr *)&x->peer, sizeof x->peer);
    x->next_ping = now + PING_MS;
}

/* Waits up to timeout_ms for fd (none: -1) while pinging; 1 readable, 0 not. */
static int pump(struct real *x, int fd, int timeout_ms)
{
    int64_t end = mono_ms() + timeout_ms;
    for (;;) {
        ping_due(x);
        int64_t now = mono_ms(), wait = end - now;
        if (x->pinging && x->icmp >= 0 && x->pings.sent < CHSW_PINGS && x->next_ping - now < wait)
            wait = x->next_ping - now;
        struct pollfd p[3] = {{fd, POLLIN, 0}, {x->ev, POLLIN, 0}, {x->icmp, POLLIN, 0}};
        int rc = poll(p, 3, wait > 0 ? (int)wait : 0);
        if (rc < 0 && errno != EINTR)
            return 0;
        if (rc > 0) {
            if (p[1].revents)
                take_events(x);
            if (p[2].revents)
                take_answers(x);
            if (fd >= 0 && p[0].revents)
                return 1;
        }
        if (mono_ms() >= end)
            return 0;
    }
}

static int nl_send(void *ctx, const void *buf, size_t len)
{
    /* The kernel's own handling of the request (TX flush, firmware command) runs inside this call. */
    return send(((struct real *)ctx)->nl, buf, len, MSG_DONTWAIT) == (ssize_t)len ? 0 : -1;
}
static ssize_t nl_recv(void *ctx, void *buf, size_t cap, int timeout_ms)
{
    struct real *x = ctx;
    if (!pump(x, x->nl, timeout_ms))
        return 0;
    ssize_t n = recv(x->nl, buf, cap, MSG_DONTWAIT);
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : n;
}
static int nl_join(void *ctx, uint32_t group)
{
    unsigned g = group;
    return setsockopt(((struct real *)ctx)->nl, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &g, sizeof g);
}
static int64_t nl_now(void *ctx)
{
    (void)ctx;
    return mono_ms();
}
static int ctl_cmd(void *ctx, const char *cmd, char *reply, size_t cap, int timeout_ms)
{
    struct real *x = ctx;
    char stale[64];
    while (recv(x->ctl, stale, sizeof stale, MSG_DONTWAIT) > 0) {} /* a late answer to an earlier command */
    size_t len = strlen(cmd);
    if (send(x->ctl, cmd, len, 0) != (ssize_t)len || !pump(x, x->ctl, timeout_ms))
        return -1;
    ssize_t n = recv(x->ctl, reply, cap - 1, MSG_DONTWAIT);
    if (n < 0)
        return -1;
    reply[n] = 0;
    return (int)n;
}
static void real_idle(void *ctx, int ms)
{
    struct real *x = ctx;
    if (!x->pinging) {
        /* the train starts with the lead-in */
        x->pinging = 1;
        x->pings.start = x->next_ping = mono_ms();
    }
    pump(x, -1, ms);
}

static int unix_socket(const char *path)
{
    struct sockaddr_un local = {.sun_family = AF_UNIX}, peer = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof peer.sun_path)
        return -1;
    strcpy(peer.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    /* Linux autobind: a fresh abstract return address, nothing left in the filesystem. */
    if (fd >= 0 && (bind(fd, (struct sockaddr *)&local, (socklen_t)sizeof local.sun_family) ||
                    connect(fd, (struct sockaddr *)&peer, sizeof peer))) {
        close(fd);
        fd = -1;
    }
    return fd;
}

/* hostapd's station events on a socket of their own (ATTACH) */
static int attach(const char *path)
{
    int fd = unix_socket(path);
    char reply[16];
    struct pollfd p = {fd, POLLIN, 0};
    if (fd >= 0 && (send(fd, "ATTACH", 6, 0) != 6 || poll(&p, 1, CTL_MS) <= 0 ||
                    recv(fd, reply, sizeof reply, 0) != 3 || memcmp(reply, "OK\n", 3))) {
        close(fd);
        fd = -1;
    }
    return fd;
}

int chsw_tcp_read(uint32_t local_ip, uint16_t local_port, struct chsw_tcp *t)
{
    memset(t, 0, sizeof *t);
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 4 /* NETLINK_INET_DIAG */);
    if (fd < 0)
        return -1;
    /* struct inet_diag_req (3.0): family, src_len, dst_len, ext, the socket id (48 bytes), states, dbs */
    uint8_t req[HDR + 60];
    memset(req, 0, sizeof req);
    put32(req, sizeof req);
    put16(req + 4, DIAG_GETSOCK);
    put16(req + 6, F_REQUEST | 0x300 /* NLM_F_DUMP */);
    put32(req + 8, 1);
    req[HDR] = AF_INET;
    req[HDR + 3] = 1 << (DIAG_INFO - 1);
    put32(req + HDR + 52, 0xfff & ~(1u << 10)); /* every state but LISTEN */
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    int rc = -1;
    if (sendto(fd, req, sizeof req, 0, (struct sockaddr *)&kernel, sizeof kernel) == (ssize_t)sizeof req) {
        static uint8_t buf[16384];
        int64_t end = mono_ms() + 300;
        for (;;) {
            struct pollfd p = {fd, POLLIN, 0};
            int64_t left = end - mono_ms();
            if (left <= 0 || poll(&p, 1, (int)left) <= 0)
                break;
            ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
            if (n <= 0)
                break;
            if (chsw_tcp_answer(buf, (size_t)n, local_ip, local_port, t) < 0) {
                rc = 0;
                break;
            }
        }
    }
    close(fd);
    return rc;
}

static long number(const char *s, long lo, long hi)
{
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    return errno || end == s || *end || v < lo || v > hi ? -1 : v;
}

static void tcp_word(char *out, size_t cap, const struct chsw_tcp *t, int read)
{
    if (read || !t->found)
        snprintf(out, cap, "-");
    else
        snprintf(out, cap, "%u/%u/%u/%u/%u", t->state, t->retransmits, t->backoff, t->last_data_recv,
                 t->total_retrans);
}

int ch_switch_probe(int argc, char **argv)
{
    if (argc != 8)
        return 64;
    long freq = number(argv[3], 2412, 2472), count = number(argv[4], 1, 255);
    const char *control = argv[5], *peer = argv[6], *conn = argv[7];
    struct real x;
    memset(&x, 0, sizeof x);
    x.nl = x.ctl = x.ev = x.icmp = -1;
    x.id = (uint16_t)getpid();
    x.peer.sin_family = AF_INET;
    struct in_addr local;
    unsigned port = 0;
    char ip[16];
    int with_peer = strcmp(peer, "-") != 0, with_tcp = strcmp(conn, "-") != 0;
    if (freq < 0 || count < 0 || (with_peer && inet_pton(AF_INET, peer, &x.peer.sin_addr) != 1))
        return 64;
    if (with_tcp) {
        const char *colon = strrchr(conn, ':');
        long p = colon ? number(colon + 1, 1, 65535) : -1;
        if (p < 0 || colon - conn >= (long)sizeof ip)
            return 64;
        memcpy(ip, conn, (size_t)(colon - conn));
        ip[colon - conn] = 0;
        if (inet_pton(AF_INET, ip, &local) != 1)
            return 64;
        port = (unsigned)p;
    }
    struct chsw_result r;
    struct chsw_plan plan = {if_nametoindex(argv[2]), (uint32_t)freq, (uint32_t)count, 500, 2000};
    struct chsw_tcp before, after;
    int tcp0 = with_tcp ? chsw_tcp_read(local.s_addr, htons((uint16_t)port), &before) : -1;
    memset(&r, 0, sizeof r);
    r.setup = -1;
    r.set = r.update = r.clear = -2;
    r.req = r.ht = -1;
    r.req_ms = r.event_ms = -1;
    if (!plan.ifindex)
        r.setup = failed();
    else if ((x.ctl = unix_socket(control)) < 0)
        r.setup = failed();
    else if ((x.nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 0x10 /* NETLINK_GENERIC */)) < 0)
        r.setup = failed();
    else {
        struct sockaddr_nl self;
        memset(&self, 0, sizeof self);
        self.nl_family = AF_NETLINK;
        if (bind(x.nl, (struct sockaddr *)&self, sizeof self))
            r.setup = failed();
        else {
            x.ev = attach(control);
            if (with_peer)
                x.icmp = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_ICMP);
            struct chsw_io io = {&x, nl_send, nl_recv, nl_join, nl_now, ctl_cmd, real_idle};
            chsw_run(&io, &plan, &r);
            if (x.pinging) {
                x.pings.end = mono_ms();
                take_answers(&x); /* the last answers that came in time */
            }
            if (x.ev >= 0)
                take_events(&x);
        }
    }
    int tcp1 = with_tcp ? chsw_tcp_read(local.s_addr, htons((uint16_t)port), &after) : -1;
    char line[400], w0[64], w1[64];
    int n = chsw_format(&r, line, sizeof line);
    if (x.ev >= 0)
        n += snprintf(line + n, sizeof line - (size_t)n, " sta_events=%d/%d", x.left, x.joined);
    else
        n += snprintf(line + n, sizeof line - (size_t)n, " sta_events=-");
    if (x.icmp >= 0 && x.pinging) {
        long long gap;
        int lost;
        chsw_ping_summary(&x.pings, &gap, &lost);
        n += snprintf(line + n, sizeof line - (size_t)n, " ping_gap_ms=%lld ping_lost=%d/%d", gap, lost,
                      x.pings.sent);
    } else
        n += snprintf(line + n, sizeof line - (size_t)n, " ping_gap_ms=- ping_lost=-");
    tcp_word(w0, sizeof w0, &before, tcp0);
    tcp_word(w1, sizeof w1, &after, tcp1);
    snprintf(line + n, sizeof line - (size_t)n, " tcp0=%s tcp1=%s", w0, w1);
    for (int *fd = &x.nl; fd <= &x.icmp; fd++)
        if (*fd >= 0)
            close(*fd);
    puts(line);
    return fflush(stdout) ? 1 : 0;
}
