#ifndef WAA_SWIN_H
#define WAA_SWIN_H
/* The session-start window (README "Session-start window"): from the phone's TCP accept, 60 s of 100 ms
   samples of the receiver socket and the station's mac80211 counters in RAM, the car->phone history around
   each early stall, and the TCP counters at both ends. Diagnostic only: nothing the phone receives changes and
   no stock process is touched. Rows go to daemon.log only after the window closes, from their own allowance
   (storage.c log_window_grant): a close queues them in RAM and the loop writes one every SWIN_DRAIN_MS while no
   window is open, so no session end, accept or handoff waits for the batch. */
#include <stdint.h>
#include <time.h>

enum { SWIN_MS = 60000, SWIN_SLOT_MS = 100, SWIN_SLOTS = SWIN_MS / SWIN_SLOT_MS, SWIN_W = 15, SWIN_PER_ROW = 22,
       SWIN_STALL_MS = 500, SWIN_STALL_WITHIN = 90000, SWIN_STALLS = 12, SWIN_DRAIN_MS = 50,
       SWIN_OUTBOX = 49152 };
/* One lookup of the receiver socket: last data / last ACK from the phone (ms), segments the car sent the phone
   that wait for an ACK, the running retransmission timeouts, the connection's retransmissions so far, the
   receive queue and the receive memory (bytes; rmem -1 without INET_DIAG_MEMINFO). valid 0: no answer for the
   established connection. */
struct swin_sock {
    int valid;
    unsigned dr, ar, unacked, retransmits, total;
    long rq, rmem;
};
/* resources.c starts one background table walk per accept. The coordinator polls it
   and calls swin_found with the reader's CPU and wall time. */
void swin_find(void);
int receiver_lookup_poll(void); /* -1 pending, 0 absent, 1 found; never waits */
void receiver_lookup_cancel(void);
void swin_found(int found, long long cpu_us, long long wall_us);
long long swin_clock_us(clockid_t clock);
/* Exact socket query (0 none), station counters (1 all four), TcpExt counters (-1 missing). */
int swin_socket(struct swin_sock *s);
int swin_station(long long v[4]);
void swin_netstat(long long v[4]);

void swin_accept(int64_t now, int fresh); /* main.c: tcp_accepted (starting 1; active 0: opens only when none) */
void swin_active(int64_t now);            /* resources.c link_start: the projection's activation */
void swin_end(void);                      /* main.c finish: every session end; the window closes */
void swin_tick(int64_t *until);           /* main.c, every loop pass: samples, then one queued row at a time */
void swin_stall(long long at, long long ms, const char *end); /* resources.c stall_end */
void swin_music(long long at, unsigned ms, int control); /* end of a playback zero run or timeout stall */
void swin_flush(void);                    /* resources.c link_end: the pending stalls with what exists */
void swin_exit(void);                     /* main.c, the daemon's exit: everything queued, written now */

/* The pure parts (tests/daemon/swin_test.c) */
void swin_b62(char *out, unsigned width, long long v); /* base 62, saturating; '-' for v < 0 */
void swin_encode(char out[SWIN_W], const struct swin_sock *s, long long xdelta, const long long *sta);
const char *swin_limit(long long cpu_us, long long wall_us, long long cpu_sum_us, long long elapsed_ms);
#endif
