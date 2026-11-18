/*
 * Randomized chunking test of the frame decoder plus a fuzz-lite pass over the protobuf decoders and
 * the state machine. Fixed seed: every run feeds the same bytes. Memory errors show up under the
 * sanitizer build (make test runs it); here we check that frames come out exactly as they went in.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wpp_hu.h"
#include "wpp_proto.h"

static uint32_t rng_state = 0x5eed1234u;

static uint32_t rnd(void) /* xorshift32 */
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return rng_state = x;
}

static uint32_t below(uint32_t n)
{
    return rnd() % n;
}

#define FRAMES 64
static uint8_t stream[FRAMES * WPP_MAX_FRAME];
static uint16_t ftype[FRAMES], flen[FRAMES];
static size_t foff[FRAMES];

static int chunking_round(void)
{
    struct wpp_framer f;
    struct wpp_frame fr;
    size_t n = 0, pos = 0, used;
    unsigned i, got = 0, nframes = 1 + below(FRAMES);
    int ok = 1;

    for (i = 0; i < nframes; i++) {
        uint16_t len;
        unsigned k;
        /* mostly short frames, sometimes empty, sometimes the 1024 maximum */
        switch (below(4)) {
        case 0: len = 0; break;
        case 1: len = WPP_MAX_PAYLOAD; break;
        default: len = (uint16_t)below(64); break;
        }
        ftype[i] = (uint16_t)below(0x10000);
        flen[i] = len;
        stream[n++] = (uint8_t)(len >> 8);
        stream[n++] = (uint8_t)len;
        stream[n++] = (uint8_t)(ftype[i] >> 8);
        stream[n++] = (uint8_t)ftype[i];
        foff[i] = n;
        for (k = 0; k < len; k++)
            stream[n++] = (uint8_t)rnd();
    }
    wpp_framer_reset(&f);
    while (pos < n) {
        size_t chunk = 1 + below(below(2) ? 8 : 3000);
        size_t off = 0;
        if (chunk > n - pos)
            chunk = n - pos;
        while (off < chunk) {
            enum wpp_feed_result r = wpp_framer_feed(&f, stream + pos + off, chunk - off, &used, &fr);
            off += used;
            if (r == WPP_FEED_OVERSIZE)
                return 0;
            if (r == WPP_FEED_FRAME) {
                if (got >= nframes || fr.type != ftype[got] || fr.len != flen[got] ||
                    memcmp(fr.payload, stream + foff[got], fr.len) != 0)
                    ok = 0;
                got++;
            } else if (off != chunk) {
                ok = 0; /* NEED_MORE must consume everything */
            }
        }
        pos += chunk;
    }
    return ok && got == nframes && f.have == 0;
}

/* Random payloads (half of them mutated valid messages) through every decoder: no crash, and a
   decoder either succeeds or leaves the default message. */
static int decoder_round(void)
{
    uint8_t p[96];
    size_t n = below(sizeof p), i;
    struct wpp_start_request a;
    struct wpp_info_response b;
    struct wpp_version_request c;
    struct wpp_version_response d;
    struct wpp_connect_status e;
    struct wpp_start_response g;
    struct wpp_ping h;
    int v;

    for (i = 0; i < n; i++)
        p[i] = (uint8_t)rnd();
    if (below(2) && n >= 4) { /* plausible keys make deeper paths reachable */
        static const uint8_t keys[] = {0x08, 0x0a, 0x10, 0x12, 0x18, 0x1a, 0x20, 0x22, 0x23, 0x24, 0x2a, 0x0d, 0x09, 0x0b, 0x0c};
        for (i = 0; i < n; i += 1 + below(4))
            p[i] = keys[below(sizeof keys)];
    }
    v = wpp_pb_validate(p, n);
    /* the decoders walk the same structure: they fail exactly when validate fails, and a failed
       decode leaves the default message */
    if (wpp_decode_start_request(p, n, &a) != v || (v < 0 && (a.has_ip || a.has_port)))
        return 0;
    if (wpp_decode_info_response(p, n, &b) != v || (v < 0 && (b.ssid_in.len || b.has_security)))
        return 0;
    if (wpp_decode_version_response(p, n, &d) != v || (v < 0 && d.has_status))
        return 0;
    if (wpp_decode_connect_status(p, n, &e) != v || (v < 0 && e.has_status))
        return 0;
    if (wpp_decode_start_response(p, n, &g) != v || (v < 0 && g.has_status))
        return 0;
    if (wpp_decode_ping(p, n, &h) != v || (v < 0 && h.has_timestamp))
        return 0;
    if (wpp_decode_info_request(p, n) != v)
        return 0;
    /* VersionRequest also checks its packed list and sub-message, so it may fail more often */
    if ((wpp_decode_version_request(p, n, &c) == 0 && v < 0) || c.n_channels > WPP_MAX_CHANNELS)
        return 0;
    return 1;
}

/* Random frames (valid lengths, random types 0..12 and payloads) in random chunks into the state
   machine, never draining for a while: it must not crash and must keep its invariants. */
static int hu_round(struct wpp_hu *hu, int64_t *now)
{
    uint8_t b[300];
    size_t n = 0, pos = 0;
    unsigned i, frames = 1 + below(8);
    const uint8_t *p;
    struct wpp_hu_event ev;
    static const struct wpp_ap ap = {"MZD", "password1", "02:00:00:00:00:01", "192.168.53.1", 5288, 2437};

    for (i = 0; i < frames; i++) {
        uint16_t len = (uint16_t)below(24);
        unsigned k;
        b[n++] = 0;
        b[n++] = (uint8_t)len;
        b[n++] = 0;
        b[n++] = (uint8_t)below(13);
        for (k = 0; k < len; k++)
            b[n++] = (uint8_t)rnd();
    }
    while (pos < n) {
        size_t chunk = 1 + below(40);
        if (chunk > n - pos)
            chunk = n - pos;
        wpp_hu_on_bytes(hu, b + pos, chunk, *now);
        pos += chunk;
    }
    *now += below(4000);
    wpp_hu_on_tick(hu, *now);
    switch (below(10)) {
    case 0: wpp_hu_clear_ap(hu, *now); break;
    case 1: wpp_hu_set_ap(hu, &ap, *now); break;
    case 2: wpp_hu_on_disconnect(hu); wpp_hu_on_connect(hu, *now); break;
    case 3:
    case 4: wpp_hu_out_consume(hu, wpp_hu_out_peek(hu, &p)); break;
    default: break;
    }
    while (wpp_hu_poll_event(hu, &ev)) {
    }
    return wpp_hu_out_peek(hu, &p) <= WPP_HU_OUT_CAP && hu->ping_n <= WPP_HU_MAX_PINGS &&
           hu->info_pending <= WPP_HU_MAX_PENDING && !wpp_hu_failed(hu);
}

int main(void)
{
    static struct wpp_hu hu;
    unsigned i, bad = 0, rounds_chunk = 400, rounds_dec = 20000, rounds_hu = 3000;
    int64_t now = 0;

    for (i = 0; i < rounds_chunk; i++)
        bad += !chunking_round();
    for (i = 0; i < rounds_dec; i++)
        bad += !decoder_round();
    wpp_hu_init(&hu, NULL);
    wpp_hu_on_connect(&hu, now);
    for (i = 0; i < rounds_hu; i++)
        bad += !hu_round(&hu, &now);
    printf("test_fuzz: %u chunking rounds, %u decoder rounds, %u state-machine rounds, %u failures\n",
           rounds_chunk, rounds_dec, rounds_hu, bad);
    return bad ? 1 : 0;
}
