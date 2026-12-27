#ifndef WAA_DAEMON_H
#define WAA_DAEMON_H
#include "wpp_pty.h"
#include <dbus/dbus.h>
#include <stdint.h>
#include <sys/types.h>

#define RECEIVER_PORT 5288
#define ADMIT_KIB (150 * 1024)
#define FAILURE_LIMIT 3
enum { COORDINATOR_POLL_FDS = 7 };

enum radio_budget { AP_INITIAL, AP_WAIT_DIAL, AP_RETRY_USED };

struct record {
    char boot[40], reason[80];
    unsigned failures, stopped, signal_seen, radio;
    long pid;
    unsigned long long born;
};

struct receiver {
    unsigned long seq, cmd_seq, ended;
    char gen[64], state[16], pin[16], serial[64], last_end[64], detail[16], reply[80];
    int aap_session, activated, pairreq, btstart; /* -1 when the shim omits them */
    int wired, teardown, ready, retired, overflow, stalled;
    char cleanup[16], why[64];
};

const char *setting(const char *name, const char *fallback);
/* note, note_detail: 1 when the row was written, 0 when the budget or the append refused it */
int note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* note with the time of the act it reports, taken before the act (another process reacts to it) */
int note_at(int64_t at, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int note_checkpoint(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note_receipt(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern int receipts_muted;
int note_stall_path(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* The session-start window's rows (swin.c): their own allowance, all of a window or nothing (1 granted and
   charged), then each granted row appended uncharged. */
int log_window_grant(size_t bytes);
int log_music_grant(size_t bytes);
int note_window(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int log_stall_overflow(unsigned total, unsigned budget, int final);
int note_detail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* A short-gap measurement row: the stall path surplus budget, filled after the paths */
int note_measurement(int64_t minute, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Refused short-gap minutes, counted once each; the receipt uses the same surplus rule as stall paths */
int log_short_overflow(int final);
/* After a session's finish row or the daemon's exit row (written: that row's note result) */
void log_final(const char *end, int written);
/* 1 when a note() row of this message is a key row (storage.c: a session's boundaries, decisions and errors) */
int log_key_row(const char *message);
/* The minute fsync of daemon.log; the write stalls (>= 50 ms) and the longest write or sync since the
   previous call of log_write_stats for the same transport (wireless, wired, anything else: the AP's points). */
int log_sync(void);
void log_write_stats(const char *transport, unsigned *stalls, long long *max_ms);
int read_text(const char *path, char *buf, size_t cap);
void reclaim_exported_log(void);
int storage_open(struct record *r);
int atomic_file(const char *name, const char *data);
int stage_file(const char *stage, const char *data);
int atomic_file_staged(const char *stage, const char *name, const char *data);
/* The installer directory's mode files (stream-mode, video-window): storage.c */
int mode_read(const char *path, char mode[8], unsigned *misses);
int mode_write(const char *path, const char *mode, unsigned misses, const char *why);
/* H14: the shim refuses a mode file over 64 bytes (waa_shim.c: st_size > 64). The widest one the daemon
   writes is "aac\nmisses=99 boot=<id>\n": 20 bytes + the id, so the id is printed (and compared) up to 36
   characters, a kernel boot UUID's length: 56 bytes. */
enum { MODE_BOOT_MAX = 36 };
int mode_write_boot(const char *path, const char *mode, unsigned misses, const char *boot, const char *why);
int sync_parent(const char *path);
long long write_backoff_ms(void);
void sync_parent_after(const char *path, const char *what);
void sync_due_retry(void);
void remember_decision(const char *line, const char *message);
int snapshot_start(const char *boot);
int snapshot_save(const char *boot, const char *event, const char *ssid, const char *key, int64_t ap_ready_ms);
void snapshot_first_next(void);
int keep_oem_archives(const char *why, const char *boot);
long oem_newest(void);
void oem_keep_soon(const char *why);
const char *oem_keep_requested(void);
int oem_filter(const char *line, char *out, size_t cap);
const char *oem_keep_word(unsigned i, const char **zone, int *nocase);
int clock_row(char *out, size_t cap);
int save_record(const struct record *r);
int credentials(char ssid[33], char key[64]);
long available_kib(void);
enum sample_point { SAMPLE_ACTIVE, SAMPLE_MINUTE, SAMPLE_END };
const char *measurement_transport(const char *transport);
void resource_sample(const char *transport, enum sample_point point);
void resource_point(const char *label);
int link_tick(int64_t *until); /* one when this pass sampled the wireless second */
void radio_probe_start(void);
/* BCA's latest status of a Bluetooth service (bus.c), for the minute link row. */
void bca_state(unsigned service, unsigned status);
int bca_aa_drop(unsigned service, unsigned device); /* main.c: the stock AA policy, see there; 1 sent */
void bca_aa_drop_connected(void);                  /* bus.c */
void a2dp_row(unsigned status, unsigned device);   /* main.c: music (2) rows and the player status for the */
void a2dp_player(unsigned status);                 /* A2DP idle drop */
int btmusic_message(DBusConnection *c, DBusMessage *m); /* bus.c: 1 for the player status signal */
/* The receiver's connection, found once in /proc/net/tcp; its receive queue by inet_diag (-1 none). */
long receiver_rxq(void);
/* The TCP_INFO of the latest receiver_rxq answer (valid 0: none; rtt, rttvar and rto in microseconds;
   last_data_sent, last_data_recv and last_ack_recv in ms since the respective TCP event). */
struct tcp_now {
    int valid;
    unsigned retransmits, rto_us, unacked, lost, retrans, rtt_us, rttvar_us, cwnd, total_retrans;
    unsigned backoff, options, last_data_recv, last_ack_recv, wqueue, sacked, last_data_sent;
    int expires_ms;  /* type 1 and within TCP_RTO_MAX, -1 otherwise */
};
const struct tcp_now *receiver_tcp(void);
long long receiver_dead_ms(void); /* resources.c: quiet with an RTO running, else -1 */
/* A wireless session's end as the receiver connection saw it, for the shim_ended row: one lookup now,
   " quiet_ms=<since the last inbound data byte> tcp=<the connection's state>" ("" without a session). */
void link_end_fields(char *out, size_t cap);
/* The reason of the wireless session end that the next SAMPLE_END closes (main.c finish): an end that is
   not an orderly stop gets the last 15 s of the per-second ring as one tcp_end row. */
void link_end_reason(const char *reason);
/* storage.c: 1 while the detail rows written are a session's only end sample (no minute sample came):
   they may borrow like key rows. */
void log_detail_key(int on);
void radio_probe_stop(void);
/* calllink.c: the hands-free voice link as the stock Bluetooth stack holds it, read on the wireless second.
   pid and born name the stack process (the boot record's); 0 while none is known. */
void calllink_tick(long pid, unsigned long long born);
/* The latest ACL scan: every connected entry (links), non-idle entries that are not connected (busy),
   the single link's role and mode when there is exactly one, and the voice slot's state. */
struct acl_now {
    int valid, links, busy, slot, role, mode, voice;
    long pid;
    unsigned long long born;
    int64_t at;
};
void calllink_acl(struct acl_now *out);
/* One immediate read of the mapped stack memory for the execution-time guard (1 valid look, 0 otherwise). */
int calllink_acl_fresh(struct acl_now *out);
/* btsniff.c: automatic ACL Sniff control for wireless AA sessions (README "BT Sniff control"). */
void btsniff_reset(void);
void btsniff_session_start(long long now);
void btsniff_session_end(long long now);
void btsniff_tick(long long now);
void btsniff_bca(long long now, unsigned service, unsigned status);
void btsniff_bthf(long long now, unsigned state, unsigned call1, unsigned call2);
void btsniff_call_lost(void); /* BTHF owner change or bad signal: call state only */
void btsniff_state_lost(void); /* HMI bus/BCA loss: call and service state unknown */
/* bdsreq.c: one stock BDS ReqSniff on the service bus (com.jci.bds SendCommand opcode 27).
   The guard is called after the bus is open and again immediately before the message is sent.
   0 not sent, 1 method reply received, 2 sent but no reply (timeout: never resend). */
enum { BDS_SNIFF_NOT_SENT, BDS_SNIFF_REPLIED, BDS_SNIFF_UNKNOWN };
int bds_req_sniff(int on, int (*guard)(void *), void *ctx);
long long bds_req_sent_at(void); /* monotonic ms of the last attempted send, 0 before one */
int bthf_message(DBusMessage *m); /* bus.c: BTHF CallStatus signal and owner change */
void hmi_bus_register(DBusConnection *c);
int hmi_bus_pending(void); /* 1 when no HMI bus is registered or unread input is waiting */
void hmi_state_reset(void); /* bus.c: forget change-only BCA/BTMusic caches after a bus/owner loss */
const char *build_id(void);
void startup_rows(void);
int bds_find(struct record *r);
int bds_same(const struct record *r);
void address_health(void);
int address_watch_fd(void);
int address_sync_fd(void);
int address_current(void);
void address_update(int watch_ready, int sync_ready);
void address_stop(void);
void close_inherited(int keep);
void listen_dial(int present);
void listen_address(int worker);
void listen_observe(const struct receiver *s, int admit);
int listen_pending(const char *gen);
int listen_finish(void);
int listen_confirmed(const char *gen);
extern int64_t listen_retry_due;
int shim_state(struct receiver *s);
int shim_control_gone(void);
int shim_command(const char *cmd);
const char *shim_blocked(const struct receiver *s);

DBusConnection *bus_open(const char *address);
void bus_close(DBusConnection *c);
DBusMessage *bus_call(DBusConnection *c, DBusMessage *m);
struct bca_event {
    unsigned status, device, result;
    char path[32];
};
/* Returns 1 for a service status, 0 for unhandled, -1 for owner change. */
int bca_message(DBusMessage *m, const char *owner, struct bca_event *e);
int bca_query(DBusConnection *c, const char *owner, struct bca_event *e);
int bca_owner(DBusConnection *c, char owner[256]);
void bca_subscribe(DBusConnection *c);
void activation_handsfree_signal(const dbus_int32_t fields[4]);
void bca_handsfree_row(const dbus_int32_t v[4], int query, int baseline);
void bca_seen(char *out, size_t cap);
int nms_radio_idle(void);

int ap_start(void);
#define AP_STATUS_DIAL_MS 5000   /* the daemon's loop waits for it at a dial */
#define AP_STATUS_GUARD_MS 10000 /* the AP guard's first look: nothing waits on it */
enum { AP_DEFAULT_CHANNEL = 6, AP_DEFAULT_MHZ = 2407 + 5 * AP_DEFAULT_CHANNEL };
int ap_ready_same(const char *path, unsigned long long generation);
int ap_ready_proof(const char *path, char ip[16], char mac[18], unsigned *freq,
                   unsigned long long *generation, unsigned expected_mhz, int freshness_ms);
int ap_status(char ip[16], char mac[18], unsigned *freq, int timeout, unsigned expected_mhz);
int ap_down(void);
int ap_down_needed(void);
void ap_log_sync(void);
int ap_release_journal(void);
int ap_worker_alive(void);
/* The running worker supervisor's pid, -1 once it is reaped or before a start. */
long long ap_worker_pid(void);
void ap_wake_waiter(const char *file);
void ap_logs(void);
int ap_log_fd(void);
void ap_reap_pending(void);
int ap_preflight_owner(void);
int ap_marker_wait_expired(void);
/* place.c: the AP start chain's CPU placement row, one per AP start. The
 * begin snapshot is taken as the worker is forked; the row is written when the
 * daemon accepts the worker's ready marker or the start fails or times out. */
void place_chain_begin(void);
void place_chain_sample(void);
void place_chain_end(void);
int ap_guard(int argc, char **argv);
int process_generation_live(long long pid, unsigned long long generation);
#endif
