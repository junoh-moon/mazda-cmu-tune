/* A stand-in for the kernel's nl80211 under the car's own hostapd 2.6 (qemu-user, LD_PRELOAD;
 * tests/hostapd_csa.py). qemu-user passes no generic netlink and the host has no radio, so the
 * stock hostapd never reaches a beacon there (tests/hostapd_parse.py stops at its first netlink
 * call). This library answers its netlink, packet-socket and interface calls in its own process
 * with one 2.4 GHz AP-capable radio "wlan0", acknowledges every other command, and writes what the
 * driver would be handed (the beacon head and tail and the extra elements of each START_AP and
 * SET_BEACON) to $STANDIN_LOG. SIGUSR2 sends the kernel's channel-switch completion (command 88
 * for wlan0, $STANDIN_FREQ, HT20) on the "mlme" group, as TI's cfg80211 does after the
 * firmware's event.
 *
 * Preloaded into the switch sender instead (STANDIN_HOSTAPD=<hostapd's pid>), TI's command 103
 * is acknowledged and then completes only as the firmware does (deep-20261124/ch, run from the
 * stock firmware image under emulation): when the beacon hostapd last handed the driver (the
 * shared log) carries the announcement for that channel and count (25 03 00 <channel> <count>).
 * Then hostapd and the sender both get command 88; without it the switch stays armed and nothing
 * comes, as on the car with v1.6.4.
 *
 * Only what hostapd 2.6 asks (driver_nl80211*.c of the 2.6 release; attribute numbers from its
 * nl80211_copy.h). A call it does not know is acknowledged and logged as "cmd=<n>", so a hostapd
 * that needs more shows where it stopped. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <signal.h>
#include <sys/types.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <linux/netlink.h>

#ifndef SOL_NETLINK
#define SOL_NETLINK 270 /* the m3 toolchain's glibc 2.11 headers lack it */
#endif

enum {
    FAKE_IFINDEX = 42,
    NL80211_ID = 0x1c,
    MLME_GROUP = 5,
    /* generic netlink controller */
    GENL_CTRL = 0x10, CTRL_GETFAMILY = 3, CTRL_NEWFAMILY = 1,
    CTRL_FAMILY_ID = 1, CTRL_FAMILY_NAME = 2, CTRL_VERSION = 3, CTRL_HDRSIZE = 4, CTRL_MAXATTR = 5,
    CTRL_MCAST_GROUPS = 7, CTRL_GRP_NAME = 1, CTRL_GRP_ID = 2,
    /* nl80211 (hostapd 2.6 nl80211_copy.h) */
    C_GET_WIPHY = 1, C_NEW_WIPHY = 3, C_GET_INTERFACE = 5, C_SET_INTERFACE = 6, C_NEW_INTERFACE = 7,
    C_SET_BEACON = 14, C_START_AP = 15, C_AUTHENTICATE = 37, C_CONNECT = 46, C_PROBE_CLIENT = 84,
    C_CH_SWITCH_NOTIFY = 88, C_GET_PROTOCOL_FEATURES = 95, C_AP_CH_SWITCH = 103 /* TI */,
    A_CH_SWITCH_COUNT = 170 /* TI */,
    A_WIPHY = 1, A_WIPHY_NAME = 2, A_IFINDEX = 3, A_IFNAME = 4, A_IFTYPE = 5, A_MAC = 6,
    A_BEACON_HEAD = 14, A_BEACON_TAIL = 15, A_WIPHY_BANDS = 22, A_SUPPORTED_IFTYPES = 32,
    A_WIPHY_FREQ = 38, A_CHANNEL_TYPE = 39, A_IE = 42, A_MAX_SCAN_SSIDS = 43, A_GENERATION = 46,
    A_SUPPORTED_COMMANDS = 50, A_CIPHER_SUITES = 57, A_IE_PROBE_RESP = 127, A_IE_ASSOC_RESP = 128,
    A_FEATURE_FLAGS = 143, A_PROBE_RESP = 145, A_PROTOCOL_FEATURES = 173,
    BAND_FREQS = 1, BAND_RATES = 2, BAND_HT_MCS = 3, BAND_HT_CAPA = 4, BAND_AMPDU_FACTOR = 5,
    BAND_AMPDU_DENSITY = 6, FREQ_FREQ = 1, FREQ_MAX_POWER = 6, RATE_RATE = 1,
    IFTYPE_STATION = 2, IFTYPE_AP = 3,
    FEATURE_SK_TX_STATUS = 1, FEATURE_INACTIVITY_TIMER = 4,
};

/* ---- the fake descriptors -------------------------------------------- */
enum kind { NONE, GENL, ROUTE, PACKET };
struct fake {
    enum kind kind;
    int peer;       /* our end of the pair: replies and events are written here */
    uint32_t port;  /* the netlink port id hostapd's libnl bound */
    int mlme;       /* joined the "mlme" group */
};
static struct fake fds[1024];
static int iftype = IFTYPE_STATION, ifup;
static uint32_t pending_freq; /* the sender's completion, after the acknowledgement */
static void notify(struct fake *f, uint32_t freq);
static int beacon_has(const char *want);
static FILE *logf;

static void say(const char *fmt, ...)
{
    if (!logf) {
        const char *path = getenv("STANDIN_LOG");
        logf = fopen(path ? path : "/dev/null", "a");
        if (!logf)
            return;
        setvbuf(logf, NULL, _IOLBF, 0);
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logf, fmt, ap);
    va_end(ap);
}

#define REAL(name, ret, ...) static ret (*real_##name)(__VA_ARGS__)
REAL(socket, int, int, int, int);
REAL(bind, int, int, const struct sockaddr *, socklen_t);
REAL(getsockname, int, int, struct sockaddr *, socklen_t *);
REAL(setsockopt, int, int, int, int, const void *, socklen_t);
REAL(sendmsg, ssize_t, int, const struct msghdr *, int);
REAL(sendto, ssize_t, int, const void *, size_t, int, const struct sockaddr *, socklen_t);
REAL(send, ssize_t, int, const void *, size_t, int);
REAL(recvmsg, ssize_t, int, struct msghdr *, int);
REAL(recvfrom, ssize_t, int, void *, size_t, int, struct sockaddr *, socklen_t *);
REAL(close, int, int);
REAL(ioctl, int, int, unsigned long, void *);
REAL(open, int, const char *, int, mode_t);
REAL(open64, int, const char *, int, mode_t);
#define LOAD(name) real_##name

static struct fake *fake(int fd)
{
    return fd >= 0 && fd < 1024 && fds[fd].kind != NONE ? &fds[fd] : NULL;
}

/* ---- netlink message building ---------------------------------------- */
struct buf {
    uint8_t b[8192];
    size_t n;
};
static void put(struct buf *m, const void *d, size_t len)
{
    if (m->n + len <= sizeof m->b) {
        memcpy(m->b + m->n, d, len);
        m->n += len;
    }
}
static void pad(struct buf *m)
{
    static const uint8_t zero[4];
    put(m, zero, (4 - m->n % 4) % 4);
}
static size_t nest_start(struct buf *m, unsigned type)
{
    size_t at = m->n;
    uint16_t h[2] = {0, (uint16_t)type};
    put(m, h, 4);
    return at;
}
static void nest_end(struct buf *m, size_t at)
{
    uint16_t len = (uint16_t)(m->n - at);
    memcpy(m->b + at, &len, 2);
}
static void attr(struct buf *m, unsigned type, const void *d, size_t len)
{
    uint16_t h[2] = {(uint16_t)(4 + len), (uint16_t)type};
    put(m, h, 4);
    put(m, d, len);
    pad(m);
}
static void a32(struct buf *m, unsigned type, uint32_t v)
{
    attr(m, type, &v, 4);
}
static void a16(struct buf *m, unsigned type, uint16_t v)
{
    attr(m, type, &v, 2);
}
static void a8(struct buf *m, unsigned type, uint8_t v)
{
    attr(m, type, &v, 1);
}
static void astr(struct buf *m, unsigned type, const char *s)
{
    attr(m, type, s, strlen(s) + 1);
}
static void head(struct buf *m, unsigned type, unsigned flags, uint32_t seq, uint32_t port, int cmd)
{
    struct nlmsghdr h = {0, (uint16_t)type, (uint16_t)flags, seq, port};
    m->n = 0;
    put(m, &h, sizeof h);
    if (cmd >= 0) {
        uint8_t g[4] = {(uint8_t)cmd, 1, 0, 0};
        put(m, g, 4);
    }
}
static void finish(struct buf *m)
{
    uint32_t len = (uint32_t)m->n;
    memcpy(m->b, &len, 4);
}
static void deliver(struct fake *f, struct buf *m)
{
    finish(m);
    if (write(f->peer, m->b, m->n) != (ssize_t)m->n)
        say("write-failed errno=%d\n", errno);
}
static void ack(struct fake *f, const struct nlmsghdr *req, int err)
{
    struct buf m;
    head(&m, NLMSG_ERROR, 0, req->nlmsg_seq, f->port, -1);
    int32_t e = err;
    put(&m, &e, 4);
    put(&m, req, sizeof *req);
    deliver(f, &m);
}

static void family(struct buf *m)
{
    a16(m, CTRL_FAMILY_ID, NL80211_ID);
    astr(m, CTRL_FAMILY_NAME, "nl80211");
    a32(m, CTRL_VERSION, 1);
    a32(m, CTRL_HDRSIZE, 0);
    a32(m, CTRL_MAXATTR, 200);
    static const char *names[] = {"config", "scan", "regulatory", "mlme"};
    size_t groups = nest_start(m, CTRL_MCAST_GROUPS);
    for (unsigned i = 0; i < 4; i++) {
        size_t g = nest_start(m, i + 1);
        a32(m, CTRL_GRP_ID, 2 + i);
        astr(m, CTRL_GRP_NAME, names[i]);
        nest_end(m, g);
    }
    nest_end(m, groups);
}

static void wiphy(struct buf *m)
{
    a32(m, A_WIPHY, 0);
    astr(m, A_WIPHY_NAME, "phy0");
    a32(m, A_GENERATION, 1);
    a8(m, A_MAX_SCAN_SSIDS, 4);
    size_t t = nest_start(m, A_SUPPORTED_IFTYPES);
    attr(m, IFTYPE_STATION, NULL, 0);
    attr(m, IFTYPE_AP, NULL, 0);
    nest_end(m, t);
    static const uint32_t cmds[] = {C_AUTHENTICATE, C_CONNECT, C_START_AP, C_PROBE_CLIENT};
    t = nest_start(m, A_SUPPORTED_COMMANDS);
    for (unsigned i = 0; i < 4; i++)
        a32(m, i + 1, cmds[i]);
    nest_end(m, t);
    static const uint32_t ciphers[] = {0x000fac01, 0x000fac05, 0x000fac02, 0x000fac04};
    attr(m, A_CIPHER_SUITES, ciphers, sizeof ciphers);
    a32(m, A_FEATURE_FLAGS, FEATURE_SK_TX_STATUS | FEATURE_INACTIVITY_TIMER);
    t = nest_start(m, A_WIPHY_BANDS);
    size_t band = nest_start(m, 0);
    uint8_t mcs[16] = {0xff};
    attr(m, BAND_HT_MCS, mcs, sizeof mcs);
    a16(m, BAND_HT_CAPA, 0x002c); /* SM power save off, short GI 20 (the AP's ht_capab) */
    a8(m, BAND_AMPDU_FACTOR, 3);
    a8(m, BAND_AMPDU_DENSITY, 5);
    size_t freqs = nest_start(m, BAND_FREQS);
    for (unsigned ch = 1; ch <= 13; ch++) {
        size_t f = nest_start(m, ch);
        a32(m, FREQ_FREQ, 2407 + 5 * ch);
        a32(m, FREQ_MAX_POWER, 2000);
        nest_end(m, f);
    }
    nest_end(m, freqs);
    static const uint32_t rates[] = {10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540};
    size_t rs = nest_start(m, BAND_RATES);
    for (unsigned i = 0; i < 12; i++) {
        size_t r = nest_start(m, i + 1);
        a32(m, RATE_RATE, rates[i]);
        nest_end(m, r);
    }
    nest_end(m, rs);
    nest_end(m, band);
    nest_end(m, t);
}

static void interface(struct buf *m)
{
    static const uint8_t mac[6] = {2, 0x10, 0x20, 0x30, 0x40, 0x50};
    a32(m, A_IFINDEX, FAKE_IFINDEX);
    astr(m, A_IFNAME, "wlan0");
    a32(m, A_WIPHY, 0);
    a32(m, A_IFTYPE, (uint32_t)iftype);
    attr(m, A_MAC, mac, 6);
    a32(m, A_GENERATION, 1);
}

static void hex(const char *name, const uint8_t *d, size_t len)
{
    say(" %s=", name);
    for (size_t i = 0; i < len; i++)
        say("%02x", d[i]);
}

/* What the driver is handed for the beacon: one line per START_AP / SET_BEACON. */
static void beacon(int cmd, const uint8_t *a, size_t len)
{
    say("%s", cmd == C_START_AP ? "start_ap" : "set_beacon");
    for (size_t at = 0; len - at >= 4;) {
        uint16_t alen, type;
        memcpy(&alen, a + at, 2);
        memcpy(&type, a + at + 2, 2);
        if (alen < 4 || alen > len - at)
            break;
        const uint8_t *d = a + at + 4;
        switch (type & 0x3fff) {
        case A_BEACON_HEAD: hex("head", d, alen - 4u); break;
        case A_BEACON_TAIL: hex("tail", d, alen - 4u); break;
        case A_IE: hex("ies", d, alen - 4u); break;
        case A_IE_PROBE_RESP: hex("probe_ies", d, alen - 4u); break;
        case A_IE_ASSOC_RESP: hex("assoc_ies", d, alen - 4u); break;
        case A_PROBE_RESP: hex("probe_resp", d, alen - 4u); break;
        case A_WIPHY_FREQ: {
            uint32_t v;
            memcpy(&v, d, 4);
            say(" freq=%u", v);
            break;
        }
        }
        at += (alen + 3u) & ~3u;
    }
    say("\n");
}

static uint32_t attr32(const uint8_t *a, size_t len, unsigned want, uint32_t dflt)
{
    for (size_t at = 0; len - at >= 4;) {
        uint16_t alen, type;
        memcpy(&alen, a + at, 2);
        memcpy(&type, a + at + 2, 2);
        if (alen < 4 || alen > len - at)
            break;
        if ((type & 0x3fff) == want && alen >= 8) {
            uint32_t v;
            memcpy(&v, a + at + 4, 4);
            return v;
        }
        at += (alen + 3u) & ~3u;
    }
    return dflt;
}

static void request(struct fake *f, const struct nlmsghdr *h)
{
    struct buf m;
    const uint8_t *g = (const uint8_t *)(h + 1);
    int dump = (h->nlmsg_flags & NLM_F_DUMP) == NLM_F_DUMP;
    if (h->nlmsg_len < sizeof *h + 4) {
        ack(f, h, -EINVAL);
        return;
    }
    const uint8_t *a = g + 4;
    size_t alen = h->nlmsg_len - sizeof *h - 4;
    if (h->nlmsg_type == GENL_CTRL && g[0] == CTRL_GETFAMILY) {
        char name[32] = "";
        for (size_t at = 0; alen - at >= 4;) {
            uint16_t l, t;
            memcpy(&l, a + at, 2);
            memcpy(&t, a + at + 2, 2);
            if (l < 4 || l > alen - at)
                break;
            if ((t & 0x3fff) == CTRL_FAMILY_NAME && l - 4u < sizeof name)
                memcpy(name, a + at + 4, l - 4u);
            at += (l + 3u) & ~3u;
        }
        say("getfamily name=%s dump=%d\n", name, dump);
        if (!dump && strcmp(name, "nl80211")) {
            ack(f, h, -ENOENT);
            return;
        }
        if (dump) {
            /* hostapd resolves the controller itself too (nl_get_multicast_id: "nlctrl") */
            head(&m, GENL_CTRL, NLM_F_MULTI, h->nlmsg_seq, f->port, CTRL_NEWFAMILY);
            a16(&m, CTRL_FAMILY_ID, GENL_CTRL);
            astr(&m, CTRL_FAMILY_NAME, "nlctrl");
            a32(&m, CTRL_VERSION, 2);
            deliver(f, &m);
        }
        head(&m, GENL_CTRL, dump ? NLM_F_MULTI : 0, h->nlmsg_seq, f->port, CTRL_NEWFAMILY);
        family(&m);
        deliver(f, &m);
    } else if (h->nlmsg_type == NL80211_ID) {
        int cmd = g[0];
        switch (cmd) {
        case C_GET_PROTOCOL_FEATURES:
            head(&m, NL80211_ID, 0, h->nlmsg_seq, f->port, cmd);
            a32(&m, A_PROTOCOL_FEATURES, 0);
            deliver(f, &m);
            break;
        case C_GET_WIPHY:
            head(&m, NL80211_ID, dump ? NLM_F_MULTI : 0, h->nlmsg_seq, f->port, C_NEW_WIPHY);
            wiphy(&m);
            deliver(f, &m);
            break;
        case C_GET_INTERFACE:
            head(&m, NL80211_ID, dump ? NLM_F_MULTI : 0, h->nlmsg_seq, f->port, C_NEW_INTERFACE);
            interface(&m);
            deliver(f, &m);
            break;
        case C_SET_INTERFACE:
            iftype = (int)attr32(a, alen, A_IFTYPE, (uint32_t)iftype);
            say("set_interface type=%d\n", iftype);
            break;
        case C_START_AP:
        case C_SET_BEACON:
            beacon(cmd, a, alen);
            break;
        case C_AP_CH_SWITCH: {
            uint32_t freq = attr32(a, alen, A_WIPHY_FREQ, 0), count = attr32(a, alen, A_CH_SWITCH_COUNT, 0);
            char want[16];
            snprintf(want, sizeof want, "2503%02x%02x%02x", 0, (freq - 2407) / 5, count);
            int element = beacon_has(want);
            say("ap_ch_switch freq=%u count=%u type=%u element=%d\n", freq, count,
                attr32(a, alen, A_CHANNEL_TYPE, 0), element);
            const char *hostapd = getenv("STANDIN_HOSTAPD");
            if (element && hostapd) {
                pending_freq = freq;
                kill((pid_t)atoi(hostapd), SIGUSR2);
            }
            break;
        }
        default:
            say("cmd=%d\n", cmd);
        }
    } else
        say("type=%u\n", h->nlmsg_type);
    if (dump) {
        head(&m, NLMSG_DONE, NLM_F_MULTI, h->nlmsg_seq, f->port, -1);
        int32_t zero = 0;
        put(&m, &zero, 4);
        deliver(f, &m);
    } else if (h->nlmsg_flags & NLM_F_ACK)
        ack(f, h, 0);
    if (pending_freq) {
        for (int fd = 0; fd < 1024; fd++)
            if (fds[fd].kind == GENL && fds[fd].mlme)
                notify(&fds[fd], pending_freq);
        pending_freq = 0;
    }
}

static void handle(struct fake *f, const uint8_t *b, size_t len)
{
    for (size_t at = 0; len - at >= sizeof(struct nlmsghdr);) {
        struct nlmsghdr h;
        memcpy(&h, b + at, sizeof h);
        if (h.nlmsg_len < sizeof h || h.nlmsg_len > len - at)
            break;
        static uint8_t copy[8192];
        if (h.nlmsg_len <= sizeof copy) {
            memcpy(copy, b + at, h.nlmsg_len);
            request(f, (const struct nlmsghdr *)copy);
        }
        at += NLMSG_ALIGN(h.nlmsg_len);
    }
}

/* The completion event (TI cfg80211 nl80211_ch_switch_notify: ifindex, freq, type HT20). */
static void notify(struct fake *f, uint32_t freq)
{
    struct buf m;
    head(&m, NL80211_ID, 0, 0, 0, C_CH_SWITCH_NOTIFY);
    a32(&m, A_IFINDEX, FAKE_IFINDEX);
    a32(&m, A_WIPHY_FREQ, freq);
    a32(&m, A_CHANNEL_TYPE, 1);
    deliver(f, &m);
}

/* SIGUSR2 in hostapd: the firmware has switched. */
static void completion(int sig)
{
    (void)sig;
    const char *freq = getenv("STANDIN_FREQ");
    for (int fd = 0; fd < 1024; fd++)
        if (fds[fd].kind == GENL && fds[fd].mlme)
            notify(&fds[fd], (uint32_t)atoi(freq ? freq : "2412"));
}

/* Whether the last beacon tail in the shared log holds want (hex). */
static int beacon_has(const char *want)
{
    const char *path = getenv("STANDIN_LOG");
    FILE *in = path ? fopen(path, "r") : NULL;
    static char line[16384], last[16384];
    last[0] = 0;
    while (in && fgets(line, sizeof line, in))
        if (!strncmp(line, "set_beacon ", 11) || !strncmp(line, "start_ap ", 9))
            strcpy(last, line);
    if (in)
        fclose(in);
    char *tail = strstr(last, " tail=");
    if (!tail)
        return 0;
    tail += 6;
    tail[strcspn(tail, " \n")] = 0;
    return strstr(tail, want) != NULL;
}

#define RESOLVE(name) (*(void **)&real_##name = dlsym(RTLD_NEXT, #name))
__attribute__((constructor)) static void init(void)
{
    RESOLVE(socket), RESOLVE(bind), RESOLVE(getsockname), RESOLVE(setsockopt), RESOLVE(sendmsg);
    RESOLVE(sendto), RESOLVE(send), RESOLVE(recvmsg), RESOLVE(recvfrom), RESOLVE(close);
    RESOLVE(ioctl), RESOLVE(open), RESOLVE(open64);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = completion;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR2, &sa, NULL);
}

/* ---- the interposed calls -------------------------------------------- */
int socket(int domain, int type, int protocol)
{
    enum kind k = domain == AF_NETLINK && protocol == NETLINK_GENERIC ? GENL
                  : domain == AF_NETLINK && protocol == NETLINK_ROUTE ? ROUTE
                  : domain == AF_PACKET                              ? PACKET
                                                                     : NONE;
    if (k == NONE)
        return LOAD(socket)(domain, type, protocol);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | (type & (SOCK_CLOEXEC | SOCK_NONBLOCK)), 0, pair))
        return -1;
    if (pair[0] >= 1024) {
        LOAD(close)(pair[0]);
        LOAD(close)(pair[1]);
        errno = EMFILE;
        return -1;
    }
    fds[pair[0]] = (struct fake){k, pair[1], 0, 0};
    say("socket kind=%d fd=%d\n", k, pair[0]);
    return pair[0];
}

int bind(int fd, const struct sockaddr *addr, socklen_t len)
{
    struct fake *f = fake(fd);
    if (!f)
        return LOAD(bind)(fd, addr, len);
    if (f->kind != PACKET && len >= sizeof(struct sockaddr_nl))
        f->port = ((const struct sockaddr_nl *)addr)->nl_pid;
    if (!f->port)
        f->port = (uint32_t)getpid() + (uint32_t)fd * 0x10000u;
    return 0;
}

int getsockname(int fd, struct sockaddr *addr, socklen_t *len)
{
    struct fake *f = fake(fd);
    if (!f)
        return LOAD(getsockname)(fd, addr, len);
    struct sockaddr_nl nl = {.nl_family = AF_NETLINK, .nl_pid = f->port};
    memcpy(addr, &nl, *len < sizeof nl ? *len : sizeof nl);
    *len = sizeof nl;
    return 0;
}

int setsockopt(int fd, int level, int name, const void *value, socklen_t len)
{
    struct fake *f = fake(fd);
    if (!f)
        return LOAD(setsockopt)(fd, level, name, value, len);
    if (level == SOL_NETLINK && name == NETLINK_ADD_MEMBERSHIP && len >= 4) {
        uint32_t g;
        memcpy(&g, value, 4);
        if (g == MLME_GROUP)
            f->mlme = 1;
        say("join group=%u\n", g);
    }
    return 0;
}

static ssize_t take(struct fake *f, const struct iovec *iov, size_t n)
{
    static uint8_t b[65536];
    size_t len = 0;
    for (size_t i = 0; i < n; i++) {
        size_t c = iov[i].iov_len < sizeof b - len ? iov[i].iov_len : sizeof b - len;
        memcpy(b + len, iov[i].iov_base, c);
        len += c;
    }
    if (f->kind == GENL)
        handle(f, b, len);
    return (ssize_t)len;
}

ssize_t sendmsg(int fd, const struct msghdr *msg, int flags)
{
    struct fake *f = fake(fd);
    return f ? take(f, msg->msg_iov, msg->msg_iovlen) : LOAD(sendmsg)(fd, msg, flags);
}

ssize_t sendto(int fd, const void *buf, size_t len, int flags, const struct sockaddr *to, socklen_t tolen)
{
    struct fake *f = fake(fd);
    struct iovec v = {(void *)buf, len};
    return f ? take(f, &v, 1) : LOAD(sendto)(fd, buf, len, flags, to, tolen);
}

ssize_t send(int fd, const void *buf, size_t len, int flags)
{
    struct fake *f = fake(fd);
    struct iovec v = {(void *)buf, len};
    return f ? take(f, &v, 1) : LOAD(send)(fd, buf, len, flags);
}

static void kernel_address(struct sockaddr *addr, socklen_t *len)
{
    struct sockaddr_nl nl = {.nl_family = AF_NETLINK};
    if (addr && len) {
        memcpy(addr, &nl, *len < sizeof nl ? *len : sizeof nl);
        *len = sizeof nl;
    }
}

ssize_t recvmsg(int fd, struct msghdr *msg, int flags)
{
    struct fake *f = fake(fd);
    if (!f)
        return LOAD(recvmsg)(fd, msg, flags);
    /* a datagram of the pair has no netlink address: the kernel's, as libnl expects */
    struct sockaddr *name = msg->msg_name;
    socklen_t cap = msg->msg_namelen;
    msg->msg_name = NULL;
    msg->msg_namelen = 0;
    ssize_t n = LOAD(recvmsg)(fd, msg, flags);
    msg->msg_name = name;
    msg->msg_namelen = cap;
    if (n >= 0)
        kernel_address(name, &msg->msg_namelen);
    return n;
}

ssize_t recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *from, socklen_t *fromlen)
{
    struct fake *f = fake(fd);
    if (!f)
        return LOAD(recvfrom)(fd, buf, len, flags, from, fromlen);
    ssize_t n = LOAD(recvfrom)(fd, buf, len, flags, NULL, NULL);
    if (n >= 0)
        kernel_address(from, fromlen);
    return n;
}

int close(int fd)
{
    struct fake *f = fake(fd);
    if (f) {
        LOAD(close)(f->peer);
        f->kind = NONE;
    }
    return LOAD(close)(fd);
}

int ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    struct ifreq *ifr = arg;
    int ours = request >= 0x8900 && request < 0x8a00 && ifr && !strncmp(ifr->ifr_name, "wlan0", IFNAMSIZ);
    if (!ours)
        return LOAD(ioctl)(fd, request, arg);
    switch (request) {
    case SIOCGIFINDEX:
        ifr->ifr_ifindex = FAKE_IFINDEX;
        return 0;
    case SIOCGIFFLAGS:
        ifr->ifr_flags = (short)(ifup ? IFF_UP | IFF_RUNNING | IFF_BROADCAST | IFF_MULTICAST : IFF_BROADCAST | IFF_MULTICAST);
        return 0;
    case SIOCSIFFLAGS:
        ifup = !!(ifr->ifr_flags & IFF_UP);
        say("ifflags up=%d\n", ifup);
        return 0;
    case SIOCGIFHWADDR: {
        static const uint8_t mac[6] = {2, 0x10, 0x20, 0x30, 0x40, 0x50};
        ifr->ifr_hwaddr.sa_family = 1; /* ARPHRD_ETHER */
        memcpy(ifr->ifr_hwaddr.sa_data, mac, 6);
        return 0;
    }
    default:
        say("ioctl request=%#lx\n", request);
        return 0;
    }
}

unsigned int if_nametoindex(const char *name)
{
    if (!strcmp(name, "wlan0"))
        return FAKE_IFINDEX;
    errno = ENODEV;
    return 0;
}

char *if_indextoname(unsigned int index, char *name)
{
    if (index != FAKE_IFINDEX) {
        errno = ENXIO;
        return NULL;
    }
    return strcpy(name, "wlan0");
}

static int refuse(const char *path)
{
    /* no rfkill switch in the stand-in (the host's would answer for the host's radios) */
    if (!strcmp(path, "/dev/rfkill")) {
        errno = ENOENT;
        return 1;
    }
    return 0;
}

int open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return refuse(path) ? -1 : LOAD(open)(path, flags, mode);
}

int open64(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    return refuse(path) ? -1 : LOAD(open64)(path, flags, mode);
}
