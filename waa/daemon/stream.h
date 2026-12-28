#ifndef WAA_STREAM_H
#define WAA_STREAM_H
/* Stream mode: the per-session row and the next start's mode (stream.c). */
/* aac-not-playing: no PLAYING this long after the first audio of an AAC Start (ms); aac-push-wait: this many
   refusals (-2) in a row by the stock push after PLAYING (about 10 s of AAC-LC 48 kHz units) */
enum { AAC_PLAY_MS = 5000, AAC_WAIT_RUN = 500 };
struct stream_in {
    char xml[16], mode[8];   /* the shim's decision for this start: derived|stock, aac|stock ("-" unknown) */
    char xml_why[24];        /* the shim's xml_why (why a stock attribute file was served), "-" when unknown */
    char file_mode[8];       /* stream-mode's first line now ("-" absent) */
    unsigned misses;         /* derived sessions in a row accepted but never CONNECTED */
    char miss_boot[48], boot[48]; /* G2: the boot of the saved miss ("" none/older file), this boot */
    int accepted, connected; /* this session: TCP accepted / receiver CONNECTED */
    long long starts, wrapped, errors, push_fail /* always 0 on this firmware: row only */, oversize, no_config, bad_config,
        pcm_media_players, pcm_media_pushes, adts; /* the adapter's counts during this session */
    long long playing;       /* PLAYING after its AAC start (0|1) */
    long long start_ms, playing_ms, now_ms; /* CLOCK_MONOTONIC ms; start_ms 0: no AAC start */
    long long push_wait, wait_run; /* -2 answers of the stock push this session, the run now (aac-push-wait after PLAYING) */
    long long unit_ms;       /* the first audio (wrapped or ADTS) after the latest AAC start (0: none) */
    /* arrival evidence for the row only (stream_decide never reads it): payload bytes, the summed time
     * between media pushes and the gaps over 200 ms / 1 s during this session; the longest gap (ms) and
     * the CLOCK_MONOTONIC ms of the push that ended it (0: none new in this session) */
    long long aac_bytes, pcm_bytes, audio_ms, gap200, gap1000, gap_max, gap_at;
    /* the slot repair this session (row only): plays of the PCM media player, slot moves, activations by the
     * adapter; and the adapter's process state: armed 0|1, offer aac|stock, first aac|pcm ("-" unknown) */
    long long pcm_starts, slot_moved, reactivated, defaulted;
    long long unknown_media_pushes; /* media pushes (stream 0xa03) to a player whose kind the adapter did not see */
    long long unplayed;      /* AAC Starts whose audio did not reach PLAYING within 5 s, replaced by a later Start */
    char armed[12], offer[12], first[12], asc[12], offer_why[16]; /* offer_why: the live file was opened because
                                                                     slot-unarmed|selftest|advert */
    /* the on-car adapter's AAC paths (SPEC.md "Interface"): advert of this process, the path carrying media
     * now, its own decoder's units/bytes/errors and first PCM latency, the PCM rescue count, the own->stock
     * switch, and the verdict with its CLOCK_MONOTONIC stamp ("-" / 0 when an older adapter omits them) */
    /* verdict holds aac-unknown-player (18) and own_sched 2/16>other>fail (15): never truncate a word
     * read from the preload, or a verdict turns into a different verdict (or into no verdict at all). */
    char advert[8], path[8], verdict[24];
    long long own_units, own_pcm, own_err, own_first_ms, own_wait, rescued, switched, verdict_ms;
    /* SPEC2 (additive state keys): the producer's generation and session, its own accounting, the
     * evidence window that decided a verdict/switch, and the scheduling/queue measurements.
     * SPEC3 adds the rebuild count, the longest Stop, and this Start's non-zero evidence. */
    char gen[16], switch_why[24], verdict_why[24], own_sched[24], own_aff[24], own_fail[16];
    long long sess, resc_ok, resc_wait, own_drop, own_cpu_ms, first_write_ms, win_units, win_out, xrun, own_q_max;
    long long own_rebuild, stop_ms_max, dev_nz, own_nz, own_nz0, own_skip;
    /* H2/H3: the once-per-session constants and the end-only arrival evidence, sampled early too.
     * These key names are the preload P1/P2/P4 state keys; an older adapter that omits them reads 0/-1. */
    long long stops, rx, act_ms, act_max;
    int pi;
    int has_own_units; /* the state carried own_units= even when its value is zero */
    int wireless;      /* 0: a wired session (never a connection miss, never a phone-pcm count) */
    int verdict_fresh; /* gen = the live aap_service pid and sess >= the watched session */
    int strike_n;      /* the strike count AFTER this verdict was recorded (0 when none) */
    int pcm_run;       /* consecutive WIRELESS PCM sessions including this one */
};
/* The boot id and the live aap_service pid are read from the daemon's own record and /proc; fixtures may
 * inject them with WAA_BOOT_ID and WAA_AAP_PID (as they inject paths with WAA_*_DIR/setting()). */
void stream_set_boot(const char *boot);
/* stamp: the saved miss had no boot id and is rewritten as one miss of this boot (H8) */
struct stream_out { const char *media, *why, *player; char next[8]; unsigned misses; long long aac_frames; int stamp; };
void stream_decide(const struct stream_in *in, struct stream_out *out);
/* a session's offer starts (wireless or wired), and once at the daemon's start: the adapter's counts so far are
 * not this session's. 1 when the mode file says aac (the caller then arms the 1 s verdict poll). */
int stream_offer_start(void);
/* G1: the daemon joined a session already under way (its own start, a wired session already active): the
 * stock log's Setup lines of this session cannot be proven covered, so they never lower the mode */
void stream_setup_joined(void);
/* H2: the wireless session's TCP accept (the daemon's first sign of the phone): the Setup follower of this
 * offer starts again here */
void stream_accepted(void);
/* G2: a wireless session reached CONNECTED: the saved miss count is cleared now, durably */
void stream_connected(void);
void stream_session_end(int accepted, int connected, const char *session);
/* one re-read of the adapter's state STREAM_REREAD_MS after a session's end (main.c's timer): a longest gap of the
   ended session that ended after the end read gets one late row and is not the next session's */
enum { STREAM_REREAD_MS = 2500 };
void stream_end_reread(void);
/* the adapter state's latest AAC Start start_ms and accumulated media bytes (aac_bytes + pcm_bytes), one read:
   main.c's A2DP idle drop (0 when missing or unreadable) */
void stream_aac_progress(long long *start_ms, long long *bytes);
/* the preload's arrival-gap records (waa/aacfix/gaps.c, <WAA_AAC_DIR>/gaps) not printed yet: agap rows; at each
   minute sample, a session's end and its re-read */
void stream_gap_rows(void);
void stream_radio_stop(long long at);
void stream_session_check(const char *session);
/* the same path evidence at each minute sample, for a drive that ends without a finish row */
void stream_minute_row(const char *session);
/* one early sample per session (20 s after activation) on the daemon's timer */
void stream_early_sample(const char *session);
/* the 1 s poll while a session runs: read the adapter state once, write a verdict at once. No mode file read. */
void stream_verdict_check(const char *session);
/* at daemon start: row for the marker, and one child re-run when the marker is missing or of another build;
 * the child is reaped beside the log keeper's, never in the main loop. */
void stream_selftest_start(void);
void stream_selftest_reap(int block);
#endif
