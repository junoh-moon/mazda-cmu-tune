/* Video continuity rows (waa/daemon/README.md "Reading a parked trial"). Read-only: the source is the
 * aap_service preload's state file /tmp/waa-aac/video (waa/aacfix/vidmon.c), read at each minute sample
 * and at the session's end; nothing runs here between them. The preload keeps, per second of the
 * monotonic clock (the clock of these rows), the frames that arrived at the stock video push (in), the
 * decoded frames that reached the display sink's pad (out), their bytes and the largest frame, for the
 * latest 64 seconds; per video session its gap counts and its ten longest gaps.
 *
 * A second with any event made the preload publish in that second, so a second after the newest
 * published one and more than 3 s ago had no frame at all (the stream was quiet). Runs of at least
 * five seconds without any frame on either side are idle (projection without video: the phone's own
 * screen, a pause, the time before the first frame), counted apart from the rates.
 * Rows:
 *   video transport= n= idle= lost= in=min/p10/p50/max out=min/p10/p50/max in_lt=<20>/<10>/<run>@<ms>
 *         out_lt=... all=min/p10/p50/max zero=<runs>/<longest s>@<ms> frames=<in>/<out> burst_kib=<kib>@<ms>
 *         fmax_kib=<kib> [b500=<frames>/<kib>@<ms> span=<arrival ms>]   (each minute and at the end)
 *   video_gap sid= at= ms= size= before= after= key= quiet= [context]   one per long arrival gap
 *   video_out_gaps sid= at=<ms>/<gap>,...
 *   video_session transport= sid= ... vdrop= (at the end)
 *   video_hold transport= sid= ... vdrop=     (the same fields at the phone's Bluetooth drop, see video_hold)
 * video_session_begin/count: the frames and plays of this session for vwin.c (see video_session_count). */
#define _GNU_SOURCE
#include "video.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

enum { SECS = 64, WINDOW = 128, IDLE_RUN = 5, WORST = 10, MINUTE_GAPS = 3 };
/* An open record's play counts as "played, no frame" once its publication is this old: the car's first frame
   came 0.11-0.27 s after a play (cmu-20261123-f7c4); 5 s is 18 times that, above the 3 s after which the minute
   rows call a second without publication quiet, with 2 s more for a publisher thread the CPU delays. */
enum { PLAY_FRAME_MS = 5000 };
/* Every required key read here: the aacfix gate checks that the real preload writes each of them.
 * short= is optional (older records, including the storage fixtures, have no histogram): the
 * vidmon_latency producer test checks that the current preload writes it. */

static const char *const video_keys[] = {"vidmon", "pid", "pub", "probe", "vdrop", "sid", "ended", "starts", "frames", "out",
                                         "bytes", "keys", "fails", "frame_max", "gap100", "gap250", "gap500",
                                         "gap_max", "gap_at", "out_gap100", "out_gap250", "out_gap500", "out_max",
                                         "out_at", "first_ms", "last_ms", "sec", "fin", "fout", "kib", "fmax",
                                         "worst", "oworst", "burst"};
enum { NKEYS = sizeof video_keys / sizeof *video_keys };
static struct {
    int on;
    char transport[12];
    long long done; /* the newest second already in a row */
    long long rep[4]; /* pid, sid, frames, out of the record last written as video_session */
    long long gap_pid, gap_sid, out_done; /* the record whose gaps are written; display gaps up to this time */
    long long input_from; /* first episode still eligible for this transport */
    long long start_s; /* the session's first second: video_secs covers start_s .. start_s+179 */
    int input_pid;
    unsigned input_missed; /* producer total at the last admitted row */
    long long worst_at;                   /* H8: newest second already written as video_worst */
    long long first_shown;                /* C12: the first_ms already written on a minute row */
    long long before[2];                  /* H6: pid, sid of a record already ended at this session's start */
    long long written[32];                /* the times of its arrival gaps already written (a ring) */
    unsigned nwritten;
    long long short_from, short_pid, short_sid, short_seen[4];
    long long lat_pid, lat_sid;
    int fallback_logged; /* the transition was written for this player record */
    char lat_seen[3][160]; /* complete clock-minute fields accepted by the writer, including revisions */
    int last;     /* the latest read_state: 0 read, 1 absent, -1 unusable */
    long long age; /* the latest read: ms since the file's last publication (wall clock), -1 unknown */
    int end_read; /* the end sample's read is in text, for video_session_count */
} vd;
static char text[8192];

static const char *value(const char *key)
{
    size_t n = strlen(key);
    for (const char *p = text; (p = strstr(p, key)); p += n)
        if ((p == text || p[-1] == ' ') && p[n] == '=')
            return p + n + 1;
    return NULL;
}
static long long num(const char *key, long long fallback)
{
    const char *v = value(key);
    char *end;
    if (!v)
        return fallback;
    errno = 0;
    long long x = strtoll(v, &end, 10);
    return errno || end == v || (*end && *end != ' ' && *end != '\n') ? fallback : x;
}
/* the decoder's display drop of the record (waa/aacfix/README.md "Decoder display drop"): its word, "?" when longer
   than a word of the preload's */
static const char *vdrop(void)
{
    static char w[6];
    const char *v = value("vdrop");
    size_t k = v ? strcspn(v, " \n") : 0;
    if (!k || k >= sizeof w)
        return "?";
    memcpy(w, v, k);
    w[k] = 0;
    return w;
}
/* a list of SECS numbers, oldest second first */
static int list(const char *key, unsigned out[SECS])
{
    const char *v = value(key);
    for (unsigned i = 0; v && i < SECS; i++) {
        char *end;
        unsigned long x = strtoul(v, &end, 10);
        if (end == v || (i + 1 < SECS ? *end != ',' : *end && *end != ' ' && *end != '\n'))
            return -1;
        out[i] = (unsigned)x;
        v = end + 1;
    }
    return v ? 0 : -1;
}

static int by_value(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : x > y;
}
/* min/p10/p50/max and the seconds below 20 and 10 frames, the longest run below 20, the worst second */
static int side(char *row, size_t cap, const char *name, const unsigned *v, const int *idle, const long long *sec,
                unsigned n, char *lt, size_t ltcap)
{
    unsigned s[WINDOW], k = 0, lt20 = 0, lt10 = 0, run = 0, longest = 0;
    long long worst = -1;
    unsigned low = ~0u;
    for (unsigned i = 0; i < n; i++) {
        if (idle[i]) {
            run = 0;
            continue;
        }
        s[k++] = v[i];
        lt20 += v[i] < 20, lt10 += v[i] < 10;
        run = v[i] < 20 ? run + 1 : 0;
        if (run > longest)
            longest = run;
        if (v[i] < low)
            low = v[i], worst = sec[i];
    }
    qsort(s, k, sizeof *s, by_value);
    snprintf(lt, ltcap, " %s_lt=%u/%u/%u@%lld", name, lt20, lt10, longest, worst * 1000);
    return snprintf(row, cap, " %s=%u/%u/%u/%u", name, s[0], s[(k - 1) * 10 / 100], s[(k - 1) * 50 / 100],
                    s[k - 1]);
}

/* Without its publisher thread the preload publishes only at play and deinit (pub=edges): an open record's
   frames are not in the file yet (adv14c Fable F1) */
static int edges_open(void)
{
    const char *p = value("pub");
    return p && !strncmp(p, "edges", 5) && num("ended", 0) != 1;
}
static int read_state(void)
{
    char path[256];
    snprintf(path, sizeof path, "%s/video", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    vd.last = -1;
    errno = 0;
    if (read_text(path, text, sizeof text) <= 0) {
        vd.last = errno == ENOENT ? 1 : -1;
        return -1;
    }
    /* after the read: a newer file then only makes the age shorter. Both are the wall clock (never set on
       this car: snapshot.c clock_row); a time ahead of it is unknown. */
    struct stat st;
    struct timespec t;
    vd.age = -1;
    if (!stat(path, &st) && !clock_gettime(CLOCK_REALTIME, &t)) {
        long long age = ((long long)t.tv_sec - st.st_mtim.tv_sec) * 1000 + (t.tv_nsec - st.st_mtim.tv_nsec) / 1000000;
        vd.age = age < 0 ? -1 : age;
    }
    /* the record's identity and counters stand alone: a play without a frame publishes sec=-1 (no sampled
       second yet) and is the black screen video_session_count must see (adv14b2 codex V1) */
    if (num("vidmon", 0) != 1)
        return -1;
    for (unsigned i = 0; i < NKEYS; i++) /* another layout: no row from it */
        if (!value(video_keys[i]))
            return -1;
    vd.last = 0;
    return 0;
}

/* H6: the record read last belongs to this session (it is not the one already ended at its start) */
static int own_record(void)
{
    return num("pid", -1) != vd.before[0] || num("sid", -1) != vd.before[1];
}
/* A buffered picture can end an input gap inside the socket stall. Only a
   silence spanning the observed socket recovery identifies the recovered picture. */
long long video_stall_picture(long long onset, long long recovery)
{
    if (vd.last || strcmp(vd.transport, "wireless") || !own_record()) return -1;
    const char *p = value("pics");
    while (p && *p >= '0' && *p <= '9') {
        char *end;
        long long at = strtoll(p, &end, 10);
        if (*end != '/') break;
        p = end + 1;
        long long ms = strtoll(p, &end, 10);
        if (p == end || (*end && !strchr(", \n", *end)) || ms < 500 || ms > at) break;
        long long start = at - ms;
        if (at >= recovery && recovery - (start > onset ? start : onset) >= 500)
            return at - onset;
        p = *end == ',' ? end + 1 : NULL;
    }
    return -1;
}

static void gap_rows(int end, int latency);

/* Earlier preload records used a bare !. */
static const char *fallback_end(const char *p)
{
    if (*p != '!') return p;
    p++;
    if (*p == 'p' || *p == 'u' || *p == 't') p++;
    return p;
}

static size_t lag_word(const char *v, long long *minute, size_t *lag_len)
{
    const char *p = v;
    for (unsigned j = 0; j < 13; j++) {
        char *e;
        if (*p != '-' && (*p < '0' || *p > '9')) return 0;
        errno = 0;
        long long x = strtoll(p, &e, 10);
        if (errno || e == p || x < (j >= 1 && j <= 3 ? -1 : 0) ||
            (j && x > UINT_MAX))
            return 0;
        if (!j) *minute = x;
        /* Seven fields in the first FIFO preload, nine with ordered/stamped.
         * The latter can carry discard counts and a fallback cause. */
        if ((j == 6 || j == 8) && strchr(", \n", *e))
            return *lag_len = (size_t)(e - v);
        if (j == 8) {
            if (*e != ':') return 0;
            *lag_len = (size_t)(e - v);
            if (e[1] == '!') {
                p = fallback_end(e + 1);
                return strchr(", \n", *p) ? (size_t)(p - v) : 0;
            }
        } else if (j == 12) {
            p = fallback_end(e);
            return strchr(", \n", *p) ? (size_t)(p - v) : 0;
        } else if (*e != '/') return 0;
        p = e + 1;
    }
    return 0;
}
/* The frame probe and daemon minutes have different origins. Write each completed
 * monotonic minute once (and the final partial one at SAVE). A silent stream's last
 * publication can be corrected when the next frame arrives. Old preloads lack lat. */
static int write_minute(const char *row, int end, long long now_s, const char *v)
{
    int posted = 0;
    if (v) {
        long long pid = num("pid", -1), sid = num("sid", -1);
        if (pid != vd.lat_pid || sid != vd.lat_sid) {
            memset(vd.lat_seen, 0, sizeof vd.lat_seen);
            vd.fallback_logged = 0;
            vd.lat_pid = pid, vd.lat_sid = sid;
        }
        for (unsigned i = 0; i < 3 && *v != '-'; i++) {
            long long minute = -1;
            size_t lag_len = 0;
            size_t n = lag_word(v, &minute, &lag_len);
            if (!n || n + 4 >= sizeof vd.lat_seen[0]) break;
            char lag[sizeof vd.lat_seen[0]];
            int len = snprintf(lag, sizeof lag, "%.*so", (int)lag_len, v);
            const char *fallback = memchr(v + lag_len, '!', n - lag_len);
            size_t fields = n - lag_len;
            if (fallback && vd.fallback_logged) fields = (size_t)(fallback - (v + lag_len));
            if (fields > 1)
                len += snprintf(lag + len, sizeof lag - len, " d=%.*s", (int)(fields - 1), v + lag_len + 1);
            char *seen = vd.lat_seen[minute % 3];
            if ((end || minute < now_s / 60 || num("ended", 0)) && (strlen(seen) != n || memcmp(v, seen, n))) {
                /* Reserve a signed 64-bit timestamp, its space and the newline.
                 * An unusually wide row or a second due minute keeps its own whole field. */
                int wrote;
                if (!posted && strlen(row) + 5 + len + 22 <= 383)
                    wrote = posted = note("%s lag=%s", row, lag);
                else if (strcmp(vd.transport, "wireless"))
                    wrote = note("video transport=%s lag=%s", vd.transport, lag);
                else
                    wrote = note("video lag=%s", lag);
                if (wrote) {
                    memcpy(seen, v, n);
                    seen[n] = 0;
                    vd.fallback_logged |= fallback != NULL;
                }
            }
            if (v[n] != ',') break;
            v += n + 1;
        }
    }
    return posted || note("%s", row);
}
static const char *short_uint(const char *p, long long max, long long *out)
{
    if (*p < '0' || *p > '9' || (*p == '0' && p[1] >= '0' && p[1] <= '9')) return NULL;
    char *end;
    errno = 0;
    *out = strtoll(p, &end, 10);
    return errno || *out > max ? NULL : end;
}

/* The journal allows 3,360 B a minute for every row. A short-gap row is a measurement, not a session
 * record: it is the first class the writer drops. Fixed-width base36 fields and minute-relative sample
 * offsets keep a typical three-sample row at about 50 B including the timestamp and newline. */
static const char short_b36[] = "0123456789abcdefghijklmnopqrstuvwxyz";
static char *short36(char *at, unsigned long long v)
{
    char rev[16];
    unsigned n = 0;
    do { rev[n++] = short_b36[v % 36]; v /= 36; } while (v);
    while (n) *at++ = rev[--n];
    return at;
}
/* An open preload file may have been written on the first picture of its
 * latest second. A later minute or the deinit's snapshot proves completeness. */
static void short_rows(long long newest)
{
    const char *p = value("short"); /* earlier preload records have no histogram */
    if (!p || *p == '-' || !own_record()) return;
    long long pid = num("pid", -1), sid = num("sid", -1);
    if (pid < 1 || sid < 1) return;
    if (pid != vd.short_pid || sid != vd.short_sid) {
        vd.short_pid = pid, vd.short_sid = sid;
        memset(vd.short_seen, 0, sizeof vd.short_seen);
    }
    int ended = num("ended", 0) == 1;
    for (unsigned i = 0; i < 4; i++) {
        long long minute, x;
        p = short_uint(p, LLONG_MAX / 60000 - 1, &minute);
        if (!p || *p != '/') return;
        ++p;
        unsigned bins[8], max = 0, nonzero = 0;
        for (unsigned b = 0; b < 8; b++) {
            p = short_uint(p, 625, &x); /* even 96 ms gaps allow at most 625 in a minute */
            if (!p || *p != (b == 7 ? ':' : '/')) return;
            bins[b] = (unsigned)x;
            if (bins[b] > max) max = bins[b];
            nonzero |= bins[b];
            p++;
        }
        unsigned off[4], ns = 0;
        if (*p == '-') p++;
        else {
            long long start = minute * 60000, prev = start - 1;
            for (;;) {
                long long at, ms;
                p = short_uint(p, start + 59999, &at);
                if (!p || *p != '/' || at <= prev) return;
                p = short_uint(p + 1, 250, &ms);
                if (!p || ms < 101) return;
                if (ns < 4) off[ns++] = (unsigned)(at - start);
                if (*p != ',') break;
                if (ns == 4) return;
                prev = at;
                p++;
            }
        }
        if (*p && *p != '\n' && *p != ' ' && *p != ';') return;
        long long *seen = &vd.short_seen[minute & 3];
        if (nonzero && minute >= vd.short_from && minute <= newest / 60 &&
            (minute < newest / 60 || ended) && *seen != minute + 1) {
            char mb[8], hb[20], sb[24];
            char *m = short36(mb, minute);
            *m = 0;
            char *h = hb;
            if (max < 36) /* one base36 digit per bin; 36 or more uses the wide form below */
                for (unsigned b = 0; b < 8; b++) *h++ = short_b36[bins[b]];
            else {
                /* Uppercase 'A' marks the wide form. Exactly two base36 digits per
                   bin (625 < 36*36) keep every bin boundary readable: shortest-form
                   digits made 37/0/.. and 1/36/.. the same row. */
                *h++ = 'A';
                for (unsigned b = 0; b < 8; b++) {
                    *h++ = short_b36[bins[b] / 36];
                    *h++ = short_b36[bins[b] % 36];
                }
            }
            *h = 0;
            char *s = sb;
            if (!ns) *s++ = '-';
            else for (unsigned j = 0; j < ns; j++) {
                if (j) *s++ = ',';
                s = short36(s, off[j]);
            }
            *s = 0;
            if (note_measurement(minute, "video_short %s %s %s", mb, hb, sb))
                *seen = minute + 1;
        }
        if (*p != ';') return;
        p++;
    }
}

struct play_span { long long from, to; }; /* monotonic ms, exclusive end; zero while playing */
enum { PLAY_KEEP = 16 }; /* vidmon.c START_KEEP */

static unsigned play_spans(struct play_span spans[PLAY_KEEP], long long first, long long newest)
{
    if (!own_record()) return 0;
    char path[256], buf[1024];
    snprintf(path, sizeof path, "%s/video-play", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    int pos;
    long long pid, sid;
    if (read_text(path, buf, sizeof buf) > 0 && sscanf(buf, "%lld %lld %n", &pid, &sid, &pos) == 2 &&
        pid == num("pid", -1) && sid == num("sid", -1)) {
        const char *p = buf + pos;
        unsigned n = 0;
        while (*p >= '0' && *p <= '9' && n < PLAY_KEEP) {
            p = short_uint(p, LLONG_MAX, &spans[n].from);
            if (!p || *p != '/') return 0;
            p = short_uint(p + 1, LLONG_MAX, &spans[n].to);
            if (!p || (spans[n].to && spans[n].to < spans[n].from)) return 0;
            n++;
            if (*p != ',') break;
            p++;
        }
        return !*p || *p == '\n' ? n : 0;
    }
    /* Older frame files have no Stop. Only the interval witnessed by the frames
       is usable. Without an endpoint, stay inside the published seconds. */
    long long from = num("first_ms", 0), last = num("last_ms", 0);
    spans[0].from = from > 0 ? from : first * 1000;
    spans[0].to = last > 0 && last < LLONG_MAX ? last + 1 : (newest + 1) * 1000;
    return 1;
}

enum { OUTSIDE_PLAY, PART_PLAY, FULL_PLAY };
static int play_coverage(const struct play_span *spans, unsigned count, long long sec)
{
    long long from = sec * 1000, to = from + 1000;
    int coverage = OUTSIDE_PLAY;
    for (unsigned i = 0; i < count; i++) {
        if (spans[i].to == spans[i].from || spans[i].from >= to || (spans[i].to && spans[i].to <= from)) continue;
        if (spans[i].from <= from && (!spans[i].to || spans[i].to >= to)) return FULL_PLAY;
        coverage = PART_PLAY;
    }
    return coverage;
}

static void minute_row(int end)
{
    long long now_s = wpp_now_ms() / 1000;
    unsigned fin[SECS], fout[SECS], kib[SECS], fmax[SECS];
    int unread = read_state();
    if (!unread && edges_open()) { /* not rated: the ended record's ring rates these seconds, if it comes */
        note("video transport=%s state=edges", vd.transport);
        return;
    }
    if (!unread && num("sec", -1) < 0 && num("starts", 0) > 0) { /* played, no frame yet: a black screen (F5) */
        note("video transport=%s state=play-only starts=%lld", vd.transport, num("starts", 0));
        vd.done = now_s - 1;
        return;
    }
    if (unread || num("sec", -1) < 0 || list("fin", fin) || list("fout", fout) || list("kib", kib) || list("fmax", fmax)) {
        note("video transport=%s state=none", vd.transport);
        vd.done = now_s - 1;
        return;
    }
    long long newest = num("sec", -1), limit = end ? newest : newest - 1, first = vd.done + 1;
    short_rows(newest);
    int probe = num("probe", 0) > 0;
    if (now_s - 3 > limit)
        limit = now_s - 3; /* quiet since the newest publication: no frame in those seconds */
    unsigned lost = 0, n = 0, in[WINDOW], out[WINDOW], k[WINDOW], m[WINDOW];
    long long sec[WINDOW];
    int idle[WINDOW], scope[WINDOW];
    struct play_span spans[PLAY_KEEP];
    unsigned nspans = play_spans(spans, first, newest);
    if (nspans && first < spans[0].from / 1000) first = spans[0].from / 1000;
    if (nspans && spans[nspans - 1].to && limit > (spans[nspans - 1].to - 1) / 1000)
        limit = (spans[nspans - 1].to - 1) / 1000;
    /* Count expired playing seconds once, even across long pauses or two
       playback intervals that touch the same second. */
    long long oldest = newest - SECS + 1;
    if (oldest < limit - WINDOW + 1) oldest = limit - WINDOW + 1;
    if (oldest > limit + 1) oldest = limit + 1;
    for (unsigned i = 0; first < oldest && i < nspans; i++) {
        if (spans[i].to == spans[i].from) continue;
        long long start = spans[i].from / 1000;
        long long stop = spans[i].to ? (spans[i].to - 1) / 1000 + 1 : limit + 1;
        if (start < first) start = first;
        if (stop > oldest) stop = oldest;
        if (start < stop) {
            lost += (unsigned)(stop - start);
            first = stop;
        }
    }
    if (first < oldest) first = oldest;
    for (long long s = first; nspans && s <= limit; s++) {
        int coverage = play_coverage(spans, nspans, s);
        unsigned i = (unsigned)(s - (newest - SECS + 1)), quiet = s > newest || coverage == OUTSIDE_PLAY;
        in[n] = quiet ? 0 : fin[i], out[n] = quiet ? 0 : fout[i];
        k[n] = quiet ? 0 : kib[i], m[n] = quiet ? 0 : fmax[i];
        /* The preload publishes at the first frame of a second; the newest second before a silence holds
           only what had arrived by then, never corrected: a lower bound, kept out of the floors. */
        scope[n] = coverage == FULL_PLAY && !end && s == newest && now_s - 3 > newest ? PART_PLAY : coverage;
        sec[n++] = s;
    }
    if (nspans && limit > vd.done)
        vd.done = limit;
    unsigned idles = 0, used = 0;
    for (unsigned i = 0; i < n;) { /* zero runs of IDLE_RUN seconds or more */
        unsigned j = i;
        while (j < n && scope[j] == FULL_PLAY && !in[j] && (!probe || !out[j]))
            j++;
        for (unsigned x = i; x < j; x++)
            idle[x] = j - i >= IDLE_RUN;
        if (j - i >= IDLE_RUN)
            idles += j - i;
        if (j == i)
            idle[j++] = 0;
        i = j;
    }
    /* Every second, idle or not (a total freeze inside motion is a run of zero seconds too): the floor
       over all of them and the zero-frame runs, the longest with the second it began. */
    unsigned all[WINDOW], na = 0, runs = 0, longest = 0, run = 0;
    long long run_at = -1, longest_at = -1;
    for (unsigned i = 0; i < n; i++) {
        if (scope[i] != FULL_PLAY) {
            run = 0;
            continue;
        }
        all[na++] = in[i];
        if (in[i]) {
            run = 0;
            continue;
        }
        if (!run++)
            runs++, run_at = sec[i];
        if (run > longest)
            longest = run, longest_at = run_at;
    }
    qsort(all, na, sizeof *all, by_value);
    for (unsigned i = 0; i < n; i++)
        idle[i] = idle[i] || scope[i] != FULL_PLAY; /* from here: left out of the active-only floor */
    unsigned frames = 0, shown = 0, burst = 0, big = 0;
    long long burst_at = -1;
    for (unsigned i = 0; i < n; i++) {
        used += !idle[i];
        frames += in[i], shown += out[i];
        if (k[i] > burst)
            burst = k[i], burst_at = sec[i];
        if (m[i] > big)
            big = m[i];
    }
    char row[384], lt_in[48], lt_out[48] = "";
    const char *latency = own_record() && num("probe", 0) == 1 && !strcmp(vdrop(), "off") ? value("lat") : NULL;
    int at = snprintf(row, sizeof row, "video");
    if (!latency || strcmp(vd.transport, "wireless"))
        at += snprintf(row + at, sizeof row - at, " transport=%s", vd.transport);
    at += snprintf(row + at, sizeof row - at, " n=%u", used);
    if (!latency || idles)
        at += snprintf(row + at, sizeof row - at, " idle=%u", idles);
    if (!latency || lost)
        at += snprintf(row + at, sizeof row - at, " lost=%u", lost);
    if (used) {
        at += side(row + at, sizeof row - at, "in", in, idle, sec, n, lt_in, sizeof lt_in);
        if (probe)
            at += side(row + at, sizeof row - at, "out", out, idle, sec, n, lt_out, sizeof lt_out);
        else
            at += snprintf(row + at, sizeof row - at, " out=n/a");
        if (latency && probe && !strcmp(strchr(lt_in, '='), strchr(lt_out, '=')))
            lt_out[0] = 0; /* same low-rate counts and worst second on both sides */
        at += snprintf(row + at, sizeof row - at, "%s%s", lt_in, lt_out);
    }
    /* When no seconds were idle, all and in have exactly the same floor. */
    if (na && (!latency || idles || !used))
        at += snprintf(row + at, sizeof row - at, " all=%u/%u/%u/%u", all[0], all[(na - 1) * 10 / 100],
                       all[(na - 1) * 50 / 100], all[na - 1]);
    if (runs)
        at += snprintf(row + at, sizeof row - at, " zero=%u/%u@%lld", runs, longest, longest_at * 1000);
    else if (na && !latency)
        at += snprintf(row + at, sizeof row - at, " zero=0");
    if (used || frames)
        at += snprintf(row + at, sizeof row - at, latency ? " frames=%u/%u kib=%u@%lld/%u" :
                       " frames=%u/%u burst_kib=%u@%lld fmax_kib=%u", frames, shown, burst,
                       burst_at * 1000, big);
    /* the busiest 500 ms of a clock minute (minute/at/frames/kib/arrive_ms[/receiver dequeue ms]: the last is
       being removed from the preload, so both 5 and 6 fields are read), in this row's seconds */
    const char *b5 = value("burst");
    long long best[6] = {0};
    for (unsigned i = 0; b5 && i < 2; i++) {
        long long f[6] = {0};
        char *e = (char *)b5;
        for (unsigned j = 0; j < 6; j++) {
            errno = 0;
            f[j] = strtoll(b5, &e, 10);
            if (errno || e == b5 || (*e != '/' && (j < 4 || (*e && !strchr(", \n", *e)))))
                b5 = NULL;
            if (!b5)
                break;
            b5 = e + 1;
            if (*e != '/')
                break;
        }
        if (b5 && *e == '/') /* more than 6: another layout */
            b5 = NULL;
        if (b5 && f[2] > 0 && f[1] >= first * 1000 && f[1] < (limit + 1) * 1000 && f[3] > best[3])
            memcpy(best, f, sizeof best);
        if (b5 && *e != ',')
            break;
    }
    /* span: the burst's arrival spread at the stock push (CMU monotonic). The preload's second figure is
       not the phone's: the stock receiver stamps each frame with its own gettimeofday when its work item
       runs (VideoDataWorkItem::run, adv14 E01), so it is the receiver's dequeue spread and adds nothing
       the arrival spread does not show; it is not written. */
    if (best[2])
        at += snprintf(row + at, sizeof row - at, latency ? " b500=%lld/%lld@%lld/%lld" :
                       " b500=%lld/%lld@%lld span=%lld", best[2], best[3], best[1], best[4]);
    /* H8: the arrival gaps above 100/250/500 ms and the key-frame count are
     * cumulative in the preload; publish their deltas and the first frame's
     * stamp at every minute, including on a drive that ends with a power cut. */
    static long long base_g[3], base_keys, base_rec[2] = {-1, -1};
    long long first_new = 0;
    long long g[3] = {num("gap100", -1), num("gap250", -1), num("gap500", -1)};
    long long keys = num("keys", -1), first_ms = num("first_ms", -1);
    if (g[0] >= 0 && g[1] >= 0 && g[2] >= 0 && keys >= 0) {
        /* a new record (the next session's sid, a new aap_service's pid) counts from zero */
        long long rec[2] = {num("pid", -1), num("sid", -1)};
        if (memcmp(rec, base_rec, sizeof rec)) {
            memset(base_g, 0, sizeof base_g);
            base_keys = 0;
            memcpy(base_rec, rec, sizeof rec);
        }
        long long d[3] = {g[0] - base_g[0], g[1] - base_g[1], g[2] - base_g[2]};
        for (unsigned i = 0; i < 3; i++)
            if (d[i] < 0) d[i] = 0;
        long long dk = keys - base_keys;
        if (dk < 0) dk = 0;
        if (at < (int)sizeof row - 40)
            at += snprintf(row + at, sizeof row - at, " g=%lld/%lld/%lld keys=%lld", d[0], d[1], d[2], dk);
        /* C12: first_ms is a record constant (on video_session at the end, which a power cut never
         * reaches): once, on the first minute row that has it; the ordinary minute stays as is */
        if (first_ms > 0 && first_ms != vd.first_shown && own_record() && at < (int)sizeof row - 20) {
            at += snprintf(row + at, sizeof row - at, " first=%lld", first_ms);
            first_new = first_ms; /* G10: shown once the row is admitted */
        }
        memcpy(base_g, g, sizeof base_g);
        base_keys = keys;
    }
    if (!end && !strcmp(vd.transport, "wireless")) {
        /* H8: one row for the worst non-idle second below 10 fps in this
         * minute; the gap list only keeps the session's ten longest, so a
         * stutter at an app change could otherwise leave no row at all. */
        unsigned worst = UINT_MAX, wi = 0;
        int have = 0;
        for (unsigned i = 0; i < n; i++) {
            /* C6: a display-only stall (frames arrived, few shown) counts too when the probe measures it */
            unsigned v = probe && out[i] < in[i] ? out[i] : in[i];
            if (!idle[i] && v < 10 && v < worst) {
                worst = v, wi = i, have = 1;
            }
        }
        long long at = have ? sec[wi] * 1000 : 0;
        if (have && at > vd.worst_at) {
            char ctx[181], idle[24] = "";
            snprintf(ctx, sizeof ctx, "%s", video_gap_context(at));
            /* a shorter, whole-field context keeps the worst three-gap car
             * minute inside the 3,360 B budget even with this row every minute;
             * C6: the second's CPU idle (the context's last field) is kept */
            char *id = strstr(ctx, " idle=");
            if (id) {
                snprintf(idle, sizeof idle, "%s", id);
                *id = 0;
            }
            size_t room = 80 - strlen(idle);
            if (strlen(ctx) > room) {
                char *cut = ctx + room;
                while (cut > ctx && *cut != ' ') cut--;
                *cut = 0;
            }
            size_t len = strlen(ctx);
            snprintf(ctx + len, sizeof ctx - len, "%s", len ? idle : idle + (*idle == ' '));
            char lag[24] = "";
            unsigned near[SECS];
            if (latency && sec[wi] <= newest && !list("lnear", near)) {
                unsigned x = near[sec[wi] - (newest - SECS + 1)];
                if (x) snprintf(lag, sizeof lag, " lag=%uo", x - 1);
            }
            note("video_worst sid=%lld at=%lld in=%u out=%u kib=%u%s%s%s",
                 num("sid", -1), at, in[wi], out[wi], k[wi], lag, *ctx ? " " : "", ctx);
            vd.worst_at = at;
        }
    }
    /* The first three minutes of a wireless session second by second (frames in): a first-start still
       screen (boots 94/95: a few small frames every ~5 s for 30 s until a touch) shows as a run of 0/1
       seconds. Only this short window; a row holds at most 64 seconds and stays under the 383-byte cut. */
    if (!strcmp(vd.transport, "wireless") && n && sec[0] < vd.start_s + 180) {
        char fr[200];
        int fl = 0;
        long long from = -1;
        int last = 0;
        for (unsigned i = 0; i < n && fl < (int)sizeof fr - 6; i++) {
            if (sec[i] < vd.start_s || sec[i] >= vd.start_s + 180)
                continue;
            if (from < 0 && scope[i] == OUTSIDE_PLAY) continue;
            if (from < 0)
                from = sec[i];
            if (scope[i] != OUTSIDE_PLAY) {
                fl += snprintf(fr + fl, sizeof fr - fl, "%s%u", fl ? "," : "", in[i] > 999 ? 999 : in[i]);
                last = fl;
            } else
                fl += snprintf(fr + fl, sizeof fr - fl, ",-");
        }
        fr[last] = 0;
        if (from >= 0)
            note("video_secs sid=%lld from=%lld in=%s", num("sid", -1), from * 1000, fr);
    }
    if (write_minute(row, end, now_s, latency) && first_new)
        vd.first_shown = first_new;
    gap_rows(end, latency != NULL);
}

/* The preload's ten longest gaps of its record, each written once: at a minute those that ended more
 * than 3 s ago (their following second is complete and published), at most MINUTE_GAPS a minute and the
 * longest first, at the end the rest. Every entry of the final ten entered the list when it happened, so
 * the rows hold the session's ten longest (and some that were later pushed out of it). A candidate's
 * context (resources.c, wireless only) is taken when it is first seen, while the ring still covers it, and
 * kept until its row is admitted: a gap waits for a later minute, and a refused row is tried again
 * (adv14b2 codex L1, L2); a gap that leaves the ten before its row is admitted is never written and gives
 * its context back (adv14c codex C1). */
enum { CAPS = 2 * WORST };
static struct { long long at; char ctx[181]; } cap[CAPS]; /* C6: the whole 180-byte context */
static unsigned ncap;
static void gap_rows(int end, int latency)
{
    long long pid = num("pid", -1), sid = num("sid", -1), limit = end ? LLONG_MAX : wpp_now_ms() - 3000;
    if (pid != vd.gap_pid || sid != vd.gap_sid) {
        vd.gap_pid = pid, vd.gap_sid = sid, vd.out_done = -1;
        vd.nwritten = 0;
        ncap = 0;
    }
    long long out_max = vd.out_done;
    /* at/gap/size/before_frames/before_kib/after_frames/after_kib/key/quiet[/step], longest first: the
       optional tenth field is lag when lat is present; older records used it for receiver-clock step */
    long long g[WORST][10];
    unsigned ng = 0;
    const char *v = value("worst");
    while (v && *v != '-' && ng < WORST) {
        char *e = (char *)v;
        g[ng][9] = -1;
        for (unsigned j = 0; j < 10; j++) {
            errno = 0;
            g[ng][j] = strtoll(v, &e, 10);
            if (errno || e == v || (*e != '/' && (j < 8 || (*e && !strchr(", \n", *e)))))
                return;
            v = e + 1;
            if (*e != '/')
                break;
        }
        if (*e == '/') /* more than 10: another layout */
            return;
        ng++;
        if (*e != ',')
            break;
    }
    /* a gap pushed out of the ten is never written: its slot goes back before newcomers are captured (the
       table filled with them on a worsening drive and later, longer gaps lost their context: adv14c codex C1) */
    for (unsigned c = 0; c < ncap;) {
        unsigned i = 0;
        while (i < ng && g[i][0] != cap[c].at)
            i++;
        if (i == ng)
            cap[c] = cap[--ncap];
        else
            c++;
    }
    int wireless = !strcmp(vd.transport, "wireless");
    unsigned pending[WORST], np = 0;
    for (unsigned i = 0; i < ng; i++) {
        unsigned seen = 0, c = 0;
        for (unsigned k = 0; k < vd.nwritten && k < 32 && !seen; k++)
            seen = vd.written[k] == g[i][0];
        if (seen || g[i][0] > limit)
            continue;
        pending[np++] = i;
        while (c < ncap && cap[c].at != g[i][0])
            c++;
        if (c == ncap && ncap < CAPS) {
            cap[ncap].at = g[i][0];
            snprintf(cap[ncap++].ctx, sizeof cap[0].ctx, "%s", wireless ? video_gap_context(g[i][0]) : "");
        }
    }
    for (unsigned p = 0, rows = 0; p < np && (end || rows < MINUTE_GAPS); p++, rows++) {
        const long long *f = g[pending[p]];
        unsigned c = 0;
        while (c < ncap && cap[c].at != f[0])
            c++;
        const char *more = c < ncap ? cap[c].ctx : "";
        /* With lat the FIFO associates this estimate with the gap-ending input. Older
         * ten-field tuples carry receiver-clock step here, which is ignored. */
        char lag[24] = "";
        if (latency && f[9] >= 0 && f[9] <= UINT_MAX)
            snprintf(lag, sizeof lag, " lag=%uo", (unsigned)f[9]);
        if (!note("video_gap sid=%lld at=%lld ms=%lld size=%lld before=%lld/%lld after=%lld/%lld key=%lld "
                  "quiet=%lld%s%s%s",
                  sid, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], lag, *more ? " " : "", more))
            continue; /* refused: tried again with the same context */
        vd.written[vd.nwritten++ % 32] = f[0];
        if (c < ncap)
            cap[c] = cap[--ncap];
    }
    char row[300];
    int at = 0;
    v = value("oworst"); /* at/gap */
    for (unsigned i = 0; v && *v != '-' && i < WORST; i++) {
        char *e;
        long long t = strtoll(v, &e, 10), g = *e == '/' ? strtoll(e + 1, &e, 10) : -1;
        if (g < 0 || (*e && !strchr(", \n", *e)))
            break;
        if (t > vd.out_done && t <= limit && at < (int)sizeof row - 32) {
            at += snprintf(row + at, sizeof row - at, "%s%lld/%lld", at ? "," : "", t, g);
            if (t > out_max)
                out_max = t;
        }
        if (*e != ',')
            break;
        v = e + 1;
    }
    /* H8: a refused output-gap row stays pending for the next sample instead
     * of advancing past it (the gap is still the newest evidence we have). */
    int out_posted = !at || note("video_out_gaps sid=%lld at=%s", sid, row);
    if (out_posted)
        vd.out_done = end ? out_max : limit > out_max ? limit : out_max;
}

/* The record read for a summary row: 0 and its identity, or -1 (unreadable, or nothing new since the last
 * session's video_session row: the row says none) */
static int summary_record(long long id[4])
{
    if (read_state())
        return -1;
    long long now[4] = {num("pid", -1), num("sid", -1), num("frames", -1), num("out", -1)};
    memcpy(id, now, sizeof now);
    return memcmp(id, vd.rep, 4 * sizeof *id) ? 0 : -1;
}
/* the decoder fallback's cause on a summary row (" d=!<cause>"), or "" */
static const char *summary_mark(char suffix[6])
{
    strcpy(suffix, " d=!?");
    const char *cause = value("fallback");
    if (cause && *cause && strchr("put1", *cause) && strchr(" \n", cause[1]))
        suffix[4] = *cause == '1' ? '\0' : *cause;
    else suffix[0] = '\0';
    return suffix;
}

static void session_rows(void)
{
    long long id[4];
    char suffix[6];
    if (summary_record(id)) {
        note("video_session transport=%s none", vd.transport);
        return;
    }
    memcpy(vd.rep, id, sizeof id);
    note("video_session transport=%s sid=%lld ended=%lld starts=%lld frames=%lld/%lld bytes=%lld keys=%lld "
         "fails=%lld frame_max=%lld in_gaps=%lld/%lld/%lld in_max=%lld@%lld out_gaps=%lld/%lld/%lld "
         "out_max=%lld@%lld first_ms=%lld last_ms=%lld probe=%lld vdrop=%s%s",
         vd.transport, id[1], num("ended", -1), num("starts", -1), id[2], id[3], num("bytes", -1), num("keys", -1),
         num("fails", -1), num("frame_max", -1), num("gap100", -1), num("gap250", -1), num("gap500", -1),
         num("gap_max", -1), num("gap_at", -1), num("out_gap100", -1), num("out_gap250", -1),
         num("out_gap500", -1), num("out_max", -1), num("out_at", -1), num("first_ms", -1), num("last_ms", -1),
         num("probe", -1), vdrop(), summary_mark(suffix));
}

/* The video_session fields of a session still running when the phone's Bluetooth link dropped (main.c hangup),
 * under their own kind: a power cut before the receiver ends the session keeps them (upload cmu-20261219-_OXH
 * boot 0018). It leaves vd.rep and the end count's read alone, so the end still writes its own video_session. */
void video_hold(const char *transport)
{
    long long id[4];
    char suffix[6];
    if (!vd.on || strcmp(vd.transport, transport))
        return;
    if (summary_record(id)) {
        note("video_hold transport=%s none", vd.transport);
        return;
    }
    note("video_hold transport=%s sid=%lld ended=%lld starts=%lld frames=%lld/%lld bytes=%lld keys=%lld "
         "fails=%lld frame_max=%lld in_gaps=%lld/%lld/%lld in_max=%lld@%lld out_gaps=%lld/%lld/%lld "
         "out_max=%lld@%lld first_ms=%lld last_ms=%lld probe=%lld vdrop=%s%s",
         vd.transport, id[1], num("ended", -1), num("starts", -1), id[2], id[3], num("bytes", -1), num("keys", -1),
         num("fails", -1), num("frame_max", -1), num("gap100", -1), num("gap250", -1), num("gap500", -1),
         num("gap_max", -1), num("gap_at", -1), num("out_gap100", -1), num("out_gap250", -1),
         num("out_gap500", -1), num("out_max", -1), num("out_at", -1), num("first_ms", -1), num("last_ms", -1),
         num("probe", -1), vdrop(), summary_mark(suffix));
}

/* The producer retains several completed Plays, including one that preceded
 * activation. Use the Play clock even if a later sample gets the log credit.
 * The tmpfs cursor also covers a daemon restart during the same receiver run. */
static void start_rows(void)
{
    static long long last = -1, saved;
    const char *dir = setting("WAA_AAC_DIR", "/tmp/waa-aac");
    char path[256], cursor[256], line[128];
    snprintf(path, sizeof path, "%s/video-starts", dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    snprintf(cursor, sizeof cursor, "%s/video-starts.seen", dir);
    if (last < 0) {
        last = 0;
        if (read_text(cursor, line, sizeof line) > 0) last = saved = atoll(line);
    }
    long long now = wpp_now_ms();
    while (fgets(line, sizeof line, f)) {
        long long at;
        int pre, callbacks;
        char slots[80], sep, end, count[16] = "";
        int fields = sscanf(line, "%lld %d %79[0123456789abcdef+smlSMLuvw,-]%c%d%c",
                            &at, &pre, slots, &sep, &callbacks, &end);
        if (fields < 4 || at <= last || at > now || pre < -1) continue;
        if (fields == 6 && sep == ' ' && end == '\n' && callbacks >= 0)
            snprintf(count, sizeof count, " c=%d", callbacks);
        else if (sep != '\n') continue; /* older rows end just after the input list */
        if (!note_at(at, "video_start p=%d%s in=%s", pre, count, slots)) break;
        last = at;
    }
    fclose(f);
    if (last != saved) {
        snprintf(path, sizeof path, "%s/video-starts.seen.tmp", dir);
        snprintf(line, sizeof line, "%lld\n", last);
        if (!atomic_file_staged(path, cursor, line)) saved = last;
    }
}

/* G10: the first picture's stamp at the 20 s early sample, when the record has it already: a session
 * that ends by a power cut between 20 and 60 s keeps it. Marked shown only when the row was admitted. */
void video_early(const char *transport)
{
    if (!vd.on || strcmp(vd.transport, transport)) return;
    start_rows();
    if (read_state()) return;
    long long first_ms = num("first_ms", -1);
    if (first_ms > 0 && first_ms != vd.first_shown && own_record() &&
        note("video_first transport=%s sid=%lld first_ms=%lld vdrop=%s", vd.transport, num("sid", -1), first_ms,
             vdrop()))
        vd.first_shown = first_ms;
}
struct input_result {
    long long at;
    int first, hand, frames, shown, gap, out_gap;
};

static int worst_input(const void *a, const void *b)
{
    const struct input_result *x = a, *y = b;
    int xd = x->first < 0 ? 1000 : x->first, yd = y->first < 0 ? 1000 : y->first;
    if (xd != yd) return yd - xd;
    if (x->frames != y->frames) return x->frames - y->frames;
    return (x->at > y->at) - (x->at < y->at);
}

/* vwin is a process-start decision. Only the publishing process's state
 * establishes its window. The phone's outstanding credit count is unknown. */
static int input_window(const char *dir, int pid)
{
    char path[256], text[96];
    snprintf(path, sizeof path, "%s/vwin", dir);
    if (read_text(path, text, sizeof text) <= 0) return -1;
    char *owner = strstr(text, " pid=");
    if (!owner || strtol(owner + 5, NULL, 10) != pid) return -1;
    if (!strncmp(text, "stock ", 6)) return 4;
    int window;
    return sscanf(text, "window=%d", &window) == 1 && window >= 4 && window <= 12 ? window : -1;
}

static void input_row(void)
{
    const char *dir = setting("WAA_AAC_DIR", "/tmp/waa-aac");
    char path[256], line[96];
    snprintf(path, sizeof path, "%s/inputs", dir);
    FILE *f = fopen(path, "r");
    if (!f) return;
    enum { KEEP = 144 };
    struct input_result rows[KEEP];
    unsigned frames[KEEP], shown[KEEP], n = 0, measured = 0, late = 0;
    long long now = wpp_now_ms(), latest = -1;
    int pid = 0;
    unsigned total = 0;
    if (fgets(line, sizeof line, f) && sscanf(line, "input1 %d %u", &pid, &total) >= 1 && pid > 0) {
        for (unsigned i = 0; i < KEEP && fgets(line, sizeof line, f); i++) {
            struct input_result r;
            if (sscanf(line, "%lld %d %d %d %d %d %d", &r.at, &r.first, &r.hand, &r.frames,
                       &r.shown, &r.gap, &r.out_gap) != 7 || r.at < vd.input_from || r.at > now - 1000 ||
                r.first < -1 || r.first >= 1000 || r.hand < -1 || r.hand >= 1000 ||
                r.frames < 0 || r.frames > 65535 || r.shown < -1 || r.shown > 65535 ||
                r.gap < 0 || r.gap > 1000 || r.out_gap < -1 || r.out_gap > 1000) continue;
            if (r.shown >= 0) shown[measured++] = (unsigned)r.shown;
            rows[n] = r;
            frames[n++] = (unsigned)r.frames;
            late += r.first < 0 || r.first > 500;
            if (r.at > latest) latest = r.at;
        }
    }
    fclose(f);
    unsigned missed = pid > 0 ? total - (pid == vd.input_pid ? vd.input_missed : 0) : 0;
    if (!n && !missed) return;
    qsort(rows, n, sizeof *rows, worst_input);
    qsort(frames, n, sizeof *frames, by_value);
    qsort(shown, measured, sizeof *shown, by_value);
    char worst[224] = "-";
    int len = 0;
    for (unsigned i = 0; i < n && i < 3; i++) {
        const struct input_result *r = &rows[i];
        char flags[3] = "--";
        if (!strcmp(vd.transport, "wireless")) video_input_link(r->at, flags);
        len += snprintf(worst + len, sizeof worst - len, "%s%lld/%d/%d/%d/%d/%d/%d/%s",
                        i ? "," : "", r->at, r->first, r->hand, r->frames, r->shown, r->gap, r->out_gap, flags);
    }
    if (note("input %sn=%u first=%d/%d frames=%u/%u shown=%d/%d"
             " shown_n=%u late=%u missed=%u win=%d worst=%s",
             measurement_transport(vd.transport), n, n ? rows[n / 2].first : -1, n ? rows[0].first : -1,
             n ? frames[(n - 1) / 2] : 0, n ? frames[0] : 0,
             measured ? (int)shown[(measured - 1) / 2] : -1, measured ? (int)shown[0] : -1,
             measured, late, missed, input_window(dir, pid), worst)) {
        if (n) vd.input_from = latest + 1;
        vd.input_pid = pid;
        vd.input_missed = total;
    }
}

void video_sample(const char *transport, enum sample_point point)
{
    if (point == SAMPLE_ACTIVE) {
        vd.on = 1;
        snprintf(vd.transport, sizeof vd.transport, "%s", transport);
        vd.input_from = wpp_now_ms();
        vd.short_from = vd.input_from / 60000;
        vd.done = vd.input_from / 1000 - 1;
        vd.start_s = vd.input_from / 1000;
        vd.worst_at = 0;
        /* H6: a record already ended when this session starts is an earlier session's (a restarted
         * daemon finds it on disk): its first picture is not this session's */
        vd.before[0] = vd.before[1] = -1;
        if (!read_state() && num("ended", 0) == 1)
            vd.before[0] = num("pid", -1), vd.before[1] = num("sid", -1);
        return;
    }
    if (!vd.on || strcmp(vd.transport, transport))
        return;
    start_rows();
    input_row();
    minute_row(point == SAMPLE_END);
    if (point == SAMPLE_END) {
        session_rows();
        log_short_overflow(1);
        vd.on = 0;
        vd.end_read = 1;
    }
}

/* The record at CONNECTED: pid, sid, frames, starts (all 0: no state file yet); set=0 when unusable */
static struct { int set; long long id[4]; } vbase;
static int record_id(long long id[4])
{
    if (vd.last < 0)
        return -1;
    memset(id, 0, 4 * sizeof *id);
    if (vd.last == 0) {
        const char *k[4] = {"pid", "sid", "frames", "starts"};
        for (unsigned i = 0; i < 4; i++)
            if ((id[i] = num(k[i], -1)) < 0)
                return -1;
    }
    return 0;
}
void video_session_begin(void)
{
    vd.end_read = 0;
    read_state();
    vbase.set = !record_id(vbase.id);
}
/* The preload starts a record (sid+1) at the first play or frame after a deinit (the session's end), so the
 * same record counts from the begin and the next one (or a new process's first) counts whole. A record
 * unchanged since the begin (an earlier session's, or none at both ends) is unknown, never "no frames": the
 * preload's publisher may not have run (adv14b2 O5); a session without a play is not judged anyway. One read serves
 * both the end sample's rows and this count (the end sample runs first in main.c finish). */
int video_session_count(struct video_count *c)
{
    long long id[4];
    if (!vd.end_read)
        read_state();
    vd.end_read = 0;
    int set = vbase.set;
    vbase.set = 0;
    if (!set || record_id(id))
        return -1;
    const long long *b = vbase.id;
    if (!memcmp(id, b, sizeof id) || !id[0]) /* unchanged, or present at the begin and gone now */
        return -1;
    int same = id[0] == b[0] && id[1] == b[1];
    if (!same && !(id[0] == b[0] ? id[1] == b[1] + 1 : id[1] == 1))
        return -1;
    c->pid = id[0];
    c->frames = id[2] - (same ? b[2] : 0);
    c->starts = id[3] - (same ? b[3] : 0);
    if (c->frames < 0 || c->starts < 0 || edges_open())
        return -1;
    /* An open record played without a frame (adv14c codex C2, Fable F6): frames had a chance only when the
       play's publication (the record's last: a frame would publish a newer one) is PLAY_FRAME_MS old */
    if (!c->frames && c->starts > 0 && num("ended", 0) != 1 && vd.age < PLAY_FRAME_MS)
        return -1;
    return 0;
}
