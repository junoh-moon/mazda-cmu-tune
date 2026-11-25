#ifndef WAA_ARM_H
#define WAA_ARM_H
/* The U-APSD arm (waa/ap/README.md "U-APSD arm", daemon/README.md "Radio arm"): per boot the access point runs
 * A (the tuned profile) or B (the same plus uapsd_advertisement_enabled=1), in the order of eligible boots
 * A (passive) B A A B, then the decided arm; a guard abandons B within the boot and retires it for good. */
#include <stddef.h>
enum { ARM_A, ARM_B };
enum { ARM_SEQ_DECIDED = 5,       /* the sequence's positions 0..4, then the decision */
       ARM_HIST = 65,             /* the A minutes' 200 ms gap rate, a minute: 0..63 each, 64 = 64 or more */
       ARM_GEN = 1 };             /* a retirement of an older generation no longer counts (a later release's
                                     new decision); a newer or unreadable one does */
#define ARM_MIN_PLAY_MS 600000LL  /* a decision needs 10 playing minutes on each arm */
#define ARM_MINUTE_MS 30000LL     /* a record with this much playing time is a playing minute */
#define ARM_STALL_RETIRE_MS 5000LL
#define ARM_STALL_DECIDE_MS 2000LL
#define ARM_RATE_FLOOR 30u        /* gaps of 200 ms or more a minute: the guard's absolute floor */
#define ARM_MEDIAN_MIN 5u         /* A minutes before their median takes part in the guard */
#define ARM_SAVE_MS 300000LL      /* the totals reach flash at most this often while playing (and at every end) */
struct arm_trial {
    char boot[40];
    unsigned seq, arm, pend, ready, ub, boots[2];
    long long play[2], g200[2], g1000[2], smax[2];
    unsigned hist[ARM_HIST];
    char dec[16]; /* "-" not yet, "a", "b", "insufficient" */
    long long gp;
    unsigned long long gr;
};
int arm_parse(const char *text, struct arm_trial *t);
void arm_format(const struct arm_trial *t, char *out, size_t cap);
unsigned arm_for(unsigned seq, const char *dec);
const char *arm_decide(const struct arm_trial *t);
/* the A minutes' median 200 ms gap rate (lower median); *n: how many A minutes */
unsigned arm_median(const struct arm_trial *t, unsigned *n);
/* 1 when a playing minute of B (play_ms, n200) is above both the floor and twice A's median */
int arm_minute_bad(const struct arm_trial *t, long long play_ms, unsigned n200);
/* 1 for a finish reason that says nothing about the radio (the owner's stop, a takeover, the daemon's own) */
int arm_orderly(const char *reason);

void arm_boot(const char *boot);
const char *arm_start(void);
const char *arm_word(void);
void arm_ap_row(const char *row);
void arm_ready(void);
void arm_ap_lost(void);
void arm_session_end(const char *reason, int no_media, int active);
void arm_stall(long long ms);
void arm_gaps(int pid, unsigned long long r, long long play_ms, unsigned n200, unsigned n1000);
void arm_transport(int wireless);
int arm_restart_due(void);
void arm_exit(void);
#endif
