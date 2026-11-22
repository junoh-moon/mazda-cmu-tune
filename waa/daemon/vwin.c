/* Video window (waa/aacfix/vwin.c, README.md "Video window"): one row per wireless session and the
 * automatic fallback for the NEXT CMU start. The preload decided the window of this start in aap_service's
 * constructor; nothing here changes the running start: only video-window (installer directory) is rewritten,
 * and never created (absent = stock). The table (vwin_decide), judged only when the preload patched this
 * start (state window=<n>), the file still asks for a window, the session reached CONNECTED and the number of
 * video frames is known:
 *   - a video frame arrived -> the window stays; the short-session count clears;
 *   - no video frame in a session CONNECTED for VWIN_JUDGE_MS or longer -> stock, why=vwin-no-video;
 *   - no video frame in a shorter CONNECTED session (a phone that drops the session at the video setup
 *     answer would look like this) counts a miss; two in a row -> stock, why=vwin-short-no-video.
 * "stock" is lifted only by the installer (INSTALL; TURN ON as for stream-mode).
 * Row: vwin state=<window=n|stock|mismatch|error|-> file=<n|stock|-> frames=<n|-> connected_ms=<n>
 *      next=<n|stock|-> why=<reason|-> misses=<n> */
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
    if (!patched || !asks || !in->connected || in->frames < 0) return;
    if (in->frames > 0) {
        out->misses = 0;
        return;
    }
    if (in->connected_ms >= VWIN_JUDGE_MS) out->why = "vwin-no-video";
    else if (++out->misses >= 2) out->why = "vwin-short-no-video";
    else return;
    snprintf(out->next, sizeof out->next, "stock");
}

static const char *mode_path(void)
{
    return setting("WAA_VIDEO_WINDOW", "/data_persist/mx5-aa-dr/waa/video-window");
}
/* video-window as the preload reads it (first line) plus our misses= line; -1 when absent or unusable */
static int read_mode(char mode[8], unsigned *misses)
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
    const char *m = strstr(buf + k, "\nmisses=");
    long v = m ? strtol(m + 8, 0, 10) : 0;
    *misses = v > 0 && v < 100 ? (unsigned)v : 0;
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

/* frames: video frames the stock player got in this session, -1 unknown (main.c: the LEAD HOOK) */
void vwin_session_end(int connected, long long connected_ms, long long frames)
{
    struct vwin_in in;
    struct vwin_out out;
    char buf[128], path[256];
    memset(&in, 0, sizeof in);
    snprintf(in.state, sizeof in.state, "-");
    snprintf(path, sizeof path, "%s/vwin", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    if (read_text(path, buf, sizeof buf) > 0) {
        size_t k = strcspn(buf, " \n");
        if (k && k < sizeof in.state) memcpy(in.state, buf, k), in.state[k] = 0;
    }
    int have = !read_mode(in.file, &in.misses);
    if (!have) snprintf(in.file, sizeof in.file, "-");
    in.connected = connected;
    in.connected_ms = connected ? connected_ms : 0;
    in.frames = frames;
    vwin_decide(&in, &out);
    int changed = have && (strcmp(out.next, in.file) || out.misses != in.misses);
    int wrote = changed && !write_mode(out.next, out.misses, out.why);
    char seen[24] = "-";
    if (in.frames >= 0) snprintf(seen, sizeof seen, "%lld", in.frames);
    note("vwin state=%s file=%s frames=%s connected_ms=%lld next=%s why=%s misses=%u%s", in.state, in.file, seen,
         in.connected_ms, have ? out.next : "-", out.why, out.misses, changed && !wrote ? " write=failed" : "");
}
