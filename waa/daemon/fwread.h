#ifndef WAA_FWREAD_H
#define WAA_FWREAD_H
/* The diagnostic copy of wl12xx.ko (CMU TUNE item radio, patches/wl12xx_diag.s): what the daemon reads
   from it and what it reports (fwread.c). The pure parts below are what waa/tests/daemon/fwread_test.c
   drives; resources.c calls the fwr_session_* / fwr_* hooks. */
#include <stddef.h>
#include <stdint.h>

enum { FWR_SEL0 = 0xf0, FWR_DIAG_LEN = 132, FWR_TESTMODE = 45, FWR_DATA_LEN = 576 };
enum { FWR_GATE, FWR_CLOCK, FWR_CLEAR, FWR_ARM, FWR_STREAK, FWR_INPUT, FWR_REQUEST,
       FWR_ID_PSI, FWR_ID_TIM, FWR_HOLD, FWR_PS_TX, FWR_FIELDS };
extern const uint32_t fwr_addr[FWR_FIELDS];
extern const unsigned fwr_width[FWR_FIELDS];

/* NL80211_CMD_TESTMODE (45): WIPHY (1, u32) + nested TESTDATA (69): TI command 2 (interrogate, child 1)
   and the selector (child 4). 48 bytes; 0 when cap is too small or the field unknown. */
size_t fwr_request(uint8_t *buf, size_t cap, uint16_t family, uint32_t seq, uint32_t phy, unsigned field);
/* The answer to that request: 0 and *value (the field, little-endian, its width) when it is the
   kernel's answer to seq in family with nested TESTDATA holding child 3 of exactly 576 bytes that
   echoes command 10, status 1, the field's address and width; a negative errno for the kernel's
   netlink error to seq; 1 for anything else (another sequence, a short or malformed message).
   FWR_HOLD returns (threshold << 8) | suspended slot (0 if none), -ENODATA unless a single
   station is associated and at most one slot is suspended. FWR_PS_TX returns
   (slot << 1) | PS eligibility, or -ENODATA without one unambiguous peer. */
int fwr_reply(const uint8_t *buf, size_t len, uint16_t family, uint32_t seq, unsigned field, uint32_t *value);

/* The AP's consecutive-failure limit (ACX_MAX_TX_FAILURE, command 58). Stock 7.3.10.0.142 reads it at one place
   (0x25d2a): the limit-th consecutive failure (count+1 >= limit) suspends the peer for a second (0x25cd0) or posts
   MAX_TX_RETRY 0x100000; frame retries, rate, power save and aggregation do not read it. The driver sends 100 at every AP bring-up
   (wl1271_init_vif_specific 0x14b48 -> wl1271_acx_ap_max_tx_retry 0x11be8). The car's holds came 80-290 ms after
   the last success while the phone kept sending (private research maxtx18/CAR-EVIDENCE.md, README.md).
   NL80211_CMD_TESTMODE with NLM_F_ACK: TI command 3 (configure; stock wl1271_tm_cmd 0x1bcac), IE 58, DATA the stock
   12-byte body: 8 bytes the driver fills, role, 0, le16 limit. 64 bytes; 0 when cap, role or limit do not fit. */
enum { FWR_MAXTX_STOCK = 100, FWR_MAXTX_LIMIT = 65535, FWR_MAXTX_IE = 58 };
size_t fwr_maxtx_request(uint8_t *buf, size_t cap, uint16_t family, uint32_t seq, uint32_t phy, unsigned role,
                         unsigned limit);
/* The kernel's acknowledgement of seq: 0 taken, its negative errno refused, 1 anything else. */
int fwr_ack(const uint8_t *buf, size_t len, uint32_t seq);
/* FWR_HOLD's answer as the AP failure block at 0x20009104: 0 and the role (+0, written only by command 58 at
   0x25cc0), the limit (+2) and the registered peers (+10); otherwise as fwr_reply (1, or the kernel's errno). */
int fwr_maxtx_block(const uint8_t *buf, size_t len, uint16_t family, uint32_t seq, unsigned *role, unsigned *limit,
                    unsigned *peers);

/* One complete txdiag_v2 record (patches/wl12xx_diag.s reader); 0 ok, -1 short or not ours. */
struct fwr_diag {
    uint32_t ps, now, feat, serial, serial_at, epoch, n, sum_lo, sum_hi, max, invalid, acks, worst;
    uint32_t bucket[10], res_lo, res_hi, res_max, res_worst, oldest, air_lo, air_hi, air_max, rate;
};
int fwr_diag_parse(const uint8_t *b, size_t len, struct fwr_diag *d);

/* The newest "waa_peer hlid=%u aid=%u ac_bytes=%08x sp=%u wmm=%u" line in a kernel log buffer. */
struct fwr_peer {
    unsigned hlid, aid, ac[4], sp, wmm; /* ac: BE, BK, VI, VO (the command's byte order) */
};
int fwr_peer_parse(const char *log, size_t len, struct fwr_peer *p);

/* The read cost breaker: 2 Hz (the gate word) while a session streams; a soft breach (a read over
   FWR_MAX_US or the minute's p99 over FWR_P99_US) drops to one read a minute and recovers after
   FWR_RECOVER_MINUTES FULL streaming minutes that each had a successful timed gate read below the soft
   limits. An empty or partial minute and a session-end row neither advance nor reset that count; a breach
   resets it. A hard breach (a read of FWR_HARD_US or more, which holds the driver mutex the receive thread
   needs, a worker receive timeout, or an explicit request unanswered for FWR_TIMEOUT_MS) stops sampling for the boot.
   The car's own reads were 5.960 ms and 6.364 ms under two saturated cores: the 12 ms read / 8 ms p99
   limits leave about twice that cost while keeping a read clearly cheaper than the receive stall it causes. */
enum { FWR_FAST, FWR_SLOW, FWR_OFF };
enum { FWR_P99_US = 8000, FWR_MAX_US = 12000, FWR_HARD_US = 100000, FWR_TIMEOUT_MS = 1000, FWR_KEEP = 128,
       FWR_RECOVER_MINUTES = 2 };
/* how long the loop waits on the worker's socket for an answer it has just asked for; a later answer is taken
   at a later pass */
enum { FWR_WAIT_MS = 50 };
struct fwr_cost {
    int mode;
    char why[24];        /* the latest breach: slow, p99, timeout */
    unsigned n;          /* the minute's reads with an answer */
    unsigned us[FWR_KEEP];
    unsigned max_us;
    unsigned quiet;      /* full SLOW minutes with a successful quiet gate read */
    int minute_breach;   /* a breach in this minute already (its p99 then does not count again) */
};
/* us: measured reply cost, or -1 for the explicit watchdog with no reply. Either timeout latches OFF. */
int fwr_cost_read(struct fwr_cost *c, int64_t us, int timeout);
/* the minute's end: p99 and max into p99 and max (us; 0 none), the p99 breach applied; 1 on a breach.
   full_with_gate: a full streaming minute containing a successful gate read */
int fwr_cost_minute(struct fwr_cost *c, unsigned *p99, unsigned *max, int full_with_gate);

/* The gate word's minute (bits 11-12: the coexistence gate). */
struct fwr_gate {
    unsigned n, set, edges, bits, err;
    long long set_ms, last_at;
    int last; /* -1 none yet */
};
void fwr_gate_sample(struct fwr_gate *g, long long at, int ok, uint32_t word);

/* resources.c hooks (no-ops without the diagnostic module) */
void fwr_begin_pass(int health);
void fwr_session_start(const char *debugfs, const char *phy);
void fwr_session_end(void);
void fwr_collect(int64_t now);
void fwr_tick(int64_t now, int64_t *until);
void fwr_diag_sample(long long now);        /* every 10 s with driver_state */
/* A debugfs file the driver serves under its mutex (driver_state, txdiag_v2, fw-statistics), read by the session's
   worker as read_text reads (at most cap-1 bytes, NUL-terminated; its length or -1). -1 also without a worker, while
   the worker still waits for an earlier read, or when no answer came within FWR_WAIT_MS: that sample is missing
   (its late answer is dropped). The loop never waits longer for the driver. */
enum { FWR_FILE_MAX = 4096 };
int fwr_read_file(const char *path, char *buf, size_t cap);
int fwr_read_state(const char *path, char *buf, size_t cap);
/* Jiffies on the pinned kernel are 10 ms. Missing observations are -1.
   Offsets are measured from the backdated socket onset. */
struct fwr_path {
    const char *unavailable; /* reason when no extended snapshot has been read */
    int ps, oldest, status, retries, good, limited;
    long long ps_at, serial;
};
long long fwr_history_until(void); /* latest extended snapshot, 0 without one */
void fwr_stall_path(long long at, long long detect, long long end, struct fwr_path *path);
/* The car->phone history of [from, to] bin by bin (640 ms each, from the existing ten-second reads, no new driver
   read) for the session-start window's stall_air rows (swin.c): state 0 no record in a read that covered the bin,
   1 the bin, 2 no read covered it; covered: ms of the bin the newest read holding it had seen (640 complete).
   Returns the bins filled (at most max), 0 with *why when there is no extended history. */
struct fwr_air_bin {
    long long start;
    int state, covered;
    int run; /* peak of consecutive peer 3/10 results on one tick: count << 8 | tick, -1 without a closed WSR1 bin */
    uint32_t good[2], result, detail[4], serial, ps, status_tick, oldest;
};
int fwr_air(long long from, long long to, struct fwr_air_bin *out, int max, const char **why);
void fwr_minute_rows(int full); /* full: a streaming minute, not a session-end row */
void fwr_peer_row(void);                     /* a new association */
int fwr_stall_gate(char *out, size_t cap, long long from, long long to);
/* Check the retry hold once. With a host backlog and no hold, check the
   peer's power-save eligibility just after the reply. Both reads are optional. */
void fwr_stall_probe(int queued);
void fwr_stall_hold(char *out, size_t cap, long long at, long long detect, long long end);
/* the confirmation the selector waits for (CMU TUNE radio/confirm), once a boot: rx and tx of the
   station both rose since its previous call for the same station (rxtx: its counters, -1 unread) */
void fwr_confirm(const char *station, const long long rxtx[2]);
enum fwr_image { PICK_UNKNOWN, PICK_STOCK, PICK_PSI, PICK_TIM };
enum fwr_image_status { IMAGE_PENDING, IMAGE_VERIFIED, IMAGE_MISMATCH };
enum fwr_image_status fwr_image_check(enum fwr_image claim, unsigned seen, const uint32_t words[2]);
void fwr_reject_firmware(void);
int fwr_firmware_mismatch(void);
int fwr_firmware_unverified(void);
int fwr_firmware_claim(void); /* eligible evidence uses the selector, without a matching pair */
int fwr_confirm_due(void); /* 1 while the copy runs this boot and nothing confirmed it yet */
#endif
