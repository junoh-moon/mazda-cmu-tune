/* Wireless AA's private DHCPv4 pool. Local refusing DNS, no relay or default route. */
#define _GNU_SOURCE
#include "dhcp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <linux/if_packet.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

enum {
    BOOTP_OPTIONS = 240, BOOTP_XID = 4, BOOTP_FLAGS = 10, BOOTP_CIADDR = 12,
    BOOTP_YIADDR = 16, BOOTP_GIADDR = 24, BOOTP_CHADDR = 28, BOOTP_COOKIE = 236,
    DHCP_DISCOVER = 1, DHCP_OFFER, DHCP_REQUEST, DHCP_DECLINE, DHCP_ACK,
    DHCP_NAK, DHCP_RELEASE, DHCP_INFORM,
    OPT_SUBNET = 1, OPT_DNS = 6, OPT_REQUEST = 50, OPT_LEASE = 51, OPT_TYPE = 53, OPT_SERVER = 54,
    OFFER_SECONDS = 60, LEASE_SECONDS = 3600, DECLINE_SECONDS = 3600,
    POOL_START = 100, POOL_COUNT = 6, PORT_SERVER = 67, PORT_CLIENT = 68,
    IP_LEN = 20, UDP_LEN = 8
};

static const char interface[] = "wlan0";
static const uint8_t cookie[] = {99, 130, 83, 99};
static const uint8_t empty_mac[6];

struct request {
    uint32_t server, address, seconds, ciaddr;
    unsigned type;
    int have_server, have_address, have_seconds;
};

struct lease {
    uint8_t mac[6];
    time_t until;
};

struct server {
    uint32_t ip, prefix;
    int dir, tx, ifindex;
    struct lease pool[POOL_COUNT];
};

static uint32_t get_ip(const uint8_t *bytes)
{
    uint32_t ip;
    memcpy(&ip, bytes, sizeof ip);
    return ip;
}

static void put_ip(uint8_t *bytes, uint32_t ip)
{
    memcpy(bytes, &ip, sizeof ip);
}

static void put_u16(uint8_t *bytes, unsigned n)
{
    bytes[0] = n >> 8;
    bytes[1] = n;
}

static int parse(const uint8_t *msg, size_t len, struct request *r)
{
    if (len <= BOOTP_OPTIONS || msg[0] != 1 || msg[1] != 1 || msg[2] != 6 ||
        get_ip(msg + BOOTP_GIADDR) || (msg[BOOTP_CHADDR] & 1) ||
        !memcmp(msg + BOOTP_CHADDR, empty_mac, sizeof empty_mac) ||
        memcmp(msg + BOOTP_COOKIE, cookie, sizeof cookie))
        return 0;
    r->ciaddr = get_ip(msg + BOOTP_CIADDR);
    for (size_t at = BOOTP_OPTIONS; at < len;) {
        unsigned option = msg[at++];
        if (option == 255)
            return r->type != 0;
        if (!option)
            continue;
        if (at == len || msg[at] > len - at - 1)
            return 0;
        unsigned size = msg[at++];
        switch (option) {
        case OPT_TYPE:
            if (size != 1 || r->type || !msg[at])
                return 0;
            r->type = msg[at];
            break;
        case OPT_REQUEST:
            if (size != 4 || r->have_address)
                return 0;
            r->address = get_ip(msg + at);
            r->have_address = 1;
            break;
        case OPT_SERVER:
            if (size != 4 || r->have_server)
                return 0;
            r->server = get_ip(msg + at);
            r->have_server = 1;
            break;
        case OPT_LEASE:
            if (size != 4 || r->have_seconds)
                return 0;
            r->seconds = ntohl(get_ip(msg + at));
            r->have_seconds = 1;
            break;
        }
        at += size;
    }
    return 0;
}

static uint32_t lease_ip(const struct server *s, int index)
{
    return htonl(s->prefix + POOL_START + index);
}

/* BusyBox 1.19.2 files.c/dhcpd.h. Keep the last complete set for the stock
 * server, including an OFFER that the phone could already be selecting.
 * The directory has already been checked to be RAM-backed. */
static int save_leases(const struct server *s, time_t now, time_t wall)
{
    uint8_t image[8 + 36 * POOL_COUNT] = {0};
    uint64_t stamp = (uint64_t)wall;
    size_t len = 8;
    for (int i = 7; i >= 0; i--) {
        image[i] = stamp;
        stamp >>= 8;
    }
    for (int i = 0; i < POOL_COUNT; i++) {
        const struct lease *l = &s->pool[i];
        if (l->until <= now)
            continue;
        put_ip(image + len, htonl(l->until - now));
        put_ip(image + len + 4, lease_ip(s, i));
        memcpy(image + len + 8, l->mac, sizeof l->mac);
        len += 36;
    }
    int fd = openat(s->dir, "leases.tmp", O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;
    ssize_t wrote = write(fd, image, len);
    int closed = close(fd);
    if (wrote != (ssize_t)len || closed || renameat(s->dir, "leases.tmp", s->dir, "leases"))
        return -1;
    return 0;
}

static unsigned sum_words(const uint8_t *p, size_t len)
{
    unsigned sum = 0;
    for (; len >= 2; len -= 2, p += 2)
        sum += (p[0] << 8) + p[1];
    return len ? sum + (p[0] << 8) : sum;
}

static unsigned checksum(unsigned sum)
{
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return ~sum & 0xffff;
}

static uint8_t *option_ip(uint8_t *p, unsigned code, uint32_t ip)
{
    p[0] = code;
    p[1] = 4;
    put_ip(p + 2, ip);
    return p + 6;
}

static int reply(const struct server *s, const uint8_t *msg, const struct request *r,
                 unsigned type, uint32_t address, uint32_t seconds)
{
    uint8_t wire[IP_LEN + UDP_LEN + BOOTP_OPTIONS + 28] = {0};
    uint8_t *udp = wire + IP_LEN, *bootp = udp + UDP_LEN;
    uint8_t *opts = bootp + BOOTP_OPTIONS;
    bootp[0] = 2;
    bootp[1] = 1;
    bootp[2] = 6;
    memcpy(bootp + BOOTP_XID, msg + BOOTP_XID, 4);
    memcpy(bootp + BOOTP_FLAGS, msg + BOOTP_FLAGS, 2);
    put_ip(bootp + BOOTP_CIADDR, r->ciaddr);
    put_ip(bootp + BOOTP_YIADDR, address);
    memcpy(bootp + BOOTP_CHADDR, msg + BOOTP_CHADDR, 6);
    memcpy(bootp + BOOTP_COOKIE, cookie, sizeof cookie);
    *opts++ = OPT_TYPE;
    *opts++ = 1;
    *opts++ = type;
    opts = option_ip(opts, OPT_SERVER, s->ip);
    if (seconds)
        opts = option_ip(opts, OPT_LEASE, htonl(seconds));
    if (type != DHCP_NAK) {
        opts = option_ip(opts, OPT_SUBNET, htonl(0xffffff00));
        opts = option_ip(opts, OPT_DNS, s->ip);
    }
    *opts++ = 255;

    int broadcast = type == DHCP_NAK || !r->ciaddr || (msg[BOOTP_FLAGS] & 0x80);
    struct sockaddr_ll peer = {
        .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IP), .sll_ifindex = s->ifindex,
        .sll_halen = 6
    };
    if (broadcast)
        memset(peer.sll_addr, 255, 6);
    else
        memcpy(peer.sll_addr, msg + BOOTP_CHADDR, 6);
    size_t len = opts - wire, udp_len = len - IP_LEN;
    wire[0] = 0x45;
    put_u16(wire + 2, len);
    wire[8] = 64;
    wire[9] = IPPROTO_UDP;
    put_ip(wire + 12, s->ip);
    put_ip(wire + 16, broadcast ? INADDR_BROADCAST : r->ciaddr);
    put_u16(wire + 10, checksum(sum_words(wire, IP_LEN)));
    put_u16(udp, PORT_SERVER);
    put_u16(udp + 2, PORT_CLIENT);
    put_u16(udp + 4, udp_len);
    unsigned udp_sum = checksum(sum_words(wire + 12, 8) + IPPROTO_UDP + udp_len +
                                sum_words(udp, udp_len));
    put_u16(udp + 6, udp_sum ? udp_sum : 0xffff);
    return sendto(s->tx, wire, len, MSG_DONTWAIT, (void *)&peer, sizeof peer) == (ssize_t)len ? 0 : -1;
}

static int handle(struct server *s, const uint8_t *msg, size_t len)
{
    struct request r = {0};
    if (!parse(msg, len, &r) || (r.have_server && r.server != s->ip))
        return 0;
    struct timespec clock;
    if (clock_gettime(CLOCK_MONOTONIC, &clock))
        return -1;
    time_t now = clock.tv_sec;
    int known = -1, requested = -1, available = -1;
    for (int i = 0; i < POOL_COUNT; i++) {
        const struct lease *l = &s->pool[i];
        if (!memcmp(l->mac, msg + BOOTP_CHADDR, sizeof l->mac))
            known = i;
        if (l->until <= now) {
            if (r.have_address && lease_ip(s, i) == r.address)
                requested = i;
            if (available < 0 || l->until < s->pool[available].until)
                available = i;
        }
    }
    uint32_t seconds = LEASE_SECONDS;
    if (r.have_seconds && r.seconds < seconds)
        seconds = r.seconds < OFFER_SECONDS ? OFFER_SECONDS : r.seconds;
    unsigned type;
    int index = known;
    switch (r.type) {
    case DHCP_DISCOVER:
        if (r.ciaddr)
            return 0;
        if (index < 0)
            index = requested >= 0 ? requested : available;
        if (index < 0)
            return 0;
        type = DHCP_OFFER;
        /* A repeated DISCOVER must not shorten a still-valid ACKed lease. */
        if (s->pool[index].until >= now + OFFER_SECONDS && index == known)
            return reply(s, msg, &r, type, lease_ip(s, index), seconds);
        s->pool[index].until = now + OFFER_SECONDS;
        memcpy(s->pool[index].mac, msg + BOOTP_CHADDR, sizeof s->pool[index].mac);
        break;
    case DHCP_REQUEST: {
        uint32_t target = r.have_address ? r.address : r.ciaddr;
        if (!target)
            return 0;
        if (index < 0 || target != lease_ip(s, index)) {
            if (r.have_address || r.have_server)
                return reply(s, msg, &r, DHCP_NAK, 0, 0);
            return 0;
        }
        type = DHCP_ACK;
        s->pool[index].until = now + seconds;
        break;
    }
    case DHCP_DECLINE:
        if (!r.have_server || !r.have_address || index < 0 || r.address != lease_ip(s, index))
            return 0;
        s->pool[index].until = now + DECLINE_SECONDS;
        memset(s->pool[index].mac, 0, sizeof s->pool[index].mac);
        type = 0;
        break;
    case DHCP_RELEASE:
        if (!r.have_server || index < 0 || r.ciaddr != lease_ip(s, index))
            return 0;
        s->pool[index].until = now;
        type = 0;
        break;
    case DHCP_INFORM:
        if (r.ciaddr && (ntohl(r.ciaddr) & 0xffffff00) == s->prefix)
            return reply(s, msg, &r, DHCP_ACK, 0, 0);
        return 0;
    default:
        return 0;
    }
    time_t wall = time(NULL);
    if (wall < 0 || save_leases(s, now, wall))
        return -1;
    return type ? reply(s, msg, &r, type, lease_ip(s, index), seconds) : 0;
}

int ap_dhcp(int argc, char **argv)
{
    /* The daemon's task and memory rows and every name-based check (pidof,
     * stop_waa.sh) know the child by this name, not as a second waa-guard. */
    (void)!prctl(PR_SET_NAME, "waa-dhcp", 0, 0, 0);
    struct server server = {0};
    if (argc != 4 || inet_pton(AF_INET, argv[3], &server.ip) != 1 || (ntohl(server.ip) & 255) != 1)
        return 64;
    const char *end = strrchr(argv[2], '/');
    char dir[512];
    if (!end || end == argv[2] || strcmp(end, "/dhcp.conf") || (size_t)(end - argv[2]) >= sizeof dir)
        return 64;
    memcpy(dir, argv[2], end - argv[2]);
    dir[end - argv[2]] = 0;
    umask(077);
    server.dir = open(dir, O_DIRECTORY | O_RDONLY | O_NOFOLLOW);
    struct statfs fs;
    if (server.dir < 0 || fstatfs(server.dir, &fs) || ((unsigned long)fs.f_type != TMPFS_MAGIC && (unsigned long)fs.f_type != RAMFS_MAGIC))
        return 65;
    int life = openat(server.dir, "dhcp.life", O_RDWR | O_NONBLOCK | O_NOFOLLOW);
    struct stat pipe;
    if (life < 0 || fstat(life, &pipe) || !S_ISFIFO(pipe.st_mode))
        return 66;
    server.prefix = ntohl(server.ip) & 0xffffff00;

    int rx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    memcpy(ifr.ifr_name, interface, sizeof interface);
    if (rx < 0 || ioctl(rx, SIOCGIFADDR, &ifr) ||
        ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr != server.ip ||
        ioctl(rx, SIOCGIFINDEX, &ifr) || ifr.ifr_ifindex <= 0)
        return 67;
    server.ifindex = ifr.ifr_ifindex;
    server.tx = socket(AF_PACKET, SOCK_DGRAM, 0);
    struct sockaddr_in bound;
    memset(&bound, 0, sizeof bound);
    bound.sin_family = AF_INET;
    bound.sin_port = htons(PORT_SERVER);
    if (server.tx < 0 || setsockopt(rx, SOL_SOCKET, SO_BINDTODEVICE, interface, sizeof interface) ||
        bind(rx, (void *)&bound, sizeof bound))
        return 68;

    /* The worker owns signal handling, identity, and the stock replacement.
     * Every refusal below keeps its own exit code for the worker's
     * "dhcp exited status=" row (waa/daemon/README.md has the list). */
    for (;;) {
        uint8_t msg[1472];
        struct sockaddr_in from;
        socklen_t size = sizeof from;
        ssize_t n = recvfrom(rx, msg, sizeof msg, MSG_TRUNC, (void *)&from, &size);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return 69;
        }
        if (size == sizeof from && from.sin_port == htons(PORT_CLIENT) && n <= (ssize_t)sizeof msg &&
            handle(&server, msg, n))
            return 70;
    }
}
