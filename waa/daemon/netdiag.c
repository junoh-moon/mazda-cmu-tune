/* The coordinator can wait seconds for stock services. Keep DNS on its own
 * poll in the same daemon, from the AP address notification through release. */
#define _GNU_SOURCE
#include "netdiag.h"
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { DNS_REPLY_MAX = 12 + 255 + 4, NAME_SLOTS = 8, NAME_SIZE = 254,
       ROW_MAX = NAME_SLOTS * NAME_SIZE + 160, MINUTE = 60000 };
struct sample {
    char names[NAME_SLOTS][NAME_SIZE];
    unsigned used, printed, queries, naver;
    int ready, unnamed;
    long long session;
};

static unsigned u16(const uint8_t *p) { return ((unsigned)p[0] << 8) | p[1]; }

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
    if (s->used < NAME_SLOTS)
        strcpy(s->names[s->used++], name);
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
    char name[NAME_SIZE];
    size_t len = 0, at = 12;
    int printable = 1;
    if (u16(q + 4) == 1) {
        while (at < n && q[at] && q[at] <= 63) {
            unsigned label = q[at++];
            if (at + label > n || len + (len != 0) + label >= sizeof name) {
                s->unnamed = 1;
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
                s->unnamed = 1;
            return at + 5;
        }
    }
    s->unnamed = 1;
    return 12;
}

static struct { struct in_addr ip; int thread_fd, main_fd; pthread_t thread; } worker = {.main_fd = -1};

/* The coordinator drains these bounded messages on its health tick and while
 * joining. Flash I/O stays off the DNS thread; a full queue retains its row. */
static void send_message(int fd, const char *data, size_t len)
{
    while (send(fd, data, len, MSG_NOSIGNAL) < 0 && errno == EINTR) {}
}

static void drain(int flags)
{
    static unsigned missed;
    char row[ROW_MAX + 32];
    while (worker.main_fd >= 0) {
        ssize_t n = recv(worker.main_fd, row, ROW_MAX, flags);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        row[n] = 0;
        if (missed)
            snprintf(row + n - 1, sizeof row - n + 1, " missed=%u\n", missed);
        missed = netdiag_write(row) ? 0 : missed + 1;
    }
}

void netdiag_drain(void) { drain(MSG_DONTWAIT); }

static void emit(struct sample *s, long long now, int final)
{
    if (!s->queries && !final) return;
    char row[ROW_MAX];
    int used = snprintf(row, sizeof row, "%lld dns n=%u names=%s", now, s->queries,
                        s->printed == s->used ? "-" : "");
    for (unsigned i = s->printed; i < s->used; i++)
        used += snprintf(row + used, sizeof row - used, "%s%s", i == s->printed ? "" : ",", s->names[i]);
    /* end=1: the session's last row, so a power cut is told from no lookup. */
    used += snprintf(row + used, sizeof row - used, " naver=%u session=%lld%s%s%s\n",
                     s->naver, s->session, s->ready ? "" : " ready=0", s->unnamed ? " unnamed=1" : "",
                     final ? " end=1" : "");
    send_message(worker.thread_fd, row, used);
    s->printed = s->used;
    s->queries = s->naver = s->unnamed = 0;
}

static int dns_socket(struct in_addr ip)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr = ip};
    if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "wlan0", sizeof "wlan0") ||
        bind(fd, (void *)&addr, sizeof addr)) {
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

static void *serve(void *unused)
{
    (void)unused;
    (void)prctl(PR_SET_NAME, "waa-netdiag", 0, 0, 0);
    struct pollfd f[] = {{worker.thread_fd, POLLIN, 0}, {dns_socket(worker.ip), POLLIN, 0}};
    struct sample s = {.session = now_ms(), .ready = f[1].fd >= 0};
    char status[80];
    int len = snprintf(status, sizeof status, "%lld dns_monitor udp=%d\n", s.session, s.ready);
    send_message(worker.thread_fd, status, len);
    long long next = s.session + MINUTE;
    int active = 0;
    for (;;) {
        long long now = now_ms();
        if (poll(f, 2, next > now ? (int)(next - now) : 0) < 0) {
            if (errno == EINTR) continue;
            s.ready = 0;
            break;
        }
        now = now_ms();
        if (now >= next) {
            emit(&s, now, 0);
            next = now + MINUTE;
        }
        /* recvfrom consumes a pending UDP error as well as a datagram. */
        if (f[1].revents & (POLLIN | POLLERR)) udp_query(&s, f[1].fd);
        if (f[1].revents & (POLLHUP | POLLNVAL)) {
            close(f[1].fd);
            f[1].fd = -1;
            s.ready = 0;
        }
        if (f[0].revents) {
            char command;
            ssize_t n = read(worker.thread_fd, &command, 1);
            if (n < 0 && errno == EINTR) continue;
            if (n != 1) break;
            active = command == '+';
            if (!active) {
                emit(&s, now, 1);
                s.used = s.printed = 0;
                s.session = now;
                next = now + MINUTE;
            }
        }
    }
    if (active || s.queries) emit(&s, now_ms(), 1);
    if (f[1].fd >= 0) close(f[1].fd);
    shutdown(worker.thread_fd, SHUT_WR);
    close(worker.thread_fd);
    return NULL;
}

void netdiag_address(const char *address)
{
    if (worker.main_fd >= 0) {
        if (address) return;
        shutdown(worker.main_fd, SHUT_WR);
        drain(0);
        pthread_join(worker.thread, NULL);
        close(worker.main_fd);
        worker.main_fd = -1;
    } else if (address && inet_pton(AF_INET, address, &worker.ip) == 1) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) goto failed;
        worker.thread_fd = pair[0];
        pthread_attr_t attr;
        int rc = pthread_attr_init(&attr);
        if (!rc) {
            size_t minimum = PTHREAD_STACK_MIN;
            rc = pthread_attr_setstacksize(&attr, minimum > 64 * 1024 ? minimum : 64 * 1024);
            if (!rc) rc = pthread_create(&worker.thread, &attr, serve, NULL);
            pthread_attr_destroy(&attr);
        }
        if (rc) {
            close(pair[0]);
            close(pair[1]);
            goto failed;
        }
        worker.main_fd = pair[1];
    }
    return;
failed:
    {
        char row[96];
        snprintf(row, sizeof row, "%lld dns_monitor udp=0\n", now_ms());
        netdiag_write(row);
    }
}

void netdiag_session(int active)
{
    if (worker.main_fd >= 0) {
        netdiag_drain();
        send_message(worker.main_fd, active ? "+" : "-", 1);
    }
}
