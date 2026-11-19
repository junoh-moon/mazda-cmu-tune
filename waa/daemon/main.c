#define _GNU_SOURCE
#include "daemon.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

enum phase { IDLE, WAIT_AP, WAIT_ARM, WRITE_START, OFFERED };
enum { QUERY_MS = 5000, SAMPLE_MS = 60000, HOLD_AFTER_MS = 1000, FIRST_BUDGET_MS = WPP_PHONE_FIRST_MSG_TIMEOUT_MS - 1000 };
/* VM report R1/R3: wired minimum 429 MiB, wireless estimate +4–6 MiB.
   Leave room for stock services before admission and during projection. */
enum { END_KIB = 100 * 1024 };
static struct {
    struct record record;
    struct wpp_hu hu;
    enum phase phase;
    pid_t recovery;
    int pty, owned, active, peer_data, fatal, connected_status, pending, retiring, end_pending,
        wired, ap_released;
    unsigned event_rows, suppressed, signals, lapses;
    int from_signal, writing_hold, start_started;
    size_t start_left;
    uint32_t prior_rx[WPP_TYPE_COUNT];
    int64_t held, offered_at, retry_arm, next_wireless, next_wired;
    unsigned device, freq;
    unsigned long cmd_seq, ended;
    int64_t seen, end_warn, first_deadline, arm_until, starting, next_lapse;
    /* evidence (adv1 C4/C7): pre-offer input, credential rows, deferred snapshot */
    unsigned long long pre_bytes;
    unsigned creds_requested, creds_written, creds_queued;
    int64_t next_deferred;
    char deferred[80];
    const char *blocked, *shim_exit;
    char wait_reason[sizeof ((struct receiver *)0)->reply];
    char path[32], serial[64], ip[16], mac[18], ssid[33], key[64];
    char shim_phase[16], shim_gen[64], ready[PATH_MAX], session[PATH_MAX], wired_gen[64];
} d;
static volatile sig_atomic_t stopping;
static int marker_stop, overflow_seen, pin_latched;
static int64_t next_snapshot;

static void snapshot(const char *event)
{
    if (snapshot_save(d.record.boot, event, d.ssid, d.key))
        note("snapshot_write_failed errno=%d", errno);
    next_snapshot = wpp_now_ms() + SAMPLE_MS;
    d.deferred[0] = 0;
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
static const char *pre_offer(void)
{
    static char text[160];
    const uint32_t *rx = d.offered_at ? d.prior_rx : d.hu.cnt.rx;
    int n = snprintf(text, sizeof text, "pre_offer_bytes=%llu pre_offer_frames=", d.pre_bytes);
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
    marker_stop = stopping = 1;
    return 1;
}

static void disable_next(const char *reason)
{
    if (mark_disabled(&d.record, reason)) {
        note("disable_marker_write_failed errno=%d", errno);
        d.fatal = 1;
    }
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
    while (!strcmp(s.state, "arming") && !s.retired && !s.stalled && !strcmp(s.gen, gen)) {
        if (stopping || getppid() != parent)
            return -1;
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
    int64_t end = wpp_now_ms() + 5500;
    do {
        if (!shim_state(&s)) {
            if (s.retired || s.stalled || strcmp(s.gen, gen))
                return 0;
            if (s.cmd_seq > before && !strcmp(s.reply, "end") && !strcmp(s.state, "idle")) {
                note("shim_end_ack cleanup=%s", s.cleanup);
                return 0;
            }
        }
        if (shim_control_gone())
            return 0;
        if (end && wpp_now_ms() >= end) {
            note("shim_end_unknown awaiting_confirmation=1");
            end = 0;
        }
        poll(NULL, 0, 180);
    } while (!stopping && getppid() == parent);
    return -1;
}

static void stop_offers(const char *reason)
{
    if (!strcmp(reason, "pin-failed") && !pin_latched) {
        disable_next(reason);
        pin_latched = 1;
    }
    if (d.record.stopped)
        return;
    if (!strcmp(reason, "bds-restarted")) {
        if (mark_bds_restart(&d.record))
            note("bt_fail_write_failed errno=%d", errno);
        else
            note("bt_fail_marker=present");
    }
    d.record.stopped = 1;
    snprintf(d.record.reason, sizeof d.record.reason, "%s", reason);
    persist();
    note("offers_stopped reason=%s", reason);
    snapshot(reason);
}

/* ServiceTerm can leave both files live indefinitely. Forget command ownership
   before unwinding so cleanup never writes into a retiring or replacement BLM. */
static void release_generation(const char *reason, const char *gen)
{
    if (!d.shim_exit) {
        note("shim-retired reason=%s gen=%s releasing_ap=1", reason, gen);
        snapshot(reason);
    }
    d.shim_exit = reason;
    d.owned = d.pending = d.retiring = d.end_pending = 0;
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
        d.owned = d.pending = d.retiring = d.end_pending = 0;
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
        if (s.cmd_seq == d.cmd_seq || strcmp(s.state, "idle")) {
            if (d.end_warn && wpp_now_ms() >= d.end_warn) {
                note("shim_end_unknown");
                d.end_warn = 0;
            }
            return;
        }
        note("shim_end_%s cleanup=%s", !strcmp(s.reply, "end") ? "ack" : "reconciled",
             s.cleanup);
    } else {
        if (d.pending && s.cmd_seq == d.cmd_seq)
            return;
        if (!strcmp(s.pin, "failed"))
            stop_offers("pin-failed");
        int refused = d.pending && s.cmd_seq == d.cmd_seq + 1 &&
                      !strncmp(s.reply, "arm-refused:", 12);
        if (!refused && strcmp(s.state, "idle") && !strcmp(s.serial, d.serial)) {
            if (shim_command("end\n"))
                return;
            d.end_pending = 1;
            d.cmd_seq = s.cmd_seq;
            d.end_warn = wpp_now_ms() + 8000;
            return;
        }
    }
    d.owned = d.pending = d.retiring = d.end_pending = 0;
}

static void finish(const char *reason, int failed)
{
    int offered = d.phase == OFFERED;
    if (d.active)
        resource_sample("wireless", SAMPLE_END);
    if (offered)
        unlink(d.session);
    if (failed && offered && !d.active) {
        d.record.failures++;
        snprintf(d.record.reason, sizeof d.record.reason, "%s", reason);
        if (d.record.failures >= FAILURE_LIMIT)
            d.record.stopped = 1;
        persist();
    }
    if (offered || !failed)
        note("finish reason=%s failures=%u stopped=%u suppressed=%u signals=%u signal_seen=%u %s",
             reason, d.record.failures, d.record.stopped, d.suppressed, d.signals,
             d.record.signal_seen, pre_offer());
    else {
        d.lapses++;
        if (wpp_now_ms() >= d.next_lapse) {
            note("lapse reason=%s attempts=%u %s", reason, d.lapses, pre_offer());
            d.lapses = 0;
            d.next_lapse = wpp_now_ms() + 30000;
        }
    }
    if (offered && strcmp(reason, "probe"))
        snapshot(reason);
    else
        snapshot_soon(reason);
    d.active = 0;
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

static void hangup(void)
{
    if (d.pty >= 0) {
        if (d.held)
            note("rfcomm_down held_link_ms=%lld offered=%d %s",
                 (long long)(wpp_now_ms() - d.held), !!d.offered_at, pre_offer());
        close(d.pty);
    }
    d.pty = -1;
    d.connected_status = 0;
    if (d.phase == IDLE)
        return;
    if (d.active)
        finish("rfcomm-closed-active", 0);
    else if (d.peer_data)
        finish("pty-drop", 1);
    else if (d.phase == OFFERED)
        finish("probe", 0);
    else
        finish(d.blocked ? d.blocked : "link-closed", 1);
}

static void bca_status(const struct bca_event *e, int from_signal)
{
    int64_t observed = wpp_now_ms();
    if (e->status != 3) {
        if (e->status == 6 && (!e->device || e->device == d.device) &&
            (!e->path[0] || !strcmp(d.path, e->path))) {
            hangup();
        }
        return;
    }
    if (d.fatal || stopping)
        return;
    if (d.connected_status && !strcmp(d.path, e->path)) {
        struct pollfd old = {d.pty, 0, 0};
        if (poll(&old, 1, 0) < 1 || !(old.revents & (POLLHUP | POLLERR)))
            return;
    }
    hangup();
    if (d.fatal)
        return;
    d.blocked = NULL;
    int64_t previous = d.seen;
    d.held = d.offered_at = d.retry_arm = 0;
    d.writing_hold = d.start_started = 0;
    d.seen = observed;
    d.from_signal = from_signal;
    d.device = e->device;
    d.connected_status = 1;
    strcpy(d.path, e->path);
    d.first_deadline = d.seen + FIRST_BUDGET_MS - (from_signal ? 0 : QUERY_MS);
    note("rfcomm source=%s device=%u status=%u redial_interval_ms=%lld",
         from_signal ? "signal" : "query", e->device, e->result,
         previous ? (long long)(observed - previous) : -1LL);
    if (strncmp(e->path, "/dev/pts/", 9) || !e->path[9] ||
        e->path[9 + strspn(e->path + 9, "0123456789")]) {
        finish("rejected-pty-path", 1);
        return;
    }
    struct stat st;
    if (lstat(e->path, &st)) {
        if (errno == ENOENT) {
            d.connected_status = 0;
            finish("probe-path-gone", 1);
        } else
            finish("pty-stat", 1);
        return;
    }
    if (st.st_uid != geteuid() || !S_ISCHR(st.st_mode) || major(st.st_rdev) < 136 ||
        major(st.st_rdev) > 143 || (d.pty = wpp_pty_open(e->path)) < 0) {
        finish("pty-open", 1);
        return;
    }
    d.active = d.peer_data = 0;
    d.starting = 0;
    d.event_rows = d.suppressed = 0;
    d.pre_bytes = 0;
    d.creds_requested = d.creds_written = d.creds_queued = 0;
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

static void arm(void)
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
    if (ap_status(d.ip, d.mac, &d.freq)) {
        defer_admission("ap-facts");
        return;
    }
    d.blocked = NULL;
    if (!arm_memory_ok())
        return;
    if (wpp_now_ms() >= d.next_lapse)
        note("ap_ready ip=%s bssid=%s frequency=%u dhcp=up", d.ip, d.mac, d.freq);
    if (stopping || shim_state(&s) || generation_ended(&s) || shim_blocked(&s) ||
        !listen_confirmed(s.gen))
        return;
    char cmd[100];
    snprintf(cmd, sizeof cmd, "arm bca:%u %s %u\n", d.device, d.ip, RECEIVER_PORT);
    if (shim_command(cmd)) {
        defer_admission("shim-unavailable");
        return;
    }
    d.owned = d.pending = 1;
    snprintf(d.serial, sizeof d.serial, "WAA-BCA%u", d.device);
    strcpy(d.shim_gen, s.gen);
    d.cmd_seq = s.cmd_seq;
    d.ended = s.ended;
    d.arm_until = wpp_now_ms() + 8000;
    d.phase = WAIT_ARM;
    if (wpp_now_ms() >= d.next_lapse)
        note("arm_pending device=%u listen_boot=1", d.device);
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
        }
    }
    if (s.ended != d.ended || !strcmp(s.state, "idle")) {
        d.owned = 0;
        note("shim_ended reason=%s detail=%s", s.last_end, s.detail);
        finish(s.last_end, !d.active);
    } else if (strcmp(s.serial, d.serial)) {
        d.owned = 0;
        finish("shim-identity-changed", 1);
    } else if (d.phase == OFFERED && !strcmp(s.state, "active") && !d.active) {
        note("tcp_accepted source=active starting_to_active_ms=%lld",
             d.starting ? (long long)(wpp_now_ms() - d.starting) : -1LL);
        resource_sample("wireless", SAMPLE_ACTIVE);
        d.next_wireless = wpp_now_ms() + SAMPLE_MS;
        d.active = 1;
        if (d.record.failures) {
            d.record.failures = 0;
            strcpy(d.record.reason, "active");
            persist();
        }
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
    /* The AP can go away during the shim's synchronous listener setup. */
    char ip[16], mac[18];
    unsigned freq;
    if (ap_status(ip, mac, &freq) || strcmp(ip, d.ip) || strcmp(mac, d.mac) || freq != d.freq ||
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
                 access(d.ready, F_OK) ? "ap-starting" : "admission-pending");
        }
    } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
        hangup();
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
    if (d.pty < 0)
        return;
    if (d.phase <= WRITE_START && !d.hu.ap_ready && !d.held && !d.start_started &&
        (d.writing_hold || d.record.stopped || d.recovery || d.phase == IDLE || d.blocked ||
         access(d.ready, F_OK) || now - d.seen >= HOLD_AFTER_MS)) {
        write_hold();
        if (d.writing_hold && d.phase >= WAIT_ARM && check_shim)
            receiver_tick();
        if (d.pty < 0 || d.writing_hold)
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
    if (d.phase == WAIT_AP && !d.ap_released && !access(d.ready, F_OK) && now >= d.retry_arm)
        arm();
    if (d.phase >= WAIT_ARM && check_shim)
        receiver_tick();
    if (d.shim_exit)
        return;
    if (d.phase < WRITE_START) {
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
                note("first_frame_ms=%lld pty_write_ms=%lld bca_observed_ms=%lld source=%s",
                     (long long)((d.held ? d.held : written) - d.seen),
                     (long long)written, (long long)d.seen,
                     d.from_signal ? "signal" : "query");
                /* Queue-only callers time from enqueue. Here the PTY supplies
                   a later, observable handshake boundary under backpressure. */
                d.hu.start_ms = d.offered_at = written;
                if (d.held)
                    note("offer_after_hold_ms=%lld", (long long)(written - d.held));
                d.phase = OFFERED;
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
        finish("ap-lost", 1);
        return;
    }
    if (!d.active && now - d.offered_at >= 60000) {
        finish("tcp-timeout", 1);
        return;
    }
    struct wpp_hu_event ev;
    enum wpp_pty_status rc = wpp_pty_step(d.pty, &d.hu, 0);
    for (unsigned i = 0; i < WPP_TYPE_COUNT; i++)
        if (d.hu.cnt.rx[i] != d.prior_rx[i])
            d.peer_data = 1;
    if (d.hu.framer.have)
        d.peer_data = 1;
    /* Request received and response fully on the PTY are separate facts
       (codex-a #5): CREDENTIALS_SENT only means queued. */
    const uint8_t *pending;
    if (d.hu.cnt.rx[WPP_INFO_REQUEST] > d.creds_requested) {
        d.creds_requested = d.hu.cnt.rx[WPP_INFO_REQUEST];
        note("credential_request n=%u since_offer_ms=%lld", d.creds_requested,
             (long long)(wpp_now_ms() - d.offered_at));
    }
    if (d.hu.cnt.tx[WPP_INFO_RESPONSE] > d.creds_queued)
        d.creds_queued = d.hu.cnt.tx[WPP_INFO_RESPONSE];
    if (d.creds_queued > d.creds_written && !wpp_hu_out_peek(&d.hu, &pending)) {
        d.creds_written = d.creds_queued;
        note("credential_written n=%u since_offer_ms=%lld", d.creds_written,
             (long long)(wpp_now_ms() - d.offered_at));
    }
    while (wpp_hu_poll_event(&d.hu, &ev)) {
        if (d.event_rows < 32 || (ev.type == WPP_EV_PHONE_STATUS && ev.value < 0)) {
            d.event_rows++;
            note("wpp=%s type=%u value=%lld present=%d", wpp_hu_event_name(ev.type), ev.msg_type,
                 (long long)ev.value, ev.has_value);
        } else if (d.suppressed < UINT_MAX)
            d.suppressed++;
        if (ev.type == WPP_EV_PHONE_STATUS && ev.has_value && ev.value < 0) {
            finish("phone-status", 1);
            return;
        }
        if (ev.type == WPP_EV_IDLE_TIMEOUT && !d.active) {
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
static int watch_shim(void)
{
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd >= 0 && inotify_add_watch(fd, setting("WAA_DIR", "/tmp/waa"),
                                     IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
        close(fd);
        return -1;
    }
    return fd;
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
    listen_observe(&s, !d.recovery && !d.record.stopped && !stopping &&
                   !d.retiring && !d.owned && !d.fatal);
    if (s.overflow && !overflow_seen)
        snapshot("hold-overflow");
    overflow_seen = s.overflow;
    if (!strcmp(s.pin, "failed"))
        stop_offers("pin-failed");
    if (d.wired && (!s.wired || strcmp(d.wired_gen, s.gen))) {
        resource_sample("wired", SAMPLE_END);
        d.wired = 0;
    }
    if (s.wired && d.phase == WAIT_AP) {
        d.blocked = "wired-session";
        note("admission_wait reason=wired-session");
        d.phase = IDLE;
    }
    if (!d.wired && s.wired) {
        strcpy(d.wired_gen, s.gen);
        resource_sample("wired", SAMPLE_ACTIVE);
        d.next_wired = wpp_now_ms() + SAMPLE_MS;
        d.wired = 1;
    }
}

/* The main poll already waits for the earliest active deadline. */
static void minute_sample(const char *transport, int64_t *next, int64_t *until)
{
    int64_t now = wpp_now_ms();
    if (now >= *next) {
        resource_sample(transport, SAMPLE_MINUTE);
        *next = now + SAMPLE_MS;
    }
    if (*next < *until)
        *until = *next;
}

static int run(void)
{
    DBusConnection *bus = NULL;
    char owner[256] = "";
    int busfd = -1, worker_started = 0, ap_was_ready = 0, bus_attempts = 0;
    int64_t next_bus = 0, next_bds = 0, next_query = 0, boot = wpp_now_ms(), ap_until = 0;
    int last_query = INT_MIN, watch = -1, read_bus = 1;
    /* Recovery may wait for an old arm or for a previous radio worker.
       Fence both before starting a new AP, while the parent services BCA. */
    struct receiver initial;
    if (!shim_state(&initial)) {
        if (generation_ended(&initial))
            return ap_down();
        listen_observe(&initial, 0);
    }
    pid_t parent = getpid();
    d.recovery = fork();
    if (d.recovery < 0)
        return -1;
    if (!d.recovery) {
        struct receiver s;
        int failed = 0;
        if (!shim_state(&s) && !strcmp(s.pin, "ok") &&
            ((d.record.pid && !d.record.stopped && !listen_pending(s.gen)) || strcmp(s.state, "idle"))) {
            failed = recover_shim(parent);
            if (!failed)
                note("recovered");
        }
        int down_failed = ap_down();
        _exit(down_failed || (failed && !stopping) ? 1 : 0);
    }
    int net = address_watch();
    int64_t next_memory = 0, yielded = 0, next_stop = 0;
    d.ap_released = d.record.radio != AP_INITIAL;
    if (d.record.radio == AP_RETRY_USED)
        stop_offers("ap-retry-exhausted");
    while (!stopping && !d.shim_exit && !d.fatal) {
        int64_t now = wpp_now_ms();
        if (d.recovery) {
            int status;
            pid_t child = waitpid(d.recovery, &status, WNOHANG);
            if (child == d.recovery) {
                d.recovery = 0;
                if (!WIFEXITED(status) || WEXITSTATUS(status)) {
                    note("startup_cleanup_failed");
                    d.fatal = 1;
                    break;
                }
            }
        }
        int health = now >= next_bds;
        if (health) {
            if (stop_requested())
                break;
            next_bds = now + QUERY_MS;
            if (watch < 0)
                watch = watch_shim();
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
            if (d.record.pid && !d.record.stopped && !bds_same(&d.record))
                stop_offers("bds-restarted");
            if (!d.record.pid && !d.record.stopped && !bds_find(&d.record) && now - boot >= 60000) {
                note("bds_config_missing");
                break;
            }
        }
        if (d.record.stopped) {
            if (d.phase != IDLE)
                finish("quiesce", 0);
            if (worker_started && now >= next_stop) {
                /* The guard and the AP startup loop both watch this journal entry.
                   Keep taking phone dials while the radio children are exiting. */
                char stop[PATH_MAX];
                if (snprintf(stop, sizeof stop, "%s/stop", setting("WAA_AP_RUN", "/var/run/waa-ap"))
                    < (int)sizeof stop) {
                    int fd = open(stop, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
                    if (fd >= 0)
                        close(fd);
                }
                next_stop = now + QUERY_MS;
            }
        } else if (!d.recovery && !worker_started && d.record.pid &&
                   (!d.ap_released ||
                    (d.phase == WAIT_AP && d.seen > yielded)) && now >= next_memory) {
            long memory = available_kib();
            if (memory < ADMIT_KIB) {
                if (!next_memory)
                    note("memory_block decision=ap free_buf_cache_kib=%ld", memory);
                next_memory = now + QUERY_MS;
            } else {
                next_memory = 0;
                if (d.ap_released) {
                    d.record.radio = AP_RETRY_USED;
                    note("ap_retry remaining=0");
                }
                persist();
                if (d.fatal)
                    break;
                ap_was_ready = d.ap_released = 0;
                worker_started = 1;
                ap_until = now + 180000;
                if (ap_start())
                    note("ap_launch_failed");
                else
                    note("ap_start bds=%ld start=%llu", d.record.pid, d.record.born);
            }
        }
        if (worker_started) {
            int alive = (ap_log_fd() >= 0 && !health) || ap_worker_alive();
            int ready = !access(d.ready, F_OK);
            if (!alive || (!ready && (ap_was_ready || now >= ap_until))) {
                if (!d.ap_released) {
                    note("ap-unavailable offers=suspended");
                    snapshot("ap-unavailable");
                    if (d.phase != IDLE)
                        finish("ap-lost", 1);
                    d.ap_released = 1;
                    yielded = now;
                    if (!d.record.stopped) {
                        if (d.record.radio == AP_RETRY_USED)
                            stop_offers("ap-retry-exhausted");
                        else {
                            d.record.radio = AP_WAIT_DIAL;
                            persist();
                            note("ap_retry requires=fresh-dial remaining=1");
                        }
                    }
                }
                if (!alive)
                    worker_started = 0;
                else if (now >= ap_until && !ap_was_ready) {
                    if (ap_down())
                        d.fatal = 1;
                    worker_started = 0;
                }
            } else if (ready) {
                static int first_ready = 1;
                if (first_ready) { /* idle AP cost and one durable checkpoint (opus-b F2/F10) */
                    first_ready = 0;
                    resource_point("ap-ready");
                    snapshot("ap-ready");
                }
                ap_was_ready = 1;
            }
        }
        if ((d.record.pid || d.record.stopped) && !bus && now >= next_bus) {
            bus = bus_open(setting("WAA_HMI_BUS", "unix:path=/tmp/dbus_hmi_socket"));
            if (bus && dbus_connection_get_unix_fd(bus, &busfd)) {
                read_bus = 1;
                bca_subscribe(bus);
                next_query = 0;
                bus_attempts = 0;
            } else {
                bus_close(bus);
                bus = NULL;
                busfd = -1;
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
                owner[0] = 0;
                next_bus = now + 1000;
                note("hmi_disconnected");
                continue;
            }
            read_bus = 0;
            for (int i = 0; i < 32; i++) {
                DBusMessage *m = dbus_connection_pop_message(bus);
                if (!m)
                    break;
                int rc = bca_message(m, owner, &e);
                dbus_message_unref(m);
                if (rc < 0) {
                    if (d.phase != IDLE)
                        finish("bca-owner-changed", 1);
                    owner[0] = 0;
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
                if (!*owner && bca_owner(bus, owner))
                    note("bca_ready owner=%s", owner);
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
        if (d.recovery || d.phase == WAIT_AP || (watch < 0 && (d.phase != IDLE || d.retiring)))
            wait = 180;
        /* Keep both phone deadlines independent of notification delivery. */
        int64_t until = next_bds;
        if (d.wired)
            minute_sample("wired", &d.next_wired, &until);
        if (d.active)
            minute_sample("wireless", &d.next_wireless, &until);
        if (d.phase != IDLE && now >= next_snapshot)
            snapshot("live");
        else if (d.deferred[0] && now >= d.next_deferred)
            snapshot(d.deferred);
        if (d.deferred[0] && d.next_deferred < until)
            until = d.next_deferred;
        if (d.pty >= 0 && !d.held && !d.writing_hold && d.phase <= WRITE_START && !d.hu.ap_ready &&
            !d.start_started && d.seen + HOLD_AFTER_MS < until)
            until = d.seen + HOLD_AFTER_MS;
        if (!d.held && d.phase == WRITE_START && d.hu.ap_ready && d.first_deadline < until)
            until = d.first_deadline;
        if (d.phase == WAIT_ARM && d.arm_until < until)
            until = d.arm_until;
        if (d.phase == OFFERED && !d.active) {
            int64_t timer = wpp_hu_next_deadline_ms(&d.hu, now);
            if (timer >= 0 && now + timer < until)
                until = now + timer;
            if (d.offered_at + 60000 < until)
                until = d.offered_at + 60000;
        }
        if (!bus && (d.record.pid || d.record.stopped) && next_bus < until)
            until = next_bus;
        if (bus && d.phase == IDLE && next_query < until)
            until = next_query;
        int64_t left = until - wpp_now_ms();
        if (left < wait)
            wait = left <= 0 ? 0 : (int)left;
        const uint8_t *out;
        short pty_events = d.phase == WRITE_START || d.writing_hold ? 0 : POLLIN;
        if (d.phase == WRITE_START ||
            ((d.writing_hold || d.phase == OFFERED || (d.held && d.phase != IDLE)) &&
             wpp_hu_out_peek(&d.hu, &out)))
            pty_events |= POLLOUT;
        struct pollfd f[] = {{busfd, POLLIN, 0},
                             {d.pty, pty_events, 0},
                             {ap_log_fd(), POLLIN, 0},
                             {watch, POLLIN, 0}, {net, POLLIN, 0}};
        int rc = poll(f, 5, backlog ? 0 : wait);
        if (rc < 0 && errno != EINTR) {
            note("poll_failed errno=%d", errno);
            break;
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
                if (e->mask & (IN_IGNORED | IN_MOVE_SELF | IN_DELETE_SELF)) {
                    close(watch);
                    watch = -1;
                    break;
                }
                pos += sizeof *e + e->len;
            }
        }
        if (f[4].revents)
            address_changed(&net);
        if (!stopping && (f[2].revents || f[3].revents || f[4].revents))
            observe_idle_shim(worker_started);
        if (!stopping && !d.shim_exit)
            session_tick(f[1].revents, watch < 0 || f[3].revents || !rc || health);
    }
    if (d.wired)
        resource_sample("wired", SAMPLE_END);
    if (d.phase != IDLE)
        finish(d.shim_exit ? d.shim_exit : marker_stop ? "stop-marker" : stopping ? "sigterm" : "quiesce", 0);
    int64_t until = wpp_now_ms() + 8000;
    while (d.retiring && wpp_now_ms() < until) {
        retire_offer();
        if (d.retiring)
            poll(NULL, 0, 100);
    }
    if (d.retiring) {
        note("arm_cleanup_unknown");
        if (marker_stop)
            d.fatal = 1;
    }
    if (!d.shim_exit && listen_finish())
        d.fatal = 1;
    if (net >= 0)
        close(net);
    if (watch >= 0)
        close(watch);
    bus_close(bus);
    hangup();
    if (d.recovery) {
        if (!d.shim_exit)
            kill(d.recovery, SIGTERM);
        int status;
        pid_t child;
        do {
            child = waitpid(d.recovery, &status, 0);
        } while (child < 0 && errno == EINTR);
        if (child < 0 || !WIFEXITED(status) || WEXITSTATUS(status))
            d.fatal = 1;
    }
    if ((worker_started || d.ap_released || d.shim_exit) && ap_down())
        d.fatal = 1;
    return d.fatal ? -1 : 0;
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
    if (argc > 1 && !strcmp(argv[1], "--ap-guard"))
        return ap_guard(argc, argv);
    if (argc != 1)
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
    if (!stop_requested())
        reclaim_exported_log();
    if (snapshot_start(d.record.boot))
        return startup_failed(evidence, "snapshot_start", "waa: snapshot rotation");
    if (evidence) {
        close(4);
        unsetenv("WAA_STARTUP_FD");
    }
    note("startup boot=%s failures=%u stopped=%u signal_seen=%u build=%s", d.record.boot,
         d.record.failures, d.record.stopped, d.record.signal_seen, build_id());
    startup_rows();
    if (stop_requested()) {
        struct receiver s;
        if (!shim_state(&s) && !s.retired && !s.stalled)
            listen_observe(&s, 0);
        int pending = listen_finish();
        int rc = ap_down();
        note("exit reason=stop-marker");
        /* A delayed launcher may arrive while SAVE LOGS is reading the
           capture. This invocation never owned an attempt or its credentials. */
        struct stat frozen;
        if (lstat("volatile.snap", &frozen) && errno == ENOENT)
            snapshot(rc || pending ? "stop-error" : "exit");
        return rc || pending ? 1 : 0;
    }
    struct stat marker;
    if (!lstat("bt-fail", &marker) || errno != ENOENT) {
        note("offers_suspended reason=bt-fail");
        stop_offers("bt-fail");
    }
    if (!lstat("disable-next-start", &marker) || errno != ENOENT)
        stop_offers("disable-next-start");
    if (!d.record.stopped && credentials(d.ssid, d.key)) {
        disable_next("credentials-unavailable");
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
    resource_point("exit");
    note("exit reason=%s", d.shim_exit ? d.shim_exit : marker_stop ? "stop-marker" : stopping ? "sigterm"
                           : d.record.stopped ? "offers-stopped"
                                              : d.record.reason);
    snapshot(rc && marker_stop ? "stop-error" : "exit");
    return rc ? 1 : 0;
}
