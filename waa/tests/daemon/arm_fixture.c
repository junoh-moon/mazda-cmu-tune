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
#include "stream.h"
#include "../../aacfix/gaps.h"
#include "fwread.h"
#include <errno.h>
#include "../../shim/sha256.h"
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

/* The controller's input while the real read worker still awaits the chip words. */
static int g_readback_pending, g_claim;
int __wrap_fwr_firmware_claim(void);
int __wrap_fwr_firmware_claim(void) { return g_claim; }
int __wrap_fwr_firmware_unverified(void);
int __wrap_fwr_firmware_unverified(void) { return g_readback_pending; }

/* The simulated controller trips exercise known-clear inputs. The call test
 * drives the real proc reader on the same simulated clock. */
static int g_real_hfp;
int __real_hfp_window(long long from, long long to);
int __wrap_hfp_window(long long from, long long to);
int __wrap_hfp_window(long long from, long long to)
{
    return g_real_hfp ? __real_hfp_window(from, to) : 0;
}

/* power cuts: the n-th rename (1-based) of the controller's files is the cut; before: it does not land; after:
 * it lands. From the cut on nothing more of that boot lands (dead). */
static int model_fast;
int __real_fsync(int fd);
int __wrap_fsync(int fd);
static int g_fail_receipt_sync, synced_stage;
int __wrap_fsync(int fd)
{
    struct stat st, stage;
    if (g_fail_receipt_sync && !fstat(fd, &st)) {
        if (!stat(".radio-arm.new", &stage) && stage.st_ino == st.st_ino) {
            char buf[4096] = "";
            FILE *f = fopen(".radio-arm.new", "r");
            if (f) {
                size_t n = fread(buf, 1, sizeof buf - 1, f);
                buf[n] = 0;
                fclose(f);
            }
            synced_stage = strstr(buf, " final=1\n") != NULL;
        }
        if ((g_fail_receipt_sync == 1 && synced_stage) ||
            (g_fail_receipt_sync == 2 && synced_stage && S_ISDIR(st.st_mode))) {
            g_fail_receipt_sync = synced_stage = 0;
            errno = EIO;
            return -1;
        }
    }
    return model_fast ? 0 : __real_fsync(fd);
}

static const char *cut_after_name;
static int g_renames, g_cut_at, g_cut_after, g_dead, g_fail_checkpoint, g_fail_retirement;
static int ours(const char *b)
{
    size_t n = strlen(b);
    return !strcmp(b, "radio-arm") || !strcmp(b, "radio-arm-retired") || (n >= 5 && !strcmp(b + n - 5, "/want"));
}
int __real_rename(const char *a, const char *b);
int __wrap_rename(const char *a, const char *b);
int __wrap_rename(const char *a, const char *b)
{
    if (g_fail_retirement && (strstr(b, "/want") || !strcmp(b, "radio-arm-retired"))) {
        g_fail_retirement--;
        errno = EIO;
        return -1;
    }
    if (g_fail_checkpoint && !strcmp(b, "radio-arm")) { errno = EIO; return -1; }
    if (ours(b) && !g_dead && (++g_renames == g_cut_at || (cut_after_name && !strcmp(b, cut_after_name)))) {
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
static unsigned old_fr = 24, challenger_fr = 6;

static void wipe(void)
{
    g_real_hfp = 0;
    old_fr = 24;
    challenger_fr = 6;
    unlink("radio-arm");
    unlink("radio-arm-retired");
    unlink(".radio-arm-retired.new");
    unlink("ap-tuned-try");
    unlink(want_path);
    unlink(pick_path);
    char stop[640];
    const char *aac = getenv("WAA_AAC_DIR");
    if (aac && snprintf(stop, sizeof stop, "%s/radio-stop", aac) < (int)sizeof stop)
        unlink(stop);
    cut_after_name = NULL;
    g_renames = g_cut_at = g_cut_after = g_dead = g_fail_checkpoint = g_fail_retirement = 0;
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

static void score_link(long long start, long long duration, long long retransmits)
{
    arm_link_at(start, duration, retransmits, hfp_window(start, start + duration));
}

/* The radio counter and the audio producer are independent observations.
 * Ordinary fixture legs give the challenger an outbound advantage so that
 * the audio veto, cut, identity and durability scenarios can exercise it. */
static void link_minutes(unsigned minutes)
{
    int old = !strcmp(arm_word(), "a") && strstr(slurp(pick_path), "fw=stock");
    while (minutes--) score_link(g_clock - 60000, 60000, old ? old_fr : challenger_fr);
}

/* stream.c delivers completed records before the same header's open counts. */
static void gap_record(int pid, unsigned long long r, long long ms, unsigned short_gaps, unsigned long_gaps)
{
    link_minutes((unsigned)((ms + 500) / 60000));
    arm_gaps(pid, r, ms, short_gaps, long_gaps);
    arm_gap_preview(pid, r, 0, 0);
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
        gap_record(100 + (int)g_boots, m + 1, 60000, n200, n1000);
    }
    if (g_dead) return g_word;
    arm_session_end("session-stopped", 0, 1);
    if (g_dead) return g_word;
    arm_exit(1);
    return g_word;
}
#define RUNS(w, ...) do { const char *want_[] = {__VA_ARGS__}; for (unsigned i_ = 0; i_ < sizeof want_ / sizeof *want_; i_++) { const char *got_ = w; CHECK(!strcmp(got_, want_[i_]), "boot %u ran %s, want %s\n%s", i_, got_, want_[i_], rows()); } } while (0)

/* The first challenger of the fixture's list: N1 on the psi study build,
 * N3 (image tim) on the shipped build. The guard cases name the winner, so
 * run the same replays against whichever list this binary compiles. */
#ifdef ARM_WITH_PSI
static const char *const winner_name = "n1", *const winner_image = "psi";
#else
static const char *const winner_name = "n3", *const winner_image = "tim";
#endif
static char needle[128];
static const char *with_winner(const char *fmt)
{
    snprintf(needle, sizeof needle, fmt, winner_name);
    return needle;
}

/* A continuing v1.6.5 ignition can still have its first challenger pending.
 * Use this saved state for the challenger-first guard and cut regressions. */
static void pending_challenger(void)
{
    struct arm_trial saved = {.dec = -1, .ask = SIDE_CHAL, .side = SIDE_CHAL, .last = SIDE_NONE};
    strcpy(saved.boot, boot_id(++g_boots));
    char text[4096];
    arm_format(&saved, text, sizeof text);
    put("radio-arm", text);
    char want[64];
    snprintf(want, sizeof want, "fw=%s gen=3 seq=0\n", winner_image);
    put(want_path, want);
}

static void first_trips(void)
{
    wipe();
    RUNS(boot(0, 12, 20, 1), "old");
    CHECK(row_since("radio_arm arm=old pos=1 side=old reason=trial fw=stock ch=6") && !strcmp(arm_word(), "a"),
          "first boot changed the stock AP: %s", rows());
    CHECK(!strcmp(slurp(want_path), "fw=psi gen=3 seq=0\n"), "no challenger request after OLD");
    RUNS(boot(0, 12, 10, 0), "n1");
    CHECK(row_since("radio_arm arm=n1 pos=1 side=chal reason=trial fw=psi ch=1"), "N1's row:\n%s", rows());
    CHECK(!strcmp(want_fw(), "psi"), "want after N1 won: %s", want_fw());
    CHECK(strstr(slurp("radio-arm"), "radio_verdict arm=n1 result=pass next=n1 old=1/720000/240/12/0 chal=1/720000/120/0/0"),
          "return leg has no exact N1 pass: %s", rows());
    printf("%s", strstr(slurp("radio-arm"), "radio_verdict "));
    for (unsigned i = 0; i < 3; i++) {
        RUNS(boot(0, 5, 10, 0), "n1");
        CHECK(row_since("reason=decided") && row_since("decided=n1"), "rows:\n%s", rows());
    }
    CHECK(!dropped("n1") && !*slurp("radio-arm-retired"), "something dropped: %s", slurp("radio-arm-retired"));
    cases++;
    printf("ok first trips: OLD then N1 on the psi study build\n");
}

/* n4 and p4 power cuts. Eleven actual minute records, then no orderly
 * exit on the cut side. A saved return and the next ignition must agree. */
static void comparison_leg(unsigned count, unsigned gaps, int clean)
{
    selector();
    arm_boot(boot_id(++g_boots));
    arm_start();
    arm_ready();
    arm_transport(1);
    for (unsigned i = 0; i < count; i++)
        gap_record(31, i + 1, 60000, gaps / count + (i < gaps % count), 0);
    arm_checkpoint();
    if (clean)
        arm_exit(1);
}

static void censored_trip(int cut_old)
{
    wipe();
    pending_challenger();
    comparison_leg(11, cut_old ? 120 : 125, cut_old);
    comparison_leg(11, 100, !cut_old);
    char *row = strstr(slurp("radio-arm"), "radio_verdict ");
    CHECK(row && strstr(row, "result=inconclusive next=-") && strstr(row, "why=tail"),
          "%s cut made a decisive comparison: %s", cut_old ? "OLD" : "N1", row ? row : "-");
    puts(row);
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(!dropped("n1") && strstr(slurp("radio-arm"), " c=n1 dec=- "), "cut changed durable choice");
    cases++;
    puts("ok cut tail continues the comparison");
}

static void claim_trip(void)
{
    wipe();
    pending_challenger();
    g_claim = 1; /* stock-compatible word matched, distinguishing psi word unreadable */
    comparison_leg(11, 70, 1);
    CHECK(strstr(slurp("radio-arm"), "why=identity"), "claim-only outbound upload hid the missing chip identity");
    g_claim = 0;
    comparison_leg(11, 100, 1);
    char *row = strstr(slurp("radio-arm"), "radio_verdict ");
    CHECK(row && strstr(row, "result=inconclusive next=-") && strstr(row, "why=identity"),
          "selector claim decided firmware: %s", row ? row : "-");
    puts(row);
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(!dropped("n1") && strstr(slurp("radio-arm"), " c=n1 dec=- "), "claim changed durable choice");
    cases++;
}

/* The owner cycles the ignition at both ends. Only completed minute records
 * reach the controller, including the last checkpoint on the return leg. */
static void cut_trip(unsigned chal, unsigned old, unsigned stall, int flush_old, const char *result)
{
    wipe();
    if (chal > old && !strcmp(result, "result=loss")) challenger_fr = 40;
    pending_challenger();
    unsigned legs = !strcmp(result, "result=inconclusive") ? 8 : 2;
    for (unsigned leg = 0; leg < legs; leg++) {
        selector();
        arm_boot(boot_id(++g_boots));
        arm_start();
        arm_ready();
        arm_transport(1);
        unsigned n = leg % 2 ? old : chal;
        for (unsigned i = 1; i <= 12; i++)
            gap_record(31, i, 60000, n, n / 5);
        arm_stall(leg % 2 ? 1999 : stall);
        arm_checkpoint();
        if (flush_old && leg % 2) arm_exit(1);
        const char *row = strstr(slurp("radio-arm"), "radio_verdict ");
        CHECK(row && (leg + 1 == legs ? strstr(row, result) : strstr(row, "result=inconclusive next=-")),
              "all-cut leg %u expected %s: %s", leg + 1, result, row ? row : "-");
        if (leg + 1 == legs) puts(row);
    }
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(strstr(slurp("radio-arm"), legs == 8 ? "legs=COCOCOCO final=1" :
                 flush_old ? "legs=Co final=1" : "legs=CO final=1"),
          "cut history or final receipt lost");
    if (legs == 8) {
        CHECK(strstr(slurp("radio-arm-retired"), "why=limit"), "unresolved comparison retired as a loss");
    } else if (!strcmp(result, "result=pass")) {
        CHECK(strstr(slurp("radio-arm"), " dec=n1 "), "pass did not keep N1");
    } else {
        CHECK(strstr(slurp("radio-arm-retired"), "why=lost"), "loss did not retire N1");
    }
    cases++;
}

/* Replay a11's two 45-minute cut legs. There is no minute callback between
 * the late stall and power loss. Only work requested by the controller runs. */
static int no_minute(void) { return 0; }

static int unexpected_poll(void)
{
    puts("FAIL polled challenger evidence while running permanent OLD or an unapplied winner");
    fails++;
    return 0;
}

/* Save the worker's snapshot, then let the parent receive evidence before
 * collecting the result pipe, just as main.c does while the worker syncs. */
static int sample_result(void)
{
    int fd[2];
    if (pipe(fd) || arm_work_send(g_boot, fd[1], ARM_SAMPLE)) abort();
    close(fd[1]);
    arm_sample_started();
    return fd[0];
}

static void inflight_adverse(void)
{
    wipe();
    pending_challenger();
    comparison_leg(11, 88, 0);
    arm_stall(1999);
    CHECK(!arm_sample_due(), "subthreshold peak requested a write");
    arm_stall(2000);
    CHECK(arm_sample_due(), "new threshold peak did not request a write");
    int fd = sample_result();
    arm_stall(2700);
    arm_gap_preview(31, 11, 3, 3);
    CHECK(!arm_work_take(&fd) && arm_sample_due(), "older worker consumed new adverse evidence");
    fd = sample_result();
    CHECK(!arm_work_take(&fd) && !arm_sample_due(), "adverse snapshot still queued");
    arm_stall(2700);
    arm_gap_preview(31, 11, 3, 3);
    CHECK(!arm_sample_due(), "repeated peak or preview requested a write");
    g_claim = 1;
    arm_poll_sample(no_minute);
    int due = arm_sample_due();
    g_claim = 0;
    CHECK(due, "identity downgrade did not request a write");
    fd = sample_result();
    CHECK(!arm_work_take(&fd), "identity worker failed");
    struct arm_trial t;
    CHECK(!arm_parse(slurp("radio-arm"), &t) && t.boot_claim &&
          t.totals.claim[SIDE_CHAL].smax == 2700 && t.totals.claim[SIDE_CHAL].g1000 == 3 &&
          t.totals.chip_max[SIDE_CHAL] == 0 && !t.totals.link[SIDE_CHAL].minutes, "stale chip totals after worker handoff");
    cases++;
    puts("ok inflight stall, open gaps and identity reach the following worker");
}

static void adverse_trip(int late_stall, int complete)
{
    wipe();
    pending_challenger();
    for (int chal = 1; chal >= 0; chal--) {
        selector();
        arm_boot(boot_id(++g_boots));
        arm_start();
        arm_ready();
        arm_transport(1);
        arm_stall(chal ? 1200 : 1500);
        for (unsigned m = 1; m <= 45; m++)
            gap_record(31, m, 60000, chal ? 8 : 12, m == 9);
        arm_checkpoint();
        if (chal && late_stall) {
            arm_stall(2700);
            arm_poll_sample(no_minute);
            arm_quiet_checkpoint();
            CHECK(arm_sample_due(), "2700 ms peak still in RAM after link poll");
            int fd = sample_result();
            CHECK(!arm_work_take(&fd), "could not collect sample");
            CHECK(strstr(slurp("radio-arm"), "/1/2700"), "2700 ms peak missing from checkpoint");
        }
        if (complete) {
            gap_record(31, 46, 40000, chal ? 3 : 0, chal ? 3 : 0);
            arm_exit(1);
        }
    }
    selector();
    arm_boot(boot_id(++g_boots));
    char *row = strstr(slurp("radio-arm"), "radio_verdict ");
    const char *expected = late_stall ? "result=inconclusive next=-" :
                           complete ? "result=inconclusive next=-" : "result=pass next=n1";
    CHECK(row && strstr(row, expected), "observed stall or three-gap burst: %s", row ? row : "-");
    if (!late_stall && !complete) CHECK(strstr(row, "final=1"), "%s", row);
    printf("ok adverse trip stall=%d complete=%d %s", late_stall, complete, row);
    cases++;
}

static void marginal_trip(void)
{
    wipe();
    pending_challenger();
    comparison_leg(10, 120, 1);
    comparison_leg(10, 99, 0);
    CHECK(strstr(slurp("radio-arm"), "why=tail"), "marginal return committed at two legs");
    comparison_leg(11, 50, 1);
    CHECK(strstr(slurp("radio-arm"), "result=pass next=n1") && !dropped("n1"),
          "third leg did not resolve marginal return");
    CHECK(strstr(slurp("radio-arm"), " legs=co") == NULL &&
          strstr(slurp("radio-arm"), " legs=cO "), "lost which prior ignition was cut");
    puts("ok marginal trip resolves on leg three");
    cases++;
}

static void selector_lag(void)
{
    wipe();
    pending_challenger();
    comparison_leg(11, 10, 1);
    comparison_leg(11, 100, 1);
    put(pick_path, "radio_pick driver=diag reason=armed out=1 fw=stock\n");
    mark();
    arm_boot(boot_id(++g_boots));
    arm_start();
    arm_ready();
    arm_transport(1);
    gap_record(61, 1, 60000, 99, 0);
    arm_poll_sample(unexpected_poll);
    arm_exit(1);
    CHECK(row_since("radio_arm arm=old") && row_since(" decided=n1 score=closed"),
          "selector lag omitted actual OLD versus decided N1 in AP row");
    CHECK(strstr(slurp("radio-arm"), " dec=n1 ") && !strcmp(want_fw(), "psi"), "lag changed winner");
    cases++;
    puts("ok OLD boot reports actual radio and preserves N1");
}

static void identity_limit(void)
{
    wipe();
    pending_challenger();
    for (unsigned i = 0; i < 8; i++) {
        g_claim = !(i & 1);
        comparison_leg(11, 20, 1);
    }
    g_claim = 0;
    CHECK(strstr(slurp("radio-arm"), "arm=n1 result=inconclusive next=n2") &&
          strstr(slurp("radio-arm"), "why=identity legs=cocococo final=0"), "eighth claimed leg did not expire");
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(dropped("n1") && strstr(slurp("radio-arm-retired"), "why=limit") &&
          strstr(slurp("radio-arm"), "why=identity legs=cocococo final=1"), "limit became a firmware verdict");
    puts("ok eight identity-limited legs recorded final inconclusive");
    cases++;
}

static void unresolved_limit(void)
{
    wipe();
    pending_challenger();
    g_readback_pending = 1; /* neither chip nor a usable selector fallback */
    for (unsigned i = 0; i < 8; i++) comparison_leg(11, 20, 0);
    g_readback_pending = 0;
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(dropped("n1") && strstr(slurp("radio-arm"), "why=identity") &&
          strstr(slurp("radio-arm"), " final=1"), "unidentified ready ignitions stalled the list");
    cases++;
    puts("ok eight unidentifiable ready ignitions advance without firmware credit");
}

static void request_cut(int loss, int want_only)
{
    wipe();
    if (loss) challenger_fr = 40;
    pending_challenger();
    comparison_leg(11, loss ? 300 : 10, 1);
    comparison_leg(9, 100, 0);
    /* The next OLD minute qualifies the comparison and changes the request. */
    CHECK(!strcmp(want_fw(), "stock"), "expected stock before qualification");
    gap_record(31, 10, 60000, 10, 0);
    cut_after_name = want_only ? want_path : "radio-arm";
    g_cut_after = 1;
    arm_checkpoint();
    const char *expected = loss ? "result=loss next=n2" : "result=pass next=n1";
    CHECK(g_dead && strstr(slurp("radio-arm"), want_only ? "why=minutes" : expected),
          "wrong provisional receipt at %s rename", cut_after_name);
    CHECK(!strcmp(want_fw(), "psi") && strstr(slurp(want_path), loss ? "seq=1" : "seq=0"),
          "new decisive checkpoint left selector on stock or the wrong sequence");
    cut_after_name = NULL;
    g_dead = g_cut_at = 0;
    selector();
    arm_boot(boot_id(++g_boots));
    if (want_only) {
        CHECK(!dropped("n1") && strstr(slurp("radio-arm"), " c=n1 dec=- ") &&
              !strcmp(want_fw(), "stock"), "forecast committed an unsaved minute");
        comparison_leg(10, 100, 0); /* acquire the missing OLD evidence */
        CHECK(strstr(slurp("radio-arm"), expected), "next OLD evidence did not resolve the split write");
        selector();
        arm_boot(boot_id(++g_boots));
    }
    arm_start();
    CHECK(strstr(slurp("radio-arm"), loss ? " c=n2 " : " dec=n1 ") &&
          strstr(slurp("radio-arm"), " final=1"), "next boot disagreed with decisive request");
    cases++;
    printf("ok %s rename cut recovers %s\n", want_only ? "want" : "radio-arm", loss ? "loss" : "pass");
}

static void final_gap_verdict(void)
{
    wipe();
    pending_challenger();
    RUNS(boot(0, 10, 12, 0), "n1");
    selector();
    arm_boot(boot_id(++g_boots));
    arm_start();
    arm_ready();
    arm_transport(1);
    gap_record(21, 1, 600000, 99, 0); /* limit 120.8, N1 passes */
    arm_session_end("session-stopped", 0, 1);
    arm_finish_sample();
    arm_transport(1);
    gap_record(22, 1, 30000, 0, 0);
    arm_exit(1); /* SAVE LOGS stops the daemon even during projection */
    char *rec = slurp("radio-arm");
    CHECK(strstr(rec, " s=1/630000/99/0/0,1/600000/120/0/0"), "reconnect lost 30000 ms");
    CHECK(strstr(rec, "result=inconclusive next=-") && strstr(rec, " final=0"), "parked return is provisional");
    printf("stop %s", strstr(rec, "radio_verdict "));
    selector();
    arm_boot(boot_id(++g_boots));
    rec = slurp("radio-arm");
    CHECK(strstr(rec, " c=n1 dec=- ") && strstr(rec, " final=0"), "next boot finalized the wrong leg");
    cases++;
    puts("ok reconnect vetoes a provisional win");
}

static void late_gap_verdict(void)
{
    wipe();
    pending_challenger();
    boot(0, 10, 12, 0);
    selector();
    arm_boot(boot_id(++g_boots));
    arm_start();
    arm_ready();
    arm_transport(1);
    gap_record(21, 1, 600000, 99, 0);
    arm_session_end("session-stopped", 0, 1);
    gap_record(21, 2, 30000, 0, 0); /* deinit record after the initial end sample */
    arm_exit(1);
    CHECK(strstr(slurp("radio-arm"), "result=inconclusive next=- old=1/630000/99/0/0"), "late deinit gap lost");
    cases++;
    puts("ok final preload record can veto a win");
}

static void upgrade_parked(void)
{
    wipe();
    pending_challenger();
    boot(0, 10, 12, 0);
    boot(0, 10, 10, 0);
    char *original = slurp("radio-arm");
    char *end = strchr(original, '\n');
    CHECK(end && strstr(original, " verdict=pass "), "no predecessor checkpoint");
    end[1] = 0; /* predecessor retained the first line only */
    put("radio-arm", original);
    arm_boot(g_boot);
    arm_exit(1);
    CHECK(strstr(slurp("radio-arm"), " final=0"), "parked upgrade omitted the current receipt");
    cases++;
    puts("ok parked same-boot upgrade republishes the checkpoint");
}

static void predecessor_without_tail(void)
{
    wipe();
    pending_challenger();
    comparison_leg(11, 125, 1);
    comparison_leg(11, 100, 1);
    char source[4096];
    snprintf(source, sizeof source, "%s", slurp("radio-arm"));
    char *field = strstr(source, " tail="), *end = strstr(source, " end\n");
    CHECK(field && end > field, "missing migration source");
    memmove(field, end, strlen(end)+1);
    /* A cut on the old binary could already have sealed the receipt, with
     * dec still unset and no retirement installed. It is still an open trial. */
    char *receipt_end = strstr(source, " final=0");
    CHECK(receipt_end, "no predecessor receipt");
    receipt_end[7] = '1';
    put("radio-arm", source);
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(!dropped("n1") && strstr(slurp("radio-arm"), " c=n1 dec=- "), "unbounded predecessor decided");
    cases++;
    puts("ok predecessor without closure restarts open samples");
}

static void parked_upload(int claim)
{
    wipe();
    g_claim = claim;
    pending_challenger();
    for (int old = 0; old <= 1; old++) {
        selector();
        arm_boot(boot_id(++g_boots));
        arm_start();
        arm_ready();
        arm_transport(1);
        gap_record(42, 1, old ? 1019917 : 1319385, old ? 226 : claim ? 352 : 353, 0);
        arm_session_end("session-stopped", 0, 1);
        arm_finish_sample();
    }
    g_claim = 0;
    char *row = strstr(slurp("radio-arm"), "radio_verdict ");
    CHECK(row && strstr(row, claim ? "ident=claim claim=1/1019917/226/0/0,1/1319385/352/0/0" :
                                     "ident=chip claim=0/0/0/0/0,0/0/0/0/0"), "parked receipt lacks identity subtotals");
    printf("parked %s", row);
    cases++;
}

static void receipt_cut(int directory)
{
    wipe();
    challenger_fr = 40;
    pending_challenger();
    boot(0, 10, 12, 0);
    boot(0, 10, 9, 0);
    char source[4096];
    snprintf(source, sizeof source, "%s", slurp("radio-arm"));
    selector();
    g_fail_receipt_sync = directory ? 2 : 1;
    arm_boot(boot_id(++g_boots));
    CHECK(g_fail_receipt_sync == 0, "final receipt never synced %s", directory ? "directory" : "file");
    CHECK(!dropped("n1") && !strcmp(want_fw(), "stock"), "sync failure consumed decision or armed a challenger");
    CHECK(directory || !strcmp(slurp("radio-arm"), source), "file sync failure erased replay source");
    /* After a failed directory sync, the pre-rename name can survive power loss. */
    if (directory != 2)
        put("radio-arm", source);
    selector();
    arm_boot(boot_id(++g_boots));
    char *rec = slurp("radio-arm");
    CHECK(strstr(rec, " final=1") && strstr(rec, " c=n2 "), "second cut lost receipt or decision");
    cases++;
    printf("ok receipt %s sync failure retained replay source\n", directory ? "directory" : "file");
}

static void refuted_verdict(void)
{
    wipe();
    pending_challenger();
    boot(0, 10, 12, 0);
    g_claim = 1;
    boot(0, 10, 10, 0);
    g_claim = 0;
    arm_firmware_mismatch();
    arm_exit(1);
    CHECK(!strstr(slurp("radio-arm"), "radio_verdict ") && !row_since("radio_verdict "),
          "refuted leg still has a live verdict");
    cases++;
    puts("ok refutation withdraws provisional receipt");
}

static void reclaimed_verdict(void)
{
    wipe();
    pending_challenger();
    boot(0, 10, 12, 0);
    boot(0, 10, 10, 0);
    /* SAVE LOGS verified the sealed segment. Startup reclaims it. */
    CHECK(!rename("daemon.log", "daemon.log.1"), "seal");
    char digest[65], receipt[180];
    CHECK(waa_sha256_file("daemon.log.1", digest), "hash sealed log");
    snprintf(receipt, sizeof receipt, "mx5dr-wireless-export-v1\narchive\nhash\n%s  daemon.log.1\n", digest);
    put("export.verified", receipt);
    reclaim_exported_log();
    CHECK(access("daemon.log.1", F_OK), "reclaim skipped");
    selector();
    arm_boot(boot_id(++g_boots));
    arm_boot(g_boot);
    CHECK(!strstr(slurp("daemon.log"), "radio_verdict "), "verified SAVE LOGS replayed a receipt");
    char *row = strstr(slurp("radio-arm"), "radio_verdict ");
    CHECK(row && strstr(row, " final=1") && !strstr(row + 1, "radio_verdict "), "expected one final receipt");
    cases++;
    puts("ok verified reclaim and relaunch preserve exactly one final");
}

static void verified_preference(void)
{
    wipe();
    pending_challenger();
    /* First a short ambiguous N1 ignition, then chip-identified OLD and N1.
       The extra 200 gaps would reverse the verified comparison. */
    g_claim = 1;
    boot(0, 1, 200, 0);
    g_claim = 0;
    boot(0, 10, 10, 0);
    boot(0, 10, 10, 0);
    char *r = slurp("radio-arm");
    CHECK(strstr(r, "result=pass next=n1 old=1/600000/100/0/0 chal=1/600000/100/0/0 ident=chip")
          && strstr(r, "claim=0/0/0/0/0,1/60000/200/0/0"), "claim overrode sufficient verified samples");
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(strstr(slurp("radio-arm"), " dec=n1 "), "claim changed the durable choice");
    cases++;
    puts("ok verified evidence decides when both verified samples qualify");
}

static void retained_reason(void)
{
    wipe();
    put("radio-arm-retired", "gen=3 arm=n1 why=image\ngen=3 arm=n2 why=bad=word\n");
    RUNS(boot(0, 0, 0, 0), "old");
    RUNS(boot(0, 0, 0, 0), "n3");
    arm_stall(6000); /* rewrite the retained reasons on a real guard transaction */
    const char *r = slurp("radio-arm-retired");
    CHECK(strstr(r, "arm=n1 why=image\n") && strstr(r, "arm=n2 why=unreadable\n"),
          "retained retirement can publish a non-word: %s", r);
    cases++;
    puts("ok retained reasons have exportable word syntax");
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
        gap_record(5, 1, 60000, 10, 0);
        arm_exit(1);
        CHECK(row_since("arm=none ") && row_since("fw=unknown"), "unknown firmware was scored:\n%s", rows());
        CHECK(!strcmp(want_fw(), "stock"), "unknown firmware requested %s", want_fw());
        CHECK(strstr(slurp("radio-arm"), " na=0 ") && strstr(slurp("radio-arm"), " s=1/180000/"),
              "unknown firmware changed OLD's pool: %s", slurp("radio-arm"));
    }
    cases++;
    printf("ok missing selector and legacy report are unscored and request stock\n");
}

/* Exercise both readers on the same saved winner, including earlier losses. */
static void winner_record_cuts(unsigned winner)
{
    char record[4096];
    snprintf(record, sizeof record, "%s", slurp("radio-arm"));
    size_t len = strlen(record);
    char *receipt = strchr(record, '\n');
    struct arm_trial t;
    CHECK(receipt && !arm_parse(record, &t) && t.dec == (int)winner && t.final[winner].result == ARM_PASS,
          "expected an intact saved winner");
    receipt++;
    const char *export = getenv("WAA_CUT_EXPORT");
    if (export) {
        char path[640];
        snprintf(path, sizeof path, "%s/%s.arm", export, arm_list[winner].name);
        put(path, record);
    }

    char first = *receipt;
    *receipt = 0;
    put("radio-arm", record);
    put(want_path, "fw=stock gen=3 seq=0\n");
    selector();
    mark();
    arm_boot(boot_id(++g_boots));
    CHECK(!arm_parse(slurp("radio-arm"), &t) && t.dec < 0 && t.ask == SIDE_OLD &&
          row_since("radio_arm_invalid saved=fresh"),
          "cut after first newline retained %s (dec=%d) without its receipt", arm_list[winner].name, t.dec);
    *receipt = first;

    for (size_t cut = 0; cut < len; cut++) {
        char saved = record[cut];
        record[cut] = 0;
        CHECK(arm_parse(record, &t) == -1, "accepted a winner cut at byte %zu/%zu", cut, len);
        record[cut] = saved;
    }
    CHECK(len >= 9 && !strcmp(record + len - 9, " final=1\n"), "expected a final receipt");
    record[len - 2] = '0';
    CHECK(arm_parse(record, &t) == -1, "provisional receipt accepted for frozen link inputs");
    record[len - 2] = '1';
    char *arm = strstr(receipt, "arm=n");
    CHECK(arm, "missing receipt arm");
    arm[5] = '4'; /* N4 has no receipt in these runs. */
    CHECK(arm_parse(record, &t) == -1, "another arm's receipt accepted for frozen link inputs");
    printf("ok %s winner: %zu byte cuts refused; first newline boots fresh OLD\n", arm_list[winner].name, len);
}

/* Alternation until both sides have 10 minutes: short trips alternate challenger/OLD; OLD's minutes stay pooled,
 * so the next challenger only needs its own 10 minutes. */
static void alternation(void)
{
    wipe();
    challenger_fr = 40;
    /* (losers run 25 gaps a minute against OLD's 10: worse, but under the guard's floor of 30) */
    RUNS(boot(0, 4, 10, 1), "old");                   /* 4 OLD minutes */
    RUNS(boot(0, 4, 25, 3), "n1");                    /* N1 4 */
    RUNS(boot(0, 4, 10, 1), "old");                   /* OLD 8 */
    RUNS(boot(0, 4, 25, 3), "n1");                    /* N1 8 */
    RUNS(boot(0, 4, 10, 1), "old");                   /* OLD 12 */
    RUNS(boot(0, 4, 25, 3), "n1");                    /* N1 12: both 10: N1 worse, dropped (lost) */
    CHECK(strstr(slurp("radio-arm"), "radio_verdict arm=n1 result=loss next=n2 old=3/720000/120/12/0 chal=3/720000/300/36/0"),
          "completing leg has no exact N1 loss: %s", rows());
    printf("%s", strstr(slurp("radio-arm"), "radio_verdict "));
    RUNS(boot(0, 6, 25, 3), "n2");                    /* N2 first, OLD pooled: no OLD boot needed */
    CHECK(dropped("n1") && strstr(slurp("radio-arm-retired"), "arm=n1 why=lost"), "N1 not lost: %s", slurp("radio-arm-retired"));
    RUNS(boot(0, 6, 25, 3), "n2");                    /* N2 still under 10: N2 again */
    challenger_fr = 6;
    RUNS(boot(0, 12, 10, 1), "n3");                   /* N2 lost; N3 (tim + U-APSD) */
    CHECK(row_since("arm=n3") && row_since("fw=tim ch=6"), "N3's row:\n%s", rows());
    RUNS(boot(0, 12, 10, 1), "n3");                   /* N3 decided (not worse) */
    const char *history = slurp("radio-arm");
    CHECK(strstr(history, "radio_verdict arm=n1 result=loss") && strstr(history, "radio_verdict arm=n2 result=loss")
          && strstr(history, "radio_verdict arm=n3 result=pass"), "later decisions erased an earlier receipt");
    CHECK(row_since("reason=decided"), "N3 not decided:\n%s", rows());
    winner_record_cuts(2);
    cases++;
    printf("ok alternation: challenger and OLD alternate until both have 10 minutes; OLD pooled for the next one\n");
}

/* Every challenger loses: the list is exhausted, OLD for good, want stock; worst case five eligible boots */
static void exhausted(void)
{
    wipe();
    challenger_fr = 40;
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
    arm_poll_sample(unexpected_poll);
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
    challenger_fr = 40;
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
        for (unsigned m = 0; m < 12; m++) gap_record(100 + (int)g_boots, m + 1, 60000, rate, rate / 10);
        arm_exit(1);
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
        {"arm=n1 ", "radio_arm_retired arm=n1 why=gaps pos=1 rate=70 median=", 5, 1, "psi"},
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
            RUNS(boot(0, 10, 10, 0), "old");
            RUNS(boot(0, 10, 10, 0), "n1");
            RUNS(boot(0, 0, 0, 0), "n1");
            mark();
            gap_record(5, 1, 60000, 70, 0);
            gap_record(5, 2, 60000, 70, 0);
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
    gap_record(5, 1, 60000, 30, 0); gap_record(5, 2, 60000, 30, 0); /* 30 is not above the floor */
    gap_record(5, 3, 60000, 50, 0); gap_record(5, 4, 60000, 2, 0); gap_record(5, 5, 60000, 50, 0); /* not in a row */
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
    RUNS(boot(0, 10, 10, 0), "n1");
    g_clock += 3600000;
    selector();
    arm_boot(boot_id(++g_boots));
    arm_start();
    arm_ready();
    arm_transport(1);
    for (unsigned m = 1; m <= 3; m++) gap_record(7, m, 60000, 45, 0);
    CHECK(!dropped("n1"), "a bad place where OLD was as bad dropped N1");
    gap_record(7, 4, 60000, 55, 0);
    gap_record(7, 5, 60000, 55, 0);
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
    gap_record(7, 1, 60000, 87, 0);
    gap_record(7, 2, 60000, 87, 0);
    CHECK(!dropped("n1"), "gap guard ran before OLD's five-minute sample");
    cases++;
    printf("ok gaps guard waits for OLD's sample\n");
}

static void short_drives(void)
{
    wipe();
    pending_challenger();
    for (unsigned d = 0; d < 10; d++) {
        selector();
        arm_boot(boot_id(++g_boots));
        arm_start();
        arm_ready();
        arm_transport(1);
        for (unsigned m = 1; m <= 4; m++) {
            g_clock += 60000;
            gap_record(100 + (int)g_boots, m, 60000, 10, 0);
            arm_checkpoint();
        }
        /* Power cut: neither session end nor arm_exit runs. */
    }
    struct arm_trial saved;
    CHECK(!arm_parse(slurp("radio-arm"), &saved), "record did not survive");
    CHECK(saved.final[0].result == ARM_TAIL && saved.c > 0 && strstr(slurp("radio-arm-retired"), "arm=n1 why=limit"),
          "eight noisy cut legs must advance the list, retained %lld ms", saved.totals.s[SIDE_OLD].play + saved.totals.s[SIDE_CHAL].play);
    cases++;
    printf("ok eight inconclusive ignitions advance the list\n");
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
        gap_record(5, m, 60000, 10, 0);
        arm_checkpoint();
    }
    arm_session_end("session-stopped", 0, 1);
    CHECK(g_renames == before, "permanent OLD wrote %d additional trial checkpoints", g_renames - before);
    cases++;
    printf("ok permanent OLD has no periodic trial writes\n");
}

static void guard_power_cut(int install)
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
    if (install) unlink(want_path); /* INSTALL clears the request even at this cut. */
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
    gap_record(5, 1, 60000, 10, 0);
    arm_stall(5000);
    arm_exit(1);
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
    RUNS(boot(1, 0, 0, 0), "old");
    CHECK(!strcmp(want_fw(), "stock"), "unfinished baseline requested a challenger");
    RUNS(boot(0, 2, 20, 1), "old");                  /* first eligible ignition */
    RUNS(boot(0, 2, 20, 1), "n1");
    RUNS(boot(1, 0, 0, 0), "old");                   /* OLD's turn, never ready */
    RUNS(boot(0, 2, 20, 1), "old");                  /* the same side again */
    arm_boot(g_boot);                                /* a relaunch in the same boot */
    mark();
    arm_start();
    CHECK(row_since("radio_arm arm=old "), "a relaunch changed the side:\n%s", rows());
    arm_exit(1);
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
    arm_exit(1);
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
    winner_record_cuts(0);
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
                char r[4096];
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
    RUNS(boot(0, 1, 10, 0), "none");                  /* invalid record with stale psi: OLD still needed */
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

static void daemon_before_selector(void)
{
    wipe();
    const char *marker = getenv("WAA_WIFI_READY");
    unlink(marker);
    unlink(getenv("WAA_BLM_BOOT"));
    put(pick_path, "radio_pick driver=diag reason=armed out=1 fw=stock boot=00000000-0000-4000-8000-000000000000\n");
    const char *id = boot_id(++g_boots);
    arm_boot(id);
    CHECK(!*slurp(want_path), "daemon wrote a request before this boot's report: %s", slurp(want_path));
    put(pick_path, "radio_pick driver=diag reason=armed out=1 fw=stock\n");
    mark();
    arm_boot(id);
    arm_start();
    arm_ready();
    CHECK(row_since("arm=old ") && !strcmp(want_fw(), "psi"), "untagged selector did not start OLD: %s", rows());
    unlink(pick_path);
    put(want_path, "fw=psi gen=3 seq=0\n");
    arm_boot(boot_id(++g_boots));
    CHECK(!strcmp(want_fw(), "psi"), "absent selector: wrote before stock Wi-Fi completed");
    put(marker, "");
    mark();
    arm_boot(g_boot);
    arm_start();
    CHECK(row_since("arm=none ") && !strcmp(want_fw(), "stock"), "absent selector did not request stock: %s", rows());
    cases++;
    puts("ok daemon-first boot waits for matching selector report or stock Wi-Fi completion");
}

static void relaunch_with_stock(void)
{
    into_boot("arm=n1 ");
    gap_record(5, 1, 60000, 10, 0);
    arm_checkpoint();
    put(pick_path, "radio_pick driver=stock reason=insert-failed out=1 fw=stock\n");
    mark();
    arm_boot(g_boot);
    arm_start();
    arm_ready();
    arm_transport(1);
    gap_record(5, 1, 60000, 10, 0);
    gap_record(5, 2, 60000, 10, 0);
    arm_checkpoint();
    CHECK(row_since("arm=old ") && strstr(slurp("radio-arm"), ",1/60000/"),
          "relaunch credited stock as N1: %s\n%s", rows(), slurp("radio-arm"));
    CHECK(strstr(slurp("radio-arm"), " s=1/780000/"), "duplicate or missing OLD play: %s", slurp("radio-arm"));
    cases++;
    puts("ok same-boot fallback keeps the cursor and credits only fresh stock play");
}

static void mismatch_does_not_credit_stall(void)
{
    into_boot("arm=n1 ");
    g_readback_pending = 1;
    arm_stall(2500);
    arm_firmware_mismatch();
    g_readback_pending = 0;
    struct arm_trial saved;
    CHECK(!arm_parse(slurp("radio-arm"), &saved), "bad trial record");
    CHECK(saved.totals.s[SIDE_CHAL].smax == 0, "chip contradicted N1 but its unverified stall scored %lld ms",
          saved.totals.s[SIDE_CHAL].smax);
    CHECK(!strcmp(want_fw(), "stock"), "mismatched firmware requested %s", want_fw());
    cases++;
    puts("ok a stall before contradictory chip read-back cannot change the trial score");
}

static void refuted_boot(void)
{
    into_boot("arm=n1 ");
    g_claim = 1;
    gap_record(5, 1, 60000, 12, 1);
    arm_stall(2300);
    arm_checkpoint();
    arm_boot(g_boot); /* a daemon relaunch must not lose the rollback boundary */
    arm_start();
    arm_firmware_mismatch();
    struct arm_trial t;
    g_claim = 0;
    CHECK(!arm_parse(slurp("radio-arm"), &t) && !t.totals.claim[SIDE_CHAL].play &&
          !t.totals.claim[SIDE_CHAL].smax && !t.totals.s[SIDE_CHAL].play && !t.totals.s[SIDE_CHAL].g200 &&
          !t.totals.s[SIDE_CHAL].g1000 && !t.totals.s[SIDE_CHAL].smax && !t.totals.s[SIDE_CHAL].boots &&
          t.totals.s[SIDE_OLD].play == 720000 && !strcmp(want_fw(), "stock"),
          "refuted boot left credited totals: %s", slurp("radio-arm"));
    cases++;
    puts("ok refutation after relaunch removes this boot and preserves OLD");
}

static void mixed_identity_boot(void)
{
    into_boot("arm=n1 ");
    gap_record(42, 1, 60000, 5, 1);
    arm_stall(2300);
    arm_checkpoint();
    arm_boot(g_boot);
    arm_start();
    arm_transport(1);
    g_claim = 1;
    gap_record(42, 2, 60000, 6, 1);
    arm_stall(900);
    g_claim = 0;
    gap_record(42, 3, 60000, 7, 0);
    arm_checkpoint();
    struct arm_trial t;
    CHECK(!arm_parse(slurp("radio-arm"), &t), "invalid mixed-identity trial");
    struct arm_stat s = t.totals.claim[SIDE_CHAL];
    CHECK(s.boots == 1 && s.play == 180000 && s.g200 == 18 && s.g1000 == 2 && s.smax == 2300 &&
          t.totals.chip_max[SIDE_CHAL] == 0 && !t.totals.claim[SIDE_OLD].play,
          "mixed boot claim subtotal %u/%lld/%lld/%lld/%lld, chip peak %lld", s.boots, s.play, s.g200,
          s.g1000, s.smax, t.totals.chip_max[SIDE_CHAL]);
    cases++;
    puts("ok a claim-identified boot can be discounted whole across relaunch");
}

static void pending_image_does_not_count_boot(void)
{
    wipe();
    pending_challenger();
    selector();
    arm_boot(boot_id(++g_boots));
    arm_start();
    g_readback_pending = 1;
    arm_ready();
    struct arm_trial pending;
    int parsed = arm_parse(slurp("radio-arm"), &pending);
    CHECK(!parsed && pending.rd && !pending.ready && !pending.totals.s[SIDE_CHAL].boots,
          "unresolved image counted a boot: %s", slurp("radio-arm"));
    arm_boot(g_boot);
    arm_start();
    arm_ready();
    g_readback_pending = 0;
    arm_checkpoint();
    CHECK(!arm_parse(slurp("radio-arm"), &pending) && pending.ready && pending.totals.s[SIDE_CHAL].boots == 1,
          "verified image did not count its boot: %s", slurp("radio-arm"));
    cases++;
    puts("ok unresolved image defers the boot count until verification");
}

static void no_play_checkpoint(void)
{
    wipe();
    RUNS(boot(0, 12, 10, 0), "old");
    for (unsigned i = 0; i < 2; i++) {
        RUNS(boot(0, 0, 0, 0), "n1");
        arm_playback_request();
        arm_checkpoint();
        CHECK(i || strstr(slurp("radio-arm"), " np=1 "), "power cut loses no-play observation: %s", slurp("radio-arm"));
    }
    CHECK(dropped("n1"), "two cuts after a no-play observation did not retire N1");
    cases++;
    puts("ok no-play guard counts observations checkpointed before power loss");
}

static void median_overflow(void)
{
    wipe();
    RUNS(boot(0, 10, 87, 0), "old");
    RUNS(boot(0, 2, 130, 0), "n1");
    CHECK(!dropped("n1"), "130 gaps retired N1 against OLD at 87: %s", slurp("radio-arm-retired"));
    cases++;
    puts("ok the OLD median overflow bin cannot retire a challenger");
}

static void recovery_before_ready(void)
{
    wipe();
    put("radio-arm-retired", "gen=3 arm=n1 why=lost\ngen=3 arm=n2 why=lost\ngen=3 arm=n3 why=lost\n");
    RUNS(boot(0, 0, 0, 0), "old");
    for (unsigned i = 0; i < 2; i++) {
        RUNS(boot(1, 0, 0, 0), "n4");
        arm_ap_row("radio_arm applied=a why=recovery");
        CHECK(strstr(slurp("radio-arm"), " pend=0 "), "OLD-only launch left a pending charge");
    }
    RUNS(boot(0, 0, 0, 0), "n4");
    cases++;
    puts("ok an OLD-only recovery cancels the unfinished charge before ready");
}

/* Gap counts and playing durations from the EQA7 reviewer replay. No identifiers.
 * The challenger divides the short-gap count by four and has no long gaps. */
static const unsigned route[][3] = {
    {1, 0, 46561}, {2, 0, 59393}, {6, 0, 60680}, {3, 0, 59451}, {9, 0, 59788},
    {12, 0, 60018}, {14, 0, 59971}, {1, 0, 60312}, {4, 0, 59778}, {1, 0, 60704},
    {3, 0, 59507}, {20, 1, 60450}, {4, 0, 59542}, {5, 0, 60262}, {8, 1, 60187},
    {6, 0, 59625}, {9, 0, 60037}, {48, 2, 59657}, {20, 0, 60084}, {0, 0, 59835},
    {9, 0, 60678}, {7, 0, 59710}, {3, 0, 59721}, {31, 0, 60544}, {39, 0, 59959},
    {15, 2, 59762}, {6, 0, 60492}, {2, 0, 59763}, {12, 0, 60094}, {14, 0, 59786},
    {0, 0, 59483}, {16, 0, 59976}, {16, 0, 60102}, {35, 0, 59784}, {28, 0, 60488},
    {13, 0, 60181}, {24, 0, 59624}, {7, 0, 5687}, {44, 2, 30194}, {18, 0, 16087},
    {15, 0, 59781}, {27, 0, 60211}, {30, 0, 60382}, {11, 0, 59326}, {29, 0, 60550},
    {27, 0, 59739}, {5, 1, 60606}, {8, 0, 59208}, {15, 0, 59979}, {3, 0, 60726},
    {6, 0, 60216}, {13, 0, 59344}, {10, 0, 59936}, {9, 0, 60640}, {4, 0, 59432},
    {3, 0, 60670}, {11, 1, 59171}, {9, 0, 60311}, {3, 0, 60527}, {3, 0, 59796},
    {2, 0, 59434}, {0, 0, 17500},
};

static void start_play(void)
{
    selector();
    arm_boot(boot_id(++g_boots));
    arm_start();
    arm_ready();
    arm_transport(1);
}

/* n15 used the completed records followed by the producer's empty preview.
 * A power cut leaves the last ordinary checkpoint, without arm_exit. */
static void saved_record(unsigned minute, unsigned ms, unsigned short_gaps, unsigned long_gaps)
{
    g_clock += ms;
    gap_record(31, minute, ms, short_gaps, long_gaps);
    arm_quiet_checkpoint();
    arm_checkpoint();
}

static void one_burst(unsigned duration, int mirror)
{
    wipe();
    if (mirror) challenger_fr = 40;
    pending_challenger();
    const char *expected = mirror ? "result=loss next=n2" : "result=pass next=n1";
    for (unsigned leg = 0; leg < 4; leg++) {
        start_play();
        int noisy = (int)(leg % 2) != mirror;
        unsigned occurrence = leg / 2;
        for (unsigned m = 0; m < 12; m++) {
            unsigned h = noisy && (m == 1 || (m == 7 && (duration == 7000 || occurrence % 2)));
            saved_record(m + 1, 60000, noisy ? 12 : 3, h);
        }
        if (!noisy && !occurrence)
            saved_record(13, duration, duration == 7000 ? 2 : 44, 2);
        char *row = strstr(slurp("radio-arm"), "radio_verdict ");
        CHECK(row, "missing burst receipt");
        if (strstr(row, expected)) {
            printf("ok %u ms burst mirror=%d ignition=%u %s", duration, mirror, leg + 1, row);
            start_play();
            CHECK(dropped("n1") == mirror && strstr(slurp("radio-arm"), " final=1"), "lost burst verdict");
            cases++;
            return;
        }
        CHECK(strstr(row, "result=inconclusive next=-"), "wrong burst verdict: %s", row);
    }
    CHECK(0, "%u ms burst mirror=%d still inconclusive after ignition 4", duration, mirror);
}

/* n16 replay: activation and the daemon minute timer are at :45. The
 * producer publishes at :03 after GAP_GRACE_MS. The cut is at :25. */
static void guard_poll_schedule(int degraded)
{
    wipe();
    pending_challenger();
    start_play();
    for (unsigned m = 1; m <= 25; m++) saved_record(m, 60000, 2, 0);
    start_play();
    for (unsigned m = 1; m <= 70; m++) saved_record(m, 60000, 12, m == 6);
    CHECK(strstr(slurp("radio-arm"), with_winner("result=pass next=%s")), "missing initial %s win", winner_name);
    setenv("WAA_AAC_DIR", getenv("WAA_STATE"), 1);
    gap_hook = arm_gaps_at;
    gap_preview_hook = arm_gap_preview_at;
    for (unsigned drive = 1; drive <= 12; drive++) {
        start_play();
        long long base = 60000LL * (100 * g_boots);
        struct gap_pub pub = {.cut_at = base + 45000};
        for (unsigned record = 1; record <= 25; record++) {
            long long end = base + 60000LL * record;
            struct gap_play play = {.cur_b = end / 60000, .prev_b = end / 60000 - 1,
                                    .cur_ms = 3000, .prev_ms = record == 1 ? 15000 : 60000};
            struct gap_ev events[12] = {0};
            /* Two long gaps in one minute occur in the captured route above. */
            for (unsigned i = 0; i < 12; i++) {
                events[i].until = end - 13000 + i * 1100;
                events[i].from = events[i].until - (degraded && record == 25 && i < 2 ? 1050 : 250);
            }
            g_clock = end + 3000;
            CHECK(gap_fold(&pub, events, 12, 0, &play, g_clock, 0) && pub.rseq == record,
                  "producer did not close record %u", record);
            char text[GAP_KEEP * GAP_LINE + 128];
            int n = snprintf(text, sizeof text, "gaps=1 pid=%u rseq=%u closed=0 live=%u/%u\n",
                             500 + g_boots, record, pub.n200, pub.n1000);
            CHECK(gap_text(&pub, text + n, sizeof text - n) > 0, "producer formatting failed");
            put("gaps.new", text);
            CHECK(!rename("gaps.new", "gaps"), "producer rename failed");
            /* Link ticks through the next publication or the ignition cut. */
            unsigned last_second = record == 25 ? 25 : 62;
            for (unsigned second = 3; second <= last_second; second++) {
                g_clock = end + second * 1000;
                arm_poll_sample(stream_radio_published);
                if (arm_sample_due()) {
                    int fd = sample_result();
                    CHECK(!arm_work_take(&fd), "guard worker failed");
                }
                if (second == 45) {
                    stream_gap_rows();
                    arm_quiet_checkpoint();
                }
            }
            if (dropped(winner_name)) {
                CHECK(degraded && drive == 3 && record == 23 &&
                      strstr(slurp("radio-arm-retired"), with_winner("arm=%s why=gaps")),
                      "unexpected retirement on drive %u record %u", drive, record);
                printf("ok guard poll retired degraded %s on drive 3 record 23\n", winner_name);
                cases++;
                return;
            }
        }
        struct arm_trial t;
        CHECK(!arm_parse(slurp("radio-arm"), &t) && t.dec == 0, "%s decision lost", winner_name);
        CHECK(!degraded || drive < 3, "%s still selected on drive %u: cursor=%llu guard=%lld/%lld",
              winner_name, drive, t.gr, t.guard_play, t.guard_long);
        if (!degraded) CHECK(t.gr == 25, "healthy drive %u missed record 25", drive);
    }
    printf("ok guard poll kept healthy %s through twelve drives\n", winner_name);
    cases++;
}

/* Deliver the same completed record to both readers, even on a relaunch
 * where the stream reader no longer has its in-memory duplicate filter. */
static int guard_record(void)
{
    gap_record(31, 1, 60000, 10, 1);
    return 1;
}

static void guard_reread(const char *boundary)
{
    wipe();
    pending_challenger();
    comparison_leg(12, 24, 1);
    comparison_leg(12, 144, 1);
    start_play();
    CHECK(strstr(slurp("radio-arm"), with_winner(" dec=%s ")), "%s not selected before reread", winner_name);
    arm_poll_sample(guard_record);
    CHECK(arm_sample_due(), "guard poll did not queue record 1");
    if (boundary) {
        char stale[64];
        snprintf(stale, sizeof stale, "fw=%s gen=0 seq=0\n", winner_image);
        put(want_path, stale); /* force the worker to repair want */
        cut_after_name = !strcmp(boundary, "want") ? want_path : "radio-arm";
        g_cut_after = 1;
    }
    int fd = sample_result();
    CHECK(!arm_work_take(&fd), "guard worker reply failed");
    if (boundary) {
        CHECK(g_dead, "checkpoint did not reach %s rename", boundary);
        cut_after_name = NULL;
        g_dead = 0;
        arm_boot(g_boot);
        arm_start();
        arm_ready();
        arm_transport(1);
    }
    g_claim = 1;
    arm_poll_sample(no_minute);
    g_claim = 0;
    CHECK(!arm_sample_due(), "winner polled for adverse claim evidence");
    int writes = g_renames;
    guard_record(); /* the minute timer rereads the producer */
    arm_quiet_checkpoint();
    arm_checkpoint(); /* expose any double credit still dirty in memory */
    struct arm_trial t;
    CHECK(!arm_parse(slurp("radio-arm"), &t) && t.gp == 31 && t.gr == 1 &&
          t.guard_play == 60000 && t.guard_long == 1 && g_renames == writes,
          "duplicate guard credit or write, cut=%s", boundary ? boundary : "-");
    cases++;
    printf("ok poll + timer counted record 1 once, cut=%s\n", boundary ? boundary : "-");
}

static void guard_pending_identity(void)
{
    wipe();
    pending_challenger();
    comparison_leg(12, 24, 1);
    comparison_leg(12, 144, 1);
    g_readback_pending = 1;
    start_play();
    setenv("WAA_AAC_DIR", getenv("WAA_STATE"), 1);
    gap_hook = arm_gaps_at;
    gap_preview_hook = arm_gap_preview_at;

    /* The first 15 s of play finish at the producer's minute boundary. */
    struct gap_pub pub = {.cut_at = 45000};
    struct gap_play play = {.cur_b = 1, .cur_ms = 3000, .prev_ms = 15000};
    struct gap_ev gaps[] = {{.from = 50000, .until = 51000}, {.from = 54000, .until = 55100}};
    char text[GAP_LINE + 128] = "gaps=1 pid=4242 rseq=1 closed=0 live=0/0\n";
    size_t header = strlen(text);
    CHECK(gap_fold(&pub, gaps, 2, 0, &play, 63000, 0) && pub.rseq == 1 &&
          gap_text(&pub, text + header, sizeof text - header) > 0, "missing first guard record");
    put("gaps", text);
    arm_poll_sample(stream_radio_published);
    arm_poll_sample(stream_radio_published);
    g_readback_pending = 0;
    stream_gap_rows(); /* daemon minute timer, after chip verification */
    arm_quiet_checkpoint();
    stream_gap_rows(); /* session end rereads the same file */
    arm_session_end("session-stopped", 0, 1);

    struct arm_trial t;
    CHECK(!arm_parse(slurp("radio-arm"), &t) && t.dec == 0, "missing %s decision", winner_name);
    CHECK(t.gp == 4242 && t.gr == 1 && t.guard_play == 15000 && t.guard_long == 2,
          "first record: guard=%lld/%lld, expected 15000/2", t.guard_play, t.guard_long);
    puts("ok minute timer counted 15000 ms and two startup gaps once after chip verification");
    cases++;
}

static void guard_trip(int degraded, const char *boundary)
{
    wipe();
    pending_challenger();
    start_play();
    for (unsigned m = 1; m <= 25; m++) saved_record(m, 60000, 2, 0);
    start_play();
    for (unsigned m = 1; m <= 70; m++) saved_record(m, 60000, 12, m % 6 == 0);
    CHECK(strstr(slurp("radio-arm"), "result=pass next=n1"), "initial 25/70 win missing");
    for (unsigned drive = 1; drive <= 12; drive++) {
        start_play();
        for (unsigned m = 1; m <= 25; m++) {
            unsigned h = degraded ? m % 2 : m % 7 == 0;
            if (boundary && drive == 2 && m == 25) {
                /* A stale request names the same image and makes
                 * the worker republish want. Power off just after either rename. */
                put(want_path, "fw=psi gen=0 seq=0\n");
                cut_after_name = !strcmp(boundary, "want") ? want_path : "radio-arm";
                g_cut_after = 1;
            }
            saved_record(m, 60000, 10, h);
            if (cut_after_name) {
                cut_after_name = NULL;
                CHECK(g_dead, "guard checkpoint did not reach %s rename", boundary);
                g_dead = 0;
            } else if (drive == 2 && m == 10) {
                arm_boot(g_boot);
                arm_start();
                arm_ready();
                arm_transport(1);
                saved_record(m, 60000, 10, h); /* same-boot replay of the saved cursor */
            }
            int expected = degraded && drive == 3 && m == 20;
            CHECK(dropped("n1") == expected, "drive %u minute %u retired=%d expected=%d cut=%s",
                  drive, m, dropped("n1"), expected, boundary ? boundary : "-");
            if (expected) {
                CHECK(strstr(slurp("radio-arm-retired"), "arm=n1 why=gaps"), "wrong guard reason");
                printf("ok guard retired at drive 3 minute 20, cut=%s\n", boundary ? boundary : "-");
                cases++;
                return;
            }
        }
    }
    CHECK(!degraded, "degraded winner survived twelve drives");
    const char *export = getenv("WAA_GUARD_EXPORT");
    if (export) put(export, slurp("radio-arm"));
    int writes = g_renames;
    saved_record(25, 60000, 10, 0);
    CHECK(g_renames == writes, "a reread of a guarded minute wrote another checkpoint");
    puts("ok healthy guard retained N1 through twelve drives");
    cases++;
}

static void owner_trip(unsigned minutes, int capture, int mirror)
{
    wipe();
    if (mirror) challenger_fr = 40;
    for (unsigned leg = 0; leg < 2; leg++) {
        start_play();
        int noisy = leg == (unsigned)mirror;
        printf("OWNER %u %d %d %u", minutes, capture, mirror, leg);
        for (unsigned i = 0; i < minutes; i++) {
            unsigned ms = capture ? route[i][2] : 60000;
            unsigned n = capture ? route[i][0] : 12;
            unsigned h = capture ? route[i][1] : i % 6 == 0;
            if (!noisy) {
                n = capture ? n / 4 : minutes == 12 ? 3 : 2;
                h = 0;
            }
            printf(" %u/%u/%u", ms, n, h);
            gap_record(31, i+1, ms, n, h);
            arm_checkpoint();
        }
        char *row = strstr(slurp("radio-arm"), "radio_verdict ");
        CHECK(row, "missing owner-rate receipt");
        printf(" %s", row);
        if (leg) CHECK(strstr(row, mirror ? "result=loss " : "result=pass "),
                       "%u min capture=%d mirrored=%d ignition 2: %s", minutes, capture, mirror, row);
    }
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(strstr(slurp("radio-arm"), "legs=OC final=1") && dropped(arm_list[0].name) == mirror,
          "owner-rate verdict did not survive reboot");
    cases++;
}

static void replace_saved_tail(const char *replacement)
{
    char *save = slurp("radio-arm");
    char *tail = strstr(save, " tail="), *legs = strstr(save, " legs=");
    CHECK(tail && legs && legs > tail, "checkpoint has no tail");
    char edited[4096];
    *tail = 0;
    int n = snprintf(edited, sizeof edited, "%s tail=%s%s", save, replacement, legs);
    CHECK(n > 0 && (size_t)n < sizeof edited, "predecessor fixture truncated");
    put("radio-arm", edited);
}

/* The 65 s predecessor saved its rate estimate in the two slots later
 * used for open counts. The next version saved cursors, but no rates. */
enum saved_version { CURRENT, NO_PREVIEW, EMPIRICAL_SAVE, PREVIEW_SAVE, PREVIEW_RESUME };
static void saved_window(enum saved_version version, unsigned total, const char *expected)
{
    wipe();
    pending_challenger();
    start_play();
    for (unsigned m = 0; m < 11; m++) {
        unsigned n = total / 11 + (m < total % 11);
        link_minutes(1);
        arm_gaps(31, m+1, 60000, n, 0);
        if (version != NO_PREVIEW) arm_gap_preview(31, m+1, 0, 0);
    }
    arm_checkpoint();
    if (version == EMPIRICAL_SAVE) {
        /* b830474e stored the busiest rate scaled to 65 seconds. */
        unsigned peak = ((total + 10) / 11 * 65 + 59) / 60;
        char tail[96];
        snprintf(tail, sizeof tail, "0/0/%u/0,0/0/0,0/0/0,0/0/0,0/0/0", peak);
        replace_saved_tail(tail);
    } else if (version == PREVIEW_SAVE || version == PREVIEW_RESUME) {
        replace_saved_tail("0/0/0/0/1,0/0/0,0/0/0,0/0/0,0/0/0");
        if (version == PREVIEW_RESUME) {
            arm_boot(g_boot);
            arm_start();
            arm_ready();
            arm_transport(1);
            arm_gap_preview(31, 11, 0, 0); /* resumed previews cannot recover the missing maxima */
            arm_checkpoint();
        }
    }
    comparison_leg(11, 100, 1);
    char *row = strstr(slurp("radio-arm"), "radio_verdict ");
    CHECK(row && strstr(row, expected), "saved window version %u gaps %u: %s", version, total, row ? row : "-");
    cases++;
}

static void round9_cut(void)
{
    wipe();
    pending_challenger();
    comparison_leg(12, 36, 0);
    comparison_leg(12, 144, 0);
    /* fe05b152: previous CHAL cut at the five-second window,
     * busiest short rate 4 per 65 seconds, no long gaps. */
    replace_saved_tail("1/0/0/0/1/13/0/0/0,0/0/0/0/0/0/0,0/0/0/0/0/0/0,1/0/0/1/0/4/0,0/0/0/0/0/0/0");
    start_play();
    CHECK(strstr(slurp("radio-arm"), "result=pass next=n1") && strstr(slurp("radio-arm"), "legs=CO final=1"),
          "round-9 cut did not survive upgrade");
    cases++;
}

static void prior_cut_without_long_gaps(void)
{
    wipe();
    pending_challenger();
    comparison_leg(12, 36, 0);
    comparison_leg(12, 800, 1);
    /* 0fd69057 stored 12 hypothetical long gaps even for zero observed. */
    replace_saved_tail("1/1/0/0/1,0/0/0,0/0/0,1/52/12,0/0/0");
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(strstr(slurp("radio-arm"), "result=pass next=n1") && strstr(slurp("radio-arm"), "legs=Co final=1"),
          "older save charged long gaps to a verified zero-gap class");
    cases++;
}

static void route_guard(void)
{
    wipe();
    pending_challenger();
    unsigned count = sizeof route / sizeof route[0];
    for (unsigned leg = 0; leg < 2; leg++) {
        start_play();
        for (unsigned i = 0; i < count; i++)
            gap_record(31, i+1, route[i][2], leg ? route[i][0] : route[i][0]/4, leg ? route[i][1] : 0);
        arm_exit(1);
    }
    start_play();
    CHECK(strstr(slurp("radio-arm"), " dec=n1 "), "winner missing before route replay");
    for (unsigned i = 0; i < count; i++) {
        unsigned j = (14 + i) % count, h = route[j][1], n = route[j][0]/4;
        gap_record(51, i+1, route[j][2], n < h ? h : n, h);
        CHECK(!dropped("n1"), "record-15 replay retired a healthy winner at row %u", i+1);
    }
    cases++;
    puts("ok record-15 route retains the winner through equal full-drive long-gap rates");
}

/* Withhold the last 40 seconds on both sides, then replay them to completion.
 * One omitted burst flips the pass, its mirror flips the loss. */
static void delayed_trip(int false_loss, int complete)
{
    wipe();
    pending_challenger();
    for (int leg = 0; leg < 2; leg++) {
        start_play();
        int burst = leg == false_loss;
        for (unsigned m = 1; m <= 45; m++)
            gap_record(31, m, 60000, burst ? 8 : 12, m == 9);
        arm_checkpoint();
        arm_gap_preview(31, 45, burst ? 370 : 0, burst ? 5 : 0);
        if (complete) {
            gap_record(31, 46, 40000, burst ? 370 : 0, burst ? 5 : 0);
            arm_exit(1);
        } else {
            cut_after_name = "radio-arm";
            int fd = sample_result();
            CHECK(!arm_work_take(&fd), "withheld worker result");
            cut_after_name = NULL;
            g_dead = 0;
        }
    }
    start_play();
    int veto = complete != false_loss;
    char *row = strstr(slurp("radio-arm"), "radio_verdict ");
    CHECK(row && strstr(row, veto ? "result=inconclusive next=-" : "result=pass next=n1") &&
          strstr(row, complete ? "legs=co" : "legs=CO"), "unexpected fault receipt: %s", row);
    CHECK(!dropped("n1"), "retirement disagreed with final receipt");
    if (!complete && !false_loss) {
        for (unsigned drive = 0; drive < 3; drive++) {
            for (unsigned m = 1; m <= 45; m++) gap_record(51, m, 60000, 15, 0);
            arm_exit(1);
            start_play();
            CHECK(!dropped("n1"), "short gaps below the guard floor retired the winner");
        }
        for (unsigned m = 1; m <= 45; m++) gap_record(51, m, 60000, 8, m > 37);
        CHECK(strstr(slurp("radio-arm-retired"), "arm=n1 why=gaps"), "eight long gaps left the false pass in force");
    }
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(dropped("n1") == (!false_loss && !complete), "retirement lost across reboot");
    cases++;
    printf("ok storage fault false_%s complete=%d, final receipt and retirement across reboot\n",
           false_loss ? "loss" : "pass", complete);
}

static void winner_long_gaps(void)
{
    wipe();
    pending_challenger();
    RUNS(boot(0, 45, 8, 0), "n1");
    RUNS(boot(0, 45, 12, 1), "old");
    selector();
    arm_boot(boot_id(++g_boots));
    arm_start();
    arm_ready();
    arm_transport(1);
    /* Below the short-gap guard floor throughout. OLD's verdict measured
     * one long gap per minute, so eight over 45 min is healthy here. */
    for (unsigned m = 1; m <= 45; m++) gap_record(51, m, 60000, 8, m % 5 == 0 && m < 45);
    CHECK(!dropped("n1"), "healthy winner retired");

    wipe();
    pending_challenger();
    for (int side = 1; side >= 0; side--) {
        selector();
        arm_boot(boot_id(++g_boots));
        arm_start();
        arm_ready();
        arm_transport(1);
        for (unsigned m = 1; m <= 45; m++) gap_record(51, m, 60000, side ? 8 : 12, m == 9);
        arm_exit(1);
    }
    selector();
    arm_boot(boot_id(++g_boots));
    CHECK(strstr(slurp("radio-arm"), " dec=n1 "), "missing selected challenger");
    arm_start();
    arm_ready();
    arm_transport(1);
    for (unsigned m = 1; m <= 45; m++) {
        gap_record(51, m, 60000, 8, m <= 8);
        CHECK(m == 45 || !dropped("n1"), "rate retirement at %u/45 minutes", m);
    }
    CHECK(dropped("n1"), "eight long gaps on the selected challenger left it in force");
    cases++;
    puts("ok selected challenger retires on long gaps relative to its verified OLD sample");
}

static void failed_retirement_writes(void)
{
    into_boot("arm=n1 ");
    g_fail_retirement = 2;
    arm_stall(6000);
    CHECK(!g_fail_retirement, "the two independent failures were not injected");
    for (unsigned i = 0; i < 3; i++) {
        selector();
        mark();
        arm_boot(boot_id(++g_boots));
        arm_start();
        arm_ready();
        CHECK(!row_since("arm=n1 "), "two write failures re-armed N1: %s", rows());
    }
    cases++;
    puts("ok a double write failure cannot re-arm a retired challenger");
}

static struct arm_stat st(long long p, long long g2, long long g1, long long s)
{
    struct arm_stat x = {1, p, g2, g1, s};
    return x;
}
static void wide_receipt(void)
{
    wipe();
    boot(0, 1, 10, 0);
    struct arm_trial t;
    CHECK(!arm_parse(slurp("radio-arm"), &t), "initial record");
    t.totals.link[0] = (struct arm_link){10, 300};
    t.totals.link[1] = (struct arm_link){10, 50};
    for (unsigned i = 0; i < 2; i++) {
        struct arm_stat all = {UINT32_MAX, INT64_MAX, INT64_MAX, INT64_MAX, INT64_MAX};
        t.totals.s[i] = all;
        t.totals.claim[i] = (struct arm_stat){UINT32_MAX/2, INT64_MAX/2, INT64_MAX/2, INT64_MAX/2, INT64_MAX/2};
        t.totals.chip_max[i] = INT64_MAX;
    }
    char text[4096];
    arm_format(&t, text, sizeof text);
    put("radio-arm", text);
    selector();
    arm_boot(boot_id(++g_boots));
    const char *r = strstr(slurp("radio-arm"), "radio_verdict ");
    CHECK(r && (strstr(r, " cx=") || strstr(r, " cz=")) && strstr(r, " final=1\n") && strcspn(r, "\n") + 1 <= 383,
          "full-width counters lost their final receipt");
    CHECK(!arm_parse(slurp("radio-arm"), &t), "could not read wide receipt");
    struct arm_receipt *receipt = &t.final[0];
    receipt->result = ARM_IDENTITY;
    receipt->ident = IDENT_CLAIM;
    receipt->next = 1;
    for (unsigned i = 0; i < 2; i++)
        receipt->inputs[i] = receipt->claim[i] = (struct arm_stat){UINT32_MAX, INT64_MAX, INT64_MAX, INT64_MAX, INT64_MAX};
    arm_format(&t, text, sizeof text);
    r = strstr(text, "radio_verdict ");
    CHECK(r && strcspn(r, "\n") + 1 <= 383 && !arm_parse(text, &t),
          "full-width inconclusive receipt exceeds 383 bytes");
    const char *wide = getenv("WAA_WIDE_EXPORT");
    if (wide) put(wide, text);
    puts("ok full-width counters fit and survive a checkpoint");
    cases++;
}
static void decision(void)
{
    const long long M = 60000;
    struct { const char *what; struct arm_stat a, b; const char *want; } c[] = {
        {"November 24 intervals", st(1019917, 226, 0, 0), st(1319385, 353, 0, 0), "a"},
        {"one fewer gap", st(1019917, 226, 0, 0), st(1319385, 352, 0, 0), "b"},
        {"one ms above equality", st(600001, 100, 0, 0), st(600000, 122, 0, 0), "a"},
        {"one ms below equality", st(600000, 100, 0, 0), st(600001, 122, 0, 0), "b"},
        {"large exact boundary", st(INT64_MAX, 5000000000000000000LL, 0, 0),
                                 st(INT64_MAX, 6000000000000000002LL, 0, 0), "b"},
        {"large boundary plus one", st(INT64_MAX, 5000000000000000000LL, 0, 0),
                                    st(INT64_MAX, 6000000000000000003LL, 0, 0), "a"},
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
    CHECK(arm_plan(&t, &d) == SIDE_OLD, "fresh comparison did not request OLD");
    t.last = SIDE_CHAL;
    CHECK(arm_plan(&t, &d) == SIDE_OLD, "after the challenger: not OLD");
    t.totals.s[SIDE_OLD] = st(12 * M, 0, 0, 0);
    CHECK(arm_plan(&t, &d) == SIDE_CHAL, "OLD has 10: not the challenger");
    t.totals.link[0] = (struct arm_link){12, 288};
    t.totals.link[1] = (struct arm_link){12, 72};
    t.totals.s[SIDE_CHAL] = st(12 * M, 0, 0, 0);
    CHECK(arm_plan(&t, &d) == SIDE_CHAL && t.dec == 0, "not decided the first");
    memset(&t, 0, sizeof t);
    t.dec = -1, t.last = SIDE_OLD, t.totals.s[SIDE_OLD] = st(5 * M, 0, 0, 0), t.totals.s[SIDE_CHAL] = st(12 * M, 0, 0, 0);
    CHECK(arm_plan(&t, &d) == SIDE_OLD, "challenger has 10, OLD not: not OLD");
    t.totals.link[0] = (struct arm_link){12, 72};
    t.totals.link[1] = (struct arm_link){12, 360};
    t.totals.s[SIDE_OLD] = st(12 * M, 10, 0, 0), t.totals.s[SIDE_CHAL] = st(12 * M, 900, 0, 0);
    CHECK(arm_plan(&t, &d) == SIDE_CHAL && t.c == 1 && (d & 1u) && t.totals.s[SIDE_CHAL].play == 0 &&
              t.dec == -1, "a lost first challenger does not give way to the second");
    d = (1u << arm_count) - 1;
    CHECK(arm_plan(&t, &d) == SIDE_OLD && t.dec == (int)arm_count, "exhausted list not OLD for good");
    cases++;
    printf("ok the decision: %u cases of the rule, 7 of the plan\n", (unsigned)(sizeof c / sizeof *c));
}

/* A model ignition finishes with one durable record and an optional request
 * for the next one. Only the model knows what the simulated selector loaded
 * and whether the AP really kept the proposed parts. */
static uint32_t random_state, model_seed;
static unsigned model_step;

static unsigned choose(unsigned n)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state % n;
}

static void model_expect(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "MODEL FAIL seed=%u step=%u: %s\n", model_seed, model_step, what);
        fprintf(stderr, "radio-arm: %s", slurp("radio-arm"));
        fprintf(stderr, "want: %s", slurp(want_path));
        fprintf(stderr, "radio-arm-retired: %s", slurp("radio-arm-retired"));
        fprintf(stderr, "selector: %s", slurp(pick_path));
        exit(1);
    }
}

static struct arm_trial model_saved(void)
{
    struct arm_trial saved = {0};
    const char *text = slurp("radio-arm");
    if (*text)
        model_expect(!arm_parse(text, &saved), "record is unparseable");
    return saved;
}

static unsigned model_drops(void)
{
    struct arm_trial saved = model_saved();
    unsigned mask = saved.dropped;
    int request_absent = !*slurp(want_path);
    for (unsigned i = 0; i < arm_count; i++) {
        /* A final loss or limit is durable before want and the retirement file.
         * The next boot applies it even if INSTALL cleared want in between. */
        if (saved.final[i].result && saved.final[i].next != i) mask |= 1u << i;
        char needle[24];
        snprintf(needle, sizeof needle, "arm=%s why=", arm_list[i].name);
        if (dropped(arm_list[i].name) || strstr(slurp(want_path), needle) ||
            (request_absent && strstr(slurp(".radio-arm-retired.new"), needle)))
            mask |= 1u << i;
    }
    return mask;
}

static void model_report(const char *fw, const char *why, const char *id)
{
    char row[160];
    snprintf(row, sizeof row, "radio_pick driver=diag reason=armed out=1 fw=%s fwwhy=%s%s%s\n",
             fw, why, id ? " boot=" : "", id ? id : "");
    put(pick_path, row);
}

static const char *model_firmware(unsigned pos)
{
    return arm_list[pos].parts & PART_PSI ? "psi" : arm_list[pos].parts & PART_TIM ? "tim" : "stock";
}

static void model_request(const struct arm_trial *saved, unsigned retired, const char *fw)
{
    const char *want = slurp(want_path);
    unsigned gen, pos;
    char image[8];
    model_expect(sscanf(want, "fw=%7s gen=%u seq=%u", image, &gen, &pos) == 3, "request is unparseable");
    unsigned next = saved->c;
    const struct arm_stat *old = &saved->totals.s[SIDE_OLD], *chal = &saved->totals.s[SIDE_CHAL];
    int old_full = old->play >= 600000, chal_full = chal->play >= 600000;
    int old_turn = 0;
    if (saved->dec == (int)arm_count || !fw || !strcmp(fw, "unknown"))
        next = arm_count;
    else if (retired & (1u << next)) {
        while (next < arm_count && (retired & (1u << next)))
            next++;
    } else if (saved->dec < 0) {
        if (saved->verdict && saved->next != ARM_CONTINUE) {
            next = saved->next;
        } else {
            unsigned last = saved->ready ? saved->side : saved->last;
            old_turn = old_full == chal_full ? (last == SIDE_CHAL || (last == SIDE_NONE && saved->ask == SIDE_OLD)) : chal_full;
        }
    }
    const char *expected = old_turn || next >= arm_count ? "stock" : model_firmware(next);
    model_expect(!strcmp(image, expected) && (!strcmp(image, "stock") || pos == next),
                 "flash request disagrees with the next eligible side");
}

enum model_word { WORD_STOCK, WORD_EDIT, WORD_UNREADABLE, WORD_WRONG };
enum model_worker { WORKER_READY, WORKER_SLOW, WORKER_STUCK };

struct model_chip {
    unsigned word[2], arrival[2];
    unsigned seen;
    uint32_t words[2];
    unsigned failures[2], attempts[2];
    int wrong, legacy, fallback;
    enum model_worker worker;
    unsigned reconnect;
};

/* The two public signatures are documented in PHASE1_KO.md. A worker that
 * stays stuck has no answers. Reconnect reopens the unread selectors. */
static struct model_chip model_chip_start(const char *fw)
{
    struct model_chip chip = {
        .worker = choose(3), .reconnect = choose(4) ? 1 + choose(3) : UINT32_MAX, .legacy = choose(5) == 0,
    };
    for (unsigned i = 0; i < 2; i++) {
        unsigned correct = fw && !strcmp(fw, i ? "tim" : "psi") ? WORD_EDIT : WORD_STOCK;
        chip.word[i] = choose(3) ? correct : choose(4);
        chip.failures[i] = choose(4); /* zero, transient, or all three reads fail */
        chip.arrival[i] = choose(3);  /* delay before the first attempt */
    }
    if (fw && !strcmp(fw, "psi") && !choose(4)) {
        chip.legacy = 0;
        chip.worker = WORKER_READY;
        chip.word[0] = WORD_UNREADABLE;
        chip.word[1] = WORD_STOCK;
        chip.failures[1] = 0;
    }
    return chip;
}

static void model_chip_step(struct model_chip *chip, unsigned step, const char **fw)
{
    if (!*fw || !strcmp(*fw, "unknown"))
        return;
    if (step == chip->reconnect) {
        arm_session_end("session-stopped", 0, 1);
        arm_finish_sample();
        arm_transport(1);
        chip->worker = WORKER_READY;
    }
    if (chip->legacy && step == chip->reconnect && (model_seed & 1))
        chip->legacy = 0; /* a later session can discover the diagnostic node */
    for (unsigned i = 0; i < 2; i++) {
        if ((chip->seen & (1u << i)) || chip->legacy || chip->worker == WORKER_STUCK ||
            step < chip->arrival[i] + (chip->worker == WORKER_SLOW) || chip->attempts[i] == 3)
            continue;
        if (++chip->attempts[i] <= chip->failures[i] || chip->word[i] == WORD_UNREADABLE)
            continue;
        static const uint32_t chip_words[2][4] = {
            {0x80caf080u, 0xb8caf000u, 0, 1}, {0xd0582801u, 0x800ea909u, 0, 1},
        };
        chip->seen |= 1u << i;
        chip->words[i] = chip_words[i][chip->word[i]];
        unsigned correct = !strcmp(*fw, i ? "tim" : "psi") ? WORD_EDIT : WORD_STOCK;
        chip->wrong |= chip->word[i] != correct;
    }
    enum fwr_image claim = !strcmp(*fw, "psi") ? PICK_PSI : !strcmp(*fw, "tim") ? PICK_TIM : PICK_STOCK;
    enum fwr_image_status verdict = fwr_image_check(claim, chip->seen, chip->words);
    model_expect(verdict == (chip->wrong ? IMAGE_MISMATCH : chip->seen == 3 ? IMAGE_VERIFIED : IMAGE_PENDING),
                 "chip word verdict disagreed with the hardware model");
    chip->fallback = !chip->wrong && chip->seen != 3 &&
                     ((chip->seen & 1) || chip->attempts[0] == 3) &&
                     ((chip->seen & 2) || chip->attempts[1] == 3);
    g_claim = chip->legacy || chip->fallback;
    g_readback_pending = !g_claim && verdict != IMAGE_VERIFIED;
    if (verdict == IMAGE_MISMATCH) {
        arm_firmware_mismatch();
        *fw = "unknown";
    }
}

/* Stages 0 and 1 are before the startup deadline. Stage 2 is past it.
 * Markers at stage 3 never arrive. Wi-Fi completion can precede a late row. */
static int model_startup(const char *id, const char *request, const char *why, const char **fw)
{
    const char *blm = getenv("WAA_BLM_BOOT"), *wifi = getenv("WAA_WIFI_READY");
    unsigned report_at = *fw ? choose(3) : 3;
    unsigned blm_at = choose(4), wifi_at = choose(4);
    int untagged = choose(2);
    unlink(blm);
    unlink(wifi);
    unlink(pick_path);
    for (unsigned stage = 0; stage < 2; stage++) {
        if (stage == blm_at)
            put(blm, "");
        if (stage == wifi_at)
            put(wifi, "");
        if (stage == report_at)
            model_report(*fw, why, untagged ? NULL : id);
        if (stage == report_at || stage == wifi_at) {
            if (report_at > stage)
                *fw = NULL;
            model_expect(arm_boot_available(id), "selector or stock Wi-Fi completion did not release startup");
            return 1;
        }
        arm_boot(id);
        model_expect(arm_boot_pending(), "BLM alone released startup");
        model_expect(!strcmp(slurp(want_path), request), "startup rewrote the selector's unconsumed request");
    }
    return 0;
}

static void model_run(unsigned seed)
{
    model_seed = seed;
    random_state = seed == UINT32_MAX ? 1u : seed + 1u;
    model_expect(!truncate("daemon.log", 0) || errno == ENOENT, "cannot clear the model journal");
    unsigned retired = 0, unavailable = 0, playing_boots[ARM_MAX] = {0};
    int permanent_old = 0;
    wipe();
    for (model_step = 0; model_step < 28; model_step++) {
        g_clock += 3600000;
        g_dead = g_cut_at = g_readback_pending = g_claim = 0;
        unsigned lifecycle = choose(16);
        if (model_step && lifecycle == 0) {
            wipe(); /* committed REMOVE, then a fresh INSTALL */
            model_expect(!*slurp("radio-arm") && !*slurp("radio-arm-retired") && !*slurp(want_path),
                         "REMOVE retained trial state");
            retired = unavailable = 0;
            memset(playing_boots, 0, sizeof playing_boots);
            permanent_old = 0;
        } else if (lifecycle == 1) {
            /* INSTALL clears want. The durable controller decision survives. */
            struct arm_trial before = model_saved();
            unlink(want_path);
            model_expect(model_saved().dec == before.dec, "update discarded decision");
        }
        unsigned disk_retired = model_drops();
        model_expect((retired & disk_retired) == retired, "a durable retirement disappeared after a cut");
        retired = disk_retired;
        const char *id = boot_id(++g_boots);
        char request[640], asked[8] = "stock";
        snprintf(request, sizeof request, "%s", slurp(want_path));
        if (*request && (!strchr(request, '\n') || !strchr(request, '\n')[1]))
            sscanf(request, "fw=%7s", asked);
        if (strchr(request, '\n') && strchr(request, '\n')[1])
            strcpy(asked, "stock"); /* the strict selector refuses the stock transaction */
        unsigned result = choose(12);
        unsigned image = !strcmp(asked, "psi") ? PART_PSI : !strcmp(asked, "tim") ? PART_TIM : 0;
        if (result == 7)
            unavailable |= image;
        const char *fw = result < 6 ? (unavailable & image ? "stock" : asked) : result <= 7 ? "stock" :
                         result == 8 ? "unknown" : result == 9 ? "psi" : result == 10 ? "tim" : NULL;
        const char *why = result == 6 ? "image-refused" : unavailable & image ? "failed-once" : "-";
        int completed = model_startup(id, request, why, &fw);
        if (choose(4) == 0) {
            g_cut_at = g_renames + 1 + (int)choose(8);
            g_cut_after = (int)choose(2);
        }
        if (completed) {
            arm_boot(id);
        } else {
            fw = NULL;
            arm_boot_timeout(id);
            model_expect(!arm_boot_pending(), "startup deadline left the trial waiting");
        }
        model_saved();
        if (g_dead)
            continue;
        if (arm_start_needs_save() && choose(5) == 0) {
            unsigned withdraw = choose(4); /* before, during, after prepare, or after launch */
            if (!withdraw) {
                model_expect(!model_saved().pend, "withdrawal before prepare charged the challenger");
                continue;
            }
            int result_pipe[2];
            model_expect(!pipe(result_pipe), "cannot open launch checkpoint pipe");
            int sent = arm_work_send(id, result_pipe[1], ARM_START);
            close(result_pipe[1]);
            model_expect(!sent && !arm_work_take(&result_pipe[0]), "cannot collect launch checkpoint");
            if (g_dead)
                continue;
            if (withdraw < 3) {
                model_expect(!arm_cancel_start() || g_dead, "cannot cancel withdrawn launch");
                if (!g_dead)
                    model_expect(!model_saved().pend, "withdrawal after prepare charged the challenger");
                continue;
            }
            arm_start();
            model_expect(model_saved().pend, "withdrawal after launch erased the real attempt");
            continue;
        }
        mark();
        const char *word = arm_start();
        unsigned ran = arm_count;
        for (unsigned i = 0; i < arm_count; i++) {
            char name[24];
            snprintf(name, sizeof name, "radio_arm arm=%s ", arm_list[i].name);
            if (row_since(name))
                ran = i;
        }
        model_expect(ran == arm_count || !(retired & (1u << ran)), "a dropped challenger ran again");
        if (permanent_old)
            model_expect(ran == arm_count && !strcmp(word, "a"), "exhaustion was reversible");
        if (g_dead)
            continue;
        unsigned ap = choose(8);
        if (ap == 0)
            continue; /* cut before AP ready */
        if (ap == 1 || ap == 2)
            arm_ap_row("radio_arm applied=a why=recovery");
        if (ap == 2)
            continue; /* stock-owner yield or recovery before ready */
        struct model_chip chip = model_chip_start(fw);
        g_readback_pending = fw && strcmp(fw, "unknown");
        struct arm_trial boot_base = model_saved();
        arm_ready();
        if (g_dead)
            continue;
        int ap_only = boot_base.c < arm_count && arm_list[boot_base.c].parts == PART_U && fw && !strcmp(fw, "stock");
        model_expect(!g_readback_pending || ap_only || !model_saved().ready, "unresolved image counted as an eligible boot");
        if (choose(4) == 0) {
            arm_boot(id);
            arm_start();
            arm_ready();
        }
        if (g_dead)
            continue;
        arm_transport(1);
        model_chip_step(&chip, 0, &fw);
        struct arm_trial before = model_saved();
        unsigned session = choose(7);
        int counted_boot = 0;
        if (session == 0) {
            arm_playback_request();
            arm_checkpoint();
        } else if (session == 1) {
            arm_stall(2500);
            arm_checkpoint();
            struct arm_trial after = model_saved();
            if (after.c == before.c && after.totals.s[SIDE_CHAL].smax > before.totals.s[SIDE_CHAL].smax)
                model_expect(!chip.wrong && (ap_only || chip.legacy || chip.fallback || chip.seen == 3), "unresolved image scored a stall");
            arm_stall(6000);
        } else if (session > 2) {
            unsigned minutes = 1 + choose(12), rate = choose(140);
            for (unsigned i = 0; i < minutes && !g_dead; i++) {
                before = model_saved(); /* check this interval, including transitions out of legacy */
                g_clock += 60000;
                if (i)
                    model_chip_step(&chip, i, &fw);
                gap_record(1 + (int)g_boots, i + 1, 60000, rate, rate / 30);
                arm_checkpoint();
                struct arm_trial after = model_saved();
                if (chip.wrong && !g_dead)
                    for (unsigned side = 0; side < 2; side++) {
                        const struct arm_stat *base = &boot_base.totals.s[side], *now = &after.totals.s[side];
                        model_expect(now->play == base->play && now->g200 == base->g200 &&
                                     now->g1000 == base->g1000 && now->smax == base->smax,
                                     "refuted boot retained trial credit");
                    }
                if (after.c == before.c && after.totals.s[SIDE_CHAL].play > before.totals.s[SIDE_CHAL].play) {
                    model_expect(ran < arm_count && ap > 2 && fw && !strcmp(fw, model_firmware(ran)),
                                 "credited time to a challenger that was not in force");
                    model_expect(!chip.wrong && (ap_only || chip.legacy || chip.fallback || chip.seen == 3),
                                 "unresolved image scored playing time");
                    if (!counted_boot && after.ask == SIDE_CHAL) {
                        model_expect(++playing_boots[ran] <= 10, "an eligible challenger exceeded ten playing boots");
                        counted_boot = 1;
                    }
                }
                if (after.totals.s[SIDE_OLD].play > before.totals.s[SIDE_OLD].play)
                    model_expect(fw && !strcmp(fw, "stock") && (ran == arm_count || ap == 1),
                                 "credited time to OLD with other settings in force");
                /* Each eligible boot here supplies at least a minute once;
                   ten such boots suffice for the challenger sample. */
                if (!g_dead && after.dec < 0 && after.c < arm_count && !(model_drops() & (1u << after.c)) &&
                    after.totals.s[SIDE_CHAL].play >= 600000 && after.totals.s[SIDE_OLD].play < 600000 &&
                    after.next == ARM_CONTINUE)
                    model_expect(!strcmp(want_fw(), "stock"), "full challenger sample failed to yield to OLD");
            }
        }
        if (!g_dead && choose(2))
            arm_session_end("session-stopped", 0, 1);
        if (!g_dead)
            arm_checkpoint();
        struct arm_trial saved = model_saved();
        unsigned post = model_drops();
        model_expect((retired & post) == retired, "a durable retirement disappeared");
        retired = post;
        permanent_old |= saved.dec == (int)arm_count;
        const char *want = slurp(want_path);
        if (permanent_old && !g_dead)
            model_expect(!strncmp(want, "fw=stock ", 9), "exhaustion requested a non-stock image");
        if (!g_dead && *saved.boot)
            model_request(&saved, retired, fw);
        unsigned gen, pos;
        char next[8];
        if (!g_dead && sscanf(want, "fw=%7s gen=%u seq=%u", next, &gen, &pos) == 3 && gen && strcmp(next, "stock"))
            model_expect(pos < arm_count && !(retired & (1u << pos)), "request named a dropped challenger");
    }
}

/* Each seed also ends a complete two-leg trip at home. Print the independent
 * inputs and the actual journal row for Python's arbitrary-precision oracle. */
/* Keep the files a parked save would see at a different stop or sample on
 * each seed. Python sends the actual bytes through the exporter's field filter. */
static void model_export(void)
{
    const char *dir = getenv("WAA_MODEL_EXPORT");
    if (!dir)
        return;
    char path[640];
    snprintf(path, sizeof path, "%s/%u.arm", dir, model_seed);
    put(path, slurp("radio-arm"));
    snprintf(path, sizeof path, "%s/%u.want", dir, model_seed);
    put(path, slurp(want_path));
}

static void model_trip(void)
{
    wipe();
    g_readback_pending = g_claim = 0;
    unsigned claim = choose(4), saves = 0, cuts = 0;
    unsigned ms[2], gaps[2], second[2], stall[2];
    for (int i = 0; i < 2; i++) {
        ms[i] = 600000 + choose(900000);
        gaps[i] = choose(420);
        second[i] = choose(5);
        stall[i] = choose(2500);
    }
    /* Exercise both sides of the weighted gap boundary almost every trip. */
    gaps[1] = (unsigned)(12ULL * gaps[0] * ms[1] / (10ULL * ms[0])) + choose(5);
    if (model_seed % 8 == 0) gaps[1] /= 3;
    if (model_seed % 8 == 1) gaps[1] += gaps[0] + 50;
    unsigned played[2] = {0}, g2[2] = {0}, g1[2] = {0}, peak[2] = {0};
    for (int i = 0; i < 2; i++) {
        g_claim = (claim >> i) & 1;
        selector();
        arm_boot(boot_id(++g_boots));
        arm_start();
        arm_ready();
        arm_transport(1);
        link_minutes(10); /* complete radio minutes before the reconnects */
        unsigned sessions = 2 + choose(3);
        for (unsigned j = 0; j < sessions; j++) {
            arm_transport(1);
            if (!j && choose(2)) {
                unsigned part = ms[i] / 4, part_gaps = gaps[i] / 4;
                printf("MIN %u %d %u %u 0\n", model_seed, i, part, part_gaps);
                gap_record(70, 1, part, part_gaps, 0);
                played[i] += part;
                g2[i] += part_gaps;
                ms[i] -= part;
                gaps[i] -= part_gaps;
                arm_exit(1);
                if (!choose(++saves)) model_export();
                char *row = strstr(slurp("radio-arm"), "radio_verdict ");
                model_expect(row && strstr(row, "result=inconclusive next=-") && strstr(row, " final=0"),
                             "SAVE LOGS before qualification lost the partial leg");
                printf("TRIP %u %u %u %u/%u/%u/%u %u/%u/%u/%u %s", model_seed, claim, cuts,
                       played[0], g2[0], g1[0], peak[0], played[1], g2[1], g1[1], peak[1], row);
                arm_boot(g_boot);
                arm_start();
                arm_transport(1);
            }
            unsigned p = j ? 1 + choose(120000) : ms[i];
            unsigned n = j ? choose(20) : gaps[i];
            unsigned n1 = j ? choose(3) : second[i];
            if (n1 > n) n1 = n;
            unsigned st = j ? choose(2500) : stall[i];
            played[i] += p;
            g2[i] += n;
            g1[i] += n1;
            if (st > peak[i]) peak[i] = st;
            printf("MIN %u %d %u %u %u\n", model_seed, i, p, n, n1);
            gap_record(42 + j, 1, p, n, n1);
            arm_stall(st);
            int stop = choose(2), save_now = choose(2);
            if (save_now) cuts &= ~(1u << i);
            else cuts |= 1u << i;
            if (stop) {
                arm_session_end("session-stopped", 0, 1);
                arm_finish_sample(); /* production end reread */
            }
            arm_checkpoint();
            if (save_now)
                arm_exit(1); /* SAVE LOGS can also stop an active projection */
            if (!choose(++saves)) model_export();
            if (i == SIDE_CHAL) {
                char *row = strstr(slurp("radio-arm"), "radio_verdict ");
                model_expect(row && strstr(row, " final=0") && !strstr(row + 1, "radio_verdict "),
                             "SAVE LOGS expected one provisional receipt");
                printf("TRIP %u %u %u %u/%u/%u/%u %u/%u/%u/%u %s", model_seed, claim, cuts,
                       played[0], g2[0], g1[0], peak[0], played[1], g2[1], g1[1], peak[1], row);
            }
            if (save_now && j + 1 < sessions) {
                arm_boot(g_boot); /* same-ignition relaunch after export */
                arm_start();
            }
        }
    }
    selector();
    arm_boot(boot_id(++g_boots));
    if (!choose(++saves)) model_export();
    struct arm_trial decided = model_saved();
    printf("DEC %u %d %u\n", model_seed, decided.dec, decided.c);
    char *v = strstr(slurp("radio-arm"), "radio_verdict ");
    model_expect(v && !strstr(v + 1, "radio_verdict "),
                 "expected exactly one final receipt for the complete ignition");
    printf("TRIP %u %u %u %u/%u/%u/%u %u/%u/%u/%u %s", model_seed, claim, cuts,
           played[0], g2[0], g1[0], peak[0], played[1], g2[1], g1[1], peak[1], v);

}

/* Real minute buckets across up to eight ignitions. Python accumulates
 * these generated inputs independently, including each boot's own ceiling. */
enum protocol { MIXED, CLEAR_WIN, CLEAR_LOSS, MARGINAL };
static void model_series(enum protocol protocol)
{
    wipe();
    if (protocol == CLEAR_LOSS) challenger_fr = 40;
    for (unsigned leg = 0; leg < 8; leg++) {
        selector();
        g_claim = protocol == MIXED && choose(4) == 0;
        arm_boot(boot_id(++g_boots));
        unsigned side = strcmp(arm_start(), "a") != 0;
        arm_ready();
        arm_transport(1);
        unsigned cut = protocol == MIXED ? choose(2) : 1;
        unsigned peak = choose(protocol == MIXED ? 2500 : 2000);
        unsigned minutes = 10 + choose(5), spike = choose(minutes), reconnect = 1 + choose(minutes - 1);
        int live = protocol != MIXED || (model_seed + leg) % 3;
        printf("LEG %u %u %u %u %d %u %u %d", model_seed, protocol, leg, side, g_claim, cut, peak, !!live);
        for (unsigned i = 0; i < minutes; i++) {
            unsigned n, h;
            if (protocol == MIXED) {
                n = i == spike ? 40 + choose(50) : choose(29);
                h = n ? choose(3) : 0;
                if (h > n) h = n;
            } else if (protocol == MARGINAL) {
                n = (side ? 30 : 25) + choose(3) - 1;
                h = side ? 6 : 5;
            } else {
                int quieter = side == (protocol == CLEAR_WIN ? SIDE_CHAL : SIDE_OLD);
                /* Keep comparison replays below the independently tested two-minute guard. */
                n = (quieter ? 8 : 27) + choose(4);
                h = (quieter ? 1 : 5) + choose(2);
            }
            if (i == reconnect) {
                arm_session_end("session-stopped", 0, 1);
                arm_transport(1);
            }
            printf(" %u/%u", n, h);
            int pid = i < reconnect ? 76 : 77;
            unsigned record = i < reconnect ? i+1 : i-reconnect+1;
            link_minutes(1);
            arm_gaps(pid, record, 60000, n, h);
            if (live) arm_gap_preview(pid, record, 0, 0);
        }
        arm_stall(peak);
        arm_checkpoint();
        if (!cut) arm_exit(1);
        char *row = strstr(slurp("radio-arm"), "radio_verdict ");
        model_expect(row != NULL, "multi-leg checkpoint lacks a verdict");
        printf(" %s", row);
        if (!strstr(row, " next=- ")) {
            selector();
            arm_boot(boot_id(++g_boots));
            row = strstr(slurp("radio-arm"), "radio_verdict ");
            model_expect(row && strstr(row, " final=1"), "multi-leg limit or decision lost on ignition");
            break;
        }
    }
    g_claim = 0;
}

/* Replay the same final 40 seconds at four durability boundaries. Only the preview at the last
 * worker snapshot survives the cut; a completed trip also has the minute.
 * Each lane closes at most one 1 s gap or five 200 ms gaps per second. */
static void model_pair(void)
{
    g_readback_pending = g_claim = 0;
    unsigned short_gap[2][41] = {{0}}, long_gap[2][41] = {{0}};
    unsigned lag[2] = {choose(6), choose(6)};
    unsigned profile = model_seed % 4;
    unsigned minutes = profile == 1 || profile == 2 ? 12 : 45;
    unsigned stall = profile == 3 ? 2000 + choose(2900) : 1200;
    unsigned old_rate = profile == 2 ? 10 : profile == 1 ? 25 : 12;
    unsigned chal_rate = profile == 2 ? 25 : profile == 1 ? 10 : 8;
    for (unsigned side = 0; side < 2; side++) {
        unsigned burst = choose(40), length = 1 + choose(40 - burst);
        int packed = model_seed % 8 < 4 && ((profile == 1 && side) || (profile == 2 && !side));
        if (packed) {
            burst = choose(8);
            length = 40 - burst;
        }
        for (unsigned sec = 1; sec <= 40; sec++) {
            short_gap[side][sec] = short_gap[side][sec-1];
            long_gap[side][sec] = long_gap[side][sec-1];
            if (sec <= burst || sec > burst+length) continue;
            for (unsigned lane = 0; lane < 2; lane++) {
                unsigned long_event = packed ? (model_seed / 8) % 2 : choose(3) == 0;
                long_gap[side][sec] += long_event;
                short_gap[side][sec] += long_event ? 1 : packed ? 5 : choose(6);
            }
        }
    }
    for (unsigned replay = 0; replay < 4; replay++) {
        wipe();
        if (profile == 2) challenger_fr = 40;
        for (int side = 0; side < 2; side++) {
            selector();
            arm_boot(boot_id(++g_boots));
            arm_start();
            arm_ready();
            arm_transport(1);
            unsigned rate = side ? chal_rate : old_rate;
            for (unsigned m = 1; m <= minutes; m++)
                gap_record(31, m, 60000, rate, profile == 1 || profile == 2 ? rate/5 : m == 9);
            arm_stall(side ? 1200 : 1500);
            arm_checkpoint();
            /* Third run: no new radio-arm rename reaches flash during the
             * final 40 seconds, even though the coordinator keeps scoring. */
            unsigned last = replay == 2 ? 40 : 40 - lag[side];
            if (replay == 0) {
                /* Timely checkpoints within the measured envelope. The fourth
                 * replay retains the original lag even during packed bursts. */
                unsigned h = minutes == 12 ? rate/5 : 1;
                while (short_gap[side][40]-short_gap[side][last] > 1 + (rate+11)/12 ||
                       long_gap[side][40]-long_gap[side][last] > 1 + (h+11)/12)
                    last++;
            }
            arm_gap_preview(31, minutes, short_gap[side][last], long_gap[side][last]);
            if (side) arm_stall(stall);
            if (arm_sample_due()) {
                if (replay == 2) cut_after_name = "radio-arm";
                int fd = sample_result();
                model_expect(!arm_work_take(&fd), "paired sample result");
                cut_after_name = NULL;
                g_dead = 0;
            }
            if (replay == 1) {
                gap_record(31, minutes+1, 40000, short_gap[side][40], long_gap[side][40]);
                arm_exit(1);
            }
        }
        selector();
        arm_boot(boot_id(++g_boots));
        char *row = strstr(slurp("radio-arm"), "radio_verdict ");
        model_expect(row != NULL, "paired trip missing receipt");
        printf("PAIR %u %u %u %s", model_seed, replay, stall, row);
    }
}

#ifndef ARM_WITH_PSI
/* The list without the psi challengers (N3 first): one line of arm.c's table less, nothing else changes */
static void n3_list(void)
{
    CHECK(arm_count == 2 && !strcmp(arm_list[0].name, "n3"), "default list does not start at N3");
    wipe();
    RUNS(boot(0, 12, 20, 1), "old");
    CHECK(row_since("arm=old pos=1 side=old reason=trial fw=stock ch=6") && !strcmp(arm_word(), "a") &&
          strstr(slurp("radio-arm"), "ask=o side=o last=x") && strstr(slurp("radio-arm"), "ub=0 na=0"),
          "first ignition did not request and score OLD");
    CHECK(!strcmp(slurp(want_path), "fw=tim gen=3 seq=0\n"), "wrong selector request after OLD");
    RUNS(boot(0, 12, 10, 0), "n3");
    CHECK(row_since("radio_arm arm=n3 pos=1 side=chal reason=trial fw=tim ch=6"), "N3's row:\n%s", rows());
    RUNS(boot(0, 1, 10, 0), "n3");
    CHECK(row_since("reason=decided") && row_since("decided=n3"), "rows:\n%s", rows());
    /* Only an eligible OLD advances the fresh trial. Two unfinished OLD starts
     * do not use N3's launch guard. A stale image also cannot replace OLD. */
    wipe();
    put(want_path, "fw=tim gen=3 seq=0\n");
    RUNS(boot(0, 1, 3, 0), "none");
    CHECK(!strcmp(want_fw(), "stock"), "fresh trial did not return to OLD after stale tim");
    RUNS(boot(1, 0, 0, 0), "old", "old");
    RUNS(boot(0, 1, 3, 0), "old");
    CHECK(!dropped("n3") && strstr(slurp("radio-arm"), "ub=0 na=0"), "OLD consumed the launch guard");
    RUNS(boot(0, 1, 3, 0), "n3");
    /* exhausted: OLD, N3, N4, then OLD for good */
    wipe();
    challenger_fr = 40;
    g_side_rates = 1;
    RUNS(boot(0, 12, 0, 0), "old");
    RUNS(boot(0, 12, 0, 0), "n3");
    RUNS(boot(0, 12, 0, 0), "n4");
    RUNS(boot(0, 12, 0, 0), "old");
    g_side_rates = 0;
    CHECK(row_since("reason=old-for-good") && !strcmp(want_fw(), "stock"), "rows:\n%s", rows());
    /* A stale request from the four-entry list does not prove that the
     * selector refused the current generation and position's image. */
    wipe();
    RUNS(boot(0, 1, 3, 0), "old");
    g_selector_works = 0;
    put(want_path, "fw=tim gen=3 seq=2\n");
    RUNS(boot(0, 1, 3, 0), "old");
    CHECK(strstr(slurp("radio-arm"), " na=0 "), "old list position counted as a refusal");
    g_selector_works = 1;
    wipe();
    RUNS(boot(0, 1, 3, 0), "old");
    g_selector_works = 0;
    put(want_path, "fw=tim gen=2 seq=0\n");
    RUNS(boot(0, 1, 3, 0), "old");
    CHECK(strstr(slurp("radio-arm"), " na=0 "), "old generation counted as a refusal");
    g_selector_works = 1;
    /* tim asked twice and not loaded: N3 unavailable, N4 */
    wipe();
    g_selector_works = 0;
    RUNS(boot(0, 3, 20, 1), "old");
    RUNS(boot(0, 3, 20, 1), "old");
    RUNS(boot(0, 3, 20, 1), "old");
    g_selector_works = 1;
    CHECK(strstr(slurp("radio-arm-retired"), "arm=n3 why=unavailable") && !dropped("n4"), "%s", slurp("radio-arm-retired"));
    RUNS(boot(0, 3, 20, 1), "n4");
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

/* Private replays pass the unchanged two-line capture. The checked-in case uses
 * the v1.6.5 record layout, with synthetic identifiers and measurements. */
static void migration(void)
{
    for (unsigned mode = 0; mode < 5; mode++) {
        wipe();
        if (mode == 2) {
            boot(0, 3, 20, 1); /* a known record accompanied by an obsolete retirement */
        } else {
            struct arm_trial candidate = {.dec = -1, .ask = SIDE_CHAL, .side = SIDE_CHAL, .last = SIDE_NONE,
                                          .rd = 1, .ready = 1, .flushed = 1, .verdict = ARM_MINUTES, .next = ARM_CONTINUE};
            strcpy(candidate.boot, boot_id(++g_boots));
            candidate.totals.s[SIDE_CHAL] = (struct arm_stat){1, 500000, 100, 1, 1900};
            char text[4096];
            arm_format(&candidate, text, sizeof text);
            for (char *name = text; (name = strstr(name, "n3")); name += 2) name[1] = '1';
            put("radio-arm", getenv("WAA_MIGRATION_RECORD") ? slurp(getenv("WAA_MIGRATION_RECORD")) : text);
        }
        if (mode == 1 || mode == 2) put("radio-arm-retired", "gen=3 arm=n1 why=stall\n");
        if (mode == 4) put("radio-arm-retired", "gen=3 arm=n1 why=stall\ngen=3 arm=n3 why=ap-lost\n");
        put(want_path, mode == 3 ? "fw=psi gen=3 seq=0\n" : "fw=stock gen=3 seq=0\n");
        size_t before = strlen(slurp("daemon.log"));
        const char *ran = boot(0, 1, 3, 0);
        const char *log = slurp("daemon.log") + before;
        const char *row = strstr(log, "radio_arm_migration saved=fresh");
        CHECK(row && !strstr(row+1, "radio_arm_migration") && !strstr(log, "radio_arm_invalid"),
              "expected one migration row for mode %u", mode);
        struct arm_trial t;
        CHECK(!arm_parse(slurp("radio-arm"), &t) && t.ask == SIDE_OLD && !t.totals.s[1].boots &&
              !t.totals.s[1].play && !t.na && t.totals.s[0].play == (mode == 3 ? 0 : 60000),
              "obsolete evidence survived migration");
        CHECK(!strcmp(ran, mode == 3 ? "none" : "old"), "obsolete image scored for %s", ran);
        before = strlen(slurp("daemon.log"));
        const char *next = boot(0, 1, 3, 0);
        CHECK(!strcmp(next, mode == 3 ? "old" : mode == 4 ? "n4" : "n3"),
              "next boot ran %s after migration mode %u", next, mode);
        CHECK(!strstr(slurp("daemon.log") + before, "radio_arm_migration"), "migration repeated on next ignition");
    }
    cases++;
    puts("ok migration: obsolete candidate and retirement restart once; psi scores for nobody");
}

/* Rounded synthetic rates span the garage and street minute distributions.
 * Each invocation drives two real controller boots, including the durable choice. */
static void radio_rates(void)
{
    static const unsigned roof[] = {1, 0, 3, 1, 2, 4, 0, 1, 1, 2};
    static const unsigned street[] = {1, 8, 20, 48, 37, 7, 2, 27, 8, 9};
    static const unsigned normal[] = {2, 8, 13, 4, 10, 2, 4, 12, 6, 9};
    static const unsigned busy[] = {19, 6, 14, 21, 8, 3, 16, 7, 9, 17};
    static const unsigned noisy[] = {38, 33, 30, 16, 16, 18, 15, 31, 38, 35};
    static const unsigned old15[] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15};
    static const unsigned chal21[] = {21, 21, 21, 21, 21, 21, 21, 21, 21, 21};
    static const unsigned quiet[] = {0, 2, 0, 1, 0, 1, 2, 1, 3, 0};
    static const unsigned missing[] = {38, 33, 30, 16, 16, 18, 15, 31, 38, UINT32_MAX};
    static const struct {
        const char *name, *result;
        const unsigned *gaps[2], *fr[2];
    } series[] = {
        {"roof to street", "inconclusive", {roof, street}, {normal, busy}},
        {"street to roof", "inconclusive", {street, roof}, {busy, normal}},
        {"outbound loss", "loss", {roof, roof}, {normal, noisy}},
        {"21/min vs OLD 15/min", "inconclusive", {roof, roof}, {old15, chal21}},
        {"outbound recovery", "pass", {roof, roof}, {noisy, normal}},
        {"quiet challenger", "pass", {roof, roof}, {normal, quiet}},
        {"audio veto", "inconclusive", {roof, street}, {noisy, normal}},
        {"missing link minute", "inconclusive", {roof, roof}, {normal, missing}},
    };
    for (unsigned k = 0; k < sizeof series / sizeof *series; k++) {
        wipe();
        for (unsigned side = 0; side < 2; side++) {
            start_play();
            for (unsigned m = 0; m < 10; m++) {
                unsigned fr = series[k].fr[side][m];
                if (fr != UINT32_MAX) score_link(g_clock - 60000, 60000, fr);
                arm_gaps(97, m + 1, 60000, series[k].gaps[side][m], 0);
                arm_gap_preview(97, m + 1, 0, 0);
            }
            arm_exit(1);
        }
        char *rec = slurp("radio-arm"), *row = strstr(rec, "radio_verdict ");
        char want[48];
        snprintf(want, sizeof want, "result=%s ", series[k].result);
        CHECK(row && strstr(row, want), "%s expected %s got %s", series[k].name, want, row ? row : "-");
        printf("ok %s %s", series[k].name, row);
        struct arm_trial saved;
        CHECK(!arm_parse(rec, &saved), "could not read %s snapshot", series[k].name);
        struct arm_link measured[2];
        memcpy(measured, saved.totals.link, sizeof measured);
        for (unsigned side = 0; side < 2; side++) {
            unsigned fr = 0, minutes = 0;
            for (unsigned m = 0; m < 10; m++)
                if (series[k].fr[side][m] != UINT32_MAX) fr += series[k].fr[side][m], minutes++;
            CHECK(measured[side].minutes == minutes && measured[side].fr == fr, "incorrect link evidence");
        }
        if (saved.next != ARM_CONTINUE) {
            start_play();
            CHECK(!arm_parse(slurp("radio-arm"), &saved) && saved.final[0].result &&
                  !memcmp(measured, saved.final[0].link, sizeof measured), "final verdict lost its link inputs");
        }
        cases++;
    }
}

static void previous_score(int selected)
{
    wipe();
    boot(0, 12, 12, 0);
    if (selected) {
        boot(0, 12, 8, 0);
        boot(0, 1, 8, 0);
        CHECK(strstr(slurp("radio-arm"), with_winner(" dec=%s ")), "fixture did not select its winner");
    }
    char text[4096];
    snprintf(text, sizeof text, "%s", slurp("radio-arm"));
    /* The published car checkpoints have six fields in both chipmax tuples.
     * Keep their layout and use the synthetic measurements from the boots above. */
    char *field = strstr(text, " chipmax=");
    char *before = strstr(text, " before=");
    CHECK(field && before && field < before && strcspn(field + 9, " ") > 9,
          "missing six-field score fixture");
    char *marker = strstr(text, " score=1");
    if (marker) memmove(marker, marker + strlen(" score=1"), strlen(marker + strlen(" score=1")) + 1);
    char retired[64];
    snprintf(retired, sizeof retired, "gen=3 arm=%s why=stall\n", arm_list[1].name);
    put("radio-arm-retired", retired);
    put("radio-arm", text);
    put(want_path, "fw=stock gen=3 seq=0\n");
    mark();
    selector();
    arm_boot(boot_id(++g_boots));
    struct arm_trial saved;
    CHECK(!arm_parse(slurp("radio-arm"), &saved), "could not parse migrated checkpoint");
    if (selected) {
        CHECK(!row_since("radio_arm_migration") && saved.dec == 0 && saved.final[0].result == ARM_PASS,
              "finished verdict lost during migration");
    } else {
        CHECK(row_since("radio_arm_migration saved=fresh") && saved.ask == SIDE_OLD &&
              !saved.totals.link[0].minutes && !saved.totals.link[0].fr && !saved.totals.s[0].g200,
              "unmarked six-field checkpoint carried old scores into the comparison");
        mark();
        selector();
        arm_boot(boot_id(++g_boots));
        CHECK(!row_since("radio_arm_migration"), "score migration repeated on the next ignition");
    }
    CHECK(dropped(arm_list[1].name), "migration rearmed a retired challenger");
    CHECK(strstr(slurp("radio-arm"), " score=1 end\n"), "checkpoint omitted its scoring marker");
    printf("ok six-field checkpoint: %s; named retirement preserved\n",
           selected ? "finished verdict retained" : "open trial restarted on OLD once");
    cases++;
}

static void stop_score(int challenger)
{
    wipe();
    if (challenger) boot(0, 1, 2, 0);
    start_play();
    struct arm_trial before, after;
    gap_record(53, 1, 30000, 2, 0);
    arm_stall(450);
    arm_checkpoint();
    CHECK(!arm_parse(slurp("radio-arm"), &before) && before.side == (unsigned)challenger,
          "stop fixture did not reach the intended side");
    char path[640], text[512];
    snprintf(path, sizeof path, "%s/gaps", getenv("WAA_AAC_DIR"));
    unlink(path);
    gap_hook = arm_gaps_at;
    gap_preview_hook = arm_gap_preview_at;
    long long stop = g_clock;
    snprintf(path, sizeof path, "%s/radio-stop", getenv("WAA_AAC_DIR"));
    snprintf(text, sizeof text, "%lld\n", stop);
    put(path, text); /* touch published the cutoff; daemon.stop has not arrived */
    snprintf(path, sizeof path, "%s/gaps", getenv("WAA_AAC_DIR"));
    /* The completed record still goes to agap; its radio prefix contains
     * 600 ms and one short gap before the request. A second record and
     * the open preview contain only activity during the probe. */
    snprintf(text, sizeof text, "gaps=1 pid=53 rseq=3 closed=0 live=2/1\n"
             "2 %lld %lld 2000 2 2 1 100 0 1 0 - score=%lld/600/1/0\n"
             "3 %lld %lld 1400 1 1 1 100 0 1 0 - score=%lld/0/0/0\n",
             stop-600, stop+1400, stop, stop+1400, stop+2800, stop);
    put(path, text);
    g_clock = stop + 3000; /* daemon was busy until after the recorded gaps */
    stream_gap_rows();
    /* Only the full, pre-stop radio interval is usable. No partial counter
     * can attribute the probe's traffic to either side of daemon.stop. */
    score_link(stop - 60000, 60000, 11);
    score_link(stop - 1000, 60000, 505);
    score_link(stop - 55000, 55000, 101);
    score_link(stop - 60000, 60000, -1);
    arm_stall_at(stop + 200, 3000);
    arm_stall_at(stop - 700, 3300);
    arm_exit(1);
    CHECK(!arm_parse(slurp("radio-arm"), &after), "bad stop checkpoint");
    CHECK(after.totals.link[challenger].minutes == before.totals.link[challenger].minutes + 1 &&
          after.totals.link[challenger].fr == before.totals.link[challenger].fr + 11,
          "post-stop, partial or unreadable retransmission count affected the verdict");
    CHECK(after.totals.s[challenger].smax == 700 && !after.totals.s[!challenger].smax,
          "3 s post-stop stall affected %s: peak=%lld", challenger ? "challenger" : "OLD",
          after.totals.s[challenger].smax);
    CHECK(after.totals.s[challenger].play == 30600 && after.totals.s[challenger].g200 == 3 &&
          !after.totals.s[challenger].g1000 && !memcmp(&before.totals.s[!challenger],
          &after.totals.s[!challenger], sizeof before.totals.s[0]), "stop-time 1400 ms gap affected totals");
    puts("ok post-stop 1400 ms gap and 3000 ms stall omitted; pre-stop 600 ms of play and 700 ms stall retained");
}

static const char sco_pcm[] = "asound/card1/pcm0c/sub0/hw_params";

static void call_source(void)
{
    mkdir("asound", 0700);
    mkdir("asound/card1", 0700);
    mkdir("asound/card1/pcm0c", 0700);
    mkdir("asound/card1/pcm0c/sub0", 0700);
    /* Linux v3.0 /proc/asound/cards, with the stock ASoC card short name. */
    put("asound/cards", " 1 [wl1285qaudio   ]: wl1285q_audio - wl1285q-audio\n");
    setenv("WAA_PROC", ".", 1);
    g_real_hfp = 1;
    resource_sample("wireless", SAMPLE_ACTIVE);
}

static void call_ticks(long long to)
{
    (void)hfp_window(g_clock - 1000, g_clock);
    while (g_clock < to) {
        g_clock += 1000;
        (void)hfp_window(g_clock - 1000, g_clock);
    }
}

static void unknown_call_score(void)
{
    wipe();
    boot(0, 1, 2, 0);
    start_play();
    call_source();
    unlink(sco_pcm);
    long long start = g_clock;
    struct arm_trial after;
    /* An entirely post-stop record can be clipped to an empty interval. */
    arm_gaps_at(61, 1, start, start, 0, 0, 0);
    arm_checkpoint();
    CHECK(!arm_parse(slurp("radio-arm"), &after) && !after.hfp_missing && after.gr == 1,
          "an empty clipped record marked the leg's SCO coverage unknown");
    score_link(start - 60000, 60000, 77);
    arm_gap_preview_at(61, 1, start - 60000, start, 4, 2);
    arm_gaps_at(61, 2, start - 60000, start, 60000, 7, 3);
    arm_stall_at(start - 11000, 3000);
    arm_stall_at(start - 6000, 6000);
    arm_exit(1);

    CHECK(!arm_parse(slurp("radio-arm"), &after), "invalid unknown-call checkpoint");
    const struct arm_stat *chal = &after.totals.s[SIDE_CHAL];
    const struct arm_link *link = &after.totals.link[SIDE_CHAL];
    printf("unknown SCO retired=%d link=%u/%u gaps=%lld/%lld peak=%lld\n",
           dropped(winner_name), link->minutes, link->fr, chal->g200, chal->g1000, chal->smax);
    CHECK(!dropped(winner_name) && !link->minutes && !link->fr && !chal->g200 && !chal->g1000 && !chal->smax,
          "unknown SCO evidence entered the score or stall guard");
    CHECK(strstr(slurp("radio-arm"), " result=inconclusive ") && strstr(slurp("radio-arm"), " why=hfp "),
          "unmeasurable challenger leg lacks why=hfp");
    g_real_hfp = 0;
    puts("ok absent SCO coverage excludes link, gaps and stalls; challenger remains incomplete");
}

static void unknown_stall_fallback(int decided, int ap_only)
{
    wipe();
    const char *candidate = ap_only ? "n4" : winner_name;
    if (ap_only) {
        char retired[160];
        size_t at = 0;
        for (unsigned i = 0; i + 1 < arm_count; i++)
            at += (size_t)snprintf(retired + at, sizeof retired - at, "gen=%u arm=%s why=stall\n",
                                   ARM_GEN, arm_list[i].name);
        put("radio-arm-retired", retired);
    }
    RUNS(boot(0, 12, 20, 1), "old");
    RUNS(boot(0, decided ? 12 : 0, 10, 0), candidate);
    start_play();
    call_source();
    put(sco_pcm, "closed\n");
    call_ticks(g_clock + 2000);
    const long long began = g_clock + 200;
    g_clock += 6300;
    CHECK(hfp_window(began, began + 6000) == -1, "sampling gap did not produce unknown SCO");
    arm_stall_at(began, 4999);
    arm_checkpoint();
    CHECK(!strcmp(want_fw(), ap_only ? "stock" : winner_image), "subthreshold stall changed the want file");
    arm_stall_at(began, 6000);
    arm_checkpoint();
    struct arm_trial saved;
    CHECK(!arm_parse(slurp("radio-arm"), &saved) &&
          (decided ? saved.dec >= 0 && saved.dec < (int)arm_count : saved.dec < 0) &&
          !dropped(candidate) && !saved.totals.s[SIDE_CHAL].smax,
          "unknown stall affected the challenger score or retirement");
    CHECK(!strcmp(want_fw(), "stock"), "unknown %s stall next=%s, expected stock",
          decided ? "winner" : "trial", want_fw());
    arm_boot(g_boot);
    CHECK(!strcmp(want_fw(), "stock"), "same-boot daemon restart lost the stock request");
    g_real_hfp = 0;
    const char *next = boot(0, 0, 0, 0);
    CHECK(!strcmp(next, "old"), "unknown %s %s stall: next AP=%s, expected old",
          candidate, decided ? "winner" : "trial", next);
    RUNS(boot(0, 0, 0, 0), candidate);
    printf("ok unknown %s %s stall requests stock through relaunch, then challenger remains eligible\n",
           candidate, decided ? "winner" : "trial");
    g_real_hfp = 1;
    const long long idle = g_clock + 1000;
    call_ticks(idle + 5000);
    arm_stall_at(idle, 5000);
    arm_checkpoint();
    CHECK(dropped(candidate), "idle-covered stall did not retire");
    g_real_hfp = 0;
    puts("ok known-idle 5 s stall retires the challenger");
}

static void missing_call_limit(int claim)
{
    wipe();
    call_source();
    unlink(sco_pcm);
    g_claim = claim;
    int last_leg_old = 0, later_boots_old = 1, retired = 0;
    for (unsigned boot = 1; boot <= 20; boot++) {
        g_clock += 3600000;
        mark();
        start_play();
        for (unsigned minute = 1; minute <= 10; minute++) {
            g_clock += 60000;
            score_link(g_clock - 60000, 60000, 35);
            arm_gaps_at(70 + (int)boot, minute, g_clock - 60000, g_clock, 60000, 9, 2);
        }
        arm_session_end("session-stopped", 0, 1);
        arm_exit(1);

        struct arm_trial saved;
        CHECK(!arm_parse(slurp("radio-arm"), &saved), "bad missing-SCO checkpoint on boot %u", boot);
        for (unsigned side = 0; side < 2; side++)
            CHECK(!saved.totals.link[side].minutes && !saved.totals.s[side].play,
                  "missing SCO scored minutes on boot %u", boot);

        struct stat st;
        retired |= !stat("radio-arm-retired", &st) || row_since("radio_arm_retired ");
        if (boot == ARM_LEGS) {
            const char *verdict = strstr(slurp("radio-arm"), "radio_verdict ");
            CHECK(verdict, "missing verdict on boot %u", boot);
            printf("missing SCO boot %u: %s", boot, verdict);
            last_leg_old = strstr(verdict, "result=inconclusive next=old ") &&
                           strstr(verdict, " why=hfp ") && !strcmp(want_fw(), "stock");
        } else if (boot > ARM_LEGS) {
            later_boots_old &= row_since("radio_arm arm=old pos=0 side=old reason=old-for-good ") &&
                               !strcmp(want_fw(), "stock") && saved.final[0].result == ARM_HFP &&
                               saved.final[0].next == arm_count && !saved.dropped;
            if (row_since("radio_arm_retired "))
                printf("missing SCO boot %u retirement: %s", boot, slurp("radio-arm-retired"));
        }
    }
    g_claim = 0;
    CHECK(last_leg_old && later_boots_old && !retired,
          "20 missing-SCO boots: eighth requests OLD=%d, later boots stay on OLD=%d, retired=%d",
          last_leg_old, later_boots_old, retired);

    /* car/touch.sh clears want at the end of INSTALL, after joining the
     * previous daemon. The named retirement of another arm survives. */
    char earlier[64];
    snprintf(earlier, sizeof earlier, "gen=%u arm=%s why=stall\n", ARM_GEN, arm_list[1].name);
    put("radio-arm-retired", earlier);
    unlink(want_path);
    g_clock += 3600000;
    mark();
    start_play();
    arm_exit(1);
    CHECK(row_since("radio_arm_migration saved=fresh") &&
          row_since("radio_arm arm=old pos=1 side=old reason=trial ") &&
          !strcmp(want_fw(), winner_image) && !strcmp(slurp("radio-arm-retired"), earlier),
          "INSTALL did not reopen the comparison on OLD with prior retirements preserved");
    g_clock += 3600000;
    mark();
    start_play();
    CHECK(row_since(with_winner("radio_arm arm=%s ")) && !row_since("radio_arm_migration "),
          "INSTALL did not resume the challenger after one fresh OLD leg");
    g_real_hfp = 0;
    puts("ok 20 missing-SCO boots: zero scored minutes, OLD from the limit, no retirement; INSTALL restarts once");
}

static void lost_call_source(void)
{
    call_source();
    put(sco_pcm, "access: MMAP_INTERLEAVED\n");
    g_clock += 2000;
    long long open = g_clock;
    CHECK(hfp_window(open - 1000, open) == 1, "readable SCO opening not observed");
    unlink(sco_pcm);
    g_clock += 2000;
    CHECK(hfp_window(open, g_clock) == 1, "lost source immediately forgot the SCO opening");
    g_clock = open + 126000;
    CHECK(hfp_window(g_clock - 5000, g_clock) == -1, "lost SCO source looks open after its expiry");
    put(sco_pcm, "closed\n");
    g_clock += 1000;
    long long closed = g_clock;
    call_ticks(closed + 2000);
    CHECK(hfp_window(closed - 1000, g_clock) == -1, "current idle reading hid an earlier hole in coverage");
    CHECK(hfp_window(closed, g_clock) == 0, "fresh closed coverage did not recover");
    g_real_hfp = 0;
    puts("ok lost SCO source expires; closed coverage restarts at the readable sample");
}

static void call_link_boundary(void)
{
    wipe();
    boot(0, 1, 2, 0);
    start_play();
    call_source();
    mkdir("net", 0700);
    put("net/netstat", "TcpExt: TCPFastRetrans\nTcpExt: 0\n");
    put(sco_pcm, "closed\n");
    g_clock += 3000;
    link_minute_hook = arm_link_at;
    resource_sample("wireless", SAMPLE_ACTIVE);
    const long long start = g_clock;
    g_clock += 500;
    call_ticks(start + 59500);
    int future = hfp_window(g_clock - 500, g_clock + 100);
    g_clock = start + 59900;
    put(sco_pcm, "access: MMAP_INTERLEAVED\n");
    put("net/netstat", "TcpExt: TCPFastRetrans\nTcpExt: 77\n");
    g_clock = start + 60000;
    mark();
    resource_sample("wireless", SAMPLE_MINUTE);
    int call_row = row_since(" hfp=1 ");
    int idle_row = row_since(" hfp=0 ");
    arm_checkpoint();
    struct arm_trial saved;
    CHECK(!arm_parse(slurp("radio-arm"), &saved), "bad link checkpoint");
    const struct arm_link *link = &saved.totals.link[SIDE_CHAL];
    printf("SCO boundary future=%d call_row=%d idle_row=%d scored=%u/%u\n",
           future, call_row, idle_row, link->minutes, link->fr);
    CHECK(future == -1 && call_row && !idle_row && !link->minutes && !link->fr,
          "late call was not excluded by the link boundary sample");
    link_minute_hook = NULL;
    resource_sample("wireless", SAMPLE_END);
    g_real_hfp = 0;
}

static void publish_gap_fixture(const struct gap_pub *pub, int pid)
{
    char path[640], snapshot[4096];
    snprintf(path, sizeof path, "%s/gaps", getenv("WAA_AAC_DIR"));
    int n = gap_header(pub, pid, 0, snapshot, sizeof snapshot);
    CHECK(gap_text(pub, snapshot + n, sizeof snapshot - (size_t)n) >= 0, "gap snapshot overflow");
    put(path, snapshot);
    stream_gap_rows();
}

static void call_audio_bounds(int carry)
{
    wipe();
    boot(0, 1, 2, 0);
    start_play();
    call_source();
    const long long edge = (g_clock / 60000 + 1) * 60000;
    const long long onset = edge + (carry ? -1300 : 15100);
    const long long end = onset + 1500;
    if (carry) {
        g_clock = edge - 2000;
        put(sco_pcm, "access: MMAP_INTERLEAVED\n");
        (void)hfp_window(g_clock - 1000, g_clock);
    }
    g_clock = edge + (carry ? -1000 : 15000);
    put(sco_pcm, "closed\n");
    call_ticks(edge + (carry ? 1000 : 17000));
    gap_hook = arm_gaps_at;
    gap_preview_hook = arm_gap_preview_at;
    struct gap_ring ring = {0};
    struct gap_pub pub = {0};
    const int pid = 610 + carry;
    struct arm_trial empty, live, done;
    publish_gap_fixture(&pub, pid);
    arm_checkpoint();
    CHECK(!arm_parse(slurp("radio-arm"), &empty), "bad empty preview checkpoint");

    gap_close(&ring, onset, end, 1, 0);
    gap_fold(&pub, ring.ev, 1, 0, &ring.play, g_clock, 0);
    publish_gap_fixture(&pub, pid);
    arm_checkpoint();
    CHECK(!arm_parse(slurp("radio-arm"), &live), "bad live preview checkpoint");

    const long long last = edge + (carry ? 59980 : 50000);
    for (long long at = end; at + 20 <= last; at += 20)
        gap_close(&ring, at, at + 20, 1, 0);
    call_ticks(edge + (carry ? 63000 : 50000));
    g_clock = edge + 63000;
    gap_fold(&pub, ring.ev, 0, 0, &ring.play, g_clock, 0);
    char minute[80];
    snprintf(minute, sizeof minute, " agap r=1 t=%lld/%lld ", edge, edge + 60000);
    mark();
    publish_gap_fixture(&pub, pid);
    arm_checkpoint();
    CHECK(row_since(minute), "journal regrouped the audio minute");
    CHECK(!arm_parse(slurp("radio-arm"), &done), "bad finished audio checkpoint");
    const struct arm_stat *score = &done.totals.s[SIDE_CHAL];
    long long preview = live.totals.s[SIDE_CHAL].g1000;
    printf("SCO audio carry=%d empty_missing=%u preview=%lld play=%lld long=%lld\n",
           carry, empty.hfp_missing, preview, score->play, score->g1000);
    CHECK(!empty.hfp_missing && !done.hfp_missing && preview == !carry &&
          score->play == (carry ? 0 : last - onset) && score->g1000 == !carry,
          "wrong SCO coverage for contributing audio");
    g_real_hfp = 0;
}

static void call_score(void)
{
    wipe();
    boot(0, 1, 2, 0);
    start_play();
    struct arm_trial before, after;
    CHECK(!arm_parse(slurp("radio-arm"), &before) && before.side == SIDE_CHAL,
          "call fixture did not reach the challenger");
    /* Stock asound.conf.LHD binds bluetoothSco capture to hw:1,0.
     * The capture open is recorded by AAL_OpenAudioByName in the stock log. */
    call_source();
    put(sco_pcm, "closed\n");
    g_clock += 3000;
    long long clear_from = g_clock;
    call_ticks(clear_from + 60000);
    long long start = g_clock;
    char path[640], text[512];
    snprintf(path, sizeof path, "%s/gaps", getenv("WAA_AAC_DIR"));
    gap_hook = arm_gaps_at;
    gap_preview_hook = arm_gap_preview_at;
    score_link(start - 60000, 60000, 10);
    snprintf(text, sizeof text, "gaps=1 pid=61 rseq=0 closed=0 live=1/0 live_at=%lld\n", start);
    put(path, text);
    stream_gap_rows();
    g_clock = start + 1000;
    put(sco_pcm, "access: MMAP_INTERLEAVED\n");
    score_link(g_clock - 60000, 60000, 99);
    g_clock = start + 60000;
    arm_stall_at(start + 4000, 6000);
    score_link(start, 60000, 99);
    snprintf(text, sizeof text, "gaps=1 pid=61 rseq=1 closed=0 live=2/1\n"
             "1 %lld %lld 2000 2 2 1 200 0 1 0 -\n", start, (long long)g_clock);
    put(path, text);
    stream_gap_rows();
    put(sco_pcm, "closed\n");
    g_clock = start + 61000;
    score_link(g_clock - 60000, 60000, 99); /* boundary minute still overlaps SCO */
    call_ticks(start + 122000);
    score_link(start + 62000, 60000, 20);
    arm_exit(1);
    CHECK(!arm_parse(slurp("radio-arm"), &after), "invalid post-call checkpoint");
    printf("HFP score retired=%d link=%u/%u gaps=%lld/%lld\n", dropped(winner_name),
           after.totals.link[SIDE_CHAL].minutes, after.totals.link[SIDE_CHAL].fr,
           after.totals.s[SIDE_CHAL].g200, after.totals.s[SIDE_CHAL].g1000);
    CHECK(!dropped(winner_name) && !after.totals.s[SIDE_CHAL].smax, "6 s SCO stall vetoed or retired the challenger");
    CHECK(after.totals.link[SIDE_CHAL].minutes == before.totals.link[SIDE_CHAL].minutes + 2 &&
          after.totals.link[SIDE_CHAL].fr == before.totals.link[SIDE_CHAL].fr + 30,
          "comparison kept a minute with SCO overlap");
    CHECK(after.totals.s[SIDE_CHAL].g200 == before.totals.s[SIDE_CHAL].g200 &&
          after.totals.s[SIDE_CHAL].g1000 == before.totals.s[SIDE_CHAL].g1000 && row_since(" agap r=1 "),
          "SCO gaps entered the score or lost their diagnostic row");
    puts("ok SCO gaps, link overlap and 6 s stall excluded; clean link minutes retained");
}

int main(int argc, char **argv)
{
    struct record r;
    memset(&r, 0, sizeof r);
    snprintf(want_path, sizeof want_path, "%s/want", getenv("WAA_RADIO_DIR"));
    snprintf(pick_path, sizeof pick_path, "%s", getenv("WAA_RADIO_PICK"));
    if (storage_open(&r)) { printf("FAIL storage_open\n"); return 1; }
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "--rates"))) {
        radio_rates();
        previous_score(0);
        previous_score(1);
        if (argc == 2) return !!fails;
    }
    if (argc == 3 && !strcmp(argv[1], "--stop-score")) { stop_score(!strcmp(argv[2], "chal")); return !!fails; }
    if (argc == 2 && !strcmp(argv[1], "--call-score")) {
        unknown_call_score();
        unknown_stall_fallback(0, 0);
        unknown_stall_fallback(1, 0);
        unknown_stall_fallback(0, 1);
        unknown_stall_fallback(1, 1);
        missing_call_limit(0);
        missing_call_limit(1);
        lost_call_source();
        call_score();
        call_link_boundary();
        call_audio_bounds(0);
        call_audio_bounds(1);
        return !!fails;
    }
    if (argc == 2 && !strcmp(argv[1], "--migration")) { migration(); return !!fails; }
    if (argc > 1 && !strcmp(argv[1], "--model")) {
        unsigned count = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 256;
        unsigned seed = argc > 3 ? (unsigned)strtoul(argv[3], NULL, 10) : 0;
        model_fast = 1;
        for (unsigned i = 0; i < count; i++) {
            model_run(seed + i);
            model_trip();
            model_pair();
            for (enum protocol p = MIXED; p <= MARGINAL; p++) model_series(p);
        }
        printf("MODEL PASS (%u seeds, first=%u, 28 steps each)\n", count, seed);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--upload")) {
        wipe();
        if (!strcmp(argv[2], "clear-win") || !strcmp(argv[2], "clear-loss")) {
            int win = !strcmp(argv[2], "clear-win");
            if (!win) challenger_fr = 40;
            comparison_leg(12, win ? 240 : 120, 1);
            comparison_leg(12, win ? 120 : 300, win);
            return 0;
        }
        if (!strcmp(argv[2], "outbound-cut") || !strcmp(argv[2], "claim")) {
            int claim = !strcmp(argv[2], "claim");
            comparison_leg(11, 100, 1);
            g_claim = claim;
            comparison_leg(11, claim ? 70 : 125, claim);
            return 0;
        }
        boot(0, 10, 12, 0);
        selector();
        arm_boot(boot_id(++g_boots));
        arm_start();
        arm_ready();
        arm_transport(1);
        gap_record(21, 1, !strcmp(argv[2], "mid") ? 300000 : 600000, !strcmp(argv[2], "mid") ? 49 : 99, 0);
        if (strcmp(argv[2], "mid")) {
            arm_session_end("session-stopped", 0, 1);
            arm_finish_sample();
            if (!strcmp(argv[2], "stop")) {
                arm_transport(1);
                gap_record(22, 1, 30000, 0, 0);
            }
        }
        arm_exit(1);
        return 0;
    }
#ifndef ARM_WITH_PSI
    for (int mirror = 0; mirror <= 1; mirror++) {
        owner_trip(12, 0, mirror);
        owner_trip(30, 0, mirror);
        owner_trip(45, 0, mirror);
        owner_trip(30, 1, mirror);
    }
    n3_list();
    migration();
    wipe();
    put("radio-arm", "truncated\n");
    boot(0, 0, 0, 0);
    power_cuts();
    decision();
    guard_pending_identity();
    guard_poll_schedule(1);
    guard_poll_schedule(0);
    guard_reread(NULL);
    guard_reread("want");
    guard_reread("radio-arm");
    if (fails) return 1;
    printf("ARM PASS (%d cases, the list without psi)\n", cases);
    return 0;
#endif
    inflight_adverse();
    adverse_trip(1, 0);
    adverse_trip(0, 0);
    adverse_trip(0, 1);
    censored_trip(0);
    censored_trip(1);
    claim_trip();
    identity_limit();
    unresolved_limit();
    request_cut(0, 0);
    request_cut(1, 0);
    request_cut(0, 1);
    request_cut(1, 1);
    cut_trip(10, 25, 1999, 0, "result=pass");
    cut_trip(25, 10, 1999, 0, "result=loss");
    cut_trip(30, 25, 1999, 0, "result=inconclusive");
    cut_trip(10, 25, 2000, 0, "result=inconclusive"); /* witnessed veto, OLD could match it */
    cut_trip(10, 25, 2000, 1, "result=loss"); /* OLD is flushed */
    selector_lag();
    marginal_trip();
    first_trips();
    final_gap_verdict();
    late_gap_verdict();
    upgrade_parked();
    predecessor_without_tail();
    parked_upload(0);
    parked_upload(1);
    wide_receipt();
    retained_reason();
    verified_preference();
    receipt_cut(0);
    receipt_cut(1);
    receipt_cut(2);
    refuted_verdict();
    reclaimed_verdict();
    failed_checkpoint();
    daemon_before_selector();
    put(getenv("WAA_BLM_BOOT"), "");
    relaunch_with_stock();
    mismatch_does_not_credit_stall();
    refuted_boot();
    mixed_identity_boot();
    pending_image_does_not_count_boot();
    no_play_checkpoint();
    median_overflow();
    recovery_before_ready();
    for (int mirror = 0; mirror <= 1; mirror++) {
        one_burst(7000, mirror);
        one_burst(30194, mirror);
        owner_trip(12, 0, mirror);
        owner_trip(30, 0, mirror);
        owner_trip(45, 0, mirror);
        owner_trip(30, 1, mirror);
    }
    for (int complete = 0; complete <= 1; complete++) {
        delayed_trip(0, complete);
        delayed_trip(1, complete);
    }
    round9_cut();
    prior_cut_without_long_gaps();
    saved_window(CURRENT, 115, "result=pass");
    saved_window(NO_PREVIEW, 115, "why=tail");
    saved_window(EMPIRICAL_SAVE, 115, "why=tail");
    saved_window(NO_PREVIEW, 80, "result=pass");
    saved_window(EMPIRICAL_SAVE, 80, "result=pass");
    saved_window(PREVIEW_SAVE, 80, "why=tail");
    saved_window(PREVIEW_RESUME, 20, "why=tail");
    guard_pending_identity();
    guard_poll_schedule(1);
    guard_poll_schedule(0);
    guard_reread(NULL);
    guard_reread("want");
    guard_reread("radio-arm");
    guard_trip(1, NULL);
    guard_trip(1, "want");
    guard_trip(1, "radio-arm");
    guard_trip(0, NULL);
    route_guard();
    winner_long_gaps();
    failed_retirement_writes();
    unknown_image();
    guard_power_cut(0);
    guard_power_cut(1);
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
