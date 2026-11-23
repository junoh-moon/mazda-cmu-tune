/* Stream mode (waa/shim/CONTROL.md "Stream mode", SPEC.md "The design"): one row per session and the
 * automatic fallback for the NEXT CMU start. Mode `aac` is an AAC-ONLY media advert (there is no second
 * PCM media sink any more); the installer turns it on after the on-car decoder self-test passed.
 *
 * The receiver parses its attribute file once per jciAAPA lifetime, so the mode of a start is what the
 * shim decided at aap_create_session (its state: xml=, stream=). This file never changes the running
 * start: it only rewrites stream-mode (installer directory) for the next one, and never creates it
 * (absent = stock: TURN OFF, REMOVE). The table (stream_decide):
 *   - a verdict the adapter publishes in its state file (verdict=<reason>, verdict_ms=<stamp>) wins over
 *     everything: stock, why=<reason>. The 1 s poll (stream_verdict_check) writes it in the running session
 *     with a stream_verdict row; nothing ends the session. Worst case (self-test passed, both paths fail):
 *     this session's music is silent, the next session/start is PCM.
 *   - PCM that arrived at the AAC-only media sink and was played by the rescue player (rescued>0, no AAC
 *     units) -> stock, why=phone-pcm after the session (SPEC.md "The design" 4). A healthy path=own
 *     (own_pcm>0) or path=stock (frames reached PLAYING) session stays aac: the adapter judged it, so the
 *     older counter rules below are not applied to it.
 *   - the older counter rules remain for an adapter that reports no path (aac-error, aac-oversize,
 *     aac-bad-config, aac-no-config, aac-not-playing, aac-push-wait, aac-unknown-player); push_fail is no
 *     rule (the pinned stock push returns 0 or -2). Nothing lifts a lowered file.
 *   - A derived session accepted (TCP) but never CONNECTED counts a miss; two in a row -> stock,
 *     why=derived-no-connect; a CONNECTED session clears it.
 *   - The adapter kept the stock file although the shim handed on the derived one (offer=stock): a stock
 *     start; why=slot-unarmed on the row, the file is not changed.
 * The aac rules are also judged during an active session, at each minute sample (stream_session_check) for
 * wireless AND wired sessions: the first that holds writes stock at once with a stream_lowered row, so a
 * session that ends with the CMU going down (ignition off, no finish) cannot leave aac. phone-pcm, the
 * verdict at the session's end and the misses wait for that end. The media rules use only the counts since
 * this offer started (stream_offer_start) and only for a session the phone reached (TCP accepted).
 * Row: stream mode=<aac|stock|-> xml=<derived|stock|-> media=<aac|pcm|none> aac_frames=<n> aac_err=<n>
 *      aac_starts=<n> playing=<0|1> next=<aac|stock|-> why=<reason|-> misses=<n>
 *      aac_bytes=<n> pcm_bytes=<n> audio_ms=<n> gap200=<n> gap1000=<n> gap_max=<ms> gap_at=<ms|->
 *      push_wait=<n> wait_run=<n>
 * The new fields do not fit the writer's 384-byte limit, so they get their own key row after it:
 *      stream-aac advert=<aac|pcm|stock|-> path=<none|own|stock|pcm|-> own_units=<n> own_pcm=<n>
 *      own_first_ms=<ms|-1> rescued=<n> switch=<0|1> session=<wireless|wired>
 * then, when the adapter took part in an AAC offer (offer=aac|stock) or repaired the slot:
 *      stream-repair media_player=<aac|pcm|both|none> slot_moved=<n> reactivated=<n> armed=<0|1|->
 *      offer=<aac|stock|-> first=<aac|pcm|-> defaulted=<n> asc=<hex|->
 * aac_bytes..wait_run and the repair fields are evidence for the owner (waa/daemon/README.md), never a
 * fallback. The phone's setup codec is not visible to the adapter: the receiver logs it (OEM log,
 * ADSINK_CB "Setup callback for StreamType=AAP_AUDIO_STREAM_MEDIA. CodecType=<n>"). */
#define _GNU_SOURCE
#include "daemon.h"
#include "stream.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const keys[] = {"pid", "starts", "wrapped", "errors", "push_fail", "oversize", "no_config",
                                   "bad_config", "pcm_media_players", "pcm_media_pushes", "aac_bytes",
                                   "pcm_bytes", "audio_ms", "gap200", "gap1000", "adts", "push_wait", "pcm_starts",
                                   "slot_moved", "reactivated", "defaulted", "unknown_media_pushes", "unplayed",
                                   "own_units", "own_pcm", "own_err", "own_first_ms", "rescued", "switch", "verdict_ms"};
enum { NKEYS = sizeof keys / sizeof *keys, K_OWN_FIRST = 26, K_VERDICT_MS = 29 };
static long long base[NKEYS];   /* the adapter's counters at the end of the previous session */
static long long base_start; /* start_ms already judged */
static long long base_gap_at; /* the longest gap already reported (its stamp) */

static void putword(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}
static int word(const char *line, const char *key, char *out, size_t cap)
{
    size_t n = strlen(key);
    for (const char *p = line; (p = strstr(p, key)); p += n)
        if ((p == line || p[-1] == ' ' || p[-1] == '\n') && p[n] == '=') {
            size_t k = strcspn(p + n + 1, " \n");
            if (k == 0 || k >= cap) return -1;
            memcpy(out, p + n + 1, k);
            out[k] = 0;
            return 0;
        }
    return -1;
}
/* key=<integer> of a one-line file; 0 on success */
static int field(const char *line, const char *key, long long *v)
{
    char w[24], *end;
    if (word(line, key, w, sizeof w)) return -1;
    errno = 0;
    *v = strtoll(w, &end, 10);
    return errno || *end;
}

/* An aac start (the derived file parsed, the file still aac) whose AAC is seen broken in a session the phone reached:
 * the reason, else 0. Judged at each minute sample of an active session (stream_session_check) and at its end. */
static const char *broken(const struct stream_in *in)
{
    if (!in->accepted || strcmp(in->xml, "derived") || strcmp(in->mode, "aac") || strcmp(in->file_mode, "aac") ||
        !strcmp(in->offer, "stock"))
        return 0;
    /* the adapter judged these paths itself: a session with PCM flowing is healthy, whatever the older
     * counters say (the own path may have had errors before the switch to the stock player) */
    if ((!strcmp(in->path, "own") && in->own_pcm > 0) ||
        (!strcmp(in->path, "stock") && in->wrapped + in->adts > 0 && in->playing))
        return 0;
    long long frames = in->wrapped + in->adts, known = frames + in->no_config + in->oversize + in->pcm_media_pushes;
    return in->errors ? "aac-error" : in->oversize ? "aac-oversize"
         : in->bad_config ? "aac-bad-config" : in->no_config ? "aac-no-config"
         /* PLAYING is owed only once audio of the latest Start arrived: a Start alone (a paused
          * phone, also after earlier music of the session) plays nothing; an earlier Start whose audio never
          * played within 5 s is kept by the adapter (unplayed) when a later Start replaced it */
         : in->unplayed || (in->starts && in->unit_ms >= in->start_ms && in->unit_ms && !in->playing
           && in->now_ms - in->unit_ms >= AAC_PLAY_MS) ? "aac-not-playing"
         /* after PLAYING the stock push refused 500 units in a row (-2, its only refusal; about 10 s of AAC-LC
          * 48 kHz units): the phone sends, nothing plays. Before PLAYING a run is the ordinary wait for the
          * activation. push_fail (any other answer) never counts on this firmware: no rule */
         : in->playing && in->wait_run >= AAC_WAIT_RUN ? "aac-push-wait"
         /* the media went to a player the adapter never saw constructed (hy4 R5): its AAC passed raw and no
          * other counter moved */
         : in->unknown_media_pushes && !known ? "aac-unknown-player" : 0;
}

void stream_decide(const struct stream_in *in, struct stream_out *out)
{
    memset(out, 0, sizeof *out);
    snprintf(out->next, sizeof out->next, "%s", in->file_mode);
    out->why = "-";
    out->misses = in->misses;
    /* what the phone sent: AAC frames (wrapped or ADTS), else PCM media pushes; an AAC Start or a PCM
     * player without audio only names the sink it opened */
    long long frames = in->wrapped + in->adts;
    out->media = frames > 0 ? "aac" : in->pcm_media_pushes > 0 || in->rescued > 0 ? "pcm" : in->starts > 0 ? "aac"
               : in->pcm_media_players > 0 ? "pcm" : "none";
    out->player = in->starts > 0 && in->pcm_starts > 0 ? "both" : in->starts > 0 ? "aac" : in->pcm_starts > 0 ? "pcm" : "none";
    if (!strcmp(in->xml, "derived") && !strcmp(in->mode, "aac") && !strcmp(in->offer, "stock")) {
        out->why = "slot-unarmed"; /* the adapter opened the live file instead: a stock start, the file stays */
        return;
    }
    int derived = !strcmp(in->xml, "derived") && !strcmp(in->mode, "aac");
    if (!derived || strcmp(in->file_mode, "aac")) return; /* stock starts and a lowered file: nothing */
    /* media evidence counts only for a session the phone reached (TCP accepted): the counts start at the
     * offer (stream_offer_start), before the phone can send */
    /* a verdict published by the adapter wins: stock with that reason, at the session's end if the 1 s poll
     * did not already write it */
    const char *bad = strcmp(in->verdict, "-") ? in->verdict : broken(in);
    /* PCM that arrived at the AAC-only media sink and was played by the rescue player: the next start offers
     * what this phone uses (judged at the session's end only: the audio was not silent) */
    if (!strcmp(in->verdict, "-") && !bad && in->accepted && in->rescued > 0 && !frames) bad = "phone-pcm";
    if (in->accepted && !in->connected) out->misses++;
    if (in->connected) out->misses = 0;
    if (bad) out->why = bad;
    else if (out->misses >= 2) out->why = "derived-no-connect";
    else return;
    snprintf(out->next, sizeof out->next, "stock");
}

static const char *mode_path(void)
{
    return setting("WAA_STREAM_MODE", "/data_persist/mx5-aa-dr/waa/stream-mode");
}
/* armed offer first asc, then the new advert path verdict, of the latest state ("-" when absent) */
static char g_words[7][16];
enum { W_ADVERT = 4, W_PATH = 5, W_VERDICT = 6 };
/* cached at offer start so the 1 s poll reads only the adapter state, not the mode file */
static int g_poll_aac;
static int mode_aac(void)
{
    char m[8];
    unsigned misses;
    return !mode_read(mode_path(), m, &misses) && !strcmp(m, "aac");
}
static void counters(long long v[NKEYS], long long *start_ms, long long *playing_ms, long long *gap_max,
                     long long *gap_at, long long *unit_ms, long long *wait_run)
{
    char buf[1024], path[256];
    static const char *const words[7] = {"armed", "offer", "first", "asc", "advert", "path", "verdict"};
    for (unsigned i = 0; i < 7; i++) strcpy(g_words[i], "-");
    memset(v, 0, NKEYS * sizeof *v);
    *start_ms = *playing_ms = *gap_max = *gap_at = *unit_ms = *wait_run = 0; /* an older adapter lacks the newer fields */
    snprintf(path, sizeof path, "%s/state", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    if (read_text(path, buf, sizeof buf) <= 0) return;
    for (unsigned i = 0; i < NKEYS; i++) field(buf, keys[i], &v[i]);
    field(buf, "start_ms", start_ms);
    field(buf, "playing_ms", playing_ms);
    field(buf, "gap_max", gap_max);
    field(buf, "gap_at", gap_at);
    field(buf, "unit_ms", unit_ms);
    field(buf, "wait_run", wait_run);
    for (unsigned i = 0; i < 7; i++)
        if (word(buf, words[i], g_words[i], sizeof g_words[i])) strcpy(g_words[i], "-");
}

/* A wireless offer starts (before the phone can connect), and once at the daemon's start: the adapter's counts
 * so far are not its session's (a wired session in the same start, an earlier offer, an earlier daemon) */
int stream_offer_start(void)
{
    long long s, p, g, u, w;
    counters(base, &s, &p, &g, &base_gap_at, &u, &w);
    if (s > base_start) base_start = s;
    g_poll_aac = mode_aac(); /* the poll's one read per second is off in a stock start */
    return g_poll_aac;
}

/* this session's input: the shim's decision, the mode file (1 when it is usable), the adapter's counts since the
 * offer (v: the counts as read) */
static int gather(struct stream_in *in_, long long v[NKEYS], int accepted, int connected)
{
    struct stream_in in;
    char shim[2048], path[256];
    memset(&in, 0, sizeof in);
    snprintf(in.xml, sizeof in.xml, "-");
    snprintf(in.mode, sizeof in.mode, "-");
    strcpy(in.advert, "-"); strcpy(in.path, "-"); strcpy(in.verdict, "-"); in.own_first_ms = -1;
    snprintf(path, sizeof path, "%s/state", setting("WAA_DIR", "/tmp/waa"));
    if (read_text(path, shim, sizeof shim) > 0) {
        word(shim, "xml", in.xml, sizeof in.xml);
        word(shim, "stream", in.mode, sizeof in.mode);
    }
    int have = !mode_read(mode_path(), in.file_mode, &in.misses);
    if (!have) snprintf(in.file_mode, sizeof in.file_mode, "-");
    counters(v, &in.start_ms, &in.playing_ms, &in.gap_max, &in.gap_at, &in.unit_ms, &in.wait_run);
    if (v[0] != base[0]) memset(base, 0, sizeof base); /* aap_service restarted: its counts restarted */
    long long *d[] = {0, &in.starts, &in.wrapped, &in.errors, &in.push_fail, &in.oversize, &in.no_config,
                      &in.bad_config, &in.pcm_media_players, &in.pcm_media_pushes, &in.aac_bytes,
                      &in.pcm_bytes, &in.audio_ms, &in.gap200, &in.gap1000, &in.adts, &in.push_wait,
                      &in.pcm_starts, &in.slot_moved, &in.reactivated, &in.defaulted, &in.unknown_media_pushes, &in.unplayed,
                      &in.own_units, &in.own_pcm, &in.own_err, &in.own_first_ms, &in.rescued, &in.switched, &in.verdict_ms};
    putword(in.armed, sizeof in.armed, g_words[0]);
    putword(in.offer, sizeof in.offer, g_words[1]);
    putword(in.first, sizeof in.first, g_words[2]);
    putword(in.asc, sizeof in.asc, g_words[3]);
    for (unsigned i = 1; i < NKEYS; i++) *d[i] = v[i] - base[i] > 0 ? v[i] - base[i] : 0;
    in.own_first_ms = v[K_OWN_FIRST] ? v[K_OWN_FIRST] : -1; /* a latency and a stamp, not per-session deltas */
    in.verdict_ms = v[K_VERDICT_MS];
    putword(in.advert, sizeof in.advert, g_words[W_ADVERT]);
    putword(in.path, sizeof in.path, g_words[W_PATH]);
    putword(in.verdict, sizeof in.verdict, g_words[W_VERDICT]);
    if (in.start_ms <= base_start) in.start_ms = 0, in.starts = 0; /* that start was judged already */
    in.playing = in.start_ms && in.playing_ms >= in.start_ms; /* PLAYING after this AAC start */
    in.accepted = accepted;
    in.connected = connected;
    in.now_ms = wpp_now_ms();
    *in_ = in;
    return have;
}

/* why this start's mode was lowered during the current session (stream_session_check), 0 none; a failed write is
 * tried no more in the session (its end judges again) */
static const char *g_lowered;
static char g_lowered_buf[16]; /* a verdict string read from the state file must outlive the call */
static int g_check_failed;

/* Write a verdict the adapter published at once, in the running session. Called by the 1 s poll (with the
 * transport as its label) and by the minute sample; one read of the adapter's state, no mode-file read. */
void stream_verdict_check(const char *session)
{
    if (g_lowered || !g_poll_aac)
        return;
    char path[256], buf[1024], why[16] = "-";
    long long ms = 0;
    snprintf(path, sizeof path, "%s/state", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    if (read_text(path, buf, sizeof buf) <= 0)
        return;
    if (word(buf, "verdict", why, sizeof why) || !strcmp(why, "-"))
        return;
    field(buf, "verdict_ms", &ms);
    if (mode_write(mode_path(), "stock", 0, why)) {
        note("stream_verdict why=%s at=%lld session=%s write=failed", why, ms, session);
        return;
    }
    snprintf(g_lowered_buf, sizeof g_lowered_buf, "%s", why);
    g_lowered = g_lowered_buf;
    note("stream_verdict why=%s at=%lld session=%s", why, ms, session);
}

/* The minute sample of an active wireless OR wired session (main.c): a broken AAC session writes stock at once,
 * so a session that ends with the CMU going down (ignition off: no finish) does not leave aac for the next start.
 * Only the broken rules; phone-pcm and the misses wait for the session's end, which sees the file at stock. */
void stream_session_check(const char *session)
{
    struct stream_in in;
    long long v[NKEYS];
    stream_verdict_check(session);
    if (g_lowered || g_check_failed || !gather(&in, v, 1, 1)) return;
    const char *bad = broken(&in);
    if (!bad) return;
    if (mode_write(mode_path(), "stock", 0, bad)) {
        g_check_failed = 1;
        note("stream_lowered why=%s session=%s write=failed", bad, session);
        return;
    }
    g_lowered = bad;
    note("stream_lowered why=%s session=%s", bad, session);
}

void stream_session_end(int accepted, int connected, const char *session)
{
    struct stream_in in;
    struct stream_out out;
    long long v[NKEYS];
    int have = gather(&in, v, accepted, connected);
    /* the adapter keeps the longest gap per player: it is this session's only if it ended after the last row's */
    if (in.gap_at <= base_gap_at) in.gap_at = in.gap_max = 0;
    else base_gap_at = in.gap_at;
    stream_decide(&in, &out);
    if (g_lowered) out.why = g_lowered; /* lowered during the session: the file already says it */
    g_lowered = 0;
    g_check_failed = 0;
    memcpy(base, v, sizeof base);
    if (in.start_ms) base_start = in.start_ms;
    int changed = have && (strcmp(out.next, in.file_mode) || out.misses != in.misses);
    int wrote = changed && !mode_write(mode_path(), out.next, out.misses, out.why);
    char at[24] = "-";
    if (in.gap_at) snprintf(at, sizeof at, "%lld", in.gap_at);
    note("stream mode=%s xml=%s media=%s aac_frames=%lld aac_err=%lld aac_starts=%lld playing=%d next=%s why=%s "
         "misses=%u aac_bytes=%lld pcm_bytes=%lld audio_ms=%lld gap200=%lld gap1000=%lld gap_max=%lld gap_at=%s "
         "push_wait=%lld wait_run=%lld%s",
         in.mode, in.xml, out.media, in.wrapped, in.errors + in.push_fail + in.oversize + in.no_config + in.bad_config,
         in.starts, (int)in.playing, have ? out.next : "-", out.why, out.misses, in.aac_bytes, in.pcm_bytes,
         in.audio_ms, in.gap200, in.gap1000, in.gap_max, at, in.push_wait, in.wait_run,
         changed && !wrote ? " write=failed" : "");
    /* the new state keys get their own key row: the stream row above is near the writer's 384-byte limit */
    if (strcmp(in.advert, "-") || strcmp(in.path, "-") || in.own_units || in.own_pcm || in.rescued || in.switched ||
        strcmp(in.verdict, "-"))
        note("stream-aac advert=%s path=%s own_units=%lld own_pcm=%lld own_first_ms=%lld rescued=%lld switch=%lld "
             "session=%s", in.advert, in.path, in.own_units, in.own_pcm, in.own_first_ms, in.rescued, in.switched,
             session);
    /* the slot repair's row: only when the adapter took part in an AAC offer or repaired the slot (the stream row
     * is near the daemon's 384-byte row limit) */
    if (strcmp(in.offer, "-") || in.slot_moved || in.reactivated)
        note("stream-repair media_player=%s slot_moved=%lld reactivated=%lld armed=%s offer=%s first=%s defaulted=%lld "
             "asc=%s unknown=%lld", out.player, in.slot_moved, in.reactivated, in.armed, in.offer, in.first, in.defaulted,
             in.asc, in.unknown_media_pushes);
}
