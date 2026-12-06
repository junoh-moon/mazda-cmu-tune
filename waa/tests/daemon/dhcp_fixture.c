/* The stock 1.19.2 applet's captured replies are the oracle. Only the packet
 * send is intercepted. The same response and lease code runs on the CMU. */
#include "../../daemon/dhcp.c"
#include <assert.h>
#include <stdlib.h>

static uint8_t response[300];
static size_t response_size;
static struct sockaddr_ll destination;

ssize_t __wrap_sendto(int fd, const void *data, size_t size, int flags,
                      const struct sockaddr *addr, socklen_t addrlen)
{
    assert(fd == 42 && size <= sizeof response && flags == MSG_DONTWAIT);
    assert(addrlen == sizeof destination);
    memcpy(response, data, size);
    response_size = size;
    memcpy(&destination, addr, sizeof destination);
    return size;
}

static void exchange(struct server *s, unsigned type, unsigned client, uint32_t requested,
                     uint32_t ciaddr, uint32_t server_id, unsigned answer, unsigned address)
{
    uint8_t packet[300] = {1, 1, 6};
    uint8_t *opts = packet + BOOTP_OPTIONS;
    memcpy(packet + BOOTP_COOKIE, cookie, sizeof cookie);
    if (!type)
        packet[BOOTP_COOKIE] = 0;
    put_ip(packet + BOOTP_XID, htonl(0x12345678));
    put_ip(packet + BOOTP_CIADDR, ciaddr);
    packet[BOOTP_CHADDR] = 2;
    packet[BOOTP_CHADDR + 5] = client;
    *opts++ = OPT_TYPE;
    *opts++ = 1;
    *opts++ = type ? type : DHCP_DISCOVER;
    if (requested)
        opts = option_ip(opts, OPT_REQUEST, requested);
    if (server_id)
        opts = option_ip(opts, OPT_SERVER, server_id);
    *opts++ = 255;
    response_size = 0;
    assert(handle(s, packet, opts - packet) == 0);
    if (!answer) {
        assert(!response_size);
        return;
    }
    static const uint8_t options[] = {51, 4, 0, 0, 14, 16, 1, 4, 255, 255, 255, 0, 6, 4, 192, 168, 53, 1, 255};
    const uint8_t *reply = response + IP_LEN + UDP_LEN;
    const uint8_t *actual = reply + BOOTP_OPTIONS;
    assert(response_size == IP_LEN + UDP_LEN + BOOTP_OPTIONS + (answer == DHCP_NAK ? 10 : 28));
    assert(get_ip(reply + BOOTP_YIADDR) == (address ? htonl(s->prefix + address) : 0));
    assert(get_ip(reply + BOOTP_XID) == get_ip(packet + BOOTP_XID));
    assert(actual[0] == 53 && actual[1] == 1 && actual[2] == answer);
    assert(actual[3] == 54 && actual[4] == 4 && get_ip(actual + 5) == s->ip);
    if (answer == DHCP_NAK)
        assert(actual[9] == 255);
    else
        assert(!memcmp(actual + 9, options, sizeof options));
    int broadcast = !ciaddr || answer == DHCP_NAK;
    assert(get_ip(response + 16) == (broadcast ? INADDR_BROADCAST : ciaddr));
    assert(destination.sll_ifindex == 7 && destination.sll_halen == 6);
    if (broadcast)
        assert(!memcmp(destination.sll_addr, "\xff\xff\xff\xff\xff\xff", 6));
    else
        assert(!memcmp(destination.sll_addr, packet + BOOTP_CHADDR, 6));
    assert(checksum(sum_words(response, IP_LEN)) == 0);
    assert(checksum(sum_words(response + 12, 8) + IPPROTO_UDP + response_size - IP_LEN +
                    sum_words(response + IP_LEN, response_size - IP_LEN)) == 0);
}

/* The option walk's length bound (parse, dhcp.c): every packet sits on an
 * exact-size heap copy, so a walk past the end is a sanitizer error and no
 * reply can come from a packet the bound must reject. */
static void malformed(struct server *s, const uint8_t *packet, size_t len)
{
    uint8_t *exact = malloc(len);
    assert(exact);
    memcpy(exact, packet, len);
    response_size = 0;
    assert(handle(s, exact, len) == 0);
    assert(!response_size);
    free(exact);
}

static void refuse_malformed(struct server *s)
{
    uint8_t packet[300] = {1, 1, 6};
    memcpy(packet + BOOTP_COOKIE, cookie, sizeof cookie);
    put_ip(packet + BOOTP_XID, htonl(0x87654321));
    packet[BOOTP_CHADDR] = 2;      /* even and nonzero: the head checks pass */
    packet[BOOTP_CHADDR + 5] = 7;

    /* An option whose length runs one byte past the end: the type option
     * claims one data byte where the packet stops. */
    packet[BOOTP_OPTIONS] = OPT_TYPE;
    packet[BOOTP_OPTIONS + 1] = 1;
    malformed(s, packet, BOOTP_OPTIONS + 2);
    /* A packet cut right after an option code: the length byte would be
     * the first read past the end. */
    packet[BOOTP_OPTIONS] = 56;
    malformed(s, packet, BOOTP_OPTIONS + 1);
    /* No END option: a complete DISCOVER whose options simply stop. */
    packet[BOOTP_OPTIONS] = OPT_TYPE;
    packet[BOOTP_OPTIONS + 1] = 1;
    packet[BOOTP_OPTIONS + 2] = DHCP_DISCOVER;
    malformed(s, packet, BOOTP_OPTIONS + 3);
    /* Length exactly 240: the cookie ends the packet, there are no options. */
    malformed(s, packet, BOOTP_OPTIONS);
}

int main(void)
{
    char path[] = "/tmp/waa-dhcp.XXXXXX";
    assert(mkdtemp(path));
    struct server s = {.prefix = 0xc0a83500, .tx = 42, .ifindex = 7};
    s.ip = htonl(s.prefix + 1);
    s.dir = open(path, O_RDONLY | O_DIRECTORY);
    assert(s.dir >= 0);
    const uint32_t first = lease_ip(&s, 0), second = lease_ip(&s, 1);
    exchange(&s, DHCP_DISCOVER, 1, 0, 0, 0, DHCP_OFFER, 100);
    exchange(&s, DHCP_DISCOVER, 1, 0, 0, 0, DHCP_OFFER, 100);
    exchange(&s, DHCP_REQUEST, 1, first, 0, s.ip, DHCP_ACK, 100);
    exchange(&s, DHCP_REQUEST, 1, 0, first, 0, DHCP_ACK, 100);
    exchange(&s, DHCP_DISCOVER, 2, 0, 0, 0, DHCP_OFFER, 101);
    exchange(&s, DHCP_DECLINE, 2, second, 0, s.ip, 0, 0);
    exchange(&s, DHCP_DISCOVER, 3, second, 0, 0, DHCP_OFFER, 102);
    exchange(&s, DHCP_REQUEST, 3, htonl(s.prefix + 99), 0, 0, DHCP_NAK, 0);
    exchange(&s, DHCP_REQUEST, 1, first, 0, htonl(s.prefix + 2), 0, 0);
    exchange(&s, DHCP_RELEASE, 1, 0, first, s.ip, 0, 0);
    exchange(&s, DHCP_DISCOVER, 4, first, 0, 0, DHCP_OFFER, 100);
    exchange(&s, 0, 5, 0, 0, 0, 0, 0);
    refuse_malformed(&s);

    struct stat st;
    assert(!fstatat(s.dir, "leases", &st, 0) && (st.st_mode & 0777) == 0600);
    int fd = openat(s.dir, "leases", O_RDONLY);
    uint8_t image[8 + 36 * 3];
    assert(fd >= 0 && read(fd, image, sizeof image) == sizeof image);
    assert(get_ip(image + 8 + 4) == first && image[8 + 8] == 2 && image[8 + 13] == 4);
    assert(get_ip(image + 8 + 36 + 4) == second);
    assert(!memcmp(image + 8 + 36 + 8, empty_mac, sizeof empty_mac));
    assert(!close(fd));
    assert(faccessat(s.dir, "leases.tmp", F_OK, 0) == -1 && errno == ENOENT);
    assert(!unlinkat(s.dir, "leases", 0) && !close(s.dir) && !rmdir(path));

    /* ap_dhcp's own refusals: the usage codes, then the run directory that
     * is not there (65), the first refusal the stock fallback serves. */
    {
        char *av[4] = {(char *)"waa-daemon", (char *)"--ap-dhcp",
                       (char *)"/nonexistent-run/dhcp.conf", (char *)"192.168.53.1"};
        assert(ap_dhcp(4, av) == 65);
        av[2] = (char *)"/nonexistent-run/hostapd.conf";
        assert(ap_dhcp(4, av) == 64);
        av[2] = (char *)"/var/run/waa-ap/dhcp.confX";
        assert(ap_dhcp(4, av) == 64);
        av[2] = (char *)"/var/run/waa-ap/dhcp.conf";
        av[3] = (char *)"192.168.53.2";
        assert(ap_dhcp(4, av) == 64);
        assert(ap_dhcp(3, av) == 64);
        /* The RAM-backed check itself: /proc is procfs, neither tmpfs nor
         * ramfs, so serving from it is refused (65) before anything binds. */
        av[2] = (char *)"/proc/dhcp.conf";
        av[3] = (char *)"192.168.53.1";
        assert(ap_dhcp(4, av) == 65);
    }
    puts("PASS DHCP stock replies, leases, decline, release, NAK, malformed bounds, refusal codes and the RAM-backed check");
}
