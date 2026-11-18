/*
 * wpp_pty_step bounds its work per call (review A5): with a long burst of input waiting, one step
 * reads at most WPP_PTY_MAX_READS_PER_STEP chunks, then ticks and flushes; later steps take the rest.
 * A socketpair stands in for the PTY (wpp_pty_step only needs a non-blocking read/write fd).
 */
#include <fcntl.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#include "wpp_hu.h"
#include "wpp_pty.h"

int main(void)
{
    static struct wpp_hu h;
    static uint8_t burst[16384];
    static const struct wpp_ap ap = {"MZD", "password1", "02:00:00:00:00:01", "192.168.53.1", 5288, 2437};
    struct wpp_ping pg = {1700000000000ll, 1};
    size_t n = 0;
    int sv[2], rc, frame_len = 0, pings = 0, steps = 0, failures = 0;
    uint32_t after_one;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0 || fcntl(sv[0], F_SETFL, O_NONBLOCK) < 0)
        return 2;
    while ((rc = wpp_encode_ping(burst + n, sizeof burst - n, WPP_PING_REQUEST, &pg)) > 0) {
        frame_len = rc;
        n += (size_t)rc;
        pings++;
    }
    if (write(sv[1], burst, n) != (ssize_t)n)
        return 2;
    wpp_hu_init(&h, NULL);
    wpp_hu_set_ap(&h, &ap, wpp_now_ms());
    wpp_hu_on_connect(&h, wpp_now_ms());
    if (wpp_pty_step(sv[0], &h, 0) != WPP_PTY_OK)
        failures++;
    after_one = h.cnt.rx[WPP_PING_REQUEST];
    if (after_one == 0 || after_one * (unsigned)frame_len > WPP_PTY_MAX_READS_PER_STEP * WPP_MAX_FRAME + 64)
        failures++;
    while (h.cnt.rx[WPP_PING_REQUEST] < (uint32_t)pings && steps < 100) {
        if (wpp_pty_step(sv[0], &h, 0) != WPP_PTY_OK)
            failures++;
        steps++;
    }
    if (h.cnt.rx[WPP_PING_REQUEST] != (uint32_t)pings)
        failures++;
    printf("test_pty: %d pings, %u read in the first step, %d more steps, %d failures\n", pings, (unsigned)after_one,
           steps, failures);
    close(sv[0]);
    close(sv[1]);
    return failures ? 1 : 0;
}
