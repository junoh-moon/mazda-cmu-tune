/* Stream mode (waa/shim/CONTROL.md "Stream mode", waa/aacfix/README.md): one row per wireless
 * session and the automatic fallback for the NEXT CMU start.
 *
 * The receiver parses its attribute file once per jciAAPA lifetime, so the mode of a start is what the
 * shim decided at aap_create_session (its state: xml=, stream=). This file never changes the running
 * start: it only rewrites stream-mode (installer directory) for the next one, and never creates it
 * (absent = stock: TURN OFF, REMOVE). The table (stream_decide):
 *   - AAC seen broken in an aac start (the adapter counted an error on the AAC player's bus, an oversize push,
 *     a codec configuration that is not AAC-LC (HE-AAC: bad_config, its units passed raw as no_config; a missing
 *     one is framed with the advertised default), no PLAYING within 5 s of the first audio, wrapped or ADTS,
 *     after the phone's latest AAC Start or an earlier one (unplayed), or 500 refusals (-2) in a row by the
 *     stock push after PLAYING: aac-push-wait) -> stock, why=aac-<what>. push_fail (any other answer) is no
 *     rule: the pinned stock push returns only 0 or -2. Nothing lifts it: no installer path writes aac
 *     (INSTALL writes stock, common.sh WAA_STREAM_DEFAULT; TURN OFF, TURN ON and a rebaseline keep the file).
 * The aac mode is dormant in this release: nothing in the tree writes it. It is enabled by a stream-mode file whose
 * first line is aac (aa-dr/packaging/common.sh waa_stream_prepare keeps a valid mode at TURN ON and a rebaseline and
 * derives the attribute files only then; INSTALL resets it to stock).
 *   - A derived start whose session was accepted (TCP) but never reached CONNECTED counts a miss; two
 *     misses in a row without a CONNECTED derived session in between -> stock, why=derived-no-connect.
 *     A CONNECTED derived session clears the count.
 *   - The phone sent its media as PCM in an aac start: PCM media pushes and no AAC frames -> stock,
 *     why=phone-pcm. The AAC adapter's slot repair makes that PCM audible (waa/aacfix/README.md "Slot repair"),
 *     but the phone did not take the AAC sink although it was offered (first, when the receiver is the pinned
 *     build), so the next start offers what the phone uses.
 *   - The adapter kept the stock file although the shim handed on the derived one (offer=stock: the slot repair
 *     was not armed in aap_service): a stock start; why=slot-unarmed on the row, the file is not changed.
   - Media pushes in an aac start only to a media player whose construction the adapter did not see (its AAC passed
 *     raw, no other count moved: unknown_media_pushes) -> stock, why=aac-unknown-player.
 * The aac-* rules are also judged during an active session, at each minute sample (stream_session_check): the
 * first that holds writes stock at once with a stream_lowered row, so a session that ends with the CMU going down
 * (ignition off, no finish) cannot leave aac; the session's end then sees the file at stock and keeps it, its row
 * naming the reason. phone-pcm and the misses are judged at the session's end only.
 * The media rules use only the counts since this offer started (stream_offer_start) and only for a session
 * the phone reached (TCP accepted).
 * Row: stream mode=<aac|stock|-> xml=<derived|stock|-> media=<aac|pcm|none> aac_frames=<n> aac_err=<n>
 *      aac_starts=<n> playing=<0|1> next=<aac|stock|-> why=<reason|-> misses=<n>
 *      aac_bytes=<n> pcm_bytes=<n> audio_ms=<n> gap200=<n> gap1000=<n> gap_max=<ms> gap_at=<ms|->
 *      push_wait=<n> wait_run=<n>
 * then, when the adapter took part in an AAC offer (offer=aac|stock) or repaired the slot, a second row:
 *      stream-repair media_player=<aac|pcm|both|none> slot_moved=<n> reactivated=<n> armed=<0|1|->
 *      offer=<aac|stock|-> first=<aac|pcm|-> defaulted=<n> asc=<hex|-> unknown=<n>
 * (defaulted: AAC Starts framed with the advertised default because the phone sent no configuration; asc: the
 * phone's last valid AudioSpecificConfig)
 * aac_bytes..wait_run are evidence for the owner (waa/daemon/README.md "Stream mode"), never a fallback;
 * media_player (which media player the phone's Starts reached), slot_moved and reactivated (the adapter's slot
 * repairs) likewise; armed, offer and first are the adapter's state of this aap_service process ("-": an older
 * adapter, or the derived file never opened). The phone's setup codec is not visible to the adapter: the
 * receiver logs it (OEM log, ADSINK_CB "Setup callback for StreamType=AAP_AUDIO_STREAM_MEDIA. CodecType=<n>"). */
#define _GNU_SOURCE
#include "daemon.h"
#include "stream.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const keys[] = {"pid", "starts", "wrapped", "errors", "push_fail", "oversize", "no_config",
                                   "bad_config", "pcm_media_players", "pcm_media_pushes", "aac_bytes",
                                   "pcm_bytes", "audio_ms", "gap200", "gap1000", "adts", "push_wait", "pcm_starts",
                                   "slot_moved", "reactivated", "defaulted", "unknown_media_pushes", "unplayed"};
enum { NKEYS = sizeof keys / sizeof *keys };
static long long base[NKEYS];   /* the adapter's counters at the end of the previous session */
static long long base_start; /* start_ms already judged */
static long long base_gap_at; /* the longest gap already reported (its stamp) */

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
    long long frames = in->wrapped + in->adts, known = frames + in->no_config + in->oversize + in->pcm_media_pushes;
    return in->errors ? "aac-error" : in->oversize ? "aac-oversize"
         : in->bad_config ? "aac-bad-config" : in->no_config ? "aac-no-config"
         /* PLAYING is owed only once audio of the latest Start arrived: a Start alone (a paused
          * phone, also after earlier music of the session) plays nothing; an earlier Start whose audio never
          * played within 5 s is kept by the adapter (unplayed) when a later Start replaced it */
         : in->unplayed || (in->starts && in->unit_ms >= in->start_ms && in->unit_ms && !in->playing
           && in->now_ms - in->unit_ms >= 5000) ? "aac-not-playing"
         /* after PLAYING the stock push refused 500 units in a row (-2, its only refusal; about 10 s of AAC-LC
          * 48 kHz units): the phone sends, nothing plays. Before PLAYING a run is the ordinary wait for the
          * activation. push_fail (any other answer) never counts on this firmware: no rule */
         : in->playing && in->wait_run >= 500 ? "aac-push-wait"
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
    out->media = frames > 0 ? "aac" : in->pcm_media_pushes > 0 ? "pcm" : in->starts > 0 ? "aac"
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
    const char *bad = broken(in);
    /* the phone used the PCM sink the receiver keeps beside the AAC one: audible with the slot repair, but nothing
     * to gain from offering AAC to this phone (judged at the session's end only: not broken) */
    if (!bad && in->accepted && in->pcm_media_pushes && !frames) bad = "phone-pcm";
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
/* stream-mode as the shim reads it (first line) plus our misses= line; -1 when absent or unusable */
static int read_mode(char mode[8], unsigned *misses)
{
    char buf[128];
    struct stat st;
    int fd = open(mode_path(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 022)
                ? read(fd, buf, sizeof buf - 1) : -1;
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    size_t k = strcspn(buf, "\n");
    if (k == 0 || k >= 8) return -1;
    memcpy(mode, buf, k);
    mode[k] = 0;
    long long m = 0;
    *misses = !field(buf + k, "misses", &m) && m > 0 && m < 100 ? (unsigned)m : 0;
    return 0;
}
static int write_mode(const char *mode, unsigned misses, const char *why)
{
    char tmp[256], text[96];
    if (snprintf(tmp, sizeof tmp, "%s.new", mode_path()) >= (int)sizeof tmp) return -1;
    int n = !strcmp(mode, "stock") ? snprintf(text, sizeof text, "stock\nwhy=%s\n", why)
          : misses ? snprintf(text, sizeof text, "%s\nmisses=%u\n", mode, misses) : snprintf(text, sizeof text, "%s\n", mode);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int ok = write(fd, text, (size_t)n) == n && !fsync(fd);
    close(fd);
    if (!ok || rename(tmp, mode_path())) { unlink(tmp); return -1; }
    return 0;
}
static char g_words[4][12]; /* armed offer first asc of the latest state ("-" when absent) */
static void counters(long long v[NKEYS], long long *start_ms, long long *playing_ms, long long *gap_max,
                     long long *gap_at, long long *unit_ms, long long *wait_run)
{
    char buf[1024], path[256];
    static const char *const words[4] = {"armed", "offer", "first", "asc"};
    for (unsigned i = 0; i < 4; i++) strcpy(g_words[i], "-");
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
    for (unsigned i = 0; i < 4; i++)
        if (word(buf, words[i], g_words[i], sizeof g_words[i])) strcpy(g_words[i], "-");
}

void stream_init(void)
{
    long long s, p, g, u, w;
    counters(base, &s, &p, &g, &base_gap_at, &u, &w);
    base_start = s;
}

/* A wireless offer starts (before the phone can connect): the adapter's counts so far are not its session's
 * (a wired session in the same start, an earlier offer) */
void stream_offer_start(void)
{
    long long s, p, g, u, w;
    counters(base, &s, &p, &g, &base_gap_at, &u, &w);
    if (s > base_start) base_start = s;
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
    snprintf(path, sizeof path, "%s/state", setting("WAA_DIR", "/tmp/waa"));
    if (read_text(path, shim, sizeof shim) > 0) {
        word(shim, "xml", in.xml, sizeof in.xml);
        word(shim, "stream", in.mode, sizeof in.mode);
    }
    int have = !read_mode(in.file_mode, &in.misses);
    if (!have) snprintf(in.file_mode, sizeof in.file_mode, "-");
    counters(v, &in.start_ms, &in.playing_ms, &in.gap_max, &in.gap_at, &in.unit_ms, &in.wait_run);
    if (v[0] != base[0]) memset(base, 0, sizeof base); /* aap_service restarted: its counts restarted */
    long long *d[] = {0, &in.starts, &in.wrapped, &in.errors, &in.push_fail, &in.oversize, &in.no_config,
                      &in.bad_config, &in.pcm_media_players, &in.pcm_media_pushes, &in.aac_bytes,
                      &in.pcm_bytes, &in.audio_ms, &in.gap200, &in.gap1000, &in.adts, &in.push_wait,
                      &in.pcm_starts, &in.slot_moved, &in.reactivated, &in.defaulted, &in.unknown_media_pushes, &in.unplayed};
    snprintf(in.armed, sizeof in.armed, "%s", g_words[0]);
    snprintf(in.offer, sizeof in.offer, "%s", g_words[1]);
    snprintf(in.first, sizeof in.first, "%s", g_words[2]);
    snprintf(in.asc, sizeof in.asc, "%s", g_words[3]);
    for (unsigned i = 1; i < NKEYS; i++) *d[i] = v[i] - base[i] > 0 ? v[i] - base[i] : 0;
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
static int g_check_failed;

/* The minute sample of an active wireless session (main.c): a broken AAC session writes stock at once, so a session
 * that ends with the CMU going down (ignition off: no finish) does not leave aac for the next start (Fable F1).
 * Only the broken rules; phone-pcm (audible with the slot repair) and the misses wait for the session's end, which
 * sees the file at stock and leaves it. */
void stream_session_check(void)
{
    struct stream_in in;
    long long v[NKEYS];
    if (g_lowered || g_check_failed || !gather(&in, v, 1, 1)) return;
    const char *bad = broken(&in);
    if (!bad) return;
    if (write_mode("stock", 0, bad)) {
        g_check_failed = 1;
        note("stream_lowered why=%s write=failed", bad);
        return;
    }
    g_lowered = bad;
    note("stream_lowered why=%s", bad);
}

void stream_session_end(int accepted, int connected)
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
    int wrote = changed && !write_mode(out.next, out.misses, out.why);
    char at[24] = "-";
    if (in.gap_at) snprintf(at, sizeof at, "%lld", in.gap_at);
    note("stream mode=%s xml=%s media=%s aac_frames=%lld aac_err=%lld aac_starts=%lld playing=%d next=%s why=%s "
         "misses=%u aac_bytes=%lld pcm_bytes=%lld audio_ms=%lld gap200=%lld gap1000=%lld gap_max=%lld gap_at=%s "
         "push_wait=%lld wait_run=%lld%s",
         in.mode, in.xml, out.media, in.wrapped, in.errors + in.push_fail + in.oversize + in.no_config + in.bad_config,
         in.starts, (int)in.playing, have ? out.next : "-", out.why, out.misses, in.aac_bytes, in.pcm_bytes,
         in.audio_ms, in.gap200, in.gap1000, in.gap_max, at, in.push_wait, in.wait_run,
         changed && !wrote ? " write=failed" : "");
    /* the slot repair's row: only when the adapter took part in an AAC offer or repaired the slot (the stream row
     * is near the daemon's 384-byte row limit) */
    if (strcmp(in.offer, "-") || in.slot_moved || in.reactivated)
        note("stream-repair media_player=%s slot_moved=%lld reactivated=%lld armed=%s offer=%s first=%s defaulted=%lld "
             "asc=%s unknown=%lld", out.player, in.slot_moved, in.reactivated, in.armed, in.offer, in.first, in.defaulted,
             in.asc, in.unknown_media_pushes);
}
