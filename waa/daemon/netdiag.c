/* The coordinator can wait seconds for stock services. Keep DNS on its own
 * poll in the same daemon, from the AP address notification through release. */
#define _GNU_SOURCE
#include "netdiag.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { DNS_REPLY_MAX = 12 + 255 + 4, TCP_CLIENTS = 6, TCP_IDLE_MS = 10000, MINUTE = 60000 };
enum { CONTROL, DATAGRAM, LISTENER, PACKETS, FIRST_CLIENT };
enum dest { AP, LAN, OFF, DEST_COUNT };
enum port { UDP53, TCP53, DOT, WEB, TLS, QUIC, TCP, UDP, ICMP, ARP, OTHER, PORT_COUNT };
static const char *const destinations[] = {"ap", "lan", "off"};
static const char *const ports[] = {"udp53","tcp53","tcp853","tcp80","tcp443","udp443","tcp","udp","icmp","arp","other"};

struct count { unsigned packets; unsigned long long bytes; };
struct sample {
    char names[8][254];
    unsigned used, queries, naver, unnamed, extra, drops;
    int activity, udp, tcp, capture;
    long long session;
    struct count traffic[DEST_COUNT][PORT_COUNT];
};

static unsigned u16(const uint8_t *p) { return ((unsigned)p[0] << 8) | p[1]; }
static uint32_t u32(const uint8_t *p) { return ((uint32_t)u16(p) << 16) | u16(p + 2); }

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void remember(struct sample *s, const char *name)
{
    /* Record the timing even if the eight example names filled earlier. */
    static const char *const domains[] = {"naver.com", "naver.net", "pstatic.net"};
    size_t len = strlen(name);
    for (unsigned i = 0; i < sizeof domains / sizeof *domains; i++) {
        size_t n = strlen(domains[i]);
        if (len >= n && (len == n || name[len-n-1] == '.') && !strcmp(name + len-n, domains[i])) {
            s->naver++;
            break;
        }
    }
    for (unsigned i = 0; i < s->used; i++)
        if (!strcmp(name, s->names[i]))
            return;
    if (s->used < sizeof s->names / sizeof s->names[0])
        strcpy(s->names[s->used++], name);
    else
        s->extra++;
}

/* A refusal needs only the header and original question (including case,
 * type and class). Never echo additional records, answer data or log arbitrary
 * label bytes. A question we cannot echo safely still gets header-only REFUSED. */
static size_t refusal(struct sample *s, const uint8_t *q, size_t n, uint8_t *out)
{
    if (n < 12 || (q[2] & 0x80))
        return 0;
    memset(out, 0, 12);
    memcpy(out, q, 2);
    out[2] = 0x80 | (q[2] & 0x79); /* QR, opcode, RD */
    out[3] = 5 | (q[3] & 0x10);    /* REFUSED, CD */
    s->queries++;
    char name[254];
    size_t len = 0, at = 12;
    int printable = 1;
    if (u16(q + 4) == 1) {
        while (at < n && q[at] && q[at] <= 63) {
            unsigned label = q[at++];
            if (at + label > n || len + (len != 0) + label >= sizeof name) {
                s->unnamed++;
                return 12;
            }
            if (len)
                name[len++] = '.';
            for (unsigned i = 0; i < label; i++) {
                unsigned c = q[at++];
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
                    printable = 0;
                name[len++] = (char)c;
            }
        }
        if (at + 5 <= n && !q[at] && at + 5 <= DNS_REPLY_MAX) {
            out[5] = 1;
            memcpy(out + 12, q + 12, at + 5 - 12);
            if (len && printable) {
                name[len] = 0;
                remember(s, name);
            } else
                s->unnamed++;
            return at + 5;
        }
    }
    s->unnamed++;
    return 12;
}

/* Cooked packets start at the network header. Reject output and the phone's
 * projection stream in the kernel; copy at most 96 header bytes per other
 * packet. No receive wakeups or payload copies for AA, even at video rate. */
static int capture_open(uint32_t ip, unsigned aa_port)
{
    struct sock_filter ins[] = {
        BPF_STMT(BPF_LD|BPF_B|BPF_ABS, SKF_AD_OFF + SKF_AD_PKTTYPE),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K, PACKET_OUTGOING, 12, 0),
        BPF_STMT(BPF_LD|BPF_H|BPF_ABS, SKF_AD_OFF + SKF_AD_PROTOCOL),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K, ETH_P_ARP, 9, 0),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K, ETH_P_IPV6, 8, 0),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K, ETH_P_IP, 0, 8),
        BPF_STMT(BPF_LD|BPF_B|BPF_ABS, 9),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K, IPPROTO_TCP, 0, 5),
        BPF_STMT(BPF_LD|BPF_W|BPF_ABS, 16),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K, ip, 0, 3),
        BPF_STMT(BPF_LDX|BPF_B|BPF_MSH, 0),
        BPF_STMT(BPF_LD|BPF_H|BPF_IND, 2),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K, aa_port, 1, 0),
        BPF_STMT(BPF_RET|BPF_K, 96),
        BPF_STMT(BPF_RET|BPF_K, 0)
    };
    struct sock_fprog filter = {sizeof ins / sizeof ins[0], ins};
    struct sockaddr_ll sa = {.sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL),
                             .sll_ifindex = (int)if_nametoindex("wlan0")};
    int fd = socket(AF_PACKET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd >= 0 && (!sa.sll_ifindex || setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &filter, sizeof filter) ||
                    bind(fd, (void *)&sa, sizeof sa))) {
        close(fd);
        fd = -1;
    }
    return fd;
}

static enum dest target(uint32_t dst, uint32_t ap)
{
    if (dst == ap) return AP;
    if ((dst >> 8) == (ap >> 8) || dst == 0xffffffff || (dst >> 28) == 14)
        return LAN;
    return OFF;
}

static enum port port_class(unsigned proto, unsigned dport)
{
    if (proto == IPPROTO_TCP) {
        switch (dport) {
        case 53: return TCP53;
        case 853: return DOT;
        case 80: return WEB;
        case 443: return TLS;
        default: return TCP;
        }
    }
    if (proto == IPPROTO_UDP)
        return dport == 53 ? UDP53 : dport == 443 ? QUIC : UDP;
    return proto == IPPROTO_ICMP || proto == IPPROTO_ICMPV6 ? ICMP : OTHER;
}

static void count_packet(struct sample *s, uint32_t ap, unsigned type, const uint8_t *p, size_t n)
{
    enum dest dst;
    enum port kind;
    unsigned bytes;
    if (type == ETH_P_ARP && n >= 28 && u16(p + 2) == ETH_P_IP && p[4] == 6 && p[5] == 4) {
        dst = target(u32(p + 24), ap);
        kind = ARP;
        bytes = 28;
    } else if (type == ETH_P_IP && n >= 20 && (p[0] >> 4) == 4) {
        unsigned head = (p[0] & 15) * 4;
        bytes = u16(p + 2);
        if (head < 20 || bytes < head) return;
        dst = target(u32(p + 16), ap);
        kind = port_class(p[9], !(u16(p + 6) & 0x1fff) && head + 4 <= n ? u16(p + head + 2) : 0);
    } else if (type == ETH_P_IPV6 && n >= 40 && (p[0] >> 4) == 6) {
        dst = (p[24] == 0xff || (u16(p + 24) & 0xffc0) == 0xfe80) ? LAN : OFF;
        bytes = 40 + u16(p + 4);
        kind = port_class(p[6], n >= 44 ? u16(p + 42) : 0);
    } else
        return;
    struct count *c = &s->traffic[dst][kind];
    c->packets++;
    c->bytes += bytes;
    s->activity = 1;
}

static void capture(struct sample *s, int fd, uint32_t ip)
{
    for (unsigned i = 0; i < 32; i++) {
        uint8_t header[96];
        struct sockaddr_ll from;
        socklen_t len = sizeof from;
        ssize_t n = recvfrom(fd, header, sizeof header, MSG_DONTWAIT, (void *)&from, &len);
        if (n <= 0) break;
        count_packet(s, ip, ntohs(from.sll_protocol), header, (size_t)n);
    }
}

static struct { struct in_addr ip; unsigned aa_port; int read, write; pthread_t thread; } worker = {.write = -1};
/* One bounded message per row. Only the coordinator touches the flash
 * writer and its retention budget. Slow flash cannot delay a DNS reply. */
static void publish(const char *line)
{
    (void)send(worker.read, line, strlen(line), MSG_NOSIGNAL);
}

void netdiag_drain(void)
{
    static unsigned missed;
    char row[4096 + 32];
    ssize_t n;
    while (worker.write >= 0 && (n = recv(worker.write, row, 4096, MSG_DONTWAIT)) > 0) {
        if (missed && row[n-1] == '\n')
            snprintf(row+n-1, sizeof row-n+1, " missed=%u\n", missed);
        else
            row[n] = 0;
        if (netdiag_write(row)) missed = 0;
        else missed++;
    }
}

/* Sparse pairs are network-layer packets/bytes. A minute with only AA has an
 * explicit zero during the session. A parked AP with no activity writes none. */
static void emit(struct sample *s, long long now, int active)
{
    if (!s->activity && !s->queries && !s->drops && !active)
        return;
    char row[4096];
    int used = snprintf(row, sizeof row, "%lld dns n=%u names=%s", now, s->queries, s->used ? "" : "-");
    for (unsigned i = 0; i < s->used; i++)
        used += snprintf(row + used, sizeof row - used, "%s%s", i ? "," : "", s->names[i]);
    used += snprintf(row + used, sizeof row - used, " naver=%u session=%lld ready=%d traffic=%d lost=%u unnamed=%u extra=%u",
                     s->naver, s->session, s->udp && s->tcp, s->capture, s->drops, s->unnamed, s->extra);
    /* 8 * 254 bytes of names and 33 bounded (10 + 20 digit) counter pairs fit. */
    for (unsigned d = 0; d < DEST_COUNT; d++)
        for (unsigned k = 0; k < PORT_COUNT; k++) {
            const struct count *c = &s->traffic[d][k];
            if (c->packets)
                used += snprintf(row + used, sizeof row - used, " %s.%s=%u/%llu",
                                 destinations[d], ports[k], c->packets, c->bytes);
        }
    strcpy(row + used, "\n");
    publish(row);
    memset(s->traffic, 0, sizeof s->traffic);
    s->queries = s->naver = s->activity = s->drops = 0;
}

static int dns_socket(int type, struct in_addr ip)
{
    int fd = socket(AF_INET, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr = ip, .sin_zero = {0}};
    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "wlan0", sizeof "wlan0") ||
        (type == SOCK_STREAM && setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes)) ||
        bind(fd, (void *)&addr, sizeof addr) || (type == SOCK_STREAM && listen(fd, TCP_CLIENTS))) {
        close(fd);
        return -1;
    }
    return fd;
}

static void udp_query(struct sample *s, int fd)
{
    struct sockaddr_in peer;
    socklen_t len = sizeof peer;
    uint8_t q[DNS_REPLY_MAX], r[DNS_REPLY_MAX];
    ssize_t n = recvfrom(fd, q, sizeof q, 0, (void *)&peer, &len);
    size_t size = n > 0 ? refusal(s, q, (size_t)n, r) : 0;
    if (size)
        (void)sendto(fd, r, size, MSG_DONTWAIT, (void *)&peer, len);
}

struct client {
    uint8_t prefix[2], question[DNS_REPLY_MAX], response[2 + DNS_REPLY_MAX];
    unsigned received, sent, reply;
    long long expires;
};

/* One nonblocking step per peer; stalled or split TCP frames cannot hold UDP,
 * DHCP or another peer. Drain long (EDNS/padded) frames without retaining them. */
static int tcp_query(struct sample *s, int fd, struct client *c, long long now)
{
    if (!c->reply) {
        uint8_t discard[2048];
        uint8_t *buf = c->prefix;
        unsigned need = 2;
        if (c->received >= 2) {
            unsigned have = c->received - 2;
            need = u16(c->prefix) - have;
            buf = discard;
            unsigned cap = sizeof discard;
            if (have < sizeof c->question) {
                buf = c->question + have;
                cap = sizeof c->question - have;
            }
            if (need > cap) need = cap;
        } else {
            buf += c->received;
            need -= c->received;
        }
        ssize_t n = recv(fd, buf, need, 0);
        if (n <= 0) return n < 0 && (errno == EAGAIN || errno == EINTR);
        c->received += (unsigned)n;
        c->expires = now + TCP_IDLE_MS;
        if (c->received < 2 || c->received < 2 + u16(c->prefix)) return 1;
        unsigned len = c->received - 2;
        size_t reply = refusal(s, c->question, len < sizeof c->question ? len : sizeof c->question, c->response + 2);
        if (!reply) return 0;
        c->response[0] = reply >> 8;
        c->response[1] = reply;
        c->reply = reply + 2;
    }
    ssize_t n = send(fd, c->response + c->sent, c->reply - c->sent, MSG_NOSIGNAL);
    if (n <= 0) return n < 0 && (errno == EAGAIN || errno == EINTR);
    c->sent += (unsigned)n;
    if (c->sent == c->reply)
        c->received = c->sent = c->reply = 0;
    return 1;
}

static void packet_loss(struct sample *s, int fd)
{
    struct tpacket_stats stats;
    socklen_t len = sizeof stats;
    if (fd >= 0 && !getsockopt(fd, SOL_PACKET, PACKET_STATISTICS, &stats, &len))
        s->drops += stats.tp_drops; /* reset by the kernel on read */
}

static void *serve(void *unused)
{
    (void)unused;
    (void)prctl(PR_SET_NAME, "waa-netdiag", 0, 0, 0);
    struct sample s;
    memset(&s, 0, sizeof s);
    struct pollfd f[FIRST_CLIENT + TCP_CLIENTS] = {
        {worker.read, POLLIN, 0}, {dns_socket(SOCK_DGRAM, worker.ip), POLLIN, 0},
        {dns_socket(SOCK_STREAM, worker.ip), POLLIN, 0}, {capture_open(ntohl(worker.ip.s_addr), worker.aa_port), POLLIN, 0}
    };
    struct client clients[TCP_CLIENTS];
    for (unsigned i = FIRST_CLIENT; i < sizeof f / sizeof *f; i++)
        f[i].fd = -1;
    long long next = (s.session = now_ms()) + MINUTE;
    s.udp = f[DATAGRAM].fd >= 0;
    s.tcp = f[LISTENER].fd >= 0;
    s.capture = f[PACKETS].fd >= 0;
    char status[128];
    snprintf(status, sizeof status, "%lld dns_monitor udp=%d tcp=%d traffic=%d\n", s.session, s.udp, s.tcp, s.capture);
    publish(status);
    int active = 0;
    for (;;) {
        long long now = now_ms(), until = next;
        for (unsigned i = 0; i < TCP_CLIENTS; i++) {
            struct pollfd *p = &f[FIRST_CLIENT+i];
            if (p->fd >= 0 && now >= clients[i].expires) {
                close(p->fd);
                p->fd = -1;
            }
            if (p->fd >= 0 && clients[i].expires < until) until = clients[i].expires;
            if (p->fd >= 0) p->events = clients[i].reply ? POLLOUT : POLLIN;
        }
        if (poll(f, sizeof f / sizeof *f, until > now ? (int)(until - now) : 0) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        now = now_ms();
        /* The stock kernel latches ENETDOWN on a packet socket bound before
         * wlan0 is up. poll keeps returning POLLERR until SO_ERROR is read,
         * even while the AP is otherwise idle. The socket remains usable. */
        for (unsigned i = DATAGRAM; i <= PACKETS; i++) {
            short fault = f[i].revents & (POLLERR | POLLHUP | POLLNVAL);
            if (!fault) continue;
            int error;
            socklen_t size = sizeof error;
            if (fault == POLLERR && !getsockopt(f[i].fd, SOL_SOCKET, SO_ERROR, &error, &size))
                continue;
            close(f[i].fd);
            f[i].fd = -1;
            f[i].revents = 0;
            s.udp = f[DATAGRAM].fd >= 0;
            s.tcp = f[LISTENER].fd >= 0;
            s.capture = f[PACKETS].fd >= 0;
            s.activity = 1;
        }
        if (f[DATAGRAM].revents & POLLIN) udp_query(&s, f[DATAGRAM].fd);
        if (f[PACKETS].revents & POLLIN) capture(&s, f[PACKETS].fd, ntohl(worker.ip.s_addr));
        for (unsigned i = 0; i < TCP_CLIENTS; i++) {
            struct pollfd *p = &f[FIRST_CLIENT+i];
            if (p->fd >= 0 && p->revents && !tcp_query(&s, p->fd, &clients[i], now)) {
                close(p->fd);
                p->fd = -1;
            }
        }
        if (f[LISTENER].revents & POLLIN) {
            /* The stock kernel has accept4; keep the existing libc ABI floor. */
            int fd = syscall(SYS_accept4, f[LISTENER].fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd >= 0) {
                unsigned i = 0;
                while (i < TCP_CLIENTS && f[FIRST_CLIENT+i].fd >= 0) i++;
                if (i == TCP_CLIENTS) close(fd);
                else {
                    clients[i] = (struct client){.expires = now + TCP_IDLE_MS};
                    f[FIRST_CLIENT+i].fd = fd;
                }
            }
        }
        if (now >= next) {
            packet_loss(&s, f[PACKETS].fd);
            emit(&s, now, active);
            next = now + MINUTE;
        }
        if (f[CONTROL].revents) {
            char command;
            if (read(worker.read, &command, 1) != 1) break;
            if (command == '-') {
                packet_loss(&s, f[PACKETS].fd);
                emit(&s, now, active);
                s.used = s.unnamed = s.extra = 0;
                s.session = now;
                next = now + MINUTE;
            }
            active = command == '+';
        }
    }
    packet_loss(&s, f[PACKETS].fd);
    emit(&s, now_ms(), active);
    for (unsigned i = 0; i < sizeof f / sizeof *f; i++)
        if (f[i].fd >= 0) close(f[i].fd);
    return NULL;
}

void netdiag_address(const char *address, unsigned aa_port)
{
    if (worker.write >= 0) {
        if (address) return;
        shutdown(worker.write, SHUT_WR);
        pthread_join(worker.thread, NULL);
        netdiag_drain();
        close(worker.write);
        worker.write = -1;
    } else if (address && inet_pton(AF_INET, address, &worker.ip) == 1) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair)) goto failed;
        worker.read = pair[0];
        worker.aa_port = aa_port;
        pthread_attr_t attr;
        int rc = pthread_attr_init(&attr);
        if (!rc) {
            rc = pthread_attr_setstacksize(&attr, 64 * 1024);
            if (!rc) rc = pthread_create(&worker.thread, &attr, serve, NULL);
            pthread_attr_destroy(&attr);
        }
        if (rc) {
            close(pair[0]);
            close(pair[1]);
            goto failed;
        } else
            worker.write = pair[1];
    }
    return;
failed:
    {
        char row[96];
        snprintf(row, sizeof row, "%lld dns_monitor udp=0 tcp=0 traffic=0\n", now_ms());
        netdiag_write(row);
    }
}

void netdiag_session(int active)
{
    if (worker.write >= 0)
        (void)send(worker.write, active ? "+" : "-", 1, MSG_NOSIGNAL);
}
