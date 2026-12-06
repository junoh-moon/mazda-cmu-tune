/* The session-start window (swin.h, README "Session-start window"). One window per accepted phone connection:
   600 samples of 15 characters in a fixed RAM ring, taken on the coordinator's own wake (main.c swin_tick, no
   thread), written as rows only once the window has closed. */
#define _GNU_SOURCE
#include "swin.h"
#include "daemon.h"
#include "fwread.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

static const char B62[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";

void swin_b62(char *out, unsigned width, long long v)
{
    long long max = 1;
    for (unsigned i = 0; i < width; i++)
        max *= 62;
    if (v < 0) {
        memset(out, '-', width);
        return;
    }
    if (v >= max)
        v = max - 1;
    for (unsigned i = width; i > 0; i--, v /= 62)
        out[i - 1] = B62[v % 62];
}

/* d a u t x qq mm pp y rr f: last data and last ACK from the phone in 100 ms, unacknowledged segments, running
   timeouts, retransmissions since the previous sample, receive queue and receive memory in KiB (rounded up), then
   the station's received frames, duplicate receptions, transmit retries and frames failed after all retries,
   each since the previous sample. */
void swin_encode(char o[SWIN_W], const struct swin_sock *s, long long xdelta, const long long *sta)
{
    if (s && s->valid) {
        swin_b62(o, 1, s->dr / 100);
        swin_b62(o + 1, 1, s->ar / 100);
        swin_b62(o + 2, 1, s->unacked);
        swin_b62(o + 3, 1, s->retransmits);
        swin_b62(o + 4, 1, xdelta);
        swin_b62(o + 5, 2, s->rq < 0 ? -1 : (s->rq + 1023) / 1024);
        swin_b62(o + 7, 2, s->rmem < 0 ? -1 : (s->rmem + 1023) / 1024);
    } else
        memset(o, '-', 9);
    static const unsigned at[4] = {9, 11, 12, 14}, width[4] = {2, 1, 2, 1};
    for (unsigned i = 0; i < 4; i++)
        swin_b62(o + at[i], width[i], sta ? sta[i] : -1);
}

/* The self-limit: one sample's own CPU over 2 ms, a sample that held the loop over 20 ms (a blocked read), or the
   window's samples over 1 % of one core once a second has passed. NULL: keep reading the station. */
const char *swin_limit(long long cpu_us, long long wall_us, long long cpu_sum_us, long long elapsed_ms)
{
    if (cpu_us > 2000)
        return "cpu";
    if (wall_us > 20000)
        return "wall";
    if (elapsed_ms >= 1000 && cpu_sum_us > elapsed_ms * 10)
        return "share";
    return NULL;
}

static long long clock_us(clockid_t c)
{
    struct timespec t;
    if (clock_gettime(c, &t))
        return 0;
    return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}
static long long rusage_ms(void)
{
    struct rusage r;
    if (getrusage(RUSAGE_SELF, &r))
        return -1;
    return (long long)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000 + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1000;
}

static const char *boot_off; /* the self-limit stopped the station reads for this boot */
static unsigned seq;
static struct {
    int open, boot;  /* boot: the station reads were stopped by an earlier window */
    unsigned n, next, filled, b_reads, b_slot;
    int64_t at, act;
    char ring[SWIN_SLOTS][SWIN_W]; /* [i][0] 0: slot i missed */
    long long len;                 /* the window's length: SWIN_MS, or WAA_SWIN_MS (100..60000) */
    long long total, sta[4], cpu_sum, cpu_max, wall_max, ru, ru1, ns[4], ns1[4];
    int have_total, have_sta;
    const char *b_off, *end;
} w;
/* the session's early stalls waiting for the history that covers them (at most SWIN_STALLS a session) */
static struct pending {
    long long at, ms;
    const char *end;
    unsigned n;
} pend[SWIN_STALLS];
static unsigned npend, kept, over, sess_n;
static int64_t sess_at;

static void sample(int64_t now, unsigned slot, int fresh)
{
    long long cpu0 = clock_us(CLOCK_THREAD_CPUTIME_ID), wall0 = clock_us(CLOCK_MONOTONIC);
    struct swin_sock s;
    long long x = -1, v[4], d[4];
    if (!swin_socket(&s, fresh))
        s.valid = 0;
    if (s.valid) {
        if (w.have_total && s.total >= w.total)
            x = s.total - w.total;
        w.total = s.total;
        w.have_total = 1;
    }
    const long long *sta = NULL;
    if (!boot_off && swin_station(v)) {
        for (unsigned i = 0; i < 4; i++)
            d[i] = w.have_sta && v[i] >= w.sta[i] ? v[i] - w.sta[i] : -1;
        memcpy(w.sta, v, sizeof v);
        sta = w.have_sta ? d : NULL;
        w.have_sta = 1;
        w.b_reads++;
    } else
        w.have_sta = 0;
    swin_encode(w.ring[slot], &s, x, sta);
    w.next = slot + 1;
    w.filled++;
    long long cpu = clock_us(CLOCK_THREAD_CPUTIME_ID) - cpu0, wall = clock_us(CLOCK_MONOTONIC) - wall0;
    w.cpu_sum += cpu;
    /* the accept's own sample looks the connection up again (once per accept, not every 100 ms): it counts
       toward the window's share but not as a sample's cost */
    if (fresh)
        cpu = wall = 0;
    if (cpu > w.cpu_max)
        w.cpu_max = cpu;
    if (wall > w.wall_max)
        w.wall_max = wall;
    const char *why = boot_off ? NULL : swin_limit(cpu, wall, w.cpu_sum, now - w.at);
    if (why) {
        boot_off = w.b_off = why;
        w.b_slot = slot;
    }
}

static int stamp(void)
{
    char b[32];
    return snprintf(b, sizeof b, "%lld ", (long long)wpp_now_ms());
}
/* row r of the closed window: the samples in rows of SWIN_PER_ROW, then the end row; 0 past the last */
static int window_row(unsigned r, char *line, size_t cap)
{
    unsigned rows = (w.next + SWIN_PER_ROW - 1) / SWIN_PER_ROW;
    if (r < rows) {
        int at = snprintf(line, cap, "swin n=%u i=%u v=", w.n, r * SWIN_PER_ROW);
        for (unsigned i = r * SWIN_PER_ROW; i < w.next && i < (r + 1) * SWIN_PER_ROW; i++) {
            if (!w.ring[i][0])
                line[at++] = '.';
            else {
                memcpy(line + at, w.ring[i], SWIN_W);
                at += SWIN_W;
            }
        }
        line[at] = 0;
        return 1;
    }
    if (r > rows)
        return 0;
    char b[40], ns[80], nsd[80];
    const long long *ns1 = w.ns1;
    int a = 0, c = 0;
    for (unsigned i = 0; i < 4; i++) { /* a missing counter prints - */
        long long dv = w.ns[i] < 0 || ns1[i] < w.ns[i] ? -1 : ns1[i] - w.ns[i];
        a += w.ns[i] < 0 ? snprintf(ns + a, sizeof ns - (size_t)a, "%s-", i ? "/" : "")
                         : snprintf(ns + a, sizeof ns - (size_t)a, "%s%lld", i ? "/" : "", w.ns[i]);
        c += dv < 0 ? snprintf(nsd + c, sizeof nsd - (size_t)c, "%s-", i ? "/" : "")
                    : snprintf(nsd + c, sizeof nsd - (size_t)c, "%s%lld", i ? "/" : "", dv);
    }
    if (w.boot)
        snprintf(b, sizeof b, "off:%s@boot", boot_off);
    else if (w.b_off)
        snprintf(b, sizeof b, "off:%s@%u", w.b_off, w.b_slot);
    else
        snprintf(b, sizeof b, "%s:%u", w.b_reads ? "on" : "none", w.b_reads);
    long long ru = w.ru1;
    snprintf(line, cap, "swin_end n=%u at=%lld act=%lld end=%s slots=%u/%u cpu=%lld/%lld wall=%lld ru=%lld b=%s "
             "ns=%s nsd=%s", w.n, (long long)w.at, (long long)w.act, w.end, w.filled, w.next, w.cpu_sum, w.cpu_max,
             w.wall_max, ru >= 0 && w.ru >= 0 ? ru - w.ru : -1, b, ns, nsd);
    return 1;
}

static void window_close(const char *end)
{
    if (!w.open)
        return;
    w.open = 0;
    w.end = end;
    w.ru1 = rusage_ms();
    swin_netstat(w.ns1);
    char line[384];
    size_t cost = 0;
    for (unsigned r = 0; window_row(r, line, sizeof line); r++)
        cost += (size_t)stamp() + strlen(line) + 1;
    if (!log_window_grant(cost)) {
        note("swin_refused n=%u bytes=%zu", w.n, cost);
        return;
    }
    for (unsigned r = 0; window_row(r, line, sizeof line); r++)
        note_window("%s", line);
}

/* One stall's bins as entries: <offset from at, ms> then ? (no read covered it), - (no record in a read that did)
   or :<64 tick bits, tick 0 lowest> with ~<ms seen> for a bin still filling, r<result> unless clean, d<timed
   completions>, p<peer PS>.<status offset ms>.<oldest ms>. */
static size_t air_entries(const struct pending *p, char *out, size_t cap, const char **why)
{
    struct fwr_air_bin bins[40];
    int n = fwr_air(p->at - 500, p->at + p->ms + 500, bins, 40, why);
    size_t k = 0;
    out[0] = 0;
    for (int i = 0; i < n && k + 120 < cap; i++) {
        const struct fwr_air_bin *b = &bins[i];
        long long off = b->start - p->at;
        k += (size_t)snprintf(out + k, cap - k, "%s%lld", k ? "," : "", off);
        if (b->state == 2) {
            out[k++] = '?';
            out[k] = 0;
            continue;
        }
        if (b->state == 0)
            k += (size_t)snprintf(out + k, cap - k, "-");
        else
            k += (size_t)snprintf(out + k, cap - k, ":%08x%08x", b->good[1], b->good[0]);
        if (b->covered < 640)
            k += (size_t)snprintf(out + k, cap - k, "~%d", b->covered);
        if (b->state != 1)
            continue;
        if (b->result && (b->result >> 24 != 1 || (b->result >> 16 & 255)))
            k += (size_t)snprintf(out + k, cap - k, "r%x", b->result);
        for (unsigned j = 0; j < 4 && b->detail[j]; j++)
            k += (size_t)snprintf(out + k, cap - k, j ? ".%x" : "d%x", b->detail[j]);
        if (b->serial && b->ps <= 1 && b->status_tick < 64)
            k += (size_t)snprintf(out + k, cap - k, "p%u.%u.%u", b->ps, b->status_tick * 10, b->oldest * 10);
    }
    return k;
}
/* row r of a stall: its entries cut at commas into rows of at most 300 characters; 0 past the last */
static int air_row(const struct pending *p, const char *e, const char *why, unsigned r, char *line, size_t cap)
{
    if (why || !*e) {
        if (r)
            return 0;
        snprintf(line, cap, "stall_air n=%u at=%lld ms=%lld end=%s history=n/a why=%s", p->n, p->at, p->ms, p->end,
                 why ? why : "no-bins");
        return 1;
    }
    unsigned parts = 0, part = 0;
    const char *from = e, *mine = NULL;
    size_t mine_len = 0;
    while (*from) {
        size_t len = strlen(from);
        if (len > 300) {
            len = 300;
            while (len && from[len] != ',')
                len--;
            if (!len)
                len = 300;
        }
        if (parts == r)
            mine = from, mine_len = len;
        parts++;
        from += len;
        if (*from == ',')
            from++;
    }
    if (!mine)
        return 0;
    part = r + 1;
    snprintf(line, cap, "stall_air n=%u at=%lld ms=%lld end=%s k=%u/%u b=%.*s", p->n, p->at, p->ms, p->end, part,
             parts, (int)mine_len, mine);
    return 1;
}
static void air_write(const struct pending *p)
{
    static char e[4096];
    char line[384];
    const char *why;
    air_entries(p, e, sizeof e, &why);
    size_t cost = 0;
    for (unsigned r = 0; air_row(p, e, why, r, line, sizeof line); r++)
        cost += (size_t)stamp() + strlen(line) + 1;
    if (!log_window_grant(cost)) {
        note("swin_refused n=%u air=%lld bytes=%zu", p->n, p->at, cost);
        return;
    }
    for (unsigned r = 0; air_row(p, e, why, r, line, sizeof line); r++)
        note_window("%s", line);
}
/* final: write every pending stall now with what the history holds */
static void air_due(int64_t now, int final)
{
    if (w.open && !final)
        return;
    long long until = fwr_history_until();
    unsigned keep = 0;
    for (unsigned i = 0; i < npend; i++) {
        const struct pending *p = &pend[i];
        long long end = p->at + p->ms;
        if (final || !until || until >= end + 500 + 640 || now >= end + 25000)
            air_write(p);
        else
            pend[keep++] = *p;
    }
    npend = keep;
    if (final && over) {
        char line[64];
        snprintf(line, sizeof line, "stall_air n=%u over=%u", sess_n, over);
        if (log_window_grant((size_t)stamp() + strlen(line) + 1))
            note_window("%s", line);
        over = 0;
    }
}

void swin_accept(int64_t now, int fresh)
{
    if (w.open && !fresh)
        return;
    window_close("new");
    air_due(now, 1);
    memset(&w, 0, sizeof w);
    w.open = 1;
    w.n = sess_n = ++seq;
    w.at = sess_at = now;
    w.act = -1;
    /* WAA_SWIN_MS: a shorter window (the daemon's sleep tests measure the session after it) */
    w.len = strtoll(setting("WAA_SWIN_MS", "60000"), NULL, 10);
    if (w.len < SWIN_SLOT_MS || w.len > SWIN_MS)
        w.len = SWIN_MS;
    w.boot = boot_off != NULL;
    w.ru = rusage_ms();
    swin_netstat(w.ns);
    kept = over = 0;
    sample(now, 0, 1);
}

void swin_active(int64_t now)
{
    if (w.open && w.act < 0)
        w.act = now - w.at;
}

void swin_end(void)
{
    window_close("session");
}

void swin_flush(void)
{
    air_due(wpp_now_ms(), 1);
}

void swin_stall(long long at, long long ms, const char *end)
{
    if (ms < SWIN_STALL_MS || !sess_n || at < sess_at - 1000 || at - sess_at > SWIN_STALL_WITHIN)
        return;
    if (kept >= SWIN_STALLS || npend >= SWIN_STALLS) {
        over++;
        return;
    }
    kept++;
    pend[npend++] = (struct pending){at, ms, end, sess_n};
}

void swin_tick(int64_t *until)
{
    int64_t now = wpp_now_ms();
    if (w.open) {
        if (now - w.at >= w.len)
            window_close("time");
        else {
            unsigned slot = (unsigned)((now - w.at) / SWIN_SLOT_MS);
            if (slot >= w.next)
                sample(now, slot, 0);
            int64_t next = w.at + (int64_t)w.next * SWIN_SLOT_MS;
            if (next > w.at + w.len)
                next = w.at + w.len;
            if (until && next < *until)
                *until = next;
        }
    }
    if (npend)
        air_due(now, 0);
}
