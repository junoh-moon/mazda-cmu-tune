#define _GNU_SOURCE
#include "daemon.h"
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

enum phase { IDLE, WAIT_AP, WAIT_ARM, OFFERED };
enum { QUERY_MS = 5000, FIRST_BUDGET_MS = WPP_PHONE_FIRST_MSG_TIMEOUT_MS - 1000 };
static struct {
    struct record record;
    struct wpp_hu hu;
    enum phase phase;
    int pty, owned, active, first, peer_data, fatal, teardown_wait, saw_hup, connected_status;
    unsigned event_rows, suppressed;
    unsigned device, freq;
    unsigned long cmd_seq, ended;
    int64_t seen, first_deadline, arm_until, next_shim;
    char path[32], serial[64], ip[16], mac[18], ssid[33], key[64];
    char shim_phase[16], shim_gen[64], ready[PATH_MAX];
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

static int release_shim(void)
{
    struct receiver s;
    int have = shim_state(&s) == 0;
    if (have && d.owned && strcmp(s.gen, d.shim_gen)) {
        note("shim_end_skipped reason=shim-restarted");
        return 0;
    }
    unsigned long before = have ? s.cmd_seq : 0;
    if (shim_command("end\n")) {
        note("shim_end_unavailable");
        return -1;
    }
    int64_t end = wpp_now_ms() + 5500;
    do {
        if (!shim_state(&s) && s.cmd_seq > before && !strcmp(s.reply, "end") &&
            !strcmp(s.state, "idle")) {
            note("shim_end_ack");
            return 0;
        }
        poll(NULL, 0, 50);
    } while (wpp_now_ms() < end);
    note("shim_end_timeout");
    return -1;
}

static void finish(const char *reason, int failed)
{
    if (d.pty >= 0) {
        close(d.pty);
        d.pty = -1;
    }
    wpp_hu_on_disconnect(&d.hu);
    if (d.owned && release_shim())
        d.fatal = 1;
    d.phase = IDLE;
    d.owned = 0;
    if (failed) {
        d.record.failures++;
        snprintf(d.record.reason, sizeof d.record.reason, "%s", reason);
        if (d.record.failures >= FAILURE_LIMIT)
            d.record.stopped = 1;
        persist();
    }
    note("finish reason=%s failures=%u stopped=%u suppressed=%u", reason, d.record.failures,
         d.record.stopped, d.suppressed);
}

static void hangup(void)
{
    if (d.phase == IDLE)
        return;
    d.saw_hup = 1;
    if (d.active)
        finish("rfcomm-closed-active", 0);
    else if (d.peer_data)
        finish("pty-drop", 1);
    else
        finish("probe", 0);
}

static void bca_status(const struct bca_event *e, int from_signal)
{
    if (d.record.stopped || d.fatal || stopping)
        return;
    if (e->status != 3) {
        if (e->status != 2 && (!e->device || e->device == d.device) &&
            (!e->path[0] || !strcmp(d.path, e->path))) {
            hangup();
            d.connected_status = 0;
            d.path[0] = 0;
        }
        return;
    }
    if (d.connected_status && !strcmp(d.path, e->path) && e->device == d.device &&
        !(from_signal && d.saw_hup))
        return;
    if (d.phase != IDLE)
        finish("link-replaced", !d.active && d.peer_data);
    if (d.record.stopped || d.fatal)
        return;
    d.saw_hup = 0;
    d.seen = wpp_now_ms();
    d.device = e->device;
    d.connected_status = 1;
    strcpy(d.path, e->path);
    d.first_deadline = d.seen + FIRST_BUDGET_MS - (from_signal ? 0 : QUERY_MS);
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
            d.saw_hup = 1;
            finish("probe-path-gone", 0);
        } else
            finish("pty-stat", 1);
        return;
    }
    if (st.st_uid != geteuid() || !S_ISCHR(st.st_mode) || major(st.st_rdev) < 136 ||
        major(st.st_rdev) > 143 || (d.pty = wpp_pty_open(e->path)) < 0) {
        finish("pty-open", 1);
        return;
    }
    d.active = d.first = d.peer_data = 0;
    d.teardown_wait = 0;
    d.event_rows = d.suppressed = 0;
    d.next_shim = 0;
    d.phase = WAIT_AP;
    snprintf(d.serial, sizeof d.serial, "WAA-BCA%u", e->device);
    strcpy(d.shim_phase, "idle");
    wpp_hu_init(&d.hu, NULL);
}

static void arm(void)
{
    struct receiver s;
    if (shim_state(&s)) {
        finish("shim-unavailable", 1);
        return;
    }
    const char *blocked = shim_blocked(&s);
    if (blocked) {
        if (s.teardown) {
            if (!d.teardown_wait)
                note("%s", blocked);
            d.teardown_wait = 1;
        } else
            finish(blocked, 1);
        return;
    }
    if (ap_status(d.ip, d.mac, &d.freq)) {
        finish("ap-facts", 1);
        return;
    }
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
    d.owned = 1; /* includes a command in flight: FIFO order makes end follow it */
    strcpy(d.shim_gen, s.gen);
    d.cmd_seq = s.cmd_seq;
    d.ended = s.ended;
    d.arm_until = wpp_now_ms() + 5000;
    d.phase = WAIT_ARM;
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
        if (s.cmd_seq != d.cmd_seq + 1 || strcmp(s.reply, "arm-ok")) {
            if (s.cmd_seq == d.cmd_seq + 1 && !strncmp(s.reply, "arm-refused:", 12))
                d.owned = 0;
            finish(s.reply, 1);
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
            d.record.stopped = 1;
            finish("bds-restarted", 1);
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
        d.phase = OFFERED;
    }
    if (strcmp(s.state, d.shim_phase)) {
        note("shim=%s ended=%lu detail=%s", s.state, s.ended, s.detail);
        strcpy(d.shim_phase, s.state);
        if (!strcmp(s.state, "starting"))
            note("tcp_accepted source=starting");
    }
    if (s.ended != d.ended || !strcmp(s.state, "idle")) {
        d.owned = 0;
        d.saw_hup = 1;
        note("shim_ended reason=%s detail=%s", s.last_end, s.detail);
        finish(s.last_end, !d.active);
    } else if (strcmp(s.serial, d.serial)) {
        d.owned = 0;
        finish("shim-identity-changed", 1);
    } else if (!strcmp(s.state, "active") && !d.active) {
        note("tcp_accepted source=active");
        d.active = 1;
        if (d.record.failures) {
            d.record.failures = 0;
            strcpy(d.record.reason, "active");
            persist();
        }
    }
}

static void session_tick(int revents)
{
    if (d.phase == IDLE)
        return;
    int64_t now = wpp_now_ms();
    if (d.phase != OFFERED && (revents & (POLLHUP | POLLERR))) {
        hangup();
        return;
    }
    if (!d.first && now >= d.first_deadline) {
        finish(d.teardown_wait      ? "teardown-timeout"
               : d.phase == WAIT_AP ? "ap-late"
                                    : "first-frame-timeout",
               1);
        return;
    }
    if (d.phase == WAIT_AP && !access(d.ready, F_OK))
        arm();
    if (d.phase >= WAIT_ARM && now >= d.next_shim) {
        receiver_tick();
        d.next_shim = now + 180;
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
    if (rc == WPP_PTY_OK && !d.first && !d.hu.out_len) {
        d.first = 1;
        note("first_frame_ms=%lld", (long long)(wpp_now_ms() - d.seen));
    }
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

static int run(void)
{
    DBusConnection *bus = NULL;
    char owner[256] = "";
    int busfd = -1, worker_started = 0, ap_was_ready = 0, bus_attempts = 0;
    int64_t next_bus = 0, next_bds = 0, next_query = 0, boot = wpp_now_ms(), ap_until = 0;
    int last_query = INT_MIN;
    while (!stopping && !d.fatal && !d.record.stopped) {
        int64_t now = wpp_now_ms();
        if (now >= next_bds) {
            next_bds = now + 2000;
            if (d.record.pid && !bds_same(&d.record)) {
                d.record.stopped = 1;
                strcpy(d.record.reason, "bds-restarted");
                persist();
                note("bds-restarted pid=%ld", d.record.pid);
                break;
            }
            if (!d.record.pid && !bds_find(&d.record)) {
                if (now - boot >= 60000) {
                    note("bds_config_missing");
                    break;
                }
            } else if (!worker_started) {
                persist();
                if (d.fatal || ap_start()) {
                    note("ap_launch_failed");
                    break;
                }
                worker_started = 1;
                ap_until = now + 180000;
                note("ap_start bds=%ld start=%llu", d.record.pid, d.record.born);
            }
        }
        if (worker_started) {
            if (!ap_worker_alive()) {
                note("ap-unavailable");
                if (d.phase != IDLE)
                    finish("ap-worker-exit", 1);
                break;
            }
            if (!access(d.ready, F_OK))
                ap_was_ready = 1;
            else if (ap_was_ready || now >= ap_until) {
                note("ap_lost_or_timed_out");
                if (d.phase != IDLE)
                    finish("ap-lost", 1);
                break;
            }
        }
        if (d.record.pid && !bus && now >= next_bus) {
            bus = bus_open(setting("WAA_HMI_BUS", "unix:path=/tmp/dbus_hmi_socket"));
            if (bus && dbus_connection_get_unix_fd(bus, &busfd)) {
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
            if (!dbus_connection_read_write(bus, 0)) {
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
                    d.connected_status = 0;
                    d.path[0] = 0;
                } else if (rc > 0)
                    bca_status(&e, 1);
                backlog = i == 31;
            }
            if (d.phase == IDLE && now >= next_query && !d.record.stopped) {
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
        if (d.record.stopped || d.fatal || stopping)
            break;
        int wait = d.phase == IDLE ? 2000 : 180;
        int64_t until = next_bds;
        if (!bus && d.record.pid && next_bus < until)
            until = next_bus;
        if (bus && d.phase == IDLE && next_query < until)
            until = next_query;
        int64_t left = until - wpp_now_ms();
        if (left < wait)
            wait = left <= 0 ? 0 : (int)left;
        const uint8_t *out;
        short pty_events = d.phase == OFFERED ? POLLIN : 0;
        if (d.phase == OFFERED && wpp_hu_out_peek(&d.hu, &out))
            pty_events |= POLLOUT;
        struct pollfd f[] = {{busfd, POLLIN, 0}, {d.pty, pty_events, 0}, {ap_log_fd(), POLLIN, 0}};
        int rc = poll(f, 3, backlog ? 0 : wait);
        if (rc < 0 && errno != EINTR) {
            note("poll_failed errno=%d", errno);
            break;
        }
        if (f[2].revents)
            ap_logs();
        if (!stopping)
            session_tick(f[1].revents);
    }
    if (d.phase != IDLE)
        finish(stopping ? "sigterm" : "quiesce", 0);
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
    note("startup boot=%s failures=%u stopped=%u", d.record.boot, d.record.failures,
         d.record.stopped);
    struct receiver s;
    /* A daemon may have died between enqueueing arm and its ack. Also place an end
       fence on restart while idle so an outstanding arm cannot survive recovery. */
    if (!shim_state(&s) && ((d.record.pid && !d.record.stopped) || strcmp(s.state, "idle"))) {
        if (release_shim())
            d.fatal = 1;
        if (!d.fatal)
            note("recovered");
    }
    if (ap_down())
        return 1;
    if (d.record.stopped || d.fatal)
        return d.fatal ? 1 : 0;
    if (credentials(d.ssid, d.key)) {
        note("credentials-unavailable");
        return 1;
    }
    if (snprintf(d.ready, sizeof d.ready, "%s/ready", setting("WAA_AP_RUN", "/var/run/waa-ap")) >=
        (int)sizeof d.ready)
        return 1;
    int rc = run();
    if (ap_down())
        rc = -1;
    note("exit reason=%s", stopping ? "sigterm" : d.record.reason);
    return rc ? 1 : 0;
}
