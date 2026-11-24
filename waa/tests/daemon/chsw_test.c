/* The channel-switch sequencer against a scripted kernel (constructed netlink
   buffers) and a scripted hostapd control socket: the bytes it sends (assembled
   here from the documented numbers, not from its own builders), the order of the
   beacon changes around command 103, and what it makes of an ACK, an error and the
   event. Plus the measurement parsers (echo replies, the ping train's gap, inet_diag). */
#include "../../daemon/chsw.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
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

/* ---- a scripted kernel and hostapd ----------------------------------- */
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
    int delay_ms[8];    /* clock advance before each datagram */
    int send_ms;        /* the kernel holding command 103 (TX flush, firmware command) */
    char journal[2048]; /* every netlink send and control command, in order */
    const char *answer[8]; /* hostapd's answers to the control commands in turn (NULL: none in time) */
    int ctls;
    int ht_start, ht_after_event; /* ieee80211n in STATUS before and after hostapd took command 88 */
    unsigned freq_after_event;
    int took_event, ht_set;
    int lag; /* STATUS answers before hostapd has taken command 88 itself (its own socket) */
};

static void note(struct fake *f, const char *what)
{
    size_t n = strlen(f->journal);
    snprintf(f->journal + n, sizeof f->journal - n, "%s%s", n ? "|" : "", what);
}

static int f_send(void *ctx, const void *buf, size_t len)
{
    struct fake *f = ctx;
    if (f->outs >= 4 || len > sizeof f->out[0])
        return -1;
    memcpy(f->out[f->outs], buf, len);
    f->out_len[f->outs++] = len;
    const uint8_t *b = buf;
    if (len > 16 && b[16] == 103) {
        char at[32];
        snprintf(at, sizeof at, "103@%lld", (long long)f->clock);
        note(f, at);
        f->clock += f->send_ms;
    } else
        note(f, "getfamily");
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
    if (n > 16 && f->in[f->next][16] == 88)
        f->took_event = 1; /* hostapd follows the kernel's event (driver_nl80211, hostapd_event_ch_switch) */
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

static int f_ctl(void *ctx, const char *cmd, char *reply, size_t cap, int timeout_ms)
{
    struct fake *f = ctx;
    char line[96];
    if (!strcmp(cmd, "STATUS")) {
        int took = f->took_event && f->lag <= 0;
        if (f->took_event && f->lag > 0)
            f->lag--;
        int ht = took && !f->ht_set ? f->ht_after_event : f->ht_start;
        unsigned freq = took ? f->freq_after_event : 2437;
        f->clock += 2;
        return snprintf(reply, cap, "state=ENABLED\nphy=phy0\nfreq=%u\nchannel=6\nieee80211n=%d\nnum_sta[0]=1\n",
                        freq, ht);
    }
    snprintf(line, sizeof line, "%s", cmd);
    note(f, line);
    if (!strncmp(cmd, "SET ieee80211n ", 15))
        f->ht_set = 1;
    const char *a = f->ctls < 8 ? f->answer[f->ctls] : "OK\n";
    f->ctls++;
    if (!a) {
        f->clock += timeout_ms;
        return -1;
    }
    f->clock += 5;
    return snprintf(reply, cap, "%s", a);
}

static void f_idle(void *ctx, int ms)
{
    struct fake *f = ctx;
    char line[32];
    snprintf(line, sizeof line, "idle %d", ms);
    note(f, line);
    f->clock += ms;
}

static void fresh(struct fake *f)
{
    memset(f, 0, sizeof *f);
    for (int i = 0; i < 8; i++)
        f->answer[i] = "OK\n";
    f->ht_start = f->ht_after_event = 1;
    f->freq_after_event = 2412;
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
    struct chsw_io io = {f, f_send, f_recv, f_join, f_now, f_ctl, f_idle};
    struct chsw_plan plan = {IFINDEX, 2412, 5, 500, 2000};
    chsw_run(&io, &plan, r);
    chsw_format(r, line, cap);
}

/* the deadline for count 5: 500 + 7 x 103 + 1000 */
enum { DEADLINE = 2221 };
#define SET_CSA "SET vendor_elements 2503000105"
#define CLEAR "SET vendor_elements "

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

    /* The announcement: element 37, length 3, mode 0, the target's channel, the count. */
    char cmd[64];
    CHECK(chsw_element_command(cmd, sizeof cmd, 2412, 5) && !strcmp(cmd, SET_CSA));
    CHECK(chsw_element_command(cmd, sizeof cmd, 2437, 7) && !strcmp(cmd, "SET vendor_elements 2503000607"));
    CHECK(chsw_element_command(cmd, sizeof cmd, 2472, 5) && !strcmp(cmd, "SET vendor_elements 2503000d05"));
    CHECK(!chsw_element_command(cmd, sizeof cmd, 2484, 5) && !chsw_element_command(cmd, sizeof cmd, 2413, 5));
    CHECK(chsw_deadline_ms(5) == DEADLINE);

    /* 1. The switch completes. The element goes in (both answers OK) after the lead-in, command
       103 at once after it (the kernel holds the send 300 ms: TX flush, firmware command), the
       ACK, an unrelated mlme event, an event for another interface, then ours 530 ms after the
       request; only then the element goes out again, then the tail of the measurement. */
    struct fake f;
    fresh(&f);
    f.send_ms = 300;
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 20, b, error_msg(b, 2, 0));
    push(&f, 100, b, notify(b, 19, IFINDEX, 0));
    push(&f, 100, b, notify(b, 88, IFINDEX + 1, 2462));
    push(&f, 10, b, notify(b, 88, IFINDEX, 2412));
    run(&f, &r, line, sizeof line);
    CHECK(f.outs == 2 && f.out_len[0] == sizeof getfamily && !memcmp(f.out[0], getfamily, sizeof getfamily));
    CHECK(f.out_len[1] == sizeof ap_ch_switch && !memcmp(f.out[1], ap_ch_switch, sizeof ap_ch_switch));
    CHECK(f.joined == MLME);
    CHECK(!strcmp(f.journal, "getfamily|idle 500|" SET_CSA "|UPDATE_BEACON|103@515|" CLEAR "|UPDATE_BEACON|idle 2000"));
    CHECK(!strcmp(line, "chsw setup=0 set=1 update=1 sent=1 req=0 req_ms=300 event=1 event_ms=530 event_freq=2412 "
                        "clear=1 ht=1 hostapd_freq=2412"));
    if (strcmp(line, "chsw setup=0 set=1 update=1 sent=1 req=0 req_ms=300 event=1 event_ms=530 event_freq=2412 "
                     "clear=1 ht=1 hostapd_freq=2412"))
        fprintf(stderr, "  got %s\n  journal %s\n", line, f.journal);

    /* 2. The completion deadline starts after the send: a kernel that holds the request 1.4 s
       (v1.6.4's 1.5 s, counted from before the family lookup, ended inside it) and a completion
       2.2 s after the send still counts; one past the deadline does not, and then nothing more is
       sent: the element stays (the firmware may still be counting on it). */
    fresh(&f);
    f.send_ms = 1400;
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    push(&f, DEADLINE - 5 - 10, b, notify(b, 88, IFINDEX, 2412));
    run(&f, &r, line, sizeof line);
    CHECK(r.event == 1 && r.event_ms == 1400 + DEADLINE - 10 && r.req_ms == 1400 && r.clear == 1);
    fresh(&f);
    f.send_ms = 1400;
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    push(&f, DEADLINE - 5 + 10, b, notify(b, 88, IFINDEX, 2412));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(line, "chsw setup=0 set=1 update=1 sent=1 req=0 req_ms=1400 event=0 event_ms=-1 event_freq=0 "
                        "clear=-2 ht=-1 hostapd_freq=0"));
    CHECK(!strcmp(f.journal, "getfamily|idle 500|" SET_CSA "|UPDATE_BEACON|103@515"));
    CHECK(f.clock == 515 + 1400 + DEADLINE);

    /* 3. hostapd refuses the element or the beacon update, or does not answer: no command 103,
       and the beacon is restored (the element out, the beacon rebuilt). */
    for (int which = 0; which < 4; which++) {
        fresh(&f);
        f.answer[which / 2] = which % 2 ? NULL : "FAIL\n";
        push(&f, 3, b, family_answer(b, 1, 1));
        run(&f, &r, line, sizeof line);
        CHECK(f.outs == 1 && r.sent == 0 && r.req == -1 && r.event == 0 && r.clear == 1);
        CHECK(which / 2 ? r.set == 1 && r.update == (which % 2 ? -1 : 0) : r.set == (which % 2 ? -1 : 0) && r.update == -2);
        CHECK(!strcmp(f.journal, which / 2 ? "getfamily|idle 500|" SET_CSA "|UPDATE_BEACON|" CLEAR "|UPDATE_BEACON"
                                           : "getfamily|idle 500|" SET_CSA "|" CLEAR "|UPDATE_BEACON"));
    }
    fresh(&f);
    f.answer[1] = "FAIL\n";
    push(&f, 3, b, family_answer(b, 1, 1));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(line, "chsw setup=0 set=1 update=0 sent=0 req=-1 req_ms=-1 event=0 event_ms=-1 event_freq=0 "
                        "clear=1 ht=-1 hostapd_freq=0"));

    /* 4. The kernel refuses (EOPNOTSUPP; EBUSY: a switch already pending; EINVAL): its answer
       comes at once and the firmware never got the request, so the element goes out at once
       (left in, it would announce a switch that never comes: the phone could leave alone). */
    int refusals[] = {EOPNOTSUPP, EBUSY, EINVAL};
    for (unsigned i = 0; i < 3; i++) {
        fresh(&f);
        push(&f, 3, b, family_answer(b, 1, 1));
        push(&f, 5, b, error_msg(b, 2, -refusals[i]));
        run(&f, &r, line, sizeof line);
        CHECK(r.sent == 1 && r.req == refusals[i] && r.event == 0 && r.clear == 1);
        CHECK(!strcmp(f.journal, "getfamily|idle 500|" SET_CSA "|UPDATE_BEACON|103@515|" CLEAR "|UPDATE_BEACON"));
        CHECK(f.clock < 600);
    }

    /* 5. No answer at all to the request: bounded, req=-1, nothing more sent. */
    fresh(&f);
    push(&f, 3, b, family_answer(b, 1, 1));
    run(&f, &r, line, sizeof line);
    CHECK(r.sent == 1 && r.req == -1 && r.event == 0 && r.clear == -2);
    CHECK(!strcmp(f.journal, "getfamily|idle 500|" SET_CSA "|UPDATE_BEACON|103@515"));
    CHECK(f.clock == 515 + DEADLINE);

    /* 6. The event before the ACK still counts. */
    fresh(&f);
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 400, b, notify(b, 88, IFINDEX, 2412));
    push(&f, 1, b, error_msg(b, 2, 0));
    run(&f, &r, line, sizeof line);
    CHECK(r.req == 0 && r.event == 1 && r.event_ms == 400 && r.clear == 1);

    /* 7. A command 88 for wlan0 that names another frequency (or none) is no completion of this
       switch (event=2 with what it named), but it ends the switch in mac80211 and the firmware:
       the element goes out. */
    fresh(&f);
    f.freq_after_event = 2462;
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    push(&f, 200, b, notify(b, 88, IFINDEX, 2462));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(line, "chsw setup=0 set=1 update=1 sent=1 req=0 req_ms=0 event=2 event_ms=205 event_freq=2462 "
                        "clear=1 ht=1 hostapd_freq=2462"));
    CHECK(!strcmp(f.journal, "getfamily|idle 500|" SET_CSA "|UPDATE_BEACON|103@515|" CLEAR "|UPDATE_BEACON|idle 2000"));

    /* 8. hostapd 2.6 sets ieee80211n from the event (HT20: 1). A start value of 0 is set back
       before the beacon is rebuilt; a value that cannot be set back says so. */
    fresh(&f);
    f.ht_start = 0;
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    push(&f, 500, b, notify(b, 88, IFINDEX, 2412));
    run(&f, &r, line, sizeof line);
    CHECK(r.ht == 2 && r.clear == 1);
    CHECK(!strcmp(f.journal, "getfamily|idle 500|" SET_CSA "|UPDATE_BEACON|103@515|" CLEAR
                             "|SET ieee80211n 0|UPDATE_BEACON|idle 2000"));
    fresh(&f);
    f.ht_start = 0;
    f.answer[3] = "FAIL\n";
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    push(&f, 500, b, notify(b, 88, IFINDEX, 2412));
    run(&f, &r, line, sizeof line);
    CHECK(r.ht == 0 && r.clear == 1);
    /* the element cannot be taken out: clear=0, the row says so */
    fresh(&f);
    f.answer[2] = "FAIL\n";
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    push(&f, 500, b, notify(b, 88, IFINDEX, 2412));
    run(&f, &r, line, sizeof line);
    CHECK(r.event == 1 && r.clear == 0);

    /* 8b. hostapd reads command 88 from its own socket: the beacon is rebuilt only once it has
       taken it (STATUS names the new frequency), or its DS and HT channel stay the old ones. It is
       waited for, 20 ms at a time, at most 500 ms; then the element goes out anyway. */
    fresh(&f);
    f.lag = 3;
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    push(&f, 500, b, notify(b, 88, IFINDEX, 2412));
    run(&f, &r, line, sizeof line);
    CHECK(!strcmp(f.journal, "getfamily|idle 500|" SET_CSA "|UPDATE_BEACON|103@515|idle 20|idle 20|idle 20|" CLEAR
                             "|UPDATE_BEACON|idle 2000"));
    CHECK(r.clear == 1 && r.hostapd_freq == 2412);
    fresh(&f);
    f.lag = 1000;
    push(&f, 3, b, family_answer(b, 1, 1));
    push(&f, 5, b, error_msg(b, 2, 0));
    push(&f, 500, b, notify(b, 88, IFINDEX, 2412));
    run(&f, &r, line, sizeof line);
    CHECK(r.clear == 1 && r.hostapd_freq == 2437 && r.ht == 1);
    CHECK(f.clock <= 515 + 505 + 500 + 30 * 2 + 3 * 5 + 2 * 2 + 2000 + 40);

    /* 9. Never anything that could not be observed or undone: no nl80211 family, no mlme group,
       the group cannot be joined, no answer: no beacon change, no request. */
    fresh(&f);
    push(&f, 3, b, error_msg(b, 1, -ENOENT));
    run(&f, &r, line, sizeof line);
    CHECK(f.outs == 1 && !strcmp(f.journal, "getfamily"));
    CHECK(!strcmp(line, "chsw setup=2 set=-2 update=-2 sent=0 req=-1 req_ms=-1 event=0 event_ms=-1 event_freq=0 "
                        "clear=-2 ht=-1 hostapd_freq=0"));
    fresh(&f);
    push(&f, 3, b, family_answer(b, 1, 0));
    run(&f, &r, line, sizeof line);
    CHECK(f.outs == 1 && r.sent == 0 && r.setup == ENOENT && !strcmp(f.journal, "getfamily"));
    fresh(&f);
    f.join_rc = -1;
    errno = EPERM;
    push(&f, 3, b, family_answer(b, 1, 1));
    run(&f, &r, line, sizeof line);
    CHECK(f.outs == 1 && r.sent == 0 && r.setup == EPERM && !strcmp(f.journal, "getfamily"));
    fresh(&f);
    run(&f, &r, line, sizeof line); /* no family answer at all */
    CHECK(f.outs == 1 && r.setup == -1 && !strcmp(f.journal, "getfamily"));

    /* 10. The bounds: the longest run without a completion is the lead-in, two control answers
       at their bound, the kernel's hold and the deadline; with one, the tail instead. */
    fresh(&f);
    f.send_ms = 3000;
    push(&f, 3, b, family_answer(b, 1, 1));
    run(&f, &r, line, sizeof line);
    CHECK(f.clock <= 1000 + 500 + 2 * 400 + 3000 + DEADLINE);

    /* 11. Malformed input never reads outside the datagram. */
    fresh(&f);
    n = family_answer(b, 1, 1);
    b[20] = 0xff; /* first attribute claims more than the message */
    push(&f, 3, b, n);
    run(&f, &r, line, sizeof line);
    CHECK(r.sent == 0 && !strcmp(f.journal, "getfamily"));
    fresh(&f);
    push(&f, 3, b, family_answer(b, 1, 1));
    n = notify(b, 88, IFINDEX, 2412);
    b[0] = (uint8_t)(n + 40); /* nlmsg_len beyond the datagram */
    push(&f, 10, b, n);
    push(&f, 10, b, error_msg(b, 2, 0));
    run(&f, &r, line, sizeof line);
    CHECK(r.sent == 1 && r.req == 0 && r.event == 0 && r.clear == -2);
    srand(7);
    for (int round = 0; round < 2000; round++) {
        fresh(&f);
        push(&f, 3, b, family_answer(b, 1, 1));
        size_t len = (size_t)(rand() % 200);
        for (size_t i = 0; i < len; i++)
            b[i] = (uint8_t)rand();
        push(&f, 3, b, len);
        run(&f, &r, line, sizeof line);
        CHECK(r.sent == 1);
    }

    /* ---- the measurements ------------------------------------------------ */
    /* An echo reply: IPv4 header (20 bytes), ICMP type 0, identifier, sequence. */
    uint8_t ip[28] = {0x45, 0, 0, 28, 0, 0, 0, 0, 64, 1};
    ip[20] = 0;
    ip[24] = 0x12, ip[25] = 0x34, ip[26] = 0, ip[27] = 7;
    CHECK(chsw_echo_reply(ip, sizeof ip, 0x1234) == 7);
    CHECK(chsw_echo_reply(ip, sizeof ip, 0x1235) == -1);
    ip[20] = 8; /* our own request looped back */
    CHECK(chsw_echo_reply(ip, sizeof ip, 0x1234) == -1);
    ip[20] = 0;
    ip[0] = 0x46; /* header with options: 24 bytes, the ICMP part cut short */
    CHECK(chsw_echo_reply(ip, sizeof ip, 0x1234) == -1);
    CHECK(chsw_echo_reply(ip, 10, 0x1234) == -1);
    uint8_t req[16];
    CHECK(chsw_echo_request(req, sizeof req, 0x1234, 9) == 16 && req[0] == 8 && req[4] == 0x12 && req[7] == 9);
    unsigned sum = 0;
    for (unsigned i = 0; i < 16; i += 2)
        sum += (unsigned)req[i] << 8 | req[i + 1];
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    CHECK(sum == 0xffff); /* the checksum sums to all ones */

    /* The train: every 20 ms from 0 to 3000; the answers stop from 800 to 1430 (the move), two
       pings never answered. The longest gap is the move's; the edges count too. */
    static struct chsw_pings p;
    memset(&p, 0, sizeof p);
    p.start = 1000;
    p.end = 4000;
    p.sent = 150;
    for (int i = 0; i < 150; i++)
        p.answered[i] = 1000 + 20 * i + 3;
    for (int i = 40; i < 72; i++)
        p.answered[i] = i < 70 ? 1000 + 1430 + (i - 40) : -1; /* held in the stopped queues, then two lost */
    long long gap;
    int lost;
    chsw_ping_summary(&p, &gap, &lost);
    CHECK(gap == 1430 - 783 && lost == 2);
    memset(&p, 0, sizeof p);
    p.start = 0;
    p.end = 2000;
    p.sent = 3;
    for (int i = 0; i < 3; i++)
        p.answered[i] = -1;
    chsw_ping_summary(&p, &gap, &lost);
    CHECK(gap == 2000 && lost == 3);

    /* inet_diag (TCPDIAG_GETSOCK): one answer for 192.168.53.1:5288, tcp_info after the idiag
       message (72 bytes) as attribute INET_DIAG_INFO (2). */
    uint8_t d[512];
    memset(d, 0, sizeof d);
    size_t m = 16 + 72;
    put16(d + 4, 18); /* TCPDIAG_GETSOCK */
    d[16] = 2, d[17] = 1; /* family, state ESTABLISHED */
    d[20] = 0x14, d[21] = 0xa8; /* sport 5288, network order */
    d[24] = 192, d[25] = 168, d[26] = 53, d[27] = 1;
    uint8_t ti[104];
    memset(ti, 0, sizeof ti);
    ti[0] = 1; /* state */
    ti[2] = 3; /* retransmits */
    ti[4] = 2; /* backoff */
    put32(ti + 8 + 4 * 11, 640);  /* last_data_recv */
    put32(ti + 8 + 4 * 23, 17);   /* total_retrans */
    m += nla(d + m, 2, ti, sizeof ti);
    put32(d, (uint32_t)m);
    struct chsw_tcp t;
    memset(&t, 0, sizeof t);
    uint32_t local = 0;
    memcpy(&local, d + 24, 4);
    CHECK(chsw_tcp_answer(d, m, local, 0xa814 /* 5288 in network order, read as host */, &t) == 1);
    CHECK(t.found && t.state == 1 && t.retransmits == 3 && t.backoff == 2 && t.last_data_recv == 640 &&
          t.total_retrans == 17);
    memset(&t, 0, sizeof t);
    CHECK(chsw_tcp_answer(d, m, local, 0x1234, &t) == 0 && !t.found);
    put16(d + 4, 3); /* NLMSG_DONE */
    CHECK(chsw_tcp_answer(d, m, local, 0xa814, &t) == -1);
    for (int round = 0; round < 2000; round++) {
        size_t len = (size_t)(rand() % 300);
        for (size_t i = 0; i < len; i++)
            d[i] = (uint8_t)rand();
        chsw_tcp_answer(d, len, local, 0xa814, &t);
    }

    /* The real read against this kernel: a loopback connection is found established; the
       listener alone (no connection) is not reported. */
    int lis = socket(AF_INET, SOCK_STREAM, 0), cli = socket(AF_INET, SOCK_STREAM, 0), acc = -1;
    struct sockaddr_in sa = {.sin_family = AF_INET};
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t sl = sizeof sa;
    CHECK(lis >= 0 && cli >= 0 && !bind(lis, (struct sockaddr *)&sa, sizeof sa) && !listen(lis, 1) &&
          !getsockname(lis, (struct sockaddr *)&sa, &sl));
    CHECK(chsw_tcp_read(sa.sin_addr.s_addr, sa.sin_port, &t) == 0 && !t.found);
    CHECK(!connect(cli, (struct sockaddr *)&sa, sizeof sa) && (acc = accept(lis, NULL, NULL)) >= 0);
    CHECK(write(cli, "x", 1) == 1);
    poll(NULL, 0, 20);
    CHECK(chsw_tcp_read(sa.sin_addr.s_addr, sa.sin_port, &t) == 0 && t.found && t.state == 1 &&
          t.retransmits == 0 && t.last_data_recv < 1000);
    close(cli);
    close(acc);
    close(lis);

    if (failures)
        return 1;
    puts("PASS chsw: request bytes, family/group, the element before 103 and out after 88 only, the deadline "
         "after the send, refusals, late/missing/other events, ieee80211n, bounds, malformed input, measurements");
    return 0;
}
