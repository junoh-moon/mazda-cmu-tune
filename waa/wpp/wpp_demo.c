/*
 * wpp_demo: runs one WPP head-unit session on a PTY slave and prints its events.
 * A test target and a manual tool, not the product daemon (no D-Bus, no AP bring-up).
 *
 * Usage: wpp_demo --pty PATH --ssid S --key K --bssid B --ip A --port N
 *                 [--ap-on-stdin] [--offer-on-stdin] [--max-ms N]
 *   --ap-on-stdin: the AP counts as ready only when a line "ap-up" arrives on stdin (late-AP test;
 *                  the test harness decides when, so the test does not depend on scheduling)
 *   --offer-on-stdin: a line "offer" on stdin calls wpp_hu_restart_offer (re-offer on an open link)
 *   --max-ms N:    give up after N ms (exit 3); default: run until the phone closes the link
 * The "connected" line carries t_mono_ms, the CLOCK_MONOTONIC time of the connection in ms.
 * Exit: 0 the phone closed the link, 1 usage/open error, 2 fatal protocol error, 3 --max-ms reached,
 *       4 I/O error.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "wpp_hu.h"
#include "wpp_pty.h"

static int64_t t0;

static void print_events(struct wpp_hu *h)
{
    struct wpp_hu_event e;

    while (wpp_hu_poll_event(h, &e)) {
        printf("event t=%lld %s", (long long)(wpp_now_ms() - t0), wpp_hu_event_name(e.type));
        if (e.msg_type)
            printf(" msg=%s(%u)", wpp_type_name(e.msg_type), (unsigned)e.msg_type);
        if (e.has_value)
            printf(" value=%lld", (long long)e.value);
        printf("\n");
    }
    fflush(stdout);
}

static void print_counters(const struct wpp_hu *h)
{
    const struct wpp_hu_counters *c = wpp_hu_counters(h);
    unsigned i;

    printf("counters rx=");
    for (i = 0; i < WPP_TYPE_COUNT; i++)
        printf("%s%u", i ? "," : "", (unsigned)c->rx[i]);
    printf(" tx=");
    for (i = 0; i < WPP_TYPE_COUNT; i++)
        printf("%s%u", i ? "," : "", (unsigned)c->tx[i]);
    printf(" bad_payload=%u oversize=%u pings_dropped=%u pending_dropped=%u events_dropped=%u out_full=%u\n",
           (unsigned)c->rx_bad_payload, (unsigned)c->rx_oversize, (unsigned)c->pings_dropped,
           (unsigned)c->pending_dropped, (unsigned)c->events_dropped, (unsigned)c->out_full);
    fflush(stdout);
}

/* Reads pending stdin without blocking and returns the commands seen in it (the lines are short). */
#define CMD_AP_UP 1
#define CMD_OFFER 2
static int stdin_commands(void)
{
    struct pollfd p = {0, POLLIN, 0};
    char buf[64];
    ssize_t n;

    if (poll(&p, 1, 0) <= 0 || !(p.revents & (POLLIN | POLLHUP)))
        return 0;
    n = read(0, buf, sizeof buf - 1);
    if (n <= 0)
        return 0;
    buf[n] = 0;
    return (strstr(buf, "ap-up") ? CMD_AP_UP : 0) | (strstr(buf, "offer") ? CMD_OFFER : 0);
}

static long num(const char *s, long lo, long hi)
{
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || *end || end == s || v < lo || v > hi) {
        fprintf(stderr, "wpp_demo: bad number: %s\n", s);
        exit(1);
    }
    return v;
}

int main(int argc, char **argv)
{
    static struct wpp_hu h;
    struct wpp_ap ap;
    const char *pty = NULL;
    long max_ms = -1;
    int i, fd, ap_on_stdin = 0, offer_on_stdin = 0, ap_set = 0, rc = 0;
    enum wpp_pty_status st;

    memset(&ap, 0, sizeof ap);
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--ap-on-stdin")) {
            ap_on_stdin = 1;
            continue;
        }
        if (!strcmp(a, "--offer-on-stdin")) {
            offer_on_stdin = 1;
            continue;
        }
        if (!v) {
            fprintf(stderr, "wpp_demo: %s needs a value\n", a);
            return 1;
        }
        i++;
        if (!strcmp(a, "--pty"))
            pty = v;
        else if (!strcmp(a, "--ssid"))
            ap.ssid = v;
        else if (!strcmp(a, "--key"))
            ap.key = v;
        else if (!strcmp(a, "--bssid"))
            ap.bssid = v;
        else if (!strcmp(a, "--ip"))
            ap.ip = v;
        else if (!strcmp(a, "--port"))
            ap.port = (uint16_t)num(v, 1, 65535);
        else if (!strcmp(a, "--max-ms"))
            max_ms = num(v, 0, 3600000);
        else {
            fprintf(stderr, "wpp_demo: unknown option %s\n", a);
            return 1;
        }
    }
    if (!pty) {
        fprintf(stderr, "usage: wpp_demo --pty PATH --ssid S --key K --bssid B --ip A --port N "
                        "[--ap-on-stdin] [--offer-on-stdin] [--max-ms N]\n");
        return 1;
    }
    wpp_hu_init(&h, NULL);
    {
        /* validate the AP before opening anything */
        static struct wpp_hu probe;
        wpp_hu_init(&probe, NULL);
        if (wpp_hu_set_ap(&probe, &ap, 0) < 0) {
            fprintf(stderr, "wpp_demo: invalid AP settings (ssid 1..32, key 8..63 ASCII, real bssid, IPv4, port)\n");
            return 1;
        }
    }
    fd = wpp_pty_open(pty);
    if (fd < 0) {
        fprintf(stderr, "wpp_demo: %s: %s\n", pty, strerror(errno));
        return 1;
    }
    t0 = wpp_now_ms();
    if (!ap_on_stdin) {
        wpp_hu_set_ap(&h, &ap, t0);
        ap_set = 1;
    }
    wpp_hu_on_connect(&h, t0);
    printf("connected pty=%s ap_on_stdin=%d t_mono_ms=%lld\n", pty, ap_on_stdin, (long long)t0);
    fflush(stdout);
    for (;;) {
        int64_t now = wpp_now_ms(), wait = 1000;
        print_events(&h);
        if (max_ms >= 0 && now - t0 >= max_ms) {
            rc = 3;
            break;
        }
        if ((!ap_set && ap_on_stdin) || offer_on_stdin) {
            int cmd = stdin_commands();
            if (!ap_set && (cmd & CMD_AP_UP)) {
                wpp_hu_set_ap(&h, &ap, now);
                ap_set = 1;
                printf("ap-up t=%lld\n", (long long)(now - t0));
            }
            if (offer_on_stdin && (cmd & CMD_OFFER)) {
                wpp_hu_restart_offer(&h, now);
                printf("offer t=%lld\n", (long long)(now - t0));
            }
            if (cmd)
                continue;
            wait = 20; /* look at stdin again soon */
        }
        if (max_ms >= 0 && t0 + max_ms - now < wait)
            wait = t0 + max_ms - now;
        st = wpp_pty_step(fd, &h, (int)wait);
        if (st == WPP_PTY_CLOSED) {
            rc = 0;
            break;
        }
        if (st == WPP_PTY_ERROR) {
            fprintf(stderr, "wpp_demo: I/O error: %s\n", strerror(errno));
            rc = 4;
            break;
        }
        if (wpp_hu_failed(&h)) {
            rc = 2; /* close the link: the phone re-dials (spec §3.1 step 1) */
            break;
        }
    }
    print_events(&h);
    print_counters(&h);
    close(fd);
    printf("exit %d\n", rc);
    return rc;
}
