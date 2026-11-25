/* Test only (host): the radio challenger's controller (waa/daemon/arm.c) with the real storage (note() rows into
 * WAA_STATE/daemon.log, atomic_file, read_text). Boots are simulated: the CMU TUNE selector first (it loads what
 * want asks for, or stock when it cannot), then arm_boot with a new boot id, the AP's start, its ready, the
 * session's arrival-gap records and the stop as the daemon calls them. rename() is wrapped so a power cut can be
 * put at every write boundary (the write lands or not, then nothing more of that boot runs); wpp_now_ms() is
 * wrapped so an hour passes between boots. Prints "ok ..." per case and "ARM PASS". Run by test_arm.py with
 * WAA_STATE, WAA_RADIO_DIR and WAA_RADIO_PICK in a private directory. */
#define _GNU_SOURCE
#include "daemon.h"
#include "arm.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails, cases;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; return; } } while (0)

static int64_t g_clock = 1000;
int64_t __wrap_wpp_now_ms(void);
int64_t __wrap_wpp_now_ms(void) { return g_clock; }

/* power cuts: the n-th rename (1-based) of the controller's files is the cut; before: it does not land; after:
 * it lands. From the cut on nothing more of that boot lands (dead). */
static int g_renames, g_cut_at, g_cut_after, g_dead, g_fail_checkpoint;
static int ours(const char *b)
{
    size_t n = strlen(b);
    return !strcmp(b, "radio-arm") || !strcmp(b, "radio-arm-retired") || (n >= 5 && !strcmp(b + n - 5, "/want"));
}
int __real_rename(const char *a, const char *b);
int __wrap_rename(const char *a, const char *b);
int __wrap_rename(const char *a, const char *b)
{
    if (g_fail_checkpoint && !strcmp(b, "radio-arm")) { errno = EIO; return -1; }
    if (ours(b) && !g_dead && ++g_renames == g_cut_at) {
        g_dead = 1;
        if (g_cut_after) return __real_rename(a, b);
    }
    if (ours(b) && g_dead) { errno = EIO; return -1; }
    return __real_rename(a, b);
}

static char want_path[600], pick_path[600];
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
static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    fputs(text, f);
    fclose(f);
    chmod(path, 0600);
}
static long g_mark;
static void mark(void) { g_mark = (long)strlen(slurp("daemon.log")); }
static int row_since(const char *text) { return strstr(slurp("daemon.log") + g_mark, text) != NULL; }
static const char *rows(void) { return slurp("daemon.log") + g_mark; }

static char g_boot[40];
static unsigned g_boots;
static const char *boot_id(unsigned i)
{
    snprintf(g_boot, sizeof g_boot, "00000000-0000-4000-8000-%012u", i);
    return g_boot;
}
static void wipe(void)
{
    unlink("radio-arm");
    unlink("radio-arm-retired");
    unlink("ap-tuned-try");
    unlink(want_path);
    unlink(pick_path);
    g_renames = g_cut_at = g_cut_after = g_dead = g_fail_checkpoint = 0;
}
/* CMU TUNE's selector at the Wi-Fi start: loads what want asks for (works), else stock */
static int g_selector_works = 1;
static void selector(void)
{
    char *w = slurp(want_path), fw[8] = "stock";
    if (g_selector_works && (!strncmp(w, "fw=psi ", 7) || !strncmp(w, "fw=tim ", 7)))
        snprintf(fw, sizeof fw, "%.3s", w + 3);
    char line[96];
    snprintf(line, sizeof line, "radio_pick driver=diag reason=armed out=1 fw=%s\n", fw);
    put(pick_path, line);
}
static int dropped(const char *name)
{
    char needle[32];
    snprintf(needle, sizeof needle, "arm=%s why=", name);
    return strstr(slurp("radio-arm-retired"), needle) != NULL;
}
static const char *want_fw(void)
{
    static char fw[8];
    char *w = slurp(want_path);
    snprintf(fw, sizeof fw, "%.*s", (int)strcspn(w + 3, " "), *w ? w + 3 : "-");
    return *w ? fw : "-";
}

/* One boot as the car runs it. Returns what its AP start ran: "old", "n1".."n4", or "-" (a cut before it). */
static char g_word[8];
static int g_side_rates; /* 1: OLD gets g_old_n200, a challenger g_chal_n200 (n1000 a tenth) */
static unsigned g_old_n200 = 10, g_chal_n200 = 25;
static const char *boot(int no_ready, unsigned minutes, unsigned n200, unsigned n1000)
{
    g_clock += 3600000;
    g_dead = 0;
    selector();
    arm_boot(boot_id(++g_boots));
    if (g_dead) return "-";
    mark();
    arm_start();
    const char *r = strstr(rows(), "radio_arm arm=");
    snprintf(g_word, sizeof g_word, "%.*s", r ? (int)strcspn(r + 14, " ") : 1, r ? r + 14 : "?");
    if (no_ready) return g_word;
    arm_ready();
    if (g_dead) return g_word;
    arm_transport(1);
    if (g_side_rates) {
        n200 = !strcmp(g_word, "old") ? g_old_n200 : g_chal_n200;
        n1000 = n200 / 10;
    }
    for (unsigned m = 0; m < minutes && !g_dead; m++) {
        g_clock += 60000;
        arm_gaps(100 + (int)g_boots, m + 1, 60000, n200, n1000);
    }
    if (g_dead) return g_word;
    arm_session_end("session-stopped", 0, 1);
    if (g_dead) return g_word;
    arm_exit();
    return g_word;
}
#define RUNS(w, ...) do { const char *want_[] = {__VA_ARGS__}; for (unsigned i_ = 0; i_ < sizeof want_ / sizeof *want_; i_++) { const char *got_ = w; CHECK(!strcmp(got_, want_[i_]), "boot %u ran %s, want %s\n%s", i_, got_, want_[i_], rows()); } } while (0)

/* Fresh INSTALL seeds psi before the selector runs. */
static void first_trips(void)
{
    wipe();
    put(want_path, "fw=psi gen=0 seq=0\n");
    RUNS(boot(0, 12, 10, 0), "n1");
    CHECK(row_since("radio_arm arm=n1 pos=1 side=chal reason=trial fw=psi ch=1"), "N1's row:\n%s", rows());
    CHECK(strstr(slurp("radio-arm"), ",1/720000/"), "seeded N1 play not checkpointed: %s", slurp("radio-arm"));
    CHECK(!strcmp(want_fw(), "stock"), "want after the first drive: %s", want_fw());
    RUNS(boot(0, 12, 20, 1), "old");
    CHECK(!strcmp(want_fw(), "psi"), "want after N1 won: %s", want_fw());
    for (unsigned i = 0; i < 3; i++) {
        RUNS(boot(0, 5, 10, 0), "n1");
        CHECK(row_since("reason=decided") && row_since("decided=n1"), "rows:\n%s", rows());
    }
    CHECK(!dropped("n1") && !*slurp("radio-arm-retired"), "something dropped: %s", slurp("radio-arm-retired"));
    cases++;
    printf("ok first trips: INSTALL seed -> N1 with a checkpoint, OLD, then the winner N1\n");
}

static void failed_checkpoint(void)
{
    wipe();
    g_fail_checkpoint = 1;
    RUNS(boot(0, 0, 0, 0), "old");
    CHECK(!strcmp(want_fw(), "stock"), "failed checkpoint still requested %s", want_fw());
    g_fail_checkpoint = 0;
    cases++;
    printf("ok failed checkpoint requests stock\n");
}

static void unknown_image(void)
{
    for (int no_field = 0; no_field <= 1; no_field++) {
        wipe();
        RUNS(boot(0, 3, 20, 1), "old");
        if (no_field)
            put(pick_path, "radio_pick driver=diag reason=armed out=1\n");
        else
            unlink(pick_path);
        arm_boot(boot_id(++g_boots));
        mark();
        arm_start();
        arm_ready();
        arm_transport(1);
        arm_gaps(5, 1, 60000, 10, 0);
        arm_exit();
        CHECK(row_since("arm=none ") && row_since("fw=unknown"), "unknown firmware was scored:\n%s", rows());
        CHECK(!strcmp(want_fw(), "stock"), "unknown firmware requested %s", want_fw());
        CHECK(strstr(slurp("radio-arm"), " na=0 ") && strstr(slurp("radio-arm"), " s=1/180000/"),
              "unknown firmware changed OLD's pool: %s", slurp("radio-arm"));
    }
    cases++;
    printf("ok missing selector and legacy report are unscored and request stock\n");
}

/* Alternation until both sides have 10 minutes: short trips alternate challenger/OLD; OLD's minutes stay pooled,
 * so the next challenger only needs its own 10 minutes. */
static void alternation(void)
{
    wipe();
    /* (losers run 25 gaps a minute against OLD's 10: worse, but under the guard's floor of 30) */
    RUNS(boot(0, 4, 10, 1), "old");                   /* 4 OLD minutes */
    RUNS(boot(0, 4, 25, 3), "n1");                    /* N1 4 */
    RUNS(boot(0, 4, 10, 1), "old");                   /* OLD 8 */
    RUNS(boot(0, 4, 25, 3), "n1");                    /* N1 8 */
    RUNS(boot(0, 4, 10, 1), "old");                   /* OLD 12 */
    RUNS(boot(0, 4, 25, 3), "n1");                    /* N1 12: both 10: N1 worse, dropped (lost) */
    RUNS(boot(0, 6, 25, 3), "n2");                    /* N2 first, OLD pooled: no OLD boot needed */
    CHECK(dropped("n1") && strstr(slurp("radio-arm-retired"), "arm=n1 why=lost"), "N1 not lost: %s", slurp("radio-arm-retired"));
    RUNS(boot(0, 6, 25, 3), "n2");                    /* N2 still under 10: N2 again */
    RUNS(boot(0, 12, 10, 1), "n3");                   /* N2 lost; N3 (tim + U-APSD) */
    CHECK(row_since("arm=n3") && row_since("fw=tim ch=6"), "N3's row:\n%s", rows());
    RUNS(boot(0, 12, 10, 1), "n3");                   /* N3 decided (not worse) */
    CHECK(row_since("reason=decided"), "N3 not decided:\n%s", rows());
    cases++;
    printf("ok alternation: challenger and OLD alternate until both have 10 minutes; OLD pooled for the next one\n");
}

/* Every challenger loses: the list is exhausted, OLD for good, want stock; worst case five eligible boots */
static void exhausted(void)
{
    wipe();
    unsigned boots = 0;
    const char *seen[8];
    g_side_rates = 1;
    for (unsigned i = 0; i < 8; i++) {
        boot(0, 12, 0, 0);
        seen[i] = strdup(g_word);
        boots++;
    }
    g_side_rates = 0;
    CHECK(!strcmp(seen[0], "old") && !strcmp(seen[1], "n1") && !strcmp(seen[2], "n2") && !strcmp(seen[3], "n3") &&
              !strcmp(seen[4], "n4") && !strcmp(seen[5], "old"),
          "order %s %s %s %s %s %s", seen[0], seen[1], seen[2], seen[3], seen[4], seen[5]);
    CHECK(row_since("reason=old-for-good") && row_since("decided=old") && !strcmp(want_fw(), "stock"), "rows:\n%s", rows());
    for (unsigned i = 0; i < 8; i++) free((void *)seen[i]);
    cases++;
    printf("ok exhausted: OLD, N1, N2, N3, N4 each lose (OLD 12 minutes, each 12 minutes worse): OLD for good, want stock\n");
}

/* Two refusals of psi say nothing about tim. */
static void unavailable(void)
{
    wipe();
    RUNS(boot(0, 3, 20, 1), "old");
    g_selector_works = 0;
    RUNS(boot(0, 3, 20, 1), "old");
    CHECK(!dropped("n1") && strstr(slurp("radio-arm"), "na=1 "), "first miss: %s", slurp("radio-arm"));
    RUNS(boot(0, 3, 20, 1), "old");
    g_selector_works = 1;
    CHECK(dropped("n1") && dropped("n2") && !dropped("n3"), "psi misses retired tim: %s", slurp("radio-arm-retired"));
    CHECK(!strcmp(want_fw(), "tim"), "want: %s", want_fw());
    CHECK(strstr(slurp("radio-arm"), " s=3/540000/"), "OLD boots and minutes not pooled: %s", slurp("radio-arm"));
    RUNS(boot(0, 3, 20, 1), "n3");
    cases++;
    printf("ok two psi refusals retire just psi, tim runs with its own refusal count\n");
}

static void no_radio_item(void)
{
    wipe();
    const char *radio = getenv("WAA_RADIO_DIR");
    CHECK(!rmdir(radio), "could not remove the fixture's radio directory");
    int ok = !strcmp(boot(0, 3, 20, 1), "old") &&
             !strcmp(boot(0, 3, 20, 1), "old") &&
             !dropped("n1") &&
             !strcmp(boot(0, 3, 20, 1), "old") &&
             dropped("n1") && dropped("n2") && dropped("n3") &&
             !strcmp(boot(0, 3, 20, 1), "n4");
    CHECK(!mkdir(radio, 0700), "could not restore the fixture's radio directory");
    CHECK(ok, "no CMU TUNE radio directory: expected N4 after two unavailable image boots");
    cases++;
    printf("ok no CMU TUNE radio item: the two unavailable image boots give way to N4\n");
}

/* The guard drops the challenger in force; its AP-start parts restart the AP on OLD in the boot, an image does not */
static void into_boot(const char *chal)
{
    /* runs boots until the challenger named is in force in a fresh boot, then stops before its ready */
    wipe();
    for (unsigned i = 0; i < 12; i++) {
        g_clock += 3600000;
        g_dead = 0;
        selector();
        arm_boot(boot_id(++g_boots));
        mark();
        arm_start();
        if (row_since(chal)) {
            arm_ready();
            arm_transport(1);
            while (arm_restart_due()) {}
            return;
        }
        arm_ready();
        arm_transport(1);
        unsigned rate = row_since("radio_arm arm=old ") ? 10 : 25; /* challengers lose (under the guard's floor) */
        for (unsigned m = 0; m < 12; m++) arm_gaps(100 + (int)g_boots, m + 1, 60000, rate, rate / 10);
        arm_exit();
    }
}
static void guard(void)
{
    struct { const char *chal, *row; int k, restart; const char *want; } c[] = {
        {"arm=n1 ", "radio_arm_retired arm=n1 why=stall pos=1 ms=5000 restart=yes want=psi", 0, 1, "psi"},
        {"arm=n1 ", "radio_arm_retired arm=n1 why=end pos=1 end=disconnected restart=yes", 1, 1, "psi"},
        {"arm=n1 ", "radio_arm_retired arm=n1 why=no-media pos=1 end=tcp-timeout restart=yes", 2, 1, "psi"},
        {"arm=n1 ", "radio_arm_retired arm=n1 why=start-exited pos=1 restart=no", 3, 0, "psi"},
        {"arm=n1 ", "radio_arm_retired arm=n1 why=ap-lost pos=1 restart=no", 4, 0, "psi"},
        {"arm=n1 ", "radio_arm_retired arm=n1 why=gaps pos=1 rate=40 median=", 5, 1, "psi"},
        {"arm=n2 ", "radio_arm_retired arm=n2 why=stall pos=2 ms=6000 restart=no want=tim", 0, 0, "tim"},
        {"arm=n3 ", "radio_arm_retired arm=n3 why=end pos=3 end=disconnected restart=yes want=stock", 1, 1, "stock"},
        {"arm=n4 ", "radio_arm_retired arm=n4 why=stall pos=4 ms=6000 restart=yes want=stock", 0, 1, "stock"},
    };
    for (unsigned i = 0; i < sizeof c / sizeof *c; i++) {
        into_boot(c[i].chal);
        CHECK(row_since(c[i].chal), "%s never in force:\n%s", c[i].chal, rows());
        mark();
        switch (c[i].k) {
        case 0: arm_stall(i ? 6000 : 5000); break;
        case 1: arm_session_end("disconnected", 0, 1); break;
        case 2: arm_session_end("tcp-timeout", 1, 0); break;
        case 3: arm_ap_row("radio_arm abandoned=c why=exited"); break;
        case 4: arm_ap_lost(); break;
        case 5:
            wipe();
            RUNS(boot(0, 5, 10, 0), "old");
            RUNS(boot(0, 0, 0, 0), "n1");
            mark();
            arm_gaps(5, 1, 60000, 70, 0);
            arm_gaps(5, 2, 60000, 70, 0);
            break;
        }
        if (c[i].k == 5) CHECK(row_since("radio_arm_retired arm=n1 why=gaps pos=1 rate=70"), "gaps:\n%s", rows());
        else CHECK(row_since(c[i].row), "case %u: rows:\n%s", i, rows());
        CHECK(arm_restart_due() == c[i].restart, "case %u: restart %d", i, !c[i].restart);
        CHECK(!strcmp(want_fw(), c[i].want), "case %u: want %s, expected %s", i, want_fw(), c[i].want);
        mark();
        arm_start(); /* the restart (or the next start): OLD's parts; an image stays loaded and counts for nothing */
        CHECK(row_since(strcmp(c[i].want, "stock") || i == 7 ? "radio_arm arm=none " : "radio_arm arm=old "),
              "case %u: after the drop:\n%s", i, rows());
        CHECK(row_since(" ch=6 "), "case %u: not channel 6:\n%s", i, rows());
    }
    /* what does not drop it */
    const char *orderly[] = {"stop-marker", "sigterm", "session-stopped", "usb-aa-attach", "radio-arm", "quiesce"};
    for (unsigned i = 0; i < 6; i++) {
        into_boot("arm=n1 ");
        arm_session_end(orderly[i], 0, 1);
        CHECK(!dropped("n1") && !arm_restart_due(), "%s dropped N1", orderly[i]);
    }
    into_boot("arm=n1 ");
    arm_stall(4999);
    arm_session_end("pty-drop", 0, 0);                 /* a failure before the credentials */
    arm_gaps(5, 1, 60000, 30, 0); arm_gaps(5, 2, 60000, 30, 0); /* 30 is not above the floor */
    arm_gaps(5, 3, 60000, 50, 0); arm_gaps(5, 4, 60000, 2, 0); arm_gaps(5, 5, 60000, 50, 0); /* not in a row */
    CHECK(!dropped("n1"), "N1 dropped: %s", slurp("radio-arm-retired"));
    /* a fault on OLD drops nothing */
    wipe();
    g_clock += 3600000;
    selector();
    arm_boot(boot_id(++g_boots));
    arm_start();
    arm_ready();
    arm_stall(9000);
    arm_session_end("disconnected", 0, 1);
    arm_ap_lost();
    CHECK(!*slurp("radio-arm-retired") && !arm_restart_due(), "a fault on OLD dropped something");
    /* a decided challenger the guard drops gives way to the next one. */
    wipe();
    boot(0, 12, 20, 1);
    boot(0, 12, 10, 0);
    RUNS(boot(0, 1, 10, 0), "n1");
    arm_stall(7000);
    CHECK(dropped("n1"), "decided N1 not dropped");
    RUNS(boot(0, 1, 10, 0), "n2");
    CHECK(strstr(slurp("radio-arm"), " s=1/720000/"), "OLD totals lost: %s", slurp("radio-arm"));
    /* the gaps rule compares with OLD's minutes: 45 a minute is above 30 but under twice OLD's 25 */
    wipe();
    RUNS(boot(0, 10, 25, 1), "old");
    g_clock += 3600000;
    selector();
    arm_boot(boot_id(++g_boots));
    arm_start();
    arm_ready();
    arm_transport(1);
    for (unsigned m = 1; m <= 3; m++) arm_gaps(7, m, 60000, 45, 0);
    CHECK(!dropped("n1"), "a bad place where OLD was as bad dropped N1");
    arm_gaps(7, 4, 60000, 55, 0);
    arm_gaps(7, 5, 60000, 55, 0);
    CHECK(dropped("n1") && strstr(slurp("daemon.log"), "why=gaps pos=1 rate=55 median=25"), "55 a minute kept N1");
    cases++;
    printf("ok the guard: 9 drops (parts restart on OLD, an image stays loaded and want stops asking for it), 8 non-drops\n");
}

static void guard_excuses(void)
{
    into_boot("arm=n1 ");
    arm_session_end("hmi-disconnect", 1, 0);
    CHECK(!dropped("n1"), "pre-activation HMI loss retired N1");
    cases++;
    printf("ok pre-activation HMI loss is excused\n");
}

static void wait_for_old_sample(void)
{
    wipe();
    RUNS(boot(0, 3, 87, 0), "old");
    RUNS(boot(0, 0, 0, 0), "n1");
    arm_gaps(7, 1, 60000, 87, 0);
    arm_gaps(7, 2, 60000, 87, 0);
    CHECK(!dropped("n1"), "gap guard ran before OLD's five-minute sample");
    cases++;
    printf("ok gaps guard waits for OLD's sample\n");
}

static void short_drives(void)
{
    wipe();
    put(want_path, "fw=psi gen=0 seq=0\n");
    for (unsigned d = 0; d < 10; d++) {
        selector();
        arm_boot(boot_id(++g_boots));
        arm_start();
        arm_ready();
        arm_transport(1);
        for (unsigned m = 1; m <= 4; m++) {
            g_clock += 60000;
            arm_gaps(100 + (int)g_boots, m, 60000, 10, 0);
            arm_checkpoint();
        }
        /* Power cut: neither session end nor arm_exit runs. */
    }
    struct arm_trial saved;
    CHECK(!arm_parse(slurp("radio-arm"), &saved), "record did not survive");
    CHECK(saved.s[SIDE_OLD].play + saved.s[SIDE_CHAL].play == 2400000,
          "ten 4-minute drives saved %lld ms", saved.s[SIDE_OLD].play + saved.s[SIDE_CHAL].play);
    cases++;
    printf("ok ten 4-minute drives saved 40 minutes without an orderly end\n");
}

static void old_no_checkpoints(void)
{
    wipe();
    put("radio-arm-retired", "gen=3 arm=n1 why=lost\ngen=3 arm=n2 why=lost\n"
                            "gen=3 arm=n3 why=lost\ngen=3 arm=n4 why=lost\n");
    RUNS(boot(0, 0, 0, 0), "old");
    int before = g_renames;
    for (unsigned m = 1; m <= 6; m++) {
        g_clock += 60000;
        arm_gaps(5, m, 60000, 10, 0);
        arm_checkpoint();
    }
    arm_session_end("session-stopped", 0, 1);
    CHECK(g_renames == before, "permanent OLD wrote %d additional trial checkpoints", g_renames - before);
    cases++;
    printf("ok permanent OLD has no periodic trial writes\n");
}

static void guard_power_cut(void)
{
    wipe();
    RUNS(boot(0, 12, 20, 1), "old");
    RUNS(boot(0, 12, 10, 0), "n1");
    RUNS(boot(0, 1, 10, 0), "n1");
    g_cut_at = g_renames + 1;
    g_cut_after = 1;  /* Only the guard's first rename lands. */
    arm_stall(6000);
    CHECK(strstr(slurp(want_path), "arm=n1 why=stall"), "first rename did not preserve the guard retirement (want=%s)", want_fw());
    CHECK(!strcmp(want_fw(), "stock"), "selector can still load retired N1");
    g_cut_at = g_dead = 0;
    RUNS(boot(0, 0, 0, 0), "old"); /* selector reads the transaction's first line */
    CHECK(dropped("n1"), "recovery did not consolidate the retirement");
    RUNS(boot(0, 0, 0, 0), "n2");
    cases++;
    printf("ok guard power cut preserves retirement and selects stock until recovery\n");
}

static void n2_unfinished(void)
{
    wipe();
    put("radio-arm-retired", "gen=3 arm=n1 why=stall\n");
    RUNS(boot(0, 12, 20, 1), "old");
    RUNS(boot(1, 0, 0, 0), "n2");
    RUNS(boot(1, 0, 0, 0), "n2");
    boot(0, 0, 0, 0);
    CHECK(strstr(slurp("radio-arm-retired"), "arm=n2 why=unfinished"), "two launched N2 starts left no pending debt");
    cases++;
    printf("ok launched N2 starts have a pending mark\n");
}

static void recovery_stock(void)
{
    wipe();
    put("radio-arm-retired", "gen=3 arm=n1 why=lost\ngen=3 arm=n2 why=lost\ngen=3 arm=n3 why=lost\n");
    selector();
    arm_boot(boot_id(++g_boots));
    arm_start();
    put("ap-tuned-try", "2\n");
    arm_ap_row("radio_arm applied=a why=recovery");
    arm_ready();
    arm_transport(1);
    arm_gaps(5, 1, 60000, 10, 0);
    arm_stall(5000);
    arm_exit();
    CHECK(!dropped("n4"), "a stock AP retired N4: %s", slurp("radio-arm-retired"));
    CHECK(strstr(slurp("radio-arm"), " s=1/60000/"), "stock AP retained no OLD play: %s", slurp("radio-arm"));
    RUNS(boot(0, 0, 0, 0), "old");
    CHECK(row_since("reason=old-for-good"), "persistent recovery did not advance the plan");
    cases++;
    printf("ok recovery with stock firmware feeds OLD and skips an unavailable AP challenger\n");
}

/* The review's sequence: one ready OLD boot, then two boots that end before AP admission (the AP never started):
 * no drop. Two boots whose N1 start was launched and never ready: N1 dropped (unfinished). */
static void unfinished(void)
{
    wipe();
    RUNS(boot(0, 3, 20, 1), "old");
    for (unsigned i = 0; i < 2; i++) {
        g_clock += 3600000;
        selector();
        arm_boot(boot_id(++g_boots)); /* low-memory admission deferral: no arm_start */
    }
    CHECK(!dropped("n1"), "boots that never launched dropped N1: %s", slurp("radio-arm-retired"));
    RUNS(boot(1, 0, 0, 0), "n1"); /* launched, never ready */
    CHECK(!dropped("n1"), "one unfinished start dropped N1");
    RUNS(boot(1, 0, 0, 0), "n1");
    RUNS(boot(0, 0, 0, 0), "none"); /* this power-on still loaded N1's request */
    CHECK(dropped("n1") && strstr(slurp("radio-arm-retired"), "arm=n1 why=unfinished"), "not dropped: %s", slurp("radio-arm-retired"));
    RUNS(boot(0, 0, 0, 0), "n2");
    /* the pending mark's write fails: the start runs OLD */
    wipe();
    RUNS(boot(0, 3, 20, 1), "old");
    g_clock += 3600000;
    selector();
    arm_boot(boot_id(++g_boots));
    g_renames = 0;
    g_cut_at = 1; /* the next write (the pending mark) does not land */
    mark();
    arm_start();
    CHECK(row_since("radio_arm arm=none ") && row_since("reason=no-record") && row_since(" ch=6 "), "rows:\n%s", rows());
    cases++;
    printf("ok unfinished counts only launched starts (the review's sequence: no drop); a failed pending write runs OLD\n");
}

/* A boot that never became eligible runs the same side again */
static void eligibility(void)
{
    wipe();
    RUNS(boot(1, 0, 0, 0), "old");                   /* nothing asked yet: stock; it asked the challenger */
    RUNS(boot(0, 2, 20, 1), "n1");                   /* not eligible: its side (the challenger) again */
    RUNS(boot(1, 0, 0, 0), "old");                   /* OLD's turn, never ready */
    RUNS(boot(0, 2, 20, 1), "old");                  /* the same side again */
    arm_boot(g_boot);                                /* a relaunch in the same boot */
    mark();
    arm_start();
    CHECK(row_since("radio_arm arm=old "), "a relaunch changed the side:\n%s", rows());
    arm_exit();
    RUNS(boot(0, 2, 20, 1), "n1");
    /* a recovery start (ap.sh ran OLD's parts, the image loaded) is not eligible: the challenger again */
    RUNS(boot(0, 2, 20, 1), "old");
    g_clock += 3600000;
    selector();
    arm_boot(boot_id(++g_boots));
    mark();
    arm_start();
    CHECK(row_since("radio_arm arm=n1 "), "not N1:\n%s", rows());
    arm_ap_row("radio_arm applied=a why=no-try-record");
    arm_ready();
    arm_exit();
    CHECK(strstr(slurp("radio-arm"), " ready=0 "), "a recovery start counted as eligible: %s", slurp("radio-arm"));
    RUNS(boot(0, 2, 20, 1), "n1");
    cases++;
    printf("ok eligibility: a boot never ready repeats its side; a relaunch in the same boot keeps it\n");
}

/* A power cut at every write boundary of a run to a decision, landed or not: whole records, want never asks for
 * a challenger dropped on flash, no drop from a single cut, a decision is reached */
static void power_cuts(void)
{
    wipe();
    for (unsigned i = 0; i < 6; i++) boot(0, 12, 20, 1);
    unsigned writes = (unsigned)g_renames, runs = 0;
    CHECK(writes >= 12, "only %u writes", writes);
    for (unsigned at = 1; at <= writes; at++)
        for (int after = 0; after <= 1; after++) {
            wipe();
            g_cut_at = (int)at;
            g_cut_after = after;
            int decided = 0;
            for (unsigned i = 0; i < 14; i++) {
                boot(0, 12, 20, 1);
                if (g_dead) g_cut_at = 0;
                struct arm_trial t;
                char r[1024];
                snprintf(r, sizeof r, "%s", slurp("radio-arm"));
                CHECK(!*r || !arm_parse(r, &t), "cut %u/%d: a record that does not parse", at, after);
                const char *w = want_fw(), *ret = slurp("radio-arm-retired");
                if (!strcmp(w, "psi"))
                    CHECK(!(strstr(ret, "arm=n1 ") && strstr(ret, "arm=n2 ")), "cut %u/%d: want psi with both psi dropped", at, after);
                if (!strcmp(w, "tim"))
                    CHECK(!strstr(ret, "arm=n3 "), "cut %u/%d: want tim with N3 dropped", at, after);
                if (*r && t.dec >= 0) decided = 1;
            }
            CHECK(!strstr(slurp("radio-arm-retired"), "unfinished") && !strstr(slurp("radio-arm-retired"), "unavailable"),
                  "cut %u/%d: %s", at, after, slurp("radio-arm-retired"));
            CHECK(decided, "cut %u/%d: no decision: %s\n%s", at, after, slurp("radio-arm"), slurp("radio-arm-retired"));
            runs++;
        }
    cases++;
    printf("ok a power cut at each of %u write boundaries (landed or not, %u runs): whole records, want never asks for "
           "a dropped image, no drop from the cut, a decision\n", writes, runs);
}

/* Decided over updates of the same generation (INSTALL removes ap-* only), a new generation restarts the list,
 * REMOVE clears everything, a corrupt record starts fresh */
static void lifecycle(void)
{
    wipe();
    boot(0, 12, 20, 1);
    boot(0, 12, 10, 0);
    RUNS(boot(0, 1, 10, 0), "n1");                    /* decided */
    unlink("ap-arm"); unlink("ap-tuned-try");          /* INSTALL of an update (same generation) */
    RUNS(boot(0, 1, 10, 0), "n1");
    CHECK(row_since("reason=decided"), "an update lost the decision:\n%s", rows());
    char *r = slurp("radio-arm"), text[1024];
    snprintf(text, sizeof text, "%s", r);
    char *gen = strstr(text, "gen=");
    gen[4] = (char)('0' + ARM_GEN - 1);                /* a record of the previous generation */
    put("radio-arm", text);
    put("radio-arm-retired", "gen=2 arm=n1 why=stall\n");
    size_t before = strlen(slurp("daemon.log"));
    RUNS(boot(0, 1, 10, 0), "n1");                    /* the list starts again: N1 first (want still asks psi) */
    CHECK(strstr(slurp("daemon.log") + before, "radio_arm_invalid") && row_since("reason=trial"), "rows:\n%s", rows());
    CHECK(!row_since("radio_arm_retired") && !row_since("dropped=n1"), "an older generation's drop counts:\n%s", rows());
    RUNS(boot(0, 1, 10, 0), "old");
    /* REMOVE: the record, the drops and want go */
    unlink("radio-arm"); unlink("radio-arm-retired"); unlink(want_path);
    RUNS(boot(0, 1, 10, 0), "old");
    RUNS(boot(0, 1, 10, 0), "n1");
    /* an unreadable drop record: every challenger dropped, OLD for good */
    put("radio-arm-retired", "\x01garbage");
    RUNS(boot(0, 1, 10, 0), "old");                   /* (OLD's turn: want already said stock) */
    CHECK(row_since("decided=old") && row_since("reason=old-for-good") && !strcmp(want_fw(), "stock"), "rows:\n%s", rows());
    /* ... and when an image was asked for the boot it finds dropped: it runs, counts for nothing, want turns stock */
    put(want_path, "fw=psi gen=3 seq=0\n");
    RUNS(boot(0, 1, 10, 0), "none");
    CHECK(!strcmp(want_fw(), "stock"), "want: %s", want_fw());
    cases++;
    printf("ok lifecycle: a decision survives an update; a new generation and REMOVE restart the list; an unreadable "
           "drop record is OLD for good\n");
}

static struct arm_stat st(long long p, long long g2, long long g1, long long s)
{
    struct arm_stat x = {1, p, g2, g1, s};
    return x;
}
static void decision(void)
{
    const long long M = 60000;
    struct { const char *what; struct arm_stat a, b; const char *want; } c[] = {
        {"better", st(30 * M, 600, 20, 1500), st(30 * M, 300, 10, 800), "b"},
        {"the same", st(30 * M, 600, 20, 1500), st(30 * M, 600, 20, 1500), "b"},
        {"20 % and 2 gaps worse at 200 ms", st(30 * M, 600, 20, 1500), st(30 * M, 722, 20, 1500), "b"},
        {"worse at 200 ms", st(30 * M, 600, 20, 1500), st(30 * M, 723, 20, 1500), "a"},
        {"worse at 1 s", st(30 * M, 600, 20, 1500), st(30 * M, 600, 27, 1500), "a"},
        {"one 1 s gap where OLD had none", st(30 * M, 600, 0, 1500), st(30 * M, 600, 1, 1500), "b"},
        {"worse by rate, half the play", st(30 * M, 600, 20, 1500), st(15 * M, 400, 10, 1500), "a"},
        {"better by rate, half the play", st(30 * M, 600, 20, 1500), st(15 * M, 290, 10, 1500), "b"},
        {"a stall of 2 s OLD did not have", st(30 * M, 600, 20, 1500), st(30 * M, 300, 10, 2000), "a"},
        {"a stall of 2.5 s, OLD one of 3 s", st(30 * M, 600, 20, 3000), st(30 * M, 300, 10, 2500), "b"},
        {"a stall of 1.9 s", st(30 * M, 600, 20, 0), st(30 * M, 300, 10, 1999), "b"},
        {"no challenger play", st(30 * M, 600, 20, 1500), st(0, 0, 0, 0), "insufficient"},
        {"challenger 1 ms short of 10 minutes", st(30 * M, 600, 20, 1500), st(10 * M - 1, 0, 0, 0), "insufficient"},
        {"OLD 1 ms short", st(10 * M - 1, 0, 0, 0), st(30 * M, 0, 0, 0), "insufficient"},
        {"exactly 10 minutes each", st(10 * M, 100, 1, 0), st(10 * M, 100, 1, 0), "b"},
        {"OLD without gaps, challenger 3", st(10 * M, 0, 0, 0), st(10 * M, 3, 0, 0), "a"},
    };
    for (unsigned i = 0; i < sizeof c / sizeof *c; i++)
        CHECK(!strcmp(arm_decide_one(&c[i].a, &c[i].b), c[i].want), "%s: %s, want %s", c[i].what,
              arm_decide_one(&c[i].a, &c[i].b), c[i].want);
    /* the plan on synthetic totals */
    struct arm_trial t;
    memset(&t, 0, sizeof t);
    t.dec = -1, t.last = SIDE_NONE;
    unsigned d = 0;
    CHECK(arm_plan(&t, &d) == SIDE_CHAL, "fresh: not the challenger first");
    t.last = SIDE_CHAL;
    CHECK(arm_plan(&t, &d) == SIDE_OLD, "after the challenger: not OLD");
    t.s[SIDE_OLD] = st(12 * M, 0, 0, 0);
    CHECK(arm_plan(&t, &d) == SIDE_CHAL, "OLD has 10: not the challenger");
    t.s[SIDE_CHAL] = st(12 * M, 0, 0, 0);
    CHECK(arm_plan(&t, &d) == SIDE_CHAL && t.dec == 0, "not decided the first");
    memset(&t, 0, sizeof t);
    t.dec = -1, t.last = SIDE_OLD, t.s[SIDE_OLD] = st(5 * M, 0, 0, 0), t.s[SIDE_CHAL] = st(12 * M, 0, 0, 0);
    CHECK(arm_plan(&t, &d) == SIDE_OLD, "challenger has 10, OLD not: not OLD");
    t.s[SIDE_OLD] = st(12 * M, 10, 0, 0), t.s[SIDE_CHAL] = st(12 * M, 900, 0, 0);
    CHECK(arm_plan(&t, &d) == SIDE_CHAL && t.c == 1 && (d & 1u) && t.s[SIDE_CHAL].play == 0 &&
              t.dec == -1, "a lost first challenger does not give way to the second");
    d = (1u << arm_count) - 1;
    CHECK(arm_plan(&t, &d) == SIDE_OLD && t.dec == (int)arm_count, "exhausted list not OLD for good");
    cases++;
    printf("ok the decision: %u cases of the rule, 7 of the plan\n", (unsigned)(sizeof c / sizeof *c));
}

#ifdef ARM_WITHOUT_PSI
/* The list without the psi challengers (N3 first): one line of arm.c's table less, nothing else changes */
static void n3_list(void)
{
    CHECK(arm_count == 2 && !strcmp(arm_list[0].name, "n3"), "the list does not start at N3");
    wipe();
    RUNS(boot(0, 12, 20, 1), "old");
    CHECK(!strcmp(want_fw(), "tim"), "want after the OLD boot: %s", want_fw());
    RUNS(boot(0, 12, 10, 0), "n3");
    CHECK(row_since("radio_arm arm=n3 pos=1 side=chal reason=trial fw=tim ch=6"), "N3's row:\n%s", rows());
    RUNS(boot(0, 1, 10, 0), "n3");
    CHECK(row_since("reason=decided") && row_since("decided=n3"), "rows:\n%s", rows());
    /* exhausted: OLD, N3, N4, then OLD for good */
    wipe();
    g_side_rates = 1;
    RUNS(boot(0, 12, 0, 0), "old");
    RUNS(boot(0, 12, 0, 0), "n3");
    RUNS(boot(0, 12, 0, 0), "n4");
    RUNS(boot(0, 12, 0, 0), "old");
    g_side_rates = 0;
    CHECK(row_since("reason=old-for-good") && !strcmp(want_fw(), "stock"), "rows:\n%s", rows());
    /* tim asked twice and not loaded: N3 unavailable, N4 */
    wipe();
    g_selector_works = 0;
    RUNS(boot(0, 3, 20, 1), "old");
    RUNS(boot(0, 3, 20, 1), "old");
    RUNS(boot(0, 3, 20, 1), "old");
    g_selector_works = 1;
    CHECK(strstr(slurp("radio-arm-retired"), "arm=n3 why=unavailable") && !dropped("n4"), "%s", slurp("radio-arm-retired"));
    RUNS(boot(0, 3, 20, 1), "n4");
    /* what the full list left behind: a drop of N1 is void; a record naming N1 starts the list again */
    wipe();
    put("radio-arm-retired", "gen=3 arm=n1 why=stall\n");
    RUNS(boot(0, 3, 20, 1), "old");
    RUNS(boot(0, 3, 20, 1), "n3");
    char text[1024];
    snprintf(text, sizeof text, "%s", slurp("radio-arm"));
    char *c = strstr(text, " c=n3 ");
    CHECK(c, "record: %s", text);
    memcpy(c, " c=n1 ", 6);
    put("radio-arm", text);
    size_t before = strlen(slurp("daemon.log"));
    boot(0, 3, 20, 1);
    CHECK(strstr(slurp("daemon.log") + before, "radio_arm_invalid"), "a record naming N1 was taken");
    /* the guard on N3: its U-APSD line restarts the AP on OLD; tim stays loaded, want turns stock */
    into_boot("arm=n3 ");
    mark();
    arm_session_end("disconnected", 0, 1);
    CHECK(row_since("radio_arm_retired arm=n3 why=end pos=1 end=disconnected restart=yes want=stock"), "rows:\n%s", rows());
    CHECK(arm_restart_due() && !strcmp(want_fw(), "stock"), "no restart or want %s", want_fw());
    cases++;
    printf("ok the list without psi (N3 first): first trips, exhaustion, tim unavailable, the full list's leftovers void, "
           "N3's guard\n");
}
#endif

int main(void)
{
    struct record r;
    memset(&r, 0, sizeof r);
    snprintf(want_path, sizeof want_path, "%s/want", getenv("WAA_RADIO_DIR"));
    snprintf(pick_path, sizeof pick_path, "%s", getenv("WAA_RADIO_PICK"));
    if (storage_open(&r)) { printf("FAIL storage_open\n"); return 1; }
#ifdef ARM_WITHOUT_PSI
    n3_list();
    power_cuts();
    decision();
    if (fails) return 1;
    printf("ARM PASS (%d cases, the list without psi)\n", cases);
    return 0;
#endif
    first_trips();
    failed_checkpoint();
    unknown_image();
    guard_power_cut();
    guard_excuses();
    wait_for_old_sample();
    short_drives();
    old_no_checkpoints();
    n2_unfinished();
    recovery_stock();
    alternation();
    exhausted();
    unavailable();
    no_radio_item();
    guard();
    unfinished();
    eligibility();
    power_cuts();
    lifecycle();
    decision();
    if (fails) return 1;
    printf("ARM PASS (%d cases)\n", cases);
    return 0;
}
