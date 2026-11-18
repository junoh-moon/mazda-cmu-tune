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
#include <unistd.h>

enum phase { IDLE, WAIT_AP, WAIT_ARM, WRITE_START, OFFERED };
enum { QUERY_MS = 5000, FIRST_BUDGET_MS = WPP_PHONE_FIRST_MSG_TIMEOUT_MS - 1000 };
static struct {
    struct record record;
    struct wpp_hu hu;
    enum phase phase;
    int pty, owned, active, peer_data, fatal, connected_status, pending, retiring, end_pending,
        wired, ap_released;
    unsigned event_rows, suppressed, signals, lapses;
    int from_signal;
    unsigned device, freq;
    unsigned long cmd_seq, ended;
    int64_t seen, end_warn, first_deadline, arm_until, starting, next_lapse;
    const char *blocked;
    char path[32], serial[64], ip[16], mac[18], ssid[33], key[64];
    char shim_phase[16], shim_gen[64], ready[PATH_MAX], session[PATH_MAX], wired_gen[64];
} d;
static volatile sig_atomic_t stopping;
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

static int recover_shim(void)
{
    struct receiver s;
    if (shim_state(&s))
        return -1;
    /* At process recovery a previous writer may have died during listener IPC. */
    int64_t settle = wpp_now_ms() + 8000;
    while (!strcmp(s.state, "arming")) {
        if (wpp_now_ms() >= settle)
            return -1;
        poll(NULL, 0, 50);
        if (shim_state(&s))
            return -1;
    }
    char gen[sizeof s.gen];
    strcpy(gen, s.gen);
    unsigned long before = s.cmd_seq;
    if (shim_command("end\n")) {
        note("shim_end_unavailable");
        return -1;
    }
    int64_t end = wpp_now_ms() + 5500;
    do {
        if (!shim_state(&s)) {
            if (strcmp(s.gen, gen))
                return 0;
            if (s.cmd_seq > before && !strcmp(s.reply, "end") && !strcmp(s.state, "idle")) {
                note("shim_end_ack cleanup=%s", s.cleanup);
                return 0;
            }
        }
        poll(NULL, 0, 50);
    } while (wpp_now_ms() < end);
    note("shim_end_timeout");
    return -1;
}

static void stop_offers(const char *reason)
{
    if (d.record.stopped)
        return;
    if (!strcmp(reason, "bds-restarted") && mark_bds_restart(&d.record))
        note("bt_fail_write_failed errno=%d", errno);
    d.record.stopped = 1;
    snprintf(d.record.reason, sizeof d.record.reason, "%s", reason);
    persist();
    note("offers_stopped reason=%s", reason);
}

/* A phone deadline or hangup can precede the arm reply. Never overlap commands
   or let a late acknowledgement start an offer on the next phone connection. */
static void retire_offer(void)
{
    struct receiver s;
    if (!d.owned || shim_state(&s))
        return;
    if (!strcmp(s.gen, d.shim_gen)) {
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
            if (!strcmp(s.reply, "arm-refused:pin-failed"))
                stop_offers("pin-failed");
            if (strcmp(s.state, "idle") && !strcmp(s.serial, d.serial)) {
                if (shim_command("end\n"))
                    return;
                d.end_pending = 1;
                d.cmd_seq = s.cmd_seq;
                d.end_warn = wpp_now_ms() + 8000;
                return;
            }
        }
    }
    d.owned = d.pending = d.retiring = d.end_pending = 0;
}

static void finish(const char *reason, int failed)
{
    int offered = d.phase == OFFERED;
    if (d.active)
        resource_sample("wireless", 0);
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
        note("finish reason=%s failures=%u stopped=%u suppressed=%u signals=%u signal_seen=%u",
             reason, d.record.failures, d.record.stopped, d.suppressed, d.signals,
             d.record.signal_seen);
    else {
        d.lapses++;
        if (wpp_now_ms() >= d.next_lapse) {
            note("lapse reason=%s attempts=%u", reason, d.lapses);
            d.lapses = 0;
            d.next_lapse = wpp_now_ms() + 30000;
        }
    }
    d.active = 0;
    d.phase = IDLE;
    wpp_hu_on_disconnect(&d.hu);
    d.retiring = d.owned;
    if (d.retiring)
        retire_offer();
}

static void hangup(void)
{
    if (d.pty >= 0)
        close(d.pty);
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
    if (d.record.stopped || d.fatal || stopping)
        return;
    if (d.connected_status && !strcmp(d.path, e->path)) {
        struct pollfd old = {d.pty, 0, 0};
        if (poll(&old, 1, 0) < 1 || !(old.revents & (POLLHUP | POLLERR)))
            return;
    }
    hangup();
    if (d.record.stopped || d.fatal)
        return;
    d.blocked = NULL;
    d.seen = observed;
    d.from_signal = from_signal;
    d.device = e->device;
    d.connected_status = 1;
    strcpy(d.path, e->path);
    d.first_deadline = d.seen + FIRST_BUDGET_MS - (from_signal ? 0 : QUERY_MS);
    if (d.seen >= d.next_lapse)
        note("rfcomm source=%s device=%u status=%u", from_signal ? "signal" : "query", e->device,
             e->result);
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
    d.phase = WAIT_AP;
    strcpy(d.shim_phase, "idle");
    wpp_hu_init(&d.hu, NULL);
}

static void arm(void)
{
    struct receiver s;
    if (d.retiring) {
        d.blocked = "previous-arm-pending";
        return;
    }
    const char *blocked = shim_state(&s) ? "shim-unavailable" : shim_blocked(&s);
    if (blocked) {
        if (!strcmp(blocked, "pin-failed"))
            stop_offers(blocked);
        else if ((!d.blocked || strcmp(blocked, d.blocked)) && wpp_now_ms() >= d.next_lapse)
            note("admission_wait reason=%s", blocked);
        d.blocked = blocked;
        return;
    }
    d.blocked = NULL;
    if (ap_status(d.ip, d.mac, &d.freq)) {
        finish("ap-facts", 1);
        return;
    }
    if (wpp_now_ms() >= d.next_lapse)
        note("ap_ready ip=%s bssid=%s frequency=%u dhcp=up", d.ip, d.mac, d.freq);
    if (stopping || wpp_now_ms() >= d.first_deadline) {
        finish("ap-late", !stopping);
        return;
    }
    char cmd[100];
    snprintf(cmd, sizeof cmd, "arm bca:%u %s %u\n", d.device, d.ip, RECEIVER_PORT);
    if (shim_command(cmd)) {
        finish("shim-unavailable", 1);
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
        note("arm_pending device=%u", d.device);
}

static void receiver_tick(void)
{
    struct receiver s;
    if (shim_state(&s)) {
        finish("shim-state-unavailable", 1);
        return;
    }
    if (strcmp(d.shim_gen, s.gen)) {
        d.owned = 0;
        finish("shim-restarted", 1);
        return;
    }
    if (d.phase == WAIT_ARM) {
        if (s.cmd_seq == d.cmd_seq) {
            if (wpp_now_ms() >= d.arm_until)
                finish("arm-timeout", 1);
            return;
        }
        d.pending = 0;
        if (!strcmp(s.reply, "arm-refused:pin-failed"))
            stop_offers("pin-failed");
        if (s.cmd_seq != d.cmd_seq + 1 || strcmp(s.reply, "arm-ok")) {
            if (s.cmd_seq == d.cmd_seq + 1 && !strncmp(s.reply, "arm-refused:", 12))
                d.owned = 0;
            finish(d.record.stopped ? "quiesce" : s.reply, !d.record.stopped);
            return;
        }

        if (wpp_now_ms() > d.arm_until) {
            finish("arm-timeout", 1);
            return;
        }

        /* The AP can go away during the shim's synchronous listener setup. */
        char ip[16], mac[18];
        unsigned freq;
        if (ap_status(ip, mac, &freq) || strcmp(ip, d.ip) || strcmp(mac, d.mac) || freq != d.freq ||
            access(d.ready, F_OK)) {
            finish("ap-lost-before-offer", 1);
            return;
        }
        if (shim_state(&s) || strcmp(d.shim_gen, s.gen) || s.cmd_seq != d.cmd_seq + 1 ||
            strcmp(s.reply, "arm-ok") || strcmp(s.state, "armed") || strcmp(s.serial, d.serial) ||
            s.wired || s.teardown || strcmp(s.pin, "ok") || s.ended != d.ended) {
            finish("arm-ack-mismatch", 1);
            return;
        }
        if (!bds_same(&d.record)) {
            stop_offers("bds-restarted");
            finish("bds-restarted", 0);
            return;
        }
        if (wpp_now_ms() >= d.first_deadline || stopping) {
            finish("arm-late", !stopping);
            return;
        }
        struct wpp_ap ap = {d.ssid, d.key, d.mac, d.ip, RECEIVER_PORT, (uint16_t)d.freq};
        if (wpp_hu_set_ap(&d.hu, &ap, wpp_now_ms())) {
            finish("invalid-ap", 1);
            return;
        }
        wpp_hu_on_connect(&d.hu, d.seen);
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
    } else if (!strcmp(s.state, "active") && !d.active) {
        note("tcp_accepted source=active starting_to_active_ms=%lld",
             d.starting ? (long long)(wpp_now_ms() - d.starting) : -1LL);
        resource_sample("wireless", 1);
        d.active = 1;
        if (d.record.failures) {
            d.record.failures = 0;
            strcpy(d.record.reason, "active");
            persist();
        }
    }
}

static void session_tick(int revents, int check_shim)
{
    int64_t now = wpp_now_ms();
    if (d.retiring && check_shim)
        retire_offer();
    if (d.phase != OFFERED && (revents & (POLLHUP | POLLERR))) {
        hangup();
        return;
    }
    if (d.phase == IDLE) {
        /* The receiver ended, but BDS can still have a live RFCOMM master. */
        char buf[4096];
        if (revents & POLLIN) {
            ssize_t n = read(d.pty, buf, sizeof buf);
            if (!n || (n < 0 && errno != EAGAIN && errno != EINTR))
                hangup();
        }
        return;
    }
    if (d.phase != OFFERED && now >= d.first_deadline) {
        finish(d.phase == WAIT_AP ? (d.blocked ? d.blocked : "ap-late") : "first-frame-timeout", 1);
        return;
    }
    if (d.phase == WAIT_AP && !d.ap_released && !access(d.ready, F_OK))
        arm();
    if (d.phase >= WAIT_ARM && check_shim)
        receiver_tick();
    if (d.phase == WRITE_START) {
        /* Only StartRequest is queued here. Measure completion of its last
           write independently of any later WPP input, reply, or hangup. */
        const uint8_t *out;
        size_t len = wpp_hu_out_peek(&d.hu, &out);
        if (wpp_now_ms() >= d.first_deadline) {
            finish("first-frame-timeout", 1);
            return;
        }
        ssize_t n = write(d.pty, out, len);
        if (n > 0) {
            wpp_hu_out_consume(&d.hu, (size_t)n);
            if ((size_t)n == len) {
                int64_t written = wpp_now_ms();
                note("first_frame_ms=%lld pty_write_ms=%lld bca_observed_ms=%lld source=%s",
                     (long long)(written - d.seen), (long long)written, (long long)d.seen,
                     d.from_signal ? "signal" : "query");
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
    if (!d.active && now - d.seen >= 60000) {
        finish("tcp-timeout", 1);
        return;
    }
    struct wpp_hu_event ev;
    enum wpp_pty_status rc = wpp_pty_step(d.pty, &d.hu, 0);
    for (unsigned i = 0; i < WPP_TYPE_COUNT; i++)
        if (d.hu.cnt.rx[i])
            d.peer_data = 1;
    if (d.hu.framer.have)
        d.peer_data = 1;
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

static void observe_idle_shim(void)
{
    struct receiver s;
    if (shim_state(&s))
        return;
    if (!strcmp(s.pin, "failed"))
        stop_offers("pin-failed");
    if (d.wired && (!s.wired || strcmp(d.wired_gen, s.gen))) {
        resource_sample("wired", 0);
        d.wired = 0;
    }
    if (!d.wired && s.wired) {
        strcpy(d.wired_gen, s.gen);
        resource_sample("wired", 1);
        d.wired = 1;
    }
}

static int run(void)
{
    DBusConnection *bus = NULL;
    char owner[256] = "";
    int busfd = -1, worker_started = 0, ap_was_ready = 0, bus_attempts = 0;
    int64_t next_bus = 0, next_bds = 0, next_query = 0, boot = wpp_now_ms(), ap_until = 0;
    int last_query = INT_MIN, watch = -1, read_bus = 1;
    int64_t retry_after = 0, yielded = 0;
    while (!stopping && !d.fatal && (!d.record.stopped || d.pty >= 0)) {
        int64_t now = wpp_now_ms();
        int health = now >= next_bds;
        if (health) {
            next_bds = now + QUERY_MS;
            if (watch < 0)
                watch = watch_shim();
            observe_idle_shim();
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
            if (worker_started) {
                if (ap_down())
                    d.fatal = 1;
                worker_started = 0;
            }
            if (d.pty < 0)
                break;
        } else if (!worker_started && d.record.pid &&
                   (!d.ap_released ||
                    (d.phase == WAIT_AP && d.seen > yielded && d.seen >= retry_after))) {
            if (d.ap_released)
                retry_after = now + 60000;
            persist();
            if (d.fatal || ap_start()) {
                note("ap_launch_failed");
                break;
            }
            worker_started = 1;
            ap_was_ready = d.ap_released = 0;
            ap_until = now + 180000;
            note("ap_start bds=%ld start=%llu", d.record.pid, d.record.born);
        }
        if (worker_started) {
            int alive = (ap_log_fd() >= 0 && !health) || ap_worker_alive();
            int ready = !access(d.ready, F_OK);
            if (!alive || (!ready && (ap_was_ready || now >= ap_until))) {
                if (!d.ap_released) {
                    note("ap-unavailable offers=suspended");
                    if (d.phase != IDLE)
                        finish("ap-lost", 1);
                    d.ap_released = 1;
                    yielded = now;
                }
                if (!alive)
                    worker_started = 0;
                else if (now >= ap_until && !ap_was_ready) {
                    if (ap_down())
                        d.fatal = 1;
                    worker_started = 0;
                }
            } else if (ready)
                ap_was_ready = 1;
        }
        if (d.record.pid && !bus && now >= next_bus) {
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
        if ((d.record.stopped && d.pty < 0) || d.fatal || stopping)
            break;
        int wait = QUERY_MS;
        if (d.phase == WAIT_AP || (watch < 0 && (d.phase != IDLE || d.retiring)))
            wait = 180;
        /* Keep both phone deadlines independent of notification delivery. */
        int64_t until = next_bds;
        if (d.phase != IDLE && d.phase != OFFERED && d.first_deadline < until)
            until = d.first_deadline;
        if (d.phase == WAIT_ARM && d.arm_until < until)
            until = d.arm_until;
        if (d.phase == OFFERED && !d.active) {
            int64_t timer = wpp_hu_next_deadline_ms(&d.hu, now);
            if (timer >= 0 && now + timer < until)
                until = now + timer;
            if (d.seen + 60000 < until)
                until = d.seen + 60000;
        }
        if (!bus && d.record.pid && next_bus < until)
            until = next_bus;
        if (bus && d.phase == IDLE && next_query < until)
            until = next_query;
        int64_t left = until - wpp_now_ms();
        if (left < wait)
            wait = left <= 0 ? 0 : (int)left;
        const uint8_t *out;
        short pty_events = d.phase == OFFERED || d.phase == IDLE ? POLLIN : 0;
        if (d.phase >= WRITE_START && wpp_hu_out_peek(&d.hu, &out))
            pty_events |= POLLOUT;
        struct pollfd f[] = {{busfd, POLLIN, 0},
                             {d.pty, pty_events, 0},
                             {ap_log_fd(), POLLIN, 0},
                             {watch, POLLIN, 0}};
        int rc = poll(f, 4, backlog ? 0 : wait);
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
            observe_idle_shim();
        }
        if (d.record.stopped && d.phase != IDLE)
            finish("quiesce", 0);
        if (!stopping)
            session_tick(f[1].revents, watch < 0 || f[3].revents || !rc || health);
    }
    if (d.phase != IDLE)
        finish(stopping ? "sigterm" : "quiesce", 0);
    int64_t until = wpp_now_ms() + 8000;
    while (d.retiring && wpp_now_ms() < until) {
        retire_offer();
        if (d.retiring)
            poll(NULL, 0, 100);
    }
    if (d.retiring)
        note("arm_cleanup_unknown");
    if (watch >= 0)
        close(watch);
    bus_close(bus);
    return d.fatal ? -1 : 0;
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
    if (storage_open(&d.record)) {
        perror("waa: private storage/lock/state");
        return 1;
    }
    note("startup boot=%s failures=%u stopped=%u signal_seen=%u", d.record.boot, d.record.failures,
         d.record.stopped, d.record.signal_seen);
    struct receiver s;
    /* A daemon may have died between enqueueing arm and its ack. Also place an
       end fence on restart while idle so an outstanding arm cannot survive
       recovery. */
    if (!shim_state(&s) && ((d.record.pid && !d.record.stopped) || strcmp(s.state, "idle"))) {
        if (recover_shim())
            d.fatal = 1;
        if (!d.fatal)
            note("recovered");
    }
    if (ap_down())
        return 1;
    if (d.record.stopped || d.fatal)
        return d.fatal ? 1 : 0;
    struct stat marker;
    if (!lstat("bt-fail", &marker) || errno != ENOENT) {
        note("offers_suspended reason=bt-fail");
        return 0;
    }
    if (credentials(d.ssid, d.key)) {
        note("credentials-unavailable");
        return 1;
    }
    if (snprintf(d.ready, sizeof d.ready, "%s/ready", setting("WAA_AP_RUN", "/var/run/waa-ap")) >=
        (int)sizeof d.ready)
        return 1;
    if (snprintf(d.session, sizeof d.session, "%s/session",
                 setting("WAA_AP_RUN", "/var/run/waa-ap")) >= (int)sizeof d.session)
        return 1;
    unlink(d.session);
    int rc = run();
    if (ap_down())
        rc = -1;
    note("exit reason=%s", stopping           ? "sigterm"
                           : d.record.stopped ? "offers-stopped"
                                              : d.record.reason);
    return rc ? 1 : 0;
}
