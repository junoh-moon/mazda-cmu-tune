#define _GNU_SOURCE
#include "daemon.h"
#include "netdiag.h"
#include "dhcp.h"
#include "arm.h"
#include "receiver_pin.h"
#include "fwread.h"
#include "stream.h"
#include "tune.h"
#include "vwin.h"
#include "swin.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

enum phase { IDLE, WAIT_AP, WAIT_ARM, WRITE_START, OFFERED };
enum { QUERY_MS = 5000, SAMPLE_MS = 60000, HOLD_AFTER_MS = 1000, REDIAL_DEAD_MS = 2000, FIRST_BUDGET_MS = WPP_PHONE_FIRST_MSG_TIMEOUT_MS - 1000 };
enum { HANDSFREE_SIGNAL_MS = 200 };
/* prepare_start reads the AP's facts again only when the arm's own reading is older than this. A local arm (the
   listener exists: every arm after the boot listen) is answered by the shim's control thread, normally within 0.2 s
   (waa/shim/CONTROL.md); one that set the listener up waits for jciAAPA's worker (up to 1-2 s) and the receiver's
   reply (up to 6 s), which is the window the second reading exists for. A second reading takes about this long
   itself (969 ms on the first drive), so below it it would not leave the facts any younger at the offer. */
enum { AP_FACTS_FRESH_MS = 1000 };
/* VM report R1/R3: wired minimum 429 MiB, wireless estimate +4–6 MiB.
   Leave room for stock services before admission and during projection. */
enum { END_KIB = 100 * 1024, NO_ACCEPT_MS = 68000, CREDENTIAL_ACCEPT_MS = 80000, TCP_CONNECT_MS = 40000 };
static struct {
    struct record record;
    struct wpp_hu hu;
    enum phase phase;
    pid_t recovery;
    int pty, owned, active, peer_data, fatal, connected_status, pending, retiring, end_pending, end_resume,
        wired, ap_released;
    unsigned event_rows, suppressed, signals, lapses;
    int from_signal, writing_hold, start_started, joined, hold_only;
    int btstart_seen, cutoff_query_used, wired_seen;
    int hold_summary; /* hangup: this projected session's video_hold row is written (cleared by finish) */
    int64_t fallback_due, signal_query_after, ap_facts_at, arm_ack_ms;
    unsigned long long ap_generation;
    unsigned offer_device, dial_id, offer_dial;
    unsigned long long offer_pre_bytes;
    int64_t connected_at, activation_due;
    size_t start_left, frame_left;
    int writing_credentials, connect_status_seen;
    uint32_t prior_rx[WPP_TYPE_COUNT];
    int64_t held, offered_at, no_accept_until, retry_arm, next_wireless, next_wired, next_aac, next_early;
    int64_t next_reread; /* stream.c: the one re-read of the adapter's state after a session's end */
    unsigned device, freq;
    unsigned long cmd_seq, ended;
    int64_t seen, end_warn, first_deadline, arm_until, starting, next_lapse;
    /* evidence (adv1 C4/C7): pre-offer input, credential rows, deferred snapshot */
    unsigned long long pre_bytes;
    unsigned creds_requested, creds_written;
    int64_t next_deferred, ready_ms, pending_ready_ms;
    char deferred[80];
    const char *blocked, *shim_exit, *handsfree;
    char wait_reason[sizeof ((struct receiver *)0)->reply];
    char path[32], serial[64], ip[16], mac[18], ssid[33], key[64];
    char shim_phase[16], shim_gen[64], ready[PATH_MAX], session[PATH_MAX], wired_gen[64];
} d;
static DBusConnection *bus;
static char owner[256];
static volatile sig_atomic_t stopping;
static int marker_stop, overflow_seen, bds_latched;
static int64_t next_snapshot;

/* Pin the already-filtered capture across AP cleanup, OEM rotation and a
   daemon relaunch. The previous boot's exported .1 always keeps its slot. */
#define INCIDENT_FILE ".bds-snapshot"
enum { SNAP_BYTES = 65536 };
static int incident_saved;

static ssize_t read_prefix(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t got = read(fd, buf, n);
    close(fd);
    return got;
}

/* Called after ordinary boot rotation. If power failed during the exit
   merge, the old boot's pin is its last complete incident capture. */
static int restore_incident(void)
{
    char pin[112], header[112];
    int n = snprintf(header, sizeof header, "waa-snapshot-v1 boot=%s\nevent=bds-restarted\n",
                     d.record.boot);
    if (read_prefix(INCIDENT_FILE, pin, n) != n)
        return 0;
    if (!memcmp(pin, header, n))
        return 1;
    char *event = memchr(pin, '\n', n);
    if (event && event - pin == strchr(header, '\n') - header &&
        !memcmp(event, "\nevent=bds-restarted\n", strlen("\nevent=bds-restarted\n"))) {
        strcpy(event, "\nevent=exit-pending\n");
        size_t len = strlen(pin);
        if (read_prefix("volatile.snap.1", header, len) == (ssize_t)len && !memcmp(pin, header, len)) {
            if (rename(INCIDENT_FILE, "volatile.snap.1"))
                note("incident_restore_failed errno=%d", errno);
            return 0;
        }
    }
    unlink(INCIDENT_FILE);
    return 0;
}

static int incident_exit(const char *event)
{
    char *prior = malloc(SNAP_BYTES + 1), *out = malloc(SNAP_BYTES + 1);
    int rc = -1;
    if (!prior || !out || read_text(INCIDENT_FILE, prior, SNAP_BYTES + 1) < 0)
        goto done;
    char *tail = strstr(prior, "\n[oem]\n");
    char *end = tail ? strstr(tail, "\n[decisions]\n") : NULL;
    if (!end)
        goto done;
    *end = 0;
    /* An interrupted merge must not have a successful stop header. */
    if (snapshot_save(d.record.boot, "exit-pending", d.ssid, d.key, d.pending_ready_ms) ||
        read_text("volatile.snap", out, SNAP_BYTES + 1) < 0)
        goto done;
    char *pending = strstr(out, "\nevent=exit-pending\n");
    if (!pending)
        goto done;
    pending += sizeof("\nevent=") - 1;
    size_t len = strlen(event);
    memcpy(pending, event, len);
    memmove(pending + len, pending + strlen("exit-pending"),
            strlen(pending + strlen("exit-pending")) + 1);
    char *decisions = strstr(pending, "\n[decisions]\n");
    if (!decisions)
        goto done;
    char *at = decisions;
    const char *label = "\n[bds-incident]";
    size_t n = strlen(label) + strlen(tail);
    if (strlen(out) + n > SNAP_BYTES) {
        /* Dense sources: give the incident the existing OEM/kernel budget. */
        at = strstr(out, "\n[oem]\n");
        if (!at || at > decisions)
            goto done;
    }
    if ((size_t)(at - out) + n + strlen(decisions) > SNAP_BYTES)
        goto done;
    memmove(at + n, decisions, strlen(decisions) + 1);
    memcpy(at, label, strlen(label));
    memcpy(at + strlen(label), tail, strlen(tail));
    rc = atomic_file("volatile.snap", out);
done:
    free(prior);
    free(out);
    return rc;
}

static int snapshot(const char *event)
{
    int rc = 0;
    int64_t start = d.pending_ready_ms ? wpp_now_ms() : 0;
    const char *result = "combined";
    if (!incident_saved)
        rc = snapshot_save(d.record.boot, event, d.ssid, d.key, d.pending_ready_ms);
    else if (!strcmp(event, "exit") || !strcmp(event, "stop-error"))
        rc = incident_exit(event);
    else
        result = "pinned";
    if (rc)
        note("snapshot_write_failed errno=%d", errno);
    int64_t end = wpp_now_ms();
    if (d.pending_ready_ms) {
        note_at(end, "ap_snapshot ready_ms=%lld start_ms=%lld end_ms=%lld result=%s",
                (long long)d.pending_ready_ms, (long long)start, (long long)end, rc ? "failed" : result);
        d.pending_ready_ms = 0;
    }
    next_snapshot = end + SAMPLE_MS;
    d.deferred[0] = 0;
    return rc;
}

/* Repetitive probe and pre-admission ends share one checkpoint, written at
   most DEFER_MS later or at exit (codex-b #5); incidents stay immediate. */
enum { DEFER_MS = 30000 };
static void snapshot_soon(const char *event)
{
    if (!d.deferred[0])
        d.next_deferred = wpp_now_ms() + DEFER_MS;
    snprintf(d.deferred, sizeof d.deferred, "%s", event);
}

/* What the phone sent before the offer: parsed frames by type, raw bytes drained. */
static const char *pre_offer(unsigned long long bytes, const uint32_t *rx)
{
    static char text[160];
    int n = snprintf(text, sizeof text, "pre_offer_bytes=%llu pre_offer_frames=", bytes);
    const char *sep = "";
    for (unsigned i = 0; i < WPP_TYPE_COUNT && n < (int)sizeof text - 16; i++)
        if (rx[i]) {
            n += snprintf(text + n, sizeof text - n, "%s%u:%u", sep, i, (unsigned)rx[i]);
            sep = ",";
        }
    if (!*sep)
        snprintf(text + n, sizeof text - n, "none");
    return text;
}

static int stop_requested(void)
{
    struct stat st;
    if (lstat("daemon.stop", &st) && errno == ENOENT)
        return 0;
    if (!marker_stop) stream_radio_stop(wpp_now_ms());
    marker_stop = stopping = 1;
    return 1;
}

static void stop_signal(int sig)
{
    (void)sig;
    stopping = 1;
}

static void persist(void)
{
    if (save_record(&d.record)) {
        note("state_write_failed");
        d.fatal = 1;
    }
}

/* teardown=0/cleanup=unconfirmed is the shim's documented 10 s fallback.
   Keep that distinction in exit evidence; teardown=1 is never terminal. */
static int terminal(const struct receiver *s)
{
    return !strcmp(s->state, "idle") && !s->teardown &&
           (!strcmp(s->cleanup, "confirmed") || !strcmp(s->cleanup, "unconfirmed"));
}

static void end_observed(const struct receiver *s)
{
    const char *result = !strcmp(s->cleanup, "unconfirmed") ? "fallback" :
                         !strcmp(s->reply, "end") ? "ack" : "reconciled";
    note("shim_end_%s cleanup=%s", result, s->cleanup);
}

static int recover_shim(pid_t parent)
{
    struct receiver s;
    if (shim_state(&s))
        return -1;
    char gen[sizeof s.gen];
    strcpy(gen, s.gen);
    /* A previous writer may have died during listener IPC. The parent is
       already serving the phone. Never issue an end ahead of that arm. */
    if (!strcmp(s.state, "arming"))
        note("recovery_wait state=arming");
    int64_t end = wpp_now_ms() + 16000;
    while (!strcmp(s.state, "arming") && !s.retired && !s.stalled && !strcmp(s.gen, gen)) {
        if (getppid() != parent || wpp_now_ms() >= end) {
            note("shim_arm_recovery_timeout");
            return -1;
        }
        if (shim_control_gone())
            return 0;
        poll(NULL, 0, 180);
        if (shim_state(&s))
            return -1;
    }
    if (s.retired || s.stalled || strcmp(s.gen, gen))
        return 0;
    unsigned long before = s.cmd_seq;
    if (shim_control_gone())
        return 0;
    if (shim_command("end\n")) {
        note("shim_end_unavailable");
        return -1;
    }
    end = wpp_now_ms() + 20000;
    do {
        if (!shim_state(&s)) {
            if (s.retired || s.stalled || strcmp(s.gen, gen))
                return 0;
            if (s.cmd_seq > before && !strcmp(s.reply, "end") && terminal(&s)) {
                end_observed(&s);
                return 0;
            }
        }
        if (shim_control_gone())
            return 0;
        if (wpp_now_ms() >= end) {
            note("shim_end_unknown awaiting_confirmation=1");
            return -1;
        }
        poll(NULL, 0, 180);
    } while (getppid() == parent);
    return -1;
}

static void record_offers_stopped(const char *reason)
{
    d.record.stopped = 1;
    snprintf(d.record.reason, sizeof d.record.reason, "%s", reason);
    persist();
    note("offers_stopped reason=%s", reason);
}

static void stop_offers(const char *reason)
{
    /* Every stop is for this boot only: no file carries it to the next boot
       (owner 2026-12-05, wireless starts on every boot). */
    int new_bds = !strcmp(reason, "bds-restarted") && !bds_latched;
    if (new_bds) {
        bds_latched = 1;
        note("bds_restarted scope=this_boot");
    }
    if (!d.record.stopped)
        record_offers_stopped(reason);
    else if (!new_bds)
        return;
    snapshot_first_next(); /* an unrecoverable incident: volatile.first (adv3 D1) */
    if (!snapshot(reason) && new_bds && !incident_saved) {
        if (!link("volatile.snap", INCIDENT_FILE))
            incident_saved = 1;
        else
            note("incident_pin_failed errno=%d", errno);
    }
}

/* rearm_steps (ws68 boot 95: 3.15 s from finish to a held dial's offer, 0.8 s of it the AP status): the
   start and end of each synchronous step between the last finish() and a re-armed dial's StartRequest, on
   the log's clock; one row at that write. Plain stores, nothing read for it. */
static struct {
    int64_t fin0, fin1, snap0, snap1, retired, rearm, arm0, ap0, ap1, armed;
    unsigned calls;
    char finish[24], blocked[24];
} rt;

static void drop_arm(void)
{
    if (d.retiring)
        rt.retired = wpp_now_ms();
    d.owned = d.pending = d.retiring = d.end_pending = 0;
}

/* ServiceTerm can leave both files live indefinitely. Forget command ownership
   before unwinding so cleanup never writes into a retiring or replacement BLM. */
static void release_generation(const char *reason, const char *gen)
{
    if (!d.shim_exit) {
        note("shim-retired reason=%s gen=%s releasing_ap=1", reason, gen);
        snapshot_first_next();
        snapshot(reason);
    }
    d.shim_exit = reason;
    drop_arm();
}

static void finish(const char *reason, int failed);

static int generation_ended(const struct receiver *s)
{
    if (s->stalled)
        release_generation("drain-stalled", s->gen);
    else if (s->retired)
        release_generation("service-stop", s->gen);
    else if (*d.shim_gen && strcmp(d.shim_gen, s->gen)) {
        note("shim-restarted old=%s gen=%s", d.shim_gen, s->gen);
        d.shim_gen[0] = 0;
        drop_arm();
        if (d.phase >= WAIT_ARM)
            finish("shim-restarted", 0);
        return 1;
    }
    return d.shim_exit != NULL;
}

/* A phone deadline or hangup can precede the arm reply. Never overlap commands
   or let a late acknowledgement start an offer on the next phone connection. */
static void retire_offer(void)
{
    struct receiver s;
    if (!d.owned || shim_state(&s) || generation_ended(&s))
        return;
    if (d.end_pending) {
        if (s.cmd_seq == d.cmd_seq || !terminal(&s)) {
            if (d.end_warn && wpp_now_ms() >= d.end_warn) {
                note("shim_end_unknown");
                d.end_warn = 0;
            }
            return;
        }
        end_observed(&s);
    } else {
        if (d.pending && s.cmd_seq == d.cmd_seq)
            return;
        if (!strcmp(s.pin, "failed"))
            stop_offers("pin-failed");
        int refused = d.pending && s.cmd_seq == d.cmd_seq + 1 &&
                      !strncmp(s.reply, "arm-refused:", 12);
        if (!refused && !strcmp(s.state, "idle") && !terminal(&s))
            return;
        if (!refused && strcmp(s.state, "idle") && !strcmp(s.serial, d.serial)) {
            /* F1: the shim owes the picture/media resume as after a ping end (end-resume) */
            if (shim_command(d.end_resume ? "end-resume\n" : "end\n"))
                return;
            d.end_pending = 1;
            d.cmd_seq = s.cmd_seq;
            d.end_warn = wpp_now_ms() + 8000;
            return;
        }
    }
    drop_arm();
}

static void finish(const char *reason, int failed)
{
    swin_end(); /* swin.c: every session end closes the window in RAM; its rows are written later */
    memset(&rt, 0, sizeof rt);
    rt.fin0 = wpp_now_ms();
    snprintf(rt.finish, sizeof rt.finish, "%s", reason);
    int offered = d.phase == OFFERED, charged = failed && offered && !d.active;
    tune_session_end(reason); /* tune.c: no-op unless this session set them */
    if (d.active) {
        btsniff_session_end(wpp_now_ms());
        stream_gap_rows(); /* collect completed playback minutes before link_end clears the radio history */
        link_end_reason(reason); /* resources.c: an end that is not an orderly stop gets its last 15 s */
        resource_sample("wireless", SAMPLE_END);
    }
    if (offered) {
        netdiag_session(0);
        unlink(d.session);
        stream_session_end(d.starting || d.connected_at, d.connected_at != 0, "wireless"); /* stream.c: row, next start */
        d.next_reread = wpp_now_ms() + STREAM_REREAD_MS; /* a gap that ended after the end read */
        d.next_aac = 0;
        d.next_early = 0;
        /* vwin.c: row, next start, from this session's video (video.c: the record since CONNECTED; the end
         * sample above already read the state when the session was active) */
        struct video_count v;
        int known = d.connected_at && !video_session_count(&v);
        vwin_session_end(d.connected_at != 0, d.connected_at ? (long long)(wpp_now_ms() - d.connected_at) : 0,
                         known ? &v : NULL, reason);
    }
    if (charged) {
        /* A count for the logs only (saturating, the record's bound): no
           number of failed sessions stops offers (owner 2026-12-05, wireless
           on every boot). Each new session needs a new dial from the phone. */
        if (d.record.failures < FAILURE_LIMIT)
            d.record.failures++;
        snprintf(d.record.reason, sizeof d.record.reason, "%s", reason);
        persist();
    }
    const char *counts = offered ? pre_offer(d.offer_pre_bytes, d.prior_rx) :
                                   pre_offer(d.pre_bytes, d.hu.cnt.rx);
    if (offered || !failed) {
        char stages[64] = "";
        if (offered)
            snprintf(stages, sizeof stages, " credentials_written=%d connect_status_seen=%d",
                     d.creds_written != 0, d.connect_status_seen);
        int written = note("finish reason=%s failures=%u stopped=%u suppressed=%u signals=%u signal_seen=%u %s dial=%u%s",
                           reason, d.record.failures, d.record.stopped, d.suppressed, d.signals,
                           d.record.signal_seen, counts, offered ? d.offer_dial : d.dial_id, stages);
        log_final(reason, written); /* storage.c: the outcome and the loss counts are never both lost */
        /* A projected session's end rows reach flash now: the minute sync stops with the session, and the
           kernel's writeback leaves them 30 s or more in RAM (vm.dirty_expire_centisecs=3000 on the car). */
        if (d.active && log_sync())
            note("end_log_sync_failed errno=%d", errno);
    } else {
        d.lapses++;
        if (wpp_now_ms() >= d.next_lapse) {
            note("lapse reason=%s attempts=%u %s", reason, d.lapses, counts);
            d.lapses = 0;
            d.next_lapse = wpp_now_ms() + 30000;
        }
    }
    /* Either the session or the worker check can observe this loss first.
       A loss after the spent retry keeps its first-failure capture; it no
       longer stops offers (owner 2026-12-05: the AP is retried, spaced). */
    int retry_spent = offered && d.record.radio == AP_RETRY_USED &&
                      !d.record.stopped && !strcmp(reason, "ap-lost");
    if (charged || retry_spent)
        snapshot_first_next();
    rt.fin1 = rt.snap0 = wpp_now_ms();
    if ((offered && strcmp(reason, "probe")) || (failed && d.pending_ready_ms))
        snapshot(reason);
    else
        snapshot_soon(reason);
    rt.snap1 = wpp_now_ms();
    d.active = d.joined = d.hold_summary = 0;
    d.fallback_due = 0;
    d.starting = d.connected_at = d.activation_due = 0;
    if (d.hu.ap_ready) {
        wpp_hu_on_disconnect(&d.hu);
        wpp_hu_clear_ap(&d.hu, wpp_now_ms());
        if (!d.start_started && !d.held && d.pty >= 0)
            wpp_hu_on_connect(&d.hu, d.seen);
    }
    d.phase = IDLE;
    d.retiring = d.owned;
    if (d.retiring)
        retire_offer();
}

static int held_replacement(void)
{
    return d.phase == OFFERED && d.hold_only && d.pty >= 0 && d.device == d.offer_device;
}

static void rearm_replacement(void)
{
    if (d.record.stopped || d.wired || d.shim_exit || stopping)
        return;
    /* Preserve this PTY's completed hold, parser and first-frame deadline.
       arm() waits for retirement and checks the normal admission fences. */
    rt.rearm = wpp_now_ms();
    d.phase = WAIT_AP;
    d.blocked = NULL;
    d.hold_only = d.peer_data = 0;
    d.offered_at = d.retry_arm = 0;
    d.creds_requested = d.creds_written = 0;
    d.event_rows = d.suppressed = 0;
    listen_dial(1);
}

static void fail_handoff(const char *reason)
{
    int replacement = held_replacement();
    finish(reason, 1);
    if (replacement)
        rearm_replacement();
}

/* Retry transient admission failures on this dial after retiring any old arm. */
static void defer_admission(const char *reason)
{
    finish(reason, 1);
    if (!d.record.stopped && !d.wired && !d.start_started) {
        d.phase = WAIT_AP;
        d.retry_arm = wpp_now_ms() + QUERY_MS;
        snprintf(d.wait_reason, sizeof d.wait_reason, "%s", reason);
        d.blocked = d.wait_reason;
    }
}

static void receiver_tick(void);

static void hangup(void)
{
    if (d.pty >= 0) {
        if (d.held || d.hold_only) {
            int offered = d.offered_at && d.offer_dial == d.dial_id;
            note("rfcomm_down held_link_ms=%lld offered=%d dial=%u %s",
                 d.held ? (long long)(wpp_now_ms() - d.held) : 0LL, offered, d.dial_id,
                 offered ? pre_offer(d.offer_pre_bytes, d.prior_rx) : pre_offer(d.pre_bytes, d.hu.cnt.rx));
        }
        close(d.pty);
    }
    d.pty = -1;
    listen_dial(0);
    d.connected_status = 0;
    if (d.phase == OFFERED) {
        receiver_tick(); /* Accept and BCA disconnect can be ready in the same poll. */
        if (d.phase == OFFERED && (d.starting || d.connected_at || d.joined || d.creds_written)) {
            /* The phone's Bluetooth went while its Wi-Fi session goes on, and a power cut can come before the
               receiver ends it (upload cmu-20261219-_OXH boot 0018: 47 s later, no end rows): the session's
               video summary now, on flash at once. Once a session; the end writes its own rows as before. */
            if (d.active && !d.hold_summary) {
                d.hold_summary = 1;
                video_hold("wireless");
                if (log_sync())
                    note("hold_log_sync_failed errno=%d", errno);
            }
            d.hold_only = 1;
            return;
        }
    }
    if (d.phase == IDLE)
        return;
    if (d.peer_data)
        finish("pty-drop", 1);
    else if (d.phase == OFFERED)
        finish("probe", 0);
    else
        finish(d.blocked ? d.blocked : "link-closed", 1);
}

static void bca_status(const struct bca_event *e, int from_signal)
{
    int64_t observed = wpp_now_ms();
    static int refused_zero;
    if (e->status == 3 && !e->device) {
        if (!refused_zero)
            note("bca_refused reason=zero-device status=%u", e->status);
        refused_zero = 1;
        return;
    }
    refused_zero = 0;
    if (e->status != 3) {
        if (e->status == 6 && (!e->device || e->device == d.device) &&
            (!e->path[0] || !strcmp(d.path, e->path))) {
            hangup();
        }
        return;
    }
    if (d.fatal || stopping)
        return;
    if (d.connected_status) {
        struct pollfd old = {d.pty, 0, 0};
        if (poll(&old, 1, 0) < 1 || !(old.revents & (POLLHUP | POLLERR | POLLNVAL))) {
            if (d.device == e->device && !strcmp(d.path, e->path))
                return;
            if (d.pty >= 0 && d.phase == OFFERED) {
                /* The receiver can accept before its notification is dispatched. */
                if (!d.starting && !d.connected_at)
                    receiver_tick();
                if (d.starting || d.connected_at) {
                    note("rfcomm_second device=%u current_device=%u dial=%u",
                         e->device, d.device, d.dial_id);
                    return;
                }
            }
        }
    }
    hangup();
    if (d.fatal)
        return;
    d.blocked = NULL;
    int64_t previous = d.seen;
    int live = d.phase == OFFERED;
    d.held = d.retry_arm = 0;
    if (!live)
        d.offered_at = 0;
    d.writing_hold = d.start_started = 0;
    d.seen = observed;
    d.from_signal = from_signal;
    d.dial_id++;
    d.pre_bytes = 0;
    d.device = e->device;
    d.connected_status = 1;
    strcpy(d.path, e->path);
    d.first_deadline = d.seen + FIRST_BUDGET_MS - (from_signal ? 0 : QUERY_MS);
    note("rfcomm source=%s device=%u status=%u redial_interval_ms=%lld dial=%u",
         from_signal ? "signal" : "query", e->device, e->result,
         previous ? (long long)(observed - previous) : -1LL, d.dial_id);
    if (strncmp(e->path, "/dev/pts/", 9) || !e->path[9] ||
        e->path[9 + strspn(e->path + 9, "0123456789")]) {
        if (!live)
            finish("rejected-pty-path", 1);
        return;
    }
    struct stat st;
    if (lstat(e->path, &st)) {
        if (errno == ENOENT) {
            d.connected_status = 0;
            if (!live)
                finish("probe-path-gone", 1);
        } else if (!live)
            finish("pty-stat", 1);
        return;
    }
    if (st.st_uid != geteuid() || !S_ISCHR(st.st_mode) || major(st.st_rdev) < 136 ||
        major(st.st_rdev) > 143 || (d.pty = wpp_pty_open(e->path)) < 0) {
        if (!live)
            finish("pty-open", 1);
        return;
    }
    if (live) {
        d.hold_only = 1;
        d.blocked = "session-live";
        wpp_hu_init(&d.hu, NULL);
        wpp_hu_on_connect(&d.hu, observed);
        return;
    }
    d.hold_only = d.joined = 0;
    listen_dial(1);
    d.active = d.peer_data = 0;
    d.starting = 0;
    d.event_rows = d.suppressed = 0;
    d.creds_requested = d.creds_written = 0;
    if (d.wired) {
        d.blocked = "wired-session";
        note("admission_wait reason=wired-session");
        d.phase = IDLE;
    } else
        d.phase = WAIT_AP;
    strcpy(d.shim_phase, "idle");
    wpp_hu_init(&d.hu, NULL);
    wpp_hu_on_connect(&d.hu, observed);
}

static int arm_memory_ok(void)
{
    static int warned;
    long memory = available_kib();
    if (memory < ADMIT_KIB) {
        if (!warned)
            note("memory_block decision=arm free_buf_cache_kib=%ld", memory);
        warned = 1;
        d.blocked = "low-memory";
        d.retry_arm = wpp_now_ms() + QUERY_MS;
        return 0;
    }
    warned = 0;
    return 1;
}

static void arm_traced(void);
static void arm(void)
{
    int tracing = rt.rearm && !rt.armed;
    if (tracing && !rt.arm0)
        rt.arm0 = wpp_now_ms();
    rt.calls += tracing;
    arm_traced();
    if (tracing && d.blocked)
        snprintf(rt.blocked, sizeof rt.blocked, "%s", d.blocked);
}
static void arm_traced(void)
{
    struct receiver s;
    if (d.recovery || d.retiring) {
        d.blocked = d.recovery ? "startup-recovery" : "previous-arm-pending";
        return;
    }
    int available = !shim_state(&s);
    if (available && generation_ended(&s))
        return;
    const char *blocked = available ? shim_blocked(&s) : "shim-unavailable";
    if (blocked) {
        if (available && !strcmp(s.pin, "failed"))
            stop_offers("pin-failed");
        else if ((!d.blocked || strcmp(blocked, d.blocked)) && wpp_now_ms() >= d.next_lapse)
            note("admission_wait reason=%s pin=%s gen=%s", blocked,
                 available ? s.pin : "-", available ? s.gen : "-");
        snprintf(d.wait_reason, sizeof d.wait_reason, "%s", blocked);
        d.blocked = d.wait_reason;
        if (!strcmp(blocked, "wired-session"))
            d.phase = IDLE;
        return;
    }
    /* Avoid a live-status shell under pressure and recheck after its IPC wait. */
    if (!arm_memory_ok())
        return;
    if (!listen_confirmed(s.gen)) {
        if (!d.blocked)
            note("admission_wait reason=boot-listen listen_boot=0");
        d.blocked = "boot-listen";
        return;
    }
    d.ap_generation = 0;
    int age = ap_ready_proof(d.ready, d.ip, d.mac, &d.freq, &d.ap_generation, AP_DEFAULT_MHZ, AP_FACTS_FRESH_MS);
    if (age < 0)
        rt.ap0 = wpp_now_ms();
    if (age < 0 && ap_status(d.ip, d.mac, &d.freq, AP_STATUS_DIAL_MS, AP_DEFAULT_MHZ)) {
        rt.ap1 = wpp_now_ms();
        defer_admission("ap-facts");
        return;
    }
    if (age < 0)
        rt.ap1 = wpp_now_ms();
    d.ap_facts_at = wpp_now_ms() - (age < 0 ? 0 : age);
    d.blocked = NULL;
    if (!arm_memory_ok())
        return;
    if (age >= 0 || wpp_now_ms() >= d.next_lapse)
        note("ap_ready ip=%s bssid=%s frequency=%u dhcp=up source=%s proof_age_ms=%d",
             d.ip, d.mac, d.freq, age < 0 ? "status" : "worker", age);
    if (stopping || shim_state(&s) || generation_ended(&s) || shim_blocked(&s) ||
        !listen_confirmed(s.gen))
        return;
    char cmd[100];
    snprintf(cmd, sizeof cmd, "arm bca:%u %s %u\n", d.device, d.ip, RECEIVER_PORT);
    if (shim_command(cmd)) {
        defer_admission("shim-unavailable");
        return;
    }
    d.offer_device = d.device;
    d.owned = d.pending = 1;
    snprintf(d.serial, sizeof d.serial, "WAA-BCA%u", d.device);
    strcpy(d.shim_gen, s.gen);
    d.cmd_seq = s.cmd_seq;
    d.ended = s.ended;
    d.arm_until = wpp_now_ms() + 8000;
    if (rt.rearm && !rt.armed)
        rt.armed = wpp_now_ms();
    d.phase = WAIT_ARM;
    if (wpp_now_ms() >= d.next_lapse)
        note("arm_pending device=%u listen_boot=1", d.device);
}

/* Profile 1 is the stock LEVEL2 Handsfree service. Check the original
   offer's handle, even when another RFCOMM channel now occupies the PTY. */
static const char *handsfree_status(const dbus_int32_t fields[4])
{
    if (fields[0] != 1 || fields[1] != 3 || fields[2] <= 0 || fields[3] != 100)
        return "not-connected";
    return (unsigned)fields[2] == d.offer_device ? "qualified" : "other-handle";
}

/* An event may bring the next check forward to its earliest eligible time: the stock start (btstart) with a
   Handsfree answer that qualified or none yet (the check asks), or Handsfree qualifying after the start.
   There is no grace after CONNECTED for the phone's own pairing request: a bonded phone at GAL >= 1.6 skips it,
   and a request the phone does send is answered by the BLM itself (an already-paired phone's request) in any
   mode, its result changes nothing once activated (blm L3 "d late"), and one seen first owns the answer
   (pairreq). A zero due time means the stock exchange owns the answer or we already sent. */
static void activation_edge(int64_t earliest)
{
    if (!d.fallback_due || !d.btstart_seen || (strcmp(d.handsfree, "qualified") && strcmp(d.handsfree, "unchecked")))
        return;
    /* Signal spacing would miss the cutoff. Keep one last query available. */
    if (earliest >= d.activation_due && !d.cutoff_query_used) {
        d.cutoff_query_used = 1;
        earliest = d.connected_at;
    }
    if (earliest < d.fallback_due)
        d.fallback_due = earliest;
}

void activation_handsfree_signal(const dbus_int32_t fields[4])
{
    if (!d.activation_due)
        return;
    const char *status = handsfree_status(fields);
    if (strcmp(d.handsfree, status)) {
        d.handsfree = status;
        activation_edge(d.signal_query_after);
    }
}

/* Mazda's own Android Auto policy (bca_disconnectProfileForAndroidAuto, run by the stock only when the
   phone's AA pairing request comes, about 121 s into a wireless session): phone book (4) and messages (6)
   of the AA phone are off while AA runs; at AA end the stock connects them again (MAP while HFP is up,
   PBAP through PBA's auto download). Called for a 4/6 row with status 3 (connected), and for music (2)
   only by the idle rule below. Hands-free (1) and AA Wireless (16) are never touched. */
int bca_aa_drop(unsigned service, unsigned device)
{
    if (!d.connected_at || !bus || !*owner || device != d.offer_device)
        return 0;
    DBusMessage *m = dbus_message_new_method_call(owner, "/com/jci/bca", "com.jci.bca", "DisconnectRequest");
    dbus_uint32_t s = service, dev = device;
    int sent = 0;
    if (m) {
        dbus_message_set_no_reply(m, TRUE);
        sent = dbus_message_append_args(m, DBUS_TYPE_UINT32, &s, DBUS_TYPE_UINT32, &dev, DBUS_TYPE_INVALID) &&
               dbus_connection_send(bus, m, NULL);
        dbus_message_unref(m);
    }
    note("bca_drop service=%u device=%u sent=%d", service, device, sent);
    return sent;
}

/* Music (2) of the AA phone goes early only while the phone's player is quiet (mazda-bt/AIDLE-PLAN.md): the
   stock drops it at the phone's AA pairing request (~121 s), and a drop while music plays or has just paused
   (the phone keeps A2DP open about 3 s) stops the player. Within 100 s of the connection (or of the activation
   if it was already connected then), before any player status 2 or AA music (the preload's AAC Start or rising
   media bytes) since that connection: the player status received since this connection is not 2 and 10 s have
   passed since it last changed and since the connection. A music connection made later in the session (after the car powers
   off and on while AA stays connected) opens its own window and baselines. Once per connection; no retry, the
   stock's own drop stays. Off with WAA_A2DP_IDLE=0. */
enum { A2DP_QUIET_MS = 10000, A2DP_WINDOW_MS = 100000, A2DP_RESULT_MS = 3000 };
static struct {
    unsigned ps, dev; /* ps: player status since this connection, 0 none */
    int up, tried, closed, played;
    int64_t ps_at, up_at, win_at, sent_at;
    long long aac, bytes; /* the preload's start_ms and media bytes at the activation or this connection */
} ai;

static void a2dp_aac_mark(void)
{
    ai.aac = ai.bytes = 0;
    if (!ai.closed)
        stream_aac_progress(&ai.aac, &ai.bytes);
}

static void a2dp_close(const char *why, int64_t now)
{
    ai.closed = 1;
    if (ai.up && ai.dev == d.offer_device && !ai.tried)
        note("a2dp_idle decision=keep why=%s at_ms=%lld", why, (long long)(now - d.connected_at));
}

static int64_t a2dp_due(void)
{
    int64_t due = ai.sent_at ? ai.sent_at + A2DP_RESULT_MS : 0;
    if (d.connected_at && !ai.closed && ai.played)
        return d.connected_at;
    if (!d.connected_at || ai.closed || !ai.up || ai.dev != d.offer_device)
        return due;
    int64_t end = ai.win_at + A2DP_WINDOW_MS;
    int64_t t = ai.ps && ai.ps != 2 && !ai.tried ? (ai.ps_at > ai.up_at ? ai.ps_at : ai.up_at) + A2DP_QUIET_MS : end;
    t = t < end ? t : end;
    return due && due < t ? due : t;
}

static void a2dp_check(int64_t now)
{
    if (ai.sent_at && now >= ai.sent_at + A2DP_RESULT_MS) {
        if (d.connected_at && ai.up && ai.tried)
            note("a2dp_idle result=no-change");
        ai.sent_at = 0;
    }
    if (!d.connected_at || ai.closed)
        return;
    if (ai.played || now >= ai.win_at + A2DP_WINDOW_MS) {
        a2dp_close(ai.played ? "played" : ai.ps ? "window" : "no-status", now);
        return;
    }
    int64_t quiet = now - (ai.ps_at > ai.up_at ? ai.ps_at : ai.up_at);
    if (!ai.up || ai.dev != d.offer_device || ai.tried || !ai.ps || ai.ps == 2 || quiet < A2DP_QUIET_MS)
        return;
    long long start, bytes;
    stream_aac_progress(&start, &bytes);
    if (start > ai.aac || bytes > ai.bytes) { /* a new AAC Start or media still flowing since this connection */
        a2dp_close("aa-media", now);
        return;
    }
    ai.tried = 1;
    ai.sent_at = bca_aa_drop(2, ai.dev) ? now : 0; /* before the decision row: a flash write can stall */
    note("a2dp_idle decision=drop at_ms=%lld quiet_ms=%lld", (long long)(now - d.connected_at), (long long)quiet);
    ai.closed = 1;
}

void a2dp_row(unsigned status, unsigned device)
{
    int64_t now = wpp_now_ms();
    int newconn = status == 3 && !(ai.up && ai.dev == device);
    if (newconn) {
        ai.up_at = now;
        ai.tried = ai.played = 0;
        ai.closed = !strcmp(setting("WAA_A2DP_IDLE", "1"), "0");
        if (d.connected_at) { /* a new connection in a live session: its own window and AA-music baseline */
            ai.win_at = now;
            a2dp_aac_mark();
        }
    }
    if (status != 3 || newconn)
        ai.ps = 0; /* a disconnect brings no player status: the last one is not the next connection's */
    ai.up = status == 3;
    ai.dev = device;
    a2dp_check(now);
}

void a2dp_player(unsigned status)
{
    int64_t now = wpp_now_ms();
    if (!ai.up || status == ai.ps)
        return;
    ai.ps = status;
    ai.ps_at = now;
    ai.played |= status == 2 && d.connected_at && ai.dev == d.offer_device;
    note("btmusic player=%u", status);
    a2dp_check(now);
}

static const char *handsfree_peer(dbus_int32_t fields[4])
{
    if (!bus || !*owner)
        return "query-failed";
    DBusMessage *m = dbus_message_new_method_call(owner, "/com/jci/bca", "com.jci.bca",
                                                  "QueryConnectStatus");
    dbus_uint32_t profile = 1;
    if (!m)
        return "query-failed";
    if (!dbus_message_append_args(m, DBUS_TYPE_UINT32, &profile, DBUS_TYPE_INVALID)) {
        dbus_message_unref(m);
        return "query-failed";
    }
    DBusMessage *r = bus_call(bus, m);
    const char *reason = "query-failed";
    if (r && dbus_message_has_sender(r, owner) && dbus_message_has_signature(r, "(iiii(ay))")) {
        DBusMessageIter top, it;
        dbus_message_iter_init(r, &top);
        dbus_message_iter_recurse(&top, &it);
        for (unsigned i = 0; i < 4; i++) {
            dbus_message_iter_get_basic(&it, &fields[i]);
            dbus_message_iter_next(&it);
        }
        reason = handsfree_status(fields);
    }
    if (r)
        dbus_message_unref(r);
    return reason;
}

static void observe_activation(const struct receiver *s)
{
    int64_t now = wpp_now_ms();
    if (!d.connected_at) {
        d.connected_at = now;
        bca_aa_drop_connected(); /* bus.c: 4/6 already connected when AA started */
        ai.played = ai.up && ai.ps == 2 && ai.dev == d.offer_device;
        ai.closed = !strcmp(setting("WAA_A2DP_IDLE", "1"), "0");
        ai.win_at = now;
        a2dp_aac_mark(); /* decided on the loop's timer, after queued signals */
        if (!d.starting)
            stream_accepted(); /* H2: the accept first seen here (no "starting" state was observed) */
        stream_connected(); /* G2: a CONNECTED wireless session clears the saved misses now, not at its end */
        video_session_begin(); /* video.c: the record before this session, for vwin.c */
        d.btstart_seen = 0;
        d.cutoff_query_used = 0;
        d.handsfree = "unchecked";
        d.signal_query_after = now;
        d.fallback_due = now + 2000; /* the first check without the stock start: skipped=btstart, then each second */
        d.activation_due = now + 15000;
        note("tcp_accepted source=active starting_to_active_ms=%lld",
             d.starting ? (long long)(now - d.starting) : -1LL);
        swin_accept(now, 0); /* swin.c: the session-start window, unless the accept opened it */
    }
    if (s->activated == 1 || s->activated < 0) {
        if (s->activated == 1) {
            /* H8: the window in force (read once here, from the preload's tmpfs
             * state) is the missing explanation for a stutter in this session. */
            char vbuf[128], vwin[24] = "-";
            char vpath[256];
            snprintf(vpath, sizeof vpath, "%s/vwin", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
            if (read_text(vpath, vbuf, sizeof vbuf) > 0) {
                /* C13: "window=<n>" prints as vwin=<n>; the other states (mismatch, error ...) as they are */
                const char *v = strncmp(vbuf, "window=", 7) ? vbuf : vbuf + 7;
                size_t k = strcspn(v, " \n");
                if (k && k < sizeof vwin) { memcpy(vwin, v, k); vwin[k] = 0; }
            }
            /* the ping and receive timeouts (waa/aacfix/ping.c) the same way: "timeout=<ms> recv=<ms>" prints as
             * ping=<ms>/<ms>, the other states as their first word and their recv= value */
            char ping[32] = "-";
            snprintf(vpath, sizeof vpath, "%s/ping", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
            if (read_text(vpath, vbuf, sizeof vbuf) > 0) {
                const char *v = strncmp(vbuf, "timeout=", 8) ? vbuf : vbuf + 8, *r = strstr(vbuf, " recv=");
                int k = (int)strcspn(v, " \n"), kr = r ? (int)strcspn(r += 6, " \n") : 0;
                if (k && k + 1 + kr < (int)sizeof ping)
                    snprintf(ping, sizeof ping, "%.*s%s%.*s", k, v, r ? "/" : "", kr, r ? r : "");
            }
            note("projection_activated connected_ms=%lld vwin=%s ping=%s", (long long)(now - d.connected_at), vwin,
                 ping);
        }
        d.active = 1;
        btsniff_session_start(now);
        tune_session_start(); /* tune.c: thin-stream TCP for this session */
        d.fallback_due = d.activation_due = 0;
        resource_sample("wireless", SAMPLE_ACTIVE);
        next_snapshot = d.next_wireless = now + SAMPLE_MS;
        d.next_early = now + 20000; /* H2: one early sample on this timer, not on a stock thread */
        if (d.record.failures) {
            d.record.failures = 0;
            strcpy(d.record.reason, "active");
            persist();
        }
        return;
    }
    /* The stock libdbus 1.6.4 reply race can hold the BLM about 25 s before its StartBtConnection; a wired
       session just starts late then. Without the stock start yet, the cutoff moves once to CONNECTED + 30 s.
       Only a start this daemon saw before the cutoff counts: one that came while a Handsfree query blocked
       across the cutoff (btstart=1 in s, btstart_seen still 0) also moves it, else that session would end. */
    if (now >= d.activation_due && !d.btstart_seen && d.activation_due < d.connected_at + 30000) {
        d.activation_due = d.connected_at + 30000;
        note("activation_extend reason=no-btstart connected_ms=%lld", (long long)(now - d.connected_at));
    }
    if (now >= d.activation_due) {
        note("activation_timeout btstart=%d handsfree=%s pairreq=%d", s->btstart, d.handsfree, s->pairreq);
        fail_handoff("activation-timeout");
        return;
    }
    if (s->btstart == 1 && !d.btstart_seen) {
        d.btstart_seen = 1;
        activation_edge(d.connected_at); /* at once: the owned start is what the result answers */
    }
    if (!d.fallback_due)
        return;
    if (s->pairreq != 0 || s->wired || s->teardown) {
        d.fallback_due = 0;
        return;
    }
    if (now < d.fallback_due)
        return;
    dbus_int32_t fields[4] = {-1, -1, -1, -1};
    d.signal_query_after = now + HANDSFREE_SIGNAL_MS;
    d.handsfree = handsfree_peer(fields);
    bca_handsfree_row(fields, 1, 0);
    /* Even a failed or slow query can overlap a new receiver or a normal
       pairing exchange. Only the observed attempt may authorize a send. */
    struct receiver latest;
    now = wpp_now_ms();
    d.fallback_due = now + 1000;
    if (shim_state(&latest))
        return;
    /* A start this reread shows before the cutoff counts as seen: the next look may come only after it */
    if (latest.btstart == 1 && now < d.activation_due && !strcmp(latest.gen, s->gen) &&
        !strcmp(latest.serial, s->serial))
        d.btstart_seen = 1;
    if (strcmp(latest.gen, s->gen) || strcmp(latest.serial, s->serial) ||
        latest.ended != s->ended || strcmp(latest.state, "active") || latest.pairreq != 0 ||
        latest.activated != 0 || latest.wired || latest.teardown || latest.retired ||
        latest.overflow || latest.stalled || strcmp(latest.pin, "ok") || stopping ||
        wpp_now_ms() >= d.activation_due)
        return;
    const char *skipped = strcmp(d.handsfree, "qualified") ? d.handsfree : latest.btstart != 1 ? "btstart" : NULL;
    if (skipped) {
        note("activation_fallback skipped=%s connected_ms=%lld service=%d state=%d device=%d result=%d btstart=%d handsfree=%s",
             skipped, (long long)(now - d.connected_at),
             fields[0], fields[1], fields[2], fields[3], latest.btstart, d.handsfree);
        return;
    }
    d.fallback_due = 0;
    DBusMessage *m = dbus_message_new_method_call("com.jci.aapa", "/com/jci/aapa", "com.jci.aapa",
                                                  "BTPairingResult");
    dbus_bool_t paired = TRUE;
    int sent = 0;
    int64_t sent_at = wpp_now_ms(); /* before the send: the shim may activate before we are back */
    if (m) {
        dbus_message_set_auto_start(m, FALSE);
        dbus_message_set_no_reply(m, TRUE);
        sent = dbus_message_append_args(m, DBUS_TYPE_BOOLEAN, &paired, DBUS_TYPE_INVALID) &&
               dbus_connection_send(bus, m, NULL);
        dbus_message_unref(m);
        dbus_connection_read_write(bus, 0);
    }
    note_at(sent_at, "activation_fallback sent=%d connected_ms=%lld service=%d state=%d device=%d result=%d",
            sent, (long long)(sent_at - d.connected_at), fields[0], fields[1], fields[2], fields[3]);
}

static void receiver_tick(void)
{
    struct receiver s;
    if (shim_state(&s)) {
        if (shim_control_gone())
            release_generation("fifo-loss", d.shim_gen);
        else
            finish("shim-state-unavailable", 1);
        return;
    }
    if (generation_ended(&s))
        return;
    if (s.overflow) {
        d.owned = 0; /* the shim ends the attempt itself */
        finish("hold-overflow", 0);
        d.blocked = "hold-overflow";
        return;
    }
    if (d.phase == WAIT_ARM) {
        if (s.cmd_seq == d.cmd_seq) {
            if (wpp_now_ms() >= d.arm_until)
                defer_admission("arm-timeout");
            return;
        }
        if (d.pending)
            d.arm_ack_ms = wpp_now_ms();
        d.pending = 0;
        if (!strcmp(s.pin, "failed"))
            stop_offers("pin-failed");
        if (s.cmd_seq != d.cmd_seq + 1 || strcmp(s.reply, "arm-ok")) {
            if (s.cmd_seq == d.cmd_seq + 1 && !strncmp(s.reply, "arm-refused:", 12))
                d.owned = 0;
            if (d.record.stopped || !strcmp(s.reply, "arm-refused:wired-session") ||
                !strcmp(s.reply, "arm-refused:usb-attach")) {
                snprintf(d.wait_reason, sizeof d.wait_reason, "%s", s.reply);
                d.blocked = d.wait_reason;
                finish(d.record.stopped ? "quiesce" : s.reply, !d.record.stopped);
            } else
                defer_admission(s.reply);
            return;
        }

        if (wpp_now_ms() > d.arm_until) {
            defer_admission("arm-timeout");
            return;
        }

        const uint8_t *out;
        if (wpp_hu_out_peek(&d.hu, &out))
            return; /* Drain the held peer's reply before framing the offer. */
        d.phase = WRITE_START;
    }
    if (strcmp(s.state, d.shim_phase)) {
        note("shim=%s ended=%lu detail=%s", s.state, s.ended, s.detail);
        strcpy(d.shim_phase, s.state);
        if (!strcmp(s.state, "starting")) {
            d.starting = wpp_now_ms();
            note("tcp_accepted source=starting");
            swin_accept(d.starting, 1); /* swin.c: the session-start window from the phone's accept */
            stream_accepted(); /* H2: the Setup follower of this offer starts again at the accept */
        }
    }
    if (s.ended != d.ended || !strcmp(s.state, "idle")) {
        d.owned = !terminal(&s) && !strcmp(s.serial, d.serial);
        char who[80] = ""; /* resources.c: the time since the phone's last data and the connection's state */
        if (d.active)
            link_end_fields(who, sizeof who);
        note("shim_ended reason=%s detail=%s%s", s.last_end, s.detail, who);
        if (!d.active && strcmp(s.last_end, "usb-aa-attach"))
            fail_handoff(s.last_end);
        else {
            /* A dial held while this session was live (session-live) is the phone coming back:
               offer it now that the receiver has dropped the session (upload xSJc boot 92). */
            int replacement = held_replacement() && !strcmp(s.last_end, "disconnected");
            finish(s.last_end, 0);
            if (replacement)
                rearm_replacement();
        }
    } else if (strcmp(s.serial, d.serial)) {
        d.owned = 0;
        finish("shim-identity-changed", 1);
    } else if (d.phase == OFFERED && !strcmp(s.state, "active") && !d.active) {
        observe_activation(&s);
    }
}

/* A slow or flow-controlled relay can leave the receiver armed for a while.
   Recheck live facts and start the handshake only when the PTY accepts output. */
static int prepare_start(void)
{
    struct pollfd pty = {d.pty, POLLOUT, 0};
    if (poll(&pty, 1, 0) != 1 || !(pty.revents & POLLOUT))
        return 0;
    struct receiver s;
    const uint8_t *out;
    /* The AP can go away during the shim's synchronous listener setup: read its facts again unless the arm's
       own reading is younger than AP_FACTS_FRESH_MS (a local arm). */
    char ip[16], mac[18];
    unsigned freq;
    int recheck = wpp_now_ms() - d.ap_facts_at > AP_FACTS_FRESH_MS;
    if (!recheck && d.ap_generation) {
        unsigned long long generation;
        recheck = ap_ready_proof(d.ready, ip, mac, &freq, &generation, AP_DEFAULT_MHZ, AP_FACTS_FRESH_MS) < 0 ||
                  strcmp(ip, d.ip) || strcmp(mac, d.mac) || freq != d.freq;
    }
    if ((d.ap_generation && !ap_ready_same(d.ready, d.ap_generation)) ||
        (recheck && (ap_status(ip, mac, &freq, AP_STATUS_DIAL_MS, AP_DEFAULT_MHZ) || strcmp(ip, d.ip) || strcmp(mac, d.mac) ||
                     freq != d.freq)) ||
        access(d.ready, F_OK)) {
        defer_admission("ap-lost-before-offer");
        return 0;
    }
    int state_ok = !shim_state(&s);
    if (state_ok && generation_ended(&s))
        return 0;
    if (shim_control_gone()) {
        release_generation("fifo-loss", d.shim_gen);
        return 0;
    }
    if (!state_ok || s.overflow || s.cmd_seq != d.cmd_seq + 1 ||
        strcmp(s.reply, "arm-ok") || strcmp(s.state, "armed") || strcmp(s.serial, d.serial) ||
        s.wired || s.teardown || strcmp(s.pin, "ok") || strcmp(s.cleanup, "confirmed") ||
        s.ended != d.ended) {
        defer_admission("arm-ack-mismatch");
        return 0;
    }
    if (!bds_same(&d.record)) {
        stop_offers("bds-restarted");
        finish("bds-restarted", 0);
        return 0;
    }
    if (stopping)
        return 0;
    struct wpp_ap ap = {d.ssid, d.key, d.mac, d.ip, RECEIVER_PORT, (uint16_t)d.freq};
    if (wpp_hu_set_ap(&d.hu, &ap, wpp_now_ms())) {
        finish("invalid-ap", 1);
        return 0;
    }

    size_t n = wpp_hu_out_peek(&d.hu, &out);
    if (n < WPP_HDR_LEN || out[2] || out[3] != WPP_START_REQUEST) {
        finish("missing-start", 1);
        return 0;
    }
    d.start_left = WPP_HDR_LEN + ((size_t)out[0] << 8) + out[1];
    memcpy(d.prior_rx, d.hu.cnt.rx, sizeof d.prior_rx);
    return 1;
}

/* The poll return can see the marker before the worker check. Record that
   observation on the existing read, before arm() can enter ap_status(). */
static int ap_marker_ready(void)
{
    if (access(d.ready, F_OK))
        return 0;
    if (!d.ready_ms) {
        d.pending_ready_ms = d.ready_ms = wpp_now_ms();
        if (!note_checkpoint("ap_checkpoint ap_ready_ms=%lld dial=%u", (long long)d.ready_ms, d.dial_id))
            note("ap_checkpoint_failed errno=%d", errno);
        /* The row's end edge runs here, at the first ready observation, and
           only its journal append waits for the publication point. */
        place_chain_sample();
    }
    return 1;
}

/* The PTY still owes the phone a hold before any offer starts. */
static int hold_open(void)
{
    return d.pty >= 0 && (d.phase <= WRITE_START || d.hold_only) && !d.hu.ap_ready && !d.held &&
           !d.start_started;
}

static void write_hold(void)
{
    const uint8_t *out;
    if (!d.writing_hold) {
        wpp_hu_hold(&d.hu, wpp_now_ms());
        d.writing_hold = 1;
    }
    size_t len = wpp_hu_out_peek(&d.hu, &out);
    ssize_t n = write(d.pty, out, len);
    if (n > 0) {
        wpp_hu_out_consume(&d.hu, (size_t)n);
        if ((size_t)n == len) {
            d.held = wpp_now_ms();
            d.writing_hold = 0;
            note("hold_write_ms=%lld since_seen_ms=%lld source=%s reason=%s",
                 (long long)d.held, (long long)(d.held - d.seen),
                 d.from_signal ? "signal" : "query",
                 d.record.stopped ? "offers-stopped" : d.recovery ? "startup-recovery" :
                 d.blocked ? d.blocked :
                 !ap_marker_ready() ? "ap-starting" : "admission-pending");
        }
    } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
        hangup();
    }
}

/* Offer output is accounted at a frame boundary. The generic PTY pump
   discards its queue on HUP, so an empty queue cannot prove delivery. */
static enum wpp_pty_status offer_io(int revents)
{
    if (revents & (POLLIN | POLLHUP | POLLERR)) {
        uint8_t buf[WPP_MAX_FRAME];
        ssize_t n = read(d.pty, buf, sizeof buf);
        if (n > 0) {
            d.peer_data = 1;
            wpp_hu_on_bytes(&d.hu, buf, (size_t)n, wpp_now_ms());
        } else if (!n || errno == EIO)
            return WPP_PTY_CLOSED;
        else if (errno != EINTR && errno != EAGAIN)
            return WPP_PTY_ERROR;
    }
    wpp_hu_on_tick(&d.hu, wpp_now_ms());
    if (d.hu.cnt.rx[WPP_INFO_REQUEST] > d.creds_requested) {
        d.creds_requested = d.hu.cnt.rx[WPP_INFO_REQUEST];
        note("credential_request n=%u since_offer_ms=%lld", d.creds_requested,
             (long long)(wpp_now_ms() - d.offered_at));
    }
    const uint8_t *out;
    if (!wpp_hu_out_peek(&d.hu, &out) || wpp_hu_failed(&d.hu))
        return WPP_PTY_OK;
    if (!d.frame_left) {
        d.frame_left = WPP_HDR_LEN + ((size_t)out[0] << 8) + out[1];
        d.writing_credentials = !out[2] && out[3] == WPP_INFO_RESPONSE;
    }
    int64_t sent_at = wpp_now_ms(); /* the credentials leave with this write: the row's time (note_at) */
    ssize_t n = write(d.pty, out, d.frame_left);
    if (n > 0) {
        d.frame_left -= (size_t)n;
        wpp_hu_out_consume(&d.hu, (size_t)n);
        if (!d.frame_left && d.writing_credentials) {
            if (!d.creds_written && !d.joined)
                d.no_accept_until = d.offered_at + CREDENTIAL_ACCEPT_MS;
            note_at(sent_at, "credential_written n=%u since_offer_ms=%lld", ++d.creds_written,
                    (long long)(sent_at - d.offered_at));
        }
    } else if (n < 0 && errno != EINTR && errno != EAGAIN)
        return errno == EIO ? WPP_PTY_CLOSED : WPP_PTY_ERROR;
    return WPP_PTY_OK;
}

/* A hold-only PTY has no AP facts. Count its input without queuing replies. */
static void drain_redial(int revents)
{
    if (revents & (POLLIN | POLLHUP | POLLERR)) {
        uint8_t buf[WPP_MAX_FRAME];
        ssize_t n = read(d.pty, buf, sizeof buf);
        if (n <= 0) {
            if (!n || (errno != EINTR && errno != EAGAIN))
                hangup();
            return;
        }
        d.pre_bytes += (unsigned long long)n;
        for (size_t pos = 0; pos < (size_t)n;) {
            struct wpp_frame frame;
            size_t used;
            int rc = wpp_framer_feed(&d.hu.framer, buf + pos, (size_t)n - pos, &used, &frame);
            if (rc != WPP_FEED_FRAME)
                break;
            d.hu.cnt.rx[frame.type < WPP_TYPE_COUNT ? frame.type : 0]++;
            pos += used;
        }
    }
}

static void session_tick(int revents, int check_shim)
{
    int64_t now = wpp_now_ms();
    if (d.retiring && check_shim)
        retire_offer();
    if (d.shim_exit)
        return;
    if (d.phase != OFFERED && (revents & (POLLHUP | POLLERR))) {
        hangup();
        return;
    }
    if (d.pty < 0 && d.phase != OFFERED)
        return;
    if (d.hold_only && d.pty >= 0 && !d.held && now >= d.first_deadline) {
        note("redial_hold_timeout since_seen_ms=%lld", (long long)(now - d.seen));
        hangup();
        d.writing_hold = 0;
        d.connected_status = 1; /* Ignore repeats until BCA reports a disconnect. */
    }
    if (hold_open() &&
        (d.writing_hold || d.record.stopped || d.recovery || d.phase == IDLE || d.blocked ||
         !ap_marker_ready() || now - d.seen >= HOLD_AFTER_MS)) {
        write_hold();
        if (d.writing_hold && d.phase >= WAIT_ARM && d.phase != OFFERED && check_shim)
            receiver_tick();
        if ((d.pty < 0 || d.writing_hold) && d.phase != OFFERED)
            return;
    }
    if (d.record.stopped && d.phase != IDLE)
        finish("quiesce", 0);
    if (d.held && (d.phase == WAIT_AP || d.phase == WAIT_ARM) &&
        (revents & (POLLIN | POLLOUT))) {
        enum wpp_pty_status rc = wpp_pty_step(d.pty, &d.hu, 0);
        if (rc != WPP_PTY_OK || wpp_hu_failed(&d.hu)) {
            hangup();
            return;
        }
        /* Pre-offer statuses do not terminate a subsequent cold handshake. */
        struct wpp_hu_event event;
        while (wpp_hu_poll_event(&d.hu, &event)) {}
    }
    if (d.phase == WAIT_AP && !d.ap_released && ap_marker_ready() && now >= d.retry_arm)
        arm();
    /* F1 (uploads xSJc boot 92, ws68 boot 95): the phone dialled again while its old session is live and that
       session's TCP is dead (no data, no ACK, an RTO running). End it now instead of waiting about 10 s for
       the receiver's ping timeout, then offer the held dial. A Bluetooth close alone is not enough. */
    if (held_replacement() && d.active) {
        long long dead = receiver_dead_ms();
        if (dead >= REDIAL_DEAD_MS) {
            note("redial_teardown dead_ms=%lld", dead);
            d.end_resume = 1;
            finish("phone-redialled", 0); /* retire_offer sends the end here or never */
            d.end_resume = 0;
            rearm_replacement();
            return;
        }
    }
    if (d.phase >= WAIT_ARM && (check_shim || (d.fallback_due && now >= d.fallback_due) ||
                                (d.activation_due && now >= d.activation_due)))
        receiver_tick();
    if (d.shim_exit)
        return;
    if (d.phase < WRITE_START) {
        if (d.phase == IDLE && d.hold_only && d.pty >= 0) {
            drain_redial(revents);
            return;
        }
        /* Silent until admitted. Keep the PTY drained even after a wired/user exit. */
        char buf[4096];
        if ((d.phase == IDLE || !d.held) && (revents & POLLIN)) {
            ssize_t n = read(d.pty, buf, sizeof buf);
            if (n > 0)
                d.pre_bytes += (unsigned long long)n;
            if (!n || (n < 0 && errno != EAGAIN && errno != EINTR))
                hangup();
        }
        return;
    }
    if (d.phase == WRITE_START) {
        if (!d.hu.ap_ready && !prepare_start())
            return;
        /* A queued InfoResponse can follow the StartRequest. Timestamp just the offer. */
        const uint8_t *out;
        size_t len = wpp_hu_out_peek(&d.hu, &out);
        if (len > d.start_left)
            len = d.start_left;
        if (!d.held && wpp_now_ms() >= d.first_deadline) {
            finish("first-frame-timeout", 1);
            return;
        }
        ssize_t n = write(d.pty, out, len);
        if (n > 0) {
            int64_t written = wpp_now_ms();
            d.start_left -= (size_t)n;
            d.start_started = 1;
            wpp_hu_out_consume(&d.hu, (size_t)n);
            if (!d.start_left) {
                note("first_frame_ms=%lld pty_write_ms=%lld bca_observed_ms=%lld source=%s arm_ack_ms=%lld",
                     (long long)((d.held ? d.held : written) - d.seen),
                     (long long)written, (long long)d.seen,
                     d.from_signal ? "signal" : "query", (long long)d.arm_ack_ms);
                /* Queue-only callers time from enqueue. Here the PTY supplies
                   a later, observable handshake boundary under backpressure. */
                d.hu.start_ms = d.offered_at = written;
                d.no_accept_until = written + NO_ACCEPT_MS;
                d.offer_dial = d.dial_id;
                d.connect_status_seen = 0;
                d.offer_pre_bytes = d.pre_bytes;
                d.frame_left = 0;
                if (d.held)
                    note("offer_after_hold_ms=%lld", (long long)(written - d.held));
                if (rt.armed) {
                    char retired[24] = "-", ap0[24] = "-", ap1[24] = "-";
                    if (rt.retired)
                        snprintf(retired, sizeof retired, "%lld", (long long)rt.retired);
                    if (rt.ap0)
                        snprintf(ap0, sizeof ap0, "%lld", (long long)rt.ap0);
                    if (rt.ap1)
                        snprintf(ap1, sizeof ap1, "%lld", (long long)rt.ap1);
                    note_at(written, "rearm_steps reason=%s fin=%lld/%lld snap=%lld/%lld retired=%s rearm=%lld "
                            "arm=%lld/%u blocked=%s ap=%s/%s armed=%lld ack=%lld write=%lld",
                            rt.finish, (long long)rt.fin0, (long long)rt.fin1, (long long)rt.snap0, (long long)rt.snap1, retired, (long long)rt.rearm,
                            (long long)rt.arm0, rt.calls, rt.blocked[0] ? rt.blocked : "-", ap0, ap1, (long long)rt.armed,
                            (long long)d.arm_ack_ms, (long long)written);
                    memset(&rt, 0, sizeof rt);
                }
                if (stream_offer_start()) /* stream.c: this session's counts start here; arm the 1 s verdict poll */
                    d.next_aac = now + 1000;
                d.phase = OFFERED;
                netdiag_session(1);
                int fd = open(d.session, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
                if (fd >= 0)
                    close(fd);
            }
        } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
            hangup();
        }
    }
    if (d.phase != OFFERED)
        return;
    if (access(d.ready, F_OK)) {
        d.ap_released = 1; /* this attempt owns the fault capture; the worker check owns cleanup */
        finish("ap-lost", 1);
        return;
    }
    if (!d.starting && !d.connected_at && now >= d.no_accept_until) {
        fail_handoff("tcp-timeout");
        return;
    }
    if (d.pty < 0)
        return;
    if (d.hold_only) {
        drain_redial(revents);
        return;
    }
    struct wpp_hu_event ev;
    enum wpp_pty_status rc = offer_io(revents);
    if (rc == WPP_PTY_CLOSED)
        wpp_hu_on_disconnect(&d.hu);
    while (wpp_hu_poll_event(&d.hu, &ev)) {
        if (d.event_rows < 32 || (ev.type == WPP_EV_PHONE_STATUS && ev.value < 0)) {
            d.event_rows++;
            note("wpp=%s type=%u value=%lld present=%d", wpp_hu_event_name(ev.type), ev.msg_type,
                 (long long)ev.value, ev.has_value);
        } else if (d.suppressed < UINT_MAX)
            d.suppressed++;
        if (ev.type == WPP_EV_PHONE_STATUS && ev.msg_type == WPP_CONNECT_STATUS) {
            d.connect_status_seen = 1;
            if (ev.has_value && ev.value == 0 && !d.joined) {
                d.joined = 1;
                /* Repeated status frames cannot extend the socket deadline. */
                d.no_accept_until = now + TCP_CONNECT_MS;
            }
        }
        if (ev.type == WPP_EV_PHONE_STATUS && ev.has_value && ev.value < 0) {
            finish("phone-status", 1);
            return;
        }
        if (ev.type == WPP_EV_IDLE_TIMEOUT && !d.starting && !d.connected_at) {
            finish("phone-silent", 1);
            return;
        }
    }
    if (wpp_hu_failed(&d.hu) || rc == WPP_PTY_ERROR)
        finish("wpp-error", 1);
    else if (rc == WPP_PTY_CLOSED)
        hangup();
}

/* Watch the directory because the shim publishes by rename. A missed watch
   (including a late directory) falls back to polling and is retried. */
static void watch_shim(int *fd, int *wd)
{
    if (*fd < 0)
        *fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (*fd >= 0 && *wd < 0)
        *wd = inotify_add_watch(*fd, setting("WAA_DIR", "/tmp/waa"),
                                IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_MASK_ADD);
}

static int watch_wifi_file(int fd, const char *path, const char **name, unsigned mask)
{
    char parent[PATH_MAX];
    const char *slash = strrchr(path, '/');
    if (!slash || (size_t)(slash - path) >= sizeof parent)
        return -1;
    snprintf(parent, sizeof parent, "%.*s", (int)(slash - path), path);
    *name = slash + 1;
    return inotify_add_watch(fd, *parent ? parent : "/", mask | IN_MASK_ADD);
}

static void observe_idle_shim(int worker)
{
    struct receiver s;
    listen_address(worker && !d.ap_released);
    if (shim_state(&s))
        return;
    generation_ended(&s);
    if (d.shim_exit)
        return;
    if (d.phase != WAIT_AP || s.wired)
        listen_dial(0);
    listen_observe(&s, !d.recovery && !d.record.stopped && !stopping &&
                   !d.retiring && !d.owned && !d.fatal);
    if (s.overflow && !overflow_seen)
        snapshot("hold-overflow");
    overflow_seen = s.overflow;
    if (!strcmp(s.pin, "failed"))
        stop_offers("pin-failed");
    if (d.wired && (!s.wired || strcmp(d.wired_gen, s.gen))) {
        resource_sample("wired", SAMPLE_END);
        stream_session_end(s.aap_session > 0, s.activated > 0, "wired"); /* same judgement as a wireless session */
        d.next_reread = wpp_now_ms() + STREAM_REREAD_MS;
        d.next_aac = 0;
        d.next_early = 0;
        d.wired = 0;
    }
    if (s.wired && d.phase == WAIT_AP) {
        d.blocked = "wired-session";
        note("admission_wait reason=wired-session");
        d.phase = IDLE;
    }
    if (!d.wired && s.wired) {
        strcpy(d.wired_gen, s.gen);
        /* the session's counts start at detection, before its active row: that row's write can stall on flash,
         * and a rescue the adapter counts after the row is this session's (E2-aac-wired: rescued=0 resc_ok=71) */
        int aac_poll = stream_offer_start(); /* a wired session in a wireless-enabled aac start is judged too */
        resource_sample("wired", SAMPLE_ACTIVE);
        d.next_wired = wpp_now_ms() + SAMPLE_MS;
        d.next_early = wpp_now_ms() + 20000; /* H2: wired detection is the early sample's edge */
        if (aac_poll)
            d.next_aac = wpp_now_ms() + 1000;
        if (s.activated > 0)
            stream_setup_joined(); /* G1: found already projecting (this daemon started mid-session) */
        d.wired = d.wired_seen = 1;
    }
}

/* The new adapter's verdict must not wait for the minute sample: while a session runs in an aac start,
 * poll its state once a second. stream.c decides from a mode cached at the offer, so this reads one small
 * file and is never armed in a stock start or outside a session. It never ends the session. */
static void poll_aac_verdict(const char *session)
{
    stream_verdict_check(session);
}

/* The main poll already waits for the earliest active deadline. */
static void minute_sample(const char *transport, int64_t *next, int64_t *until)
{
    int64_t now = wpp_now_ms();
    if (now >= *next) {
        resource_sample(transport, SAMPLE_MINUTE);
        if (!strcmp(transport, "wireless"))
            radio_probe_start(); /* its rows reach flash with the next sync */
        stream_session_check(transport); /* stream.c: a broken AAC session lowers the next start's mode now,
                                          * judged for a wired session too, with its own row label */
        stream_minute_row(transport); /* Fable S4: the path evidence of a drive that never reaches its finish */
        /* H1: one sync for the whole minute, AFTER every row. Before this the
         * stream rows were written after the sync and a cut in that minute
         * lost them; their logw= is timed by log_sync into the next row. */
        if (log_sync())
            note("minute_log_sync_failed errno=%d", errno);
        *next = now + SAMPLE_MS;
    }
    if (*next < *until)
        *until = *next;
}

/* The stock log keeper (keep_oem_archives) runs in one low-priority child at
   a time, never in this loop: persistent writes here are synchronous
   (atomic_file, the minute log sync) and a flash stall on this unit lasts
   seconds, which the activation gate (+2 s, 1 s rechecks, +15 s cutoff) and
   the 180-300 ms polls cannot absorb. The child gets no added fsync: its
   copies reach flash with the daemon's own syncs or the kernel's writeback.
   A look starts on a health tick at most every KEEP_EVERY_MS when the ring
   (tmpfs) has a segment the last complete look did not see, at the next
   pass for a trigger, and once at exit. The child is bounded (KEEP_LIMIT_S),
   dies with the coordinator, and holds none of its descriptors. */
enum { KEEP_EVERY_MS = 30000, KEEP_LIMIT_S = 30 };
static pid_t keeper;
static long keep_seen = -1;
static int keep_status;

static void keep_reap(int block)
{
    int status;
    pid_t done;
    stream_selftest_reap(0); /* a self-test re-run child, never waited for in the main loop */
    if (keeper <= 0)
        return;
    while ((done = waitpid(keeper, &status, block ? 0 : WNOHANG)) < 0 && errno == EINTR) {}
    if (!done)
        return;
    keeper = 0;
    int rc = done > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : 3;
    if (rc)
        keep_seen = -1; /* the next tick looks again */
    if (rc == 2 && keep_status != 2)
        note_receipt("oem_keep_dir state=unusable");
    else if (rc == 3)
        note_receipt("oem_keep_stopped signal=%d limit_s=%d", done > 0 && WIFSIGNALED(status) ? WTERMSIG(status) : -1,
                     KEEP_LIMIT_S);
    keep_status = rc;
}

static void keep_start(const char *why, long newest)
{
    pid_t parent = getpid();
    pid_t p = fork();
    if (p < 0) {
        note("oem_keep_fork_failed errno=%d", errno);
        return;
    }
    if (!p) {
        for (int fd = 3; fd < 1024; fd++)
            close(fd);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
            _exit(1);
        if (nice(19) < 0) {}
        alarm(KEEP_LIMIT_S);
        _exit(keep_oem_archives(why, d.record.boot));
    }
    keeper = p;
    keep_seen = newest;
}

static void keep_tick(int64_t now, int health)
{
    static int64_t next;
    keep_reap(0);
    if (keeper)
        return;
    const char *why = oem_keep_requested();
    if (!why && (!health || now < next))
        return;
    next = now + KEEP_EVERY_MS;
    long newest = oem_newest();
    if (!why && (newest < 0 || newest == keep_seen))
        return;
    keep_start(why ? why : "tick", newest);
}

/* The last look before exit (a SAVE LOGS stop included): the bundle holds
   every segment up to the stop. */
static void keep_final(void)
{
    keep_reap(1);
    const char *why = oem_keep_requested();
    keep_start(why ? why : "stop", -1);
    keep_reap(1);
}

/* No daemon this boot (the launcher refused its start, start_waa.sh): the
   stock ring still drops its oldest segment about once a minute, and car
   boot 109 lost its first 900 s that way. Keep them as the keeper child
   does, a look whenever the ring has a segment the last complete look did
   not see (one directory read every 2 s, on tmpfs), until a stop marker
   (SAVE LOGS, TURN OFF, an update) or an unusable directory. No rows: no
   daemon owns daemon.log, and the save's receipt binds its bytes. */
static int oem_keep_only(void)
{
    for (int fd = 3; fd < 1024; fd++)
        close(fd); /* the launcher's locks and its startup record */
    umask(077);
    if (nice(19) < 0) {}
    receipts_muted = 1;
    char boot[64], ring[PATH_MAX], stop[PATH_MAX];
    if (read_text(setting("WAA_BOOT_ID", "/proc/sys/kernel/random/boot_id"), boot, sizeof boot) <= 0)
        return 1;
    boot[strcspn(boot, "\n")] = 0;
    snprintf(ring, sizeof ring, "%s", setting("WAA_OEM_LOG", "/var/log/running_log/log"));
    char *slash = strrchr(ring, '/');
    struct stat st;
    if (!slash || (*slash = 0, stat(ring, &st)) || !S_ISDIR(st.st_mode))
        return 0; /* no stock ring here: nothing to keep */
    if (snprintf(stop, sizeof stop, "%s/daemon.stop", setting("WAA_STATE", "/data_persist/waa")) >= (int)sizeof stop)
        return 1;
    for (long seen = -1;; sleep(2)) {
        if (!lstat(stop, &st) || errno != ENOENT)
            return 0;
        long newest = oem_newest();
        if (newest < 0 || newest == seen)
            continue;
        int rc = keep_oem_archives("tick", boot);
        if (rc == 2)
            return 2;
        seen = rc ? -1 : newest;
    }
}

/* A held dial can outlive the stock owner. Sample only on eligible health
   ticks: each one for 60 s per dial, then at most one per 30 s. */
static int stock_retry_ready(int health, int64_t now)
{
    static unsigned dial;
    static int64_t until, next_slow;
    if (!d.ap_released || strcmp(d.record.reason, "ap-stock-owner"))
        return 1;
    if (!health)
        return 0;
    if (dial != d.dial_id) {
        dial = d.dial_id;
        until = now + 60000;
        next_slow = 0;
        note("ap_retry waiting=stock-owner dial=%u window_ms=60000", dial);
    }
    if (now >= until) {
        if (now < next_slow)
            return 0;
        if (!next_slow)
            note("ap_retry window_expired dial=%u slow_ms=30000", dial);
        next_slow = now + 30000;
    }
    if (!nms_radio_idle())
        return 0;
    /* Memory or boot markers may still block admission beyond this window.
       ap.sh checks live ownership again when those prerequisites recover. */
    strcpy(d.record.reason, "ap-stock-idle");
    return 1;
}

/* Not the stock scripts' ready flags: the service manager deletes those when
   the scripts exit (see markers() in ap.sh). */
static int radio_boot_ready(void)
{
    return !access(setting("WAA_BLM_BOOT", "/tmp/blmnms_bootjdg"), F_OK);
}

static int frozen_exit(void);

static pid_t wifi_boot_work(int *reader, enum wifi_boot_action action)
{
    int fds[2];
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK))
        return -1;
    pid_t parent = getpid();
    pid_t child = fork();
    if (!child) {
        close(fds[0]);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
            _exit(1);
        _exit(wifi_boot_send(d.record.boot, fds[1], action) ? 1 : 0);
    }
    close(fds[1]);
    if (child < 0)
        close(fds[0]);
    else
        *reader = fds[0];
    return child;
}

static int run(void)
{
    int pin_fd = receiver_pin_start();
    int busfd = -1, worker_started = 0, ap_sampled = 0, bus_attempts = 0;
    int64_t next_bus = 0, next_bds = 0, next_query = 0, boot = wpp_now_ms(), ap_until = 0;
    int64_t no_dial_at = 0, no_dial_ms = 0;
    int no_dial_kept = 0;
    int last_query = INT_MIN, watch = -1, shim_watch = -1, read_bus = 1;
    int wifi_checked = 0, wifi_watched = 0, pick_watch = -1, wifi_watch = -1, wifi_finished = 0;
    const char *pick_name = NULL, *wifi_name = NULL, *blm_name = NULL;
    /* Recovery checks Wi-Fi startup and fences old AP/receiver ownership
       before the AP starts, while the parent can hold a pending dial. */
    struct receiver initial;
    stream_set_boot(d.record.boot); /* SPEC2 strikes: the boot id and the tmpfs flag seen at this start */
    stream_offer_start(); /* stream.c: the adapter's counts before this daemon's first session */
    stream_setup_joined(); /* G1: no session's offer: nothing is followed until one */
    stream_selftest_start(); /* stream.c: row for the marker, one child re-run if it is missing or stale */
    if (!shim_state(&initial)) {
        if (generation_ended(&initial))
            return ap_down();
        listen_observe(&initial, 0);
    }
    int prior_unfinished = d.record.pid && !frozen_exit();
    pid_t parent = getpid();
    int wifi_pipe[2];
    if (pipe2(wifi_pipe, O_CLOEXEC | O_NONBLOCK))
        return -1;
    d.recovery = fork();
    if (!d.recovery) {
        close(wifi_pipe[0]);
        int wifi_failed = wifi_boot_send(d.record.boot, wifi_pipe[1], WIFI_BOOT_CHECK);
        close(wifi_pipe[1]);
        struct receiver s;
        int down_failed = ap_down_needed() ? ap_down() : 0;
        int failed = 0;
        if (!shim_state(&s) && !strcmp(s.pin, "ok") &&
            ((prior_unfinished && !listen_pending(s.gen)) || strcmp(s.state, "idle"))) {
            failed = recover_shim(parent);
            if (!failed)
                note("recovered");
        }
        _exit(wifi_failed || down_failed || failed ? 1 : 0);
    }
    close(wifi_pipe[1]);
    int wifi_result = wifi_pipe[0];
    if (d.recovery < 0) {
        close(wifi_result);
        return -1;
    }
    int64_t next_memory = 0, next_wifi = 0, wifi_deadline = boot + 60000;
    int cleaning_worker = 0;
    watch_shim(&watch, &shim_watch);
    int blm_watch = -1, check_blm = 0;
    d.ready_ms = -1; /* ignore stale markers until our own worker starts */
    d.ap_released = d.record.radio != AP_INITIAL;
    /* A spent retry (an earlier daemon of this boot) waits for an eligible
       dial like any retry; it never suspends the boot (owner 2026-12-05). */
    int64_t ap_retry_at = 0;
    unsigned ap_spaced = 0;
    while (!stopping && !d.shim_exit && !d.fatal) {
        int64_t now = wpp_now_ms();
        if (d.recovery) {
            int status;
            pid_t child = waitpid(d.recovery, &status, WNOHANG);
            if (child == d.recovery) {
                d.recovery = 0;
                wifi_checked = 1;
                if (cleaning_worker)
                    ap_until = now + 500;
                if (!WIFEXITED(status) || WEXITSTATUS(status) || wifi_boot_take(&wifi_result)) {
                    note("ap_or_shim_cleanup_failed");
                    d.fatal = 1;
                    break;
                }
                /* An address notification can arrive while admission is deferred. */
                if (worker_started)
                    observe_idle_shim(worker_started);
            }
        }
        if (cleaning_worker && !d.recovery) {
            if (!ap_worker_alive())
                cleaning_worker = 0;
            else if (now >= ap_until) {
                note("ap_supervisor_still_live");
                worker_started = d.fatal = 1;
                break;
            }
        }
        if (watch >= 0 && !wifi_watched && (!wifi_checked || wifi_boot_pending())) {
            wifi_watched = 1;
            pick_watch = watch_wifi_file(watch, setting("WAA_RADIO_PICK", "/tmp/cmutune-radio"), &pick_name,
                                          IN_MOVED_TO | IN_CLOSE_WRITE);
            wifi_watch = watch_wifi_file(watch, setting("WAA_WIFI_READY", "/var/run/start_wifi_ready"), &wifi_name,
                                          IN_CREATE | IN_MOVED_TO | IN_CLOSE_WRITE);
            next_wifi = 0; /* check after watching, including an already-published row */
        } else if (wifi_watched && wifi_checked && !wifi_boot_pending()) {
            /* The selector and BLM marker normally share the /tmp watch. */
            if (pick_watch >= 0 && pick_watch != shim_watch && pick_watch != blm_watch)
                inotify_rm_watch(watch, pick_watch);
            if (wifi_watch >= 0 && wifi_watch != pick_watch && wifi_watch != shim_watch && wifi_watch != blm_watch)
                inotify_rm_watch(watch, wifi_watch);
            pick_watch = wifi_watch = -1;
            wifi_watched = 0;
        }
        if (!d.recovery && !d.record.stopped && wifi_boot_pending() &&
            (now >= next_wifi || now >= wifi_deadline)) {
            next_wifi = now + 1000;
            int available = wifi_finished || wifi_boot_available(d.record.boot);
            if (available || now >= wifi_deadline) {
                d.recovery = wifi_boot_work(&wifi_result, available ? WIFI_BOOT_READY : WIFI_BOOT_TIMEOUT);
                if (d.recovery < 0) {
                    d.recovery = 0;
                    d.fatal = 1;
                    break;
                }
            }
        }
        int health = now >= next_bds;
        fwr_begin_pass(health);
        if (health) {
            netdiag_drain();
            ap_reap_pending();
            if (stop_requested())
                break;
            next_bds = now + QUERY_MS;
            if (shim_watch < 0)
                watch_shim(&watch, &shim_watch);
            address_health();
            observe_idle_shim(worker_started);
            if (*d.shim_gen && !d.shim_exit && shim_control_gone())
                release_generation("fifo-loss", d.shim_gen);
            if (d.shim_exit)
                break;
            if (d.phase == OFFERED) {
                long memory = available_kib();
                if (memory >= 0 && memory < END_KIB) {
                    note("memory_end free_buf_cache_kib=%ld", memory);
                    finish("low-memory", 0);
                }
            }
            if (d.record.pid && !bds_latched && !bds_same(&d.record))
                stop_offers("bds-restarted");
            if (!d.record.pid && !d.record.stopped && !bds_find(&d.record) && now - boot >= 60000) {
                note("bds_config_missing");
                break;
            }
        } else if (listen_retry_due && now >= listen_retry_due) {
            observe_idle_shim(worker_started);
            if (d.shim_exit)
                break;
        }
        keep_tick(now, health);
        int start_allowed = !d.record.stopped && !d.recovery && !wifi_boot_pending() &&
                            !cleaning_worker && !worker_started && d.record.pid &&
                            (!d.ap_released || (d.phase == WAIT_AP && !d.retiring && !d.wired)) &&
                            now >= next_memory && now >= ap_retry_at && stock_retry_ready(health, now);
        if (d.record.stopped) {
            if (d.phase != IDLE)
                finish("quiesce", 0);
        } else if (start_allowed) {
            long memory = available_kib();
            if (memory < ADMIT_KIB) {
                if (!next_memory)
                    note("memory_block decision=ap free_buf_cache_kib=%ld", memory);
                next_memory = now + QUERY_MS;
            } else if (d.ap_released && !radio_boot_ready()) {
                next_memory = now + QUERY_MS;
            } else if (!bds_same(&d.record)) {
                stop_offers("bds-restarted");
            } else {
                next_memory = 0;
                if (d.ap_released) {
                    d.record.radio = AP_RETRY_USED;
                    note("ap_retry remaining=0");
                }
                persist();
                if (d.fatal)
                    break;
                d.ready_ms = 0;
                ap_sampled = d.ap_released = 0;
                worker_started = 1;
                ap_until = now + 180000;
                if (ap_start())
                    note("ap_launch_failed");
                else {
                    if (watch >= 0 && !radio_boot_ready()) {
                        blm_watch = watch_wifi_file(watch, setting("WAA_BLM_BOOT", "/tmp/blmnms_bootjdg"),
                                                    &blm_name, IN_CREATE | IN_MOVED_TO);
                        check_blm = 1; /* The marker may have appeared before we subscribed. */
                    }
                    note("ap_start bds=%ld start=%llu", d.record.pid, d.record.born);
                    ap_log_sync();
                }
            }
        }
        if (worker_started && !d.recovery) {
            int alive = (ap_log_fd() >= 0 && !health) || ap_worker_alive();
            int ready = alive && !d.record.stopped && !d.ap_released && ap_marker_ready();
            if (!alive || d.record.stopped || d.ap_released || (!ready && (d.ready_ms > 0 || now >= ap_until))) {
                place_chain_end(); /* the start's CPU placement row: the chain ended without acceptance */
                int waiting = d.phase == WAIT_AP ||
                              (d.phase >= WAIT_ARM && d.phase <= WRITE_START && !d.start_started);
                note("ap-unavailable offers=suspended");
                if (d.phase != OFFERED && !d.ap_released)
                    snapshot("ap-unavailable");
                if (d.phase != IDLE && d.phase != WAIT_AP)
                    finish("ap-lost", 1);
                d.ap_released = 1;
                if (!d.record.stopped) {
                    int yielded = !alive && !d.ready_ms && ap_preflight_owner();
                    if (d.record.radio == AP_RETRY_USED && !yielded) {
                        /* Spent: keep retrying, 30 s and then 60 s apart, so
                           the AP returns once the stock network is ready. */
                        int spacing = ap_spaced++ ? 60000 : 30000;
                        ap_retry_at = now + spacing;
                        note("ap_retry requires=eligible-dial spaced_ms=%d", spacing);
                    } else {
                        if (yielded)
                            strcpy(d.record.reason, "ap-stock-owner");
                        d.record.radio = AP_WAIT_DIAL;
                        persist();
                        note("ap_retry requires=eligible-dial remaining=1");
                    }
                    if (waiting && d.pty >= 0)
                        d.phase = WAIT_AP;
                }
                /* A dead supervisor can leave the guard holding the session
                   lock. Journal cleanup must finish before either retry or exit. */
                d.ready_ms = -1;
                worker_started = 0;
                d.recovery = fork();
                if (!d.recovery) {
                    /* Only the coordinator owns the guard's pipe reader. */
                    int reader = ap_log_fd();
                    if (reader >= 0)
                        close(reader);
                    _exit(ap_release_journal() ? 1 : 0);
                }
                if (d.recovery < 0) {
                    d.recovery = 0;
                    d.fatal = 1;
                    worker_started = 1; /* final synchronous cleanup */
                    break;
                }
                cleaning_worker = 1;
            } else if (ready && !ap_sampled && (d.phase == IDLE || d.phase == OFFERED)) {
                ap_logs();
                resource_point("ap-ready");
                ap_sampled = 1;
                place_chain_end(); /* the start's CPU placement row, at the accepted-ready edge */
                no_dial_ms = atoll(setting("WAA_NO_DIAL_MS", "120000")); /* tests shorten it */
                no_dial_at = d.ready_ms + no_dial_ms;
            }
        }
        if (blm_watch >= 0) {
            int waiting = worker_started && !ap_marker_wait_expired();
            int ready = waiting && check_blm && radio_boot_ready();
            check_blm = 0;
            if (ready)
                ap_wake_waiter("marker.wait");
            if (ready || !waiting) {
                if (blm_watch != pick_watch && blm_watch != wifi_watch && blm_watch != shim_watch)
                    inotify_rm_watch(watch, blm_watch);
                blm_watch = -1;
            }
        }
        if ((d.record.pid || d.record.stopped) && !bus && now >= next_bus) {
            bus = bus_open(setting("WAA_HMI_BUS", "unix:path=/tmp/dbus_hmi_socket"));
            if (bus && dbus_connection_get_unix_fd(bus, &busfd)) {
                read_bus = 1;
                hmi_bus_register(bus);
                bca_subscribe(bus);
                next_query = 0;
                bus_attempts = 0;
            } else {
                bus_close(bus);
                bus = NULL;
                busfd = -1;
                hmi_bus_register(NULL);
                note("hmi_unavailable attempt=%d", ++bus_attempts);
                if (bus_attempts >= 12)
                    break;
                next_bus = now + (bus_attempts == 1 ? 1000 : 5000);
            }
        }
        int backlog = 0;
        struct bca_event e;
        if (bus) {
            if (read_bus && !dbus_connection_read_write(bus, 0)) {
                if (d.phase != IDLE)
                    finish("hmi-disconnect", 1);
                bus_close(bus);
                bus = NULL;
                busfd = -1;
                hmi_bus_register(NULL);
                owner[0] = 0;
                ai.ps = ai.up = 0; /* rows and player statuses may be missed until the bus is back */
                hmi_state_reset();
                btsniff_state_lost();
                next_bus = now + 1000;
                note("hmi_disconnected");
                continue;
            }
            read_bus = 0;
            for (int i = 0; i < 32; i++) {
                DBusMessage *m = dbus_connection_pop_message(bus);
                if (!m)
                    break;
                int rc = bthf_message(m) ? 0 : btmusic_message(bus, m) ? 0 : bca_message(m, owner, &e);
                dbus_message_unref(m);
                if (rc < 0) {
                    if (d.phase != IDLE)
                        finish("bca-owner-changed", 1);
                    owner[0] = 0;
                    ai.ps = ai.up = 0; /* a new BCA's music connection is not this one */
                    hmi_state_reset();
                    btsniff_state_lost();
                    next_query = 0;
                } else if (rc > 0) {
                    if (d.signals < UINT_MAX)
                        d.signals++;
                    if (!d.record.signal_seen) {
                        d.record.signal_seen = 1;
                        persist();
                        note("bca_signal_seen service=16");
                    }
                    bca_status(&e, 1);
                }
                backlog = i == 31;
            }
            if (d.phase == IDLE && now >= next_query) {
                if (!*owner && bca_owner(bus, owner)) {
                    dbus_int32_t fields[4] = {-1, -1, -1, -1};
                    note("bca_ready owner=%s", owner);
                    handsfree_peer(fields);
                    bca_handsfree_row(fields, 1, 1);
                }
                int rc = *owner ? bca_query(bus, owner, &e) : -2;
                if (rc != last_query && rc <= 0)
                    note("bca_query result=%d", rc);
                last_query = rc;
                if (rc > 0)
                    bca_status(&e, 0);
                next_query = now + QUERY_MS;
                /* libdbus can buffer signals while waiting for the query reply. */
                continue;
            }
        }
        if (d.fatal || stopping)
            break;
        int wait = QUERY_MS;
        /* Log EOF can precede waitpid readiness and removes the worker's poll fd. */
        if ((worker_started && ap_log_fd() < 0) ||
            (!cleaning_worker && (d.recovery || (d.phase == WAIT_AP && !d.ap_released && !wifi_boot_pending()))) ||
            (shim_watch < 0 && (d.phase != IDLE || d.retiring)))
            wait = 180;
        /* Keep both phone deadlines independent of notification delivery. */
        int64_t until = next_bds;
        if (!d.recovery && !d.record.stopped && wifi_boot_pending()) {
            if (next_wifi > now && next_wifi < until)
                until = next_wifi;
            if (wifi_deadline < until)
                until = wifi_deadline;
        }
        if (listen_retry_due && listen_retry_due < until)
            until = listen_retry_due;
        if (cleaning_worker && !d.recovery && ap_until < until)
            until = ap_until;
        if (ap_retry_at > now && ap_retry_at < until)
            until = ap_retry_at;
        int64_t swin_at = INT64_MAX;
        swin_tick(&swin_at); /* swin.c: the session-start window's 100 ms samples, then its rows */
        int link_second = link_tick(d.active ? &until : NULL);
        if (d.wired)
            minute_sample("wired", &d.next_wired, &until);
        if (d.active) {
            if (link_second) {
                calllink_tick(d.record.pid, d.record.born);
                btsniff_tick(wpp_now_ms());
            }
            minute_sample("wireless", &d.next_wireless, &until);
        }
        /* The verdict poll runs only while a session is up in an aac start (next_aac is armed at the offer).
         * It costs one small file read a second; in a stock start or while idle it is absent from the deadlines. */
        const char *session = d.wired && !d.active ? "wired" : "wireless";
        if (d.next_aac && (d.active || d.wired)) {
            if (now >= d.next_aac) {
                poll_aac_verdict(session);
                d.next_aac = now + 1000;
            }
            if (d.next_aac < until)
                until = d.next_aac;
        }
        /* H2: one early sample per session on this same timer path (20 s after
         * activation/wired detection). One extra log sync, timed into logw. */
        if (d.next_early && (d.active || d.wired)) {
            if (now >= d.next_early) {
                stream_early_sample(session);
                video_early(session); /* G10: the first picture's stamp */
                if (log_sync())
                    note("early_log_sync_failed errno=%d", errno);
                d.next_early = 0;
            }
            if (d.next_early && d.next_early < until)
                until = d.next_early;
        }
        if (d.next_reread) {
            if (now >= d.next_reread) {
                stream_end_reread();
                d.next_reread = 0;
            } else if (d.next_reread < until)
                until = d.next_reread;
        }
        /* Leave the held dial, arm, PTY write and phone handshake free of
           routine snapshot work. An incident or exit takes the ready stamp
           into its own capture. A probe can do the same once the dial ends. */
        if (d.active && now >= next_snapshot && !hold_open())
            snapshot("live");
        else if (d.deferred[0] && d.phase == IDLE && !hold_open()) {
            if (now >= d.next_deferred)
                snapshot(d.deferred);
            else if (d.next_deferred < until)
                until = d.next_deferred;
        }
        /* No service-16 dial 120 s after the AP came up (a LEVEL3 refusal or
           a phone that never dials leaves no daemon event): keep the archived
           OEM segments once, without the failure slot or a charge (adv4 E2). */
        if (no_dial_at && now >= no_dial_at) {
            if (!d.seen) {
                char seen[96];
                bca_seen(seen, sizeof seen);
                /* wired=1: a cable or dongle session exists or existed in this
                   daemon's life, so no dial is expected (adv6 fable-b (c)). */
                /* the touch screen's answer for a phone that never dialled is this row: one the log budget
                   refused is written again 5 s later, not given up; the segments are kept once (adv14c codex C3) */
                int written = note("no_dial_archives after_ms=%lld %s wired=%d",
                                   (long long)(now - no_dial_at + no_dial_ms), seen, d.wired_seen);
                if (d.pending_ready_ms && d.phase == IDLE)
                    snapshot("no-dial");
                if (!no_dial_kept)
                    oem_keep_soon("no-dial");
                no_dial_kept = 1;
                if (!written) {
                    no_dial_ms += now + 5000 - no_dial_at; /* after_ms stays the time since the AP came up */
                    no_dial_at = now + 5000;
                } else
                    no_dial_at = 0;
            } else
                no_dial_at = 0;
        }
        if (no_dial_at && no_dial_at < until)
            until = no_dial_at;
        if (hold_open() && !d.writing_hold && d.seen + HOLD_AFTER_MS < until)
            until = d.seen + HOLD_AFTER_MS;
        if (!d.held && ((d.phase == WRITE_START && d.hu.ap_ready) ||
                        (d.hold_only && d.pty >= 0)) && d.first_deadline < until)
            until = d.first_deadline;
        if (d.fallback_due && d.fallback_due < until)
            until = d.fallback_due;
        int64_t a2dp = a2dp_due();
        struct pollfd queued = {busfd, POLLIN, 0}; /* a status that came during this pass is read first */
        if (a2dp && now >= a2dp && !backlog && !(bus && poll(&queued, 1, 0) > 0)) {
            a2dp_check(now);
            a2dp = a2dp_due();
        }
        if (a2dp && a2dp < until)
            until = a2dp;
        if (d.activation_due && d.activation_due < until)
            until = d.activation_due;
        if (next_memory > now && next_memory < until)
            until = next_memory;
        if (d.phase == WAIT_ARM && d.arm_until < until)
            until = d.arm_until;
        if (d.phase == OFFERED && !d.starting && !d.connected_at) {
            int64_t timer = wpp_hu_next_deadline_ms(&d.hu, now);
            if (!d.hold_only && timer >= 0 && now + timer < until)
                until = now + timer;
            if (d.no_accept_until < until)
                until = d.no_accept_until;
        }
        if (!bus && (d.record.pid || d.record.stopped) && next_bus < until)
            until = next_bus;
        if (bus && d.phase == IDLE && next_query < until)
            until = next_query;
        /* a wake only for the window's sample or row is not a timeout for the receiver's state file (below) */
        int swin_wake = swin_at < until;
        if (swin_wake)
            until = swin_at;
        int64_t left = until - wpp_now_ms();
        if (left < wait)
            wait = left <= 0 ? 0 : (int)left;
        else
            swin_wake = 0;
        const uint8_t *out;
        short pty_events = d.phase == WRITE_START || d.writing_hold ? 0 : POLLIN;
        if (d.phase == WRITE_START ||
            ((d.writing_hold || d.phase == OFFERED || (d.held && d.phase != IDLE)) &&
             wpp_hu_out_peek(&d.hu, &out)))
            pty_events |= POLLOUT;
        struct pollfd f[] = {{busfd, POLLIN, 0},
                             {d.pty, pty_events, 0},
                             {ap_log_fd(), POLLIN, 0},
                             {watch, POLLIN, 0}, {address_watch_fd(), POLLIN, 0},
                             {address_sync_fd(), POLLIN, 0}, {pin_fd, 0, 0}};
        _Static_assert(sizeof f / sizeof f[0] == COORDINATOR_POLL_FDS, "coordinator poll descriptor count");
        int rc = poll(f, COORDINATOR_POLL_FDS, backlog ? 0 : wait);
        if (rc < 0 && errno != EINTR) {
            note("poll_failed errno=%d", errno);
            break;
        }
        if (f[6].revents) {
            receiver_pin_stop();
            pin_fd = -1;
        }
        if (f[2].revents)
            ap_logs();
        read_bus = !!f[0].revents;
        if (f[3].revents) {
            union {
                struct inotify_event event;
                char buf[4096];
            } events;
            ssize_t bytes = read(watch, events.buf, sizeof events.buf);
            for (ssize_t pos = 0; pos < bytes;) {
                struct inotify_event *e = (void *)(events.buf + pos);
                if (e->wd == shim_watch && (e->mask & (IN_IGNORED | IN_MOVE_SELF | IN_DELETE_SELF))) {
                    if (e->mask & IN_MOVE_SELF)
                        inotify_rm_watch(watch, shim_watch);
                    shim_watch = -1; /* keep selector and stock Wi-Fi watches alive */
                }
                if ((e->mask & IN_Q_OVERFLOW) || (e->len && e->wd == blm_watch && !strcmp(e->name, blm_name)))
                    check_blm = 1;
                if (e->len && e->wd == pick_watch && !strcmp(e->name, pick_name))
                    next_wifi = 0;
                if (e->len && e->wd == wifi_watch && !strcmp(e->name, wifi_name)) {
                    wifi_finished = 1; /* SM may remove the flag when start_wifi exits. */
                    next_wifi = 0;
                }
                pos += sizeof *e + e->len;
            }
        }
        if (f[4].revents || f[5].revents)
            address_update(f[4].revents, f[5].revents);
        if (!stopping && (f[2].revents || f[3].revents || f[4].revents || f[5].revents))
            observe_idle_shim(worker_started);
        if (!stopping && !d.shim_exit)
            session_tick(f[1].revents, shim_watch < 0 || f[3].revents || (!rc && !swin_wake) || health);
    }
    if (d.wired)
        resource_sample("wired", SAMPLE_END);
    if (d.phase != IDLE)
        finish(d.shim_exit ? d.shim_exit : marker_stop ? "stop-marker" : stopping ? "sigterm" : "quiesce", 0);
    swin_exit(); /* swin.c: a window and its stalls still in RAM, written before the daemon goes */
    netdiag_address(NULL);
    if (worker_started && ap_down())
        d.fatal = 1;
    int64_t until = wpp_now_ms() + 14000;
    while (d.retiring && wpp_now_ms() < until) {
        retire_offer();
        if (d.retiring)
            poll(NULL, 0, 100);
    }
    if (d.retiring) {
        note("arm_cleanup_unknown");
        d.fatal = 1;
    }
    if (!d.shim_exit && listen_finish())
        d.fatal = 1;
    address_stop();
    if (watch >= 0)
        close(watch);
    bus_close(bus);
    hmi_bus_register(NULL);
    hangup();
    if (d.recovery) {
        int status;
        pid_t child;
        do {
            child = waitpid(d.recovery, &status, 0);
        } while (child < 0 && errno == EINTR);
        if (child < 0 || !WIFEXITED(status) || WEXITSTATUS(status) || wifi_boot_take(&wifi_result))
            d.fatal = 1;
    }
    if (wifi_result >= 0)
        close(wifi_result);
    if (cleaning_worker && ap_worker_alive() && ap_down())
        d.fatal = 1;
    return d.fatal ? -1 : 0;
}

static int frozen_exit(void)
{
    char want[96], header[96];
    int n = snprintf(want, sizeof want, "waa-snapshot-v1 boot=%s\nevent=exit\n", d.record.boot);
    int fd = open("volatile.snap", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return 0;
    char tail[6];
    int complete = read(fd, header, (size_t)n) == n && !memcmp(header, want, (size_t)n) &&
                   lseek(fd, -(off_t)sizeof tail, SEEK_END) >= n &&
                   read(fd, tail, sizeof tail) == sizeof tail && !memcmp(tail, "[end]\n", sizeof tail);
    close(fd);
    return complete;
}

static int startup_failed(int evidence, const char *stage, const char *message)
{
    int error = errno;
    perror(message);
    if (evidence) {
        dprintf(4, "failed=%s errno=%d\n", stage, error);
        fsync(4); /* The launcher has already synced the pre-exec marker. */
    }
    return 1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--receiver-pin"))
        return receiver_pin_verify();
    if (argc > 1 && !strcmp(argv[1], "--ap-dhcp"))
        return ap_dhcp(argc, argv);
    if (argc > 1 && !strcmp(argv[1], "--ap-guard"))
        return ap_guard(argc, argv);
    if (argc == 2 && !strcmp(argv[1], "--oem-keep"))
        return oem_keep_only();
    int reconcile = argc == 2 && !strcmp(argv[1], "--reconcile-stop");
    if (argc != 1 && !reconcile)
        return 64;
    umask(077);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = stop_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    d.pty = -1;
    int evidence = !strcmp(setting("WAA_STARTUP_FD", ""), "4");
    if (storage_open(&d.record))
        return startup_failed(evidence, "storage_open", "waa: private storage/lock/state");
    if (!strcmp(setting("WAA_LAUNCH_GATE", ""), "8")) {
        close(6); /* guard lock held across the final decision and exec */
        close(8); /* stop fence held until storage_open acquires lock */
        unsetenv("WAA_LAUNCH_GATE");
    }
    if (reconcile && !stop_requested())
        return 1;
    if (!stop_requested())
        reclaim_exported_log();
    if (snapshot_start(d.record.boot))
        return startup_failed(evidence, "snapshot_start", "waa: snapshot rotation");
    incident_saved = restore_incident();
    if (evidence) {
        close(4);
        unsetenv("WAA_STARTUP_FD");
    }
    note("startup boot=%s failures=%u stopped=%u signal_seen=%u build=%s", d.record.boot,
         d.record.failures, d.record.stopped, d.record.signal_seen, build_id());
    startup_rows();
    tune_recover(); /* tune.c: values a killed daemon of this boot left set */
    if (marker_stop || stop_requested()) {
        struct receiver s;
        if (!shim_state(&s) && !s.retired && !s.stalled)
            listen_observe(&s, 0);
        int frozen = frozen_exit();
        int rc = ap_down();
        int pending = listen_finish();
        int reconciled = 0;
        if (!pending && !shim_control_gone()) {
            if (shim_state(&s))
                pending = -1;
            else if (!s.retired && !s.stalled &&
                     (!terminal(&s) || (d.record.pid && !frozen))) {
                reconciled = 1;
                pending = recover_shim(getppid());
            }
        }
        char session[PATH_MAX];
        if (snprintf(session, sizeof session, "%s/session",
                     setting("WAA_AP_RUN", "/var/run/waa-ap")) >= (int)sizeof session ||
            (unlink(session) && errno != ENOENT))
            rc = -1;
        note("exit reason=stop-marker");
        /* A delayed launcher may arrive while SAVE LOGS is reading the
           capture. This invocation never owned an attempt or its credentials. */
        if (rc || pending || reconciled || !frozen) {
            if (!access("credentials", F_OK))
                (void)credentials(d.ssid, d.key);
            if (rc || pending)
                snapshot_first_next();
            if (snapshot(rc || pending ? "stop-error" : "exit"))
                rc = -1;
        }
        return rc || pending ? 1 : 0;
    }
    /* bt-fail and disable-next-start of v1.6.13 and earlier are not read:
       they stay as evidence and stop nothing (owner 2026-12-05). */
    if (d.record.stopped && !access("credentials", F_OK))
        (void)credentials(d.ssid, d.key); /* filter incident evidence after a same-boot restart */
    if (!d.record.stopped && credentials(d.ssid, d.key)) {
        strcpy(d.record.reason, "credentials-unavailable");
        note("credentials-unavailable");
        d.fatal = 1;
    }
    if (snprintf(d.ready, sizeof d.ready, "%s/ready", setting("WAA_AP_RUN", "/var/run/waa-ap")) >=
        (int)sizeof d.ready)
        return 1;
    if (snprintf(d.session, sizeof d.session, "%s/session",
                 setting("WAA_AP_RUN", "/var/run/waa-ap")) >= (int)sizeof d.session)
        return 1;
    unlink(d.session);
    int rc = run();
    receiver_pin_stop();
    tune_session_end("exit"); /* tune.c: any stop path that skipped finish() */
    if (d.next_reread)
        stream_end_reread();
    if (!rc)
        stream_gap_rows();
    resource_point("exit");
    int written = note("exit reason=%s", d.shim_exit ? d.shim_exit : marker_stop ? "stop-marker" : stopping ? "sigterm"
                                         : d.record.stopped ? "offers-stopped"
                                                            : d.record.reason);
    log_final("exit", written);
    if (rc)
        snapshot_first_next();
    if (snapshot(rc ? "stop-error" : "exit"))
        rc = -1;
    keep_final();
    return rc ? 1 : 0;
}
