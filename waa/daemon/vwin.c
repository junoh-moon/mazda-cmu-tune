/* Video window (waa/aacfix/vwin.c, README.md "Video window"): one row per wireless session and the
 * automatic fallback for the NEXT CMU start. The preload decided the window of this start in aap_service's
 * constructor; nothing here changes the running start: only video-window (installer directory) is rewritten,
 * and never created (absent = stock). The table (vwin_decide), judged only when the preload patched this
 * start (state window=<n>), the file still asks for a window, the session reached CONNECTED and the number of
 * video frames is known (video.c video_session_count, from the record of the patched aap_service):
 *   - a video frame arrived -> the window stays; the short-session count clears;
 *   - no video frame although the stock player was played (the HMI gave AA the video focus; the phone's
 *     frames follow within a fraction of a second, car cmu-20261123-f7c4: PAUSED->PLAYING 0.27 s after the
 *     play) in a session CONNECTED for VWIN_JUDGE_MS or longer -> stock, why=vwin-no-video, whoever ended it;
 *   - no play in a long session: not judged (the owner on the stock screen; the car's v1.6.3 session had
 *     its first play 11.3 s after AA_CONNECTED, and a whole drive can have none);
 *   - no video frame although the stock player was played in a shorter CONNECTED session that the owner did not
 *     stop (a phone that drops the session at the video setup answer would look like this) counts a miss; two
 *     in one daemon life (one CMU start) -> stock, why=vwin-short-no-video. A short session without a play (a
 *     handshake retry, an early Wi-Fi drop, a session that ended before the stock side first played) or one the
 *     owner stopped (a garage move), a USB takeover or the daemon's or the service's own shutdown ended (vwin_excused)
 *     counts nothing; every session CONNECTED for VWIN_JUDGE_MS or longer clears
 *     the count, whatever it showed. The count is kept in memory only: a window that breaks video fails every
 *     session of a start, and ordinary short sessions days apart never add up (adv14b2 O1, hy4 F6).
 * "stock" is lifted only by the installer (INSTALL; TURN ON as for stream-mode).
 * Row: vwin state=<window=n|stock|mismatch|error|-> file=<n|stock|-> frames=<n|-> starts=<n|-> connected_ms=<n>
 *      next=<n|stock|-> why=<reason|-> misses=<n> [video_pid=<n>: a record of another aap_service, unjudged]
 *      [excused=<finish reason>] */
#define _GNU_SOURCE
#include "daemon.h"
#include "vwin.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void vwin_decide(const struct vwin_in *in, struct vwin_out *out)
{
    memset(out, 0, sizeof *out);
    snprintf(out->next, sizeof out->next, "%s", in->file);
    out->why = "-";
    out->misses = in->misses;
    int patched = !strncmp(in->state, "window=", 7), asks = in->file[0] >= '0' && in->file[0] <= '9';
    if (!patched || !asks || !in->connected) return;
    int long_session = in->connected_ms >= VWIN_JUDGE_MS;
    if (long_session || in->frames > 0) out->misses = 0;
    if (in->frames != 0 || in->starts <= 0) return; /* unknown, video seen, or never played: not the window's */
    if (long_session) out->why = "vwin-no-video";
    else if (in->excused) return;
    else if (++out->misses >= 2) out->why = "vwin-short-no-video";
    else return;
    snprintf(out->next, sizeof out->next, "stock");
}

static const char *mode_path(void)
{
    return setting("WAA_VIDEO_WINDOW", "/data_persist/mx5-aa-dr/waa/video-window");
}
/* video-window as the preload reads it (first line); a misses= line an earlier build wrote is ignored; -1 when
 * absent or unusable */
static int read_mode(char mode[8])
{
    char buf[80];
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
    return 0;
}
static int write_mode(const char *mode, const char *why)
{
    char tmp[256], text[96];
    if (snprintf(tmp, sizeof tmp, "%s.new", mode_path()) >= (int)sizeof tmp) return -1;
    int n = !strcmp(mode, "stock") ? snprintf(text, sizeof text, "stock\nwhy=%s\n", why) : snprintf(text, sizeof text, "%s\n", mode);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    int ok = write(fd, text, (size_t)n) == n && !fsync(fd);
    close(fd);
    if (!ok || rename(tmp, mode_path())) { unlink(tmp); return -1; }
    return 0;
}

static unsigned g_misses; /* short played sessions without a frame in this daemon life (vwin_decide) */

int vwin_excused(const char *reason)
{
    static const char *const excused[] = {
        "stop-marker", "sigterm",                                /* the owner's stop */
        "usb-aa-attach", "wired-session", "connect-mode-mtp",   /* a USB takeover (the shim's end names) */
        "quiesce", "control", "service-stop", "drain-stalled", "fifo-loss", "shim-restarted", /* the daemon's */
        "shim-identity-changed", "shim-state-unavailable", "bds-restarted", "low-memory", /* or the service's */
        "hold-overflow", "bca-owner-changed", "hmi-disconnect", "ap-lost"};                /* own shutdowns */
    for (unsigned i = 0; i < sizeof excused / sizeof *excused; i++)
        if (!strcmp(reason, excused[i])) return 1;
    return 0;
}

/* video: this session's video count (main.c finish, video.c), NULL unknown; reason: main.c's finish reason */
void vwin_session_end(int connected, long long connected_ms, const struct video_count *video, const char *reason)
{
    struct vwin_in in;
    struct vwin_out out;
    char buf[128], path[256], other[32] = "";
    long long pid = -1;
    memset(&in, 0, sizeof in);
    snprintf(in.state, sizeof in.state, "-");
    snprintf(path, sizeof path, "%s/vwin", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    if (read_text(path, buf, sizeof buf) > 0) {
        size_t k = strcspn(buf, " \n");
        if (k && k < sizeof in.state) memcpy(in.state, buf, k), in.state[k] = 0;
        const char *p = strstr(buf, " pid=");
        if (p) pid = strtoll(p + 5, NULL, 10);
    }
    int have = !read_mode(in.file);
    in.misses = g_misses;
    if (!have) snprintf(in.file, sizeof in.file, "-");
    in.connected = connected;
    in.connected_ms = connected ? connected_ms : 0;
    in.frames = in.starts = -1;
    if (video && video->pid && video->pid != pid) /* not the patched process's record */
        snprintf(other, sizeof other, " video_pid=%lld", video->pid);
    else if (video)
        in.frames = video->frames, in.starts = video->starts;
    in.excused = vwin_excused(reason);
    vwin_decide(&in, &out);
    g_misses = out.misses;
    int changed = have && strcmp(out.next, in.file);
    int wrote = changed && !write_mode(out.next, out.why);
    char seen[24] = "-", plays[24] = "-";
    if (in.frames >= 0) snprintf(seen, sizeof seen, "%lld", in.frames);
    if (in.starts >= 0) snprintf(plays, sizeof plays, "%lld", in.starts);
    note("vwin state=%s file=%s frames=%s starts=%s connected_ms=%lld next=%s why=%s misses=%u%s%s%s%s", in.state,
         in.file, seen, plays, in.connected_ms, have ? out.next : "-", out.why, out.misses, other,
         in.excused ? " excused=" : "", in.excused ? reason : "", changed && !wrote ? " write=failed" : "");
}
