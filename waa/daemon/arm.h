#ifndef WAA_ARM_H
#define WAA_ARM_H
/* The radio challenger (daemon/README.md "Radio challenger"): OLD (channel 6, stock firmware, no U-APSD line)
 * against one challenger at a time from a short ordered list of whole sets, OLD first, then the challenger,
 * alternating until both sides have 10 playing minutes; OLD's minutes are pooled for good. A challenger with a link advantage
 * that passes the audio and stall checks stays for good; one that loses or trips the guard is dropped and the next one comes. */
#include <stddef.h>
enum { SIDE_OLD, SIDE_CHAL, SIDE_NONE }; /* SIDE_NONE: a loaded image this boot must not count */
#define PART_U 1u   /* the U-APSD line (ap.sh) */
#define PART_C1 2u  /* channel 1 (ap.sh) */
#define PART_PSI 4u /* firmware image psi (CMU TUNE's selector) */
#define PART_TIM 8u /* firmware image tim (CMU TUNE's selector) */
#define PART_FW (PART_PSI | PART_TIM)
#define PART_AP (PART_U | PART_C1)
enum { ARM_HIST = 65, /* the OLD minutes' 200 ms gap rate, a minute: 0..63 each, 64 = 64 or more */
       ARM_GEN = 3 }; /* the generation: a record or a drop of an older one is void (INSTALL of a new list) */
/* The list: one row a challenger, in order (arm.c arm_list). Removing a row is a one-line change: the record and
   the drops name challengers, so a removed one only voids what named it. */
struct arm_set { const char *name; unsigned parts; };
extern const struct arm_set arm_list[];
extern const unsigned arm_count; /* rows in the list; as a position: the list is exhausted (OLD for good) */
enum { ARM_MAX = 8 };              /* rows at most (the masks of dropped challengers) */
#define ARM_MIN_PLAY_MS 600000LL   /* a decision needs 10 playing minutes on each side */
#define ARM_MINUTE_MS 30000LL      /* a record with this much playing time is a playing minute */
#define ARM_STALL_RETIRE_MS 5000LL
#define ARM_STALL_DECIDE_MS 2000LL
#define ARM_RATE_FLOOR 30u         /* gaps of 200 ms or more a minute: the guard's absolute floor */
#define ARM_MEDIAN_MIN 5u          /* OLD minutes before their median takes part in the guard */
#define ARM_UNAVAILABLE 2u         /* boots an image was asked and not loaded before the image challengers go */
struct arm_stat { unsigned boots; long long play, g200, g1000, smax; };
struct arm_link { unsigned minutes, fr; };
struct arm_totals {
    struct arm_link link[2]; /* full wireless link minutes credited to the identified setting */
    struct arm_stat s[2], claim[2]; /* all samples, and the selector-only subset */
    long long chip_max[2];          /* maxima cannot be recovered by subtraction */
    unsigned hist[ARM_HIST];
};
enum arm_result { ARM_OPEN, ARM_PASS, ARM_LOSS, ARM_MINUTES, ARM_IDENTITY, ARM_TAIL, ARM_HFP };
enum { ARM_TAIL_MS = 65000, ARM_PREVIEW_MS = 5000, ARM_LEGS = 8, ARM_CONTINUE = ARM_MAX + 1 };
/* Busiest saved record, scaled to the 65 s window and rounded up. */
struct arm_gap_rate { unsigned short_gaps, long_gaps; };
struct arm_tail {
    unsigned cuts, g200, g1000; /* sums of the allowances fixed when each leg closed */
};
enum arm_ident { IDENT_CHIP, IDENT_CLAIM, IDENT_AP };
struct arm_receipt {
    struct arm_link link[2];
    struct arm_stat inputs[2], claim[2];
    enum arm_result result;
    unsigned next;
    enum arm_ident ident;
    char history[ARM_LEGS + 1];
};
struct arm_trial {
    char boot[40];
    unsigned c;      /* the challenger's list position (arm_count: exhausted) */
    int dec;         /* -1 trying; else the challenger in force for good, or arm_count: OLD for good */
    unsigned ask;    /* the side this boot asked for (SIDE_OLD, SIDE_CHAL) */
    unsigned side;   /* the side this boot really runs (SIDE_*) */
    unsigned last;   /* the side of the trial's previous eligible boot (SIDE_NONE: none yet) */
    unsigned pend;   /* 1: a challenger start was launched, not yet ready */
    unsigned rd;     /* 1: this boot's AP became ready (its boot counted) */
    unsigned ready;  /* 1: this boot became eligible (ready with what it asked for) */
    unsigned ub, na; /* unfinished challenger starts in a row; image boots asked and not loaded */
    struct arm_totals totals, before; /* the same-boot rollback boundary */
    struct arm_tail past[2][2]; /* completed boots, by OLD/challenger and chip/claim */
    char history[ARM_LEGS + 1];
    unsigned legs, flushed, open200, open1000; /* past eligible legs, current boot and its already credited open-record counts */
    unsigned live; /* the producer publishes open-record counts on its one-second tick */
    struct arm_gap_rate boot_rate[2]; /* provisional until this ignition closes */
    unsigned boot_claim; /* discount the whole boot if any score used a claim */
    long long boot_peak[2];
    struct arm_receipt final[ARM_MAX]; /* one durable comparison per challenger in this generation */
    enum arm_result verdict; /* current checkpoint's provisional outcome */
    unsigned next;
    unsigned fw_bad;  /* this boot's read-back contradicted the selector */
    unsigned fw_wait; /* the AP became ready while this boot awaited image identification */
    unsigned dropped; /* durable backup of the named retirement records */
    unsigned hfp_missing; /* sides with intervals excluded for unknown call coverage */
    unsigned hfp_fallback; /* a qualifying unknown-state stall requests stock on the next boot */
    unsigned scoring; /* checkpoint uses call coverage and the owner stop cutoff */
    unsigned np;     /* playback requests with no play since the last successful session */
    long long guard_play, guard_long; /* verified winner exposure since the last rate decision */
    long long gp;
    unsigned long long gr;
};
int arm_parse(const char *text, struct arm_trial *t);
void arm_format(const struct arm_trial *t, char *out, size_t cap);
/* Audio and stall screen for a potential win: "b" permits it, "a" vetoes it. */
const char *arm_decide_one(const struct arm_stat *a, const struct arm_stat *b);
/* the next boot's side; decides and moves down the list on t as it goes. *dropped: mask of dropped challengers,
   one that loses the decision is added */
unsigned arm_plan(struct arm_trial *t, unsigned *dropped);
unsigned arm_median(const struct arm_trial *t, unsigned *n);
int arm_minute_bad(const struct arm_trial *t, long long play_ms, unsigned n200);
int arm_orderly(const char *reason);

void arm_boot(const char *boot);
void arm_boot_timeout(const char *boot);
int arm_boot_available(const char *boot);
int arm_boot_pending(void);
enum arm_action { ARM_BOOT, ARM_BOOT_READY, ARM_BOOT_TIMEOUT, ARM_START, ARM_CANCEL, ARM_READY, ARM_SAMPLE };
int arm_work_send(const char *boot, int fd, enum arm_action action);
int arm_start_needs_save(void);
int arm_cancel_start(void);
int arm_ready_needs_save(void);
int arm_work_take(int *fd);
const char *arm_start(void);   /* the AP start's word for ap.sh (WAA_AP_ARM: "a", "b", "c", "bc") */
const char *arm_word(void);
unsigned arm_channel(void);    /* the AP start's channel */
void arm_ap_row(const char *row);
void arm_ready(void);
void arm_ap_lost(void);
void arm_ap_stock(void);
void arm_firmware_mismatch(void);
void arm_checkpoint(void);
void arm_quiet_checkpoint(void);
void arm_poll_sample(int (*published)(void));
int arm_sample_due(void);
int arm_sample_writing(void);
void arm_sample_started(void);
void arm_playback_request(void);
void arm_session_end(const char *reason, int no_media, int active);
void arm_stall(long long ms);
void arm_link_at(long long start, long long duration, long long retransmits, int sco);
void arm_stall_at(long long at, long long ms);
void arm_gap_preview_at(int pid, unsigned long long r, long long from, long long to, unsigned n200, unsigned n1000);
void arm_gaps_at(int pid, unsigned long long r, long long from, long long to,
                 long long play_ms, unsigned n200, unsigned n1000);
void arm_gap_preview(int pid, unsigned long long r, unsigned n200, unsigned n1000);
void arm_gaps(int pid, unsigned long long r, long long play_ms, unsigned n200, unsigned n1000);
void arm_transport(int wireless);
int arm_restart_due(void);
void arm_finish_sample(void);
void arm_exit(int flushed);
#endif
