/* What the diagnostic copy of wl12xx.ko adds (CMU TUNE item radio; patches/wl12xx_diag.s), read and
   reported by the daemon. Nothing here runs without that copy: the read-only debugfs node
   ieee80211/<phy>/wl12xx/txdiag_v2 exists only with it.

   - The coexistence gate (firmware word 0x2000991c, bits 11-12): nl80211 testmode (command 45) asks the
     driver for one fixed field; the driver reads it with CMD_READ_MEMORY under its mutex (at least five
     bus operations). A forked worker per wireless session does the netlink exchange (and, with any
     driver, the reads of the driver's debugfs files: fwr_read_file), so a driver that holds its mutex (a
     recovery, a wedged chip) can stall only the worker, never this loop. One request
     at a time. 2 Hz for the gate word while a session streams; the beacon failure streak every 10 s;
     the device clock, last clear and arm once a minute. Each read is timed (send to answer); a read
     over 12 ms or a minute whose p99 is over 8 ms drops the gate to once a minute, and two full streaming
     minutes with a successful quiet gate read bring it back. A completed read of at least 100 ms, a worker
     receive timeout, or a queued request unanswered for 1 s ends sampling for the boot.
     The car's gate reads were 5.960 ms at 81.8 s and 6.364 ms at 189.9 s
     (the latter while both cores were saturated by the CMU TUNE profiler snapshot): under the old 5 ms
     limit those two breaches ended the reads and every later stall row had gate=-. Reads only while the
     latest node record identifies an admitted cached image (witness bits 0x100 or 0x200).
     During a stall the AP failure timer and power-save checks share the same cost limits.
   - The node (every 10 s with driver_state): host residence of frames, the oldest outstanding frame's
     age, completions by outcome, the power-save bitmap with its status serial.
   - What the phone negotiated (one kernel line per successful add-peer), once per association.
   - The one write: once a session on the identified stock chip, the AP failure limit 100 -> 65535 through the
     stock testmode configure (fwread.h FWR_MAXTX_*, daemon README "AP failure limit raised"), read back.
   Rows: fwgate on change and at cost-window ends, txq every five minutes, peer once per association, the gate samples
   inside each stall row, radio_pick once, radio_confirm once a boot. */
#define _GNU_SOURCE
#include "daemon.h"
#include "fwread.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <linux/netlink.h> /* after sys/socket.h: the CMU toolchain's 3.0 headers need sa_family_t */
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

const uint32_t fwr_addr[FWR_FIELDS] = {0x2000991c, 0x80305560, 0x200079a0, 0x20009d14, 0x20007f4c, 0x20007980, 0x20009904,
                                      0x0000de5c, 0x00019318, 0x20009104, 0x20007b28};
const unsigned fwr_width[FWR_FIELDS] = {4, 4, 4, 4, 1, 4, 4, 4, 4, 64, 24};

static unsigned g16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t g32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void p16(uint8_t *p, unsigned v) { p[0] = v & 255; p[1] = v >> 8 & 255; }
static void p32(uint8_t *p, uint32_t v) { p16(p, v & 0xffff); p16(p + 2, v >> 16); }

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
    HDR = 16,               /* struct nlmsghdr */
    GENL = 4,               /* struct genlmsghdr */
    TYPE_MASK = 0x3fff,     /* without NLA_F_NESTED / NLA_F_NET_BYTEORDER */
};

static size_t align4(size_t n)
{
    return (n + 3) & ~(size_t)3;
}

static size_t header(uint8_t *p, size_t len, unsigned type, unsigned flags, uint32_t seq, unsigned cmd,
                     unsigned version)
{
    p32(p, (uint32_t)len);
    p16(p + 4, type);
    p16(p + 6, flags);
    p32(p + 8, seq);
    p32(p + 12, 0); /* the kernel */
    p[16] = (uint8_t)cmd;
    p[17] = (uint8_t)version;
    p[18] = p[19] = 0;
    return HDR + GENL;
}

static size_t family_request(uint8_t *buf, size_t cap, uint32_t seq)
{
    static const char name[] = "nl80211";
    size_t len = HDR + GENL + 4 + sizeof name;
    if (cap < len)
        return 0;
    size_t at = header(buf, len, GENL_CTRL, F_REQUEST, seq, CTRL_GETFAMILY, 1);
    p16(buf + at, 4 + sizeof name);
    p16(buf + at + 2, CTRL_FAMILY_NAME);
    memcpy(buf + at + 4, name, sizeof name);
    return len;
}

/* Walks attributes in [p, p + len); calls fn for each well-formed one. */
typedef void (*attr_fn)(unsigned type, const uint8_t *data, size_t len, void *arg);
static void family_attrs(const uint8_t *p, size_t len, attr_fn fn, void *arg)
{
    size_t at = 0;
    while (len - at >= 4) {
        size_t alen = g16(p + at);
        if (alen < 4 || alen > len - at)
            return;
        fn(g16(p + at + 2) & TYPE_MASK, p + at + 4, alen - 4, arg);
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
        g->id = g32(d);
}
static void groups_attr(unsigned type, const uint8_t *d, size_t len, void *arg)
{
    (void)type;
    struct group g = {0, 0};
    family_attrs(d, len, group_attr, &g);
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
        f->id = (uint16_t)g16(d);
    else if (type == CTRL_MCAST_GROUPS)
        family_attrs(d, len, groups_attr, &f->mlme);
}

/* Each whole netlink message of a datagram; a length past its end stops the walk. */
typedef int (*msg_fn)(const uint8_t *m, size_t len, void *arg);
static int messages(const uint8_t *buf, size_t len, msg_fn fn, void *arg)
{
    size_t at = 0;
    while (len - at >= HDR) {
        size_t mlen = g32(buf + at);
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
    if (g16(m + 4) != MSG_ERROR || len < HDR + 4 || g32(m + 8) != seq)
        return -1;
    int32_t err = (int32_t)g32(m + HDR);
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
    if (g16(m + 4) != GENL_CTRL || g32(m + 8) != q->seq || len < HDR + GENL || m[16] != CTRL_NEWFAMILY)
        return -1;
    family_attrs(m + HDR + GENL, len - HDR - GENL, family_attr, &q->f);
    /* Keep the existing check that the controller names the nl80211 mlme group. */
    return q->f.id && q->f.mlme ? 0 : ENOENT;
}

static int family_answer(const uint8_t *buf, size_t len, uint32_t seq, uint16_t *family)
{
    struct family_query q = {seq, {0, 0}};
    int rc = messages(buf, len, family_msg, &q);
    if (!rc)
        *family = q.f.id;
    return rc;
}

size_t fwr_request(uint8_t *buf, size_t cap, uint16_t family, uint32_t seq, uint32_t phy, unsigned field)
{
    if (field >= FWR_FIELDS || cap < 48)
        return 0;
    memset(buf, 0, 48);
    p32(buf, 48);
    p16(buf + 4, family);
    p16(buf + 6, 1); /* NLM_F_REQUEST */
    p32(buf + 8, seq);
    buf[16] = FWR_TESTMODE;
    p16(buf + 20, 8), p16(buf + 22, 1), p32(buf + 24, phy);       /* NL80211_ATTR_WIPHY */
    p16(buf + 28, 20), p16(buf + 30, 69 | 0x8000);                 /* NL80211_ATTR_TESTDATA, nested */
    p16(buf + 32, 8), p16(buf + 34, 1), p32(buf + 36, 2);          /* WL1271_TM_ATTR_CMD_ID: interrogate */
    p16(buf + 40, 8), p16(buf + 42, 4), p32(buf + 44, FWR_SEL0 + field); /* WL1271_TM_ATTR_IE_ID */
    return 48;
}

/* the one attribute of type want in [p, p+len): its payload; NULL when absent, repeated or malformed */
static const uint8_t *attr(const uint8_t *p, size_t len, unsigned want, size_t *n)
{
    const uint8_t *hit = NULL;
    size_t at = 0;
    while (at < len) {
        if (len - at < 4)
            return NULL;
        size_t a = g16(p + at);
        if (a < 4 || a > len - at)
            return NULL;
        if ((g16(p + at + 2) & 0x3fff) == want) {
            if (hit)
                return NULL;
            hit = p + at + 4;
            *n = a - 4;
        }
        at += (a + 3) & ~(size_t)3;
    }
    return hit;
}

/* The copy's answer to seq for field: 0 and *data (command 10's echo, the bytes from +12); 1 not that answer;
   the kernel's negative errno */
static int testdata(const uint8_t *buf, size_t len, uint16_t family, uint32_t seq, unsigned field, const uint8_t **data)
{
    if (field >= FWR_FIELDS || len < 20)
        return 1;
    size_t mlen = g32(buf);
    if (mlen < 16 || mlen > len || g32(buf + 8) != seq)
        return 1;
    if (g16(buf + 4) == 2) { /* NLMSG_ERROR */
        if (mlen < 20)
            return 1;
        int err = (int)g32(buf + 16);
        return err < 0 ? err : 1;
    }
    if (g16(buf + 4) != family || mlen < 20 || buf[16] != FWR_TESTMODE)
        return 1;
    size_t n, m;
    const uint8_t *td = attr(buf + 20, mlen - 20, 69, &n);
    const uint8_t *d = td ? attr(td, n, 3, &m) : NULL;
    if (!d || m != FWR_DATA_LEN || g16(d) != 10 || g16(d + 2) != 1 || g32(d + 4) != fwr_addr[field] ||
        g32(d + 8) != fwr_width[field])
        return 1;
    *data = d;
    return 0;
}

size_t fwr_maxtx_request(uint8_t *buf, size_t cap, uint16_t family, uint32_t seq, uint32_t phy, unsigned role,
                         unsigned limit)
{
    if (cap < 64 || role > 255 || limit > 65535)
        return 0;
    memset(buf, 0, 64);
    p32(buf, 64);
    p16(buf + 4, family);
    p16(buf + 6, 5); /* NLM_F_REQUEST | NLM_F_ACK: the configure branch answers nothing of its own */
    p32(buf + 8, seq);
    buf[16] = FWR_TESTMODE;
    p16(buf + 20, 8), p16(buf + 22, 1), p32(buf + 24, phy);  /* NL80211_ATTR_WIPHY */
    p16(buf + 28, 36), p16(buf + 30, 69 | 0x8000);            /* NL80211_ATTR_TESTDATA, nested */
    p16(buf + 32, 8), p16(buf + 34, 1), p32(buf + 36, 3);     /* WL1271_TM_ATTR_CMD_ID: configure */
    p16(buf + 40, 8), p16(buf + 42, 4), p32(buf + 44, FWR_MAXTX_IE); /* WL1271_TM_ATTR_IE_ID (u32, first byte) */
    p16(buf + 48, 16), p16(buf + 50, 3);                      /* WL1271_TM_ATTR_DATA: the stock body */
    buf[60] = (uint8_t)role;
    p16(buf + 62, limit);
    return 64;
}

int fwr_ack(const uint8_t *buf, size_t len, uint32_t seq)
{
    if (len < HDR + 4)
        return 1;
    size_t mlen = g32(buf);
    if (mlen < HDR + 4 || mlen > len)
        return 1;
    int err = error_of(buf, mlen, seq);
    return err < 0 ? 1 : -err;
}

int fwr_maxtx_block(const uint8_t *buf, size_t len, uint16_t family, uint32_t seq, unsigned *role, unsigned *limit,
                    unsigned *peers)
{
    const uint8_t *d;
    int rc = testdata(buf, len, family, seq, FWR_HOLD, &d);
    if (rc)
        return rc;
    *role = d[12];
    *limit = g16(d + 14);
    *peers = d[22];
    return 0;
}

int fwr_reply(const uint8_t *buf, size_t len, uint16_t family, uint32_t seq, unsigned field, uint32_t *value)
{
    const uint8_t *d;
    int rc = testdata(buf, len, family, seq, field, &d);
    if (rc)
        return rc;
    if (field == FWR_HOLD) {
        /* 7.3.10.0.142 AP: 0x25cd0 clears the armed flag and starts a one-second
           timer, 0x25dec clears its handle. Removal (0x25ed4) can leave a stale
           handle with the flag set. Only attribute a hold with one peer. */
        const uint8_t *p = d + 12;
        if (p[10] != 1)
            return -ENODATA;
        unsigned slot = 0;
        for (unsigned i = 1; i <= 8; i++) {
            if (!p[16 + i] && g32(p + 28 + 4 * i)) {
                if (slot)
                    return -ENODATA;
                slot = i;
            }
        }
        *value = (g16(p + 2) << 8) | slot;
        return 0;
    }
    if (field == FWR_PS_TX) {
        /* 7.3.10.0.142 AP: 0xe71e registers a station, 0xddf0 checks the
           registration before changing eligibility. PS-Poll can allow one
           frame even when the power-save bit stays set. Only slots 1..8. */
        const uint8_t *p = d + 12;
        unsigned eligible = g32(p) & 0x1fe, peers = g32(p + 20) & 0x1fe;
        if (!peers || (peers & (peers - 1)) || (eligible & ~peers))
            return -ENODATA;
        *value = 2u * __builtin_ctz(peers) + (eligible != 0);
        return 0;
    }
    *value = fwr_width[field] == 1 ? d[12] : g32(d + 12);
    return 0;
}

int fwr_diag_parse(const uint8_t *b, size_t len, struct fwr_diag *d)
{
    if (len != FWR_DIAG_LEN || memcmp(b, "WTR2", 4))
        return -1;
    uint32_t w[33];
    for (unsigned i = 0; i < 33; i++)
        w[i] = g32(b + 4 * i);
    d->ps = w[1], d->now = w[2], d->feat = w[3], d->serial = w[4], d->serial_at = w[5], d->epoch = w[6];
    d->n = w[7], d->sum_lo = w[8], d->sum_hi = w[9], d->max = w[10], d->invalid = w[11], d->acks = w[12];
    d->worst = w[13];
    memcpy(d->bucket, w + 14, sizeof d->bucket);
    d->res_lo = w[24], d->res_hi = w[25], d->res_max = w[26], d->res_worst = w[27], d->oldest = w[28];
    d->air_lo = w[29], d->air_hi = w[30], d->air_max = w[31], d->rate = w[32];
    return 0;
}

int fwr_peer_parse(const char *log, size_t len, struct fwr_peer *p)
{
    static const char key[] = "waa_peer hlid=";
    const char *last = NULL;
    for (size_t i = 0; i + sizeof key - 1 <= len; i++)
        if (!memcmp(log + i, key, sizeof key - 1))
            last = log + i;
    if (!last)
        return -1;
    char line[96];
    size_t n = (size_t)(log + len - last) < sizeof line - 1 ? (size_t)(log + len - last) : sizeof line - 1;
    memcpy(line, last, n);
    line[n] = 0;
    unsigned ac, hlid, aid, sp, wmm;
    if (sscanf(line, "waa_peer hlid=%u aid=%u ac_bytes=%8x sp=%u wmm=%u", &hlid, &aid, &ac, &sp, &wmm) != 5 ||
        hlid > 255 || aid > 255 || sp > 255 || wmm > 255)
        return -1;
    p->hlid = hlid, p->aid = aid, p->sp = sp, p->wmm = wmm;
    for (unsigned i = 0; i < 4; i++)
        p->ac[i] = ac >> (8 * i) & 255;
    return 0;
}

/* A soft breach (a slow read or a slow minute) backs off to one read a minute and recovers after quiet
   minutes; only a hard breach (a read the driver held for FWR_HARD_US, or no answer in FWR_TIMEOUT_MS)
   stops the reads for the boot. A slow read under a saturated core must not cost the rest of the drive
   its gate samples. */
static int breach(struct fwr_cost *c, const char *why, int hard)
{
    c->mode = hard ? FWR_OFF : FWR_SLOW;
    c->quiet = 0;
    c->minute_breach = 1;
    snprintf(c->why, sizeof c->why, "%s", why);
    return 1;
}

int fwr_cost_read(struct fwr_cost *c, int64_t us, int timeout)
{
    if (c->mode == FWR_OFF)
        return 0;
    if (us >= 0) {
        if (c->n < FWR_KEEP)
            c->us[c->n] = (unsigned)us;
        c->n++;
        if ((unsigned)us > c->max_us)
            c->max_us = (unsigned)us;
    }
    if (timeout)
        return breach(c, "timeout", 1);
    return us > FWR_MAX_US ? breach(c, "slow", us >= FWR_HARD_US) : 0;
}

static int by_us(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : x > y;
}

int fwr_cost_minute(struct fwr_cost *c, unsigned *p99, unsigned *max, int full_with_gate)
{
    unsigned k = c->n < FWR_KEEP ? c->n : FWR_KEEP;
    *p99 = 0;
    *max = c->max_us;
    if (k) {
        qsort(c->us, k, sizeof *c->us, by_us);
        *p99 = c->us[(k * 99 + 99) / 100 - 1];
    }
    int b = c->mode != FWR_OFF && *p99 > FWR_P99_US && !c->minute_breach ? breach(c, "p99", 0) : 0;
    /* Recovery needs two FULL streaming minutes with a successful timed gate read: an empty minute, a
       partial one, a session-end row or a minute without a gate read neither advances nor resets it. */
    if (!c->minute_breach && full_with_gate && c->mode == FWR_SLOW && ++c->quiet >= FWR_RECOVER_MINUTES)
        c->mode = FWR_FAST, c->quiet = 0;
    c->n = c->max_us = 0;
    c->minute_breach = 0;
    return b;
}

void fwr_gate_sample(struct fwr_gate *g, long long at, int ok, uint32_t word)
{
    if (!ok) {
        g->err++;
        g->last = -1; /* the time until the next answer is unknown */
        return;
    }
    int s = word >> 11 & 3;
    g->n++;
    g->bits |= (unsigned)s;
    g->set += s != 0;
    if (g->last >= 0) {
        if (g->last)
            g->set_ms += at - g->last_at;
        g->edges += !s != !g->last;
    }
    g->last = s;
    g->last_at = at;
}

/* ---------------------------------------------------------------- the daemon side */
/* A request: a field (netlink), or FWR_FILE followed by a path (a debugfs file the driver serves under its mutex:
   driver_state, txdiag_v2, fw-statistics); the answer of a file carries its bytes after it (rc of them). */
enum { FWR_FILE = 0xff, FWR_GATE_MODE, FWR_STATE, FWR_MAXTX };
struct req {
    uint32_t field, seq, cap;
};
/* FWR_MAXTX's outcome (rep.rc): the limit set and read back; already ours; left alone (not exactly one registered
   peer, a limit that is not the driver's 100, the block unreadable, a role the driver cannot have made); failed
   after the command (refused or unanswered, or not read back) */
enum { MAXTX_SET, MAXTX_ALREADY, MAXTX_SKIP_PEER, MAXTX_SKIP_LIMIT, MAXTX_SKIP_READ, MAXTX_SKIP_ROLE,
       MAXTX_FAIL_ACK, MAXTX_FAIL_READBACK };
enum { MAXTX_ROLE_MAX = 5 }; /* the stock driver's role ids: wl12xx_cmd_role_enable 0x7d94-0x7db0 (0..5) */
#define MAXTX_UNKNOWN 0xffffffffu
struct rep {
    uint32_t field, seq;
    int32_t rc;
    uint32_t value, us;
    int64_t at;
    int32_t err;                /* FWR_MAXTX: the kernel's errno behind a skip or failure */
    uint32_t role, was, after;  /* FWR_MAXTX: the block's role, its limit before and after (MAXTX_UNKNOWN) */
};
enum { RING_N = 64, TXQ_MINUTES = 5, GATE_COST_MINUTES = 10 };
enum { ID_ATTEMPTS = 3 };
enum { HISTORY_BINS = 32, BIN_TICKS = 64, HISTORY_LEN = 136 + HISTORY_BINS * 48,
       RUN_LEN = HISTORY_LEN + 4 + HISTORY_BINS * 2 };
struct history_bin {
    uint32_t tag, good[2], result, serial, status_tick, ps, oldest, detail[4];
};
struct history_read {
    long long at;
    uint32_t tick;
    struct history_bin bin[HISTORY_BINS];
    int have_runs;
    uint16_t run[HISTORY_BINS];
};
static struct {
    int on, fd, stuck, ready, want, gate_on, retry_on_health; /* want: a worker is due (it waits for the previous one to be reaped) */
    pid_t pid;
    uint32_t phy;
    char node[PATH_MAX];
    int out;            /* a request without an answer yet */
    unsigned out_field;
    uint32_t seq, out_seq;
    uint32_t file_seq, late; /* the file read waiting for its answer; one given up (its answer is dropped) */
    int file_n;              /* that read's answer: bytes, -1 unreadable, -2 none yet */
    char *file_buf;
    size_t file_cap;
    long long sent_at, next_streak;
    enum { PROBE_NONE, PROBE_HOLD, PROBE_QUEUED, PROBE_PS } probe;
    long long hold_from, ptx_from;
    uint32_t state_seq;
    int state_n;
    char state[FWR_FILE_MAX];
    unsigned queue;     /* bit per field due once (the minute's set) */
    struct fwr_cost cost;
    struct fwr_gate gate;
    unsigned asked, timeouts, streak_max, streak_n;
    unsigned shown_gate[5], cost_minutes, cost_max;
    int have_gate;
    long long field_at[FWR_FIELDS];
    uint32_t field_v[FWR_FIELDS];
    int field_ok[FWR_FIELDS];
    struct { long long at; char c; } ring[RING_N];
    unsigned rh, rn;
    /* node: the minute's records */
    unsigned means[TXQ_MINUTES * 6 + 2], nmeans, n, buckets[10], res_max, old_max, reads, bad, minutes;
    /* Twelve normal reads cover the previous minute, its boundary and a long stall. */
    struct history_read history[12];
    unsigned history_next;
    unsigned run_bins, run9;
    int node_missing;
    struct fwr_diag last;
    int have_last;
    long long last_at;
    uint32_t serial0;
    int serial0_set;
    int maxtx; /* the AP failure limit was asked for in this session */
} fr = {.fd = -1, .gate = {.last = -1}};
static int maxtx_off; /* a command the chip refused or did not keep: not sent again this boot */
static int pick_loaded, pick_logged, pick_diag, confirmed, image_legacy, image_mismatch;
static enum fwr_image image_claim;
static unsigned image_seen, image_failed, id_attempts[2];
static int image_admitted; /* latest node sample matched the selector; retained for the end reread */
static unsigned pick_reported;
static unsigned pick_witness;
static uint32_t image_words[2];
static char confirm_sta[64];
static long long confirm_prev[2];
static char pick_line[192]; /* widest launcher report: 182 bytes including newline and NUL */
static const char *pick_retired = "-";
static void pick_load(void);
static void pick_log(void);

enum fwr_image_status fwr_image_check(enum fwr_image claim, unsigned seen, const uint32_t words[2])
{
    /* Chip signatures: git show 98b3038b:PHASE1_KO.md, line 174. Each word excludes all
       images that cannot contain that word, even before the other arrives. */
    if (claim == PICK_UNKNOWN)
        return IMAGE_PENDING;
    if (((seen & 1) && words[0] != (claim == PICK_PSI ? 0xb8caf000u : 0x80caf080u)) ||
        ((seen & 2) && words[1] != (claim == PICK_TIM ? 0x800ea909u : 0xd0582801u)))
        return IMAGE_MISMATCH;
    return seen == 3 ? IMAGE_VERIFIED : IMAGE_PENDING;
}

static int fallback_ready(void)
{
    return image_failed && (image_seen | image_failed) == 3 && image_admitted;
}

static void pick_answer(const struct rep *r)
{
    if (r->field < FWR_ID_PSI || r->field > FWR_ID_TIM)
        return;
    unsigned i = r->field - FWR_ID_PSI;
    if (!r->rc) {
        image_words[i] = r->value;
        image_seen |= 1u << i;
        if (fwr_image_check(image_claim, image_seen, image_words) == IMAGE_MISMATCH)
            fwr_reject_firmware();
    } else if (id_attempts[i] >= ID_ATTEMPTS) {
        image_failed |= 1u << i;
    }
    if (image_mismatch || (image_seen | image_failed) == 3)
        pick_log();
}
/* the previous worker, killed: it waited in the kernel (mutex_lock is uninterruptible, so SIGKILL takes effect
   only when the driver lets it go). No new worker until it is reaped: one worker at a time, one PID to keep. */
static pid_t unreaped;
static long long pass_deadline;
static int health_pass;

static void reap(void)
{
    if (unreaped <= 0)
        return;
    pid_t p = waitpid(unreaped, NULL, WNOHANG);
    if (p > 0 || (p < 0 && errno == ECHILD))
        unreaped = 0;
}

static long long mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/* The worker: the only process that waits in the kernel for the driver. netlink: the copy's testmode reads too. */
/* The coordinator starts a fresh budget at each loop pass and reaps even
   when it has no session. The separate worker clock measures driver cost. */
void fwr_begin_pass(int health)
{
    pass_deadline = 0;
    health_pass = health;
    if (health)
        reap();
}

/* One request to the kernel and its answer: each kernel message goes to fn until one is ours (fn's rc != 1).
   -EIO when it cannot be sent or no answer of ours came in four messages; -ETIMEDOUT after the socket's 1 s. */
typedef int (*reply_fn)(const uint8_t *buf, size_t len, void *arg);
static int exchange(int nl, uint8_t *buf, size_t cap, size_t n, reply_fn fn, void *arg)
{
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    if (!n || sendto(nl, buf, n, 0, (struct sockaddr *)&kernel, sizeof kernel) != (ssize_t)n)
        return -EIO;
    for (int tries = 0; tries < 4; tries++) {
        struct sockaddr_nl from;
        socklen_t fl = sizeof from;
        ssize_t got = recvfrom(nl, buf, cap, 0, (struct sockaddr *)&from, &fl);
        if (got < 0)
            return errno == EAGAIN || errno == EWOULDBLOCK ? -ETIMEDOUT : -errno;
        if (fl < sizeof from || from.nl_pid != 0)
            continue; /* not the kernel */
        int rc = fn(buf, (size_t)got, arg);
        if (rc != 1)
            return rc;
    }
    return -EIO;
}
struct field_arg {
    uint16_t family;
    uint32_t seq;
    unsigned field;
    uint32_t *value;
};
static int field_fn(const uint8_t *buf, size_t len, void *arg)
{
    struct field_arg *a = arg;
    return fwr_reply(buf, len, a->family, a->seq, a->field, a->value);
}
struct block_arg {
    uint16_t family;
    uint32_t seq;
    unsigned role, limit, peers;
};
static int block_fn(const uint8_t *buf, size_t len, void *arg)
{
    struct block_arg *b = arg;
    return fwr_maxtx_block(buf, len, b->family, b->seq, &b->role, &b->limit, &b->peers);
}
static int ack_fn(const uint8_t *buf, size_t len, void *arg)
{
    return fwr_ack(buf, len, *(uint32_t *)arg);
}

/* Read the AP failure block; only over the driver's own 100 and with a registered peer, send the limit with the role
   the chip holds (a role the chip does not know costs a recovery: wl1271_cmd_send 0x7cc4), then read it back. */
static void maxtx_apply(int nl, uint16_t family, uint32_t *seq, uint32_t phy, uint8_t *buf, size_t cap, struct rep *r)
{
    struct block_arg b = {family, ++*seq, 0, 0, 0};
    r->role = r->was = r->after = MAXTX_UNKNOWN;
    int rc = exchange(nl, buf, cap, fwr_request(buf, cap, family, b.seq, phy, FWR_HOLD), block_fn, &b);
    if (rc) {
        r->rc = MAXTX_SKIP_READ, r->err = rc;
        return;
    }
    r->role = b.role, r->was = r->after = b.limit;
    if (b.limit == FWR_MAXTX_LIMIT) {
        r->rc = MAXTX_ALREADY;
        return;
    }
    /* the one phone of a wireless session (the copy's hold read asks the same), a role the driver can have made */
    if (b.limit != FWR_MAXTX_STOCK || b.peers != 1 || b.role > MAXTX_ROLE_MAX) {
        r->rc = b.limit != FWR_MAXTX_STOCK ? MAXTX_SKIP_LIMIT : b.peers != 1 ? MAXTX_SKIP_PEER : MAXTX_SKIP_ROLE;
        return;
    }
    uint32_t s = ++*seq;
    rc = exchange(nl, buf, cap, fwr_maxtx_request(buf, cap, family, s, phy, b.role, FWR_MAXTX_LIMIT), ack_fn, &s);
    if (rc) {
        r->rc = MAXTX_FAIL_ACK, r->err = rc, r->after = MAXTX_UNKNOWN;
        return;
    }
    unsigned role = b.role;
    b.seq = ++*seq;
    rc = exchange(nl, buf, cap, fwr_request(buf, cap, family, b.seq, phy, FWR_HOLD), block_fn, &b);
    r->after = rc ? MAXTX_UNKNOWN : b.limit;
    r->err = rc;
    r->rc = !rc && b.limit == FWR_MAXTX_LIMIT && b.role == role ? MAXTX_SET : MAXTX_FAIL_READBACK;
}

static void worker(int fd, uint32_t phy, int netlink)
{
    int nl = netlink ? socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, 16 /* NETLINK_GENERIC */) : -1;
    struct sockaddr_nl me = {.nl_family = AF_NETLINK}, kernel = {.nl_family = AF_NETLINK};
    struct timeval limit = {.tv_sec = FWR_TIMEOUT_MS / 1000, .tv_usec = FWR_TIMEOUT_MS % 1000 * 1000};
    uint8_t buf[2048];
    uint16_t family = 0;
    uint32_t seq = 1;
    if (nl >= 0 && !bind(nl, (struct sockaddr *)&me, sizeof me) &&
        !setsockopt(nl, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit)) {
        size_t n = family_request(buf, sizeof buf, seq);
        if (n && sendto(nl, buf, n, 0, (struct sockaddr *)&kernel, sizeof kernel) == (ssize_t)n) {
            ssize_t got = recv(nl, buf, sizeof buf, 0);
            if (got <= 0 || family_answer(buf, (size_t)got, seq, &family))
                family = 0;
        }
    }
    static union {
        struct req q;
        char raw[sizeof(struct req) + PATH_MAX + 1];
    } in;
    static char out[sizeof(struct rep) + FWR_FILE_MAX];
    int gate_on = 0;
    int64_t next_gate = 0;
    for (;;) {
        ssize_t got = 0;
        int64_t now = wpp_now_ms();
        struct req q = {FWR_GATE, 0, 0};
        /* An overdue sample still yields to a queued command, especially
           the breaker disabling the sampler after a slow read. */
        struct pollfd p = {fd, POLLIN, 0};
        int rc = poll(&p, 1, !gate_on ? -1 : now < next_gate ? (int)(next_gate - now) : 0);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (rc > 0) {
            got = read(fd, &in, sizeof in - 1);
            if (got < (ssize_t)sizeof in.q)
                break;
            q = in.q;
        }
        if (q.field == FWR_GATE_MODE) {
            gate_on = q.cap != 0;
            next_gate = wpp_now_ms();
            continue;
        }
        if (!q.seq) {
            now = wpp_now_ms();
            if (now < next_gate)
                continue;
            next_gate = now + 500;
        }
        struct rep r = {.field = q.field, .seq = q.seq, .rc = -ENOENT, .at = wpp_now_ms()};
        size_t extra = 0;
        if (q.field == FWR_FILE || q.field == FWR_STATE) {
            in.raw[got] = 0;
            int n = read_text(in.raw + sizeof q, out + sizeof r, q.cap < FWR_FILE_MAX ? q.cap : FWR_FILE_MAX);
            r.rc = n;
            extra = n > 0 ? (size_t)n : 0;
        } else if (q.field == FWR_MAXTX) {
            long long t0 = mono_us();
            if (family)
                maxtx_apply(nl, family, &seq, phy, buf, sizeof buf, &r);
            else
                r.rc = MAXTX_SKIP_READ, r.err = -ENOENT, r.role = r.was = r.after = MAXTX_UNKNOWN;
            long long dt = mono_us() - t0;
            r.us = dt > 0 ? (uint32_t)dt : 0;
        } else if (family) {
            struct field_arg a = {family, ++seq, q.field, &r.value};
            long long t0 = mono_us();
            r.rc = exchange(nl, buf, sizeof buf, fwr_request(buf, sizeof buf, family, seq, phy, q.field), field_fn, &a);
            long long dt = mono_us() - t0;
            r.us = dt > 0 ? (uint32_t)dt : 0;
            if (q.field == FWR_HOLD || q.field == FWR_PS_TX)
                r.at = wpp_now_ms(); /* bracket the read through completion, before the loop collects it */
        }
        memcpy(out, &r, sizeof r);
        if (send(fd, out, sizeof r + extra, MSG_DONTWAIT | MSG_NOSIGNAL) != (ssize_t)(sizeof r + extra) &&
            (q.seq || (errno != EAGAIN && errno != EWOULDBLOCK)))
            break; /* a quiet coordinator can skip a periodic sample */
    }
    _exit(0);
}

static void ring_put(long long at, char c)
{
    fr.ring[fr.rh].at = at;
    fr.ring[fr.rh].c = c;
    fr.rh = (fr.rh + 1) % RING_N;
    if (fr.rn < RING_N)
        fr.rn++;
}

/* Nothing of the daemon's stays open in the worker (a listener, the PTY, a pipe): a descriptor the daemon closes
   is closed for good even while the worker waits in the kernel. */
void close_inherited(int keep)
{
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > 4096)
        max = 4096;
    for (int fd = 0; fd < max; fd++)
        if (fd != keep)
            close(fd);
}

static void worker_start(void)
{
    reap();
    if (unreaped || (fr.retry_on_health && !health_pass))
        return;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) {
        fr.retry_on_health = 1;
        return;
    }
    pid_t parent = getpid();
    pid_t p = fork();
    if (!p) {
        close_inherited(sv[1]);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
            _exit(1);
        worker(sv[1], fr.phy, fr.on);
    }
    close(sv[1]);
    if (p < 0) {
        close(sv[0]);
        fr.retry_on_health = 1;
        return;
    }
    fr.retry_on_health = 0;
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    fr.want = 0;
    fr.pid = p;
    fr.fd = sv[0];
}

void fwr_session_start(const char *debugfs, const char *phy)
{
    fwr_session_end();
    pick_load();
    image_admitted = image_legacy = 0;
    if (!debugfs || !*debugfs || !phy) {
        pick_log();
        return;
    }
    snprintf(fr.node, sizeof fr.node, "%s/ieee80211/%s/wl12xx/txdiag_v2", debugfs, phy);
    char path[PATH_MAX], text[32];
    snprintf(path, sizeof path, "%s/%s/index", setting("WAA_IEEE80211_SYS", "/sys/class/ieee80211"), phy);
    /* the copy's own reads and rows only with its node (the stock driver has none) and the phy's index; the
       worker serves every wireless session with debugfs (the driver's files: fwr_read_file) */
    char parent[PATH_MAX];
    snprintf(parent, sizeof parent, "%s/ieee80211/%s/wl12xx", debugfs, phy);
    int dir = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int node = -1;
    if (dir >= 0) {
        node = faccessat(dir, "txdiag_v2", R_OK, 0);
        fr.node_missing = node && errno == ENOENT;
        image_legacy = fr.node_missing && !image_seen && !image_mismatch;
        close(dir);
    }
    if (!node && read_text(path, text, sizeof text) > 0) {
        fr.phy = (uint32_t)strtoul(text, NULL, 10);
        fr.on = 1;
    }
    fr.want = 1;
    worker_start();
    if (!fr.on || image_claim == PICK_UNKNOWN || image_seen == 3)
        pick_log();
    if (!fr.on)
        return;
    fr.next_streak = 0;
    /* A reconnect in SLOW must take its first slow probe at once, not wait for the next minute row. */
    fr.queue = 1u << FWR_CLOCK | 1u << FWR_CLEAR | 1u << FWR_ARM |
               (fr.cost.mode == FWR_SLOW ? 1u << FWR_GATE : 0);
    fwr_diag_sample(wpp_now_ms());
}

static void txq_row(void);
void fwr_session_end(void)
{
    if (fr.want || fr.fd >= 0)
        pick_log();
    confirm_sta[0] = 0;
    if (fr.on && (fr.reads || fr.bad))
        txq_row(); /* the minutes since the last txq row */
    if (fr.fd >= 0)
        close(fr.fd); /* the worker reads EOF and ends (or is killed with us if it waits in the kernel) */
    reap();
    if (fr.pid > 0) {
        kill(fr.pid, SIGKILL);
        /* never wait here: a worker blocked on the driver's mutex dies only when the kernel returns; no worker
           starts while one is unreaped, so this one is the only one */
        unreaped = fr.pid;
        reap();
    }
    struct fwr_cost keep = fr.cost; /* the breaker holds for the boot */
    memset(&fr, 0, sizeof fr);
    fr.cost = keep;
    fr.fd = -1;
    fr.gate.last = -1;
    fr.state_n = -1;
}

/* Write a notice only when the read changes the mode. The cost window keeps the largest read. */
static void cost_answer(int64_t us, int timeout)
{
    int before = fr.cost.mode;
    if (fwr_cost_read(&fr.cost, us, timeout) && fr.cost.mode != before) {
        const char *mode = fr.cost.mode == FWR_OFF ? "off" : "1min";
        if (timeout)
            note("fwread breach=%s mode=%s", fr.cost.why, mode);
        else
            note("fwread breach=%s read_us=%u mode=%s", fr.cost.why, (unsigned)us, mode);
    }
}

/* Once a session, ahead of the minute's reads: the chip identified as the stock 7.3.10.0.142 the analysis covers
   (both signature words), a copy that reads the hold block (node feature 4), reads not stopped for the boot. */
static int maxtx_due(void)
{
    return !fr.maxtx && !maxtx_off && image_claim == PICK_STOCK && !image_mismatch &&
           fwr_image_check(image_claim, image_seen, image_words) == IMAGE_VERIFIED && fr.have_last &&
           (fr.last.feat & 4) && fr.cost.mode != FWR_OFF;
}

static void cost_answer(int64_t us, int timeout);
/* late: the answer came after the coordinator's 1 s and its timeout row */
static void maxtx_row(const struct rep *r, int late)
{
    static const char *const state[] = {"set", "already", "skip", "skip", "skip", "skip", "fail", "fail"};
    static const char *const why[] = {"-", "-", "peer", "limit", "read", "role", "ack", "readback"};
    char err[24] = "", role[12] = "-", was[12] = "-", after[12] = "-";
    if (r->err)
        snprintf(err, sizeof err, " err=%d", (int)r->err);
    if (r->role != MAXTX_UNKNOWN)
        snprintf(role, sizeof role, "%u", (unsigned)r->role);
    if (r->was != MAXTX_UNKNOWN)
        snprintf(was, sizeof was, "%u", (unsigned)r->was);
    if (r->after != MAXTX_UNKNOWN)
        snprintf(after, sizeof after, "%u", (unsigned)r->after);
    unsigned k = r->rc >= 0 && r->rc <= MAXTX_FAIL_READBACK ? (unsigned)r->rc : MAXTX_FAIL_READBACK;
    note("maxtx state=%s why=%s%s role=%s was=%s now=%s ms=%u%s", state[k], why[k], err, role, was, after,
         (unsigned)(r->us / 1000), late ? " late=1" : "");
    if (k >= MAXTX_FAIL_ACK)
        maxtx_off = 1;
    if (r->err == -ETIMEDOUT)
        cost_answer(-1, 1); /* the worker's own 1 s: the same driver-held mutex as the coordinator's timeout */
}

static void answer(long long now, const struct rep *r)
{
    if (r->field == FWR_MAXTX) {
        /* not charged to the read cost: three driver commands, once a session */
        if (!fr.out || r->seq != fr.out_seq)
            return;
        fr.out = 0;
        maxtx_row(r, fr.stuck); /* after a timeout row too: its was/now tell what the chip kept */
        fr.stuck = 0;
        return;
    }
    /* Charge every completed chip read, even a reply from a sampler we already disabled.
       gate_on records the last command sent, so both replies pending on one wake keep their evidence. */
    cost_answer(r->us, r->rc == -ETIMEDOUT);
    if (r->seq) {
        if (!fr.out || r->seq != fr.out_seq)
            return;
        fr.out = 0;
        pick_answer(r); /* A late identity word still describes this boot. */
        if (fr.stuck) {
            fr.stuck = 0;
            return; /* the timeout was already counted */
        }
    } else {
        if (!fr.gate_on)
            return;
        fr.asked++;
        now = r->at;
    }
    if (r->rc == -ETIMEDOUT)
        fr.timeouts++;
    unsigned f = r->field < FWR_FIELDS ? r->field : FWR_GATE;
    fr.field_ok[f] = !r->rc;
    fr.field_v[f] = r->value;
    fr.field_at[f] = (f == FWR_HOLD || f == FWR_PS_TX) ? r->at : now;
    if (f == FWR_HOLD)
        fr.hold_from = r->rc ? 0 : fr.sent_at;
    if (f == FWR_PS_TX)
        fr.ptx_from = r->rc ? 0 : fr.sent_at;
    if (f == FWR_GATE) {
        fwr_gate_sample(&fr.gate, now, !r->rc, r->value);
        ring_put(now, r->rc ? '-' : '0' + (char)(r->value >> 11 & 3));
    } else if (f == FWR_STREAK && !r->rc) {
        fr.streak_n++;
        if (r->value > fr.streak_max)
            fr.streak_max = r->value;
    }
}

/* One message from the worker, waiting for it at most wait_ms: a netlink answer is applied, a file answer goes to
   the read waiting for it (fwr_read_file) or, answering one given up, is dropped. 1 one taken, 0 none in time,
   -1 the worker gone. */
static int take(long long now, int wait_ms)
{
    static char msg[sizeof(struct rep) + FWR_FILE_MAX];
    struct pollfd p = {fr.fd, POLLIN, 0};
    if (fr.fd < 0)
        return -1;
    if (wait_ms > 0) {
        long long now_us = mono_us();
        if (!pass_deadline)
            pass_deadline = now_us + FWR_WAIT_MS * 1000;
        wait_ms = (int)((pass_deadline - now_us) / 1000);
        if (wait_ms > 0 && poll(&p, 1, wait_ms) != 1)
            return 0;
    }
    ssize_t n = recv(fr.fd, msg, sizeof msg, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return 0;
    if (n < (ssize_t)sizeof(struct rep)) {
        close(fr.fd);
        fr.fd = -1;
        unreaped = fr.pid;
        fr.pid = 0;
        fr.want = 1;
        if (fr.out && fr.out_field < FWR_ID_PSI)
            fr.queue |= 1u << fr.out_field;
        if (fr.out && fr.out_field == FWR_MAXTX && !fr.stuck) {
            /* gone with the command in flight: what the chip kept is unknown, it is not sent again */
            note("maxtx state=fail why=worker role=- was=- now=- ms=%lld", now - fr.sent_at);
            maxtx_off = 1;
        }
        fr.out = fr.stuck = 0;
        fr.late = fr.file_seq = fr.state_seq = 0;
        fr.gate_on = 0;
        return -1;
    }
    struct rep r;
    memcpy(&r, msg, sizeof r);
    if (r.field == FWR_STATE) {
        if (r.seq == fr.state_seq) {
            fr.state_seq = 0;
            fr.state_n = -1;
            if (r.rc >= 0 && r.rc < (int)sizeof fr.state && (size_t)n == sizeof r + (size_t)r.rc) {
                memcpy(fr.state, msg + sizeof r, (size_t)r.rc);
                fr.state[r.rc] = 0;
                fr.state_n = r.rc;
            }
        }
    } else if (r.field != FWR_FILE)
        answer(now, &r);
    else if (r.seq == fr.late)
        fr.late = 0; /* the worker is free again */
    else if (r.seq == fr.file_seq && fr.file_seq) {
        fr.file_n = -1;
        if (r.rc >= 0 && (size_t)r.rc < fr.file_cap && (size_t)n == sizeof r + (size_t)r.rc) {
            memcpy(fr.file_buf, msg + sizeof r, (size_t)r.rc);
            fr.file_buf[r.rc] = 0;
            fr.file_n = r.rc;
        }
    }
    return 1;
}

static uint32_t request_file(const char *path, size_t len, size_t cap, unsigned kind)
{
    static union {
        struct req q;
        char raw[sizeof(struct req) + PATH_MAX];
    } m;
    m.q = (struct req){kind, ++fr.seq, cap > FWR_FILE_MAX ? FWR_FILE_MAX : (uint32_t)cap};
    memcpy(m.raw + sizeof m.q, path, len);
    return send(fr.fd, &m, sizeof m.q + len, MSG_NOSIGNAL) == (ssize_t)(sizeof m.q + len) ? m.q.seq : 0;
}

/* Consume the last power-save sample and queue the next one without waiting
   for the driver or scheduling a coordinator wake. */
int fwr_read_state(const char *path, char *buf, size_t cap)
{
    int n = fr.state_n;
    fr.state_n = -1;
    if (n >= 0 && (size_t)n < cap)
        memcpy(buf, fr.state, (size_t)n + 1);
    else
        n = -1;
    size_t len = strlen(path) + 1;
    if (fr.fd >= 0 && !fr.state_seq && !fr.late && len <= PATH_MAX)
        fr.state_seq = request_file(path, len, cap, FWR_STATE);
    return n;
}

int fwr_read_file(const char *path, char *buf, size_t cap)
{
    long long now = wpp_now_ms();
    while ((fr.out || fr.late) && take(now, 0) > 0) {
    }
    size_t len = strlen(path) + 1;
    if (fr.fd < 0 || fr.late || fr.out || cap < 2 || len > PATH_MAX)
        return -1; /* no worker, or it still waits in the kernel for a read the driver holds */
    uint32_t seq = request_file(path, len, cap, FWR_FILE);
    if (!seq)
        return -1;
    fr.file_seq = seq;
    fr.file_n = -2;
    fr.file_buf = buf;
    fr.file_cap = cap;
    while (fr.file_n == -2 && take(now, FWR_WAIT_MS) > 0) {
    }
    if (fr.file_n == -2)
        fr.late = fr.file_seq; /* missing: the worker is busy until its answer comes, and that is dropped */
    fr.file_seq = 0;
    return fr.file_n < 0 ? -1 : fr.file_n;
}

static void ask(long long now, unsigned field)
{
    struct req q = {field, ++fr.seq, 0};
    if (send(fr.fd, &q, sizeof q, MSG_NOSIGNAL) != sizeof q)
        return;
    if (field >= FWR_ID_PSI && field <= FWR_ID_TIM)
        id_attempts[field - FWR_ID_PSI]++;
    fr.out = 1;
    fr.out_field = field;
    fr.out_seq = q.seq;
    fr.sent_at = now;
    fr.asked++;
}

void fwr_collect(int64_t now)
{
    while (fr.fd >= 0 && take(now, 0) > 0) {
    }
}

void fwr_stall_probe(int queued)
{
    fr.probe = queued ? PROBE_QUEUED : PROBE_HOLD;
}

void fwr_stall_hold(char *out, size_t cap, long long at, long long detect, long long end)
{
    fr.probe = PROBE_NONE;
    long long to = fr.field_at[FWR_HOLD];
    uint32_t v = fr.field_v[FWR_HOLD];
    if (cap && fr.hold_from && fr.hold_from >= detect && fr.hold_from <= to && to < end) {
        int n = snprintf(out, cap, " hold=%lld/%lld/%u/%u", fr.hold_from - at, to - at, v >> 8, v & 255);
        if (n < 0 || (size_t)n >= cap) {
            *out = 0;
            return;
        }
        long long done = fr.field_at[FWR_PS_TX];
        if (fr.ptx_from >= to && fr.ptx_from <= done && done < end) {
            v = fr.field_v[FWR_PS_TX];
            int k = snprintf(out + n, cap - n, " ptx=%lld/%lld/%u/%u", fr.ptx_from - at, done - at, v >> 1, v & 1);
            if (k < 0 || (size_t)k >= cap - n)
                out[n] = 0;
        }
    }
}

void fwr_tick(int64_t now, int64_t *until)
{
    (void)until;
    /* One 100 ms stall poll plus the file-read budget. */
    enum { PROBE_WINDOW_MS = 100 + FWR_WAIT_MS };
    int probe = fr.probe;
    fr.probe = PROBE_NONE;
    fwr_collect(now);
    if (probe == PROBE_PS) {
        /* An unrelated wake can precede the hold reply. Keep just this
           opportunity and start its bracket after collecting the reply. */
        now = wpp_now_ms();
        if (fr.out && fr.out_field == FWR_HOLD && now - fr.sent_at <= PROBE_WINDOW_MS)
            fr.probe = PROBE_PS;
    }
    if (fr.want) {
        worker_start();
        if (fr.on && fr.fd >= 0)
            fwr_diag_sample(now); /* the session's first node read was missing: no worker yet */
    }
    if (!fr.on || fr.fd < 0)
        return;
    int gates = fr.ready && fr.cost.mode == FWR_FAST;
    if (gates != fr.gate_on) {
        struct req q = {FWR_GATE_MODE, 0, (uint32_t)gates};
        if (send(fr.fd, &q, sizeof q, MSG_NOSIGNAL) == sizeof q)
            fr.gate_on = gates;
    }
    if (fr.out && !fr.stuck && now - fr.sent_at >= FWR_TIMEOUT_MS) {
        fr.stuck = 1; /* still one outstanding: no new request until it answers */
        fr.timeouts++;
        if (fr.out_field == FWR_GATE) {
            fwr_gate_sample(&fr.gate, now, 0, 0);
            ring_put(now, '-');
        }
        if (fr.out_field == FWR_MAXTX) {
            /* the driver held it: whether the chip took the limit is unknown, the stall rows' hold= tells */
            note("maxtx state=fail why=timeout role=- was=- now=- ms=%lld", now - fr.sent_at);
            maxtx_off = 1;
        }
        cost_answer(-1, 1);
    }
    if (fr.out || fr.late || !fr.ready)
        return;
    unsigned f = FWR_FIELDS;
    for (unsigned i = FWR_ID_PSI; i <= FWR_ID_TIM && f == FWR_FIELDS; i++)
        if (fr.queue & 1u << i)
            f = i;
    if (f == FWR_FIELDS && fr.cost.mode == FWR_OFF)
        return;
    if (f == FWR_FIELDS && maxtx_due()) {
        ask(now, FWR_MAXTX);
        fr.maxtx = fr.out; /* a request that could not be handed to the worker is asked again */
        return;
    }
    for (unsigned i = 0; i < FWR_FIELDS && f == FWR_FIELDS; i++)
        if (fr.queue & 1u << i)
            f = i;
    if (f < FWR_FIELDS)
        fr.queue &= ~(1u << f);
    else if ((probe == PROBE_HOLD || probe == PROBE_QUEUED) && gates && (fr.last.feat & 4) && !image_mismatch) {
        f = FWR_HOLD;
        fr.hold_from = fr.ptx_from = 0;
        if (probe == PROBE_QUEUED && (fr.last.feat & 8))
            fr.probe = PROBE_PS;
    } else if (probe == PROBE_PS && gates && (fr.last.feat & 8) && !image_mismatch &&
               fr.hold_from && !(fr.field_v[FWR_HOLD] & 255) && now - fr.hold_from <= PROBE_WINDOW_MS)
        f = FWR_PS_TX;
    else if (fr.cost.mode == FWR_FAST && now >= fr.next_streak) {
        f = FWR_STREAK;
        fr.next_streak = now + 10000;
    }
    if (f < FWR_FIELDS)
        ask(now, f);
}

void fwr_diag_sample(long long now)
{
    if (!fr.on)
        return;
    uint8_t b[RUN_LEN + 1];
    struct fwr_diag d;
    int n = fwr_read_file(fr.node, (char *)b, sizeof b);
    int runs = n == RUN_LEN && !memcmp(b + HISTORY_LEN, "WSR1", 4);
    int extended = (n == HISTORY_LEN || runs) && !memcmp(b + FWR_DIAG_LEN, "WSH1", 4);
    if ((!extended && n != FWR_DIAG_LEN) || fwr_diag_parse(b, FWR_DIAG_LEN, &d)) {
        fr.bad++;
        image_admitted = fr.ready = 0;
        return;
    }
    if (extended) {
        unsigned count = sizeof fr.history / sizeof *fr.history;
        struct history_read *h = &fr.history[fr.history_next % count];
        const struct history_read *prev = &fr.history[(fr.history_next + count - 1) % count];
        /* Project from the previous successful snapshot when clocks agree. This also
           keeps a pending snapshot delivered after a failed copy at its original time. */
        long long mapped = prev->at + (int32_t)(d.now - prev->tick) * 10LL;
        h->at = prev->at && mapped <= now + 10 && mapped >= now - 60000 ? mapped : now;
        h->tick = d.now;
        memcpy(h->bin, b + 136, sizeof h->bin); /* little-endian ARM */
        h->have_runs = runs;
        if (runs) {
            memcpy(h->run, b + HISTORY_LEN + 4, sizeof h->run);
            /* Count only tagged bins that closed since the preceding read.
               The overlapping snapshots and jiffies wrap must not double-count. */
            uint32_t delta = h->tick - prev->tick;
            if (prev->at && prev->have_runs && (int32_t)delta > 0)
                for (unsigned j = 0; j < HISTORY_BINS; j++) {
                    uint32_t tag = h->bin[j].tag;
                    uint32_t age = h->tick - ((tag - 1) << 6);
                    if (!tag || (tag - 1) % HISTORY_BINS != j || age >= HISTORY_BINS * BIN_TICKS ||
                        age < BIN_TICKS || age - BIN_TICKS >= delta) continue;
                    fr.run_bins++;
                    if ((h->run[j] >> 8) >= 9) fr.run9++;
                }
        }
        fr.history_next = (fr.history_next + 1) % count;
    }
    fr.reads++;
    image_admitted = pick_witness && (d.feat & 0x300) == pick_witness;
    /* one of the two images the copy knows cached (0x100 the stock bytes, also the psi image; 0x200 tim): reads allowed */
    fr.ready = (d.feat & 0x300) == 0x100 || (d.feat & 0x300) == 0x200;
    /* The existing 10 s node sample is the retry clock. Each word has a
       boot-wide budget, including commands interrupted by a disconnect. */
    if (fr.ready && image_claim != PICK_UNKNOWN && !image_mismatch) {
        for (unsigned i = 0; i < 2; i++) {
            if (image_seen & (1u << i))
                continue;
            if (id_attempts[i] < ID_ATTEMPTS)
                fr.queue |= 1u << (FWR_ID_PSI + i);
            else if (!fr.out || fr.out_field != FWR_ID_PSI + i)
                image_failed |= 1u << i;
        }
        if (fallback_ready())
            pick_log();
    }
    if (!fr.serial0_set) {
        fr.serial0 = d.serial;
        fr.serial0_set = 1;
    }
    if (d.n && fr.nmeans < sizeof fr.means / sizeof *fr.means)
        fr.means[fr.nmeans++] = (unsigned)(((unsigned long long)d.res_hi << 32 | d.res_lo) / d.n);
    fr.n += d.n;
    for (unsigned i = 0; i < 10; i++)
        fr.buckets[i] += d.bucket[i];
    if (d.res_max > fr.res_max)
        fr.res_max = d.res_max;
    if (d.oldest > fr.old_max)
        fr.old_max = d.oldest;
    fr.last = d;
    fr.have_last = 1;
    fr.last_at = now;
}

/* jiffies -> ms: CONFIG_HZ=100 on this kernel (the stock 3.0.35 in the system VM: 135 ticks in 1.35 s) */
static unsigned ms_of(unsigned jiffies) { return jiffies > 42949672 ? 4294967295u : jiffies * 10; }

/* txq: the node's figures of the last TXQ_MINUTES minutes (or of a shorter session at its end) */
static void txq_row(void)
{
    char row[384];
    if (fr.reads) {
        unsigned p50 = 0;
        if (fr.nmeans) {
            qsort(fr.means, fr.nmeans, sizeof *fr.means, by_us);
            p50 = fr.means[(fr.nmeans - 1) / 2];
        }
        int at = snprintf(row, sizeof row, "txq min=%u n=%u res_ms=%u/%u old_ms=%u st=", fr.minutes, fr.n, ms_of(p50),
                          ms_of(fr.res_max), ms_of(fr.old_max));
        int any = 0;
        for (unsigned i = 0; i < 10 && at < (int)sizeof row - 16; i++)
            if (fr.buckets[i]) /* only the statuses that occurred: <status>:<count>, 9 any other */
                at += snprintf(row + at, sizeof row - (size_t)at, "%s%u:%u", any++ ? "," : "", i, fr.buckets[i]);
        if (!any)
            at += snprintf(row + at, sizeof row - (size_t)at, "-");
        if (fr.have_last && at < (int)sizeof row - 40)
            at += snprintf(row + at, sizeof row - (size_t)at, " ps=%x/%u/%u", fr.last.ps, fr.last.serial - fr.serial0,
                           ms_of(fr.last.now - fr.last.serial_at));
        if (fr.run_bins && at < (int)sizeof row - 32)
            snprintf(row + at, sizeof row - (size_t)at, " run9=%u/%u", fr.run9, fr.run_bins);
        note("%s", row);
    } else if (fr.bad)
        note("txq reads=0/%u", fr.bad);
    fr.serial0 = fr.have_last ? fr.last.serial : fr.serial0;
    fr.nmeans = fr.n = fr.res_max = fr.old_max = fr.reads = fr.bad = fr.minutes = 0;
    fr.run_bins = fr.run9 = 0;
    memset(fr.buckets, 0, sizeof fr.buckets);
}

static void gate_row(int full)
{
    const struct fwr_gate *g = &fr.gate;
    unsigned p99, max;
    int b = fwr_cost_minute(&fr.cost, &p99, &max, full && g->n);
    const unsigned state[] = {g->set, g->err, fr.timeouts, b, fr.cost.mode};
    if (max > fr.cost_max)
        fr.cost_max = max;
    int summary = !full || ++fr.cost_minutes >= GATE_COST_MINUTES;
    if (!summary && fr.have_gate && !memcmp(fr.shown_gate, state, sizeof state))
        return;

    char row[384];
    int at = snprintf(row, sizeof row, "fwgate n=%u/%u set=%u", g->n, fr.asked, g->set);
    if (g->set || g->edges) /* the gate's time and edges: only in a minute that saw it set */
        at += snprintf(row + at, sizeof row - (size_t)at, " set_ms=%lld edges=%u bits=%u", g->set_ms, g->edges, g->bits);
    if (g->err) /* failed answers and reads without an answer: only when there were any */
        at += snprintf(row + at, sizeof row - (size_t)at, " err=%u", g->err);
    if (fr.timeouts)
        at += snprintf(row + at, sizeof row - (size_t)at, " to=%u", fr.timeouts);
    uint32_t clock = fr.field_v[FWR_CLOCK];
    if (fr.field_ok[FWR_CLOCK] && fr.field_ok[FWR_CLEAR])
        at += snprintf(row + at, sizeof row - (size_t)at, " clear_ms=%u", (clock - fr.field_v[FWR_CLEAR]) / 1000);
    else
        at += snprintf(row + at, sizeof row - (size_t)at, " clear_ms=-");
    if (fr.field_ok[FWR_CLOCK] && fr.field_ok[FWR_ARM] && fr.field_v[FWR_ARM])
        at += snprintf(row + at, sizeof row - (size_t)at, " arm_ms=%u", (clock - fr.field_v[FWR_ARM]) / 1000);
    else
        at += snprintf(row + at, sizeof row - (size_t)at, " arm_ms=%s", fr.field_ok[FWR_ARM] ? "0" : "-");
    at += snprintf(row + at, sizeof row - (size_t)at, " bfs=%u mode=%s%s%s", fr.streak_max,
                   fr.cost.mode == FWR_FAST ? "2hz" : fr.cost.mode == FWR_SLOW ? "1min" : "off",
                   fr.ready ? "" : " ready=0", b ? " breach=p99" : "");
    if (summary)
        snprintf(row + at, sizeof row - (size_t)at, " cost_max_us=%u", fr.cost_max);
    fr.have_gate = note("%s", row);
    if (fr.have_gate) {
        memcpy(fr.shown_gate, state, sizeof state);
        if (summary)
            fr.cost_minutes = fr.cost_max = 0;
    }
}

void fwr_minute_rows(int full)
{
    reap();
    if (!fr.on)
        return;
    fwr_collect(wpp_now_ms());
    if (++fr.minutes >= TXQ_MINUTES)
        txq_row();
    gate_row(full);
    fr.gate.n = fr.gate.set = fr.gate.edges = fr.gate.bits = fr.gate.err = 0;
    fr.gate.set_ms = 0;
    fr.asked = fr.timeouts = fr.streak_max = fr.streak_n = 0;
    memset(fr.field_ok, 0, sizeof fr.field_ok);
    /* the next minute's set; in SLOW mode also its one gate read */
    if (fr.cost.mode != FWR_OFF)
        fr.queue |= 1u << FWR_CLOCK | 1u << FWR_CLEAR | 1u << FWR_ARM |
                    (fr.cost.mode == FWR_SLOW ? 1u << FWR_GATE | 1u << FWR_STREAK : 0);
}

long long fwr_history_until(void)
{
    unsigned count = sizeof fr.history / sizeof *fr.history;
    return fr.history[(fr.history_next + count - 1) % count].at;
}

/* Merge overlapping RAM snapshots from the existing 10 s reads. Each bit is
   one successful peer exchange tick. A hole before a candidate makes "first"
   unknown. A bin's worst result is credited only at its own recorded tick. */
void fwr_stall_path(long long at, long long detect, long long end, struct fwr_path *p)
{
    *p = (struct fwr_path){.ps = -1, .oldest = -1, .status = -1, .retries = -1, .good = -1, .ps_at = -1, .serial = -1};
    if (!fwr_history_until()) {
        p->unavailable = fr.have_last ? "legacy-132" : fr.node_missing ? "no-node" : "no-read";
        return;
    }
    long long latest_ps = -1, first = -1, covered = at;
    uint32_t worst = 0, possible = 0;
    unsigned count = sizeof fr.history / sizeof *fr.history;
    for (unsigned i = 0; i < count; i++) {
        const struct history_read *h = &fr.history[(fr.history_next + i) % count];
        if (!h->at || h->at < at - 20000) continue;
        /* The current bin need not be full; the oldest 31 complete bins are safe. */
        long long from = h->at - (31 * BIN_TICKS + (h->tick & 63)) * 10LL;
        if (from > end + 1000) continue;
        if (from <= covered && h->at > covered) covered = h->at;
        for (unsigned j = 0; j < HISTORY_BINS; j++) {
            const struct history_bin *b = &h->bin[j];
            if (!b->tag) continue;
            uint32_t base = (b->tag - 1) << 6;
            uint32_t age = h->tick - base;
            if (age >= HISTORY_BINS * BIN_TICKS) continue;
            long long start = h->at - age * 10LL;
            if (b->serial && b->ps <= 1 && b->status_tick - base < 64) {
                long long ps = start + (b->status_tick - base) * 10LL;
                if (ps >= latest_ps && ps <= detect && ps <= h->at) {
                    latest_ps = ps;
                    p->ps_at = ps - at;
                    p->serial = b->serial;
                    p->ps = (int)b->ps;
                    p->oldest = b->oldest <= INT_MAX / 10 ? (int)b->oldest * 10 : -1;
                }
            }
            if (start > end + 1000 || start + 630 < at) continue;
            if (start <= end && start + 630 >= at && b->result) {
                uint32_t v = b->result;
                long long t = start + (v & 63) * 10LL;
                if (t >= at && t <= end && t <= h->at) {
                    if (v > worst) worst = v;
                } else {
                    /* A busier instant outside the stall won this bin. Resolve
                       the boundary from its individually timed exceptions. */
                    for (unsigned k = 0; k < 4 && b->detail[k]; k++) {
                        v = b->detail[k];
                        t = start + (v & 63) * 10LL;
                        if (t >= at && t <= end && t <= h->at && v > worst) worst = v;
                    }
                    if (b->detail[3] && b->result > possible) possible = b->result;
                }
            }
            for (unsigned k = 0; k < 2; k++) {
                long long low = start + k * 320;
                if (low + 310 < at) continue;
                unsigned skip = low < at ? (unsigned)(at - low + 9) / 10 : 0;
                uint32_t bits = b->good[k] & (~0u << skip);
                if (!bits) continue;
                long long good = low + __builtin_ctz(bits) * 10LL;
                if (good <= h->at && good <= end && worst < 1u << 24) worst = 1u << 24;
                if (good <= h->at && good <= end + 1000 && (first < 0 || good < first)) first = good;
            }
        }
    }
    if (worst) {
        p->status = (worst >> 8) & 255;
        p->retries = (worst >> 16) & 255;
    }
    p->limited = fwr_history_until() && (covered < end || (possible >> 6) > (worst >> 6));
    if (first >= at && first <= covered) p->good = (int)(first - at);
}

int fwr_air(long long from, long long to, struct fwr_air_bin *out, int max, const char **why)
{
    *why = NULL;
    if (!fwr_history_until()) {
        *why = fr.have_last ? "legacy-132" : fr.node_missing ? "no-node" : "no-read";
        return 0;
    }
    unsigned count = sizeof fr.history / sizeof *fr.history;
    const struct history_read *n = &fr.history[(fr.history_next + count - 1) % count];
    /* the bins' first ticks (10 ms) as the newest read maps time to ticks; the tick counter wraps, so step
       through ticks, not tags (tag = bin + 1 restarts at 1 there) */
    uint32_t first = (n->tick - (uint32_t)((n->at - from) / 10)) & ~63u;
    uint32_t bins = ((n->tick - (uint32_t)((n->at - to) / 10) - first) >> 6) + 1;
    int k = 0;
    for (uint32_t i = 0; i < bins && k < max; i++, k++) {
        struct fwr_air_bin *o = &out[k];
        uint32_t base = first + (i << 6), tag = (base >> 6) + 1;
        memset(o, 0, sizeof *o);
        o->state = 2;
        o->run = -1;
        o->start = n->at - (long long)(int32_t)(n->tick - base) * 10;
        /* newest first: the fullest copy of the bin, but not from a read's oldest slot (the next older read
           holds it whole, as fwr_stall_path's 31 safe bins) */
        for (unsigned i = count; i > 0; i--) {
            const struct history_read *h = &fr.history[(fr.history_next + i - 1) % count];
            uint32_t age = h->tick - base;
            if (!h->at || (int32_t)age < 0 || age >= (HISTORY_BINS - 1) * BIN_TICKS)
                continue;
            const struct history_bin *b = &h->bin[(tag - 1) % HISTORY_BINS];
            o->start = h->at - age * 10LL;
            o->covered = age >= BIN_TICKS - 1 ? BIN_TICKS * 10 : (int)(age + 1) * 10;
            o->state = b->tag == tag;
            if (h->have_runs && age >= BIN_TICKS)
                o->run = o->state ? h->run[(tag - 1) % HISTORY_BINS] : 0;
            if (o->state) {
                memcpy(o->good, b->good, sizeof o->good);
                memcpy(o->detail, b->detail, sizeof o->detail);
                o->result = b->result;
                o->serial = b->serial;
                o->ps = b->ps;
                o->status_tick = b->status_tick - base;
                o->oldest = b->oldest;
            }
            break;
        }
    }
    return k;
}

int fwr_stall_gate(char *out, size_t cap, long long from, long long to)
{
    size_t k = 0;
    if (!cap)
        return 0;
    for (unsigned i = 0; i < fr.rn && k + 1 < cap; i++) {
        unsigned j = (fr.rh + RING_N - fr.rn + i) % RING_N;
        if (fr.ring[j].at >= from && fr.ring[j].at <= to)
            out[k++] = fr.ring[j].c;
    }
    out[k] = 0;
    return (int)k;
}

void fwr_peer_row(void)
{
    if (!fr.on)
        return;
    static char log[16384];
    int n = klogctl(3 /* SYSLOG_ACTION_READ_ALL: the newest bytes, nothing consumed */, log, sizeof log);
    struct fwr_peer p;
    if (n > 0 && !fwr_peer_parse(log, (size_t)n, &p))
        note("peer hlid=%u aid=%u ac=%u/%u/%u/%u sp=%u wmm=%u", p.hlid, p.aid, p.ac[0], p.ac[1], p.ac[2], p.ac[3], p.sp,
             p.wmm);
    else
        note("peer none");
}

static void pick_load(void)
{
    if (pick_loaded)
        return;
    pick_loaded = 1;
    char state[512] = "", path[PATH_MAX];
    char *line = pick_line;
    if (read_text(setting("WAA_RADIO_PICK", "/tmp/cmutune-radio"), line, sizeof pick_line) <= 0) {
        *line = 0;
        return; /* CMU TUNE item radio not on */
    }
    line[strcspn(line, "\n")] = 0;
    if (strncmp(line, "radio_pick driver=", 18) || strspn(line, "abcdefghijklmnopqrstuvwxyz0123456789_=- /") != strlen(line)) {
        *line = 0;
        return;
    }
    char *tag = strstr(line, " boot=");
    if (tag) {
        char boot[64];
        if (read_text(setting("WAA_BOOT_ID", "/proc/sys/kernel/random/boot_id"), boot, sizeof boot) <= 0 ||
            strcspn(tag + 6, " ") != 36 || strncmp(tag + 6, boot, 36)) {
            *line = 0;
            return;
        }
        /* Keep the journal format stable and leave room for fwid. */
        memmove(tag, tag + 42, strlen(tag + 42) + 1);
    }
    pick_diag = !strncmp(line + 18, "diag ", 5);
    if (pick_diag) {
        const char *fw = strstr(line, " fw=");
        if (fw) {
            fw += 4;
            size_t n = strcspn(fw, " ");
            if (n == 3 && !strncmp(fw, "tim", n))
                image_claim = PICK_TIM, pick_witness = 0x200;
            else if (n == 5 && !strncmp(fw, "stock", n))
                image_claim = PICK_STOCK, pick_witness = 0x100;
            else if (n == 3 && !strncmp(fw, "psi", n))
                image_claim = PICK_PSI, pick_witness = 0x100;
        }
    }
    snprintf(path, sizeof path, "%s/state", setting("WAA_RADIO_DIR", "/data_persist/cmu-tune/radio"));
    if (read_text(path, state, sizeof state) > 0) {
        char *r = strstr(state, "\nretired=");
        if (r && !strncmp(r + 9, "two-unconfirmed\n", 16))
            pick_retired = "two-unconfirmed";
    }
}

static void pick_log(void)
{
    unsigned state = image_seen | (image_mismatch << 2) | ((fallback_ready() || image_legacy) << 3);
    if (!pick_line[0] || (pick_logged && state == pick_reported))
        return;
    char fwid[18] = "-";
    if (image_seen) {
        char word[2][9] = {"-", "-"};
        for (unsigned i = 0; i < 2; i++)
            if (image_seen & (1u << i))
                snprintf(word[i], sizeof word[i], "%08x", image_words[i]);
        snprintf(fwid, sizeof fwid, "%s/%s", word[0], word[1]);
    }
    const char *ident = image_mismatch ? "refuted" : fwr_firmware_unverified() ? "pending" :
                        fwr_firmware_claim() ? "claim" : "chip";
    if (pick_logged)
        note("radio_identity fwid=%s ident=%s", fwid, ident);
    else {
        /* The selector's out= counts attempts awaiting phone confirmation. */
        const char *out = strstr(pick_line, " out=");
        int prefix = out ? (int)(out - pick_line) : (int)strlen(pick_line);
        note("%.*s%s%s retired=%s fwid=%s ident=%s", prefix, pick_line,
             out ? " unconfirmed=" : "", out ? out + 5 : "", pick_retired, fwid, ident);
    }
    pick_reported = state;
    pick_logged = 1;
}

void fwr_reject_firmware(void)
{
    if (!image_mismatch) {
        /* An earlier daemon in this boot could have acknowledged the claim.
           A refuted boot must never clear the selector's confirmation debt. */
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/confirm", setting("WAA_RADIO_DIR", "/data_persist/cmu-tune/radio"));
        if (unlink(path) && errno != ENOENT)
            note("radio_confirm failed errno=%d", errno);
    }
    image_mismatch = 1;
}

int fwr_firmware_mismatch(void)
{
    return image_mismatch;
}

int fwr_firmware_unverified(void)
{
    pick_load();
    return image_mismatch || (pick_diag && !image_legacy && !fallback_ready() &&
           fwr_image_check(image_claim, image_seen, image_words) != IMAGE_VERIFIED);
}

int fwr_firmware_claim(void)
{
    return !pick_diag || image_legacy || fallback_ready();
}

int fwr_confirm_due(void)
{
    return !confirmed && !image_mismatch && fr.on && pick_witness &&
           (fallback_ready() || fwr_image_check(image_claim, image_seen, image_words) == IMAGE_VERIFIED);
}

void fwr_confirm(const char *station, const long long rxtx[2])
{
    if (!fwr_confirm_due() || !station || !*station)
        return;
    int same = !strcmp(confirm_sta, station);
    long long was[2] = {confirm_prev[0], confirm_prev[1]};
    snprintf(confirm_sta, sizeof confirm_sta, "%s", station);
    confirm_prev[0] = rxtx[0], confirm_prev[1] = rxtx[1];
    if (!same || was[0] < 0 || was[1] < 0 || rxtx[0] <= was[0] || rxtx[1] <= was[1] || !fr.ready ||
        (fr.last.feat & 0x300) != pick_witness)
        return;
    char boot[64], text[80], dir[PATH_MAX - 16], tmp[PATH_MAX], dst[PATH_MAX];
    if (read_text(setting("WAA_BOOT_ID", "/proc/sys/kernel/random/boot_id"), boot, sizeof boot) <= 0)
        return;
    boot[strcspn(boot, "\n")] = 0;
    snprintf(dir, sizeof dir, "%s", setting("WAA_RADIO_DIR", "/data_persist/cmu-tune/radio"));
    snprintf(tmp, sizeof tmp, "%s/.confirm.new", dir);
    snprintf(dst, sizeof dst, "%s/confirm", dir);
    snprintf(text, sizeof text, "boot=%.40s\n", boot);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return;
    size_t len = strlen(text);
    int bad = write(fd, text, len) != (ssize_t)len || fsync(fd);
    if (close(fd) || bad || rename(tmp, dst)) {
        unlink(tmp);
        note("radio_confirm failed errno=%d", errno);
        return;
    }
    fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        if (fsync(fd)) {}
        close(fd);
    }
    confirmed = 1;
    note("radio_confirm witness=%x ident=%s", fr.last.feat & 0x300, fallback_ready() ? "claim" : "chip");
}
