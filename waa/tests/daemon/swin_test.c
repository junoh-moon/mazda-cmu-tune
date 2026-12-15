/* The session-start window (daemon/swin.c) against stub reads, a stub writer and a stub history: the sample
   encoding, the self-limit (per sample and per window, and that it holds for the boot), the RAM-only window (no
   row before it closes), missed slots, the all-or-nothing allowance and the early stalls' car->phone rows. Its
   clocks are this fixture's (--wrap=clock_gettime): each stub read spends what the case gives it. */
#define _GNU_SOURCE
#include "swin.h"
#include "daemon.h"
#include "fwread.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int64_t now = 5000000;
static long long cpu_us, wall_us;           /* the fake thread CPU and monotonic clocks */
static long long sock_cpu = 100, sta_cpu = 50, sta_wall = 60, spike_slot = -1, spike_cpu;
static int station_on, station_calls, sockets, find_calls, find_ok = 1;
static long long find_cpu = 3000;
/* the phone's data stands still in these intervals (the socket's last data stamp stays at their start) */
static long long quiet[4][2];
static int quiet_on;
static long long sta_v[4] = {1000, 10, 500, 5};
static int64_t credit = 1 << 30;
static int64_t music_credit = 1 << 20;
static long long requested_from, requested_to;
static char rows[400][400];
static unsigned nrows;
static int64_t row_at[400];
static long long history_until;
static const char *history_why;

int64_t wpp_now_ms(void) { return now; }
int __real_clock_gettime(clockid_t c, struct timespec *t);
int __wrap_clock_gettime(clockid_t c, struct timespec *t)
{
    long long us = c == CLOCK_THREAD_CPUTIME_ID ? cpu_us : c == CLOCK_MONOTONIC ? wall_us : -1;
    if (us < 0)
        return __real_clock_gettime(c, t);
    t->tv_sec = us / 1000000;
    t->tv_nsec = us % 1000000 * 1000;
    return 0;
}
static void keep(const char *kind, const char *fmt, va_list ap)
{
    if (nrows >= sizeof rows / sizeof *rows)
        abort();
    int n = snprintf(rows[nrows], sizeof rows[nrows], "%s", kind);
    vsnprintf(rows[nrows] + n, sizeof rows[nrows] - (size_t)n, fmt, ap);
    row_at[nrows++] = now;
}
int note(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    keep("EVENT ", fmt, ap);
    va_end(ap);
    return 1;
}
int note_window(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    keep("", fmt, ap);
    va_end(ap);
    return 1;
}
int log_music_grant(size_t bytes)
{
    if (music_credit < (int64_t)bytes)
        return 0;
    music_credit -= (int64_t)bytes;
    return 1;
}
int log_window_grant(size_t bytes)
{
    if (credit < (int64_t)bytes)
        return 0;
    credit -= (int64_t)bytes;
    return 1;
}
void swin_find(void)
{
    find_calls++;
    swin_found(find_ok, find_cpu, find_cpu + 100);
}
int receiver_lookup_poll(void) { return find_ok; }
void receiver_lookup_cancel(void) {}
int swin_socket(struct swin_sock *s)
{
    memset(s, 0, sizeof *s);
    sockets++;
    cpu_us += sock_cpu;
    wall_us += sock_cpu + 20;
    s->valid = 1;
    s->dr = quiet_on ? 0 : 1250; /* quiet_on: data every sample but in the quiet intervals */
    for (unsigned i = 0; quiet_on && i < 4; i++)
        if (now >= quiet[i][0] && now < quiet[i][1])
            s->dr = (unsigned)(now - quiet[i][0]);
    s->ar = 50, s->unacked = 3, s->retransmits = 2, s->total = 7 + (unsigned)sockets / 100;
    s->rq = 1, s->rmem = 70000;
    return 1;
}
int swin_station(long long v[4])
{
    if (!station_on)
        return 0;
    station_calls++;
    long long slot = (now - 1000000) / 100;
    cpu_us += sta_cpu + (slot == spike_slot ? spike_cpu : 0);
    wall_us += sta_wall + (slot == spike_slot ? spike_cpu : 0);
    for (unsigned i = 0; i < 4; i++)
        v[i] = sta_v[i] += (long long)(i + 1) * 3;
    return 1;
}
void swin_netstat(long long v[4])
{
    static long long base = 40;
    for (unsigned i = 0; i < 4; i++)
        v[i] = i == 1 ? -1 : base + i;
    base += 5;
}
long long fwr_history_until(void) { return history_until; }
int fwr_air(long long from, long long to, struct fwr_air_bin *out, int max, const char **why)
{
    requested_from = from;
    requested_to = to;
    *why = history_why;
    if (history_why)
        return 0;
    int n = 0;
    for (long long t = from - from % 640; t <= to && n < max; t += 640, n++) {
        memset(&out[n], 0, sizeof out[n]);
        out[n].start = t;
        out[n].covered = t + 640 > history_until ? (int)(history_until - t) : 640;
        out[n].state = n % 3 == 1 ? 0 : 1;
        out[n].good[0] = n == 0 ? 0xffu : 0;
        out[n].good[1] = n == 0 ? 0x1u : 0;
        out[n].result = n == 2 ? 3u << 24 | 12u << 16 | 3u << 8 | 5 : n == 0 ? 1u << 24 | 7 : 0;
        out[n].detail[0] = n == 2 ? out[n].result : 0;
        if (n == 0)
            out[n].serial = 9, out[n].ps = 1, out[n].status_tick = 4, out[n].oldest = 58;
        if (n == 2) /* wl12xx_diag.s stamp_oldest: no outstanding frame for this peer */
            out[n].serial = 10, out[n].ps = 0, out[n].status_tick = 29, out[n].oldest = UINT32_MAX;
        if (n == 3)
            out[n].serial = 11, out[n].ps = 0, out[n].status_tick = 55, out[n].oldest = 0;
    }
    return n;
}

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

static unsigned count(const char *prefix)
{
    unsigned k = 0;
    for (unsigned i = 0; i < nrows; i++)
        k += !strncmp(rows[i], prefix, strlen(prefix));
    return k;
}
static const char *find(const char *prefix)
{
    for (unsigned i = nrows; i > 0; i--)
        if (!strncmp(rows[i - 1], prefix, strlen(prefix)))
            return rows[i - 1];
    return "";
}
/* the coordinator's loop: swin_tick at the deadline it asks for (plus late), until end */
static void run(int64_t end, int64_t late_at, int64_t late_by)
{
    while (now < end) {
        int64_t until = now + 1000;
        swin_tick(&until);
        CHECK(until > now, "deadline %lld not after now %lld", (long long)until, (long long)now);
        now = until;
        if (late_at && now >= late_at && now < late_at + 100)
            now += late_by;
    }
}
/* the samples of window n from its rows: one string per slot ('.' a missed slot) */
static unsigned samples(unsigned n, char out[SWIN_SLOTS][SWIN_W + 1])
{
    unsigned k = 0;
    char head[32];
    snprintf(head, sizeof head, "swin n=%u i=", n);
    for (unsigned i = 0; i < nrows; i++) {
        if (strncmp(rows[i], head, strlen(head)))
            continue;
        const char *v = strstr(rows[i], " v=") + 3;
        CHECK(atoi(rows[i] + strlen(head)) == (int)k, "row starts at slot %d, want %u", atoi(rows[i] + strlen(head)), k);
        CHECK(strlen(rows[i]) + strlen("1000000000 ") + 1 <= 383, "row of %zu bytes", strlen(rows[i]));
        while (*v && k < SWIN_SLOTS) {
            size_t w = *v == '.' ? 1 : SWIN_W;
            memcpy(out[k], v, w);
            out[k++][w] = 0;
            v += w;
        }
    }
    return k;
}

int main(void)
{
    char o[SWIN_W + 1] = {0}, two[3] = {0};
    /* base 62, saturating, '-' when missing */
    swin_b62(two, 1, 0); CHECK(two[0] == '0', "0");
    swin_b62(two, 1, 61); CHECK(two[0] == 'Z', "61");
    swin_b62(two, 1, 62); CHECK(two[0] == 'Z', "62 saturates");
    swin_b62(two, 1, -1); CHECK(two[0] == '-', "missing");
    swin_b62(two, 2, 62); CHECK(!strcmp(two, "10"), "62 in two: %s", two);
    swin_b62(two, 2, 3843); CHECK(!strcmp(two, "ZZ"), "3843: %s", two);
    swin_b62(two, 2, 99999); CHECK(!strcmp(two, "ZZ"), "saturates: %s", two);
    /* one sample: d=12 (1250 ms) a=0 u=3 t=2 x=1 q=01 KiB m=17 (69 KiB) p=4Q (300) y=2 r=18 (70) f=1 */
    struct swin_sock s = {1, 1250, 50, 3, 2, 0, 1, 70000};
    long long d[4] = {300, 2, 70, 1};
    swin_encode(o, &s, 1, d);
    CHECK(!strcmp(o, "c032101174Q2181"), "encoded %s", o);
    swin_encode(o, &s, -1, NULL);
    CHECK(!strcmp(o, "c032-0117------"), "first sample, no station: %s", o);
    s.valid = 0;
    swin_encode(o, &s, 1, d);
    CHECK(!strcmp(o, "---------4Q2181"), "no socket: %s", o);
    s.valid = 1, s.rmem = -1;
    swin_encode(o, &s, 0, d);
    CHECK(!memcmp(o + 7, "--", 2), "no MEMINFO: %s", o);
    /* the self-limit */
    CHECK(swin_limit(2001, 0, 0, 0) && !strcmp(swin_limit(2001, 0, 0, 0), "cpu"), "one sample over 2 ms");
    CHECK(!swin_limit(2000, 20000, 0, 0), "2 ms and 20 ms are within");
    CHECK(swin_limit(10, 20001, 0, 0) && !strcmp(swin_limit(10, 20001, 0, 0), "wall"), "a blocked sample");
    CHECK(swin_limit(10, 10, 10001, 1000) && !strcmp(swin_limit(10, 10, 10001, 1000), "share"), "over 1 %%");
    CHECK(!swin_limit(10, 10, 10000, 1000), "1 %% is within");
    CHECK(!swin_limit(10, 10, 99999, 999), "the share waits for a second");

    /* window 1: accept at 1,000,000; the station from the activation (slot 10); one pass 350 ms late */
    char got[SWIN_SLOTS][SWIN_W + 1];
    now = 1000000;
    swin_accept(now, 1);
    CHECK(find_calls == 1, "the accept looks the connection up once");
    run(1001000, 0, 0);
    station_on = 1;
    swin_active(now);
    run(1030000, 1020000, 350);
    CHECK(count("swin") == 0, "a row before the window closed");
    swin_accept(1030500, 0); /* the activation's accept of the same session: no new window */
    run(1060000, 0, 0);
    CHECK(count("swin") == 0, "a row before the window closed (59.9 s)");
    CHECK(find_calls == 1, "%d lookups: the window looked the connection up again", find_calls);
    run(1060001, 0, 0);
    CHECK(nrows == 0, "the pass that closed the window wrote %u rows", nrows);
    run(1062000, 0, 0);
    for (unsigned i = 0; i < nrows; i++) {
        CHECK(row_at[i] >= 1060000 + SWIN_DRAIN_MS, "row at %lld: the close's own pass wrote it", (long long)row_at[i]);
        CHECK(!i || row_at[i] - row_at[i - 1] >= SWIN_DRAIN_MS, "rows %lld and %lld: one a pass, %d ms apart",
              (long long)row_at[i - 1], (long long)row_at[i], SWIN_DRAIN_MS);
    }
    unsigned k = samples(1, got);
    CHECK(k == SWIN_SLOTS, "%u slots", k);
    CHECK(count("swin n=1 ") == (SWIN_SLOTS + SWIN_PER_ROW - 1) / SWIN_PER_ROW, "%u rows", count("swin n=1 "));
    CHECK(!strcmp(got[0], "c032-0117------"), "slot 0: %s", got[0]);
    CHECK(!strcmp(got[1], "c03200117------"), "slot 1: %s", got[1]);
    CHECK(!strcmp(got[10], "c03200117------"), "slot 10, the station's first read: %s", got[10]);
    CHECK(!strcmp(got[11], "c0320011703609c"), "slot 11: %s", got[11]);
    unsigned missed = 0;
    for (unsigned i = 0; i < k; i++)
        missed += got[i][0] == '.';
    CHECK(missed == 3, "%u missed slots", missed);
    const char *end = find("swin_end n=1 ");
    CHECK(strstr(end, " at=1000000 act=1000 end=time slots=597/600 "), "%s", end);
    /* 597 samples of 100 us (the socket) plus 587 station reads of 50 us; the accept's lookup apart */
    CHECK(strstr(end, " cpu=89050/150 wall=180 find=1:3000/3100 "), "%s", end);
    CHECK(strstr(end, " b=on:587 "), "%s", end);
    CHECK(strstr(end, " ns=40/-/42/43 nsd=5/-/5/5"), "%s", end);
    CHECK(!strstr(end, "refused"), "%s", end);

    /* window 2: the first sample counts like any other: its station read of 2.5 ms stops the station for the
       boot */
    nrows = 0;
    now = 2000000;
    spike_slot = (2000000 - 1000000) / 100;
    spike_cpu = 2500;
    swin_accept(now, 1);
    run(2062000, 0, 0);
    int calls = station_calls;
    end = find("swin_end n=2 ");
    CHECK(strstr(end, " cpu=") && atoi(strchr(strstr(end, " cpu="), '/') + 1) == 2650, "%s", end);
    CHECK(strstr(end, " b=off:cpu@0 "), "%s", end);
    k = samples(2, got);
    CHECK(!strcmp(got[1] + 9, "------"), "the station after the stop: %s", got[1]);
    /* window 3: off for the boot; the station is never read */
    nrows = 0;
    now = 3000000;
    swin_accept(now, 1);
    run(3062000, 0, 0);
    CHECK(station_calls == calls, "the station was read after the boot's stop");
    CHECK(strstr(find("swin_end n=3 "), " b=off:cpu@boot "), "%s", find("swin_end n=3 "));

    /* window 4: the session ends at 20 s (any end: main.c finish); the samples stop there. Then the allowance
       refuses window 5: no row at all, not even in the ordinary budget; window 6's end row counts it. The
       lookup found nothing in window 5: no retry. */
    nrows = 0;
    now = 4000000;
    swin_accept(now, 1);
    run(4020000, 0, 0);
    swin_end();
    run(4023000, 0, 0);
    CHECK(strstr(find("swin_end n=4 "), " end=session slots=200/200 "), "%s", find("swin_end n=4 "));
    nrows = 0;
    credit = 9000;
    find_ok = 0;
    calls = find_calls;
    swin_accept(now, 1);
    run(4086000, 0, 0);
    CHECK(nrows == 0, "%u rows, first %s", nrows, rows[0]);
    CHECK(find_calls == calls + 1, "%d lookups in a window that found nothing", find_calls - calls);
    credit = 1 << 30;
    find_ok = 1;

    /* window 6: early stalls. Kept in RAM while the window is open, written once the history covers them;
       under 500 ms, after 90 s and the thirteenth are not kept. */
    nrows = 0;
    now = 5960000;
    swin_accept(now, 1);
    history_until = 5960000;
    swin_stall(6005000, 1300, "data");
    swin_stall(6007000, 400, "data");
    swin_stall(6051000, 2000, "data");
    run(6022000, 0, 0);
    CHECK(count("swin_end n=6 ") == 1 && count("stall_air") == 0, "a stall row before the history covered it: %s",
          find("stall_air"));
    CHECK(strstr(find("swin_end n=6 "), " refused=1"), "the refused window 5: %s", find("swin_end n=6 "));
    CHECK(strstr(find("swin_end n=6 "), " find=1:"), "%s", find("swin_end n=6 "));
    CHECK(!*find("swin_end n=5 "), "window 5 was written");
    history_until = 6022000;
    run(6023000, 0, 0);
    CHECK(count("stall_air") == 1, "%u stall rows", count("stall_air"));
    const char *air = find("stall_air n=6 ");
    CHECK(!strcmp(air, "stall_air n=6 at=6005000 ms=1300 end=data k=1/1 "
                       "b=-520:00000001000000ffp1.40.580,120-,760:0000000000000000r30c0305m30c0305p0.290.-,1400:0000000000000000p0.550.0"),
          "%s", air);
    for (int i = 0; i < 13; i++)
        swin_stall(6030000 + i * 1000, 15000, "cap");
    history_why = "no-node";
    swin_flush();
    run(6025000, 0, 0);
    CHECK(count("stall_air n=6 at=") == 12, "%u stall rows", count("stall_air n=6 at="));
    CHECK(strstr(find("stall_air n=6 at=6040000"), "history=n/a why=no-node"), "%s", find("stall_air n=6 at=6040000"));
    CHECK(!strcmp(find("stall_air n=6 over"), "stall_air n=6 over=2"), "%s", find("stall_air n=6 over"));
    history_why = NULL;
    /* a long stall's bins split into rows of at most 280 characters of entries */
    nrows = 0;
    now = 7000000;
    swin_accept(now, 1);
    history_until = 7100000;
    for (unsigned i = 0; i < 3; i++)
        swin_stall(7010000 + i * 20000, 15000, "cap");
    run(7066000, 0, 0);
    air = find("stall_air n=7 at=7010000 ms=15000 end=cap k=1/");
    CHECK(*air && strlen(strstr(air, " b=") + 3) <= 280, "%s", air);
    CHECK(count("stall_air n=7 at=7010000 ") == (unsigned)atoi(strstr(air, " k=1/") + 5), "parts of one stall");

    /* window 8: stalls the samples saw (from the activation) on their own socket reads: 0.7 s at 3.1 s that
       the once-a-second detector never reported, 1.2 s at 10 s that it did (its row replaces the samples'),
       0.4 s at 20 s (too short), and 0.8 s before the activation (not a projection stall) */
    nrows = 0;
    now = 8000000;
    quiet_on = 1;
    quiet[0][0] = 8000100, quiet[0][1] = 8000900;
    quiet[1][0] = 8003100, quiet[1][1] = 8003800;
    quiet[2][0] = 8010000, quiet[2][1] = 8011200;
    quiet[3][0] = 8020000, quiet[3][1] = 8020400;
    swin_accept(now, 1);
    run(8001000, 0, 0);
    swin_active(now);
    run(8012000, 0, 0);
    swin_stall(8010000, 1200, "data");
    history_until = 8100000;
    run(8066000, 0, 0);
    quiet_on = 0;
    CHECK(count("stall_air n=8 ") == 2, "%u stall rows: %s", count("stall_air n=8 "), find("stall_air n=8 "));
    CHECK(strstr(find("stall_air n=8 at=8003100 "), " ms=700 end=sample "), "%s", find("stall_air n=8 at=8003100"));
    CHECK(strstr(find("stall_air n=8 at=8010000 "), " ms=1200 end=data "), "%s", find("stall_air n=8 at=8010000"));

    /* window 9: link_end's flush while the window is still open queues the stall; nothing is written until the
       window closes, then all of them */
    nrows = 0;
    now = 9000000;
    swin_accept(now, 1);
    swin_stall(9005000, 900, "data");
    run(9010000, 0, 0);
    swin_flush();
    run(9020000, 0, 0);
    CHECK(nrows == 0, "%u rows while the window was open: %s", nrows, rows[0]);
    swin_end();
    run(9023000, 0, 0);
    CHECK(count("stall_air n=9 ") == 1 && count("swin_end n=9 ") == 1, "%u rows", nrows);

    /* window 10: the daemon exits with the window open: everything at once, end=exit */
    nrows = 0;
    now = 10000000;
    swin_accept(now, 1);
    run(10003000, 0, 0);
    swin_exit();
    CHECK(strstr(find("swin_end n=10 "), " end=exit slots=30/30 ") && count("swin n=10 ") == 2, "%u rows: %s", nrows,
          find("swin_end n=10 "));

    /* window 11 (Codex re-review, 5): quiet from before the activation counts from the activation only (0.3 s
       here: none); two stalls with one packet between them (at 4.0 s) stay two */
    nrows = 0;
    now = 11000000;
    quiet_on = 1;
    memset(quiet, 0, sizeof quiet);
    quiet[0][0] = 11000100, quiet[0][1] = 11001300;
    quiet[1][0] = 11003300, quiet[1][1] = 11004000;
    quiet[2][0] = 11004000, quiet[2][1] = 11004700;
    swin_accept(now, 1);
    run(11001000, 0, 0);
    swin_active(now);
    history_until = 11100000;
    run(11066000, 0, 0);
    quiet_on = 0;
    CHECK(count("stall_air n=11 ") == 2, "%u stall rows: %s", count("stall_air n=11 "), find("stall_air n=11 "));
    CHECK(!*find("stall_air n=11 at=110001"), "pre-activation quiet: %s", find("stall_air n=11 at=110001"));
    CHECK(strstr(find("stall_air n=11 at=11003300 "), " ms=700 end=sample "), "%s", find("stall_air n=11 at=11003300"));
    CHECK(strstr(find("stall_air n=11 at=11004000 "), " ms=700 end=sample "), "%s", find("stall_air n=11 at=11004000"));

    /* The 90 s start limit and a spent start allowance must not apply to playback. */
    nrows = 0;
    now = 11200000;
    credit = 0;
    history_until = now - 500;
    swin_music(now - 100, 320, 0);
    run(11205000, 0, 0);
    CHECK(!count("music_air"), "too recent: %s", find("music_air"));
    history_until = now;
    run(11207000, 0, 0);
    CHECK(requested_from == 11195890 && requested_to == 11200410, "range %lld..%lld", requested_from, requested_to);
    CHECK(count("music_air n=11 at=11199900 ms=320 end=zero ") == 1, "late zero: %s", find("music_air"));
    music_credit = 0;
    credit = 1 << 20;
    swin_music(11201000, 512, 0);
    run(11210000, 0, 0);
    CHECK(!count("music_air n=11 at=11201000 ") && credit == 1 << 20, "used another allowance");
    music_credit = 1 << 20;
    history_why = "no-read";
    swin_music(11202000, 224, 0);
    swin_end();
    swin_flush();
    history_why = NULL;
    swin_music(11203000, 224, 0);
    swin_accept(now, 1);
    swin_active(now);
    swin_music(11203000, 224, 0);
    swin_music(now + 1000, 224, 0);
    swin_exit();
    CHECK(strstr(find("music_air n=11 at=11202000 "), "history=n/a why=no-read refused=1"),
          "missing history or refusal: %s", find("music_air n=11 at=11202000 "));
    CHECK(count("music_air ") == 2 && count("swin_end n=12 ") == 1, "stale or future playback crossed sessions");

    /* A reconnect can leave a playback batch pending while the next
       start samples. Its expired drain deadline must not write the new
       window in the same pass that closes it. */
    nrows = 0;
    now = 12000000;
    swin_accept(now, 1);
    swin_active(now);
    run(12065000, 0, 0);
    history_until = now;
    swin_music(now - 1000, 320, 0);
    swin_end();
    swin_flush();
    swin_accept(now, 1);
    nrows = 0;
    now += SWIN_MS;
    swin_tick(NULL);
    CHECK(!nrows, "reconnect wrote a fresh start row at close: %s", rows[0]);
    run(now + 3000, 0, 0);
    CHECK(count("music_air n=13 ") == 1 && count("swin_end n=14 ") == 1, "queued playback lost at reconnect");
    printf("swin_test: %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
    return failures != 0;
}
