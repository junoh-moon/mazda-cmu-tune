/*
 * WPP head-unit session state machine, legacy flow (spec revision 2, §3.2), as a pure object: no I/O,
 * no clock, no allocation. No VersionRequest is ever sent: the phone answers -8 to a 2.4 GHz MHz
 * channel list (spec rev 2 §4.3), and this radio is 2.4 GHz only.
 *
 * The caller feeds inputs (connect, bytes, ticks, AP state, disconnect) with a monotonic time in ms,
 * drains the bytes queued for the phone (wpp_hu_out_peek/consume) and polls events for its log.
 * Everything is message driven: phone messages are accepted in any order, repeated or unknown.
 */
#ifndef WPP_HU_H
#define WPP_HU_H

#include <stddef.h>
#include <stdint.h>

#include "wpp_proto.h"

/* ---- timeouts (phone-side defaults; Google can move them server-side, spec header) ---- */
#define WPP_PHONE_FIRST_MSG_TIMEOUT_MS 12000   /* spec §3.1 step 1: wpp_first_message_timeout_ms */
#define WPP_PHONE_INFO_RESPONSE_TIMEOUT_MS 3000 /* spec §3.1 step 3: wifi_info_response_timeout_millis */
#define WPP_PHONE_INFO_REQUEST_ATTEMPTS 3      /* spec §3.1 step 3: 3 attempts, then WPP restart */
/* No frame from the phone this long after our StartRequest: by then the phone has used up its
   InfoRequest attempts (spec §3.1 step 3) and is restarting WPP. Reported once, link kept. */
#define WPP_HU_HANDSHAKE_IDLE_MS (WPP_PHONE_INFO_RESPONSE_TIMEOUT_MS * WPP_PHONE_INFO_REQUEST_ATTEMPTS)

#ifndef WPP_HU_OUT_CAP
#define WPP_HU_OUT_CAP 2048 /* bytes queued for the phone; obligations beyond it wait as flags */
#endif
/* Largest frame the head unit must be able to send: an InfoResponse with a 32-byte SSID, a 63-byte
   key and a 17-byte BSSID. */
#define WPP_HU_MAX_REQUIRED_FRAME (WPP_HDR_LEN + (2 + 32) + (2 + 63) + (2 + 17) + 2 + 2)
#define WPP_HU_MAX_EVENTS 32
#define WPP_HU_MAX_PINGS 8        /* unanswered pings kept while the output is full; oldest dropped */
#define WPP_HU_MAX_PENDING 16     /* unanswered InfoRequests / phone StartRequests kept */

/* The AP as the phone must see it (spec §3.2 mandatory values, §4.1 validation). */
struct wpp_ap {
    const char *ssid;   /* 1..32 printable ASCII, no quotes */
    const char *key;    /* WPA2-PSK passphrase, 8..63 printable ASCII */
    const char *bssid;  /* aa:bb:cc:dd:ee:ff, the real AP MAC; not all-zero, not broadcast */
    const char *ip;     /* AP interface IPv4, dotted quad */
    uint16_t port;      /* receiver TCP port, 1..65535 */
    uint16_t freq_mhz;  /* AP channel frequency, informational only (never sent); 0 = unknown */
};

/* No options remain (the versioned handshake was removed, see README "Review decisions (round 2)");
   the type stays declared so wpp_hu_init(h, NULL) keeps compiling. Pass NULL. */
struct wpp_hu_config;

enum wpp_hu_event_type {
    WPP_EV_WAITING_FOR_AP = 1, /* connected, AP not ready, nothing legal to send yet */
    WPP_EV_START_SENT,         /* StartRequest queued */
    WPP_EV_CREDENTIALS_SENT,   /* InfoResponse queued; value = how many this session */
    WPP_EV_PHONE_STATUS,       /* msg_type 5/6/7; value = status, has_value = field present */
    WPP_EV_PHONE_REQUESTED_START, /* our StartResponse to a phone StartRequest was queued;
                                     value = the status it carries (0 or -6) */
    WPP_EV_PROTOCOL_ERROR,     /* value = enum wpp_hu_error; fatal ones end the session */
    WPP_EV_UNKNOWN_MESSAGE,    /* msg_type outside 1..9, ignored */
    /* Nothing QUEUED 12 s after on_connect. This measures local queueing only, not delivery: the
       phone cancels its 12 s timer only when a complete frame of a known type reaches its
       dispatcher (spec rev 2 D4), so PTY/relay latency and the time before on_connect are not
       seen here. The caller logs when the bytes are actually written. */
    WPP_EV_FIRST_FRAME_LATE,
    WPP_EV_IDLE_TIMEOUT,       /* WPP_HU_HANDSHAKE_IDLE_MS of silence after our StartRequest */
    WPP_EV_DISCONNECTED
};

enum wpp_hu_error {
    WPP_ERR_OVERSIZE = 1, /* fatal: frame length > 1024; caller must close the link */
    WPP_ERR_BAD_PAYLOAD,  /* malformed protobuf; handled as the default message (spec §2) */
    WPP_ERR_PENDING_OVERFLOW, /* too many unanswered requests while the output was full */
    WPP_ERR_ENCODE        /* fatal: a required frame does not fit even an empty output queue */
};

struct wpp_hu_event {
    enum wpp_hu_event_type type;
    uint16_t msg_type;
    int has_value;
    int64_t value;
};

struct wpp_hu_counters {
    uint32_t rx[WPP_TYPE_COUNT]; /* frames from the phone by type; [0] = any other type */
    uint32_t tx[WPP_TYPE_COUNT]; /* frames queued for the phone by type */
    uint32_t rx_bad_payload, rx_oversize, rx_while_closed;
    uint32_t pings_dropped, pending_dropped, events_dropped, out_full;
    uint32_t sessions;
};

struct wpp_hu {
    /* AP */
    int ap_ready;
    char ssid[33], key[64], bssid[18], ip[16];
    uint16_t port, freq_mhz;
    /* session */
    int connected, failed;
    int64_t now_ms; /* latest time given by the caller */
    int64_t connect_ms, start_ms;
    int first_queued, start_sent, rx_after_start;
    int late_reported, idle_reported;
    unsigned creds_sent;
    char adv_ip[16];    /* endpoint advertised by this session's StartRequest */
    uint16_t adv_port;
    /* obligations not yet queued (output full or AP not ready) */
    int need_start;
    unsigned info_pending, start_resp_pending;
    int64_t pings[WPP_HU_MAX_PINGS];
    unsigned char ping_has_ts[WPP_HU_MAX_PINGS];
    unsigned ping_head, ping_n;
    struct wpp_framer framer;
    uint8_t out[WPP_HU_OUT_CAP];
    size_t out_len;
    struct wpp_hu_event ev[WPP_HU_MAX_EVENTS];
    unsigned ev_head, ev_n;
    struct wpp_hu_counters cnt;
};

void wpp_hu_init(struct wpp_hu *h, const struct wpp_hu_config *cfg); /* cfg: pass NULL */
/* AP ready (0) or invalid (-1, AP unchanged). The strings may point anywhere, including into *h.
   A changed ip/port after this session's StartRequest is advertised again in a new StartRequest. */
int wpp_hu_set_ap(struct wpp_hu *h, const struct wpp_ap *ap, int64_t now_ms);
void wpp_hu_clear_ap(struct wpp_hu *h, int64_t now_ms);
void wpp_hu_on_connect(struct wpp_hu *h, int64_t now_ms);
/* Queue one empty PingResponse only if no frame has been queued on this dial. */
void wpp_hu_hold(struct wpp_hu *h, int64_t now_ms);
void wpp_hu_on_bytes(struct wpp_hu *h, const uint8_t *buf, size_t len, int64_t now_ms);
void wpp_hu_on_tick(struct wpp_hu *h, int64_t now_ms);
void wpp_hu_on_disconnect(struct wpp_hu *h);
/* Re-offer projection on a link that stayed open (spec rev 2 §6, §9c: after the user left AA, a new
   head-unit StartRequest is what offers it again; the caller decides when). Queues one fresh
   StartRequest through the normal obligations (none extra if one is already pending; it waits for
   set_ap if the AP is not ready) and restarts the handshake-idle timer when it is queued. No-op
   when not connected or after a fatal error. */
void wpp_hu_restart_offer(struct wpp_hu *h, int64_t now_ms);

/* Output: bytes to write to the link, in order. Consume what was written. */
size_t wpp_hu_out_peek(const struct wpp_hu *h, const uint8_t **p);
void wpp_hu_out_consume(struct wpp_hu *h, size_t n);

int wpp_hu_poll_event(struct wpp_hu *h, struct wpp_hu_event *ev); /* 1 = got one, 0 = none */
/* ms until the next timer needs wpp_hu_on_tick (0 = now), or -1 when no timer is armed. */
int64_t wpp_hu_next_deadline_ms(const struct wpp_hu *h, int64_t now_ms);
int wpp_hu_failed(const struct wpp_hu *h); /* fatal protocol error: close the link */
const struct wpp_hu_counters *wpp_hu_counters(const struct wpp_hu *h);
const char *wpp_hu_event_name(enum wpp_hu_event_type t);

#endif
