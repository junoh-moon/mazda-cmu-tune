/* Automatic Bluetooth ACL Sniff control for wireless Android Auto.

   The stock stack keeps the seven ACL entries in /jci/lib/libbluego.so (calllink.c). During a wireless
   session a phone can stay in Active mode (0) for the whole drive, with a high transmit-expiry rate and
   more short video gaps. This module watches the stock snapshot and asks the stock BDS service to enter
   Sniff (mode 2) when Active has persisted and every safety condition holds. It only reads call state from
   the stock BTHF CallStatus signal (the three integers, never the two call-number arrays).

   Safety is fail-closed: a call, an HFP departure/reconnect, a reopened phone profile, an HMI bus/owner
   change, a sample gap or an ACL identity/link change is remembered as a hazard even when it returns to a
   safe value between the one-second checks. No command is sent while a hazard is inside the safe window.
   If Sniff was requested and a hazard appears, one release (value 0) is sent later only when the same
   link is safe again. The module never retries a request whose reply was timed out (sent=unknown) and it
   never sends while the service bus or HMI bus has pending input. */
#define _GNU_SOURCE
#include "daemon.h"
#include <stdio.h>
#include <string.h>

enum {
    BT_ACTIVE_HOLD_MS = 60000,
    BT_SAFE_HOLD_MS = 30000,
    BT_CONFIRM_MS = 10000,
    BT_RETRY_MS = 60000,
    BT_GAP_ABORT_MS = 3000,
    BT_REWAKE_MS = 6000,
    BT_ON_MIN_INTERVAL_MS = 30000,
    BT_MAX_FAILURES = 3,
    BT_MAX_ATTEMPTS = 3,
    BT_HFP_STABLE_MS = 180000,
    BT_A2DP_CLOSED_MS = 15000
};

enum phase { P_IDLE, P_WAIT_ON, P_ON, P_RESTORE };

static struct {
    int started, enabled, done, no_request;
    long long session_at, last_tick_at, last_hazard_at, active_since, phase_at, next_attempt_at;
    long long req_at, off_retry_at, last_on_at, confirm_at;
    long long last_state_at, state_minute_at;
    enum phase phase;
    int attempts, off_attempts, failures, streak, state_changes;
    int req_slot, req_epoch;
    long req_pid;
    unsigned long long req_born;
    int link_epoch, have_seen, seen_slot, seen_pid;
    unsigned long long seen_born;
    char last_state[192];
} s;

/* Stock BCA service status: 0 HFP(1), 1 A2DP(2), 2 PBAP(4), 3 MAP(6), 4 ours(16). -1 unknown. */
static int svc[5] = {-1, -1, -1, -1, -1};
static long long svc_at[5], closed_since[5];
/* Stock BTHF CallStatus signal fields: seen=0 until first signal; all zero is the only safe state. */
static int bthf_seen, bthf_state, bthf_c1, bthf_c2;

static int svc_idx(unsigned service)
{
    switch (service) {
    case 1: return 0;
    case 2: return 1;
    case 4: return 2;
    case 6: return 3;
    case 16: return 4;
    default: return -1;
    }
}

static int closed_status(int idx)
{
    return idx >= 1 && idx <= 3 && (svc[idx] == 6 || svc[idx] == 7);
}

static void mark_hazard(long long now)
{
    if (!s.started)
        return;
    s.last_hazard_at = now;
    s.active_since = 0;
}

void btsniff_reset(void)
{
    memset(&s, 0, sizeof s);
    s.req_slot = -1;
    for (unsigned i = 0; i < 5; i++)
        svc[i] = -1, svc_at[i] = closed_since[i] = 0;
    bthf_seen = bthf_state = bthf_c1 = bthf_c2 = 0;
}

void btsniff_session_start(long long now)
{
    s.enabled = strcmp(setting("WAA_BT_SNIFF", "1"), "0") != 0;
    s.started = 1;
    s.done = 0;
    s.no_request = 0;
    s.session_at = now;
    s.last_tick_at = 0;
    s.last_hazard_at = 0;
    s.active_since = 0;
    s.phase_at = 0;
    s.next_attempt_at = 0;
    s.req_at = 0;
    s.off_retry_at = 0;
    s.phase = P_IDLE;
    s.attempts = 0;
    s.off_attempts = 0;
    s.failures = 0;
    s.last_on_at = 0;
    s.confirm_at = 0;
    s.streak = 0;
    s.req_slot = -1;
    s.req_pid = 0;
    s.req_born = 0;
    s.req_epoch = 0;
    s.link_epoch = s.link_epoch + 1; /* a new session never inherits the previous link generation */
    s.have_seen = 0;
    s.last_state_at = 0;
    s.state_minute_at = 0;
    s.state_changes = 0;
    s.last_state[0] = 0;
}

void btsniff_session_end(long long now)
{
    if (!s.started)
        return;
    if (s.enabled && s.phase != P_IDLE)
        note("bt_sniff phase=end state=%d at_ms=%lld", (int)s.phase, now - s.session_at);
    s.started = 0;
    s.phase = P_IDLE;
    s.last_tick_at = 0;
    s.active_since = 0;
}

void btsniff_bca(long long now, unsigned service, unsigned status)
{
    int i = svc_idx(service);
    if (i < 0)
        return;
    int prev = svc[i];
    int unsafe = 0;
    if (i == 0) {
        if (status == 3) {
            if (prev != 3 || !svc_at[0]) {
                if (s.started && prev != -1)
                    unsafe = 1; /* HFP came back after a departure */
                svc_at[0] = now;
            }
        } else {
            if (s.started)
                unsafe = 1;
            svc_at[0] = 0;
        }
    } else if (i >= 1 && i <= 3) {
        if (status == 6 || status == 7) {
            if (!closed_status(i))
                closed_since[i] = now;
            if (s.started && prev != -1 && prev != 6 && prev != 7)
                unsafe = 1; /* a phone profile reopened and closed again */
        } else {
            if (s.started)
                unsafe = 1;
            closed_since[i] = 0;
        }
    }
    if (unsafe)
        mark_hazard(now);
    svc[i] = (int)status;
}

void btsniff_bthf(long long now, unsigned state, unsigned call1, unsigned call2)
{
    int changed = !bthf_seen || bthf_state != (int)state || bthf_c1 != (int)call1 || bthf_c2 != (int)call2;
    bthf_seen = 1;
    bthf_state = (int)state;
    bthf_c1 = (int)call1;
    bthf_c2 = (int)call2;
    if (s.started && (state || call1 || call2))
        mark_hazard(now);
    if (changed && s.started && s.enabled)
        note("bthf_call state=%u c1=%u c2=%u", state, call1, call2);
}

void btsniff_call_lost(void)
{
    bthf_seen = bthf_state = bthf_c1 = bthf_c2 = 0;
    mark_hazard(wpp_now_ms());
}

void btsniff_state_lost(void)
{
    for (unsigned i = 0; i < 5; i++)
        svc[i] = -1, svc_at[i] = closed_since[i] = 0;
    bthf_seen = bthf_state = bthf_c1 = bthf_c2 = 0;
    mark_hazard(wpp_now_ms());
}

static int bthf_safe(void)
{
    return bthf_seen && !bthf_state && !bthf_c1 && !bthf_c2;
}

static int hazard_clear(long long now)
{
    return !s.last_hazard_at || now - s.last_hazard_at >= BT_SAFE_HOLD_MS;
}

static int services_now_ok(void)
{
    return svc[0] == 3 && closed_status(1) && closed_since[1] > 0 && closed_status(2) &&
           closed_since[2] > 0 && closed_status(3) && closed_since[3] > 0;
}

static int services_ready(long long now)
{
    return svc[0] == 3 && svc_at[0] > 0 && now - svc_at[0] >= BT_HFP_STABLE_MS &&
           closed_status(1) && closed_since[1] > 0 && now - closed_since[1] >= BT_A2DP_CLOSED_MS &&
           closed_status(2) && closed_since[2] > 0 && closed_status(3) && closed_since[3] > 0;
}

static int acl_ok(const struct acl_now *a, long long now)
{
    return a->valid && a->pid > 0 && now - a->at <= 3000;
}


static int single_ok(const struct acl_now *a, long long now)
{
    return acl_ok(a, now) && a->links == 1 && a->slot >= 0 && !a->busy && a->voice == 0 && a->role >= 0 &&
           (a->mode == 0 || a->mode == 2);
}

static int same_link(const struct acl_now *a)
{
    return a->pid == s.req_pid && a->born == s.req_born && a->slot == s.req_slot &&
           s.link_epoch == s.req_epoch;
}

static int on_ready(long long now);

static int guard_on(void *ctx)
{
    (void)ctx;
    long long now = wpp_now_ms();
    struct acl_now a;
    if (s.last_tick_at && now - s.last_tick_at > BT_GAP_ABORT_MS) {
        mark_hazard(now);
        return 0;
    }
    if (!calllink_acl_fresh(&a) || hmi_bus_pending())
        return 0;
    if (!s.enabled || !s.started || s.done || s.no_request || s.failures >= BT_MAX_FAILURES ||
        !single_ok(&a, now) || a.mode != 0 || !same_link(&a))
        return 0;
    if (!bthf_safe() || !hazard_clear(now) || !services_ready(now))
        return 0;
    return on_ready(now);
}

static int on_ready(long long now)
{
    if (!s.enabled || !s.started || s.done || s.no_request || s.failures >= BT_MAX_FAILURES ||
        !s.active_since || now < s.next_attempt_at)
        return 0;
    if (s.phase == P_ON)
        return now - s.active_since >= BT_REWAKE_MS &&
               (!s.last_on_at || now - s.last_on_at >= BT_ON_MIN_INTERVAL_MS);
    return now - s.active_since >= BT_ACTIVE_HOLD_MS;
}

static int guard_off(void *ctx)
{
    (void)ctx;
    long long now = wpp_now_ms();
    struct acl_now a;
    if (s.last_tick_at && now - s.last_tick_at > BT_GAP_ABORT_MS) {
        mark_hazard(now);
        return 0;
    }
    if (!calllink_acl_fresh(&a) || hmi_bus_pending())
        return 0;
    if (!s.enabled || !s.started || !single_ok(&a, now) || !same_link(&a) || a.mode != 2)
        return 0;
    return bthf_safe() && hazard_clear(now) && services_now_ok();
}

static const char *state_block(long long now, const struct acl_now *a, int fresh)
{
    if (s.no_request)
        return "done";
    if (s.failures >= BT_MAX_FAILURES)
        return "attempts";
    if (s.phase == P_WAIT_ON)
        return "confirm";
    if (s.phase == P_RESTORE)
        return "restore";
    if (!fresh)
        return "no-acl";
    if (a->links != 1)
        return "links";
    if (a->busy)
        return "busy";
    if (a->voice != 0)
        return "voice";
    if (a->role < 0)
        return "role";
    if (s.phase == P_ON && a->mode == 2)
        return "on";
    if (a->mode != 0)
        return "mode";
    if (!bthf_seen)
        return "call-unknown";
    if (bthf_state || bthf_c1 || bthf_c2)
        return "call";
    if (!hazard_clear(now))
        return "hazard";
    if (!services_now_ok())
        return "profiles";
    if (!services_ready(now))
        return "services";
    if (!s.active_since)
        return "active";
    if (s.phase == P_ON) {
        if (now - s.active_since < BT_REWAKE_MS)
            return "rewake";
        if (!s.last_on_at || now - s.last_on_at < BT_ON_MIN_INTERVAL_MS)
            return "cooldown";
    } else if (now - s.active_since < BT_ACTIVE_HOLD_MS)
        return "hold";
    if (now < s.next_attempt_at)
        return "retry";
    return "ready";
}

static void state_row(long long now, const struct acl_now *a, int fresh)
{
    int mode = fresh && a->links == 1 ? a->mode : -1;
    int links = fresh ? a->links : -1, busy = fresh ? a->busy : -1, voice = fresh ? a->voice : -1;
    const char *block = state_block(now, a, fresh);
    char sig[192];
    snprintf(sig, sizeof sig, "%d/%d/%d/%d/%d/%d/%d/%d/%d/%d/%d/%d/%d/%s",
             (int)s.phase, mode, links, busy, voice, svc[0], svc[1], svc[2], svc[3],
             bthf_seen, bthf_state, bthf_c1, bthf_c2, block);
    int changed = strcmp(sig, s.last_state) != 0;
    if (now - s.state_minute_at >= BT_ACTIVE_HOLD_MS) {
        s.state_minute_at = now;
        s.state_changes = 0;
    }
    int due = !s.last_state_at || now - s.last_state_at >= BT_ACTIVE_HOLD_MS;
    if (changed && s.state_changes >= 30)
        changed = 0; /* cap change rows; the next minute still writes one */
    if (!changed && !due)
        return;
    if (changed)
        s.state_changes++;
    long long hazard_ms = s.last_hazard_at ? now - s.last_hazard_at : -1;
    if (hazard_ms < 0)
        hazard_ms = 0; /* a guard can record the hazard after the tick's own clock */
    note("bt_state mode=%d active_ms=%lld links=%d busy=%d voice=%d hfp=%d a2dp=%d pbap=%d map=%d "
         "call_seen=%d call=%d/%d/%d hazard_ms=%lld block=%s phase=%d",
         mode, s.active_since ? now - s.active_since : 0, links, busy, voice,
         svc[0], svc[1], svc[2], svc[3], bthf_seen, bthf_state, bthf_c1, bthf_c2,
         hazard_ms, block, (int)s.phase);
    s.last_state_at = now;
    snprintf(s.last_state, sizeof s.last_state, "%s", sig);
}

void btsniff_tick(long long now)
{
    if (!s.started || !s.enabled)
        return;
    if (s.last_tick_at && now - s.last_tick_at > BT_GAP_ABORT_MS)
        mark_hazard(now);
    s.last_tick_at = now;

    struct acl_now a;
    calllink_acl(&a);
    int fresh = acl_ok(&a, now);
    if (fresh && a.links == 0) {
        s.link_epoch++;
        s.have_seen = 0;
    }
    if (fresh && a.links == 1) {
        if (s.have_seen && (a.pid != s.seen_pid || a.born != s.seen_born || a.slot != s.seen_slot))
            mark_hazard(now);
        s.have_seen = 1;
        s.seen_pid = a.pid;
        s.seen_born = a.born;
        s.seen_slot = a.slot;
    }
    if (!fresh || a.links != 1 || a.busy || a.voice != 0 || a.role < 0 || !bthf_safe() || !services_now_ok())
        mark_hazard(now); /* the 30 s safe window starts only after the last unsafe sample */
    if (fresh && a.links == 1 && !a.busy && a.voice == 0 && a.role >= 0 && a.mode == 0 && bthf_safe()) {
        if (!s.active_since)
            s.active_since = now;
    } else
        s.active_since = 0;
    if (s.done) {
        state_row(now, &a, fresh);
        return;
    }

    switch (s.phase) {
    case P_IDLE:
        if (!fresh || a.links != 1 || a.busy || a.voice != 0 || a.role < 0 || a.mode != 0 ||
            !bthf_safe() || !hazard_clear(now) || !services_ready(now))
            break;
        if (s.no_request || s.failures >= BT_MAX_FAILURES) {
            s.done = 1;
            if (s.failures >= BT_MAX_FAILURES)
                note("bt_sniff phase=fail reason=attempts");
            break;
        }
        if (!on_ready(now))
            break;
        s.req_pid = a.pid;
        s.req_born = a.born;
        s.req_slot = a.slot;
        s.req_epoch = s.link_epoch;
        int rc = bds_req_sniff(1, guard_on, NULL);
        if (rc == BDS_SNIFF_NOT_SENT) {
            note("bt_sniff phase=fail reason=on-not-sent");
            s.next_attempt_at = now + BT_RETRY_MS;
            s.active_since = 0;
            break;
        }
        s.attempts++;
        long long sent = bds_req_sent_at();
        if (sent <= 0)
            sent = now;
        s.last_on_at = sent;
        note("bt_sniff phase=on sent=%s attempt=%d at_ms=%lld", rc == BDS_SNIFF_REPLIED ? "1" : "unknown",
             s.attempts, sent - s.session_at);
        if (rc == BDS_SNIFF_UNKNOWN)
            s.no_request = 1; /* a timed-out request is never resent in this session */
        s.req_at = sent;
        s.phase = P_WAIT_ON;
        s.phase_at = sent;
        s.confirm_at = 0;
        s.streak = 0;
        break;

    case P_WAIT_ON:
        if (!fresh || a.links != 1 || a.busy || a.voice != 0 || a.role < 0 || a.mode > 2 || !same_link(&a) ||
            !bthf_safe() || !hazard_clear(now)) {
            note("bt_sniff phase=fail reason=guard");
            s.failures++;
            s.phase = P_RESTORE;
            s.phase_at = now;
            s.off_retry_at = 0;
            s.off_attempts = 0;
            break;
        }
        if (now - s.phase_at > BT_CONFIRM_MS) {
            note("bt_sniff phase=fail reason=no-mode");
            s.failures++;
            s.phase = P_RESTORE;
            s.phase_at = now;
            s.off_retry_at = 0;
            s.off_attempts = 0;
            break;
        }
        if (a.mode == 2) {
            if (a.at > s.req_at && a.at > s.confirm_at) {
                s.confirm_at = a.at;
                if (++s.streak >= 2) {
                    note("bt_sniff phase=confirmed on_ms=%lld", now - s.phase_at);
                    s.failures = 0;
                    s.phase = P_ON;
                }
            }
        } else
            s.streak = 0;
        break;

    case P_ON:
        if (!fresh || a.links != 1 || a.busy || a.voice != 0 || a.role < 0 || !same_link(&a)) {
            note("bt_sniff phase=restore reason=link");
            s.phase = P_RESTORE;
            s.phase_at = now;
            s.off_retry_at = 0;
            s.off_attempts = 0;
            break;
        }
        if (!bthf_safe() || !hazard_clear(now) || !services_now_ok()) {
            note("bt_sniff phase=restore reason=guard");
            s.phase = P_RESTORE;
            s.phase_at = now;
            s.off_retry_at = 0;
            s.off_attempts = 0;
            break;
        }
        if (a.mode != 0 && a.mode != 2) {
            note("bt_sniff phase=fail reason=mode mode=%d", a.mode);
            s.phase = P_IDLE;
            s.next_attempt_at = now + BT_RETRY_MS;
            break;
        }
        if (a.mode == 0 && on_ready(now)) {
            int again = bds_req_sniff(1, guard_on, NULL);
            if (again == BDS_SNIFF_NOT_SENT) {
                note("bt_sniff phase=fail reason=on-not-sent");
                s.next_attempt_at = now + BT_RETRY_MS;
            } else {
                s.attempts++;
                long long again_sent = bds_req_sent_at();
                if (again_sent <= 0)
                    again_sent = now;
                s.last_on_at = again_sent;
                note("bt_sniff phase=on sent=%s attempt=%d at_ms=%lld",
                     again == BDS_SNIFF_REPLIED ? "1" : "unknown", s.attempts, again_sent - s.session_at);
                if (again == BDS_SNIFF_UNKNOWN)
                    s.no_request = 1;
                s.req_at = again_sent;
                s.phase = P_WAIT_ON;
                s.phase_at = again_sent;
                s.confirm_at = 0;
                s.streak = 0;
            }
        }
        break;

    case P_RESTORE:
        if (!fresh)
            break; /* keep waiting for a fresh ACL sample of the same link */
        if (a.links == 0 || a.pid != s.req_pid || a.born != s.req_born ||
            (a.links == 1 && a.slot != s.req_slot)) {
            note("bt_sniff phase=done reason=link");
            s.phase = P_IDLE;
            s.next_attempt_at = now + BT_RETRY_MS;
            s.active_since = 0;
            break;
        }
        if (now < s.off_retry_at)
            break;
        if (a.links != 1 || a.busy || a.voice != 0 || a.role < 0)
            break; /* the same link is in a call, busy or transient: wait, never abandon */
        if (a.mode == 0) {
            if (now - s.req_at >= BT_CONFIRM_MS) {
                note("bt_sniff phase=done reason=active");
                s.phase = P_IDLE;
                s.next_attempt_at = now + BT_RETRY_MS;
            }
            break; /* a delayed Sniff transition may still arrive inside the confirmation window */
        }
        if (a.mode != 2) {
            note("bt_sniff phase=fail reason=mode mode=%d", a.mode);
            s.phase = P_IDLE;
            s.next_attempt_at = now + BT_RETRY_MS;
            break;
        }
        if (!bthf_safe() || !hazard_clear(now) || !services_now_ok())
            break;
        int off = bds_req_sniff(0, guard_off, NULL);
        if (off == BDS_SNIFF_NOT_SENT) {
            note("bt_sniff phase=fail reason=off-not-sent");
            s.off_attempts++;
            if (s.off_attempts >= BT_MAX_ATTEMPTS) {
                note("bt_sniff phase=fail reason=off-attempts");
                s.no_request = 1;
                s.phase = P_IDLE;
            } else
                s.off_retry_at = now + BT_RETRY_MS;
            break;
        }
        if (off == BDS_SNIFF_REPLIED)
            note("bt_sniff phase=off sent=1");
        else {
            note("bt_sniff phase=off sent=unknown");
            s.no_request = 1; /* a timed-out release is never repeated */
        }
        s.phase = P_IDLE;
        s.next_attempt_at = now + BT_RETRY_MS;
        s.active_since = 0;
        break;
    }
    state_row(now, &a, fresh);
}
