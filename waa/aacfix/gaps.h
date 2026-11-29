/* gaps: every media arrival gap of 100 ms or more, per CLOCK_MONOTONIC minute (README "Every arrival gap").
 * The ring is written on the audio path under the adapter's lock (no allocation, no I/O); the publisher (aacfix.c's
 * gap thread) copies it out under the same lock and folds it into minute records here, off the audio path. */
#ifndef WAA_GAPS_H
#define WAA_GAPS_H
#include <stddef.h>

enum {
    GAP_MIN_MS = 100,   /* the shortest interval recorded */
    GAP_RING = 1024,    /* events kept for the publisher (a minute holds at most 600 of 100 ms per player) */
    GAP_REC_MAX = 1200, /* events one record keeps (two media players at 600 each); more: counted in ov */
    GAP_TEXT_MAX = 900, /* the encoded list of one record; the ladder keeps it bounded */
    GAP_KEEP = 8,       /* finished records the file keeps (8 minutes of a daemon that does not read it) */
    GAP_LINE = GAP_TEXT_MAX + 2 * GAP_TEXT_MAX / 3 + 448,
    GAP_GRACE_MS = 2500 /* a minute's record is finished this long after the minute (late copies still fit it) */
};
struct gap_ev { long long from, until; unsigned gen; unsigned char lb, before, after; }; /* lb: closed by a Stop or the deinit, a lower bound */
/* the playing time closed in the newest two minutes (every interval between pushes, the closing minute's) */
struct gap_span { long long from, until; };
struct gap_spans {
    struct gap_span span[8]; /* contiguous runs of playback, including overlapping players */
    unsigned n;
    long long evicted_until;
    long long from, until; /* include spans evicted from the cutoff accounting */
};
/* Device observations use the same clock as the arrival endpoints. The longest
 * completed run retains its end time and accepted zero frames in ms. */
struct gap_audio {
    long long bucket;
    unsigned lead, runs;
    struct { long long end; unsigned ms; } worst;
    int active, stopped, incomplete;
    unsigned tail;
    long long delay_at; /* last stock ALSA sample, CLOCK_MONOTONIC ms */
    unsigned delay_frames;
};
void gap_silence(struct gap_audio *a, long long end, unsigned ms);
struct gap_play {
    long long cur_b, prev_b;
    unsigned long long cur_ms, prev_ms;
    struct gap_spans cur, prev;
    struct gap_audio audio[3];
};
struct gap_ring {
    struct gap_ev ev[GAP_RING];
    unsigned long long written;
    struct gap_play play;
};
/* an interval of a playing media player closed at until (the next push: lb 0; a Stop or its deinit: lb 1): its
 * playing time is counted, and it is recorded when it is GAP_MIN_MS or longer */
void gap_close(struct gap_ring *r, long long from, long long until, unsigned gen, int lb);
/* a media push at now of a player whose previous push was *last (0: none since its Play): the interval between
 * them is closed (gap_close, lb 0); returns it, -1 for the first push after a Play */
long long gap_push(struct gap_ring *r, long long *last, long long now, unsigned gen);
/* a Stop or the deinit of a player at now: the interval since its last push is closed as a lower bound (lb 1) and
 * the player is not playing until its next push after a Play */
void gap_end(struct gap_ring *r, long long *last, long long now, unsigned gen);
/* the events after *cursor (at most cap); *lost: those the ring overwrote before they were copied */
unsigned gap_copy(const struct gap_ring *r, unsigned long long *cursor, struct gap_ev *out, unsigned cap,
                  unsigned long long *lost);

struct gap_pub {
    int open;
    long long bucket, from, cut_at;
    unsigned n, n200, n1000; /* measured gaps in the unfinished record, excluding Stop */
    long long live_from, live_to; /* playback start and latest counted gap end */
    unsigned long long ov, rseq;
    long long rep_b;
    unsigned long long rep_ms;
    long long (*read_radio_stop)(void); /* only at record closure, outside the audio lock */
    long long score_at, score_b, score_ms;
    struct gap_ev ev[GAP_REC_MAX];
    unsigned keep_n;
    char keep[GAP_KEEP][GAP_LINE];
};
/* fold copied events (closing order), the ring's overwrites and its playing time at now; cut: when the session
 * ended (the deinit; 0 none): the open record is finished there. Returns 1 when a record finished or its open gap counts changed. */
int gap_fold(struct gap_pub *p, const struct gap_ev *e, unsigned n, unsigned long long lost,
             const struct gap_play *play, long long now, long long cut);
int gap_header(const struct gap_pub *p, int pid, unsigned closed, char *buf, size_t cap);
/* the finished records, oldest first, one per line: "<rseq> <from> <to> <play_ms> <n100> <n200> <n1000> <list
 * threshold> <ov> <g0> <crc32 hex> <list|-> h=<five short-gap counts>/<total ms>" (README); -1 no room */
int gap_text(const struct gap_pub *p, char *buf, size_t cap);
/* the list of n events (sorted by onset) at threshold thr, relative to from and g0; -1 over cap */
int gap_encode(const struct gap_ev *e, unsigned n, long long from, unsigned g0, unsigned thr, char *out, size_t cap);
unsigned gap_crc32(const char *s, size_t n);
#endif
