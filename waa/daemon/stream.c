/* Stream mode (waa/shim/CONTROL.md "Stream mode", waa/aacfix/README.md): one row per wireless
 * session and the automatic fallback for the NEXT CMU start.
 *
 * The receiver parses its attribute file once per jciAAPA lifetime, so the mode of a start is what the
 * shim decided at aap_create_session (its state: xml=, stream=). This file never changes the running
 * start: it only rewrites stream-mode (installer directory) for the next one, and never creates it
 * (absent = stock: TURN OFF, REMOVE). The table (stream_decide):
 *   - AAC seen broken in an aac start (the adapter counted an error on the AAC player's bus, a failed
 *     or oversize push, a missing or invalid codec configuration, or no PLAYING within 5 s of the
 *     first audio, wrapped or ADTS, after the phone's latest AAC Start) -> stock, why=aac-<what>. Lifted only by a new
 *     INSTALL (the installer writes aac again); TURN OFF and TURN ON keep the file.
 *   - A derived start whose session was accepted (TCP) but never reached CONNECTED counts a miss; two
 *     misses in a row without a CONNECTED derived session in between -> stock, why=derived-no-connect.
 *     A CONNECTED derived session clears the count.
 *   - The phone sent its media as PCM in an aac start (the PCM media sink the receiver keeps cannot play
 *     there: the stock player activates the AAC player only): PCM media pushes and no AAC frames
 *     -> stock, why=phone-pcm.
 * The media rules use only the counts since this offer started (stream_offer_start) and only for a session
 * the phone reached (TCP accepted).
 * Row: stream mode=<aac|stock|-> xml=<derived|stock|-> media=<aac|pcm|none> aac_frames=<n> aac_err=<n>
 *      aac_starts=<n> playing=<0|1> next=<aac|stock|-> why=<reason|-> misses=<n>
 *      aac_bytes=<n> pcm_bytes=<n> audio_ms=<n> gap200=<n> gap1000=<n> gap_max=<ms> gap_at=<ms|->
 *      push_wait=<n> wait_run=<n> defaulted=<n> config_len=<n> first_len=<n> first_bytes=<hex|->
 * The last thirteen are evidence for the owner (waa/daemon/README.md "Stream mode"), never a fallback. */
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
                                   "pcm_bytes", "audio_ms", "gap200", "gap1000", "adts", "push_wait", "defaulted"};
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
    int derived = !strcmp(in->xml, "derived") && !strcmp(in->mode, "aac");
    if (!derived || strcmp(in->file_mode, "aac")) return; /* stock starts and a lowered file: nothing */
    /* media evidence counts only for a session the phone reached (TCP accepted): the counts start at the
     * offer (stream_offer_start), before the phone can send */
    const char *bad = !in->accepted ? 0 : in->errors ? "aac-error" : in->push_fail ? "aac-push-fail" : in->oversize ? "aac-oversize"
                    : in->bad_config ? "aac-bad-config" : in->no_config ? "aac-no-config"
                    /* PLAYING is owed only once audio of the latest Start arrived: a Start alone (a paused
                     * phone, also after earlier music of the session) plays nothing */
                    : in->starts && in->unit_ms >= in->start_ms && in->unit_ms && !in->playing
                      && in->now_ms - in->unit_ms >= 5000 ? "aac-not-playing"
                    /* the receiver keeps a PCM media sink beside the AAC one, but the stock player has one slot per
                     * stream id and the audio manager's activation reaches the AAC player only: media the phone
                     * sends as PCM in an aac start is never played */
                    : in->pcm_media_pushes && !frames ? "phone-pcm" : 0;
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
static void counters(long long v[NKEYS], long long *start_ms, long long *playing_ms, long long *gap_max,
                     long long *gap_at, long long *unit_ms, long long *wait_run)
{
    char buf[640], path[256];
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

void stream_session_end(int accepted, int connected)
{
    struct stream_in in;
    struct stream_out out;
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
    long long v[NKEYS];
    counters(v, &in.start_ms, &in.playing_ms, &in.gap_max, &in.gap_at, &in.unit_ms, &in.wait_run);
    if (v[0] != base[0]) memset(base, 0, sizeof base); /* aap_service restarted: its counts restarted */
    long long *d[] = {0, &in.starts, &in.wrapped, &in.errors, &in.push_fail, &in.oversize, &in.no_config,
                      &in.bad_config, &in.pcm_media_players, &in.pcm_media_pushes, &in.aac_bytes,
                      &in.pcm_bytes, &in.audio_ms, &in.gap200, &in.gap1000, &in.adts, &in.push_wait,
                      &in.defaulted};
    for (unsigned i = 1; i < NKEYS; i++) *d[i] = v[i] - base[i] > 0 ? v[i] - base[i] : 0;
    if (in.start_ms <= base_start) in.start_ms = 0, in.starts = 0; /* that start was judged already */
    in.playing = in.start_ms && in.playing_ms >= in.start_ms; /* PLAYING after this AAC start */
    /* the adapter keeps the longest gap per player: it is this session's only if it ended after the last row's */
    if (in.gap_at <= base_gap_at) in.gap_at = in.gap_max = 0;
    else base_gap_at = in.gap_at;
    in.accepted = accepted;
    in.connected = connected;
    in.now_ms = wpp_now_ms();
    stream_decide(&in, &out);
    memcpy(base, v, sizeof base);
    if (in.start_ms) base_start = in.start_ms;
    int changed = have && (strcmp(out.next, in.file_mode) || out.misses != in.misses);
    int wrote = changed && !write_mode(out.next, out.misses, out.why);
    /* the latest Start's first buffer and the last configuration's size: only for a Start of this session */
    char first[8] = "-", aac[640], path2[256];
    long long config_len = 0, first_len = 0;
    snprintf(path2, sizeof path2, "%s/state", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    if (in.start_ms && read_text(path2, aac, sizeof aac) > 0) {
        field(aac, "config_len", &config_len);
        field(aac, "first_len", &first_len);
        if (first_len) word(aac, "first_bytes", first, sizeof first);
    }
    char at[24] = "-";
    if (in.gap_at) snprintf(at, sizeof at, "%lld", in.gap_at);
    note("stream mode=%s xml=%s media=%s aac_frames=%lld aac_err=%lld aac_starts=%lld playing=%d next=%s why=%s "
         "misses=%u aac_bytes=%lld pcm_bytes=%lld audio_ms=%lld gap200=%lld gap1000=%lld gap_max=%lld gap_at=%s "
         "push_wait=%lld wait_run=%lld defaulted=%lld config_len=%lld first_len=%lld first_bytes=%s%s",
         in.mode, in.xml, out.media, in.wrapped, in.errors + in.push_fail + in.oversize + in.no_config + in.bad_config,
         in.starts, (int)in.playing, have ? out.next : "-", out.why, out.misses, in.aac_bytes, in.pcm_bytes,
         in.audio_ms, in.gap200, in.gap1000, in.gap_max, at, in.push_wait, in.wait_run, in.defaulted, config_len,
         first_len, first, changed && !wrote ? " write=failed" : "");
}
