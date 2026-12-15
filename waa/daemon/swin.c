/* The session-start window (swin.h, README "Session-start window"). One window per accepted phone connection:
   600 samples of 15 characters in a fixed RAM ring, taken on the coordinator's own wake (main.c swin_tick)
   and written as rows once the window has closed. */
#define _GNU_SOURCE
#include "swin.h"
#include "daemon.h"
#include "fwread.h"
#include <stdio.h>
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

long long swin_clock_us(clockid_t c)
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
    int open, boot, found; /* boot: the station reads were stopped by an earlier window; found: the accept's lookup */
    unsigned n, next, filled, b_reads, b_slot;
    int64_t at, act;
    char ring[SWIN_SLOTS][SWIN_W]; /* [i][0] 0: slot i missed */
    long long total, sta[4], cpu_sum, cpu_max, wall_max, find_cpu, find_wall, ru, ru1, ns[4], ns1[4];
    long long rx_last, rx_quiet; /* the phone's last data (ms) and how long the samples have seen it stand still */
    int have_total, have_sta, have_rx;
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
/* Up to eight published minutes at a read, plus the first eight timeout controls. */
enum { CONTROLS = 8, MUSIC_PENDING = 8 + CONTROLS };
static struct pending music[MUSIC_PENDING];
static unsigned nmusic, controls;
static int64_t active_at;
/* The rows waiting to be written ('\n' after each): a window or a stall is queued whole or not at all, and the
   items refused (the allowance, or no room here) since the last one queued are counted on that next item's last
   row as refused=<count>, never as a row of the ordinary budget. */
struct outbox {
    char *buf;
    size_t cap, head, tail;
    unsigned refused;
    int (*grant)(size_t);
};
static char start_buf[SWIN_OUTBOX], music_buf[12288];
static struct outbox start_q = {.buf = start_buf, .cap = sizeof start_buf, .grant = log_window_grant};
static struct outbox music_q = {.buf = music_buf, .cap = sizeof music_buf, .grant = log_music_grant};
static int64_t drain_at;

static const char by_sample[] = "sample";
/* end by_sample: the samples saw it, unless a stall is already kept for that time; otherwise resources.c's
   detector saw it, and its row replaces one the samples kept for the same time */
static void keep_stall(long long at, long long ms, const char *end)
{
    if (ms < SWIN_STALL_MS || !sess_n || at < sess_at - 1000 || at - sess_at > SWIN_STALL_WITHIN)
        return;
    for (unsigned i = 0; i < npend; i++)
        if (pend[i].n == sess_n && at < pend[i].at + pend[i].ms && pend[i].at < at + ms && /* a shared end: two */
            (end == by_sample || pend[i].end == by_sample)) {
            if (end != by_sample)
                pend[i] = (struct pending){at, ms, end, sess_n};
            return;
        }
    if (kept >= SWIN_STALLS || npend >= SWIN_STALLS) {
        over++;
        return;
    }
    kept++;
    pend[npend++] = (struct pending){at, ms, end, sess_n};
}

/* A stall the 100 ms samples saw (from the activation, on the socket reads already made): the phone's last data
   stood still for at least 400 ms of samples, then moved on 500 ms or more after it. resources.c's detector
   looks once a second until it has a stall, so one under about a second can fall between its looks. Quiet
   before the activation is not a projection stall: it counts from the activation. */
static void early(int64_t now, const struct swin_sock *s)
{
    long long last = (long long)now - s->dr;
    if (w.act < 0)
        return;
    if (!w.have_rx || last > w.rx_last + 20) { /* new data (the kernel's stamp moves in 10 ms steps) */
        long long from = w.rx_last > w.at + w.act ? w.rx_last : w.at + w.act;
        if (w.have_rx && w.rx_last + w.rx_quiet - from >= SWIN_STALL_MS - SWIN_SLOT_MS)
            keep_stall(from, last - from, by_sample);
        w.rx_last = last;
        w.rx_quiet = 0;
        w.have_rx = 1;
    } else
        w.rx_quiet = now - w.rx_last;
}

static void sample(int64_t now, unsigned slot)
{
    long long cpu0 = swin_clock_us(CLOCK_THREAD_CPUTIME_ID), wall0 = swin_clock_us(CLOCK_MONOTONIC);
    struct swin_sock s;
    long long x = -1, v[4], d[4];
    if (!swin_socket(&s))
        s.valid = 0;
    if (s.valid) {
        if (w.have_total && s.total >= w.total)
            x = s.total - w.total;
        w.total = s.total;
        w.have_total = 1;
        early(now, &s);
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
    long long cpu = swin_clock_us(CLOCK_THREAD_CPUTIME_ID) - cpu0, wall = swin_clock_us(CLOCK_MONOTONIC) - wall0;
    w.cpu_sum += cpu;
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
typedef int (*row_fn)(const void *ctx, unsigned r, char *line, size_t cap);
/* the rows of one item into the queue, all or none */
static void enqueue(struct outbox *q, row_fn row, const void *ctx)
{
    char line[384], tail[24] = "";
    size_t cost = 0, bytes = 0;
    unsigned rows = 0;
    if (q->refused)
        snprintf(tail, sizeof tail, " refused=%u", q->refused);
    for (; row(ctx, rows, line, sizeof line); rows++) {
        bytes += strlen(line) + 1;
        cost += (q == &music_q ? 20u : (size_t)stamp()) + strlen(line) + 1;
    }
    bytes += strlen(tail);
    cost += strlen(tail);
    if (q->head && q->tail + bytes > q->cap) {
        memmove(q->buf, q->buf + q->head, q->tail - q->head);
        q->tail -= q->head;
        q->head = 0;
    }
    if (!rows || q->tail + bytes > q->cap || !q->grant(cost)) {
        if (rows && q->refused < 99999)
            q->refused++;
        return;
    }
    /* A fresh start takes priority over old music. Do not inherit that
       queue's expired deadline and write the start in its closing pass. */
    if (!start_q.tail && (q == &start_q || !music_q.tail))
        drain_at = wpp_now_ms() + SWIN_DRAIN_MS;
    for (unsigned r = 0; r < rows; r++) {
        row(ctx, r, line, sizeof line);
        size_t n = strlen(line);
        memcpy(q->buf + q->tail, line, n);
        q->tail += n;
        if (r + 1 == rows) {
            memcpy(q->buf + q->tail, tail, strlen(tail));
            q->tail += strlen(tail);
        }
        q->buf[q->tail++] = '\n';
    }
    q->refused = 0;
}
static void drain_one(void)
{
    char line[384];
    struct outbox *q = start_q.tail ? &start_q : &music_q;
    const char *at = q->buf + q->head, *nl = memchr(at, '\n', q->tail - q->head);
    size_t n = (size_t)(nl - at);
    memcpy(line, at, n < sizeof line ? n : sizeof line - 1);
    line[n < sizeof line ? n : sizeof line - 1] = 0;
    note_window("%s", line);
    q->head += n + 1;
    if (q->head == q->tail)
        q->head = q->tail = 0;
}

/* row r of the closed window: the samples in rows of SWIN_PER_ROW, then the end row; 0 past the last */
static int window_row(const void *ctx, unsigned r, char *line, size_t cap)
{
    (void)ctx;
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
    snprintf(line, cap, "swin_end n=%u at=%lld act=%lld end=%s slots=%u/%u cpu=%lld/%lld wall=%lld "
             "find=%d:%lld/%lld ru=%lld b=%s ns=%s nsd=%s", w.n, (long long)w.at, (long long)w.act, w.end, w.filled,
             w.next, w.cpu_sum, w.cpu_max, w.wall_max, w.found, w.find_cpu, w.find_wall,
             ru >= 0 && w.ru >= 0 ? ru - w.ru : -1, b, ns, nsd);
    return 1;
}

/* the close in RAM: its time, the counters at the end and the rows queued; nothing is written here */
static void window_close(const char *end)
{
    if (!w.open)
        return;
    receiver_lookup_poll();
    w.open = 0;
    w.end = end;
    w.ru1 = rusage_ms();
    swin_netstat(w.ns1);
    enqueue(&start_q, window_row, NULL);
}

/* One stall's bins as entries: <offset from at, ms> then ? (no read covered it), - (no record in a read that did)
   or :<64 tick bits, tick 0 lowest> with ~<ms seen> for a bin still filling, r<result> unless clean, m<timed
   completions> (m: not a hex digit, so it cannot run on from r's value), p<peer PS>.<status offset ms>.<oldest ms>. */
static size_t air_entries(const struct pending *p, int playback, char *out, size_t cap, const char **why)
{
    struct fwr_air_bin bins[40];
    /* Pad both ends by a tick: fwr_air maps integer ms to 10 ms ticks. */
    int n = playback ? fwr_air(p->at - 4010, p->at + 510, bins, 40, why)
                     : fwr_air(p->at - 500, p->at + p->ms + 500, bins, 40, why);
    size_t k = 0;
    out[0] = 0;
    for (int i = 0; i < n && k + 120 < cap; i++) {
        const struct fwr_air_bin *b = &bins[i];
        long long off = b->start - p->at;
        k += (size_t)snprintf(out + k, cap - k, "%s%lld", k ? "," : "", off);
        if (b->state == 2 || (playback && b->start < active_at)) {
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
            k += (size_t)snprintf(out + k, cap - k, j ? ".%x" : "m%x", b->detail[j]);
        if (b->serial && b->ps <= 1 && b->status_tick < 64) {
            k += (size_t)snprintf(out + k, cap - k, "p%u.%u.", b->ps, b->status_tick * 10);
            if (b->oldest == UINT32_MAX)
                k += (size_t)snprintf(out + k, cap - k, "-");
            else
                k += (size_t)snprintf(out + k, cap - k, "%llu", b->oldest * 10ULL);
        }
    }
    return k;
}
struct air {
    const struct pending *p;
    const char *e, *why;
    int playback;
};
/* row r of a stall: its entries cut at commas into rows of at most 280 characters; 0 past the last */
static int air_row(const void *ctx, unsigned r, char *line, size_t cap)
{
    const struct air *a = ctx;
    const struct pending *p = a->p;
    const char *kind = a->playback ? "music_air" : "stall_air";
    size_t width = a->playback ? 224 : 280;
    if (a->why || !*a->e) {
        if (r)
            return 0;
        snprintf(line, cap, "%s n=%u at=%lld ms=%lld end=%s history=n/a why=%s", kind, p->n, p->at, p->ms, p->end,
                 a->why ? a->why : "no-bins");
        return 1;
    }
    unsigned parts = 0;
    const char *from = a->e, *mine = NULL;
    size_t mine_len = 0;
    while (*from) {
        size_t len = strlen(from);
        if (len > width) {
            len = width;
            while (len && from[len] != ',')
                len--;
            if (!len)
                len = width;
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
    snprintf(line, cap, "%s n=%u at=%lld ms=%lld end=%s k=%u/%u b=%.*s", kind, p->n, p->at, p->ms, p->end, r + 1,
             parts, (int)mine_len, mine);
    return 1;
}
static int over_row(const void *ctx, unsigned r, char *line, size_t cap)
{
    (void)ctx;
    if (r)
        return 0;
    snprintf(line, cap, "stall_air n=%u over=%u", sess_n, over);
    return 1;
}
static void air_queue(const struct pending *p, int playback)
{
    static char e[4096];
    struct air a = {p, e, NULL, playback};
    air_entries(p, playback, e, sizeof e, &a.why);
    enqueue(playback ? &music_q : &start_q, air_row, &a);
}

void swin_music(long long at, unsigned ms, int control)
{
    if (!active_at || at < active_at || at > wpp_now_ms() || (control && controls >= CONTROLS))
        return;
    if (nmusic == MUSIC_PENDING) {
        if (music_q.refused < 99999)
            music_q.refused++;
        return;
    }
    if (control)
        controls++;
    music[nmusic++] = (struct pending){at, ms, control ? "data" : "zero", sess_n};
}
/* final: queue every pending stall now with what the history holds; never while the window is open otherwise */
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
            air_queue(p, 0);
        else
            pend[keep++] = *p;
    }
    npend = keep;
    if (final && over) {
        enqueue(&start_q, over_row, NULL);
        over = 0;
    }
    keep = 0;
    for (unsigned i = 0; i < nmusic; i++) {
        const struct pending *p = &music[i];
        if (final || until >= p->at + 510 || now >= p->at + 25000)
            air_queue(p, 1);
        else
            music[keep++] = *p;
    }
    nmusic = keep;
}

void swin_accept(int64_t now, int fresh)
{
    if (w.open && !fresh)
        return;
    window_close("new");
    air_due(now, 1);
    active_at = controls = 0;
    memset(&w, 0, sizeof w);
    w.open = 1;
    w.n = sess_n = ++seq;
    w.at = sess_at = now;
    w.act = -1;
    w.boot = boot_off != NULL;
    w.ru = rusage_ms();
    swin_netstat(w.ns);
    kept = over = 0;
    w.found = -1;
    swin_find();
    sample(now, 0);
}

void swin_found(int found, long long cpu_us, long long wall_us)
{
    if (!w.open) return;
    w.found = found;
    w.find_cpu = cpu_us;
    w.find_wall = wall_us;
}

void swin_active(int64_t now)
{
    if (sess_n)
        active_at = now;
    if (w.open && w.act < 0)
        w.act = now - w.at;
}

void swin_end(void)
{
    window_close("session");
    receiver_lookup_cancel();
}

void swin_flush(void)
{
    air_due(wpp_now_ms(), 1);
    active_at = 0;
}

void swin_exit(void)
{
    window_close("exit");
    receiver_lookup_cancel();
    air_due(wpp_now_ms(), 1);
    while (start_q.tail || music_q.tail)
        drain_one();
}

void swin_stall(long long at, long long ms, const char *end)
{
    keep_stall(at, ms, end);
}

void swin_tick(int64_t *until)
{
    int64_t now = wpp_now_ms();
    if (w.open) {
        receiver_lookup_poll();
        if (now - w.at >= SWIN_MS)
            window_close("time");
        else {
            unsigned slot = (unsigned)((now - w.at) / SWIN_SLOT_MS);
            if (slot >= w.next)
                sample(now, slot);
            int64_t next = w.at + (int64_t)w.next * SWIN_SLOT_MS;
            if (next > w.at + SWIN_MS)
                next = w.at + SWIN_MS;
            if (until && next < *until)
                *until = next;
        }
    }
    if (npend || nmusic)
        air_due(now, 0);
    /* one queued row a pass, SWIN_DRAIN_MS apart, only while no window is open */
    if (w.open || (!start_q.tail && !music_q.tail))
        return;
    if (now >= drain_at) {
        drain_one();
        drain_at = now + SWIN_DRAIN_MS;
    }
    if ((start_q.tail || music_q.tail) && until && drain_at < *until)
        *until = drain_at;
}
