/* Test only (host): the daemon's stream-mode table and its files (waa/daemon/stream.c), with the real
 * storage (note() rows into WAA_STATE/daemon.log, read_text, setting). Prints "ok ..." per case and
 * "STREAM PASS". Run by test_stream.py in a temporary directory with WAA_STATE, WAA_DIR,
 * WAA_AAC_DIR and WAA_STREAM_MODE pointing into it. */
#define _GNU_SOURCE
#include "daemon.h"
#include "stream.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; return; } } while (0)

static struct stream_in base(void)
{
    struct stream_in in;
    memset(&in, 0, sizeof in);
    strcpy(in.xml, "derived");
    strcpy(in.mode, "aac");
    strcpy(in.file_mode, "aac");
    in.accepted = in.connected = 1;
    in.now_ms = 100000;
    return in;
}

static void r0(struct stream_in *in) { in->starts = 1; in->wrapped = 500; in->start_ms = 1000; in->playing_ms = 1500; in->playing = 1; }
static void r1(struct stream_in *in) { in->pcm_media_players = 1; }
static void r2(struct stream_in *in) { (void)in; }
static void r3(struct stream_in *in) { in->starts = 1; in->wrapped = 9; in->errors = 1; in->start_ms = 1000; in->playing = 1; }
static void r4(struct stream_in *in) { in->starts = 1; in->wrapped = 9; in->push_fail = 2; in->start_ms = 1000; in->playing = 1; }
static void r5(struct stream_in *in) { in->starts = 1; in->wrapped = 9; in->oversize = 1; in->start_ms = 1000; in->playing = 1; }
static void r6(struct stream_in *in) { in->starts = 1; in->no_config = 40; in->start_ms = 1000; }
static void r7(struct stream_in *in) { in->starts = 1; in->bad_config = 1; in->no_config = 3; in->start_ms = 1000; }
static void r8(struct stream_in *in) { in->starts = 1; in->wrapped = 200; in->start_ms = 94000; }
static void r9(struct stream_in *in) { in->starts = 1; in->wrapped = 200; in->start_ms = 95100; }
static void r10(struct stream_in *in) { in->accepted = 1; in->connected = 1; }
static void r11(struct stream_in *in) { in->connected = 0; }
static void r12(struct stream_in *in) { in->connected = 0; in->misses = 1; }
static void r13(struct stream_in *in) { in->misses = 1; }
static void r14(struct stream_in *in) { in->accepted = 0; in->connected = 0; in->misses = 1; }
static void r15(struct stream_in *in) { strcpy(in->xml, "stock"); strcpy(in->mode, "stock"); in->connected = 0; in->misses = 1; in->errors = 3; }
static void r16(struct stream_in *in) { strcpy(in->file_mode, "stock"); in->errors = 0; }
static void r17(struct stream_in *in) { in->starts = 1; in->start_ms = 1000; }
static void r18(struct stream_in *in) { in->pcm_media_players = 1; in->pcm_media_pushes = 300; }
static void table(void)
{
    struct { const char *what; void (*set)(struct stream_in *); const char *next, *why, *media; unsigned misses; } rows[] = {
        {"AAC played: the mode stays", r0, "aac", "-", "aac", 0},
        {"a PCM media player exists but carried nothing: the mode stays", r1, "aac", "-", "pcm", 0},
        {"the phone sent its media as PCM: in an aac start that sink cannot play, so stock next", r18, "stock", "phone-pcm", "pcm", 0},
        {"no media at all", r2, "aac", "-", "none", 0},
        {"an error on the AAC player's bus", r3, "stock", "aac-error", "aac", 0},
        {"a failed push", r4, "stock", "aac-push-fail", "aac", 0},
        {"a unit too large for ADTS", r5, "stock", "aac-oversize", "aac", 0},
        {"no codec configuration", r6, "stock", "aac-no-config", "aac", 0},
        {"an invalid codec configuration", r7, "stock", "aac-bad-config", "aac", 0},
        {"no PLAYING 5 s after the phone started AAC", r8, "stock", "aac-not-playing", "aac", 0},
        {"no PLAYING yet, 4.9 s after the start: not judged", r9, "aac", "-", "aac", 0},
        {"started but the phone sent no audio (paused): no PLAYING is owed", r17, "aac", "-", "aac", 0},
        {"no AAC start at all (the owner played no music): nothing to judge", r10, "aac", "-", "none", 0},
        {"accepted, never CONNECTED: one miss", r11, "aac", "-", "none", 1},
        {"the second miss in a row: stock", r12, "stock", "derived-no-connect", "none", 2},
        {"CONNECTED clears the misses", r13, "aac", "-", "none", 0},
        {"not accepted (no phone): no miss", r14, "aac", "-", "none", 1},
        {"a stock start (shim xml=stock): never judged", r15, "aac", "-", "none", 1},
        {"the file already says stock: nothing lifts it", r16, "stock", "-", "none", 0},
    };
    for (unsigned i = 0; i < sizeof rows / sizeof *rows; i++) {
        struct stream_in in = base();
        struct stream_out out;
        rows[i].set(&in);
        stream_decide(&in, &out);
        CHECK(!strcmp(out.next, rows[i].next) && !strcmp(out.why, rows[i].why) && !strcmp(out.media, rows[i].media) &&
              out.misses == rows[i].misses, "%s: next=%s why=%s media=%s misses=%u", rows[i].what, out.next, out.why,
              out.media, out.misses);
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
    if (read_text(getenv("WAA_STREAM_MODE"), buf, sizeof buf) < 0) strcpy(buf, "(absent)");
    return buf;
}

static void files(void)
{
    char shim[512], aac[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    const char *mode = getenv("WAA_STREAM_MODE");
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=7 resolved=1 aac_players=1 starts=1 configs=1 wrapped=10 errors=0 push_fail=0 oversize=0 "
             "no_config=0 bad_config=0 playing=1 start_ms=1 playing_ms=2\n");
    stream_init(); /* the counts before the first session are not this daemon's */
    put(aac, "aacfix=1 pid=7 resolved=1 aac_players=1 starts=2 configs=2 wrapped=310 errors=0 push_fail=0 oversize=0 "
             "no_config=0 bad_config=0 playing=2 start_ms=5 playing_ms=6\n");
    stream_session_end(1, 1);
    CHECK(has_row("stream mode=aac xml=derived media=aac aac_frames=300 aac_err=0 aac_starts=1 playing=1 next=aac why=- misses=0"),
          "row of a good AAC session missing");
    CHECK(!strcmp(mode_text(), "aac\n"), "mode changed: %s", mode_text());
    put(aac, "aacfix=1 pid=7 resolved=1 aac_players=1 starts=2 configs=2 wrapped=320 errors=1 push_fail=0 oversize=0 "
             "no_config=0 bad_config=0 playing=2 start_ms=5 playing_ms=6\n");
    stream_session_end(1, 1);
    CHECK(has_row("media=aac aac_frames=10 aac_err=1 aac_starts=0 playing=0 next=stock why=aac-error"), "no aac-error row");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-error\n"), "mode not lowered for the next start: %s", mode_text());
    /* the running start keeps what the shim chose: a later session of it still reports xml=derived, and
     * the lowered file stays (only an INSTALL or TURN OFF then TURN ON writes aac again) */
    stream_session_end(1, 1);
    CHECK(has_row("stream mode=aac xml=derived media=none aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=stock why=- misses=0"),
          "second session row");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-error\n"), "lifted: %s", mode_text());
    /* never created: TURN OFF removed it */
    unlink(mode);
    stream_session_end(1, 0);
    CHECK(access(mode, F_OK) && has_row("next=- why=-"), "the daemon created stream-mode");
    /* misses persist across starts in the file and clear */
    put(mode, "aac\n");
    stream_session_end(1, 0);
    CHECK(!strcmp(mode_text(), "aac\nmisses=1\n"), "one miss: %s", mode_text());
    stream_session_end(1, 0);
    CHECK(!strcmp(mode_text(), "stock\nwhy=derived-no-connect\n"), "two misses: %s", mode_text());
    put(mode, "aac\nmisses=1\n");
    stream_session_end(1, 1);
    CHECK(!strcmp(mode_text(), "aac\n"), "cleared: %s", mode_text());
    /* an unsafe mode file is not touched */
    put(mode, "aac\nmisses=1\n");
    chmod(mode, 0666);
    stream_session_end(1, 0);
    chmod(mode, 0600);
    CHECK(!strcmp(mode_text(), "aac\nmisses=1\n"), "an other-writable file was rewritten: %s", mode_text());
    /* aap_service restarted (another pid): its counts start again from zero */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=8 resolved=1 aac_players=1 starts=1 configs=1 wrapped=50 errors=0 push_fail=0 oversize=0 "
             "no_config=0 bad_config=0 playing=1 start_ms=900 playing_ms=950\n");
    stream_session_end(1, 1);
    CHECK(has_row("media=aac aac_frames=50 aac_err=0 aac_starts=1 playing=1 next=aac"), "restart counts");
    printf("ok the files: one row per session; a broken AAC session lowers stream-mode to stock for the next start "
           "with its reason, the running start's rows keep xml=derived, nothing lifts stock, an absent or unsafe file "
           "is never written, misses persist and clear\n");
}

int main(void)
{
    struct record r;
    memset(&r, 0, sizeof r);
    if (storage_open(&r)) { printf("FAIL storage_open\n"); return 1; }
    table();
    files();
    printf(fails ? "STREAM FAIL\n" : "STREAM PASS\n");
    return fails != 0;
}
