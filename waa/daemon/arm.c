/* The U-APSD arm (waa/ap/README.md "U-APSD arm", daemon/README.md "Radio arm").
 *
 * Why: during some Bluetooth-coexistence states the stock wl12xx firmware beacons an EMPTY unicast TIM for up to
 * about 9 s, so a dozing phone is not told that frames wait (private stall-20261125 SYNTHESIS); with U-APSD
 * negotiated the phone's own uplink QoS frames release them even then. B adds one hostapd line for that
 * (ap.sh: uapsd_advertisement_enabled=1); A is today's file.
 *
 * Which arm: per boot, from the record ap-arm in the daemon's state directory (written whole before the AP
 * starts; INSTALL forgets it with every ap-* file): over eligible boots (the AP became ready) A (passive), B, A,
 * A, B, then the decided arm (arm_decide). Every AP start of a boot runs the boot's arm, a relaunch of the daemon
 * in the same boot too. An unreadable record: A and a fresh sequence; an unwritable one: A for the boot.
 *
 * The guard (only while a start runs B): the start's own fallback (ap.sh), the AP lost, no media after the phone
 * got the credentials, an end the owner or the daemon did not ask for, a stall of 5 s or more, two playing
 * minutes in a row above both 30 gaps of 200 ms a minute and twice the A minutes' median, and two B starts in a
 * row that never reached ready (the CMU died or the ignition went off inside them). Any of them retires B for
 * good (radio-arm-retired, kept by INSTALL) and the session-level ones restart the AP on A in the same boot. */
#define _GNU_SOURCE
#include "daemon.h"
#include "arm.h"
#include "vwin.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char ARM_FILE[] = "ap-arm", RETIRED_FILE[] = "radio-arm-retired";

int arm_parse(const char *text, struct arm_trial *t)
{
    memset(t, 0, sizeof *t);
    int at = 0;
    char a, dec[16];
    if (sscanf(text, "v=1 boot=%39s seq=%u arm=%c pend=%u ready=%u ub=%u ba=%u bb=%u pa=%lld pb=%lld ga=%lld gb=%lld "
                     "la=%lld lb=%lld sa=%lld sb=%lld dec=%15s gp=%lld gr=%llu h=%n",
               t->boot, &t->seq, &a, &t->pend, &t->ready, &t->ub, &t->boots[0], &t->boots[1], &t->play[0],
               &t->play[1], &t->g200[0], &t->g200[1], &t->g1000[0], &t->g1000[1], &t->smax[0], &t->smax[1], dec,
               &t->gp, &t->gr, &at) != 19 || !at)
        return -1;
    for (unsigned i = 0; i < ARM_HIST; i++) {
        int n = 0;
        if (sscanf(text + at, i ? ",%u%n" : "%u%n", &t->hist[i], &n) != 1 || !n)
            return -1;
        at += n;
    }
    if (strcmp(text + at, " end\n") || strlen(t->boot) != 36 || (a != 'a' && a != 'b') ||
        t->seq > ARM_SEQ_DECIDED || t->pend > 1 || t->ready > 1 ||
        (strcmp(dec, "-") && strcmp(dec, "a") && strcmp(dec, "b") && strcmp(dec, "insufficient")))
        return -1;
    for (unsigned i = 0; i < 2; i++)
        if (t->play[i] < 0 || t->g200[i] < 0 || t->g1000[i] < 0 || t->smax[i] < 0)
            return -1;
    t->arm = a == 'b' ? ARM_B : ARM_A;
    snprintf(t->dec, sizeof t->dec, "%s", dec);
    return 0;
}

void arm_format(const struct arm_trial *t, char *out, size_t cap)
{
    int n = snprintf(out, cap,
                     "v=1 boot=%s seq=%u arm=%c pend=%u ready=%u ub=%u ba=%u bb=%u pa=%lld pb=%lld ga=%lld gb=%lld "
                     "la=%lld lb=%lld sa=%lld sb=%lld dec=%s gp=%lld gr=%llu h=",
                     t->boot, t->seq, t->arm ? 'b' : 'a', t->pend, t->ready, t->ub, t->boots[0], t->boots[1],
                     t->play[0], t->play[1], t->g200[0], t->g200[1], t->g1000[0], t->g1000[1], t->smax[0],
                     t->smax[1], t->dec, t->gp, t->gr);
    for (unsigned i = 0; i < ARM_HIST && n > 0 && (size_t)n < cap; i++)
        n += snprintf(out + n, cap - (size_t)n, i ? ",%u" : "%u", t->hist[i]);
    if (n > 0 && (size_t)n < cap)
        snprintf(out + n, cap - (size_t)n, " end\n");
}

/* positions 0..4: A (passive) B A A B; from 5 the decision */
unsigned arm_for(unsigned seq, const char *dec)
{
    if (seq >= ARM_SEQ_DECIDED)
        return !strcmp(dec, "b") ? ARM_B : ARM_A;
    return seq == 1 || seq == 4 ? ARM_B : ARM_A;
}

/* B's playing-time-weighted rate g_b/p_b against A's g_a/p_a: worse when it is more than 20 % higher and more
 * than 2 gaps over (10 g_b p_a > 12 g_a p_b + 20 p_a; the 2 gaps keep one or two rare 1 s gaps from deciding) */
static int worse(long long ga, long long gb, long long pa, long long pb)
{
    return 10 * gb * pa > 12 * ga * pb + 20 * pa;
}

const char *arm_decide(const struct arm_trial *t)
{
    if (t->play[ARM_A] < ARM_MIN_PLAY_MS || t->play[ARM_B] < ARM_MIN_PLAY_MS)
        return "insufficient";
    /* in minutes: the products stay far inside 64 bits */
    long long pa = t->play[ARM_A] / 1000, pb = t->play[ARM_B] / 1000;
    if (worse(t->g200[ARM_A], t->g200[ARM_B], pa, pb) || worse(t->g1000[ARM_A], t->g1000[ARM_B], pa, pb))
        return "a";
    if (t->smax[ARM_B] >= ARM_STALL_DECIDE_MS && t->smax[ARM_B] > t->smax[ARM_A])
        return "a";
    return "b";
}

unsigned arm_median(const struct arm_trial *t, unsigned *n)
{
    unsigned total = 0, run = 0;
    for (unsigned i = 0; i < ARM_HIST; i++)
        total += t->hist[i];
    *n = total;
    for (unsigned i = 0; i < ARM_HIST; i++)
        if ((run += t->hist[i]) * 2 >= total && total)
            return i;
    return 0;
}

static unsigned minute_rate(long long play_ms, unsigned n200)
{
    return (unsigned)((long long)n200 * 60000 / play_ms);
}

int arm_minute_bad(const struct arm_trial *t, long long play_ms, unsigned n200)
{
    if (play_ms < ARM_MINUTE_MS)
        return 0;
    unsigned n, m = arm_median(t, &n), rate = minute_rate(play_ms, n200);
    return rate > ARM_RATE_FLOOR && (n < ARM_MEDIAN_MIN || rate > 2 * m);
}

int arm_orderly(const char *reason)
{
    /* vwin.c's list (the owner's stop, a USB takeover, the daemon's or the service's own shutdowns; "ap-lost" has
       its own guard, arm_ap_lost), the phone's orderly end of the projection, and the arm's own restart */
    return vwin_excused(reason) || !strcmp(reason, "session-stopped") || !strcmp(reason, "radio-arm");
}

static struct arm_trial g;
static int g_ok;           /* the boot's record is on flash: its arm may run */
static int g_retired;
static char g_why[24];
static int g_running = -1; /* the arm of the AP start in force; -1 none yet */
static int g_restart, g_wireless, g_streak, g_dirty;
static int64_t g_saved;

static int save(void)
{
    char text[1024];
    arm_format(&g, text, sizeof text);
    int rc = atomic_file(ARM_FILE, text);
    if (rc)
        note("radio_arm_save_failed errno=%d", errno);
    else
        g_dirty = 0;
    g_saved = wpp_now_ms();
    return rc;
}

/* absent: not retired; a retirement of an older generation: void; anything else, unreadable included: retired */
static int retired_read(void)
{
    char text[160];
    unsigned gen;
    int n = read_text(RETIRED_FILE, text, sizeof text);
    if (n < 0 && errno == ENOENT)
        return 0;
    snprintf(g_why, sizeof g_why, "unreadable");
    if (n > 0 && sscanf(text, "gen=%u why=%23s", &gen, g_why) == 2 && gen < ARM_GEN)
        return 0;
    return 1;
}

static void retire(const char *why, const char *detail, int restart)
{
    if (g_retired)
        return;
    g_retired = 1;
    snprintf(g_why, sizeof g_why, "%s", why);
    char text[160];
    snprintf(text, sizeof text, "gen=%u why=%s seq=%u boot=%s\n", ARM_GEN, why, g.seq, g.boot);
    int failed = atomic_file(RETIRED_FILE, text) != 0;
    note("radio_arm_retired why=%s seq=%u%s%s", why, g.seq, detail, failed ? " write=failed" : "");
    if (restart && g_running == ARM_B)
        g_restart = 1;
    if (g_ok && g_dirty)
        save();
}

static void trial_row(void)
{
    unsigned n, m = arm_median(&g, &n);
    char med[16] = "-";
    if (n)
        snprintf(med, sizeof med, "%u", m);
    note("radio_trial arm=%c seq=%u boots_a=%u boots_b=%u play_ms_a=%lld play_ms_b=%lld gaps200_a=%lld gaps200_b=%lld "
         "gaps1000_a=%lld gaps1000_b=%lld stall_max_a=%lld stall_max_b=%lld median_a=%s/%u retired=%s decided=%s",
         g_running == ARM_B || (g_running < 0 && g_ok && !g_retired && g.arm) ? 'b' : 'a', g.seq, g.boots[0],
         g.boots[1], g.play[0], g.play[1], g.g200[0], g.g200[1], g.g1000[0], g.g1000[1], g.smax[0], g.smax[1], med, n,
         g_retired ? g_why : "-", g.dec);
}

void arm_boot(const char *boot)
{
    memset(&g, 0, sizeof g);
    g_ok = g_retired = g_restart = g_wireless = g_streak = g_dirty = 0;
    g_running = -1;
    g_why[0] = 0;
    g_retired = retired_read();
    char text[1024];
    struct arm_trial old;
    int n = read_text(ARM_FILE, text, sizeof text);
    int have = n > 0 && !arm_parse(text, &old);
    if (!have && (n >= 0 || errno != ENOENT))
        note("radio_arm_invalid saved=fresh");
    if (have && !strcmp(old.boot, boot)) { /* the daemon relaunched in the same boot */
        g = old;
        g_ok = 1;
        g_saved = wpp_now_ms();
        trial_row();
        return;
    }
    strcpy(g.dec, "-");
    if (have) {
        g = old;
        /* a boot is eligible once its AP became ready; else the same position again */
        if (old.ready && old.seq < ARM_SEQ_DECIDED)
            g.seq = old.seq + 1;
        if (old.arm == ARM_B && old.pend && !g_retired && ++g.ub >= 2)
            retire("unfinished", "", 0);
    }
    if (g.seq >= ARM_SEQ_DECIDED && !strcmp(g.dec, "-"))
        snprintf(g.dec, sizeof g.dec, "%s", arm_decide(&g));
    snprintf(g.boot, sizeof g.boot, "%s", boot);
    g.arm = g_retired ? ARM_A : arm_for(g.seq, g.dec);
    g.pend = g.arm == ARM_B;
    g.ready = 0;
    g.gp = 0;
    g.gr = 0;
    g_ok = !save();
    trial_row();
}

const char *arm_start(void)
{
    const char *reason = !g_ok ? "no-record" : g_retired ? "retired" : g.seq == 0 ? "passive"
                       : g.seq < ARM_SEQ_DECIDED ? "sequence" : !strcmp(g.dec, "insufficient") ? "insufficient"
                       : "decided";
    g_running = g_ok && !g_retired ? (int)g.arm : ARM_A;
    g_streak = 0;
    g_restart = 0; /* a new start runs the arm in force: a request the old one left is spent */
    note("radio_arm arm=%c seq=%u reason=%s%s%s", g_running ? 'b' : 'a', g.seq, reason, g_retired ? " why=" : "",
         g_retired ? g_why : "");
    return arm_word();
}

const char *arm_word(void)
{
    return g_running == ARM_B ? "b" : "a";
}

/* ap.sh's own rows (forwarded by ap.c): "radio_arm abandoned=b why=<exited|not-enabled ...>" (its B start fell
   back to A within the same start) or "radio_arm applied=a why=<...>" (a recovery start ran without the line) */
void arm_ap_row(const char *row)
{
    char why[24] = "";
    if (g_running != ARM_B)
        return;
    if (!strncmp(row, "radio_arm applied=a ", 20)) {
        g_running = ARM_A;
    } else if (!strncmp(row, "radio_arm abandoned=b why=", 26)) {
        char name[32];
        snprintf(why, sizeof why, "%.*s", (int)strcspn(row + 26, " "), row + 26);
        snprintf(name, sizeof name, "b-%s", why);
        retire(name, "", 0);
        g_running = ARM_A;
    }
}

void arm_ready(void)
{
    if (!g_ok || g.ready || g_running < 0)
        return;
    g.ready = 1;
    g.pend = 0;
    if (g_running == ARM_B)
        g.ub = 0;
    g.boots[g_running]++;
    save();
}

/* the AP released or never ready (main.c ap-unavailable, not the owner's stop or the stock side taking wlan0):
   the existing retry starts it again, now on A */
void arm_ap_lost(void)
{
    if (g_running == ARM_B)
        retire("ap-lost", "", 0);
}

/* main.c finish: no_media: an offered session that ended before activation after the phone got the credentials;
   active: the projection had been activated */
void arm_session_end(const char *reason, int no_media, int active)
{
    char detail[48];
    if (g_running == ARM_B && (no_media || (active && !arm_orderly(reason)))) {
        snprintf(detail, sizeof detail, " end=%.32s", reason);
        retire(no_media ? "no-media" : "end", detail, 1);
    }
    if (g_ok && g_dirty)
        save();
}

void arm_stall(long long ms)
{
    if (g_running < 0)
        return;
    if (ms > g.smax[g_running])
        g.smax[g_running] = ms, g_dirty = 1;
    if (g_running == ARM_B && ms >= ARM_STALL_RETIRE_MS) {
        char detail[32];
        snprintf(detail, sizeof detail, " ms=%lld", ms);
        retire("stall", detail, 1);
    }
}

/* one finished record of the preload's arrival gaps (stream.c stream_gap_rows): a minute's playing time and its
   gaps of 200 ms and of 1 s or more */
void arm_gaps(int pid, unsigned long long r, long long play_ms, unsigned n200, unsigned n1000)
{
    if (!g_wireless || g_running < 0 || play_ms < 0 || !g_ok)
        return;
    if (pid == g.gp && r <= g.gr)
        return; /* counted already (a relaunched daemon reads the file again) */
    g.gp = pid;
    g.gr = r;
    int a = g_running;
    g.play[a] += play_ms;
    g.g200[a] += n200;
    g.g1000[a] += n1000;
    g_dirty = 1;
    if (play_ms < ARM_MINUTE_MS) {
        g_streak = 0;
    } else if (a == ARM_A) {
        unsigned rate = minute_rate(play_ms, n200);
        g.hist[rate < ARM_HIST - 1 ? rate : ARM_HIST - 1]++;
    } else if (!g_retired && arm_minute_bad(&g, play_ms, n200)) {
        if (++g_streak >= 2) {
            char detail[48], med[16] = "-";
            unsigned n, m = arm_median(&g, &n);
            if (n >= ARM_MEDIAN_MIN)
                snprintf(med, sizeof med, "%u", m);
            snprintf(detail, sizeof detail, " rate=%u median=%s", minute_rate(play_ms, n200), med);
            retire("gaps", detail, 1);
        }
    } else {
        g_streak = 0;
    }
    if (g_dirty && wpp_now_ms() - g_saved >= ARM_SAVE_MS)
        save();
}

/* 1: the session is wireless (its records count); 0: a wired session's */
void arm_transport(int wireless)
{
    g_wireless = wireless;
}

int arm_restart_due(void)
{
    int due = g_restart;
    g_restart = 0;
    return due;
}

void arm_exit(void)
{
    if (g_ok && g_dirty)
        save();
    trial_row();
}
