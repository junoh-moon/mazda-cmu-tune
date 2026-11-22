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
static const char *mode_text(void)
{
    static char buf[128];
    if (read_text(getenv("WAA_VIDEO_WINDOW"), buf, sizeof buf) < 0) strcpy(buf, "(absent)");
    return buf;
}

static void files(void)
{
    char state[512];
    snprintf(state, sizeof state, "%s/vwin", getenv("WAA_AAC_DIR"));
    const char *mode = getenv("WAA_VIDEO_WINDOW");
    put(state, "window=8 pid=7\n");
    put(mode, "8\n");
    vwin_session_end(1, 600000, 36000);
    CHECK(has_row("vwin state=window=8 file=8 frames=36000 connected_ms=600000 next=8 why=- misses=0"), "good session row");
    CHECK(!strcmp(mode_text(), "8\n"), "mode changed: %s", mode_text());
    /* today's caller: frames unknown -> the row only */
    vwin_session_end(1, 600000, -1);
    CHECK(has_row("vwin state=window=8 file=8 frames=- connected_ms=600000 next=8 why=- misses=0"), "unknown-frames row");
    CHECK(!strcmp(mode_text(), "8\n"), "mode changed without a frame count: %s", mode_text());
    /* a short session without video: the miss is kept in the file, the preload still reads 8 */
    vwin_session_end(1, 4000, 0);
    CHECK(!strcmp(mode_text(), "8\nmisses=1\n"), "miss not kept: %s", mode_text());
    vwin_session_end(1, 4000, 0);
    CHECK(has_row("next=stock why=vwin-short-no-video misses=2"), "no short-session row");
    CHECK(!strcmp(mode_text(), "stock\nwhy=vwin-short-no-video\n"), "not lowered: %s", mode_text());
    /* the running start keeps its window: a later session still reports the patched state, the file stays */
    vwin_session_end(1, 600000, 0);
    CHECK(!strcmp(mode_text(), "stock\nwhy=vwin-short-no-video\n"), "lifted: %s", mode_text());
    put(mode, "8\n");
    vwin_session_end(1, 20000, 0);
    CHECK(!strcmp(mode_text(), "stock\nwhy=vwin-no-video\n"), "long session not lowered: %s", mode_text());
    /* never created */
    unlink(mode);
    vwin_session_end(1, 20000, 0);
    CHECK(access(mode, F_OK) && has_row("file=- frames=0 connected_ms=20000 next=- why=-"), "the daemon created video-window");
    /* no preload state: not judged */
    unlink(state);
    put(mode, "8\n");
    vwin_session_end(1, 20000, 0);
    CHECK(!strcmp(mode_text(), "8\n") && has_row("vwin state=- file=8"), "judged without the preload: %s", mode_text());
    /* an unsafe file (group-writable) is not ours to rewrite */
    put(state, "window=8 pid=7\n");
    chmod(mode, 0620);
    vwin_session_end(1, 20000, 0);
    chmod(mode, 0600);
    CHECK(!strcmp(mode_text(), "8\n"), "rewrote an unsafe file: %s", mode_text());
    printf("ok the files: rows, misses, lowering, never created, unsafe file untouched\n");
}

int main(void)
{
    struct record r;
    memset(&r, 0, sizeof r);
    if (storage_open(&r)) { printf("FAIL storage_open\n"); return 1; }
    table();
    files();
    if (fails) return 1;
    printf("VWIN PASS\n");
    return 0;
}
