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
enum { END_KIB = 100 * 1024, TCP_CONNECT_MS = 32000, NO_ACCEPT_MS = 36000 + TCP_CONNECT_MS };
static struct {
    struct record record;
    struct wpp_hu hu;
    enum phase phase;
    pid_t recovery;
    int pty, owned, active, peer_data, fatal, connected_status, pending, retiring, end_pending,
        wired, ap_released;
    unsigned event_rows, suppressed, signals, lapses;
    int from_signal, writing_hold, start_started, joined, hold_only;
    int fallback_checked;
    unsigned offer_device;
    int64_t connected_at, activation_due;
    size_t start_left;
    uint32_t prior_rx[WPP_TYPE_COUNT];
    int64_t held, offered_at, no_accept_until, retry_arm, next_wireless, next_wired;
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
static DBusConnection *bus;
static char owner[256];
static volatile sig_atomic_t stopping;
static int marker_stop, overflow_seen, pin_latched, bds_latched;
static int64_t next_snapshot;

static int snapshot(const char *event)
{
    int rc = snapshot_save(d.record.boot, event, d.ssid, d.key);
    if (rc)
        note("snapshot_write_failed errno=%d", errno);
    next_snapshot = wpp_now_ms() + SAMPLE_MS;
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

static void stop_offers(const char *reason)
{
    if (!strcmp(reason, "pin-failed") && !pin_latched) {
        disable_next(reason);
        pin_latched = 1;
    }
    if (!strcmp(reason, "bds-restarted") && !bds_latched) {
        bds_latched = 1;
        if (mark_bds_restart(&d.record)) {
            note("bt_fail_write_failed errno=%d", errno);
            disable_next("bt-fail-write-failed");
        } else
            note("bt_fail_marker=present");
    }
    if (d.record.stopped)
        return;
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
    d.active = d.joined = d.fallback_checked = 0;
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
        if (d.held)
            note("rfcomm_down held_link_ms=%lld offered=%d %s",
                 (long long)(wpp_now_ms() - d.held), !!d.offered_at, pre_offer());
        close(d.pty);
    }
    d.pty = -1;
    listen_dial(0);
    d.connected_status = 0;
    if (d.phase == OFFERED) {
        receiver_tick(); /* Accept and BCA disconnect can be ready in the same poll. */
        if (d.phase == OFFERED && (d.starting || d.connected_at || d.joined)) {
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
    static unsigned last_zero;
    static int refused_zero;
    if (!e->device) {
        if (!refused_zero || last_zero != e->status)
            note("bca_refused reason=zero-device status=%u", e->status);
        refused_zero = 1;
        last_zero = e->status;
        return;
    }
    refused_zero = 0;
    if (e->status != 3) {
        if (e->status == 6 && e->device == d.device &&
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
    int live = d.phase == OFFERED;
    d.held = d.retry_arm = 0;
    if (!live)
        d.offered_at = 0;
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
    d.offer_device = d.device;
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

/* Profile 1 is the stock LEVEL2 Handsfree service. Check the original
   offer's handle, even when another RFCOMM channel now occupies the PTY. */
static int handsfree_connected(void)
{
    if (!bus || !*owner)
        return 0;
    DBusMessage *m = dbus_message_new_method_call(owner, "/com/jci/bca", "com.jci.bca",
                                                  "QueryConnectStatus");
    dbus_uint32_t profile = 1;
    if (!m)
        return 0;
    if (!dbus_message_append_args(m, DBUS_TYPE_UINT32, &profile, DBUS_TYPE_INVALID)) {
        dbus_message_unref(m);
        return 0;
    }
    DBusMessage *r = bus_call(bus, m);
    int ok = 0;
    if (r && dbus_message_has_sender(r, owner) && dbus_message_has_signature(r, "(iiii(ay))")) {
        DBusMessageIter top, it;
        dbus_int32_t fields[4];
        dbus_message_iter_init(r, &top);
        dbus_message_iter_recurse(&top, &it);
        for (unsigned i = 0; i < 4; i++) {
            dbus_message_iter_get_basic(&it, &fields[i]);
            dbus_message_iter_next(&it);
        }
        ok = fields[0] == 1 && fields[1] == 3 && fields[2] > 0 &&
             (unsigned)fields[2] == d.offer_device && fields[3] == 0;
    }
    if (r)
        dbus_message_unref(r);
    return ok;
}

static void observe_activation(const struct receiver *s)
{
    int64_t now = wpp_now_ms();
    if (!d.connected_at) {
        d.connected_at = now;
        d.activation_due = now + 5000;
        note("tcp_accepted source=active starting_to_active_ms=%lld",
             d.starting ? (long long)(now - d.starting) : -1LL);
    }
    if (s->activated == 1 || s->activated < 0) {
        if (s->activated == 1)
            note("projection_activated connected_ms=%lld", (long long)(now - d.connected_at));
        d.active = 1;
        d.activation_due = 0;
        resource_sample("wireless", SAMPLE_ACTIVE);
        d.next_wireless = now + SAMPLE_MS;
        if (d.record.failures) {
            d.record.failures = 0;
            strcpy(d.record.reason, "active");
            persist();
        }
        return;
    }
    if (now < d.activation_due)
        return;
    if (d.fallback_checked) {
        finish("activation-timeout", 1);
        return;
    }
    d.fallback_checked = 1;
    d.activation_due = now + 10000;
    if (s->pairreq != 0 || s->wired || s->teardown)
        return;
    if (!handsfree_connected()) {
        note("activation_fallback skipped=handsfree-peer-unconfirmed connected_ms=%lld",
             (long long)(wpp_now_ms() - d.connected_at));
        return;
    }
    /* The bounded BCA call can overlap an end, a pairing request or a USB attach. */
    struct receiver latest;
    if (shim_state(&latest) || strcmp(latest.gen, s->gen) || strcmp(latest.serial, s->serial) ||
        latest.ended != s->ended || strcmp(latest.state, "active") || latest.pairreq != 0 ||
        latest.activated != 0 || latest.wired || latest.teardown || latest.retired ||
        latest.overflow || latest.stalled || strcmp(latest.pin, "ok") || stopping)
        return;
    DBusMessage *m = dbus_message_new_method_call("com.jci.aapa", "/com/jci/aapa", "com.jci.aapa",
                                                  "BTPairingResult");
    dbus_bool_t paired = TRUE;
    int sent = 0;
    if (m) {
        dbus_message_set_auto_start(m, FALSE);
        dbus_message_set_no_reply(m, TRUE);
        sent = dbus_message_append_args(m, DBUS_TYPE_BOOLEAN, &paired, DBUS_TYPE_INVALID) &&
               dbus_connection_send(bus, m, NULL);
        dbus_message_unref(m);
        dbus_connection_read_write(bus, 0);
    }
    note("activation_fallback sent=%d connected_ms=%lld", sent, (long long)(wpp_now_ms() - d.connected_at));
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
        d.owned = !terminal(&s) && !strcmp(s.serial, d.serial);
        note("shim_ended reason=%s detail=%s", s.last_end, s.detail);
        finish(s.last_end, !d.active && strcmp(s.last_end, "usb-aa-attach"));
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
    if (d.pty < 0 && d.phase != OFFERED)
        return;
    if (d.hold_only && d.pty >= 0 && !d.held && now >= d.first_deadline) {
        note("redial_hold_timeout since_seen_ms=%lld", (long long)(now - d.seen));
        hangup();
        d.writing_hold = 0;
        d.connected_status = 1; /* Ignore repeats until BCA reports a disconnect. */
    }
    if (d.pty >= 0 && (d.phase <= WRITE_START || d.hold_only) && !d.hu.ap_ready && !d.held && !d.start_started &&
        (d.writing_hold || d.record.stopped || d.recovery || d.phase == IDLE || d.blocked ||
         access(d.ready, F_OK) || now - d.seen >= HOLD_AFTER_MS)) {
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
                d.no_accept_until = written + NO_ACCEPT_MS;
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
    if (!d.starting && !d.connected_at && now >= d.no_accept_until) {
        finish("tcp-timeout", 1);
        return;
    }
    if (d.pty < 0)
        return;
    if (d.hold_only) {
        char discard[512];
        if ((revents & (POLLHUP | POLLERR)) ||
            ((revents & POLLIN) && read(d.pty, discard, sizeof discard) == 0))
            hangup();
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
        if (ev.type == WPP_EV_PHONE_STATUS && ev.msg_type == WPP_CONNECT_STATUS &&
            ev.has_value && ev.value == 0 && !d.joined) {
            d.joined = 1;
            /* Provisioning is complete. Allow all three socket attempts from
               this observed edge; repeated status frames cannot extend it. */
            d.no_accept_until = now + TCP_CONNECT_MS;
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

static int radio_boot_ready(void)
{
    char path[PATH_MAX];
    const char *var = setting("WAA_VAR_RUN", "/var/run");
    const char *markers[] = {"start_wifi_ready", "start_network_ready"};
    for (unsigned i = 0; i < sizeof markers / sizeof markers[0]; i++)
        if (snprintf(path, sizeof path, "%s/%s", var, markers[i]) >= (int)sizeof path ||
            access(path, F_OK))
            return 0;
    return !access(setting("WAA_BLM_BOOT", "/tmp/blmnms_bootjdg"), F_OK);
}

static int frozen_exit(void);

static int run(void)
{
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
    int prior_unfinished = d.record.pid && !frozen_exit();
    pid_t parent = getpid();
    d.recovery = fork();
    if (d.recovery < 0)
        return -1;
    if (!d.recovery) {
        struct receiver s;
        int down_failed = ap_down();
        int failed = 0;
        if (!shim_state(&s) && !strcmp(s.pin, "ok") &&
            ((prior_unfinished && !listen_pending(s.gen)) || strcmp(s.state, "idle"))) {
            failed = recover_shim(parent);
            if (!failed)
                note("recovered");
        }
        _exit(down_failed || failed ? 1 : 0);
    }
    int net = address_watch();
    int64_t next_memory = 0;
    int cleaning_worker = 0;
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
                if (cleaning_worker)
                    ap_until = now + 500;
                if (!WIFEXITED(status) || WEXITSTATUS(status)) {
                    note("ap_or_shim_cleanup_failed");
                    d.fatal = 1;
                    break;
                }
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
            if (d.record.pid && !bds_latched && !bds_same(&d.record))
                stop_offers("bds-restarted");
            if (!d.record.pid && !d.record.stopped && !bds_find(&d.record) && now - boot >= 60000) {
                note("bds_config_missing");
                break;
            }
        }
        if (d.record.stopped) {
            if (d.phase != IDLE)
                finish("quiesce", 0);
        } else if (!d.recovery && !cleaning_worker && !worker_started && d.record.pid &&
                   (!d.ap_released || (d.phase == WAIT_AP && !d.retiring && !d.wired)) &&
                   now >= next_memory) {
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
            if (!alive || d.record.stopped || (!ready && (ap_was_ready || now >= ap_until))) {
                int waiting = d.phase == WAIT_AP ||
                              (d.phase >= WAIT_ARM && d.phase <= WRITE_START && !d.start_started);
                note("ap-unavailable offers=suspended");
                snapshot("ap-unavailable");
                if (d.phase != IDLE && d.phase != WAIT_AP)
                    finish("ap-lost", 1);
                d.ap_released = 1;
                if (!d.record.stopped) {
                    if (d.record.radio == AP_RETRY_USED)
                        stop_offers("ap-retry-exhausted");
                    else {
                        d.record.radio = AP_WAIT_DIAL;
                        persist();
                        if (waiting && d.pty >= 0)
                            d.phase = WAIT_AP;
                        note("ap_retry requires=eligible-dial remaining=1");
                    }
                }
                /* A dead supervisor can leave the guard holding the session
                   lock. Journal cleanup must finish before either retry or exit. */
                worker_started = 0;
                d.recovery = fork();
                if (!d.recovery)
                    _exit(ap_release_journal() ? 1 : 0);
                if (d.recovery < 0) {
                    d.recovery = 0;
                    d.fatal = 1;
                    worker_started = 1; /* final synchronous cleanup */
                    break;
                }
                cleaning_worker = 1;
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
        if ((!cleaning_worker && (d.recovery || (d.phase == WAIT_AP && !d.ap_released))) || (watch < 0 && (d.phase != IDLE || d.retiring)))
            wait = 180;
        /* Keep both phone deadlines independent of notification delivery. */
        int64_t until = next_bds;
        if (cleaning_worker && !d.recovery && ap_until < until)
            until = ap_until;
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
        if (d.pty >= 0 && !d.held && !d.writing_hold && (d.phase <= WRITE_START || d.hold_only) && !d.hu.ap_ready &&
            !d.start_started && d.seen + HOLD_AFTER_MS < until)
            until = d.seen + HOLD_AFTER_MS;
        if (!d.held && ((d.phase == WRITE_START && d.hu.ap_ready) ||
                        (d.hold_only && d.pty >= 0)) && d.first_deadline < until)
            until = d.first_deadline;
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
    if (net >= 0)
        close(net);
    if (watch >= 0)
        close(watch);
    bus_close(bus);
    hangup();
    if (d.recovery) {
        int status;
        pid_t child;
        do {
            child = waitpid(d.recovery, &status, 0);
        } while (child < 0 && errno == EINTR);
        if (child < 0 || !WIFEXITED(status) || WEXITSTATUS(status))
            d.fatal = 1;
    }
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
    if (argc > 1 && !strcmp(argv[1], "--ap-guard"))
        return ap_guard(argc, argv);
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
    if (evidence) {
        close(4);
        unsetenv("WAA_STARTUP_FD");
    }
    note("startup boot=%s failures=%u stopped=%u signal_seen=%u build=%s", d.record.boot,
         d.record.failures, d.record.stopped, d.record.signal_seen, build_id());
    startup_rows();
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
            if (snapshot(rc || pending ? "stop-error" : "exit"))
                rc = -1;
        }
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
    if (snapshot(rc ? "stop-error" : "exit"))
        rc = -1;
    return rc ? 1 : 0;
}
