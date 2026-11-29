/* The radio challenger (daemon/README.md "Radio challenger", waa/ap/README.md "Challenger parts in the AP start").
 *
 * Why: the first drive's multi-second one-way stalls and audio gaps have car-side suspects (private stall-20261125
 * SYNTHESIS, radio-load-20261125): the firmware's empty TIM under the Bluetooth coexistence gate, the phone's
 * power-save announcement, the channel. The countermeasures run as whole sets, one challenger at a time, against
 * OLD (today's start: channel 6, stock firmware, no U-APSD line):
 *   Study option only: N1 firmware psi, channel 1      N2 firmware psi, channel 6
 *   N3 firmware tim + U-APSD line   N4 U-APSD line only (also where the list lands without a loadable image)
 * OLD boots first. Ten playing minutes per side may still leave the trial inconclusive.
 * arm_plan keeps a winner or advances after a loss or eight inconclusive ready ignitions.
 * OLD's minutes carry over to the next challenger. An exhausted list stays on OLD.
 *
 * The firmware is chosen by the stock Wi-Fi start, which can follow daemon startup: want (CMU TUNE's radio directory) always says
 * what the next eligible boot needs, and the selector's result line (fw=) says what was really loaded; a boot
 * counts for what really ran (asked for an image, got stock: an OLD boot; twice: the image challengers go).
 *
 * The guard (a challenger in force): the AP start's own fallback (ap.sh), the AP lost, no media after the
 * credentials, an end nobody asked for, a stall of 5 s or more, after selection two playing minutes above both 30 gaps of 200 ms and
 * twice the OLD minutes' median, two challenger boots in a row whose AP start was launched and never became ready.
 * Each drops the challenger for good (radio-arm-retired; want never names it again). Its AP-start parts (the line,
 * channel 1) restart the AP on OLD inside the boot; a loaded image cannot be unloaded: the session goes on, want
 * stops asking for it, nothing more of that boot is counted. */
#define _GNU_SOURCE
#include "daemon.h"
#include "arm.h"
#include "stream.h"
#include "fwread.h"
#include "vwin.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char ARM_FILE[] = "radio-arm", RETIRED_FILE[] = "radio-arm-retired";
/* Startup recovery writes these while the coordinator can checkpoint a dial. */
static const char ARM_STAGE[] = ".radio-arm.new", RETIRED_STAGE[] = ".radio-arm-retired.new";
/* The challengers, in order: name, firmware image (CMU TUNE's selector), channel 1, the U-APSD line. */
const struct arm_set arm_list[] = {
#ifdef ARM_WITH_PSI
    {"n1", PART_PSI | PART_C1}, {"n2", PART_PSI},
#endif
    {"n3", PART_TIM | PART_U}, {"n4", PART_U}};
const unsigned arm_count = sizeof arm_list / sizeof *arm_list;
#define ARM_LIST arm_count

/* a list position's name; past the list: "old" */
static const char *arm_nm(unsigned i)
{
    return i < arm_count ? arm_list[i].name : "old";
}
static int arm_find(const char *name)
{
    for (unsigned i = 0; i < arm_count; i++)
        if (!strcmp(name, arm_list[i].name))
            return (int)i;
    return -1;
}
static const char side_name[] = "ocx"; /* SIDE_OLD, SIDE_CHAL, SIDE_NONE in the record */

static int side_of(char c)
{
    const char *p = c ? strchr(side_name, c) : NULL;
    return p ? (int)(p - side_name) : -1;
}

static int parse_stats(const char *text, int *at, struct arm_stat pair[2])
{
    for (unsigned k = 0; k < 2; k++) {
        struct arm_stat *s = &pair[k];
        int n = 0;
        if (sscanf(text + *at, k ? ",%u/%lld/%lld/%lld/%lld%n" : "%u/%lld/%lld/%lld/%lld%n",
                   &s->boots, &s->play, &s->g200, &s->g1000, &s->smax, &n) != 5 ||
            s->play < 0 || s->g200 < 0 || s->g1000 < 0 || s->smax < 0)
            return -1;
        *at += n;
    }
    return 0;
}

static int parse_hist(const char *text, int *at, unsigned hist[ARM_HIST])
{
    for (unsigned i = 0; i < ARM_HIST; i++) {
        int n = 0;
        if (sscanf(text + *at, i ? ",%u%n" : "%u%n", &hist[i], &n) != 1)
            return -1;
        *at += n;
    }
    return 0;
}

static int parse_link(const char *text, int *at, struct arm_link link[2])
{
    int n = 0;
    if (sscanf(text + *at, "/%u/%u/%u/%u%n", &link[0].minutes, &link[0].fr,
               &link[1].minutes, &link[1].fr, &n) != 4) return -1;
    for (unsigned i = 0; i < 2; i++)
        if (link[i].minutes > INT_MAX || link[i].fr > INT_MAX) return -1;
    *at += n;
    return 0;
}

static int parse_identity_totals(const char *text, int *at, struct arm_totals *t)
{
    int n = 0;
    if (strncmp(text + *at, " claim=", 7))
        return -1;
    *at += 7;
    if (parse_stats(text, at, t->claim) ||
        sscanf(text + *at, " chipmax=%lld/%lld%n", &t->chip_max[0], &t->chip_max[1], &n) != 2)
        return -1;
    *at += n;
    return text[*at] == '/' ? parse_link(text, at, t->link) : 1;
}

/* The first line is the replay source. Each following line is a verdict for one
 * challenger. Only final rows need to be carried into a later ignition. */
static int read_receipt_stat(const char *word, int base, struct arm_stat *s)
{
    unsigned long long v[5];
    for (unsigned i = 0; i < 5; i++) {
        char *end;
        errno = 0;
        v[i] = strtoull(word, &end, base);
        if (end == word || errno || v[i] > (i ? (unsigned long long)LLONG_MAX : UINT_MAX) ||
            *end != (i == 4 ? '\0' : '/'))
            return -1;
        word = end + 1;
    }
    *s = (struct arm_stat){v[0], v[1], v[2], v[3], v[4]};
    return 0;
}

static const char *const reasons[] = {"", "", "", "minutes", "identity", "tail", "hfp"};
static const char *const idents[] = {"chip", "claim", "ap"};

static const char *result_name(enum arm_result result)
{
    return result == ARM_PASS ? "pass" : result == ARM_LOSS ? "loss" : "inconclusive";
}

/* One character per ready ignition: the side, and uppercase for a cut. */
static int read_history(const char *line, int *at, char history[ARM_LEGS + 1])
{
    if (strncmp(line + *at, " legs=", 6)) return 0; /* earlier receipt */
    const char *word = line + *at + 6;
    size_t n = strcspn(word, " ");
    if (!n || n > ARM_LEGS || (strspn(word, "coCOxX") != n && !(n == 1 && *word == '-'))) return -1;
    if (*word != '-') memcpy(history, word, n);
    *at += 6 + (int)n;
    return 0;
}

enum { ARM_LIST_CHANGED = -2 };

static int read_receipts(const char *line, struct arm_trial *t, unsigned missing)
{
    int changed = 0;
    while (*line) {
        char arm[8], result[16], next[8], ident[8], key[8], stats[4][96];
        unsigned final;
        int n = 0;
        if (sscanf(line, "radio_verdict arm=%7s result=%15s next=%7s old=%95s chal=%95s ident=%7s "
                         "%7[a-z]=%95[0-9a-v/],%95[0-9a-v/]%n",
                   arm, result, next, stats[0], stats[1], ident, key, stats[2], stats[3], &n) != 9)
            return -1;
        enum arm_result outcome = ARM_OPEN;
        for (int i = ARM_PASS; i <= ARM_HFP; i++)
            if (!strcmp(result, result_name(i))) {
                if (i <= ARM_LOSS) { outcome = i; break; }
                char why[12];
                int used;
                if (sscanf(line+n, " why=%11s%n", why, &used) == 1 && !strcmp(why, reasons[i])) {
                    outcome = i;
                    n += used;
                    break;
                }
            }
        if (!strcmp(result, "insufficient")) outcome = ARM_MINUTES; /* previous format */
        int end = 0;
        char history[ARM_LEGS + 1] = "";
        if (read_history(line, &n, history) || !outcome || sscanf(line+n, " final=%1u%n", &final, &end) != 1 || final > 1 ||
            n + end > 382 || line[n+end] != '\n')
            return -1;
        line += n + end + 1;
        if (final && arm[0] == 'n' && arm[1] >= '1' && arm[1] <= '4' && !arm[2])
            missing &= ~(1u << (arm[1] - '0'));
        int pos = arm_find(arm), dest = !strcmp(next, "-") ? ARM_CONTINUE :
                                       !strcmp(next, "old") ? (int)arm_count : arm_find(next);
        if (pos < 0 || dest < 0) {
            changed = ARM_LIST_CHANGED;
            continue;
        }
        if (!final) {
            if ((unsigned)pos == t->c) t->verdict = outcome, t->next = dest;
            continue;
        }
        struct arm_receipt *r = &t->final[pos];
        int base = !strcmp(key, "cz") ? 32 : !strcmp(key, "cx") ? 16 : 10;
        if (r->result || dest == ARM_CONTINUE || (strcmp(key, "claim") && base == 10))
            return -1;
        memcpy(r->history, history, sizeof history);
        r->result = outcome;
        r->next = (unsigned)dest;
        for (r->ident = IDENT_CHIP; r->ident <= IDENT_AP && strcmp(ident, idents[r->ident]); r->ident++) {}
        if (r->ident > IDENT_AP) return -1;
        for (unsigned j = 0; j < 2; j++)
            if (read_receipt_stat(stats[j], base, &r->inputs[j]) ||
                read_receipt_stat(stats[j + 2], base, &r->claim[j]))
                return -1;
    }
    return missing ? -1 : changed;
}

static unsigned cut_allowance(unsigned rate, unsigned window, unsigned threshold)
{
    unsigned cap = 2 * (1 + window / threshold);
    unsigned divisor = ARM_TAIL_MS / window;
    unsigned gaps = rate / divisor + (rate % divisor != 0);
    return gaps < cap ? gaps + 1 : cap;
}

int arm_parse(const char *text, struct arm_trial *t)
{
    memset(t, 0, sizeof *t);
    int at = 0, n = 0;
    unsigned gen;
    char ask, side, last, cn[16], dn[16];
    if (sscanf(text, "gen=%u boot=%39s c=%15s dec=%15s ask=%c side=%c last=%c pend=%u rd=%u ready=%u ub=%u na=%u "
                     "gp=%lld gr=%llu s=%n",
               &gen, t->boot, cn, dn, &ask, &side, &last, &t->pend, &t->rd, &t->ready, &t->ub, &t->na, &t->gp,
               &t->gr, &at) != 14 || !at || gen != ARM_GEN)
        return -1;
    /* the challengers by name: a name the list no longer has makes the record void (a list changed by a release) */
    int ci = !strcmp(cn, "-") ? (int)arm_count : arm_find(cn), di = !strcmp(dn, "-") ? -1 : !strcmp(dn, "old") ?
                                                                         (int)arm_count : arm_find(dn);
    int changed = ci < 0 || (di < 0 && strcmp(dn, "-"));
    t->c = ci < 0 ? arm_count : (unsigned)ci;
    t->dec = di;
    if (parse_stats(text, &at, t->totals.s) || strncmp(text + at, " h=", 3))
        return -1;
    at += 3;
    if (parse_hist(text, &at, t->totals.hist))
        return -1;
    int a = side_of(ask), s = side_of(side), l = side_of(last);
    n = 0;
    if (sscanf(text + at, " np=%u%n", &t->np, &n) == 1)
        at += n;
    n = 0;
    if (sscanf(text + at, " fwwait=%u%n", &t->fw_wait, &n) == 1)
        at += n;
    n = 0;
    if (sscanf(text + at, " fwbad=%u%n", &t->fw_bad, &n) == 1)
        at += n;
    if (t->fw_bad > 1 || t->fw_wait > 1)
        return -1;
    if (!strncmp(text + at, " dropped=", 9)) {
        at += 9;
        while (text[at] && text[at] != ' ') {
            size_t len = strcspn(text + at, ", ");
            if (!len || len >= 8 || !text[at + len])
                return -1;
            char name[8];
            snprintf(name, sizeof name, "%.*s", (int)len, text + at);
            int d = arm_find(name);
            if (d >= 0)
                t->dropped |= 1u << d;
            else
                changed = 1;
            at += len;
            if (text[at] == ',')
                at++;
        }
    }
    unsigned frozen = 0; /* one bit per stable arm ID, including arms removed from the list */
    int current_format = 0;
    if (!strncmp(text + at, " claim=", 7)) {
        int status = parse_identity_totals(text, &at, &t->totals);
        current_format = status == 0;
        if (status < 0 || strncmp(text + at, " before=", 8))
            return -1;
        at += 8;
        if (parse_stats(text, &at, t->before.s) || parse_identity_totals(text, &at, &t->before) != status ||
            strncmp(text + at, " h=", 3))
            return -1;
        at += 3;
        if (parse_hist(text, &at, t->before.hist))
            return -1;
        if (sscanf(text + at, " bootclaim=%u peaks=%lld/%lld%n", &t->boot_claim, &t->boot_peak[0],
                   &t->boot_peak[1], &n) != 3 || t->boot_claim > 1)
            return -1;
        at += n;
        /* Frozen link inputs for each final receipt, keyed by its stable list name. */
        while (text[at] == ',') {
            char name[8];
            unsigned id;
            struct arm_link link[2];
            if (sscanf(text + at, ",%u%n", &id, &n) != 1 || id < 1 || id > 4) return -1;
            if (frozen & (1u << id)) return -1;
            frozen |= 1u << id;
            snprintf(name, sizeof name, "n%u", id);
            at += n;
            if (parse_link(text, &at, link)) return -1;
            int pos = arm_find(name);
            if (pos >= 0) memcpy(t->final[pos].link, link, sizeof link);
        }
        if (!strncmp(text + at, " verdict=", 9)) {
            char result[8], next[8];
            if (sscanf(text + at, " verdict=%7s next=%7s%n", result, next, &n) != 2)
                return -1;
            t->verdict = !strcmp(result, "pass") ? ARM_PASS : !strcmp(result, "loss") ? ARM_LOSS : ARM_OPEN;
            int pos = !strcmp(next, "old") ? (int)arm_count : arm_find(next);
            if (!t->verdict) return -1;
            if (pos < 0) changed = 1;
            t->next = (unsigned)pos;
            at += n;
        }
    } else {
        /* Earlier records have no chip provenance or per-boot split. */
        memcpy(t->totals.claim, t->totals.s, sizeof t->totals.s);
        t->boot_claim = 1;
        t->before = t->totals;
        if (s == SIDE_CHAL || s == SIDE_OLD) {
            memset(&t->before.s[s], 0, sizeof t->before.s[s]);
            memset(&t->before.claim[s], 0, sizeof t->before.claim[s]);
            if (s == SIDE_OLD)
                memset(t->before.hist, 0, sizeof t->before.hist);
        }
    }
    int legacy = strncmp(text + at, " tail=", 6) != 0;
    if (!legacy) {
        if (sscanf(text + at, " tail=%u/%u/%u/%u%n", &t->legs, &t->flushed, &t->open200, &t->open1000, &n) != 4 ||
            t->flushed > 1 || t->legs > ARM_LEGS)
            return -1;
        at += n;
        int preview_format = text[at] == '/';
        int rate_format = 0, fixed_format = 0;
        if (preview_format) {
            if (sscanf(text + at, "/%u%n", &t->live, &n) != 1 || t->live > 1) return -1;
            at += n;
            rate_format = text[at] == '/';
            if (rate_format) {
                for (unsigned i = 0; i < 2; i++) {
                    struct arm_gap_rate *r = &t->boot_rate[i];
                    if (sscanf(text + at, "/%u/%u%n", &r->short_gaps, &r->long_gaps, &n) != 2) return -1;
                    at += n;
                }
                if (text[at] == '/') {
                    if (sscanf(text + at, "/1/%lld/%lld%n", &t->guard_play, &t->guard_long, &n) != 2 ||
                        t->guard_play < 0 || t->guard_long < 0) return -1;
                    at += n;
                    fixed_format = 1;
                }
            } else {
                /* This predecessor saved totals without minute maxima. Zero is
                 * exact. A nonempty class keeps a conservative allowance for
                 * this old cut only, without inventing a rate for later legs. */
                for (unsigned i = 0; i < 2; i++) {
                    t->boot_rate[i].short_gaps = t->totals.s[i].g200 > t->before.s[i].g200 ? UINT_MAX : 0;
                    t->boot_rate[i].long_gaps = t->totals.s[i].g1000 > t->before.s[i].g1000 ? UINT_MAX : 0;
                }
                t->live = 0;
            }
        } else {
            /* This predecessor saved its 65 s empirical estimates here. */
            if (s == SIDE_OLD || s == SIDE_CHAL) t->boot_rate[s] = (struct arm_gap_rate){t->open200, t->open1000};
            t->open200 = t->open1000 = 0;
        }
        for (unsigned i = 0; i < 2; i++)
            for (unsigned j = 0; j < 2; j++) {
                struct arm_tail *u = &t->past[i][j];
                if (sscanf(text + at, ",%u/%u/%u%n", &u->cuts, &u->g200, &u->g1000, &n) != 3) return -1;
                at += n;
                if (rate_format && !fixed_format) {
                    /* Round 9 retained a peak per identity group. Its individual
                     * cuts cannot be reconstructed. Freeze their old estimate
                     * once, before adding any more legs. */
                    unsigned fast, slow, short_rate, long_rate;
                    if (sscanf(text + at, "/%u/%u/%u/%u%n", &fast, &slow, &short_rate, &long_rate, &n) != 4 ||
                        fast > u->cuts || slow > u->cuts - fast) return -1;
                    at += n;
                    u->g200 += fast * cut_allowance(short_rate, ARM_PREVIEW_MS, 200) +
                               slow * cut_allowance(short_rate, ARM_TAIL_MS, 200);
                    u->g1000 += fast * cut_allowance(long_rate, ARM_PREVIEW_MS, 1000) +
                                slow * cut_allowance(long_rate, ARM_TAIL_MS, 1000);
                } else if (!rate_format) {
                    const struct arm_stat *all = &t->before.s[i], *claim = &t->before.claim[i];
                    if (!preview_format) {
                        /* The former estimate had no carry-in gap. */
                        u->g200 += u->cuts;
                        u->g1000 += u->cuts;
                    }
                    /* The older subtotal proves a zero peak for this identity
                     * group, even when the save kept no per-minute rates. */
                    if (j ? !claim->g200 : all->g200 == claim->g200) u->g200 = u->cuts;
                    if (j ? !claim->g1000 : all->g1000 == claim->g1000) u->g1000 = u->cuts;
                }
            }
        if (read_history(text, &at, t->history)) return -1;
    } else if (t->dec < 0) {
        /* Earlier open trials have no per-leg closure or exposure data. Keep
         * guard records and their OLD histogram, start the comparison afresh. */
        memset(t->totals.s, 0, sizeof t->totals.s);
        memset(t->totals.claim, 0, sizeof t->totals.claim);
        memset(t->totals.chip_max, 0, sizeof t->totals.chip_max);
        t->before = t->totals;
        t->verdict = ARM_OPEN;
    }
    if (!strncmp(text + at, " score=1", 8)) {
        t->scoring = 1;
        at += 8;
        if (!strncmp(text + at, " hfp=", 5)) {
            if (sscanf(text + at, " hfp=%1u%n", &t->hfp_missing, &n) != 1 || t->hfp_missing > 3)
                return -1;
            at += n;
        }
        if (!strncmp(text + at, " hfp_fallback=1", 15)) {
            t->hfp_fallback = 1;
            at += 15;
        }
    }
    if (strncmp(text + at, " end\n", 5) || strlen(t->boot) != 36 || a < 0 || a > SIDE_CHAL || s < 0 || l < 0 || t->pend > 1 || t->rd > 1 || t->ready > 1)
        return -1;
    int receipts = read_receipts(text + at + 5, t, frozen);
    if (receipts) return receipts;
    if (changed || !current_format) return ARM_LIST_CHANGED;
    if (legacy && t->dec < 0 && t->c < arm_count) {
        memset(&t->final[t->c], 0, sizeof t->final[t->c]);
        t->ready = t->rd = 0;
        t->verdict = ARM_OPEN;
    }
    t->ask = (unsigned)a, t->side = (unsigned)s, t->last = (unsigned)l;
    return 0;
}

static size_t format_stats(char *out, size_t cap, size_t n, const struct arm_stat pair[2])
{
    for (unsigned k = 0; k < 2 && n < cap; k++) {
        const struct arm_stat *s = &pair[k];
        n += (size_t)snprintf(out + n, cap - n, "%s%u/%lld/%lld/%lld/%lld", k ? "," : "",
                              s->boots, s->play, s->g200, s->g1000, s->smax);
    }
    return n;
}

static size_t format_hist(char *out, size_t cap, size_t n, const unsigned hist[ARM_HIST])
{
    for (unsigned i = 0; i < ARM_HIST && n < cap; i++)
        n += (size_t)snprintf(out + n, cap - n, i ? ",%u" : " h=%u", hist[i]);
    return n;
}

static size_t format_link(char *out, size_t cap, size_t n, const struct arm_link link[2])
{
    if (n < cap)
        n += (size_t)snprintf(out + n, cap - n, "/%u/%u/%u/%u", link[0].minutes, link[0].fr,
                              link[1].minutes, link[1].fr);
    return n;
}

static size_t format_identity_totals(char *out, size_t cap, size_t n, const struct arm_totals *t)
{
    if (n < cap)
        n += (size_t)snprintf(out + n, cap - n, " claim=");
    n = format_stats(out, cap, n, t->claim);
    if (n < cap)
        n += (size_t)snprintf(out + n, cap - n, " chipmax=%lld/%lld", t->chip_max[0], t->chip_max[1]);
    return format_link(out, cap, n, t->link);
}

static char leg_mark(const struct arm_trial *t)
{
    if (t->dec >= 0) return 0;
    char mark = 0;
    for (unsigned i = 0; i < 2; i++) {
        if (t->totals.s[i].play > t->before.s[i].play || (t->ready && t->side == i))
            mark = mark ? 'x' : side_name[i];
    }
    if (!mark && t->rd) mark = 'x';
    return mark && !t->flushed ? mark - ('a' - 'A') : mark;
}

static void leg_history(char out[ARM_LEGS + 1], const struct arm_trial *t)
{
    size_t n = strlen(t->history);
    memcpy(out, t->history, n + 1);
    if (n < ARM_LEGS) out[n] = leg_mark(t), out[n + 1] = 0;
}

/* Claim totals stay visible. Only the AP-only trial may decide with them. */
static struct arm_receipt current_receipt(const struct arm_trial *t)
{
    struct arm_receipt r = {.result = t->verdict, .next = t->next};
    leg_history(r.history, t);
    const struct arm_totals *totals = &t->totals;
    int claim = 0;
    for (unsigned i = 0; i < 2; i++) {
        const struct arm_stat *s = &totals->s[i], *c = &totals->claim[i];
        claim |= c->boots || c->play || c->g200 || c->g1000 || c->smax;
        r.inputs[i] = (struct arm_stat){s->boots - c->boots, s->play - c->play, s->g200 - c->g200,
                                        s->g1000 - c->g1000, totals->chip_max[i]};
    }
    if (!(arm_list[t->c].parts & PART_FW)) r.ident = IDENT_AP;
    else if (claim && (r.inputs[0].play < ARM_MIN_PLAY_MS || r.inputs[1].play < ARM_MIN_PLAY_MS))
        r.ident = IDENT_CLAIM;
    if (!claim || r.ident != IDENT_CHIP) memcpy(r.inputs, totals->s, sizeof r.inputs);
    memcpy(r.claim, t->totals.claim, sizeof r.claim);
    memcpy(r.link, t->totals.link, sizeof r.link);
    return r;
}

static size_t write_receipt(char *out, size_t cap, unsigned pos, const struct arm_receipt *r, int final)
{
    char stats[4][96];
    const char *result = result_name(r->result);
    const char *next = r->next == ARM_CONTINUE ? "-" : arm_nm(r->next);
    const char *keys[] = {"claim", "cx", "cz"};
    for (unsigned encoding = 0; encoding < 3; encoding++) {
        unsigned base = encoding == 0 ? 10 : encoding == 1 ? 16 : 32;
        for (unsigned j = 0; j < 4; j++) {
            const struct arm_stat *s = j < 2 ? &r->inputs[j] : &r->claim[j - 2];
            unsigned long long fields[] = {s->boots, s->play, s->g200, s->g1000, s->smax};
            char *dst = stats[j];
            for (unsigned k = 0; k < 5; k++) {
                char digits[24];
                unsigned n = 0;
                do {
                    digits[n++] = "0123456789abcdefghijklmnopqrstuv"[fields[k] % base];
                    fields[k] /= base;
                } while (fields[k]);
                if (k) *dst++ = '/';
                while (n) *dst++ = digits[--n];
            }
            *dst = 0;
        }
        int n = snprintf(out, cap, "radio_verdict arm=%s result=%s next=%s old=%s chal=%s ident=%s %s=%s,%s%s%s legs=%s final=%d\n",
                         arm_nm(pos), result, next, stats[0], stats[1], idents[r->ident], keys[encoding],
                         stats[2], stats[3], r->result >= ARM_MINUTES ? " why=" : "", reasons[r->result],
                         *r->history ? r->history : "-", final);
        if (n <= 383) return (size_t)n;
    }
    return 0; /* all four full-width tuples fit in base 32 */
}

void arm_format(const struct arm_trial *t, char *out, size_t cap)
{
    size_t n = (size_t)snprintf(out, cap,
                                "gen=%u boot=%s c=%s dec=%s ask=%c side=%c last=%c pend=%u rd=%u ready=%u ub=%u na=%u "
                                "gp=%lld gr=%llu s=",
                                ARM_GEN, t->boot, t->c < ARM_LIST ? arm_nm(t->c) : "-",
                                t->dec < 0 ? "-" : arm_nm((unsigned)t->dec), side_name[t->ask], side_name[t->side],
                                side_name[t->last], t->pend, t->rd, t->ready, t->ub, t->na, t->gp, t->gr);
    n = format_stats(out, cap, n, t->totals.s);
    n = format_hist(out, cap, n, t->totals.hist);
    if (n < cap)
        n += (size_t)snprintf(out + n, cap - n, " np=%u", t->np);
    if (t->fw_wait && n < cap)
        n += (size_t)snprintf(out + n, cap - n, " fwwait=1");
    if (t->fw_bad && n < cap)
        n += (size_t)snprintf(out + n, cap - n, " fwbad=1");
    if (t->dropped && n < cap) {
        const char *prefix = " dropped=";
        for (unsigned i = 0; i < ARM_LIST && n < cap; i++)
            if (t->dropped & (1u << i)) {
                n += (size_t)snprintf(out + n, cap - n, "%s%s", prefix, arm_nm(i));
                prefix = ",";
            }
    }
    n = format_identity_totals(out, cap, n, &t->totals);
    if (n < cap)
        n += (size_t)snprintf(out + n, cap - n, " before=");
    n = format_stats(out, cap, n, t->before.s);
    n = format_identity_totals(out, cap, n, &t->before);
    n = format_hist(out, cap, n, t->before.hist);
    if (n < cap)
        n += (size_t)snprintf(out + n, cap - n, " bootclaim=%u peaks=%lld/%lld", t->boot_claim,
                              t->boot_peak[0], t->boot_peak[1]);
    for (unsigned i = 0; i < arm_count && n < cap; i++) {
        if (!t->final[i].result) continue;
        n += (size_t)snprintf(out + n, cap - n, ",%s", arm_nm(i) + 1);
        n = format_link(out, cap, n, t->final[i].link);
    }
    if ((t->verdict == ARM_PASS || t->verdict == ARM_LOSS) && n < cap)
        n += (size_t)snprintf(out + n, cap - n, " verdict=%s next=%s",
                              t->verdict == ARM_PASS ? "pass" : "loss", arm_nm(t->next));
    if (n < cap)
        n += (size_t)snprintf(out + n, cap - n, " tail=%u/%u/%u/%u/%u", t->legs, t->flushed, t->open200, t->open1000, t->live);
    for (unsigned i = 0; i < 2 && n < cap; i++)
        n += (size_t)snprintf(out + n, cap - n, "/%u/%u", t->boot_rate[i].short_gaps, t->boot_rate[i].long_gaps);
    if (n < cap)
        n += (size_t)snprintf(out + n, cap - n, "/1/%lld/%lld", t->guard_play, t->guard_long);
    for (unsigned i = 0; i < 2; i++)
        for (unsigned j = 0; j < 2 && n < cap; j++) {
            const struct arm_tail *u = &t->past[i][j];
            n += (size_t)snprintf(out + n, cap - n, ",%u/%u/%u", u->cuts, u->g200, u->g1000);
        }
    if (n < cap)
        n += (size_t)snprintf(out + n, cap - n, " legs=%s score=1", *t->history ? t->history : "-");
    if (t->hfp_missing && n < cap)
        n += (size_t)snprintf(out + n, cap - n, " hfp=%u", t->hfp_missing);
    if (t->hfp_fallback && n < cap)
        n += (size_t)snprintf(out + n, cap - n, " hfp_fallback=1");
    if (n < cap)
        n += (size_t)snprintf(out + n, cap - n, " end\n");
    for (unsigned i = 0; i < arm_count && n < cap; i++)
        if (t->final[i].result)
            n += write_receipt(out + n, cap - n, i, &t->final[i], 1);
    if (t->verdict && t->c < arm_count && !t->final[t->c].result && n < cap) {
        struct arm_receipt r = current_receipt(t);
        write_receipt(out + n, cap - n, t->c, &r, 0);
    }
}

/* 32-bit ARM has no __int128. Three base-2^28 digits hold each counter.
 * Even three full digit products times six fit in a uint64_t. */
static void scaled_product(uint64_t x, uint64_t y, unsigned scale, uint32_t out[5])
{
    const uint32_t mask = (1u << 28) - 1;
    uint64_t columns[5] = {0};
    for (unsigned i = 0; i < 3; i++, x >>= 28) {
        uint64_t v = y;
        for (unsigned j = 0; j < 3; j++, v >>= 28)
            columns[i + j] += (x & mask) * (v & mask);
    }
    uint64_t carry = 0;
    for (unsigned i = 0; i < 5; i++) {
        uint64_t n = columns[i] * scale + carry;
        out[i] = n & mask;
        carry = n >> 28;
    }
}

/* 5 * (gb - 2) * pa > 6 * ga * pb, with both playing times in ms. */
static int worse(long long ga, long long gb, long long pa, long long pb)
{
    if (gb <= 2)
        return 0;
    uint32_t left[5], right[5];
    scaled_product(gb - 2, pa, 5, left);
    scaled_product(ga, pb, 6, right);
    for (int i = 4; i >= 0; i--)
        if (left[i] != right[i])
            return left[i] > right[i];
    return 0;
}

const char *arm_decide_one(const struct arm_stat *a, const struct arm_stat *b)
{
    if (a->play < ARM_MIN_PLAY_MS || b->play < ARM_MIN_PLAY_MS)
        return "insufficient";
    if (worse(a->g200, b->g200, a->play, b->play) || worse(a->g1000, b->g1000, a->play, b->play))
        return "a";
    if (b->smax >= ARM_STALL_DECIDE_MS && b->smax > a->smax)
        return "a";
    return "b";
}

static long long plus(long long value, long long extra)
{
    return value > LLONG_MAX - extra ? LLONG_MAX : value + extra;
}

/* Store ceil(65 s * rate). Since 65 is a multiple of five, rescaling
 * this integer gives exactly ceil(5 s * rate), even for a partial minute. */
static unsigned scaled_rate(unsigned count, long long ms, unsigned threshold)
{
    unsigned long long product = (unsigned long long)count * ARM_TAIL_MS;
    unsigned long long rate = product / ms + (product % ms != 0);
    unsigned cap = 2 * (1 + ARM_TAIL_MS / threshold);
    return rate < cap ? (unsigned)rate : cap;
}

static void keep_peak(unsigned *peak, unsigned value)
{
    if (value > *peak) *peak = value;
}

/* Fold the cut allowance into the identity group for this leg only. */
static void close_leg(struct arm_trial *t)
{
    if (t->dec >= 0) return;
    char history[ARM_LEGS + 1] = "";
    leg_history(history, t);
    for (unsigned i = 0; i < 2; i++) {
        int sampled = t->totals.s[i].play > t->before.s[i].play;
        if (!sampled && !(t->ready && t->side == i)) continue;
        if (!t->flushed) {
            struct arm_tail *u = &t->past[i][t->boot_claim];
            struct arm_gap_rate r = t->boot_rate[i];
            if (t->side == i && t->live) {
                keep_peak(&r.short_gaps, scaled_rate(t->open200, 60000, 200));
                keep_peak(&r.long_gaps, scaled_rate(t->open1000, 60000, 1000));
            }
            /* A resumed predecessor can publish previews but still lack
             * saved rates for the earlier part of this same ignition. */
            unsigned window = t->live && r.short_gaps != UINT_MAX && r.long_gaps != UINT_MAX
                              ? ARM_PREVIEW_MS : ARM_TAIL_MS;
            u->cuts++;
            u->g200 += cut_allowance(r.short_gaps, window, 200);
            u->g1000 += cut_allowance(r.long_gaps, window, 1000);
        }
    }
    memcpy(t->history, history, sizeof history);
    t->legs = (unsigned)strlen(history);
    t->ready = 0;
}

static int high_loss(const struct arm_link *high, const struct arm_link *low)
{
    /* At least 20 retransmits/min AND 50% more than the other radio. */
    return (uint64_t)high->fr >= 20ULL * high->minutes &&
           (uint64_t)high->fr * low->minutes * 2 >= (uint64_t)low->fr * high->minutes * 3;
}

static enum arm_result comparison(const struct arm_trial *t)
{
    struct arm_receipt r = current_receipt(t);
    for (unsigned i = 0; i < 2; i++)
        if ((t->hfp_missing & (1u << i)) &&
            (r.inputs[i].play < ARM_MIN_PLAY_MS || r.link[i].minutes < 10))
            return ARM_HFP;
    if (r.ident == IDENT_CLAIM) return ARM_IDENTITY;
    if (r.inputs[0].play < ARM_MIN_PLAY_MS || r.inputs[1].play < ARM_MIN_PLAY_MS)
        return t->legs >= ARM_LEGS && strpbrk(t->history, "xX") ? ARM_IDENTITY : ARM_MINUTES;
    /* Give the audio veto the OLD-favouring tail. A measured stall can also
     * retire the challenger when even OLD's cut tail could not match it. */
    struct arm_stat audio[2] = {r.inputs[0], r.inputs[1]};
    long long old_stall_ceiling = audio[0].smax;
    for (unsigned j = 0; j <= (unsigned)(r.ident == IDENT_AP); j++) {
        const struct arm_tail *o = &t->past[SIDE_OLD][j], *c = &t->past[SIDE_CHAL][j];
        audio[0].play = plus(audio[0].play, (long long)o->cuts * ARM_TAIL_MS);
        audio[1].g200 = plus(audio[1].g200, c->g200);
        audio[1].g1000 = plus(audio[1].g1000, c->g1000);
        if (o->cuts) old_stall_ceiling = plus(audio[0].smax, ARM_TAIL_MS);
    }
    if (audio[1].smax >= ARM_STALL_DECIDE_MS && audio[1].smax > old_stall_ceiling) return ARM_LOSS;
    const struct arm_link *old = &r.link[SIDE_OLD], *chal = &r.link[SIDE_CHAL];
    if (old->minutes < 10 || chal->minutes < 10) return ARM_MINUTES;
    if (high_loss(chal, old)) return ARM_LOSS;
    /* A near-quiet challenger can also improve on an ordinary OLD. */
    int quiet = chal->fr <= chal->minutes && old->fr >= 4ULL * old->minutes;
    if ((quiet || high_loss(old, chal)) && *arm_decide_one(&audio[0], &audio[1]) == 'b') return ARM_PASS;
    return ARM_TAIL;
}

static void next_challenger(struct arm_trial *t)
{
    if (t->last != SIDE_NONE || t->legs || t->pend) t->ask = SIDE_CHAL;
    t->c++;
    t->history[0] = 0;
    t->legs = 0;
    memset(t->past[SIDE_CHAL], 0, sizeof t->past[SIDE_CHAL]);
    memset(&t->totals.s[SIDE_CHAL], 0, sizeof t->totals.s[SIDE_CHAL]);
    memset(&t->totals.claim[SIDE_CHAL], 0, sizeof t->totals.claim[SIDE_CHAL]);
    t->totals.chip_max[SIDE_CHAL] = 0;
    t->totals.link[SIDE_CHAL] = (struct arm_link){0};
    t->hfp_missing &= ~(1u << SIDE_CHAL);
    t->last = SIDE_NONE;
    t->ub = t->na = t->np = 0;
    t->guard_play = t->guard_long = 0;
}

unsigned arm_plan(struct arm_trial *t, unsigned *dropped)
{
    for (;;) {
        if (t->dec >= 0) {
            if ((unsigned)t->dec == ARM_LIST)
                return SIDE_OLD;
            if (!(*dropped & (1u << t->dec)))
                return SIDE_CHAL;
            t->c = (unsigned)t->dec;
            t->dec = -1;
        }
        while (t->c < ARM_LIST && (*dropped & (1u << t->c)))
            next_challenger(t);
        if (t->c >= ARM_LIST) {
            t->dec = (int)ARM_LIST; /* the list is exhausted: OLD for good */
            return SIDE_OLD;
        }
        int cp = t->totals.s[SIDE_CHAL].play >= ARM_MIN_PLAY_MS, op = t->totals.s[SIDE_OLD].play >= ARM_MIN_PLAY_MS;
        const struct arm_receipt *final = &t->final[t->c];
        enum arm_result result = final->result ? final->result : comparison(t);
        if (result == ARM_PASS) {
            t->dec = (int)t->c;
            return SIDE_CHAL;
        }
        if (result == ARM_LOSS || final->result || t->legs >= ARM_LEGS) {
            if (result == ARM_HFP) {
                t->dec = (int)ARM_LIST; /* insufficient SCO coverage: stay on OLD until INSTALL */
                return SIDE_OLD;
            }
            *dropped |= 1u << t->c;
            continue;
        }
        /* Fresh trials ask for OLD. A saved, not-yet-eligible request stays due. */
        if (cp == op && t->last == SIDE_NONE) return t->ask;
        if (cp == op)
            return t->last == SIDE_CHAL ? SIDE_OLD : SIDE_CHAL;
        return cp ? SIDE_OLD : SIDE_CHAL;
    }
}

unsigned arm_median(const struct arm_trial *t, unsigned *n)
{
    unsigned total = 0, run = 0;
    for (unsigned i = 0; i < ARM_HIST; i++)
        total += t->totals.hist[i];
    *n = total;
    for (unsigned i = 0; i < ARM_HIST; i++)
        if ((run += t->totals.hist[i]) * 2 >= total && total)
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
    return n >= ARM_MEDIAN_MIN && m < ARM_HIST - 1 && rate > ARM_RATE_FLOOR && rate > 2 * m;
}

int arm_orderly(const char *reason)
{
    /* vwin.c's list (the owner's stop, a USB takeover, the daemon's or the service's own shutdowns; "ap-lost" has
       its own guard, arm_ap_lost), the phone's orderly end of the projection, and the arm's own restart */
    return vwin_excused(reason) || !strcmp(reason, "session-stopped") || !strcmp(reason, "radio-arm");
}

static struct arm_trial g;
/* A minute worker owns the staging names until its result is collected. */
static int g_polling, g_sample_queued, g_sample_writing, g_retire_queued;
static int g_adverse; /* new evidence since the last sample worker took its snapshot */
static int g_stale;           /* the last radio checkpoint did not reach durable storage */
static int g_ok;              /* the boot's record is on flash: a challenger may run */
static unsigned g_dropped, g_blocked;    /* dropped challengers (mask) */
static char g_why[ARM_MAX][24];
static unsigned g_force;      /* the challenger's AP-start parts in the AP start in force */
static int g_running = -1;    /* the side whose totals this boot's data feed; -1 none */
static int g_restart, g_wireless, g_streak, g_dirty;
static int g_played, g_play_requested, g_play_observed, g_booting, g_retire_pending, g_wait;
enum { FW_UNKNOWN = PART_FW + 1 };
static unsigned g_fw;          /* the image the selector really loaded (PART_PSI, PART_TIM, 0 stock) */
static unsigned g_asked, g_asked_pos;       /* the image want asked for at this boot's Wi-Fi start (as on flash at the boot) */
static int g_no_radio_dir;     /* there is no selector directory to put a request in */
static char g_want[8] = "n/a"; /* what want says now */

static const char *fw_name(unsigned parts)
{
    return parts == FW_UNKNOWN ? "unknown" : parts & PART_PSI ? "psi" : parts & PART_TIM ? "tim" : "stock";
}

/* the challenger this boot's CHAL side means */
static unsigned current(const struct arm_trial *t)
{
    return t->dec >= 0 ? (unsigned)t->dec : t->c;
}

/* the challengers with a firmware image */
static unsigned image_mask(unsigned image)
{
    unsigned m = 0;
    for (unsigned i = 0; i < arm_count; i++)
        if (arm_list[i].parts & image)
            m |= 1u << i;
    return m;
}

static void evaluate(struct arm_trial *t)
{
    t->verdict = ARM_OPEN;
    if ((t->fw_bad && t->legs + t->rd < ARM_LEGS) || t->dec >= 0 || t->c >= arm_count || t->final[t->c].result ||
        ((g_dropped | g_blocked) & (1u << t->c)))
        return;
    if (!t->legs && !t->rd && !t->totals.s[SIDE_CHAL].play)
        return; /* OLD's inherited pool alone does not start the next challenger */
    if (!t->totals.s[0].play && !t->totals.s[1].play && !t->hfp_missing && t->legs + t->rd < ARM_LEGS)
        return;
    struct arm_trial next = *t;
    close_leg(&next);
    t->verdict = comparison(&next);
    t->next = ARM_CONTINUE;
    if (t->verdict == ARM_PASS || t->verdict == ARM_LOSS || next.legs >= ARM_LEGS) {
        unsigned d = g_dropped | g_blocked;
        arm_plan(&next, &d);
        t->next = current(&next);
    }
}

static int save(void)
{
    char text[8192];
    g.dropped = g_dropped;
    evaluate(&g);
    arm_format(&g, text, sizeof text);
    int rc = atomic_file_staged(ARM_STAGE, ARM_FILE, text);
    g_stale = rc != 0;
    if (rc)
        note("radio_arm_save_failed errno=%d", errno);
    else
        g_dirty = g_adverse = 0;
    return rc;
}

static int chal_in_force(void)
{
    return g.side == SIDE_CHAL && current(&g) < ARM_LIST && !(g_dropped & (1u << current(&g)));
}

static void running(void)
{
    g_running = -1;
    if (g_ok && chal_in_force() && g_force == (arm_list[current(&g)].parts & PART_AP))
        g_running = SIDE_CHAL;
    else if (g.side != SIDE_NONE && !g_fw && !g_force)
        g_running = SIDE_OLD;
}

/* The next boot's need: this boot's side again unless it became eligible; a challenger that lost or was dropped
   gives way to the next one (on a copy: nothing is decided here). */
static unsigned next_fw(unsigned *pos)
{
    if (g.hfp_fallback)
        return 0;
    struct arm_trial t = g;
    unsigned d = g_dropped | g_blocked;
    if (g.ready)
        t.last = g.side;
    close_leg(&t);
    unsigned side = arm_plan(&t, &d);
    if (side != SIDE_CHAL)
        return 0;
    unsigned next = current(&t);
    unsigned image = arm_list[next].parts & PART_FW;
    if (image)
        *pos = next;
    return image;
}

/* want (CMU TUNE's radio directory): one line, written whole (tmp, fsync, rename, directory fsync) and only when
   it changes; a missing directory (the CMU TUNE item radio not installed) is "n/a" */
static int want_write(const char *retirement)
{
    char dir[PATH_MAX - 32], path[PATH_MAX], tmp[PATH_MAX], text[640], now[640] = "";
    if (g_retire_pending && !retirement)
        return -1; /* want carries the durable retirement until the canonical copy lands */
    snprintf(dir, sizeof dir, "%s", setting("WAA_RADIO_DIR", "/data_persist/cmu-tune/radio"));
    snprintf(path, sizeof path, "%s/want", dir);
    snprintf(tmp, sizeof tmp, "%s/.want.new", dir);
    unsigned pos = g.c;
    const char *fw = fw_name(g_ok && g_fw != FW_UNKNOWN && !retirement ? next_fw(&pos) : 0);
    snprintf(text, sizeof text, "fw=%s gen=%u seq=%u\n%s", fw, ARM_GEN, pos, retirement ? retirement : "");
    if (read_text(path, now, sizeof now) > 0 && !strcmp(now, text)) {
        snprintf(g_want, sizeof g_want, "%s", fw);
        return 0;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        if (errno != ENOENT)
            note("radio_arm_want_failed errno=%d", errno);
        snprintf(g_want, sizeof g_want, "n/a");
        return -1;
    }
    size_t len = strlen(text);
    int bad = write(fd, text, len) != (ssize_t)len || fsync(fd);
    if (close(fd) || bad || rename(tmp, path)) {
        unlink(tmp);
        note("radio_arm_want_failed errno=%d", errno);
        snprintf(g_want, sizeof g_want, "n/a");
        return -1;
    }
    fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    bad = fd < 0 || fsync(fd);
    if (fd >= 0)
        close(fd);
    snprintf(g_want, sizeof g_want, "%s", fw);
    return bad ? -1 : 0;
}

static void publish_checkpoint(void)
{
    if (g.dec >= 0 || g.hfp_fallback) {
        /* Commit the guard state before writing the request so a same-boot
         * daemon restart can reconstruct it. */
        g_ok = !save();
        if (g_ok && want_write(NULL) && !g_no_radio_dir) g_ok = 0;
    } else {
        /* Publish the forecast first. After a cut the next ignition
         * decides using only the trial totals that reached flash. */
        int want_failed = want_write(NULL) && !g_no_radio_dir;
        g_ok = !want_failed && !save();
    }
    if (!g_ok) {
        g_stale = 1;
        want_write(NULL);
    }
}

/* Retain older reason words. A malformed token has no printable provenance. */
static const char *reason_word(const char *why)
{
    size_t n = strspn(why, "abcdefghijklmnopqrstuvwxyz-");
    return n && n < sizeof g_why[0] && !why[n] ? why : "unreadable";
}

/* absent: nothing dropped; a line of an older generation: void; anything unreadable: every challenger dropped */
static int retired_parse(char *text, int n)
{
    int bad = n <= 0, changed = 0;
    for (char *save = NULL, *l = n > 0 ? strtok_r(text, "\n", &save) : NULL; l && !bad; l = strtok_r(NULL, "\n", &save)) {
        unsigned gen;
        char a[8], why[24];
        if (sscanf(l, "gen=%u arm=%7s why=%23s", &gen, a, why) != 3) {
            bad = 1;
            break;
        }
        if (gen < ARM_GEN)
            continue;
        int f = arm_find(a);
        if (f < 0) {
            changed = 1;
            continue;
        }
        g_dropped |= 1u << f;
        snprintf(g_why[f], sizeof g_why[f], "%s", reason_word(why));
    }
    if (bad)
        for (unsigned k = 0; k < ARM_LIST; k++)
            if (!(g_dropped & (1u << k))) {
                g_dropped |= 1u << k;
                snprintf(g_why[k], sizeof g_why[k], "unreadable");
            }
    return changed;
}

static void retired_format(char *text, size_t cap)
{
    size_t n = 0;
    text[0] = 0;
    for (unsigned k = 0; k < ARM_LIST; k++)
        if (g_dropped & (1u << k))
            n += (size_t)snprintf(text + n, cap - n, "gen=%u arm=%s why=%s\n", ARM_GEN, arm_nm(k), g_why[k]);
}

static int retired_read(void)
{
    char text[640], path[PATH_MAX];
    g_dropped = 0;
    int changed = 0;
    int n = read_text(RETIRED_FILE, text, sizeof text);
    if (n >= 0 || errno != ENOENT)
        changed = retired_parse(text, n);

    /* An interrupted retirement may still be on want's stock transaction.
       Recover it before replacing want with a new request. */
    snprintf(path, sizeof path, "%s/want", setting("WAA_RADIO_DIR", "/data_persist/cmu-tune/radio"));
    n = read_text(path, text, sizeof text);
    char *tail = NULL;
    if (n < 0 && errno == ENOENT) {
        /* INSTALL may have removed the stock request after its rename and
         * before the canonical retirement landed. Its staged rows survive. */
        n = read_text(RETIRED_STAGE, text, sizeof text);
        if (n >= 0 || errno != ENOENT) tail = text;
    } else if (n > 0 && !strncmp(text, "fw=stock ", 9)) {
        char *end = strchr(text, '\n');
        if (end && end[1]) tail = end + 1, n = (int)strlen(tail);
    }
    if (tail) {
        unsigned before = g_dropped;
        changed |= retired_parse(tail, n);
        if (!changed && before != g_dropped) {
            retired_format(text, sizeof text);
            g_retire_pending = atomic_file_staged(ARM_STAGE, RETIRED_FILE, text) != 0;
        }
        if (!changed && !g_retire_pending) unlink(RETIRED_STAGE);
    }
    if (changed) g_retire_pending = 1;
    return changed;
}

/* A stock request and its retirement rows form one transaction. The
   selector refuses a multi-line request and loads stock. */
static const char *boot_identity(void);

static int persist_retirement(void)
{
    char text[512];
    retired_format(text, sizeof text);
    /* The stock request still lands first. Prepare its other durable copy
     * outside the installer's radio directory before making the request. */
    int prepared = !stage_file(RETIRED_STAGE, text) && !sync_parent(RETIRED_STAGE);
    int staged = !g_no_radio_dir && !want_write(text);
    int failed = prepared ? (rename(RETIRED_STAGE, RETIRED_FILE) || sync_parent(RETIRED_FILE))
                          : atomic_file_staged(RETIRED_STAGE, RETIRED_FILE, text) != 0;
    g_retire_pending = failed;
    if (failed && !staged && !g_no_radio_dir)
        want_write(text); /* make a second attempt at the stock transaction */
    if (!g_booting) {
        if (save())
            g_ok = 0;
        else if (!staged)
            g_retire_pending = 0; /* the trial record is the durable copy */
        want_write(NULL);
    }
    return failed;
}

static int defer_checkpoint(void)
{
    return g_polling || g_sample_queued || g_sample_writing;
}

static void drop(unsigned mask, const char *why, const char *detail, int restart)
{
    mask &= ~g_dropped & ((1u << ARM_LIST) - 1);
    if (!mask)
        return;
    unsigned cur = current(&g);
    int was = g_running == SIDE_CHAL && (mask & (1u << cur));
    g_dropped |= mask;
    g_dirty = 1;
    for (unsigned k = 0; k < ARM_LIST; k++)
        if (mask & (1u << k))
            snprintf(g_why[k], sizeof g_why[k], "%s", reason_word(why));
    if (g.dec >= 0 && (unsigned)g.dec < ARM_LIST && (mask & (1u << g.dec)))
        g.dec = -1;
    if (was)
        g.side = g_fw ? SIDE_NONE : SIDE_OLD;

    int deferred = defer_checkpoint();
    int failed = 0;
    if (deferred)
        g_retire_queued = g_sample_queued = 1;
    else
        failed = persist_retirement();
    int ap = restart && was && g_force;
    if (ap)
        g_restart = 1;
    for (unsigned k = 0; k < ARM_LIST; k++)
        if (mask & (1u << k))
            note("radio_arm_retired arm=%s why=%s pos=%u%s restart=%s want=%s%s ident=%s", arm_nm(k), why, k + 1, detail,
                 ap && k == cur ? "yes" : "no", g_want, failed ? " write=failed" : deferred ? " write=pending" : "", boot_identity());
    running();
}

static const char *boot_identity(void)
{
    if (g.fw_bad)
        return "refuted";
    if (g_fw == FW_UNKNOWN || fwr_firmware_unverified())
        return "pending";
    return g.boot_claim || fwr_firmware_claim() ? "claim" : "chip";
}

static const char *score_identity(const struct arm_trial *t)
{
    for (unsigned i = 0; i < 2; i++) {
        const struct arm_stat *s = &t->totals.claim[i];
        if (s->boots || s->play || s->g200 || s->g1000 || s->smax)
            return "claim";
    }
    return "chip";
}

static void trial_rows(void)
{
    char ret[160] = "-", med[16] = "-";
    unsigned n, m = arm_median(&g, &n), k = 0;
    if (n)
        snprintf(med, sizeof med, "%u", m);
    for (unsigned i = 0; i < ARM_LIST; i++)
        if (g_dropped & (1u << i))
            k += (unsigned)snprintf(ret + k, sizeof ret - k, "%s%s:%s", k ? "," : "", arm_nm(i), g_why[i]);
    const char *dec = g.dec < 0 ? "-" : arm_nm((unsigned)g.dec);
    note("radio_trial pos=%u chal=%s side=%s fw=%s want=%s dropped=%s decided=%s ident=%s", g.c < ARM_LIST ? g.c + 1 : 0,
         g.c < ARM_LIST ? arm_nm(g.c) : "-", g.side == SIDE_OLD ? "old" : g.side == SIDE_CHAL ? "chal" : "none",
         fw_name(g_fw), g_want, ret, dec, boot_identity());
    const struct arm_stat *o = &g.totals.s[SIDE_OLD], *c = &g.totals.s[SIDE_CHAL];
    note("radio_trial old=%u/%lld/%lld/%lld/%lld chal=%u/%lld/%lld/%lld/%lld median_old=%s/%u ident=%s", o->boots, o->play,
         o->g200, o->g1000, o->smax, c->boots, c->play, c->g200, c->g1000, c->smax, med, n, score_identity(&g));
}

static int fw_report(const char *boot, unsigned *image)
{
    char line[256];
    *image = FW_UNKNOWN;
    if (read_text(setting("WAA_RADIO_PICK", "/tmp/cmutune-radio"), line, sizeof line) <= 0)
        return 0;
    line[strcspn(line, "\n")] = 0;
    const char *tag = strstr(line, " boot=");
    if (tag && (strcspn(tag + 6, " \n") != 36 || strncmp(tag + 6, boot, 36)))
        return 0;
    /* Stock init_cmu mounts a fresh /tmp tmpfs. The packaged selector's
       untagged report therefore belongs to this Linux boot. */
    const char *p = strstr(line, " fw=");
    if (strncmp(line, "radio_pick ", 11))
        return 0;
    if (!p)
        return 1;
    p += 4;
    size_t k = strcspn(p, " \n");
    if (k == 3 && !strncmp(p, "psi", 3))
        *image = PART_PSI;
    else if (k == 3 && !strncmp(p, "tim", 3))
        *image = PART_TIM;
    else if (k == 5 && !strncmp(p, "stock", 5))
        *image = 0;
    return 1;
}

int arm_boot_available(const char *boot)
{
    unsigned image;
    const char *dir = setting("WAA_RADIO_DIR", "/data_persist/cmu-tune/radio");
    return (access(dir, F_OK) && errno == ENOENT) ||
           fw_report(boot, &image) || !access(setting("WAA_WIFI_READY", "/var/run/start_wifi_ready"), F_OK);
}

int arm_boot_pending(void)
{
    return g_wait;
}

static int read_fw(const char *boot, int timed_out)
{
    char line[200], path[PATH_MAX];
    const char *dir = setting("WAA_RADIO_DIR", "/data_persist/cmu-tune/radio");
    g_asked = 0;
    g_asked_pos = ARM_LIST;
    g_no_radio_dir = access(dir, F_OK) && errno == ENOENT;
    g_fw = FW_UNKNOWN;
    if (!timed_out && !fw_report(boot, &g_fw) && g_no_radio_dir)
        g_fw = 0;
    snprintf(path, sizeof path, "%s/want", dir);
    char image[8];
    unsigned gen, pos;
    int used = 0;
    int n = read_text(path, line, sizeof line);
    if (n > 0 &&
        sscanf(line, "fw=%7s gen=%u seq=%u%n", image, &gen, &pos, &used) == 3 && !strcmp(line + used, "\n") &&
        gen == ARM_GEN && pos < arm_count && !strcmp(image, fw_name(arm_list[pos].parts))) {
        g_asked = arm_list[pos].parts & PART_FW;
        g_asked_pos = pos;
    }
    return !g_no_radio_dir && n < 0 && errno == ENOENT;
}

static void boot_trial(const char *boot, enum arm_action action)
{
    memset(&g, 0, sizeof g);
    memset(g_why, 0, sizeof g_why);
    g_stale = g_ok = g_restart = g_wireless = g_streak = g_dirty = g_adverse = 0;
    g_played = g_play_requested = g_play_observed = g_retire_pending = 0;
    g_booting = 1;
    g_force = g_blocked = 0;
    g_running = -1;
    snprintf(g_want, sizeof g_want, "n/a");
    g_wait = action == ARM_BOOT && !arm_boot_available(boot);
    if (g_wait)
        return;
    int timed_out = action == ARM_BOOT_TIMEOUT;
    if (timed_out)
        note("radio_arm_selector_timeout fw=unknown");
    int want_cleared = read_fw(boot, timed_out);
    int changed = retired_read();
    char ap_try[32];
    if (read_text("ap-tuned-try", ap_try, sizeof ap_try) > 0 && strtoul(ap_try, NULL, 10) >= 2)
        g_blocked = image_mask(PART_AP);
    char text[8192];
    struct arm_trial old;
    int n = read_text(ARM_FILE, text, sizeof text);
    int parsed = n > 0 ? arm_parse(text, &old) : -1;
    changed |= parsed == ARM_LIST_CHANGED;
    int score_changed = !parsed && !old.scoring && old.dec < 0 && old.c < arm_count &&
                        old.final[old.c].result != ARM_PASS;
    /* Touch INSTALL clears want after stopping the previous daemon. Retry
     * only the comparison parked for SCO coverage, keeping any named drops. */
    int retry_hfp = !parsed && want_cleared && strcmp(old.boot, boot) &&
                    old.c < arm_count && !(old.dropped & (1u << old.c)) &&
                    ((old.final[old.c].result == ARM_HFP && old.final[old.c].next == ARM_LIST) ||
                     (old.verdict == ARM_HFP && old.next == ARM_LIST));
    changed |= score_changed || retry_hfp;
    int have = !parsed && !changed;
    if (changed)
        note("radio_arm_migration saved=fresh");
    else if (!have && (n >= 0 || errno != ENOENT))
        note("radio_arm_invalid saved=fresh");
    if (!parsed || parsed == ARM_LIST_CHANGED) {
        for (unsigned i = 0; i < ARM_LIST; i++)
            if ((old.dropped & ~g_dropped) & (1u << i))
                snprintf(g_why[i], sizeof g_why[i], "record");
        g_dropped |= old.dropped;
    }
    if (have && strcmp(old.boot, boot)) {
        evaluate(&old);
        if (old.verdict && old.next != ARM_CONTINUE) {
            /* Keep the receipt AND its replay source in one fsynced checkpoint
             * before retiring a loser or replacing this boot's counters. */
            old.final[old.c] = current_receipt(&old);
            g = old;
            if (save()) {
                g.boot[0] = 0;
                g_booting = 0;
                want_write(NULL);
                return;
            }
        } else if (old.c < arm_count && old.final[old.c].result && old.dec < 0) {
            /* A cut after rename can leave the receipt visible without a
             * confirmed directory sync. Fence it again before advancing. */
            if (sync_parent(ARM_FILE)) {
                g_stale = 1;
                g_booting = 0;
                want_write(NULL);
                return;
            }
        }
    }
    if (have && !strcmp(old.boot, boot)) { /* the daemon relaunched in the same boot */
        g = old;
        evaluate(&g);
        if (g.flushed && g.dec < 0) {
            /* A relaunched coordinator can take another connection this boot.
             * Arm the cut allowance before admitting it. */
            g.flushed = 0;
            g_dirty = 1;
        }
        if (!g.scoring || (g.verdict && !strstr(text, " final=0\n")))
            g_dirty = 1; /* upgrade a parked predecessor even without another sample */
        if (g.fw_bad)
            g_fw = FW_UNKNOWN;
        if (g.side == SIDE_CHAL &&
            (current(&g) >= ARM_LIST || (arm_list[current(&g)].parts & PART_FW) != g_fw)) {
            if (g.ready)
                g.last = g.side;
            g.side = g_fw ? SIDE_NONE : SIDE_OLD;
            g.ready = g.pend = g.fw_wait = 0;
            g_dirty = 1;
        } else if (g.side == SIDE_OLD && g_fw) {
            g.side = SIDE_NONE;
            g.ready = g.fw_wait = 0;
            g_dirty = 1;
        }
        g_ok = !g_retire_pending && (!g_dirty || !save());
        g_booting = 0;
        running();
        want_write(NULL);
        trial_rows();
        return;
    }
    if (have) {
        g = old;
        /* a challenger whose AP-start parts were launched (pend, written just before the launch) and never ready */
        if (old.pend && !old.rd) {
            if (++g.ub >= 2)
                drop(1u << current(&old), "unfinished", "", 0);
        } else if (old.rd) {
            g.ub = 0;
        }
        if (old.ready && old.dec < 0)
            g.last = old.side;
        close_leg(&g);
    } else {
        g.dec = -1;
        g.last = SIDE_NONE;
        if (score_changed || retry_hfp) {
            g.c = old.c;
            memcpy(g.final, old.final, sizeof g.final);
            if (retry_hfp)
                memset(&g.final[g.c], 0, sizeof g.final[g.c]);
        }
    }
    unsigned d = g_dropped | g_blocked;
    g.ask = arm_plan(&g, &d);
    /* N4 shares stock firmware, so the request alone cannot select the OLD AP. */
    int fallback = have && old.hfp_fallback;
    if (fallback)
        g.ask = SIDE_OLD;
    if (d & ~(g_dropped | g_blocked))
        drop(d & ~g_blocked, (have || score_changed) && old.c < arm_count && old.final[old.c].result >= ARM_MINUTES ? "limit" : "lost", "", 0);
    unsigned want_fw = g.ask == SIDE_CHAL ? arm_list[current(&g)].parts & PART_FW : 0;
    unsigned missing = 0;
    if (g_fw == FW_UNKNOWN || (fallback && g_fw) ||
        (g_fw && g_asked == g_fw && g_asked_pos < ARM_LIST && (d & (1u << g_asked_pos))))
        g.side = SIDE_NONE;
    else if (g_fw == want_fw)
        g.side = g.ask;
    else if (!g_fw) {
        g.side = SIDE_OLD;
        if (want_fw && g_asked == want_fw && g_asked_pos == current(&g))
            missing = want_fw;
        else if (want_fw && have && g_no_radio_dir)
            missing = PART_FW;
    } else if (g.dec < 0 && g.last != SIDE_NONE && current(&g) < ARM_LIST && g_fw == (arm_list[current(&g)].parts & PART_FW))
        g.side = SIDE_CHAL;
    else
        g.side = SIDE_NONE;
    memset(g.boot_rate, 0, sizeof g.boot_rate);
    g.flushed = g.live = g.open200 = g.open1000 = 0;
    g.hfp_fallback = 0;
    g.before = g.totals;
    g.boot_peak[0] = g.boot_peak[1] = 0;
    g.boot_claim = g.verdict = 0;
    snprintf(g.boot, sizeof g.boot, "%s", boot);
    g.pend = g.rd = g.ready = g.fw_bad = g.fw_wait = 0;
    g.gp = 0;
    g.gr = 0;
    if (missing)
        g.na++;
    else if (g.side == SIDE_CHAL)
        g.na = 0;
    if (missing && g.na >= ARM_UNAVAILABLE)
        drop(image_mask(missing), "unavailable", "", 0);
    g_ok = !save();
    if (g_retire_pending) {
        /* Normalize the retirement file only after the fresh checkpoint lands. */
        char retired[512];
        retired_format(retired, sizeof retired);
        if (g_ok) {
            if (*retired)
                g_retire_pending = atomic_file_staged(ARM_STAGE, RETIRED_FILE, retired) != 0;
            else
                g_retire_pending = (unlink(RETIRED_FILE) && errno != ENOENT) || sync_parent(RETIRED_FILE);
        }
        if (!g_retire_pending) unlink(RETIRED_STAGE);
        if (changed && g_retire_pending) {
            g_ok = 0;
            want_write(retired); /* a stale image request must not survive a failed migration */
        }
    }
    g_booting = 0;
    running();
    want_write(NULL);
    trial_rows();
}

void arm_boot(const char *boot)
{
    boot_trial(boot, ARM_BOOT);
}

void arm_boot_timeout(const char *boot)
{
    boot_trial(boot, ARM_BOOT_TIMEOUT);
}

static void prepare_start(void);

/* The coordinator gets the committed controller snapshot from the child
   before using the choice to launch the AP or admit a dial. */
struct arm_work_result {
    struct arm_trial trial;
    unsigned dropped, blocked, fw, force;
    int ok, dirty, stale, retire_pending, no_radio_dir, wait;
    char why[ARM_MAX][24], want[8];
};

/* The nonblocking pipe transfers one complete snapshot. */
_Static_assert(sizeof(struct arm_work_result) <= PIPE_BUF, "arm work result exceeds PIPE_BUF");

static int ap_only(void)
{
    return !g_fw && current(&g) < ARM_LIST && arm_list[current(&g)].parts == PART_U;
}

/* ap.sh launches hostapd with this file and verifies ENABLED before ready.
 * Only the ready worker reads it; the configuration contains credentials. */
static void identify_ap(void)
{
    if (!ap_only()) return;
    char path[512], config[4096];
    snprintf(path, sizeof path, "%s/hostapd.conf", setting("WAA_AP_RUN", "/var/run/waa-ap"));
    int ch = 0, uapsd = 0, n = read_text(path, config, sizeof config);
    char *save = NULL;
    if (n > 0 && (size_t)n < sizeof config - 1)
        for (char *line = strtok_r(config, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if (!strncmp(line, "channel=", 8)) ch = !strcmp(line, "channel=6");
            if (!strncmp(line, "uapsd_advertisement_enabled=", 28))
                uapsd = !strcmp(line, "uapsd_advertisement_enabled=1");
        }
    g_force = ch && uapsd ? PART_U : 0;
    unsigned side = !ch ? SIDE_NONE : uapsd ? SIDE_CHAL : SIDE_OLD;
    if (side != g.side) {
        g.side = side;
        g_dirty = 1;
        if (g.rd && side != SIDE_NONE && !g.ready) g.fw_wait = 1;
    }
    running();
}

int arm_work_send(const char *boot, int fd, enum arm_action action)
{
    if (action == ARM_BOOT || action == ARM_BOOT_READY || action == ARM_BOOT_TIMEOUT)
        boot_trial(boot, action);
    else if (action == ARM_START)
        prepare_start();
    else if (action == ARM_CANCEL) {
        if (arm_cancel_start())
            return -1;
    } else if (action == ARM_SAMPLE) {
        if (g_retire_queued)
            persist_retirement();
        else
            publish_checkpoint();
    } else {
        identify_ap();
        arm_ready();
    }
    struct arm_work_result result = {
        .trial = g, .dropped = g_dropped, .blocked = g_blocked, .fw = g_fw, .force = g_force,
        .ok = g_ok, .dirty = g_dirty, .stale = g_stale, .retire_pending = g_retire_pending, .no_radio_dir = g_no_radio_dir, .wait = g_wait,
    };
    memcpy(result.why, g_why, sizeof result.why);
    memcpy(result.want, g_want, sizeof result.want);
    return write(fd, &result, sizeof result) == sizeof result ? 0 : -1;
}

int arm_work_take(int *fd)
{
    if (*fd < 0)
        return 0;
    struct arm_work_result result;
    ssize_t n = read(*fd, &result, sizeof result);
    close(*fd);
    *fd = -1;
    if (n != sizeof result)
        return -1;
    g_ok = result.ok;
    g_stale = result.stale;
    g_retire_pending = result.retire_pending;
    memcpy(g_want, result.want, sizeof g_want);
    if (g_sample_writing) {
        /* The child owned the disk, while the parent kept scoring. */
        g_sample_writing = 0;
        if (!g_ok) {
            g_restart |= g_force != 0; /* A failed sample already requested stock firmware. */
            running();
        }
        if (!g_dirty) {
            g.verdict = result.trial.verdict;
            g.next = result.trial.next;
        }
        return 0;
    }
    g = result.trial;
    if (g.fw_bad)
        fwr_reject_firmware();
    g_dropped = result.dropped;
    g_blocked = result.blocked;
    g_fw = result.fw;
    g_force = result.force;
    g_wait = result.wait;
    g_dirty = result.dirty;
    g_no_radio_dir = result.no_radio_dir;
    memcpy(g_why, result.why, sizeof g_why);
    running();
    return 0;
}

int arm_start_needs_save(void)
{
    return g_ok && chal_in_force() && !g.rd && !g.pend;
}

int arm_ready_needs_save(void)
{
    return g_ok && g.dec != (int)ARM_LIST && (!g.rd || ap_only());
}

static void prepare_start(void)
{
    g_force = g_ok && chal_in_force() ? arm_list[current(&g)].parts & PART_AP : 0;
    if (arm_start_needs_save()) {
        /* on flash just before the launch: an unfinished boot is one whose challenger parts really started */
        g.pend = 1;
        if (save()) {
            g.pend = 0;
            g_force = 0;
            g_ok = 0;
            want_write(NULL);
        }
    }
}

int arm_cancel_start(void)
{
    if (!g.pend || g.rd)
        return 0;
    g.pend = 0;
    return save();
}

const char *arm_start(void)
{
    prepare_start();
    const char *reason = !g_ok ? "no-record" : g.dec == (int)ARM_LIST ? "old-for-good" : g.dec >= 0 ? "decided" : "trial";
    g_streak = 0;
    g_restart = 0; /* a new start runs what is in force: a request the old one left is spent */
    running();
    /* arm: what really runs (a loaded image with its challenger dropped or its parts off: none) */
    char decision[40] = "";
    if (g.dec >= 0 && (unsigned)g.dec < ARM_LIST && g_running != SIDE_CHAL)
        snprintf(decision, sizeof decision, " decided=%s score=closed", arm_nm((unsigned)g.dec));
    note("radio_arm arm=%s pos=%u side=%s reason=%s fw=%s ch=%u want=%s ident=%s%s",
         g_running == SIDE_CHAL ? arm_nm(current(&g)) : g_running == SIDE_OLD ? "old" : "none",
         current(&g) < ARM_LIST ? current(&g) + 1 : 0,
         g.side == SIDE_OLD ? "old" : g.side == SIDE_CHAL ? "chal" : "none", reason, fw_name(g_fw), arm_channel(),
         g_want, boot_identity(), decision);
    return arm_word();
}

const char *arm_word(void)
{
    int u = (g_force & PART_U) != 0, c = (g_force & PART_C1) != 0;
    return u && c ? "bc" : u ? "b" : c ? "c" : "a";
}

unsigned arm_channel(void)
{
    return g_force & PART_C1 ? 1 : 6;
}

void arm_ap_stock(void)
{
    g_force = 0;
    g.side = g_fw ? SIDE_NONE : SIDE_OLD;
    if (g.pend) {
        g.pend = 0;
        g_dirty = 1;
        arm_checkpoint();
    }
    running();
}

/* ap.sh's own rows (forwarded by ap.c): "radio_arm abandoned=<b|c|bc> why=<exited|not-enabled ...>" (the
   challenger's parts fell back to OLD within the same start) or "radio_arm applied=a why=<...>" (a recovery start
   ran OLD) */
void arm_ap_row(const char *row)
{
    if (!strncmp(row, "radio_arm applied=a ", 20)) {
        arm_ap_stock();
    } else if (!strncmp(row, "radio_arm abandoned=", 20) && chal_in_force()) {
        const char *why = strstr(row, " why=");
        char name[32];
        snprintf(name, sizeof name, "start-%.*s", why ? (int)strcspn(why + 5, " ") : 1, why ? why + 5 : "-");
        g_force = 0;
        drop(1u << current(&g), name, "", 0);
    }
}

/* Once any sample needs the fallback, put the whole ignition in the
 * discountable subset, including samples before a same-boot relaunch. */
static int score_identified(void)
{
    return !fwr_firmware_unverified() || ap_only();
}

static int scoring_claim(void)
{
    if (!g.boot_claim && (fwr_firmware_claim() || fwr_firmware_unverified())) {
        g.boot_claim = 1;
        g_adverse = 1;
        for (unsigned i = 0; i < 2; i++) {
            struct arm_stat *claim = &g.totals.claim[i];
            const struct arm_stat *s = &g.totals.s[i], *before = &g.before.s[i];
            *claim = g.before.claim[i];
            claim->boots += s->boots - before->boots;
            claim->play += s->play - before->play;
            claim->g200 += s->g200 - before->g200;
            claim->g1000 += s->g1000 - before->g1000;
            if (g.boot_peak[i] > claim->smax)
                claim->smax = g.boot_peak[i];
            g.totals.chip_max[i] = g.before.chip_max[i];
            if (!ap_only()) g.totals.link[i] = g.before.link[i];
        }
        g_dirty = 1;
    }
    return g.boot_claim;
}

static void score_ready_boot(void)
{
    if (g_ok && g.fw_wait && g_running >= 0 && score_identified()) {
        if (scoring_claim())
            g.totals.claim[g_running].boots++;
        g.totals.s[g_running].boots++;
        g.ready = 1;
        g.fw_wait = 0;
        g_dirty = 1;
    }
}

void arm_ready(void)
{
    if (!arm_ready_needs_save())
        return;
    if (g.rd) {
        arm_checkpoint(); /* revalidated AP after relaunch, same ignition */
        return;
    }
    if (g_running == SIDE_CHAL)
        g.ub = 0;
    g.pend = 0;
    g.rd = 1;
    g.fw_wait = g_running >= 0;
    score_ready_boot();
    publish_checkpoint();
}

void arm_firmware_mismatch(void)
{
    if (g_fw == FW_UNKNOWN)
        return;
    note("radio_arm_image_mismatch fw=%s want=stock ident=refuted%s", fw_name(g_fw),
         g.verdict ? " verdict=void" : "");
    g_restart = g_force != 0;
    g.totals = g.before;
    memset(g.boot_rate, 0, sizeof g.boot_rate);
    g.boot_claim = g.verdict = 0;
    g.boot_peak[0] = g.boot_peak[1] = 0;
    g_fw = FW_UNKNOWN;
    g.fw_bad = 1;
    g.side = SIDE_NONE;
    g.ready = g.pend = g.fw_wait = 0;
    g_dirty = 1;
    running();
    arm_checkpoint();
}

static unsigned in_force_mask(void)
{
    return g_running == SIDE_CHAL && score_identified() ? 1u << current(&g) : 0;
}

void arm_ap_lost(void)
{
    drop(in_force_mask(), "ap-lost", "", 0);
}

static void observe_playback(void)
{
    unsigned mask = in_force_mask();
    if (!mask)
        return;
    if (g_played && g.np) {
        g.np = 0;
        g_dirty = 1;
    } else if (g_play_requested && !g_played && !g_play_observed) {
        g_play_observed = 1;
        g_dirty = 1;
        if (++g.np >= 2)
            drop(mask, "no-play", "", 1);
    }
}

void arm_checkpoint(void)
{
    score_ready_boot();
    observe_playback();
    if (g_ok && g_dirty) {
        if (defer_checkpoint())
            g_sample_queued = 1;
        else
            publish_checkpoint();
    }
}

static int arm_comparing(void)
{
    return g_ok && g.dec < 0;
}

static int arm_polling_enabled(void)
{
    return g_ok && (g.dec < 0 || (g_running == SIDE_CHAL && score_identified()));
}

/* Keep the reason if excluded intervals leave a side short of evidence. */
static int score_hfp(int sco)
{
    if (sco < 0 && arm_comparing() && g_wireless && g.ready && g_running >= 0) {
        unsigned side = 1u << g_running;
        if (!(g.hfp_missing & side)) {
            g.hfp_missing |= side;
            g_dirty = g_adverse = 1;
        }
    }
    return sco;
}

static int hfp_clear(long long from, long long to)
{
    return score_hfp(hfp_window(from, to)) == 0;
}

static long long preview_from;
static void skip_gap_preview(void);

/* Observe new tmpfs records on the link tick. Its gap callback can retire
 * the radio, so defer that transaction as well as the ordinary sample. */
void arm_poll_sample(int (*published)(void))
{
    if (!arm_polling_enabled()) return;
    g_polling = 1;
    int minute = published();
    /* SCO can start while the producer's open counts are unchanged. */
    if (g.live && preview_from && !hfp_clear(preview_from, 0))
        skip_gap_preview();
    if (arm_comparing() && g.ready && score_identified()) scoring_claim();
    if (minute) arm_checkpoint();
    g_polling = 0;
}

int arm_sample_due(void)
{
    return g_sample_queued || (g_ok && g_adverse);
}

int arm_sample_writing(void)
{
    return g_sample_writing;
}

void arm_sample_started(void)
{
    g_sample_writing = 1;
    g_dirty = g_sample_queued = g_retire_queued = g_adverse = 0;
}

/* During playback the producer owns the checkpoint. A silent minute can
 * still credit the link or observe no-play. Use the same sample worker. */
void arm_quiet_checkpoint(void)
{
    if (arm_polling_enabled() && g_played) return;
    g_polling = 1;
    arm_checkpoint();
    g_polling = 0;
}

void arm_playback_request(void)
{
    g_play_requested = 1;
}

void arm_session_end(const char *reason, int no_media, int active)
{
    unsigned mask = in_force_mask();
    if (mask && (no_media || active) && !arm_orderly(reason)) {
        char detail[48];
        snprintf(detail, sizeof detail, " end=%.32s", reason);
        drop(mask, no_media ? "no-media" : "end", detail, 1);
    }
    if (!active)
        g_play_requested = 0;
    arm_checkpoint();
    g_played = g_play_requested = g_play_observed = 0;
}

void arm_link_at(long long start, long long duration, long long retransmits, int sco)
{
    if (!arm_comparing() || !g_wireless || !g.ready || g_running < 0 ||
        duration < 59000 || duration > 61000 || stream_radio_duration(start, duration) != duration ||
        score_hfp(sco) != 0 || !score_identified() ||
        (scoring_claim() && !ap_only()) || retransmits < 0) return;
    struct arm_link *link = &g.totals.link[g_running];
    if (link->minutes >= INT_MAX || retransmits > INT_MAX - (long long)link->fr) return;
    link->minutes++;
    link->fr += (unsigned)retransmits;
    g_dirty = g_adverse = 1;
}

void arm_stall(long long ms)
{
    if (g.dec < 0 && g_running >= 0 && score_identified()) {
        long long *max = scoring_claim() ? &g.totals.claim[g_running].smax : &g.totals.chip_max[g_running];
        if (ms > g.boot_peak[g_running])
            g.boot_peak[g_running] = ms, g_dirty = 1;
        if (ms > *max) {
            *max = ms;
            g_dirty = 1;
            if (ms >= ARM_STALL_DECIDE_MS) g_adverse = 1;
        }
        if (ms > g.totals.s[g_running].smax)
            g.totals.s[g_running].smax = ms;
    }
    if (in_force_mask() && ms >= ARM_STALL_RETIRE_MS) {
        char detail[32];
        snprintf(detail, sizeof detail, " ms=%lld", ms);
        drop(in_force_mask(), "stall", detail, 1);
    }
}

void arm_stall_at(long long at, long long ms)
{
    long long observed = stream_radio_duration(at, ms);
    if (observed <= 0)
        return;
    int sco = score_hfp(hfp_window(at, at + observed));
    if (sco == 0)
        arm_stall(observed);
    else if (sco < 0 && observed >= ARM_STALL_RETIRE_MS && in_force_mask() && !g.hfp_fallback)
        g.hfp_fallback = g_dirty = g_adverse = 1;
}

static void observe_gap_rate(long long play, unsigned n200, unsigned n1000)
{
    if (play <= 0) return;
    struct arm_gap_rate *r = &g.boot_rate[g_running];
    keep_peak(&r->short_gaps, scaled_rate(n200, play, 200));
    keep_peak(&r->long_gaps, scaled_rate(n1000, play, 1000));
}

/* The next finished record supersedes its preview. Keep the credited
 * counts with the durable record cursor so a same-boot relaunch is exact. */
static void credit(long long play, unsigned n200, unsigned n1000)
{
    struct arm_stat *s = &g.totals.s[g_running];
    if (scoring_claim()) {
        struct arm_stat *claim = &g.totals.claim[g_running];
        claim->play += play;
        claim->g200 += n200;
        claim->g1000 += n1000;
    }
    s->play += play;
    s->g200 += n200;
    s->g1000 += n1000;
    g.flushed = 0;
    g_dirty = 1;
}

void arm_gap_preview(int pid, unsigned long long r, unsigned n200, unsigned n1000)
{
    if (!arm_comparing() || !g_wireless || g_running < 0 || !score_identified() ||
        n1000 > n200 || (g.gp == pid && g.gr != r)) return;
    if (pid != g.gp) {
        g.open200 = g.open1000 = 0;
        g.gp = pid;
        g.gr = r;
    }
    if (n200 < g.open200 || n1000 < g.open1000) return;
    if (!g.live || n200 != g.open200 || n1000 != g.open1000) {
        credit(0, n200 - g.open200, n1000 - g.open1000);
        g.open200 = n200;
        g.open1000 = n1000;
        g.live = g_adverse = 1;
    }
}

void arm_gaps(int pid, unsigned long long r, long long play_ms, unsigned n200, unsigned n1000)
{
    if (!g_wireless || play_ms < 0 || !g_ok || g_running < 0 || g.dec == (int)ARM_LIST ||
        !score_identified())
        return;
    if (pid == g.gp && r <= g.gr)
        return; /* counted already (a relaunched daemon reads the file again) */
    if (g.dec < 0) {
        int continued = pid == g.gp && r == g.gr + 1;
        unsigned seen2 = continued ? g.open200 : 0, seen1 = continued ? g.open1000 : 0;
        observe_gap_rate(play_ms, n200, n1000);
        credit(play_ms, n200 >= seen2 ? n200 - seen2 : 0, n1000 >= seen1 ? n1000 - seen1 : 0);
        if (n200 > seen2 || n1000 > seen1) g_adverse = 1;
    }
    g.open200 = g.open1000 = g.live = 0;
    g.gp = pid;
    g.gr = r;
    g_played |= play_ms > 0;
    if (g.dec >= 0 && in_force_mask()) {
        const struct arm_receipt *win = &g.final[g.dec];
        const struct arm_stat *old = &win->inputs[SIDE_OLD];
        if (win->result == ARM_PASS && old->play >= ARM_MIN_PLAY_MS &&
            (win->ident == IDENT_AP || !fwr_firmware_claim())) {
            g.guard_play = plus(g.guard_play, play_ms);
            g.guard_long = plus(g.guard_long, n1000);
            g_dirty = 1;
            if (g.guard_play >= old->play) {
                int bad = worse(old->g1000, g.guard_long, old->play, g.guard_play);
                g.guard_play = g.guard_long = 0;
                if (bad) {
                    drop(in_force_mask(), "gaps", "", 1);
                    return;
                }
            }
        }
    }
    if (play_ms < ARM_MINUTE_MS) {
        g_streak = 0;
    } else if (g_running == SIDE_OLD && g.dec < 0) {
        unsigned rate = minute_rate(play_ms, n200);
        g.totals.hist[rate < ARM_HIST - 1 ? rate : ARM_HIST - 1]++;
    } else if (g.dec >= 0 && in_force_mask() && arm_minute_bad(&g, play_ms, n200)) {
        if (++g_streak >= 2) {
            char detail[48], med[16] = "-";
            unsigned n, m = arm_median(&g, &n);
            if (n >= ARM_MEDIAN_MIN)
                snprintf(med, sizeof med, "%u", m);
            snprintf(detail, sizeof detail, " rate=%u median=%s", minute_rate(play_ms, n200), med);
            drop(in_force_mask(), "gaps", detail, 1);
        }
    } else {
        g_streak = 0;
    }
}

/* Undo provisional counts when the record loses known-clear coverage.
 * Its cursor still advances, including when a daemon re-reads it on exit. */
static void skip_gap_preview(void)
{
    if (!g.live || !arm_comparing() || g_running < 0)
        return;
    (void)scoring_claim();
    struct arm_stat *s = &g.totals.s[g_running];
    s->g200 -= g.open200;
    s->g1000 -= g.open1000;
    if (g.boot_claim) {
        struct arm_stat *claim = &g.totals.claim[g_running];
        claim->g200 -= g.open200;
        claim->g1000 -= g.open1000;
    }
    g.open200 = g.open1000 = g.live = 0;
    g_dirty = g_adverse = 1;
}

void arm_gap_preview_at(int pid, unsigned long long r, long long from, long long to, unsigned n200, unsigned n1000)
{
    if (!n200)
        return;
    long long now = wpp_now_ms();
    if (!hfp_clear(from > 0 ? from : now / 60000 * 60000, to)) {
        if (g.gp == pid && g.gr == r)
            skip_gap_preview();
        return;
    }
    arm_gap_preview(pid, r, n200, n1000);
    if (g.live && g.gp == pid && g.gr == r)
        preview_from = from;
}

void arm_gaps_at(int pid, unsigned long long r, long long from, long long to,
                 long long play_ms, unsigned n200, unsigned n1000)
{
    if (to > from && hfp_clear(from, to)) {
        arm_gaps(pid, r, play_ms, n200, n1000);
        return;
    }
    if (!g_wireless || !g_ok || g_running < 0 || (pid == g.gp && r <= g.gr))
        return;
    if (pid == g.gp && r == g.gr + 1)
        skip_gap_preview();
    g.open200 = g.open1000 = g.live = 0;
    g.gp = pid;
    g.gr = r;
    g_played |= play_ms > 0;
    g_streak = 0;
    g_dirty = 1;
}

void arm_transport(int wireless)
{
    g_wireless = wireless;
    g_played = g_play_requested = g_play_observed = 0;
}

int arm_restart_due(void)
{
    int due = g_restart;
    g_restart = 0;
    return due;
}

void arm_finish_sample(void)
{
    arm_checkpoint();
}

void arm_exit(int flushed)
{
    if (g_sample_writing) { /* The worker died before returning its write status. */
        g_sample_writing = 0;
        g_stale = 1;
        g_ok = 0;
        want_write(NULL);
    }
    g_sample_queued = 0; /* run() has joined the worker. Flush the latest live state. */
    if (g_retire_queued) {
        persist_retirement();
        g_retire_queued = 0;
    }
    if (*g.boot) {
        if (flushed && g.rd && g.dec < 0 && !g.flushed) g.flushed = g_dirty = 1;
        arm_finish_sample();
        trial_rows();
    }
    if (g_stale) snapshot_radio_stale();
}
