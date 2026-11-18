/*
 * WPP (Android Auto wireless Bluetooth bootstrap) wire codec, head-unit side.
 *
 * Spec: private/research/wireless-aa-20261118/phone/WPP_SPEC.md (cited as "spec §N").
 * Frame (spec §2): u16 BE payload length (0..1024) | u16 BE type | protobuf payload.
 * Protobuf is proto2-lite, all fields optional. Encoders write the fields the head unit needs;
 * decoders keep the fields the head unit reads, skip unknown fields of every wire type and reject
 * malformed input without reading past the payload. No dynamic allocation; decoded strings point
 * into the caller's payload buffer (not NUL-terminated).
 */
#ifndef WPP_PROTO_H
#define WPP_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define WPP_HDR_LEN 4u
#define WPP_MAX_PAYLOAD 1024u                        /* spec §2: the phone accepts len <= 1024 */
#define WPP_MAX_FRAME (WPP_HDR_LEN + WPP_MAX_PAYLOAD)

/* Message types (spec §2.1). 10 and 11 exist but the head unit never sends them over RFCOMM. */
enum wpp_type {
    WPP_START_REQUEST = 1,
    WPP_INFO_REQUEST = 2,
    WPP_INFO_RESPONSE = 3,
    WPP_VERSION_REQUEST = 4,
    WPP_VERSION_RESPONSE = 5,
    WPP_CONNECT_STATUS = 6,
    WPP_START_RESPONSE = 7,
    WPP_PING_REQUEST = 8,
    WPP_PING_RESPONSE = 9
};
#define WPP_TYPE_COUNT 10 /* counters are indexed 0..9; index 0 collects every other type */

/* Status enum (spec §2.3), negative values are 10-byte varints on the wire. */
#define WPP_STATUS_SUCCESS 0
#define WPP_STATUS_UNSOLICITED_MESSAGE 1
#define WPP_STATUS_NO_COMPATIBLE_VERSION (-1)
#define WPP_STATUS_PROJECTION_ALREADY_STARTED (-4)
#define WPP_STATUS_WIFI_DISABLED (-5)
#define WPP_STATUS_WIFI_NOT_YET_STARTED (-6)

#define WPP_SECURITY_WPA2_PERSONAL 8 /* spec §2.2 xxk, §3.2 mandatory value */
#define WPP_AP_TYPE_STATIC 0         /* spec §2.2, §3.2 mandatory value */

/* ---- framing ---- */

/* Incremental frame decoder: feed it arbitrary chunks of the RFCOMM byte stream. */
struct wpp_framer {
    uint8_t hdr[WPP_HDR_LEN];
    uint8_t payload[WPP_MAX_PAYLOAD];
    uint16_t have;  /* bytes of the current frame (header + payload) received so far */
    uint16_t len;   /* payload length, valid once the header is complete */
    int failed;     /* sticky: an impossible length was seen */
};

struct wpp_frame {
    uint16_t type;
    uint16_t len;
    const uint8_t *payload; /* points into the framer; valid until the next feed */
};

enum wpp_feed_result {
    WPP_FEED_NEED_MORE = 0, /* every input byte was consumed, no complete frame yet */
    WPP_FEED_FRAME = 1,     /* *frame is complete; *used bytes of the input were consumed */
    WPP_FEED_OVERSIZE = -1  /* length > 1024: fatal for the session (RFCOMM is a reliable stream,
                               so there is nothing to resynchronise on); sticky until reset */
};

void wpp_framer_reset(struct wpp_framer *f);
enum wpp_feed_result wpp_framer_feed(struct wpp_framer *f, const uint8_t *in, size_t len, size_t *used,
                                     struct wpp_frame *frame);

/* ---- messages ---- */

struct wpp_str {
    const uint8_t *p;
    uint16_t len;
};

struct wpp_start_request {          /* type 1 */
    const char *ip;                 /* encode: NULL = omit */
    struct wpp_str ip_in;           /* decode */
    int32_t port, reason;
    int has_ip, has_port, has_reason;
};

struct wpp_info_response {          /* type 3 */
    const char *ssid, *key, *bssid; /* encode: required */
    struct wpp_str ssid_in, key_in, bssid_in;
    int32_t security, ap_type;
    int has_security, has_ap_type;
};

#define WPP_MAX_CHANNELS 16
#define WPP_HU_INFO_FIELDS 8
struct wpp_version_request {        /* type 4 */
    int32_t major, minor, channel_type;
    int has_channel_type;
    int32_t channels[WPP_MAX_CHANNELS];  /* MHz (spec §2.2, §4.3), unpacked repeated int32 */
    unsigned n_channels;
    int channels_truncated;              /* decode: more than WPP_MAX_CHANNELS were present */
    /* HeadUnitInfo (field 5): strings for its fields 1..8; encode only, NULL = omit. If all are
       NULL the sub-message is omitted. Decode keeps the raw sub-message. */
    const char *hu_info[WPP_HU_INFO_FIELDS];
    struct wpp_str hu_info_raw;
    int has_hu_info;
};

struct wpp_version_response {       /* type 5, parse only to log it */
    int32_t major, minor, status, selected_channel_type;
    int has_major, has_minor, has_status, has_selected_channel_type;
    struct wpp_str serial;
};

struct wpp_connect_status {         /* type 6 */
    int32_t status;
    int has_status;
    struct wpp_str hint;
};

struct wpp_start_response {         /* type 7, both directions */
    const char *ip;                 /* encode: NULL = omit */
    struct wpp_str ip_in;
    int32_t port, status;
    int has_ip, has_port, has_status;
};

struct wpp_ping {                   /* types 8 and 9 */
    int64_t timestamp_ms;
    int has_timestamp;
};

/* Encoders write a whole frame (header + payload) into out[0..cap) and return its length, or -1 when
   it does not fit in cap or the payload would exceed WPP_MAX_PAYLOAD. Fields flagged has_* = 0 or
   NULL strings are omitted. */
int wpp_encode_start_request(uint8_t *out, size_t cap, const struct wpp_start_request *m);
int wpp_encode_info_request(uint8_t *out, size_t cap);
int wpp_encode_info_response(uint8_t *out, size_t cap, const struct wpp_info_response *m);
int wpp_encode_version_request(uint8_t *out, size_t cap, const struct wpp_version_request *m);
int wpp_encode_version_response(uint8_t *out, size_t cap, const struct wpp_version_response *m);
int wpp_encode_connect_status(uint8_t *out, size_t cap, const struct wpp_connect_status *m);
int wpp_encode_start_response(uint8_t *out, size_t cap, const struct wpp_start_response *m);
int wpp_encode_ping(uint8_t *out, size_t cap, uint16_t type, const struct wpp_ping *m);

/* Decoders: 0 on success (unknown fields skipped), -1 on malformed input. On -1 the struct is reset to
   the default message (all fields unset), which is what the phone itself does (spec §2). */
int wpp_decode_start_request(const uint8_t *p, size_t len, struct wpp_start_request *m);
int wpp_decode_info_request(const uint8_t *p, size_t len);
int wpp_decode_info_response(const uint8_t *p, size_t len, struct wpp_info_response *m);
int wpp_decode_version_request(const uint8_t *p, size_t len, struct wpp_version_request *m);
int wpp_decode_version_response(const uint8_t *p, size_t len, struct wpp_version_response *m);
int wpp_decode_connect_status(const uint8_t *p, size_t len, struct wpp_connect_status *m);
int wpp_decode_start_response(const uint8_t *p, size_t len, struct wpp_start_response *m);
int wpp_decode_ping(const uint8_t *p, size_t len, struct wpp_ping *m);

/* Validates a whole payload as protobuf (every field well formed), skipping everything. */
int wpp_pb_validate(const uint8_t *p, size_t len);

const char *wpp_type_name(unsigned type);

#endif
