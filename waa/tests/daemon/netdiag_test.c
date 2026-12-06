/* The gate has no car wlan0. Use a real ephemeral loopback UDP socket for
 * the worker. The ARM guest exercises the original interface and port. */
#include "../../daemon/netdiag.c"
#include <assert.h>

static char last_row[4096];
static unsigned dns_rows;
int netdiag_write(const char *line)
{
    assert(strlen(line) < sizeof last_row);
    strcpy(last_row, line);
    if (strstr(line, " dns n=")) dns_rows++;
    return 1;
}

int __real_setsockopt(int, int, int, const void *, socklen_t);
int __wrap_setsockopt(int fd, int level, int opt, const void *value, socklen_t len)
{
    if (level == SOL_SOCKET && opt == SO_BINDTODEVICE) {
        assert(len == sizeof "wlan0" && !memcmp(value, "wlan0", len));
        return 0;
    }
    return __real_setsockopt(fd, level, opt, value, len);
}

int __real_bind(int, const struct sockaddr *, socklen_t);
int __wrap_bind(int fd, const struct sockaddr *addr, socklen_t len)
{
    if (addr->sa_family == AF_INET) {
        struct sockaddr_in local = *(const struct sockaddr_in *)addr;
        assert(local.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && local.sin_port == htons(53));
        local.sin_port = 0;
        return __real_bind(fd, (void *)&local, len);
    }
    return __real_bind(fd, addr, len);
}

/* Expire one real worker deadline immediately after it accepts the offer.
 * The second poll would otherwise spend a minute waiting for a query. */
static __thread unsigned worker_polls;
int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t id, struct timespec *ts)
{
    int rc = __real_clock_gettime(id, ts);
    if (!rc && id == CLOCK_MONOTONIC && worker_polls >= 2) ts->tv_sec += 60;
    return rc;
}

int __real_poll(struct pollfd *, nfds_t, int);
int __wrap_poll(struct pollfd *fds, nfds_t count, int timeout)
{
    if (count > 1 && ++worker_polls == 2) {
        for (nfds_t i = 0; i < count; i++) fds[i].revents = 0;
        return 0;
    }
    return __real_poll(fds, count, timeout);
}

static void worker_session(void)
{
    netdiag_address("127.0.0.1");
    struct pollfd notice = {worker.main_fd, POLLIN, 0};
    if (worker.main_fd >= 0)
        assert(poll(&notice, 1, 3000) == 1);
    netdiag_drain();
    fprintf(stderr, "worker: %s", last_row);
    assert(strstr(last_row, " dns_monitor udp=1"));
    dns_rows = 0;
    netdiag_session(1);
    netdiag_session(0);
    netdiag_address(NULL);
    assert(dns_rows == 1 && "quiet offered minute produced an extra DNS row");
    assert(strstr(last_row, " dns n=0 names=- ") && strstr(last_row, "naver=0"));
    assert(strstr(last_row, " end=1\n") && "the session's last row carries no end mark");
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "worker")) {
        worker_session();
        return 0;
    }
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair));
    worker.thread_fd = pair[0];
    worker.main_fd = pair[1];
    struct sample s = {.session = 1};
    unsigned char msg[300] = {0x12,0x34,1,0,0,1,0,0,0,0,0,1,
                              3,'M','A','P',5,'N','A','V','E','R',3,'C','O','M',0,0,1,0,1,
                              0,0,41,4,208,0,0,0,0,0,0};
    unsigned char response[DNS_REPLY_MAX];
    size_t n = refusal(&s, msg, 42, response);
    assert(n == 31 && response[0] == 0x12 && response[1] == 0x34);
    assert(response[2] == 0x81 && response[3] == 5 && response[5] == 1 && !response[11]);
    assert(!memcmp(response + 12, msg + 12, n - 12));
    assert(refusal(&s, msg, 42, response) == n && s.queries == 2 && s.used == 1);
    emit(&s, 61000, 0);
    netdiag_drain();
    assert(strstr(last_row, " dns n=2 names=map.naver.com ") && !s.queries);
    assert(!strstr(last_row, " end=") && "a minute row looks like the session's end");
    last_row[0] = 0;
    emit(&s, 121000, 0);
    netdiag_drain();
    assert(!*last_row);
    for (unsigned i = 0; i < 10; ++i) {
        msg[13] = 'a' + i;
        assert(refusal(&s, msg, 42, response) == n);
    }
    assert(s.used == 8);
    uint8_t late[] = {0,1,1,0,0,1,0,0,0,0,0,0,3,'o','n','e',3,'a','p','p',0,0,1,0,1};
    assert(refusal(&s, late, sizeof late, response) == sizeof late);
    /* Naver lookups stay countable after eight distinct names filled the row. */
    msg[13] = 'z';
    assert(refusal(&s, msg, 42, response) == n);
    /* Disallowed log characters still get a valid refusal. */
    msg[13] = '\n';
    assert(refusal(&s, msg, 42, response) == n);
    emit(&s, 181000, 0);
    netdiag_drain();
    assert(strstr(last_row, "dns n=13 names=") && strchr(last_row, '\n') == last_row + strlen(last_row)-1);
    assert(strstr(last_row, " naver=11 "));
    assert(!strstr(last_row, "map.naver.com") && "a name was logged a second time");
    assert(!strstr(last_row, "traffic=") && !strstr(last_row, "lost="));
    /* A truncated or compressed first question must never create a false name. */
    msg[12] = 0xc0;
    msg[13] = 12;
    assert(refusal(&s, msg, 14, response) == 12 && response[3] == 5 && !response[5]);
    assert(!refusal(&s, msg, 8, response));
    msg[2] |= 0x80;
    assert(!refusal(&s, msg, 42, response)); /* responses are never answered */
    close(pair[0]);
    close(pair[1]);
    worker.main_fd = -1;
    worker_session();
    puts("PASS DNS refusal, bounded session names and minute counters");
    return 0;
}
