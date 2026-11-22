/* Test only (host): the daemon's video-window table and its file (waa/daemon/vwin.c), with the real storage
 * (note() rows into WAA_STATE/daemon.log, read_text, setting). Prints "ok ..." per case and "VWIN PASS".
 * Run by test_vwin.py in a temporary directory with WAA_STATE, WAA_AAC_DIR and WAA_VIDEO_WINDOW pointing
 * into it. */
#define _GNU_SOURCE
#include "daemon.h"
#include "vwin.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; return; } } while (0)

static struct vwin_in base(void)
{
    struct vwin_in in;
    memset(&in, 0, sizeof in);
    strcpy(in.state, "window=8");
    strcpy(in.file, "8");
    in.connected = 1;
    in.connected_ms = 60000;
    in.frames = 1800;
    in.starts = 1;
    return in;
}
static void r0(struct vwin_in *in) { (void)in; }
static void r1(struct vwin_in *in) { in->frames = 0; }
static void r2(struct vwin_in *in) { in->frames = 0; in->connected_ms = VWIN_JUDGE_MS; }
static void r3(struct vwin_in *in) { in->frames = 0; in->connected_ms = VWIN_JUDGE_MS - 1; }
static void r4(struct vwin_in *in) { in->frames = 0; in->connected_ms = 3000; in->misses = 1; }
static void r5(struct vwin_in *in) { in->misses = 1; }
static void r6(struct vwin_in *in) { in->frames = -1; }
static void r7(struct vwin_in *in) { in->frames = 0; in->connected = 0; in->connected_ms = 0; in->misses = 1; }
static void r8(struct vwin_in *in) { strcpy(in->state, "stock"); in->frames = 0; }
static void r9(struct vwin_in *in) { strcpy(in->state, "mismatch"); in->frames = 0; }
static void r10(struct vwin_in *in) { strcpy(in->state, "-"); in->frames = 0; }
static void r11(struct vwin_in *in) { strcpy(in->file, "stock"); in->frames = 0; }
static void r12(struct vwin_in *in) { strcpy(in->file, "-"); in->frames = 0; }
/* The car (cmu-20261123-f7c4, v1.6.3): the stock player is made and played only when the HMI gives AA the
 * video focus (VideoManager::ReceiveFocusChange -> aap_plat_vplayer_init/play), 11.3 s after AA_CONNECTED
 * there; a session on the stock screen has no play and no frame, and that is not the window's fault. */
static void r13(struct vwin_in *in) { in->frames = 0; in->starts = 0; }
static void r14(struct vwin_in *in) { in->frames = 0; in->starts = 0; in->misses = 1; }
static void r15(struct vwin_in *in) { in->frames = 0; in->starts = -1; }
/* a black screen the owner ends: still the window's failure */
static void r16(struct vwin_in *in) { in->frames = 0; in->excused = 1; }
/* short sessions the owner ends (a garage move, the engine off): no miss, the count stays */
static void r17(struct vwin_in *in) { in->frames = 0; in->connected_ms = 8000; in->excused = 1; in->misses = 1; }
static void r18(struct vwin_in *in) { in->frames = 0; in->starts = 0; in->connected_ms = 8000; in->excused = 1; }
/* a short session without a play (a handshake retry, an early Wi-Fi drop, a session that ended before the
 * stock side first played: 11.3 s after AA_CONNECTED on the car): the window was not tested */
static void r19(struct vwin_in *in) { in->frames = 0; in->starts = 0; in->connected_ms = 2500; }
static void r20(struct vwin_in *in) { in->frames = 0; in->starts = 0; in->connected_ms = 2500; in->misses = 1; }
static void r21(struct vwin_in *in) { in->frames = 0; in->starts = -1; in->connected_ms = 2500; in->misses = 1; }
/* every session of 15 s or more clears the count, whatever it showed */
static void r22(struct vwin_in *in) { in->frames = -1; in->starts = -1; in->misses = 1; }
static void r23(struct vwin_in *in) { in->frames = 0; in->starts = 0; in->excused = 1; in->misses = 1; }
/* frames unknown in a short session: nothing judged, the count stays */
static void r24(struct vwin_in *in) { in->frames = -1; in->starts = -1; in->connected_ms = 2500; in->misses = 1; }
/* a short session with frames clears it */
static void r25(struct vwin_in *in) { in->connected_ms = 2500; in->misses = 1; }
static void table(void)
{
    struct { const char *what; void (*set)(struct vwin_in *); const char *next, *why; unsigned misses; } rows[] = {
        {"video frames arrived: the window stays", r0, "8", "-", 0},
        {"no video in a long CONNECTED session: stock next", r1, "stock", "vwin-no-video", 0},
        {"no video, CONNECTED exactly the judging time: stock next", r2, "stock", "vwin-no-video", 0},
        {"no video, 1 ms short of the judging time: one miss", r3, "8", "-", 1},
        {"the second short session without video in a row: stock next", r4, "stock", "vwin-short-no-video", 2},
        {"video clears the misses", r5, "8", "-", 0},
        {"frames unknown (no counter): not judged", r6, "8", "-", 0},
        {"never CONNECTED: not the window's fault, nothing counted", r7, "8", "-", 1},
        {"the preload did not patch (stock): not judged", r8, "8", "-", 0},
        {"the preload refused (mismatch): not judged", r9, "8", "-", 0},
        {"no preload state (wireless off): not judged", r10, "8", "-", 0},
        {"the file already says stock: nothing lifts it", r11, "stock", "-", 0},
        {"no file: nothing to write", r12, "-", "-", 0},
        {"a long session the video never started in (stock screen): not judged", r13, "8", "-", 0},
        {"... and it clears an earlier miss", r14, "8", "-", 0},
        {"plays unknown: a long session is not judged", r15, "8", "-", 0},
        {"video started, no frame, an excused end (the owner stopped): stock next", r16, "stock", "vwin-no-video", 0},
        {"a short session the owner stopped: no miss", r17, "8", "-", 1},
        {"a short session without video the owner stopped: no miss", r18, "8", "-", 0},
        {"a short session the phone ended before any play: no miss", r19, "8", "-", 0},
        {"... nor after an earlier miss", r20, "8", "-", 1},
        {"a short session whose plays are unknown: no miss", r21, "8", "-", 1},
        {"a long session with unknown counts clears the count", r22, "8", "-", 0},
        {"a long session the owner stopped without a play clears the count", r23, "8", "-", 0},
        {"a short session with unknown counts: the count stays", r24, "8", "-", 1},
        {"a short session with frames clears the count", r25, "8", "-", 0},
    };
    for (unsigned i = 0; i < sizeof rows / sizeof *rows; i++) {
        struct vwin_in in = base();
        struct vwin_out out;
        rows[i].set(&in);
        vwin_decide(&in, &out);
        CHECK(!strcmp(out.next, rows[i].next) && !strcmp(out.why, rows[i].why) && out.misses == rows[i].misses,
              "%s: next=%s why=%s misses=%u", rows[i].what, out.next, out.why, out.misses);
    }
    printf("ok the fallback table: %u rows\n", (unsigned)(sizeof rows / sizeof *rows));
}

static void put(const char *path, const char *text)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.t", path);
    FILE *f = fopen(tmp, "w");
    fputs(text, f);
    fclose(f);
    chmod(tmp, 0600);
    rename(tmp, path);
}
static int has_row(const char *want)
{
    char path[512], buf[65536];
    snprintf(path, sizeof path, "%s/daemon.log", getenv("WAA_STATE"));
    return read_text(path, buf, sizeof buf) > 0 && strstr(buf, want);
}
/* the newest row contains want */
static int last_row(const char *want)
{
    char path[512], buf[65536];
    snprintf(path, sizeof path, "%s/daemon.log", getenv("WAA_STATE"));
    if (read_text(path, buf, sizeof buf) <= 1) return 0;
    buf[strlen(buf) - 1] = 0;
    const char *nl = strrchr(buf, '\n');
    return strstr(nl ? nl + 1 : buf, want) != NULL;
}
static const char *mode_text(void)
{
    static char buf[128];
    if (read_text(getenv("WAA_VIDEO_WINDOW"), buf, sizeof buf) < 0) strcpy(buf, "(absent)");
    return buf;
}

static void end(long long connected_ms, long long pid, long long frames, long long starts, int owner_stop)
{
    struct video_count v = {pid, frames, starts};
    vwin_session_end(1, connected_ms, frames < 0 ? NULL : &v, owner_stop ? "stop-marker" : "disconnected");
}
static void files(void)
{
    char state[512];
    snprintf(state, sizeof state, "%s/vwin", getenv("WAA_AAC_DIR"));
    const char *mode = getenv("WAA_VIDEO_WINDOW");
    put(state, "window=8 pid=7\n");
    put(mode, "8\n");
    end(600000, 7, 36000, 1, 0);
    CHECK(has_row("vwin state=window=8 file=8 frames=36000 starts=1 connected_ms=600000 next=8 why=- misses=0"),
          "good session row");
    CHECK(!strcmp(mode_text(), "8\n"), "mode changed: %s", mode_text());
    /* frames unknown (video.c: no count) -> the row only */
    end(600000, 7, -1, -1, 0);
    CHECK(has_row("vwin state=window=8 file=8 frames=- starts=- connected_ms=600000 next=8 why=- misses=0"),
          "unknown-frames row");
    CHECK(!strcmp(mode_text(), "8\n"), "mode changed without a frame count: %s", mode_text());
    /* the video record of another aap_service process than the patched one: not this start's, not judged */
    end(600000, 8, 0, 1, 0);
    CHECK(has_row("vwin state=window=8 file=8 frames=- starts=- connected_ms=600000 next=8 why=- misses=0 video_pid=8"),
          "foreign pid row");
    CHECK(!strcmp(mode_text(), "8\n"), "judged a foreign record: %s", mode_text());
    /* the count lives in memory for this start only: a short played session without a frame is a miss, the
     * file is not written */
    end(4000, 7, 0, 1, 0);
    CHECK(last_row("connected_ms=4000 next=8 why=- misses=1") && !strcmp(mode_text(), "8\n"), "miss: %s", mode_text());
    /* a session of 15 s or more clears it, whatever it showed (here: no play) */
    end(20000, 7, 0, 0, 0);
    CHECK(last_row("connected_ms=20000 next=8 why=- misses=0"), "long session kept the count");
    /* a short session without a play counts nothing */
    end(4000, 7, 0, 0, 0);
    CHECK(last_row("connected_ms=4000 next=8 why=- misses=0"), "short session without a play counted");
    end(4000, 7, 0, 1, 0);
    end(3000, 7, 0, 1, 0);
    CHECK(last_row("next=stock why=vwin-short-no-video misses=2"), "no short-session row");
    CHECK(!strcmp(mode_text(), "stock\nwhy=vwin-short-no-video\n"), "not lowered: %s", mode_text());
    /* the running start keeps its window: a later session still reports the patched state, the file stays */
    end(600000, 7, 0, 1, 0);
    CHECK(!strcmp(mode_text(), "stock\nwhy=vwin-short-no-video\n"), "lifted: %s", mode_text());
    put(mode, "8\n");
    end(20000, 7, 0, 0, 0);
    CHECK(!strcmp(mode_text(), "8\n"), "lowered with the video never started: %s", mode_text());
    end(20000, 7, 0, 2, 1);
    CHECK(!strcmp(mode_text(), "stock\nwhy=vwin-no-video\n"), "long session not lowered: %s", mode_text());
    /* a file with the misses= line of an earlier build: read as its window, the line is not this start's count */
    put(mode, "8\nmisses=1\n");
    end(4000, 7, 0, 1, 0);
    CHECK(last_row("vwin state=window=8 file=8 frames=0 starts=1 connected_ms=4000 next=8 why=- misses=1"),
          "leftover misses= counted");
    CHECK(!strcmp(mode_text(), "8\nmisses=1\n"), "rewritten for a miss: %s", mode_text());
    end(4000, 7, 0, 1, 0);
    CHECK(!strcmp(mode_text(), "stock\nwhy=vwin-short-no-video\n"), "not lowered: %s", mode_text());
    put(mode, "8\n");
    end(20000, 7, 0, 0, 0); /* clears the count for the rows below */
    /* never created */
    unlink(mode);
    end(20000, 7, 0, 1, 0);
    CHECK(access(mode, F_OK) && has_row("file=- frames=0 starts=1 connected_ms=20000 next=- why=-"),
          "the daemon created video-window");
    /* no preload state: not judged */
    unlink(state);
    put(mode, "8\n");
    end(20000, 0, 0, 1, 0);
    CHECK(!strcmp(mode_text(), "8\n") && has_row("vwin state=- file=8"), "judged without the preload: %s", mode_text());
    /* an unsafe file (group-writable) is not ours to rewrite */
    put(state, "window=8 pid=7\n");
    chmod(mode, 0620);
    end(20000, 7, 0, 1, 0);
    chmod(mode, 0600);
    CHECK(!strcmp(mode_text(), "8\n"), "rewrote an unsafe file: %s", mode_text());
    printf("ok the files: rows, the record's process, misses in memory, an old misses= line, lowering, never created, unsafe file untouched\n");
}

/* main.c finish reasons (README "Video window"): the ends that say nothing about the window are excused;
 * the phone's or the link's ends are judged */
static void reasons(void)
{
    static const char *const excused[] = {"stop-marker", "sigterm", "usb-aa-attach", "wired-session",
        "connect-mode-mtp", "quiesce", "control", "service-stop", "drain-stalled", "fifo-loss", "shim-restarted",
        "shim-identity-changed", "shim-state-unavailable", "bds-restarted", "low-memory", "hold-overflow",
        "bca-owner-changed", "hmi-disconnect", "ap-lost"};
    static const char *const judged[] = {"disconnected", "session-stopped", "start-timeout", "start-error",
        "pty-drop", "link-closed", "phone-status", "phone-silent", "wpp-error", "probe"};
    for (unsigned i = 0; i < sizeof excused / sizeof *excused; i++)
        CHECK(vwin_excused(excused[i]), "%s judged", excused[i]);
    for (unsigned i = 0; i < sizeof judged / sizeof *judged; i++)
        CHECK(!vwin_excused(judged[i]), "%s excused", judged[i]);
    /* two short played sessions without a frame that a USB attach ended: the window stays (adv14b2 codex V2) */
    put(getenv("WAA_VIDEO_WINDOW"), "8\n");
    struct video_count v = {7, 0, 1};
    vwin_session_end(1, 4000, &v, "usb-aa-attach");
    vwin_session_end(1, 4000, &v, "wired-session");
    CHECK(last_row("next=8 why=- misses=0 excused=wired-session") && !strcmp(mode_text(), "8\n"),
          "a USB takeover counted: %s", mode_text());
    printf("ok the finish reasons: %u excused, %u judged; a USB takeover counts nothing\n",
           (unsigned)(sizeof excused / sizeof *excused), (unsigned)(sizeof judged / sizeof *judged));
}

/* The preload's real records through video.c (test_vwin.py writes rec-begin and rec-end into WAA_AAC_DIR):
 * the record at CONNECTED, then the one at the end of a 20 s session the phone ended */
static void real_record(void)
{
    char dir[512], from[600], to[600];
    snprintf(dir, sizeof dir, "%s", getenv("WAA_AAC_DIR"));
    snprintf(to, sizeof to, "%s/video", dir);
    snprintf(from, sizeof from, "%s/rec-begin", dir);
    if (access(from, F_OK)) return;
    rename(from, to);
    video_session_begin();
    snprintf(from, sizeof from, "%s/rec-end", dir);
    rename(from, to);
    struct video_count v;
    int known = !video_session_count(&v);
    put(getenv("WAA_VIDEO_WINDOW"), "8\n");
    vwin_session_end(1, 20000, known ? &v : NULL, "disconnected");
    CHECK(last_row("frames=0 starts=1 connected_ms=20000 next=stock why=vwin-no-video"), "played, no frame: not lowered");
    CHECK(!strcmp(mode_text(), "stock\nwhy=vwin-no-video\n"), "file: %s", mode_text());
    printf("ok a real play-only record of the preload: a 20 s session with a play and no frame lowers the window\n");
}

int main(void)
{
    struct record r;
    memset(&r, 0, sizeof r);
    if (storage_open(&r)) { printf("FAIL storage_open\n"); return 1; }
    table();
    files();
    reasons();
    real_record();
    if (fails) return 1;
    printf("VWIN PASS\n");
    return 0;
}
