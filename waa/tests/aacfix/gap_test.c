/* The arrival-gap ring and its minute records (waa/aacfix/gaps.c) on the host.
 * gap_test            the detection table (README "Every arrival gap")
 * gap_test <dir>      also writes the round-trip scenarios: <name>.gaps (the preload's file) and <name>.want (what a
 *                     reader of the daemon's agap rows must get back), read by waa/tests/daemon/test_agap.py */
#include "../../aacfix/gaps.h"
#include "../../aacfix/playmeter.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* Stock's media sink asks ALSA for delay at transitions. The gap endpoint
 * must still measure pending hand-offs during steady playback. */
static void upstream_lead(void)
{
    struct playmeter m = {0};
    meter_send(&m, (struct sound_count){4800, 4800, 4800});
    CHECK(meter_lead(&m) == 6, "100 ms submitted before first ALSA write");
    meter_write(&m, (struct sound_count){4800, 4800, 4800});
    CHECK(meter_lead(&m) == 1, "ALSA accepted all frames; device queue counted upstream");
    meter_write(&m, (struct sound_count){4800, 0, 0});
    CHECK(meter_lead(&m) == 1, "missing ALSA sample hid empty upstream queue");
    meter_send(&m, (struct sound_count){4800, 0, 0});
    CHECK(!meter_lead(&m), "authored silence confused with sink fill");
    meter_send(&m, (struct sound_count){48, 48, 48});
    meter_write(&m, (struct sound_count){48, 48, 48});
    CHECK(meter_lead(&m) == 1, "later sound did not resolve source silence");
}
static struct gap_ring R;
static struct gap_pub P;
static unsigned long long cursor;

/* the publisher's pass (aacfix.c gap_main): copy, fold */
static int pass(long long now, int cut)
{
    static struct gap_ev buf[GAP_RING];
    unsigned long long lost;
    unsigned n = gap_copy(&R, &cursor, buf, GAP_RING, &lost);
    return gap_fold(&P, buf, n, lost, &R.play, now, cut ? now : 0);
}

static void reset(void)
{
    memset(&R, 0, sizeof R);
    memset(&P, 0, sizeof P);
    cursor = 0;
}

/* Pushes every 21.333 ms (one AAC-LC unit at 48 kHz) with a stall of len ms at onset t0 + phase: nothing arrives in
 * [s, s + len), the backlog all at s + len (the receiver pushes what TCP delivers at once). */
static void detection(void)
{
    static const long long lens[] = {99, 100, 199, 200, 201, 300, 500, 1000, 4062};
    printf("stall_ms recorded/1000 len_min..len_max (exact intervals: recorded/1000)\n");
    for (unsigned i = 0; i < sizeof lens / sizeof *lens; i++) {
        unsigned hit = 0, exact = 0;
        long long lo = 1 << 30, hi = 0;
        for (int phase = 0; phase < 1000; phase++) {
            memset(&R, 0, sizeof R);
            long long last = 0, s = 600000 + 1000 + phase, end = s + lens[i];
            for (int k = 0; k < 3000; k++) {
                long long t = 600000 + (long long)k * 64 / 3;
                if (t >= s && t < end) t = end;
                gap_push(&R, &last, t, 1);
            }
            unsigned n = 0;
            for (unsigned long long e = 0; e < R.written; e++) {
                long long g = R.ev[e % GAP_RING].until - R.ev[e % GAP_RING].from;
                n++;
                if (g < lo) lo = g;
                if (g > hi) hi = g;
            }
            hit += n == 1;
            CHECK(n <= 1, "stall %lld phase %d: %u gaps", lens[i], phase, n);
            /* the same length as one interval between two pushes */
            memset(&R, 0, sizeof R);
            last = 0;
            gap_push(&R, &last, 700000 + phase, 1);
            gap_push(&R, &last, 700000 + phase + lens[i], 1);
            exact += R.written == 1 && R.ev[0].until - R.ev[0].from == lens[i];
        }
        printf("%lld %u/1000 %lld..%lld (%u/1000)\n", lens[i], hit, hit ? lo : 0, hi, exact);
        if (lens[i] >= 200) {
            CHECK(hit == 1000, "stall %lld: %u of 1000 recorded", lens[i], hit);
            CHECK(lo >= lens[i] && hi <= lens[i] + 22, "stall %lld recorded as %lld..%lld ms", lens[i], lo, hi);
        }
        CHECK(exact == (lens[i] >= GAP_MIN_MS ? 1000u : 0u), "interval %lld: %u", lens[i], exact);
    }
    /* the first push after a Play is no gap (aacfix.c zeroes last at the play) */
    memset(&R, 0, sizeof R);
    long long last = 0;
    gap_push(&R, &last, 1000, 1);
    last = 0;
    gap_push(&R, &last, 9000, 2);
    gap_push(&R, &last, 9021, 2);
    CHECK(R.written == 0 && R.play.cur_ms == 21, "a push after a Play closed a gap: %llu", R.written);
    /* a Stop: the interval since the last push is a lower bound; the pause after it is nothing */
    gap_push(&R, &last, 9300, 2);
    gap_end(&R, &last, 9450, 2);
    gap_end(&R, &last, 12000, 2);
    CHECK(R.written == 2 && R.ev[1].lb == 1 && R.ev[1].until - R.ev[1].from == 150 && last == 0,
          "Stop: %llu events", R.written);
}

/* SAVE observed at 10 s. Two players overlapped, and the first had paused.
 * The diagnostic record includes the 1.4 s probe gap. Only the pre-stop
 * prefix of play and measured gaps belongs to the radio trial. */
static long long stop_at_10s(void) { return 10000; }

static void score_cutoff(void)
{
    reset();
    P.read_radio_stop = stop_at_10s;
    long long a = 0, b = 0;
    gap_push(&R, &a, 5000, 1);
    gap_push(&R, &a, 5300, 1);
    gap_end(&R, &a, 5500, 1);
    gap_push(&R, &a, 8900, 2);
    gap_push(&R, &b, 9500, 3);
    gap_push(&R, &a, 10200, 2);
    gap_push(&R, &b, 10400, 3);
    gap_push(&R, &a, 11600, 2); /* 1400 ms entirely after the request */
    gap_end(&R, &b, 11800, 3);
    gap_end(&R, &a, 12000, 2);
    pass(12000, 1);
    CHECK(strstr(P.keep[0], " score=10000/2100/3/1"), "stop prefix missing or incorrect: %s", P.keep[0]);
    gap_push(&R, &a, 13000, 4);
    gap_push(&R, &a, 14400, 4);
    pass(14400, 1);
    CHECK(strstr(P.keep[1], " score=10000/0/0/0"), "second close double-counted pre-stop audio: %s", P.keep[1]);
    CHECK(strstr(P.keep[1], " bounds=13000/14400 "), "second close included the pause before playback: %s", P.keep[1]);
}

static FILE *open_out(const char *dir, const char *name, const char *ext)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s.%s", dir, name, ext);
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); exit(2); }
    return f;
}

/* the file as the preload writes it, and every record's events (all of them: the reader drops those below the
 * record's list threshold itself) */
static void write_case(const char *dir, const char *name, const struct gap_ev *all, unsigned n)
{
    static char text[GAP_KEEP * GAP_LINE];
    FILE *f = open_out(dir, name, "gaps");
    int len = gap_text(&P, text, sizeof text);
    CHECK(len >= 0, "%s: no text", name);
    fprintf(f, "gaps=1 pid=4242 rseq=%llu\n%s", P.rseq, len > 0 ? text : "");
    fclose(f);
    f = open_out(dir, name, "want");
    for (unsigned i = 0; i < n; i++) fprintf(f, "%lld %lld %u %d\n", all[i].from, all[i].until, all[i].gen, all[i].lb);
    fclose(f);
}

static struct gap_ev ALL[4096];
static unsigned NALL;
static void push(long long *last, long long t, unsigned gen)
{
    long long before = *last;
    long long g = gap_push(&R, last, t, gen);
    if (g >= GAP_MIN_MS) ALL[NALL++] = (struct gap_ev){before, t, gen, 0, 0, 0};
}

static void scenarios(const char *dir)
{
    long long last;
    /* The same publisher pass aacfix runs each second, before any completed minute. */
    reset();
    last = 0;
    gap_push(&R, &last, 6000000, 1);
    gap_push(&R, &last, 6001100, 1);
    CHECK(pass(6002000, 0) && !P.rseq, "1.1 s gap did not publish before the minute");
    CHECK(!pass(6003000, 0), "unchanged partial requested another publication");
    /* sparse: three gaps in a minute, one a Play later */
    reset(), NALL = 0, last = 0;
    unsigned gen = 1;
    long long extra = 0;
    for (int k = 0;; k++) {
        if (k == 477) extra += 250;
        if (k == 1430) last = 0, extra += 5000, gen = 2; /* a Stop ... Play: no gap */
        if (k == 1900) extra += 1300;
        long long at = 6000000 + 21LL * k + extra;
        if (at >= 6060000) break;
        push(&last, at, gen);
        if (k == 477) { R.ev[0].before = 11; R.ev[0].after = 1; }
        if (k == 1900) { R.ev[1].before = 16; R.ev[1].after = 0; }
        if (k % 300 == 0) pass(at, 0);
    }
    R.play.audio[100 % 3] = (struct gap_audio){.bucket=100, .active=1, .lead=1, .delay_at=6004321, .delay_frames=4800};
    pass(6063000, 0);
    CHECK(P.rseq == 1, "sparse: %llu records", P.rseq);
    write_case(dir, "sparse", ALL, NALL);
    /* dense: 150 gaps of 100..299 ms in one minute (the whole list fits), then 600 of 100 ms (only the counts:
     * the list at the next rung, 200 ms, is empty) */
    reset(), NALL = 0, last = 0;
    long long t = 12000000;
    for (int i = 0; i < 150; i++) {
        push(&last, t, 3);
        push(&last, t + 21, 3);
        t += 21 + 100 + (i * 37) % 200;
    }
    for (; t < 12060000; t += 21) push(&last, t, 3);
    R.play.audio[200 % 3] = (struct gap_audio){.bucket=200, .active=1, .lead=1};
    for (unsigned i = 0; i < R.written; i++) {
        R.ev[i].before = 10; R.ev[i].after = 2;
    }
    pass(12063000, 0);
    for (t = 12060000; t < 12120000; t += 100) push(&last, t, 3);
    pass(12123000, 0);
    CHECK(P.rseq == 2, "dense: %llu records", P.rseq);
    write_case(dir, "dense", ALL, NALL);
    /* a minute boundary inside a gap (it belongs to the minute it ends in), and a terminal gap at the deinit */
    reset(), NALL = 0, last = 0;
    for (t = 18000000 - 30000; t < 18000000 - 400; t += 21) push(&last, t, 4);
    gap_close(&R, 18000100, 18000250, 5, 1); /* a short terminal gap during the other player's wait */
    ALL[NALL++] = (struct gap_ev){18000100, 18000250, 5, 1, 0, 0};
    push(&last, 18000000 + 300, 4);
    for (t = 18000000 + 321; t < 18000000 + 20000; t += 21) push(&last, t, 4);
    pass(18000000 + 20200, 0);
    long long before = last;
    gap_end(&R, &last, 18000000 + 20900, 4);
    ALL[NALL++] = (struct gap_ev){before, 18000000 + 20900, 4, 1, 0, 0};
    pass(18000000 + 20900, 1);
    CHECK(P.rseq == 2, "boundary: %llu records", P.rseq);
    /* the same minute goes on in a new session: a third record, from the cut */
    last = 0;
    for (t = 18000000 + 25000; t < 18000000 + 30000; t += 21) push(&last, t, 5);
    push(&last, t + 400, 5);
    pass(18000000 + 64000, 0);
    CHECK(P.rseq == 3, "boundary: %llu records", P.rseq);
    write_case(dir, "boundary", ALL, NALL);
    /* an overrun: 1100 gaps closed before the publisher copies (it lost 76) */
    reset(), NALL = 0, last = 0;
    for (t = 24000000; NALL < 1100; t += 101) push(&last, t, 6);
    pass(t, 0);
    pass(24000000 + 2 * 60000 + 3000, 0);
    write_case(dir, "overrun", ALL + 76, NALL - 76);
    /* an empty playing minute */
    reset(), NALL = 0, last = 0;
    for (t = 30000000; t < 30060000; t += 21) push(&last, t, 7);
    pass(30063000, 0);
    CHECK(P.rseq == 1, "empty: %llu records", P.rseq);
    write_case(dir, "empty", ALL, NALL);
}

/* Boot 78 agap records give the full-playing-minute mean n=128/18/0.
 * Use 110 short gaps, apportioned by the replay's 405/420/42/109/69 duration counts,
 * and spread them and 18 representative long gaps through the minute. */
static void budget(const char *dir)
{
    static const unsigned count[] = {43, 44, 5, 11, 7};
    static const unsigned longer[] = {210, 232, 246, 281, 312, 367, 480, 205, 222,
                                      255, 268, 290, 330, 400, 225, 275, 350, 560};
    const unsigned nlong = sizeof longer / sizeof *longer, n = 110 + nlong;
    const long long start = 9000000000LL, step = 58000 / n;
    long long end = start;
    unsigned bucket = 0, left = count[0], short_i = 0, long_i = 0;
    reset();
    NALL = 0;
    for (unsigned i = 0; i < n; i++) {
        long long at = start + i * step;
        long long len;
        if (at < end) at = end;
        if ((i + 1) * nlong / n > i * nlong / n) {
            len = longer[long_i++];
        } else {
            if (!left) left = count[++bucket];
            len = 100 + 20 * bucket + (7 * short_i++ + 3) % 20;
            left--;
        }
        end = at + len;
        push(&at, end, 42);
    }
    struct gap_audio *a = &R.play.audio[R.play.cur_b % 3];
    *a = (struct gap_audio){.bucket=R.play.cur_b, .active=1, .lead=12, .stopped=1, .tail=7,
                            .delay_at=start + 59000, .delay_frames=4800};
    gap_silence(a, start + 31000, 50);
    gap_silence(a, start + 49000, 120);
    gap_silence(a, start + 58500, 220);
    for (unsigned i = 0; i < R.written; i++) {
        R.ev[i].before = 12; R.ev[i].after = 1;
    }
    P.rseq = 29; /* the width of the newest record in the 30-minute budget test */
    pass(9000063000LL, 0);
    write_case(dir, "budget", ALL, NALL);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[2], "budget")) {
        budget(argv[1]);
    } else {
        upstream_lead();
        detection();
        score_cutoff();
        if (argc > 1) scenarios(argv[1]);
    }
    printf(fails ? "GAP FAIL %d\n" : "GAP PASS\n", fails);
    return fails != 0;
}
