/* WPP wire codec, head-unit side. See wpp_proto.h and spec §2. */
#include "wpp_proto.h"

#include <string.h>

/* ---- framing ---- */

void wpp_framer_reset(struct wpp_framer *f)
{
    f->have = 0;
    f->len = 0;
    f->failed = 0;
}

enum wpp_feed_result wpp_framer_feed(struct wpp_framer *f, const uint8_t *in, size_t len, size_t *used,
                                     struct wpp_frame *frame)
{
    size_t i = 0;

    *used = 0;
    if (f->failed)
        return WPP_FEED_OVERSIZE;
    while (i < len) {
        if (f->have < WPP_HDR_LEN) {
            f->hdr[f->have++] = in[i++];
            if (f->have < WPP_HDR_LEN)
                continue;
            f->len = (uint16_t)((f->hdr[0] << 8) | f->hdr[1]);
            if (f->len > WPP_MAX_PAYLOAD) {
                f->failed = 1;
                *used = i;
                return WPP_FEED_OVERSIZE;
            }
        } else {
            size_t need = (size_t)(WPP_HDR_LEN + f->len - f->have);
            size_t n = len - i < need ? len - i : need;
            memcpy(f->payload + (f->have - WPP_HDR_LEN), in + i, n);
            f->have = (uint16_t)(f->have + n);
            i += n;
        }
        if (f->have == WPP_HDR_LEN + f->len) {
            frame->type = (uint16_t)((f->hdr[2] << 8) | f->hdr[3]);
            frame->len = f->len;
            frame->payload = f->payload;
            f->have = 0;
            *used = i;
            return WPP_FEED_FRAME;
        }
    }
    *used = i;
    return WPP_FEED_NEED_MORE;
}

/* ---- protobuf reader ---- */

enum { WT_VARINT = 0, WT_I64 = 1, WT_LEN = 2, WT_SGROUP = 3, WT_EGROUP = 4, WT_I32 = 5 };
#define PB_MAX_GROUP_DEPTH 8

struct pb_rd {
    const uint8_t *p;
    size_t len, pos;
};

struct pb_field {
    uint32_t num;
    unsigned wt;
    uint64_t v;         /* WT_VARINT, WT_I64, WT_I32 */
    struct wpp_str s;   /* WT_LEN */
};

static int rd_varint(struct pb_rd *r, uint64_t *out)
{
    uint64_t v = 0;
    unsigned i;

    for (i = 0; i < 10; i++) {
        uint8_t b;
        if (r->pos >= r->len)
            return -1;
        b = r->p[r->pos++];
        if (i == 9 && b > 1)
            return -1; /* more than 64 bits */
        v |= (uint64_t)(b & 0x7f) << (7 * i);
        if (!(b & 0x80)) {
            *out = v;
            return 0;
        }
    }
    return -1;
}

static int rd_field(struct pb_rd *r, struct pb_field *f, unsigned depth);

/* Skips a group whose start tag (field num) was just read. */
static int skip_group(struct pb_rd *r, uint32_t num, unsigned depth)
{
    struct pb_field f;

    if (depth >= PB_MAX_GROUP_DEPTH)
        return -1;
    for (;;) {
        if (r->pos >= r->len)
            return -1;
        if (rd_field(r, &f, depth + 1) < 0)
            return -1;
        if (f.wt == WT_EGROUP)
            return f.num == num ? 0 : -1;
    }
}

/* Reads one field. An end-group tag is returned to the caller (WT_EGROUP) so skip_group can match it. */
static int rd_field(struct pb_rd *r, struct pb_field *f, unsigned depth)
{
    uint64_t key, n, i;

    if (rd_varint(r, &key) < 0 || key > 0xffffffffu)
        return -1;
    f->num = (uint32_t)(key >> 3);
    f->wt = (unsigned)(key & 7);
    f->v = 0;
    f->s.p = NULL;
    f->s.len = 0;
    if (f->num == 0)
        return -1;
    switch (f->wt) {
    case WT_VARINT:
        return rd_varint(r, &f->v);
    case WT_I64:
    case WT_I32:
        n = f->wt == WT_I64 ? 8 : 4;
        if (r->len - r->pos < n)
            return -1;
        for (i = 0; i < n; i++)
            f->v |= (uint64_t)r->p[r->pos + i] << (8 * i);
        r->pos += (size_t)n;
        return 0;
    case WT_LEN:
        if (rd_varint(r, &n) < 0 || n > r->len - r->pos)
            return -1;
        f->s.p = r->p + r->pos;
        f->s.len = (uint16_t)n; /* n <= payload length <= WPP_MAX_PAYLOAD */
        r->pos += (size_t)n;
        return 0;
    case WT_SGROUP:
        return skip_group(r, f->num, depth);
    case WT_EGROUP:
        return depth > 0 ? 0 : -1; /* an end-group without its start is malformed */
    default:
        return -1;
    }
}

/* protobuf int32/enum: the low 32 bits of the varint, two's complement. */
static int32_t as_i32(uint64_t v)
{
    uint32_t u = (uint32_t)v;
    return u <= 0x7fffffffu ? (int32_t)u : (int32_t)(-(int32_t)(~u) - 1);
}

static int64_t as_i64(uint64_t v)
{
    return v <= 0x7fffffffffffffffull ? (int64_t)v : -(int64_t)(~v) - 1;
}

/* Iterates over the fields of a payload: returns 1 with *f set, 0 at the end, -1 on malformed input. */
static int next_field(struct pb_rd *r, struct pb_field *f)
{
    if (r->pos >= r->len)
        return 0;
    return rd_field(r, f, 0) < 0 ? -1 : 1;
}

static int rd_init(struct pb_rd *r, const uint8_t *p, size_t len)
{
    r->p = p;
    r->len = len;
    r->pos = 0;
    return len <= WPP_MAX_PAYLOAD ? 0 : -1;
}

/* Helper for the decoders: a varint field (wrong wire type = unknown field, skipped). */
#define IS(f, n, w) ((f).num == (n) && (f).wt == (w))

int wpp_pb_validate(const uint8_t *p, size_t len)
{
    struct pb_rd r;
    struct pb_field f;
    int rc;

    if (rd_init(&r, p, len) < 0)
        return -1;
    while ((rc = next_field(&r, &f)) > 0) {
    }
    return rc;
}

int wpp_decode_start_request(const uint8_t *p, size_t len, struct wpp_start_request *m)
{
    struct pb_rd r;
    struct pb_field f;
    int rc;

    memset(m, 0, sizeof *m);
    if (rd_init(&r, p, len) < 0)
        goto bad;
    while ((rc = next_field(&r, &f)) > 0) {
        if (IS(f, 1, WT_LEN)) {
            m->ip_in = f.s;
            m->has_ip = 1;
        } else if (IS(f, 2, WT_VARINT)) {
            m->port = as_i32(f.v);
            m->has_port = 1;
        } else if (IS(f, 3, WT_VARINT)) {
            m->reason = as_i32(f.v);
            m->has_reason = 1;
        }
    }
    if (rc == 0)
        return 0;
bad:
    memset(m, 0, sizeof *m);
    return -1;
}

int wpp_decode_info_request(const uint8_t *p, size_t len)
{
    return wpp_pb_validate(p, len);
}

int wpp_decode_info_response(const uint8_t *p, size_t len, struct wpp_info_response *m)
{
    struct pb_rd r;
    struct pb_field f;
    int rc;

    memset(m, 0, sizeof *m);
    if (rd_init(&r, p, len) < 0)
        goto bad;
    while ((rc = next_field(&r, &f)) > 0) {
        if (IS(f, 1, WT_LEN))
            m->ssid_in = f.s;
        else if (IS(f, 2, WT_LEN))
            m->key_in = f.s;
        else if (IS(f, 3, WT_LEN))
            m->bssid_in = f.s;
        else if (IS(f, 4, WT_VARINT)) {
            m->security = as_i32(f.v);
            m->has_security = 1;
        } else if (IS(f, 5, WT_VARINT)) {
            m->ap_type = as_i32(f.v);
            m->has_ap_type = 1;
        }
    }
    if (rc == 0)
        return 0;
bad:
    memset(m, 0, sizeof *m);
    return -1;
}

static int add_channel(struct wpp_version_request *m, uint64_t v)
{
    if (m->n_channels < WPP_MAX_CHANNELS)
        m->channels[m->n_channels++] = as_i32(v);
    else
        m->channels_truncated = 1;
    return 0;
}

int wpp_decode_version_request(const uint8_t *p, size_t len, struct wpp_version_request *m)
{
    struct pb_rd r, packed;
    struct pb_field f;
    uint64_t v;
    int rc;

    memset(m, 0, sizeof *m);
    if (rd_init(&r, p, len) < 0)
        goto bad;
    while ((rc = next_field(&r, &f)) > 0) {
        if (IS(f, 1, WT_VARINT))
            m->major = as_i32(f.v);
        else if (IS(f, 2, WT_VARINT))
            m->minor = as_i32(f.v);
        else if (IS(f, 3, WT_VARINT)) {
            m->channel_type = as_i32(f.v);
            m->has_channel_type = 1;
        } else if (IS(f, 4, WT_VARINT))
            add_channel(m, f.v);
        else if (IS(f, 4, WT_LEN)) { /* a packed list is also legal for a repeated int32 */
            rd_init(&packed, f.s.p, f.s.len);
            while (packed.pos < packed.len) {
                if (rd_varint(&packed, &v) < 0)
                    goto bad;
                add_channel(m, v);
            }
        } else if (IS(f, 5, WT_LEN)) {
            if (wpp_pb_validate(f.s.p, f.s.len) < 0)
                goto bad;
            m->hu_info_raw = f.s;
            m->has_hu_info = 1;
        }
    }
    if (rc == 0)
        return 0;
bad:
    memset(m, 0, sizeof *m);
    return -1;
}

int wpp_decode_version_response(const uint8_t *p, size_t len, struct wpp_version_response *m)
{
    struct pb_rd r;
    struct pb_field f;
    int rc;

    memset(m, 0, sizeof *m);
    if (rd_init(&r, p, len) < 0)
        goto bad;
    while ((rc = next_field(&r, &f)) > 0) {
        if (IS(f, 1, WT_VARINT)) {
            m->major = as_i32(f.v);
            m->has_major = 1;
        } else if (IS(f, 2, WT_VARINT)) {
            m->minor = as_i32(f.v);
            m->has_minor = 1;
        } else if (IS(f, 3, WT_LEN))
            m->serial = f.s;
        else if (IS(f, 4, WT_VARINT)) {
            m->status = as_i32(f.v);
            m->has_status = 1;
        } else if (IS(f, 5, WT_VARINT)) {
            m->selected_channel_type = as_i32(f.v);
            m->has_selected_channel_type = 1;
        }
    }
    if (rc == 0)
        return 0;
bad:
    memset(m, 0, sizeof *m);
    return -1;
}

int wpp_decode_connect_status(const uint8_t *p, size_t len, struct wpp_connect_status *m)
{
    struct pb_rd r;
    struct pb_field f;
    int rc;

    memset(m, 0, sizeof *m);
    if (rd_init(&r, p, len) < 0)
        goto bad;
    while ((rc = next_field(&r, &f)) > 0) {
        if (IS(f, 1, WT_VARINT)) {
            m->status = as_i32(f.v);
            m->has_status = 1;
        } else if (IS(f, 2, WT_LEN))
            m->hint = f.s;
    }
    if (rc == 0)
        return 0;
bad:
    memset(m, 0, sizeof *m);
    return -1;
}

int wpp_decode_start_response(const uint8_t *p, size_t len, struct wpp_start_response *m)
{
    struct pb_rd r;
    struct pb_field f;
    int rc;

    memset(m, 0, sizeof *m);
    if (rd_init(&r, p, len) < 0)
        goto bad;
    while ((rc = next_field(&r, &f)) > 0) {
        if (IS(f, 1, WT_LEN)) {
            m->ip_in = f.s;
            m->has_ip = 1;
        } else if (IS(f, 2, WT_VARINT)) {
            m->port = as_i32(f.v);
            m->has_port = 1;
        } else if (IS(f, 3, WT_VARINT)) {
            m->status = as_i32(f.v);
            m->has_status = 1;
        }
    }
    if (rc == 0)
        return 0;
bad:
    memset(m, 0, sizeof *m);
    return -1;
}

int wpp_decode_ping(const uint8_t *p, size_t len, struct wpp_ping *m)
{
    struct pb_rd r;
    struct pb_field f;
    int rc;

    memset(m, 0, sizeof *m);
    if (rd_init(&r, p, len) < 0)
        goto bad;
    while ((rc = next_field(&r, &f)) > 0) {
        if (IS(f, 1, WT_VARINT)) {
            m->timestamp_ms = as_i64(f.v);
            m->has_timestamp = 1;
        }
    }
    if (rc == 0)
        return 0;
bad:
    memset(m, 0, sizeof *m);
    return -1;
}

/* ---- protobuf writer ---- */

struct pb_wr {
    uint8_t *buf;
    size_t cap, len;
    int err;
};

static void wr_byte(struct pb_wr *w, uint8_t b)
{
    if (w->len >= w->cap) {
        w->err = 1;
        return;
    }
    w->buf[w->len++] = b;
}

static void wr_varint(struct pb_wr *w, uint64_t v)
{
    while (v >= 0x80) {
        wr_byte(w, (uint8_t)(v | 0x80));
        v >>= 7;
    }
    wr_byte(w, (uint8_t)v);
}

static size_t varint_len(uint64_t v)
{
    size_t n = 1;
    while (v >= 0x80) {
        v >>= 7;
        n++;
    }
    return n;
}

static void wr_key(struct pb_wr *w, uint32_t num, unsigned wt)
{
    wr_varint(w, ((uint64_t)num << 3) | wt);
}

/* int32/enum/int64: negative values are sign-extended to 64 bits (10 bytes, spec §2). */
static void wr_int(struct pb_wr *w, uint32_t num, int64_t v)
{
    wr_key(w, num, WT_VARINT);
    wr_varint(w, (uint64_t)v);
}

static void wr_str(struct pb_wr *w, uint32_t num, const char *s)
{
    size_t n = strlen(s);

    if (n > WPP_MAX_PAYLOAD) {
        w->err = 1;
        return;
    }
    wr_key(w, num, WT_LEN);
    wr_varint(w, n);
    if (w->cap - w->len < n) {
        w->err = 1;
        return;
    }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
}

static void wr_begin(struct pb_wr *w, uint8_t *out, size_t cap)
{
    w->buf = out;
    w->cap = cap;
    w->len = 0;
    w->err = cap < WPP_HDR_LEN;
    if (!w->err)
        w->len = WPP_HDR_LEN;
}

static int wr_end(struct pb_wr *w, uint16_t type)
{
    size_t plen;

    if (w->err)
        return -1;
    plen = w->len - WPP_HDR_LEN;
    if (plen > WPP_MAX_PAYLOAD)
        return -1;
    w->buf[0] = (uint8_t)(plen >> 8);
    w->buf[1] = (uint8_t)plen;
    w->buf[2] = (uint8_t)(type >> 8);
    w->buf[3] = (uint8_t)type;
    return (int)w->len;
}

int wpp_encode_start_request(uint8_t *out, size_t cap, const struct wpp_start_request *m)
{
    struct pb_wr w;

    wr_begin(&w, out, cap);
    if (m->ip)
        wr_str(&w, 1, m->ip);
    if (m->has_port)
        wr_int(&w, 2, m->port);
    if (m->has_reason)
        wr_int(&w, 3, m->reason);
    return wr_end(&w, WPP_START_REQUEST);
}

int wpp_encode_info_request(uint8_t *out, size_t cap)
{
    struct pb_wr w;

    wr_begin(&w, out, cap);
    return wr_end(&w, WPP_INFO_REQUEST);
}

int wpp_encode_info_response(uint8_t *out, size_t cap, const struct wpp_info_response *m)
{
    struct pb_wr w;

    wr_begin(&w, out, cap);
    if (!m->ssid || !m->key || !m->bssid)
        return -1;
    wr_str(&w, 1, m->ssid);
    wr_str(&w, 2, m->key);
    wr_str(&w, 3, m->bssid);
    if (m->has_security)
        wr_int(&w, 4, m->security);
    if (m->has_ap_type)
        wr_int(&w, 5, m->ap_type);
    return wr_end(&w, WPP_INFO_RESPONSE);
}

int wpp_encode_version_request(uint8_t *out, size_t cap, const struct wpp_version_request *m)
{
    struct pb_wr w;
    size_t sub = 0, n;
    unsigned i;

    wr_begin(&w, out, cap);
    wr_int(&w, 1, m->major);
    wr_int(&w, 2, m->minor);
    if (m->has_channel_type)
        wr_int(&w, 3, m->channel_type);
    for (i = 0; i < m->n_channels && i < WPP_MAX_CHANNELS; i++)
        wr_int(&w, 4, m->channels[i]); /* unpacked, as the phone's schema says (spec §2.2) */
    for (i = 0; i < WPP_HU_INFO_FIELDS; i++) {
        if (!m->hu_info[i])
            continue;
        n = strlen(m->hu_info[i]);
        if (n > WPP_MAX_PAYLOAD)
            return -1;
        sub += 1 + varint_len(n) + n; /* fields 1..8: one-byte key */
    }
    if (sub) {
        wr_key(&w, 5, WT_LEN);
        wr_varint(&w, sub);
        for (i = 0; i < WPP_HU_INFO_FIELDS; i++)
            if (m->hu_info[i])
                wr_str(&w, i + 1, m->hu_info[i]);
    }
    return wr_end(&w, WPP_VERSION_REQUEST);
}

int wpp_encode_version_response(uint8_t *out, size_t cap, const struct wpp_version_response *m)
{
    struct pb_wr w;

    wr_begin(&w, out, cap);
    if (m->has_major)
        wr_int(&w, 1, m->major);
    if (m->has_minor)
        wr_int(&w, 2, m->minor);
    if (m->has_status)
        wr_int(&w, 4, m->status);
    if (m->has_selected_channel_type)
        wr_int(&w, 5, m->selected_channel_type);
    return wr_end(&w, WPP_VERSION_RESPONSE);
}

int wpp_encode_connect_status(uint8_t *out, size_t cap, const struct wpp_connect_status *m)
{
    struct pb_wr w;

    wr_begin(&w, out, cap);
    if (m->has_status)
        wr_int(&w, 1, m->status);
    return wr_end(&w, WPP_CONNECT_STATUS);
}

int wpp_encode_start_response(uint8_t *out, size_t cap, const struct wpp_start_response *m)
{
    struct pb_wr w;

    wr_begin(&w, out, cap);
    if (m->ip)
        wr_str(&w, 1, m->ip);
    if (m->has_port)
        wr_int(&w, 2, m->port);
    if (m->has_status)
        wr_int(&w, 3, m->status);
    return wr_end(&w, WPP_START_RESPONSE);
}

int wpp_encode_ping(uint8_t *out, size_t cap, uint16_t type, const struct wpp_ping *m)
{
    struct pb_wr w;

    if (type != WPP_PING_REQUEST && type != WPP_PING_RESPONSE)
        return -1;
    wr_begin(&w, out, cap);
    if (m->has_timestamp)
        wr_int(&w, 1, m->timestamp_ms);
    return wr_end(&w, type);
}

const char *wpp_type_name(unsigned type)
{
    static const char *const names[] = {
        "?", "StartRequest", "InfoRequest", "InfoResponse", "VersionRequest", "VersionResponse",
        "ConnectStatus", "StartResponse", "PingRequest", "PingResponse",
    };
    return type < sizeof names / sizeof names[0] ? names[type] : "?";
}
