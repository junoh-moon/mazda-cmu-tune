/* Test only (host): the U-APSD arm's selection, guard and decision (waa/daemon/arm.c) with the real storage
 * (note() rows into WAA_STATE/daemon.log, atomic_file, read_text). Boots are simulated: each is arm_boot with a
 * new boot id, then the AP's start, its ready, the session's records and the stop as the daemon calls them.
 * rename() is wrapped so a power cut can be put at every write boundary (the write lands or not, then nothing
 * more of that boot runs); wpp_now_ms() is wrapped so an hour passes between boots (the log budget refills).
 * Prints "ok ..." per case and "ARM PASS". Run by test_arm.py in a private directory (WAA_STATE). */
#define _GNU_SOURCE
#include "daemon.h"
#include "arm.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; return; } } while (0)

static int64_t g_clock = 1000;
int64_t __wrap_wpp_now_ms(void);
int64_t __wrap_wpp_now_ms(void) { return g_clock; }

/* power cuts: the n-th rename (1-based) of the arm's files is the cut; before: it does not land; after: it
 * lands. From the cut on nothing more of that boot lands (dead). */
static int g_renames, g_cut_at, g_cut_after, g_dead;
int __real_rename(const char *a, const char *b);
int __wrap_rename(const char *a, const char *b);
int __wrap_rename(const char *a, const char *b)
{
    int arm_file = !strcmp(b, "ap-arm") || !strcmp(b, "radio-arm-retired");
    if (arm_file && !g_dead && ++g_renames == g_cut_at) {
        g_dead = 1;
        if (g_cut_after) return __real_rename(a, b);
    }
    if (arm_file && g_dead) { errno = EIO; return -1; }
    return __real_rename(a, b);
}

static char g_boot[40];
static const char *boot_id(unsigned i)
{
    snprintf(g_boot, sizeof g_boot, "00000000-0000-4000-8000-%012u", i);
    return g_boot;
}
static unsigned g_boots;
static void wipe(void)
{
    unlink("ap-arm");
    unlink("radio-arm-retired");
    g_renames = g_cut_at = g_cut_after = g_dead = 0;
}
static int is_b(const char *w) { return !strcmp(w, "b"); }
static char *slurp(const char *path)
{
    static char buf[1 << 20];
    FILE *f = fopen(path, "r");
    if (!f) { buf[0] = 0; return buf; }
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = 0;
    fclose(f);
    return buf;
}
static long g_mark; /* daemon.log offset where the current case's rows begin */
static void mark(void) { g_mark = (long)strlen(slurp("daemon.log")); }
static int row_since(const char *text) { return strstr(slurp("daemon.log") + g_mark, text) != NULL; }
static int retired(void) { return !access("radio-arm-retired", F_OK); }

/* One boot as the daemon runs it: the boot's choice, the AP's start (and its arm word), ready unless no_ready,
 * `minutes` playing minutes of records with n200/n1000 gaps each, a wireless session end, the stop. Returns the
 * arm word of the start ("a"/"b"), or "-" when a power cut ended the boot before the start. */
static const char *boot(int no_ready, unsigned minutes, unsigned n200, unsigned n1000)
{
    static char word[2];
    g_clock += 3600000;
    g_dead = 0;
    arm_boot(boot_id(++g_boots));
    if (g_dead) return "-";
    snprintf(word, sizeof word, "%s", arm_start());
    if (no_ready) return word;
    arm_ready();
    if (g_dead) return word;
    arm_transport(1);
    for (unsigned m = 0; m < minutes && !g_dead; m++) {
        g_clock += 60000;
        arm_gaps(100 + (int)g_boots, m + 1, 60000, n200, n1000);
    }
    if (g_dead) return word;
    arm_session_end("session-stopped", 0, 1);
    if (g_dead) return word;
    arm_exit();
    return word;
}

/* The order over eligible boots: one passive A, then B A A B, then the decided arm (here too little play:
 * A); the rows say each start's arm, position and reason. */
static void sequence(void)
{
    wipe();
    mark();
    const char *want = "abaabaaa";
    for (unsigned i = 0; i < 8; i++) {
        const char *w = boot(0, 0, 0, 0);
        CHECK(w[0] == want[i], "boot %u ran %s, want %c", i, w, want[i]);
    }
    CHECK(row_since("radio_arm arm=a seq=0 reason=passive") && row_since("radio_arm arm=b seq=1 reason=sequence") &&
          row_since("radio_arm arm=a seq=2 reason=sequence") && row_since("radio_arm arm=a seq=3 reason=sequence") &&
          row_since("radio_arm arm=b seq=4 reason=sequence") && row_since("radio_arm arm=a seq=5 reason=insufficient"),
          "rows:\n%s", slurp("daemon.log") + g_mark);
    CHECK(row_since("decided=insufficient"), "no decided=insufficient on the trial row");
    printf("ok the sequence: A (passive) B A A B, then decided=insufficient without playing time: A for good\n");
}

/* A boot whose AP never became ready is not eligible: the next boot runs the same position. A relaunch of the
 * daemon in the same boot keeps the boot's arm. Every AP start within a boot runs the boot's arm. */
static void eligibility(void)
{
    wipe();
    CHECK(!is_b(boot(0, 0, 0, 0)), "passive boot not A");
    CHECK(is_b(boot(1, 0, 0, 0)), "position 1 not B");
    /* (the unfinished B start counts once; it reached no ready, so position 1 again) */
    CHECK(is_b(boot(0, 0, 0, 0)), "position 1 not repeated after a boot without ready");
    CHECK(!retired(), "one unfinished B start retired B");
    CHECK(!is_b(boot(1, 0, 0, 0)), "position 2 not A");
    CHECK(!is_b(boot(0, 0, 0, 0)), "position 2 not repeated");
    /* a relaunch in the same boot (SAVE LOGS restarts the daemon): the same arm, the same position */
    wipe();
    boot(0, 0, 0, 0);
    CHECK(is_b(boot(0, 0, 0, 0)), "position 1 not B");
    arm_boot(g_boot);
    CHECK(is_b(arm_start()), "a relaunch in the same boot changed the arm");
    CHECK(is_b(arm_start()), "a second AP start in the boot changed the arm");
    arm_exit();
    CHECK(!is_b(boot(0, 0, 0, 0)), "the relaunch advanced the sequence twice or not at all");
    printf("ok eligibility: a boot without ready repeats its position; a relaunch and every AP start keep the boot's arm\n");
}

/* Two B starts in a row that never reached ready (a CMU that dies in the B start, or two ignition-offs within
 * the start): B is retired; one is not enough. */
static void unfinished(void)
{
    wipe();
    mark();
    boot(0, 0, 0, 0);
    CHECK(is_b(boot(1, 0, 0, 0)), "position 1 not B");
    CHECK(is_b(boot(1, 0, 0, 0)), "position 1 not repeated");
    CHECK(!is_b(boot(0, 0, 0, 0)), "B after two unfinished B starts");
    CHECK(retired() && row_since("radio_arm_retired why=unfinished seq=1"), "no retirement row:\n%s", slurp("daemon.log") + g_mark);
    CHECK(row_since("reason=retired why=unfinished"), "the start row does not say why");
    printf("ok two unfinished B starts in a row retire B; one does not\n");
}

/* A power cut at every write boundary of eight boots, the write landing or not: the record on flash is always
 * whole, a single cut never retires B, B never runs after a retirement, and the sequence still finishes. */
static void power_cuts(void)
{
    /* the writes of an uninterrupted run */
    wipe();
    for (unsigned i = 0; i < 8; i++) boot(0, 1, 0, 0);
    unsigned writes = (unsigned)g_renames;
    CHECK(writes >= 16, "only %u writes in eight boots", writes);
    unsigned cases = 0;
    for (unsigned at = 1; at <= writes; at++)
        for (int after = 0; after <= 1; after++) {
            wipe();
            g_cut_at = (int)at;
            g_cut_after = after;
            unsigned b_runs = 0, decided = 0;
            for (unsigned i = 0; i < 14; i++) {
                const char *w = boot(0, 1, 0, 0);
                if (g_dead) g_cut_at = 0; /* one cut per run; the boots after it run normally */
                b_runs += is_b(w);
                struct arm_trial t;
                char *text = slurp("ap-arm");
                CHECK(!*text || !arm_parse(text, &t), "cut %u/%d: a record that does not parse: %s", at, after, text);
                if (*text && t.seq >= ARM_SEQ_DECIDED) decided = 1;
            }
            CHECK(!retired(), "cut %u/%d retired B: %s", at, after, slurp("radio-arm-retired"));
            CHECK(decided, "cut %u/%d: the sequence never finished", at, after);
            CHECK(b_runs >= 2 && b_runs <= 3, "cut %u/%d: %u B boots", at, after, b_runs);
            cases++;
        }
    printf("ok a power cut at each of %u write boundaries (landed or not, %u runs): whole records, no retirement, the sequence finishes\n",
           writes, cases);
}

/* A corrupt record (a flash fault): this boot is A, the sequence starts again, one row says so. */
static void corrupt(void)
{
    wipe();
    boot(0, 0, 0, 0);
    boot(0, 0, 0, 0);
    FILE *f = fopen("ap-arm", "w");
    fputs("v=1 boot=garbage seq=", f);
    fclose(f);
    mark();
    CHECK(!is_b(boot(0, 0, 0, 0)), "a corrupt record gave B");
    CHECK(row_since("radio_arm_invalid") && row_since("radio_arm arm=a seq=0 reason=passive"), "rows:\n%s", slurp("daemon.log") + g_mark);
    struct arm_trial t;
    CHECK(!arm_parse(slurp("ap-arm"), &t) && t.seq == 0, "not rewritten whole");
    CHECK(is_b(boot(0, 0, 0, 0)), "the sequence did not start again");
    /* unwritable record: every start of the boot is A, reason=no-record */
    wipe();
    boot(0, 0, 0, 0);
    g_renames = 0;
    g_cut_at = 1; /* the boot's first write (its choice) fails */
    g_clock += 3600000;
    arm_boot(boot_id(++g_boots));
    mark();
    CHECK(!is_b(arm_start()) && row_since("radio_arm arm=a seq=1 reason=no-record"), "rows:\n%s", slurp("daemon.log") + g_mark);
    printf("ok a corrupt record: A, a fresh sequence, one radio_arm_invalid row; an unwritable one: A, reason=no-record\n");
}

/* INSTALL forgets every ap-* file (aa-dr/packaging/common.sh provision_waa_state): the sequence starts again,
 * a retirement stays. */
static void install(void)
{
    wipe();
    boot(0, 0, 0, 0);
    boot(0, 0, 0, 0);
    boot(0, 0, 0, 0);
    unlink("ap-arm"); /* INSTALL */
    CHECK(!is_b(boot(0, 0, 0, 0)), "after INSTALL: not the passive boot");
    CHECK(is_b(boot(0, 0, 0, 0)), "after INSTALL: position 1 not B");
    arm_stall(6000); /* retired on B */
    CHECK(retired(), "not retired");
    unlink("ap-arm"); /* INSTALL again */
    mark();
    for (unsigned i = 0; i < 6; i++) CHECK(!is_b(boot(0, 0, 0, 0)), "B after INSTALL of a retired arm");
    CHECK(row_since("radio_arm arm=a seq=1 reason=retired why=stall"), "rows:\n%s", slurp("daemon.log") + g_mark);
    /* a retirement of an older generation (a later release's new decision) no longer counts; an unreadable one does */
    FILE *f = fopen("radio-arm-retired", "w");
    fprintf(f, "gen=%u why=stall seq=1 boot=x\n", ARM_GEN - 1);
    fclose(f);
    unlink("ap-arm");
    boot(0, 0, 0, 0);
    CHECK(is_b(boot(0, 0, 0, 0)), "an older generation's retirement still counts");
    f = fopen("radio-arm-retired", "w");
    fputs("\x01garbage", f);
    fclose(f);
    unlink("ap-arm");
    boot(0, 0, 0, 0);
    CHECK(!is_b(boot(0, 0, 0, 0)), "an unreadable retirement does not count");
    printf("ok INSTALL restarts the sequence and keeps a retirement; an older generation's retirement is void, an unreadable one stands\n");
}

/* Every guard condition on B: retired at once and for good; a session-level one asks the AP to restart on A
 * in the same boot; the start fallback and the AP loss do not (ap.sh already runs A / the AP retry follows). */
static void to_b(void)
{
    wipe();
    boot(0, 0, 0, 0);
    g_clock += 3600000;
    arm_boot(boot_id(++g_boots));
    arm_start();
    arm_ready();
    arm_transport(1);
    while (arm_restart_due()) {}
}
static void guard(void)
{
    struct { const char *what, *row; int restart; } c[] = {
        {"start fallback (hostapd exited)", "radio_arm_retired why=b-exited", 0},
        {"start fallback (never enabled)", "radio_arm_retired why=b-not-enabled", 0},
        {"AP lost", "radio_arm_retired why=ap-lost", 0},
        {"no media after the join", "radio_arm_retired why=no-media seq=1 end=tcp-timeout", 1},
        {"an unexpected end", "radio_arm_retired why=end seq=1 end=disconnected", 1},
        {"a stall of 5 s", "radio_arm_retired why=stall seq=1 ms=5000", 1},
        {"two bad minutes", "radio_arm_retired why=gaps seq=1 rate=40 median=-", 1},
    };
    for (unsigned i = 0; i < sizeof c / sizeof *c; i++) {
        to_b();
        mark();
        switch (i) {
        case 0: arm_ap_row("radio_arm abandoned=b why=exited"); break;
        case 1: arm_ap_row("radio_arm abandoned=b why=not-enabled state=HT_SCAN"); break;
        case 2: arm_ap_lost(); break;
        case 3: arm_session_end("tcp-timeout", 1, 0); break;
        case 4: arm_session_end("disconnected", 0, 1); break;
        case 5: arm_stall(5000); break;
        case 6:
            arm_gaps(5, 1, 60000, 40, 0);
            CHECK(!retired(), "one bad minute retired B");
            arm_gaps(5, 2, 60000, 40, 0);
            break;
        }
        CHECK(retired() && row_since(c[i].row), "%s: rows:\n%s", c[i].what, slurp("daemon.log") + g_mark);
        if (i % 2) { /* half the cases take the request; the others leave it to the next start */
            CHECK(arm_restart_due() == c[i].restart, "%s: restart request %d", c[i].what, !c[i].restart);
            CHECK(!arm_restart_due(), "%s: the restart asked twice", c[i].what);
        }
        if (c[i].restart) { /* the worker died before the restart was taken: the next start is A anyway */
            arm_ap_lost();
            CHECK(!is_b(arm_start()) && !arm_restart_due(), "%s: a request outlived the start that ran A", c[i].what);
        }
        CHECK(!is_b(arm_start()) && row_since("reason=retired why="), "%s: the next start is not A", c[i].what);
        /* never again: not in this boot, not after INSTALL */
        unlink("ap-arm");
        for (unsigned k = 0; k < 6; k++) CHECK(!is_b(boot(0, 0, 0, 0)), "%s: B returned", c[i].what);
    }
    /* ... and what does not retire it */
    struct { const char *what; int k; } n[] = {
        {"a stall of 4999 ms", 0}, {"the owner's stop", 1}, {"the phone's orderly end", 2}, {"a USB takeover", 3},
        {"a failure before the credentials", 4}, {"bad minutes apart", 5}, {"a bad place where A was as bad", 6},
        {"a minute of 30 gaps", 7}, {"a short minute", 8}, {"a wired session's records", 9}, {"the arm's own restart", 10},
    };
    for (unsigned i = 0; i < sizeof n / sizeof *n; i++) {
        to_b();
        switch (n[i].k) {
        case 0: arm_stall(4999); break;
        case 1: arm_session_end("stop-marker", 0, 1); arm_session_end("sigterm", 0, 1); break;
        case 2: arm_session_end("session-stopped", 0, 1); break;
        case 3: arm_session_end("usb-aa-attach", 0, 1); break;
        case 4: arm_session_end("pty-drop", 0, 0); break;
        case 5: arm_gaps(5, 1, 60000, 40, 0); arm_gaps(5, 2, 60000, 2, 0); arm_gaps(5, 3, 60000, 40, 0); break;
        case 6: {
            /* A's minutes here: a median of 25 gaps a minute; B's 45 is above 30 but under twice that */
            wipe();
            g_clock += 3600000;
            arm_boot(boot_id(++g_boots)); arm_start(); arm_ready(); arm_transport(1);
            for (unsigned m = 1; m <= 10; m++) arm_gaps(4, m, 60000, 25, 0);
            arm_exit();
            g_clock += 3600000;
            arm_boot(boot_id(++g_boots));
            CHECK(is_b(arm_start()), "position 1 not B");
            arm_ready(); arm_transport(1);
            arm_gaps(5, 1, 60000, 45, 0); arm_gaps(5, 2, 60000, 45, 0); arm_gaps(5, 3, 60000, 45, 0);
            break;
        }
        case 7: arm_gaps(5, 1, 60000, 30, 0); arm_gaps(5, 2, 60000, 30, 0); break;
        case 8: arm_gaps(5, 1, 20000, 40, 0); arm_gaps(5, 2, 20000, 40, 0); break;
        case 9: arm_transport(0); arm_gaps(5, 1, 60000, 90, 0); arm_gaps(5, 2, 60000, 90, 0); break;
        case 10: arm_session_end("radio-arm", 0, 1); break;
        }
        CHECK(!retired(), "%s retired B: %s", n[i].what, slurp("radio-arm-retired"));
        CHECK(!arm_restart_due(), "%s asked for a restart", n[i].what);
    }
    /* a guard condition on A (a boot that runs A) retires nothing */
    wipe();
    g_clock += 3600000;
    arm_boot(boot_id(++g_boots));
    CHECK(!is_b(arm_start()), "the passive boot is not A");
    arm_ready();
    arm_stall(9000);
    arm_session_end("disconnected", 0, 1);
    arm_ap_lost();
    CHECK(!retired() && !arm_restart_due(), "a fault on A retired B");
    /* a recovery start that ap.sh ran without the line counts as A */
    to_b();
    arm_ap_row("radio_arm applied=a why=recovery");
    arm_stall(9000);
    CHECK(!retired() && !arm_restart_due(), "a fault of a start that ran A retired B");
    printf("ok the guard: %u conditions retire B at once (the session-level ones restart the AP on A), %u do not\n",
           (unsigned)(sizeof c / sizeof *c), (unsigned)(sizeof n / sizeof *n));
}

/* The decision rule on synthetic totals (arm_decide) and through the boots. */
static struct arm_trial totals(long long pa, long long pb, long long ga, long long gb, long long la, long long lb,
                               long long sa, long long sb)
{
    struct arm_trial t;
    memset(&t, 0, sizeof t);
    t.play[0] = pa, t.play[1] = pb, t.g200[0] = ga, t.g200[1] = gb, t.g1000[0] = la, t.g1000[1] = lb;
    t.smax[0] = sa, t.smax[1] = sb;
    strcpy(t.dec, "-");
    return t;
}
static void decision(void)
{
    const long long M = 60000;
    struct { const char *what; struct arm_trial t; const char *want; } c[] = {
        {"B better", totals(30 * M, 30 * M, 600, 300, 20, 10, 1500, 800), "b"},
        {"B the same", totals(30 * M, 30 * M, 600, 600, 20, 20, 1500, 1500), "b"},
        {"B 20 % worse at 200 ms (and 2 gaps)", totals(30 * M, 30 * M, 600, 722, 20, 20, 1500, 1500), "b"},
        {"B worse at 200 ms", totals(30 * M, 30 * M, 600, 723, 20, 20, 1500, 1500), "a"},
        {"B worse at 1 s", totals(30 * M, 30 * M, 600, 600, 20, 27, 1500, 1500), "a"},
        {"B one 1 s gap where A had none", totals(30 * M, 30 * M, 600, 600, 0, 1, 1500, 1500), "b"},
        {"B worse by rate, half the play", totals(30 * M, 15 * M, 600, 400, 20, 10, 1500, 1500), "a"},
        {"B better by rate, half the play", totals(30 * M, 15 * M, 600, 290, 20, 10, 1500, 1500), "b"},
        {"B a stall of 2 s A did not have", totals(30 * M, 30 * M, 600, 300, 20, 10, 1500, 2000), "a"},
        {"B a stall of 2.5 s, A one of 3 s", totals(30 * M, 30 * M, 600, 300, 20, 10, 3000, 2500), "b"},
        {"B a stall of 1.9 s", totals(30 * M, 30 * M, 600, 300, 20, 10, 0, 1999), "b"},
        {"no phone on the B boots", totals(30 * M, 0, 600, 0, 20, 0, 1500, 0), "insufficient"},
        {"too little playing time on B", totals(30 * M, 10 * M - 1, 600, 0, 20, 0, 1500, 0), "insufficient"},
        {"too little playing time on A", totals(10 * M - 1, 30 * M, 0, 0, 0, 0, 0, 0), "insufficient"},
        {"exactly 10 minutes each", totals(10 * M, 10 * M, 100, 100, 1, 1, 0, 0), "b"},
    };
    for (unsigned i = 0; i < sizeof c / sizeof *c; i++)
        CHECK(!strcmp(arm_decide(&c[i].t), c[i].want), "%s: %s, want %s", c[i].what, arm_decide(&c[i].t), c[i].want);
    /* through the boots: 12 playing minutes a boot, B with half A's gaps -> B for good; the row has the numbers */
    wipe();
    mark();
    const char *runs[] = {"a", "b", "a", "a", "b", "b", "b"};
    for (unsigned i = 0; i < 7; i++) {
        unsigned b = i == 1 || i == 4;
        const char *w = boot(0, 12, b ? 10 : 20, b ? 0 : 1);
        CHECK(!strcmp(w, runs[i]), "boot %u ran %s, want %s", i, w, runs[i]);
    }
    CHECK(row_since("radio_arm arm=b seq=5 reason=decided"), "rows:\n%s", slurp("daemon.log") + g_mark);
    CHECK(row_since(" play_ms_a=2160000 play_ms_b=1440000 gaps200_a=720 gaps200_b=240 gaps1000_a=36 gaps1000_b=0 "),
          "the totals:\n%s", slurp("daemon.log") + g_mark);
    CHECK(row_since(" decided=b"), "no decided=b");
    /* B worse through the boots: A for good */
    wipe();
    for (unsigned i = 0; i < 5; i++) {
        unsigned b = i == 1 || i == 4;
        boot(0, 12, b ? 40 : 20, 0);
    }
    CHECK(!is_b(boot(0, 0, 0, 0)) && !is_b(boot(0, 0, 0, 0)), "B worse kept B");
    /* the same records read twice (a relaunched daemon reads the preload's file again) count once */
    wipe();
    boot(0, 0, 0, 0);
    g_clock += 3600000;
    arm_boot(boot_id(++g_boots)); arm_start(); arm_ready(); arm_transport(1);
    arm_gaps(9, 1, 60000, 5, 1); arm_gaps(9, 2, 60000, 5, 1);
    arm_exit();
    arm_boot(g_boot); arm_start(); arm_transport(1);
    arm_gaps(9, 1, 60000, 5, 1); arm_gaps(9, 2, 60000, 5, 1); arm_gaps(9, 3, 60000, 5, 1);
    arm_exit();
    struct arm_trial t;
    CHECK(!arm_parse(slurp("ap-arm"), &t) && t.play[1] == 180000 && t.g200[1] == 15 && t.g1000[1] == 3,
          "counted twice: %s", slurp("ap-arm"));
    printf("ok the decision: %u synthetic cases (better, worse, 20 %%, stalls, no phone, too little play); B kept on better "
           "boots, A on worse; records counted once\n", (unsigned)(sizeof c / sizeof *c));
}

int main(void)
{
    struct record r;
    memset(&r, 0, sizeof r);
    if (storage_open(&r)) { printf("FAIL storage_open\n"); return 1; }
    sequence();
    eligibility();
    unfinished();
    power_cuts();
    corrupt();
    install();
    guard();
    decision();
    if (fails) return 1;
    printf("ARM PASS\n");
    return 0;
}
