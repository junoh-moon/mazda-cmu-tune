/* Deterministic bounded fuzz of the DHCP responder's parse and handle, for the
 * sanitizer run of `make test-dhcp` (v134o F1/v134f 3: the option-walk bound
 * had no in-tree test). Adapted from the review harness v134f/fuzz.c: every
 * input sits on an exact-size heap copy so a read past the packet is an
 * error under ASan/UBSan, the clock moves, and the lease table and every
 * reply keep their invariants. Fixed seed, fixed input count: reproducible. */
#include "../../daemon/dhcp.c"
#include <assert.h>
#include <stdlib.h>

enum { INPUTS = 25000 };

static uint32_t rng = 0x9e3779b9;
static uint32_t next(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}

static time_t fake_now = 1000;
int __wrap_clock_gettime(clockid_t id, struct timespec *ts)
{
    (void)id;
    ts->tv_sec = fake_now;
    ts->tv_nsec = 0;
    return 0;
}

static uint8_t sent[400];
static size_t sent_size;
static unsigned long replies[9];
ssize_t __wrap_sendto(int fd, const void *data, size_t bytes, int flags,
                      const struct sockaddr *addr, socklen_t addrlen)
{
    assert(fd == 42 && bytes <= 296 && bytes >= 278 && flags == MSG_DONTWAIT);
    assert(addr && data && addrlen == sizeof(struct sockaddr_ll));
    memcpy(sent, data, bytes);
    sent_size = bytes;
    return bytes;
}

static void check(const struct server *s, const uint8_t *req)
{
    /* no hardware address twice, none multicast, none past its lease */
    for (int i = 0; i < POOL_COUNT; i++) {
        assert(!(s->pool[i].mac[0] & 1));
        assert(s->pool[i].until <= fake_now + 3600);
        if (!memcmp(s->pool[i].mac, empty_mac, 6))
            continue;
        for (int j = i + 1; j < POOL_COUNT; j++)
            assert(memcmp(s->pool[i].mac, s->pool[j].mac, 6));
    }
    if (!sent_size)
        return;
    const uint8_t *b = sent + 28, *o = b + 240;
    assert(sent[0] == 0x45 && (size_t)((sent[2] << 8) | sent[3]) == sent_size);
    assert(checksum(sum_words(sent, 20)) == 0);
    assert(checksum(sum_words(sent + 12, 8) + 17 + sent_size - 20 + sum_words(sent + 20, sent_size - 20)) == 0);
    assert(b[0] == 2 && b[1] == 1 && b[2] == 6 && !memcmp(b + 4, req + 4, 4) && !memcmp(b + 28, req + 28, 6));
    for (int i = 34; i < 236; i++)
        assert(!b[i]);                      /* nothing of sname/file or chaddr tail echoed */
    assert(o[0] == 53 && o[1] == 1 && (o[2] == 2 || o[2] == 5 || o[2] == 6));
    replies[o[2]]++;
    uint32_t y = ntohl(get_ip(b + 16));
    if (o[2] == 6)
        assert(!y && sent_size == 278);
    else if (y) {
        assert(y >= s->prefix + 100 && y <= s->prefix + 105);
        /* the address answered belongs to this hardware address in the table */
        assert(!memcmp(s->pool[y - s->prefix - 100].mac, req + 28, 6));
        assert(s->pool[y - s->prefix - 100].until > fake_now);
    }
    assert(sent[sent_size - 1] == 255);
}

static size_t structured(uint8_t *p, const struct server *s)
{
    memset(p, 0, 1472);
    p[0] = 1; p[1] = 1; p[2] = 6;
    for (int i = 4; i < 12; i++) p[i] = next();
    if (next() % 4 == 0) p[10] = 0x80;
    unsigned client = next() % 9;
    p[28] = 2; p[33] = client;                 /* client 0..8: nine devices for six addresses */
    if (next() % 3 == 0) put_ip(p + 12, htonl(s->prefix + 98 + next() % 10));
    if (next() % 50 == 0) put_ip(p + 24, htonl(1));
    if (next() % 5 == 0) for (int i = 34; i < 236; i++) p[i] = next();   /* chaddr tail, sname, file */
    memcpy(p + 236, cookie, 4);
    uint8_t *o = p + 240;
    unsigned n = next() % 7;
    static const uint8_t types[] = {1, 1, 1, 3, 3, 3, 4, 7, 8, 2, 5, 6, 0, 9, 255};
    *o++ = 53; *o++ = 1; *o++ = types[next() % sizeof types];
    for (unsigned i = 0; i < n; i++) {
        switch (next() % 9) {
        case 0: o = option_ip(o, 50, htonl(s->prefix + 98 + next() % 10)); break;
        case 1: o = option_ip(o, 54, next() % 6 ? s->ip : htonl(s->prefix + 2)); break;
        case 2: o = option_ip(o, 51, htonl(next() % 3 ? next() % 8000 : next())); break;
        case 3: *o++ = 0; break;
        case 4: *o++ = 52; *o++ = 1; *o++ = next() % 4; break;      /* option overload */
        case 5: *o++ = 80; *o++ = 0; break;                          /* rapid commit */
        case 6: { unsigned l = next() % 64; *o++ = 55 + next() % 30; *o++ = l; while (l--) *o++ = next(); break; }
        case 7: *o++ = 61; *o++ = 7; *o++ = 1; for (int k = 0; k < 6; k++) *o++ = next(); break;
        case 8: *o++ = next(); *o++ = next(); break;                 /* a length that may run past the end */
        }
    }
    if (next() % 20) *o++ = 255;
    size_t len = o - p;
    if (next() % 4 == 0) len += next() % 64;   /* padding after END */
    if (next() % 25 == 0) len = next() % (len + 1);
    return len;
}

int main(void)
{
    char path[] = "/tmp/waa-dhcp-fuzz.XXXXXX";
    assert(mkdtemp(path));
    struct server s = {.prefix = 0xc0a83500, .tx = 42, .ifindex = 7};
    s.ip = htonl(s.prefix + 1);
    s.dir = open(path, O_RDONLY | O_DIRECTORY);
    assert(s.dir >= 0);
    unsigned long accepted = 0;
    uint8_t packet[1472];
    for (unsigned i = 0; i < INPUTS; ++i) {
        size_t bytes;
        unsigned kind = i % 8;
        if (kind == 0) {                       /* pure noise, any length up to the buffer */
            bytes = next() % (sizeof packet + 1);
            for (size_t j = 0; j < bytes; ++j) packet[j] = next();
        } else {
            bytes = structured(packet, &s);
            if (kind == 1)                     /* byte mutations in the options */
                for (unsigned j = 0, m = 1 + next() % 6; j < m && bytes > 240; ++j)
                    packet[240 + next() % (bytes - 240)] = next();
            if (kind == 2)                     /* byte mutations anywhere */
                for (unsigned j = 0, m = 1 + next() % 4; j < m && bytes; ++j)
                    packet[next() % bytes] = next();
        }
        if (bytes > sizeof packet) bytes = sizeof packet;
        uint8_t *exact = malloc(bytes ? bytes : 1);
        assert(exact);
        memcpy(exact, packet, bytes);
        struct request request = {0};
        accepted += parse(exact, bytes, &request);
        sent_size = 0;
        assert(handle(&s, exact, bytes) == 0);
        if (bytes > 240) check(&s, exact); else assert(!sent_size);
        free(exact);
        if (next() % 16 == 0) fake_now += next() % 40;
        if (next() % 5000 == 0) fake_now += 4000;
    }
    /* 0x7fffffff boundary of a 32-bit time_t is not reachable from a monotonic clock in a drive. */
    unlinkat(s.dir, "leases", 0);
    close(s.dir);
    rmdir(path);
    printf("PASS DHCP fuzz %u inputs, %lu parsed, OFFER %lu ACK %lu NAK %lu, clock at %ld\n",
           INPUTS, accepted, replies[2], replies[5], replies[6], (long)fake_now);
    return 0;
}
