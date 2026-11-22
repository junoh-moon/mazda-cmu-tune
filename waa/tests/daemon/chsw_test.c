/* The channel-switch sender against recorded/constructed netlink buffers:
   the bytes it sends (assembled here from the documented numbers, not from
   its own builders) and what it makes of an ACK, an error and the event. */
#include "../../daemon/chsw.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                         \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

/* ---- a scripted kernel ------------------------------------------------- */
struct fake {
    uint8_t in[8][1024];
    size_t in_len[8];
    int ins, next;
    uint8_t out[4][256];
    size_t out_len[4];
    int outs;
    uint32_t joined;
    int join_rc;
    int64_t clock;
    int delay_ms[8]; /* clock advance before each datagram */
};

static int f_send(void *ctx, const void *buf, size_t len)
{
    struct fake *f = ctx;
    if (f->outs >= 4 || len > sizeof f->out[0])
        return -1;
    memcpy(f->out[f->outs], buf, len);
    f->out_len[f->outs++] = len;
    return 0;
}

static ssize_t f_recv(void *ctx, void *buf, size_t cap, int timeout_ms)
{
    struct fake *f = ctx;
    if (f->next >= f->ins || f->delay_ms[f->next] > timeout_ms) {
        f->clock += timeout_ms;
        if (f->next < f->ins)
            f->delay_ms[f->next] -= timeout_ms;
        return 0;
    }
    f->clock += f->delay_ms[f->next];
    size_t n = f->in_len[f->next] < cap ? f->in_len[f->next] : cap;
    memcpy(buf, f->in[f->next], n);
    f->next++;
    return (ssize_t)n;
}

static int f_join(void *ctx, uint32_t group)
{
    struct fake *f = ctx;
    f->joined = group;
    return f->join_rc;
}

static int64_t f_now(void *ctx)
{
    return ((struct fake *)ctx)->clock;
}

/* ---- message assembly in the test ------------------------------------- */
static size_t put16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    return 2;
}
static size_t put32(uint8_t *p, uint32_t v)
{
    put16(p, v & 0xffff);
    put16(p + 2, v >> 16);
    return 4;
}
static size_t nla(uint8_t *p, unsigned type, const void *data, size_t len)
{
    put16(p, (unsigned)(4 + len));
    put16(p + 2, type);
    memcpy(p + 4, data, len);
    size_t padded = (4 + len + 3) & ~(size_t)3;
    memset(p + 4 + len, 0, padded - 4 - len);
    return padded;
}
static size_t nla32(uint8_t *p, unsigned type, uint32_t v)
{
    uint8_t b[4];
    put32(b, v);
    return nla(p, type, b, 4);
}
/* nlmsghdr + genlmsghdr around attributes already at p + 20 */
static size_t msg(uint8_t *p, unsigned type, unsigned flags, uint32_t seq, unsigned cmd, size_t attrs)
{
    put32(p, (uint32_t)(20 + attrs));
    put16(p + 4, type);
    put16(p + 6, flags);
    put32(p + 8, seq);
    put32(p + 12, 0);
    p[16] = (uint8_t)cmd;
    p[17] = 1;
    p[18] = p[19] = 0;
    return 20 + attrs;
}
static size_t error_msg(uint8_t *p, uint32_t seq, int err)
{
    put32(p, 36);
    put16(p + 4, 2); /* NLMSG_ERROR */
    put16(p + 6, 0);
    put32(p + 8, seq);
    put32(p + 12, 0);
    put32(p + 16, (uint32_t)err);
    memset(p + 20, 0, 16); /* the request's header, not read */
    put32(p + 28, seq);
    return 36;
}

enum { FAMILY = 0x1c, MLME = 6, IFINDEX = 5 };

/* CTRL_CMD_NEWFAMILY (1) as the TI kernel answers: id, name, groups. */
static size_t family_answer(uint8_t *p, uint32_t seq, int with_mlme)
{
    uint8_t *a = p + 20, grp[64], grps[256];
    size_t n = 0, g, gs = 0;
    n += nla(a + n, 2, "nl80211", 8);
    uint8_t id[2];
    put16(id, FAMILY);
    n += nla(a + n, 1, id, 2);
    static const char *names[] = {"config", "scan", "regulatory", "mlme"};
    for (unsigned i = 0; i < 4; i++) {
        if (i == 3 && !with_mlme)
            break;
        g = nla(grp, 1, names[i], strlen(names[i]) + 1);
        g += nla32(grp + g, 2, 3 + i);
        gs += nla(grps + gs, i + 1, grp, g); /* 3.0 sets no NLA_F_NESTED */
    }
    n += nla(a + n, 7, grps, gs);
    return msg(p, 0x10, 0, seq, 1, n);
}

static size_t notify(uint8_t *p, unsigned cmd, uint32_t ifindex, uint32_t freq)
{
    uint8_t *a = p + 20;
    size_t n = nla32(a, 3, ifindex);
    n += nla32(a + n, 38, freq);
    n += nla32(a + n, 39, 1);
    return msg(p, FAMILY, 0, 0, cmd, n);
}

static void push(struct fake *f, int delay, const uint8_t *b, size_t len)
{
    memcpy(f->in[f->ins], b, len);
    f->in_len[f->ins] = len;
    f->delay_ms[f->ins++] = delay;
}

static void run(struct fake *f, struct chsw_result *r, char *line, size_t cap)
{
    struct chsw_io io = {f, f_send, f_recv, f_join, f_now};
    chsw_run(&io, IFINDEX, 2412, 5, 1500, r);
    chsw_format(r, line, cap);
}

int main(void)
{
    uint8_t want[64], b[1024];
    size_t n;
    char line[160];
    struct chsw_result r;

    /* CTRL_CMD_GETFAMILY (3, version 1) for "nl80211" on GENL_ID_CTRL (0x10), NLM_F_REQUEST. */
    static const uint8_t getfamily[] = {32, 0, 0, 0, 0x10, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0,
                                        3, 1, 0, 0, 12, 0, 2, 0, 'n', 'l', '8', '0', '2', '1', '1', 0};
    n = chsw_family_request(want, sizeof want, 1);
    CHECK(n == sizeof getfamily && !memcmp(want, getfamily, n));

    /* Command 103 with ifindex (3), freq (38) 2412, channel type (39) HT20 = 1,
       count (170) 5, NLM_F_REQUEST | NLM_F_ACK; no block-TX flags (171, 172). */
    static const uint8_t ap_ch_switch[] = {52, 0, 0, 0, 0x1c, 0, 5, 0, 2, 0, 0, 0, 0, 0, 0, 0,
                                           103, 0, 0, 0,
                                           8, 0, 3, 0, 5, 0, 0, 0,
                                           8, 0, 38, 0, 0x6c, 0x09, 0, 0,
                                           8, 0, 39, 0, 1, 0, 0, 0,
                                           8, 0, 170, 0, 5, 0, 0, 0};
    n = chsw_switch_request(want, sizeof want, FAMILY, 2, IFINDEX, 2412, 5);
    CHECK(n == sizeof ap_ch_switch && !memcmp(want, ap_ch_switch, n));
    CHECK(chsw_switch_request(want, 40, FAMILY, 2, IFINDEX, 2412, 5) == 0); /* too small */

    /* Family answer: id and the mlme group; another seq is not this answer. */
    uint16_t fam = 0;
    uint32_t grp = 0;
    n = family_answer(b, 1, 1);
    CHECK(chsw_family_answer(b, n, 1, &fam, &grp) == 0 && fam == FAMILY && grp == MLME);
    CHECK(chsw_family_answer(b, n, 7, &fam, &grp) == -1);
    n = error_msg(b, 1, -ENOENT);
    CHECK(chsw_family_answer(b, n, 1, &fam, &grp) == ENOENT);

    /* 1. The switch completes: ACK, an unrelated mlme event, an event for
       another interface, then ours 530 ms after the request. */
    struct fake f;
    memset(&f, 0, sizeof f);
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 20, b, error_msg(b, 2, 0));
    push(&f, 100, b, notify(b, 19, IFINDEX, 0));
    push(&f, 100, b, notify(b, 88, IFINDEX + 1, 2462));
    push(&f, 310, b, notify(b, 88, IFINDEX, 2412));
    run(&f, &r, line, sizeof line);
    CHECK(f.outs == 2 && f.out_len[0] == sizeof getfamily && !memcmp(f.out[0], getfamily, sizeof getfamily));
    CHECK(f.out_len[1] == sizeof ap_ch_switch && !memcmp(f.out[1], ap_ch_switch, sizeof ap_ch_switch));
    CHECK(f.joined == MLME);
    CHECK(!strcmp(line, "chsw sent=1 req=0 event=1 event_ms=530 event_freq=2412"));

    /* 2. The kernel refuses (EOPNOTSUPP): the answer comes at once, no wait for an event. */
    memset(&f, 0, sizeof f);
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, -EOPNOTSUPP));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(line, "chsw sent=1 req=95 event=0 event_ms=-1 event_freq=0"));
    CHECK(f.clock < 100);

    /* 3. Acknowledged, no event within the bound (the firmware never completes). */
    memset(&f, 0, sizeof f);
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(line, "chsw sent=1 req=0 event=0 event_ms=-1 event_freq=0"));
    CHECK(f.clock >= 1500 && f.clock <= 1510);

    /* 4. No answer at all: bounded, req=-1. */
    memset(&f, 0, sizeof f);
    push(&f, 3, b, family_answer(b, 1, 1));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(line, "chsw sent=1 req=-1 event=0 event_ms=-1 event_freq=0"));
    CHECK(f.clock <= 1510);

    /* 5. The event before the ACK still counts (both are read until the bound). */
    memset(&f, 0, sizeof f);
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 400, b, notify(b, 88, IFINDEX, 2412));
    push(&f, 1, b, error_msg(b, 2, 0));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(line, "chsw sent=1 req=0 event=1 event_ms=400 event_freq=2412"));

    /* 5b. A command 88 for wlan0 that names another frequency (or none) is no completion of
       this switch (adv14 codex): event=2 with what it named, read on to the bound; the one that
       names the requested frequency still counts after it. */
    memset(&f, 0, sizeof f);
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    push(&f, 200, b, notify(b, 88, IFINDEX, 2437));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(line, "chsw sent=1 req=0 event=2 event_ms=205 event_freq=2437"));
    CHECK(f.clock >= 1500 && f.clock <= 1510);
    memset(&f, 0, sizeof f);
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    push(&f, 100, b, notify(b, 88, IFINDEX, 0));
    push(&f, 300, b, notify(b, 88, IFINDEX, 2412));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(line, "chsw sent=1 req=0 event=1 event_ms=405 event_freq=2412"));

    /* 6. Never a request that could not be observed: no nl80211 family,
       no mlme group, or the group cannot be joined. */
    memset(&f, 0, sizeof f);
    push(&f, 3, b, error_msg(b, 1, -ENOENT));
    run(&f, &r, line, sizeof line);
    CHECK(f.outs == 1 && !strcmp(line, "chsw sent=0 req=2 event=0 event_ms=-1 event_freq=0"));
    memset(&f, 0, sizeof f);
    push(&f, 3, b, family_answer(b, 1, 0));
    run(&f, &r, line, sizeof line);
    CHECK(f.outs == 1 && r.sent == 0 && r.req == ENOENT);
    memset(&f, 0, sizeof f);
    f.join_rc = -1;
    errno = EPERM;
    push(&f, 3, b, family_answer(b, 1, 1));
    run(&f, &r, line, sizeof line);
    CHECK(f.outs == 1 && r.sent == 0);
    memset(&f, 0, sizeof f);
    run(&f, &r, line, sizeof line); /* no family answer at all */
    CHECK(f.outs == 1 && !strcmp(line, "chsw sent=0 req=-1 event=0 event_ms=-1 event_freq=0"));

    /* 7. Malformed input never reads outside the datagram. */
    memset(&f, 0, sizeof f);
    n = family_answer(b, 1, 1);
    b[20] = 0xff; /* first attribute claims more than the message */
    push(&f, 3, b, n);
    run(&f, &r, line, sizeof line);
    CHECK(r.sent == 0);
    memset(&f, 0, sizeof f);
    push(&f, 3, b, family_answer(b, 1, 1));
    n = notify(b, 88, IFINDEX, 2412);
    b[0] = (uint8_t)(n + 40); /* nlmsg_len beyond the datagram */
    push(&f, 10, b, n);
    push(&f, 10, b, error_msg(b, 2, 0));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(line, "chsw sent=1 req=0 event=0 event_ms=-1 event_freq=0"));
    srand(7);
    for (int round = 0; round < 2000; round++) {
        memset(&f, 0, sizeof f);
        push(&f, 3, b, family_answer(b, 1, 1));
        size_t len = (size_t)(rand() % 200);
        for (size_t i = 0; i < len; i++)
            b[i] = (uint8_t)rand();
        push(&f, 3, b, len);
        run(&f, &r, line, sizeof line);
        CHECK(r.sent == 1);
    }

    if (failures)
        return 1;
    puts("PASS chsw: request bytes, family/group, ACK, error, event, bounds, malformed input");
    return 0;
}
