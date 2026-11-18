/*
 * WPP head-unit session state machine (spec §3.2), as a pure object: no I/O, no clock, no allocation.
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

/* VersionRequest values of phase 2 (spec §3.2, §3.4): 1.7 is the last version without pings. */
#define WPP_HU_VERSION_MAJOR 1
#define WPP_HU_VERSION_MINOR 7
#define WPP_HU_DEFAULT_CHANNEL_MHZ 2437 /* spec §3.2 phase-2 example, used while the AP is not up */

#ifndef WPP_HU_OUT_CAP
#define WPP_HU_OUT_CAP 2048 /* bytes queued for the phone; obligations beyond it wait as flags */
#endif
/* Largest frame the head unit must be able to send: an InfoResponse with a 32-byte SSID, a 63-byte
   key and a 17-byte BSSID (the VersionRequest falls back to no HeadUnitInfo when that is too big). */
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
    uint16_t freq_mhz;  /* AP channel frequency (only used in VersionRequest); 0 = unknown */
};

struct wpp_hu_config {
    int version17; /* 1 = send VersionRequest 1.7 + channel list before StartRequest (phase 2) */
    /* HeadUnitInfo strings (fields 1..8, spec §2.2) for the VersionRequest; NULL = omit. The
       pointers must stay valid for the lifetime of the object. */
    const char *hu_info[WPP_HU_INFO_FIELDS];
};

enum wpp_hu_event_type {
    WPP_EV_WAITING_FOR_AP = 1, /* connected, AP not ready, nothing legal to send yet (legacy) */
    WPP_EV_VERSION_SENT,       /* VersionRequest queued; value = channel MHz */
    WPP_EV_START_SENT,         /* StartRequest queued */
    WPP_EV_CREDENTIALS_SENT,   /* InfoResponse queued; value = how many this session */
    WPP_EV_PHONE_STATUS,       /* msg_type 5/6/7; value = status, has_value = field present */
    WPP_EV_PHONE_REQUESTED_START, /* our StartResponse to a phone StartRequest was queued;
                                     value = the status it carries (0 or -6) */
    WPP_EV_PROTOCOL_ERROR,     /* value = enum wpp_hu_error; fatal ones end the session */
    WPP_EV_UNKNOWN_MESSAGE,    /* msg_type outside 1..9, ignored */
    WPP_EV_FIRST_FRAME_LATE,   /* nothing queued 12 s after connect: the phone is restarting WPP */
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
    struct wpp_hu_config cfg;
    /* AP */
    int ap_ready;
    char ssid[33], key[64], bssid[18], ip[16];
    uint16_t port, freq_mhz;
    /* session */
    int connected, failed;
    int64_t now_ms; /* latest time given by the caller */
    int64_t connect_ms, start_ms;
    int first_queued, version_sent, start_sent, rx_after_start;
    int late_reported, idle_reported;
    unsigned creds_sent;
    char adv_ip[16];    /* endpoint advertised by this session's StartRequest */
    uint16_t adv_port;
    /* obligations not yet queued (output full or AP not ready) */
    int need_version, need_start;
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

void wpp_hu_init(struct wpp_hu *h, const struct wpp_hu_config *cfg); /* cfg NULL = defaults (legacy) */
/* AP ready (0) or invalid (-1, AP unchanged). The strings may point anywhere, including into *h.
   A changed ip/port after this session's StartRequest is advertised again in a new StartRequest. */
int wpp_hu_set_ap(struct wpp_hu *h, const struct wpp_ap *ap, int64_t now_ms);
void wpp_hu_clear_ap(struct wpp_hu *h, int64_t now_ms);
void wpp_hu_on_connect(struct wpp_hu *h, int64_t now_ms);
void wpp_hu_on_bytes(struct wpp_hu *h, const uint8_t *buf, size_t len, int64_t now_ms);
void wpp_hu_on_tick(struct wpp_hu *h, int64_t now_ms);
void wpp_hu_on_disconnect(struct wpp_hu *h);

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
