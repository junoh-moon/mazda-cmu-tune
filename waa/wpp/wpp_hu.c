/* WPP head-unit session state machine. See wpp_hu.h and spec §3.2. */
#include "wpp_hu.h"

#include <string.h>

/* ---- events and counters ---- */

static void push_ev(struct wpp_hu *h, enum wpp_hu_event_type t, uint16_t msg_type, int has_value, int64_t value)
{
    struct wpp_hu_event *e;

    if (h->ev_n >= WPP_HU_MAX_EVENTS) { /* the oldest events are kept; the caller polls too rarely */
        h->cnt.events_dropped++;
        return;
    }
    e = &h->ev[(h->ev_head + h->ev_n) % WPP_HU_MAX_EVENTS];
    e->type = t;
    e->msg_type = msg_type;
    e->has_value = has_value;
    e->value = value;
    h->ev_n++;
}

int wpp_hu_poll_event(struct wpp_hu *h, struct wpp_hu_event *ev)
{
    if (!h->ev_n)
        return 0;
    *ev = h->ev[h->ev_head];
    h->ev_head = (h->ev_head + 1) % WPP_HU_MAX_EVENTS;
    h->ev_n--;
    return 1;
}

static unsigned type_slot(unsigned type)
{
    return type < WPP_TYPE_COUNT ? type : 0;
}

/* ---- AP validation (spec §3.2 mandatory values, §4.1) ---- */

static int printable_ascii(const char *s, size_t min, size_t max, int forbid_quote)
{
    size_t n;

    if (!s)
        return 0;
    n = strlen(s);
    if (n < min || n > max)
        return 0;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c > 0x7e || (forbid_quote && c == '"'))
            return 0;
    }
    return 1;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* aa:bb:cc:dd:ee:ff, not all-zero, not broadcast; written lower case into out[18]. */
static int bssid_ok(const char *s, char *out)
{
    unsigned i, zero = 1, bcast = 1;

    if (!s || strlen(s) != 17)
        return 0;
    for (i = 0; i < 17; i++) {
        if (i % 3 == 2) {
            if (s[i] != ':')
                return 0;
            out[i] = ':';
            continue;
        }
        if (hexval(s[i]) < 0)
            return 0;
        zero &= hexval(s[i]) == 0;
        bcast &= hexval(s[i]) == 15;
        out[i] = (char)(s[i] >= 'A' && s[i] <= 'F' ? s[i] - 'A' + 'a' : s[i]);
    }
    out[17] = 0;
    return !zero && !bcast;
}

/* Dotted-quad IPv4 without leading zeros (spec §2.2: a valid inet literal). */
static int ipv4_ok(const char *s)
{
    unsigned parts = 0, digits, v;

    if (!s || strlen(s) > 15)
        return 0;
    for (;;) {
        digits = 0;
        v = 0;
        while (*s >= '0' && *s <= '9') {
            if (digits == 1 && v == 0)
                return 0; /* leading zero */
            v = v * 10 + (unsigned)(*s - '0');
            if (++digits > 3)
                return 0;
            s++;
        }
        if (!digits || v > 255)
            return 0;
        parts++;
        if (*s == 0)
            return parts == 4;
        if (*s != '.' || parts == 4)
            return 0;
        s++;
    }
}

/* ---- output ---- */

#ifndef WPP_HU_NO_OUT_CAP_CHECK /* tests only: build with a queue too small for a required frame */
typedef char wpp_hu_out_cap_check[WPP_HU_OUT_CAP >= WPP_HU_MAX_REQUIRED_FRAME ? 1 : -1];
#endif

/* Accounts one frame encoded straight into the output queue; 0 when it did not fit (nothing written).
   Not fitting an empty queue is not backpressure: that is fatal (WPP_ERR_ENCODE), not a silent stall. */
static int queue_frame(struct wpp_hu *h, int n, uint16_t type)
{
    if (n < 0) {
        if (h->out_len == 0) {
            h->failed = 1;
            push_ev(h, WPP_EV_PROTOCOL_ERROR, type, 1, WPP_ERR_ENCODE);
        } else {
            h->cnt.out_full++;
        }
        return 0;
    }
    h->out_len += (size_t)n;
    h->cnt.tx[type_slot(type)]++;
    h->first_queued = 1;
    return 1;
}

#define OUT_FREE(h) ((h)->out + (h)->out_len), (WPP_HU_OUT_CAP - (h)->out_len)

static int send_version(struct wpp_hu *h)
{
    struct wpp_version_request m;
    int32_t ch = h->ap_ready && h->freq_mhz ? h->freq_mhz : WPP_HU_DEFAULT_CHANNEL_MHZ;
    int n;

    memset(&m, 0, sizeof m);
    m.major = WPP_HU_VERSION_MAJOR;
    m.minor = WPP_HU_VERSION_MINOR;
    m.channels[0] = ch;
    m.n_channels = 1;
    memcpy(m.hu_info, h->cfg.hu_info, sizeof m.hu_info);
    n = wpp_encode_version_request(OUT_FREE(h), &m);
    if (n < 0 && h->out_len == 0) { /* the optional HeadUnitInfo cannot fit any frame: drop it */
        memset(m.hu_info, 0, sizeof m.hu_info);
        n = wpp_encode_version_request(OUT_FREE(h), &m);
    }
    if (!queue_frame(h, n, WPP_VERSION_REQUEST))
        return 0;
    h->version_sent = 1;
    push_ev(h, WPP_EV_VERSION_SENT, WPP_VERSION_REQUEST, 1, ch);
    return 1;
}

static int send_start(struct wpp_hu *h)
{
    struct wpp_start_request m;

    memset(&m, 0, sizeof m);
    m.ip = h->ip;
    m.port = h->port;
    m.has_port = 1; /* reason (field 3) omitted, spec §2.2 */
    if (!queue_frame(h, wpp_encode_start_request(OUT_FREE(h), &m), WPP_START_REQUEST))
        return 0;
    h->start_sent = 1;
    memcpy(h->adv_ip, h->ip, sizeof h->adv_ip);
    h->adv_port = h->port;
    h->start_ms = h->now_ms;
    h->rx_after_start = 0;
    push_ev(h, WPP_EV_START_SENT, WPP_START_REQUEST, 0, 0);
    return 1;
}

static int send_info_response(struct wpp_hu *h)
{
    struct wpp_info_response m;

    memset(&m, 0, sizeof m);
    m.ssid = h->ssid;
    m.key = h->key;
    m.bssid = h->bssid;
    m.security = WPP_SECURITY_WPA2_PERSONAL;
    m.has_security = 1;
    m.ap_type = WPP_AP_TYPE_STATIC;
    m.has_ap_type = 1;
    if (!queue_frame(h, wpp_encode_info_response(OUT_FREE(h), &m), WPP_INFO_RESPONSE))
        return 0;
    h->creds_sent++;
    push_ev(h, WPP_EV_CREDENTIALS_SENT, WPP_INFO_RESPONSE, 1, h->creds_sent);
    return 1;
}

/* Answer to the phone's own StartRequest (spec §3.3), from the AP state at the time it is queued. */
static int send_start_response(struct wpp_hu *h)
{
    struct wpp_start_response m;

    memset(&m, 0, sizeof m);
    m.has_status = 1;
    if (h->ap_ready) {
        m.ip = h->ip;
        m.port = h->port;
        m.has_port = 1;
        m.status = WPP_STATUS_SUCCESS;
    } else {
        m.status = WPP_STATUS_WIFI_NOT_YET_STARTED;
    }
    if (!queue_frame(h, wpp_encode_start_response(OUT_FREE(h), &m), WPP_START_RESPONSE))
        return 0;
    push_ev(h, WPP_EV_PHONE_REQUESTED_START, WPP_START_REQUEST, 1, m.status);
    return 1;
}

static int send_ping_response(struct wpp_hu *h)
{
    struct wpp_ping m;

    m.timestamp_ms = h->pings[h->ping_head];
    m.has_timestamp = h->ping_has_ts[h->ping_head];
    if (!queue_frame(h, wpp_encode_ping(OUT_FREE(h), WPP_PING_RESPONSE, &m), WPP_PING_RESPONSE))
        return 0;
    h->ping_head = (h->ping_head + 1) % WPP_HU_MAX_PINGS;
    h->ping_n--;
    return 1;
}

/* Moves pending obligations into the output queue in a fixed order, stopping at the first one that
   does not fit, so VersionRequest always precedes StartRequest. */
static void service(struct wpp_hu *h)
{
    if (!h->connected || h->failed)
        return;
    if (h->need_version) {
        if (!send_version(h))
            return;
        h->need_version = 0;
    }
    if (h->need_start && h->ap_ready) {
        if (!send_start(h))
            return;
        h->need_start = 0;
    }
    while (h->start_resp_pending) {
        if (!send_start_response(h))
            return;
        h->start_resp_pending--;
    }
    while (h->info_pending && h->ap_ready) {
        if (!send_info_response(h))
            return;
        h->info_pending--;
    }
    while (h->ping_n) {
        if (!send_ping_response(h))
            return;
    }
}

size_t wpp_hu_out_peek(const struct wpp_hu *h, const uint8_t **p)
{
    *p = h->out;
    return h->out_len;
}

void wpp_hu_out_consume(struct wpp_hu *h, size_t n)
{
    if (n > h->out_len)
        n = h->out_len;
    memmove(h->out, h->out + n, h->out_len - n);
    h->out_len -= n;
    service(h);
}

/* ---- lifecycle ---- */

void wpp_hu_init(struct wpp_hu *h, const struct wpp_hu_config *cfg)
{
    memset(h, 0, sizeof *h);
    if (cfg)
        h->cfg = *cfg;
    wpp_framer_reset(&h->framer);
}

int wpp_hu_set_ap(struct wpp_hu *h, const struct wpp_ap *ap, int64_t now_ms)
{
    /* validated copies first: the inputs may point into *h */
    char ssid[sizeof h->ssid], key[sizeof h->key], bssid[sizeof h->bssid], ip[sizeof h->ip];

    if (!ap || !printable_ascii(ap->ssid, 1, 32, 1) || !printable_ascii(ap->key, 8, 63, 0) ||
        !bssid_ok(ap->bssid, bssid) || !ipv4_ok(ap->ip) || ap->port == 0)
        return -1;
    strcpy(ssid, ap->ssid);
    strcpy(key, ap->key);
    strcpy(ip, ap->ip);
    memcpy(h->ssid, ssid, sizeof ssid);
    memcpy(h->key, key, sizeof key);
    memcpy(h->bssid, bssid, sizeof bssid);
    memcpy(h->ip, ip, sizeof ip);
    h->port = ap->port;
    h->freq_mhz = ap->freq_mhz;
    h->ap_ready = 1;
    h->now_ms = now_ms;
    /* the phone dials the endpoint of the last StartRequest (spec §4.2): advertise a changed one */
    if (h->connected && h->start_sent && (strcmp(h->adv_ip, h->ip) != 0 || h->adv_port != h->port))
        h->need_start = 1;
    service(h);
    return 0;
}

void wpp_hu_clear_ap(struct wpp_hu *h, int64_t now_ms)
{
    h->ap_ready = 0;
    h->now_ms = now_ms;
}

static void reset_session(struct wpp_hu *h)
{
    h->connected = 0;
    h->failed = 0;
    h->first_queued = h->version_sent = h->start_sent = h->rx_after_start = 0;
    h->late_reported = h->idle_reported = 0;
    h->creds_sent = 0;
    h->adv_ip[0] = 0;
    h->adv_port = 0;
    h->need_version = h->need_start = 0;
    h->info_pending = h->start_resp_pending = 0;
    h->ping_head = h->ping_n = 0;
    h->out_len = 0;
    wpp_framer_reset(&h->framer);
}

void wpp_hu_on_connect(struct wpp_hu *h, int64_t now_ms)
{
    reset_session(h);
    h->connected = 1;
    h->connect_ms = h->start_ms = h->now_ms = now_ms;
    h->cnt.sessions++;
    /* Spec §3.2: the first frame goes out at once. Legacy (phase 1): StartRequest, which needs the
       AP. Phase 2: VersionRequest first, which is legal without the AP and so also covers a late AP. */
    h->need_version = h->cfg.version17;
    h->need_start = 1;
    if (!h->ap_ready)
        push_ev(h, WPP_EV_WAITING_FOR_AP, 0, 0, 0);
    service(h);
}

void wpp_hu_on_disconnect(struct wpp_hu *h)
{
    if (!h->connected)
        return;
    reset_session(h);
    push_ev(h, WPP_EV_DISCONNECTED, 0, 0, 0);
}

int wpp_hu_failed(const struct wpp_hu *h)
{
    return h->failed;
}

const struct wpp_hu_counters *wpp_hu_counters(const struct wpp_hu *h)
{
    return &h->cnt;
}

/* ---- input ---- */

static void bad_payload(struct wpp_hu *h, uint16_t type)
{
    h->cnt.rx_bad_payload++;
    push_ev(h, WPP_EV_PROTOCOL_ERROR, type, 1, WPP_ERR_BAD_PAYLOAD);
}

static void pending_overflow(struct wpp_hu *h, uint16_t type)
{
    h->cnt.pending_dropped++;
    push_ev(h, WPP_EV_PROTOCOL_ERROR, type, 1, WPP_ERR_PENDING_OVERFLOW);
}

/* One frame from the phone (spec §3.2 "any state, on message"). A payload that fails to parse is
   handled as the default message of its type, as the phone does (spec §2). */
static void on_frame(struct wpp_hu *h, const struct wpp_frame *f)
{
    struct wpp_start_response sr;
    struct wpp_connect_status cs;
    struct wpp_version_response vr;
    struct wpp_start_request rq;
    struct wpp_ping pg;
    unsigned slot;

    h->cnt.rx[type_slot(f->type)]++;
    h->rx_after_start = 1;
    switch (f->type) {
    case WPP_INFO_REQUEST: /* answer every time it is asked */
        if (wpp_decode_info_request(f->payload, f->len) < 0)
            bad_payload(h, f->type);
        if (h->info_pending < WPP_HU_MAX_PENDING)
            h->info_pending++;
        else
            pending_overflow(h, f->type);
        break;
    case WPP_PING_REQUEST: /* echo at any time */
        if (wpp_decode_ping(f->payload, f->len, &pg) < 0)
            bad_payload(h, f->type);
        if (h->ping_n == WPP_HU_MAX_PINGS) { /* output stuck: keep the newest */
            h->ping_head = (h->ping_head + 1) % WPP_HU_MAX_PINGS;
            h->ping_n--;
            h->cnt.pings_dropped++;
        }
        slot = (h->ping_head + h->ping_n) % WPP_HU_MAX_PINGS;
        h->pings[slot] = pg.timestamp_ms;
        h->ping_has_ts[slot] = (unsigned char)pg.has_timestamp;
        h->ping_n++;
        break;
    case WPP_START_REQUEST: /* phone-initiated start, spec §3.3 */
        if (wpp_decode_start_request(f->payload, f->len, &rq) < 0)
            bad_payload(h, f->type);
        if (h->start_resp_pending < WPP_HU_MAX_PENDING)
            h->start_resp_pending++; /* the event follows when the answer is queued */
        else
            pending_overflow(h, f->type);
        break;
    case WPP_START_RESPONSE: /* log; non-zero keeps the channel */
        if (wpp_decode_start_response(f->payload, f->len, &sr) < 0)
            bad_payload(h, f->type);
        push_ev(h, WPP_EV_PHONE_STATUS, f->type, sr.has_status, sr.status);
        break;
    case WPP_CONNECT_STATUS:
        if (wpp_decode_connect_status(f->payload, f->len, &cs) < 0)
            bad_payload(h, f->type);
        push_ev(h, WPP_EV_PHONE_STATUS, f->type, cs.has_status, cs.status);
        break;
    case WPP_VERSION_RESPONSE: /* log; a failure status still continues (spec §3.2) */
        if (wpp_decode_version_response(f->payload, f->len, &vr) < 0)
            bad_payload(h, f->type);
        push_ev(h, WPP_EV_PHONE_STATUS, f->type, vr.has_status, vr.status);
        break;
    case WPP_INFO_RESPONSE:
    case WPP_VERSION_REQUEST:
    case WPP_PING_RESPONSE:
        break; /* head-unit messages echoed back: counted, ignored */
    default:
        push_ev(h, WPP_EV_UNKNOWN_MESSAGE, f->type, 0, 0);
        break;
    }
}

void wpp_hu_on_bytes(struct wpp_hu *h, const uint8_t *buf, size_t len, int64_t now_ms)
{
    struct wpp_frame f;
    size_t used;

    if (!h->connected) {
        h->cnt.rx_while_closed++;
        return;
    }
    if (h->failed)
        return;
    h->now_ms = now_ms;
    while (len) {
        enum wpp_feed_result r = wpp_framer_feed(&h->framer, buf, len, &used, &f);
        buf += used;
        len -= used;
        if (r == WPP_FEED_OVERSIZE) {
            h->failed = 1;
            h->cnt.rx_oversize++;
            push_ev(h, WPP_EV_PROTOCOL_ERROR, 0, 1, WPP_ERR_OVERSIZE);
            return;
        }
        if (r == WPP_FEED_FRAME) {
            on_frame(h, &f);
            service(h); /* answers leave in arrival order while the output has room */
        }
    }
    service(h);
}

void wpp_hu_on_tick(struct wpp_hu *h, int64_t now_ms)
{
    if (!h->connected || h->failed)
        return;
    h->now_ms = now_ms;
    if (!h->first_queued && !h->late_reported && now_ms - h->connect_ms >= WPP_PHONE_FIRST_MSG_TIMEOUT_MS) {
        h->late_reported = 1;
        push_ev(h, WPP_EV_FIRST_FRAME_LATE, 0, 0, 0);
    }
    if (h->start_sent && !h->rx_after_start && !h->idle_reported && now_ms - h->start_ms >= WPP_HU_HANDSHAKE_IDLE_MS) {
        h->idle_reported = 1;
        push_ev(h, WPP_EV_IDLE_TIMEOUT, 0, 0, 0);
    }
    service(h);
}

int64_t wpp_hu_next_deadline_ms(const struct wpp_hu *h, int64_t now_ms)
{
    int64_t best = -1, d;

    if (!h->connected || h->failed)
        return -1;
    if (!h->first_queued && !h->late_reported) {
        d = h->connect_ms + WPP_PHONE_FIRST_MSG_TIMEOUT_MS - now_ms;
        best = d < 0 ? 0 : d;
    }
    if (h->start_sent && !h->rx_after_start && !h->idle_reported) {
        d = h->start_ms + WPP_HU_HANDSHAKE_IDLE_MS - now_ms;
        if (d < 0)
            d = 0;
        if (best < 0 || d < best)
            best = d;
    }
    return best;
}

const char *wpp_hu_event_name(enum wpp_hu_event_type t)
{
    switch (t) {
    case WPP_EV_WAITING_FOR_AP: return "WAITING_FOR_AP";
    case WPP_EV_VERSION_SENT: return "VERSION_SENT";
    case WPP_EV_START_SENT: return "START_SENT";
    case WPP_EV_CREDENTIALS_SENT: return "CREDENTIALS_SENT";
    case WPP_EV_PHONE_STATUS: return "PHONE_STATUS";
    case WPP_EV_PHONE_REQUESTED_START: return "PHONE_REQUESTED_START";
    case WPP_EV_PROTOCOL_ERROR: return "PROTOCOL_ERROR";
    case WPP_EV_UNKNOWN_MESSAGE: return "UNKNOWN_MESSAGE";
    case WPP_EV_FIRST_FRAME_LATE: return "FIRST_FRAME_LATE";
    case WPP_EV_IDLE_TIMEOUT: return "IDLE_TIMEOUT";
    case WPP_EV_DISCONNECTED: return "DISCONNECTED";
    }
    return "?";
}
