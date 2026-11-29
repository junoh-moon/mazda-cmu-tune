/* gaps: the arrival-gap ring and its minute records (gaps.h; README "Every arrival gap"). The caller holds the adapter's
 * lock for gap_close and gap_copy. The publisher reads the radio cutoff outside that lock. */
#include "gaps.h"
#include <stdio.h>
#include <string.h>

/* The usual push extends one span. Only a discontinuity needs a slot.
 * Keep the latest endpoints so earlier pauses cost no radio time. */
static void playing_span(struct gap_spans *s, long long from, long long until)
{
    if (from == until) return;
    if (!s->until || from < s->from) s->from = from;
    if (until > s->until) s->until = until;
    for (unsigned i = s->n; i; i--)
        if (s->span[i - 1].until == from) {
            s->span[i - 1].until = until;
            return;
        }
    unsigned slot = s->n;
    if (slot < sizeof s->span / sizeof *s->span) {
        s->n++;
    } else {
        slot = 0;
        for (unsigned i = 1; i < s->n; i++)
            if (s->span[i].until < s->span[slot].until) slot = i;
        if (s->span[slot].until > s->evicted_until) s->evicted_until = s->span[slot].until;
    }
    s->span[slot] = (struct gap_span){from, until};
}

void gap_close(struct gap_ring *r, long long from, long long until, unsigned gen, int lb)
{
    long long len = until - from, b = until / 60000;
    if (len < 0) return;
    if (b != r->play.cur_b) {
        r->play.prev_b = r->play.cur_b, r->play.prev_ms = r->play.cur_ms;
        r->play.prev = r->play.cur;
        r->play.cur.n = 0;
        r->play.cur.evicted_until = r->play.cur.from = r->play.cur.until = 0;
        r->play.cur_b = b, r->play.cur_ms = 0;
    }
    r->play.cur_ms += (unsigned long long)len;
    playing_span(&r->play.cur, from, until);
    if (len < GAP_MIN_MS) return;
    struct gap_ev *e = &r->ev[r->written % GAP_RING];
    e->from = from, e->until = until, e->gen = gen, e->lb = lb != 0;
    e->before = e->after = 0;
    r->written++;
}

long long gap_push(struct gap_ring *r, long long *last, long long now, unsigned gen)
{
    long long gap = *last ? now - *last : -1;
    if (gap >= 0) gap_close(r, *last, now, gen, 0);
    *last = now;
    return gap;
}

void gap_end(struct gap_ring *r, long long *last, long long now, unsigned gen)
{
    if (*last) gap_close(r, *last, now, gen, 1);
    *last = 0;
}

unsigned gap_copy(const struct gap_ring *r, unsigned long long *cursor, struct gap_ev *out, unsigned cap,
                  unsigned long long *lost)
{
    unsigned long long oldest = r->written > GAP_RING ? r->written - GAP_RING : 0;
    *lost = 0;
    if (*cursor > r->written) *cursor = r->written;
    if (*cursor < oldest) *lost = oldest - *cursor, *cursor = oldest;
    unsigned n = 0;
    while (*cursor < r->written && n < cap) out[n++] = r->ev[(*cursor)++ % GAP_RING];
    return n;
}

static const char A64[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-_";
/* a value as 5-bit groups, least significant first; every group but the last + 32 */
static int put(char *out, size_t cap, size_t *at, unsigned long long v)
{
    do {
        if (*at + 1 >= cap) return -1;
        unsigned g = (unsigned)(v & 31);
        v >>= 5;
        out[(*at)++] = A64[g | (v ? 32u : 0u)];
    } while (v);
    return 0;
}
static unsigned long long zig(long long v) { return v < 0 ? ((unsigned long long)(-(v + 1)) << 1) | 1 : (unsigned long long)v << 1; }

int gap_encode(const struct gap_ev *e, unsigned n, long long from, unsigned g0, unsigned thr, char *out, size_t cap)
{
    size_t at = 0;
    long long prev = from;
    unsigned gen = g0;
    int first = 1;
    for (unsigned i = 0; i < n; i++) {
        long long len = e[i].until - e[i].from;
        if (len < thr) continue;
        if (put(out, cap, &at, first ? zig(e[i].from - prev) : (unsigned long long)(e[i].from - prev)) ||
            put(out, cap, &at, (unsigned long long)(len - GAP_MIN_MS) << 1 | (e[i].lb ? 1u : 0u)) ||
            put(out, cap, &at, zig((long long)e[i].gen - (long long)gen)))
            return -1;
        first = 0, prev = e[i].from, gen = e[i].gen;
    }
    out[at] = 0;
    return (int)at;
}

unsigned gap_crc32(const char *s, size_t n)
{
    unsigned c = 0xffffffffu;
    while (n--) {
        c ^= (unsigned char)*s++;
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xedb88320u & (0u - (c & 1u)));
    }
    return ~c;
}

/* Add only the measured prefix of a minute crossing SAVE. Diagnostics keep
 * the original record. A second close in the same minute gets only its delta. */
static void radio_prefix(struct gap_pub *p, const struct gap_spans *spans, long long ms,
                         long long reported, long long to, char out[96])
{
    long long at = p->read_radio_stop ? p->read_radio_stop() : 0;
    if (at <= 0 || at >= to || ms < 0 || p->ov || at < spans->evicted_until) return;
    long long before = ms;
    for (unsigned i = 0; i < spans->n; i++) {
        struct gap_span s = spans->span[i];
        if (s.until > at) before -= s.until - (s.from > at ? s.from : at);
    }
    if (p->score_at == at && p->score_b == p->bucket) reported = p->score_ms;
    if (before < reported) return;
    unsigned short_gaps = 0, long_gaps = 0;
    for (unsigned i = 0; i < p->n; i++) {
        const struct gap_ev *e = &p->ev[i];
        long long end = e->until < at ? e->until : at;
        if (!e->lb && end - e->from >= 200) short_gaps++;
        if (!e->lb && end - e->from >= 1000) long_gaps++;
    }
    snprintf(out, 96, " score=%lld/%lld/%u/%u", at, before - reported, short_gaps, long_gaps);
    p->score_at = at, p->score_b = p->bucket, p->score_ms = before;
}

void gap_silence(struct gap_audio *a, long long end, unsigned ms)
{
    if (ms < 50) return;
    a->runs++;
    if (ms > a->worst.ms) {
        a->worst.end = end;
        a->worst.ms = ms;
    }
}

static long long contributing_from(const struct gap_spans *spans, long long from, int reported)
{
    if (!spans || !spans->until) return from;
    if (!reported || spans->from >= from) return spans->from;
    /* A previous cut can share this minute. Find the first new playback span. */
    if (from < spans->evicted_until) return from;
    long long first = spans->until;
    for (unsigned i = 0; i < spans->n; i++) {
        const struct gap_span *s = &spans->span[i];
        if (s->until > from && s->from < first)
            first = s->from < from ? from : s->from;
    }
    return first;
}

static void finish(struct gap_pub *p, long long to, const struct gap_play *play)
{
    /* by onset (insertion: a record is at most GAP_REC_MAX, mostly in order already) */
    for (unsigned i = 1; i < p->n; i++)
        for (unsigned j = i; j && p->ev[j].from < p->ev[j - 1].from; j--) {
            struct gap_ev x = p->ev[j];
            p->ev[j] = p->ev[j - 1], p->ev[j - 1] = x;
        }
    unsigned n100 = 0, short_count[5] = {0}, short_ms = 0;
    for (unsigned i = 0; i < p->n; i++) {
        const struct gap_ev *e = &p->ev[i];
        n100 += !e->lb;
        long long len = e->until - e->from;
        if (!e->lb && len >= GAP_MIN_MS && len < 200) {
            short_count[(len - GAP_MIN_MS) / 20]++;
            short_ms += (unsigned)len;
        }
    }
    long long ms = -1;
    if (play->cur_b == p->bucket) ms = (long long)play->cur_ms;
    else if (play->prev_b == p->bucket) ms = (long long)play->prev_ms;
    long long reported = p->rep_b == p->bucket ? (long long)p->rep_ms : 0;
    long long ms_rec = ms < 0 ? -1 : ms - reported;
    const struct gap_spans *spans = play->cur_b == p->bucket ? &play->cur : &play->prev;
    char prefix[96] = "", bounds[64] = "";
    if (ms_rec > 0 && spans->until) {
        long long from = contributing_from(spans, p->from, reported > 0);
        if (p->n && p->ev[0].from < from) from = p->ev[0].from;
        snprintf(bounds, sizeof bounds, " bounds=%lld/%lld", from, spans->until);
    }
    radio_prefix(p, spans, ms, reported, to, prefix);
    if (ms >= 0) p->rep_b = p->bucket, p->rep_ms = (unsigned long long)ms;
    static const unsigned ladder[] = {200, 500, 1000, 2000, 5000};
    char list[GAP_TEXT_MAX + 1];
    unsigned g0 = p->n ? p->ev[0].gen : 0, thr = 0;
    int len = -1;
    for (unsigned i = 0; i < sizeof ladder / sizeof *ladder && len < 0; i++)
        len = gap_encode(p->ev, p->n, p->from, g0, thr = ladder[i], list, sizeof list);
    if (len < 0) len = 0, list[0] = 0; /* not even the 5 s gaps fit: the counts only */
    if (p->keep_n == GAP_KEEP) {
        memmove(p->keep[0], p->keep[1], sizeof p->keep[0] * (GAP_KEEP - 1));
        p->keep_n--;
    }
    snprintf(p->keep[p->keep_n++], GAP_LINE, "%llu %lld %lld %lld %u %u %u %u %llu %u %08x %s h=%u/%u/%u/%u/%u/%u%s%s",
             ++p->rseq, p->from, to, ms_rec, n100, p->n200, p->n1000, thr, p->ov, g0, gap_crc32(list, (size_t)len),
             len ? list : "-", short_count[0], short_count[1], short_count[2], short_count[3], short_count[4], short_ms,
             bounds, prefix);
    const struct gap_audio *a = &play->audio[p->bucket % 3];
    if (a->active && !a->incomplete && a->bucket == p->bucket) {
        char *row = p->keep[p->keep_n - 1];
        size_t at = strlen(row);
        at += (size_t)snprintf(row + at, GAP_LINE - at, " q=%c/0/0 z=%u", A64[a->lead], a->runs);
        if (a->worst.ms)
            at += (size_t)snprintf(row + at, GAP_LINE - at, ",%lld/%u", a->worst.end - p->from, a->worst.ms);
        if (a->stopped)
            at += (size_t)snprintf(row + at, GAP_LINE - at, " tail=%u", a->tail);
        if (a->delay_at && a->delay_at >= p->from && a->delay_at <= to)
            at += (size_t)snprintf(row + at, GAP_LINE - at, " ad=%lld/%u", a->delay_at - p->from, a->delay_frames);
        if (len) {
            memcpy(row + at, " p=", 3);
            at += 3;
            for (unsigned i = 0; i < p->n; i++) {
                if (p->ev[i].until - p->ev[i].from < thr) continue;
                row[at++] = A64[p->ev[i].before];
                row[at++] = A64[p->ev[i].after];
            }
            row[at] = 0;
        }
    }
    p->open = 0, p->n = p->n200 = p->n1000 = 0, p->ov = 0;
    p->live_from = p->live_to = 0;
}

static void begin(struct gap_pub *p, long long b)
{
    p->open = 1, p->bucket = b, p->n = 0, p->ov = 0;
    p->from = p->cut_at > b * 60000 ? p->cut_at : b * 60000;
}

int gap_fold(struct gap_pub *p, const struct gap_ev *e, unsigned n, unsigned long long lost,
             const struct gap_play *play, long long now, long long cut)
{
    unsigned long long done = p->rseq;
    unsigned previous = p->n200;
    long long previous_from = p->live_from;
    /* the minute before the newest closed playing time too (the publisher wakes after a minute's end) */
    if (!p->open && play->prev_b < play->cur_b && play->prev_b >= p->rep_b &&
        play->prev_ms > (p->rep_b == play->prev_b ? p->rep_ms : 0))
        begin(p, play->prev_b);
    for (unsigned i = 0; i < n; i++) {
        long long b = e[i].until / 60000;
        if (p->open && b > p->bucket) finish(p, (p->bucket + 1) * 60000, play);
        if (!p->open) begin(p, b);
        if (p->n < GAP_REC_MAX) {
            p->ev[p->n++] = e[i];
            long long ms = e[i].until - e[i].from;
            p->n200 += !e[i].lb && ms >= 200;
            p->n1000 += !e[i].lb && ms >= 1000;
            if (!e[i].lb && ms >= 200 && e[i].until > p->live_to) p->live_to = e[i].until;
        } else p->ov++;
    }
    if (lost) {
        if (!p->open) begin(p, now / 60000);
        p->ov += lost;
    }
    if (p->open && play->cur_b > p->bucket) finish(p, (p->bucket + 1) * 60000, play);
    /* a playing minute without a gap is a record too */
    unsigned long long reported = p->rep_b == play->cur_b ? p->rep_ms : 0;
    if (!p->open && play->cur_b >= p->rep_b && play->cur_ms > reported) begin(p, play->cur_b);
    if (p->open && (cut || now >= (p->bucket + 1) * 60000 + GAP_GRACE_MS))
        finish(p, cut && cut < (p->bucket + 1) * 60000 ? cut : (p->bucket + 1) * 60000, play);
    if (p->open && p->n200) {
        const struct gap_spans *spans = p->bucket == play->cur_b ? &play->cur :
                                        p->bucket == play->prev_b ? &play->prev : NULL;
        p->live_from = contributing_from(spans, p->from, p->rep_b == p->bucket && p->rep_ms);
        for (unsigned i = 0; i < p->n; i++)
            if (p->ev[i].from < p->live_from) p->live_from = p->ev[i].from;
    }
    if (cut) p->cut_at = cut;
    return p->rseq != done || p->n200 != previous || p->live_from != previous_from;
}

int gap_header(const struct gap_pub *p, int pid, unsigned closed, char *buf, size_t cap)
{
    return snprintf(buf, cap, "gaps=1 pid=%d rseq=%llu closed=%u live=%u/%u live_at=%lld live_to=%lld\n",
                    pid, p->rseq, closed, p->n200, p->n1000, p->live_from, p->live_to);
}

int gap_text(const struct gap_pub *p, char *buf, size_t cap)
{
    size_t at = 0;
    for (unsigned i = 0; i < p->keep_n; i++) {
        int w = snprintf(buf + at, cap - at, "%s\n", p->keep[i]);
        if (w < 0 || (size_t)w >= cap - at) return -1;
        at += (size_t)w;
    }
    return (int)at;
}
