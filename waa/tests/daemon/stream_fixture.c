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
static void r8(struct stream_in *in) { in->starts = 1; in->wrapped = 200; in->start_ms = 94000; in->unit_ms = 94000; }
static void r9(struct stream_in *in) { in->starts = 1; in->wrapped = 200; in->start_ms = 95100; in->unit_ms = 95100; }
/* music played after an earlier Start, Stop, then a Start with no audio: the latest Start owes no PLAYING */
static void r21(struct stream_in *in) { in->starts = 2; in->wrapped = 500; in->start_ms = 94000; in->unit_ms = 0; }
/* the stream arrives as ADTS frames (passed unchanged) and never plays */
static void r22(struct stream_in *in) { in->starts = 1; in->adts = 200; in->start_ms = 94000; in->unit_ms = 94100; }
/* PCM pushed before an offer that never reached TCP acceptance (a wired session): not this session's */
static void r24(struct stream_in *in) { in->accepted = 0; in->connected = 0; in->pcm_media_players = 1; in->pcm_media_pushes = 300; }
/* an AAC Start without audio beside the phone's PCM media: the phone used PCM */
static void r25(struct stream_in *in) { in->starts = 1; in->start_ms = 1000; in->pcm_media_players = 1; in->pcm_media_pushes = 300; }
/* AAC frames beside a few PCM pushes: the phone used AAC */
static void r26(struct stream_in *in) { r0(in); in->pcm_media_pushes = 3; }
/* an error on the AAC bus in a session never accepted: no media fallback */
static void r27(struct stream_in *in) { r3(in); in->accepted = 0; in->connected = 0; }
/* the stock push kept buffers for later (-2) throughout: counted on the row, never a fallback */
static void r28(struct stream_in *in) { r0(in); in->push_wait = 4000; in->wait_run = 3000; }
/* audio arrived 4.9 s ago, the Start long before it: judged from the audio */
static void r23(struct stream_in *in) { in->starts = 1; in->wrapped = 200; in->start_ms = 50000; in->unit_ms = 95100; }
static void r10(struct stream_in *in) { in->accepted = 1; in->connected = 1; }
static void r11(struct stream_in *in) { in->connected = 0; }
static void r12(struct stream_in *in) { in->connected = 0; in->misses = 1; }
static void r13(struct stream_in *in) { in->misses = 1; }
static void r14(struct stream_in *in) { in->accepted = 0; in->connected = 0; in->misses = 1; }
static void r15(struct stream_in *in) { strcpy(in->xml, "stock"); strcpy(in->mode, "stock"); in->connected = 0; in->misses = 1; in->errors = 3; }
static void r16(struct stream_in *in) { strcpy(in->file_mode, "stock"); in->errors = 0; }
static void r17(struct stream_in *in) { in->starts = 1; in->start_ms = 1000; }
static void r18(struct stream_in *in) { in->pcm_media_players = 1; in->pcm_media_pushes = 300; }
/* the arrival evidence is for the owner, never a fallback */
static void r19(struct stream_in *in)
{
    r0(in);
    in->aac_bytes = 1; in->audio_ms = 600000; in->gap200 = 90; in->gap1000 = 40; in->gap_max = 30000; in->gap_at = 5000;
}
static void r20(struct stream_in *in)
{
    r18(in);
    strcpy(in->file_mode, "stock");
    in->pcm_bytes = 1; in->gap1000 = 9; in->gap_max = 9000; in->gap_at = 5000;
}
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
        {"music, Stop, then a Start with no audio: the latest Start owes no PLAYING", r21, "aac", "-", "aac", 0},
        {"ADTS frames after the Start and no PLAYING 5 s later", r22, "stock", "aac-not-playing", "aac", 0},
        {"the first audio of the Start 4.9 s ago: not judged yet", r23, "aac", "-", "aac", 0},
        {"PCM before an offer that was never accepted: no fallback", r24, "aac", "-", "pcm", 0},
        {"an AAC Start without audio beside PCM media: phone-pcm", r25, "stock", "phone-pcm", "pcm", 0},
        {"AAC frames beside a few PCM pushes: AAC was used", r26, "aac", "-", "aac", 0},
        {"an AAC error in a session never accepted: no media fallback", r27, "aac", "-", "aac", 0},
        {"a long run of -2 from the stock push: on the row only", r28, "aac", "-", "aac", 0},
        {"no AAC start at all (the owner played no music): nothing to judge", r10, "aac", "-", "none", 0},
        {"accepted, never CONNECTED: one miss", r11, "aac", "-", "none", 1},
        {"the second miss in a row: stock", r12, "stock", "derived-no-connect", "none", 2},
        {"CONNECTED clears the misses", r13, "aac", "-", "none", 0},
        {"not accepted (no phone): no miss", r14, "aac", "-", "none", 1},
        {"a stock start (shim xml=stock): never judged", r15, "aac", "-", "none", 1},
        {"the file already says stock: nothing lifts it", r16, "stock", "-", "none", 0},
        {"AAC played with long arrival gaps and almost no bytes: the gaps never lower the mode", r19, "aac", "-", "aac", 0},
        {"PCM in a stock-file start with arrival gaps: nothing", r20, "stock", "-", "pcm", 0},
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
/* the newest row ends with want */
static int last_row(const char *want)
{
    char path[512], buf[65536];
    snprintf(path, sizeof path, "%s/daemon.log", getenv("WAA_STATE"));
    ssize_t n = read_text(path, buf, sizeof buf);
    if (n <= 0 || buf[n - 1] != '\n') return 0;
    buf[n - 1] = 0;
    char *row = strrchr(buf, '\n');
    row = row ? row + 1 : buf;
    size_t k = strlen(row), w = strlen(want);
    return k >= w && !strcmp(row + k - w, want);
}
static const char *mode_text(void)
{
    static char buf[128];
    if (read_text(getenv("WAA_STREAM_MODE"), buf, sizeof buf) < 0) strcpy(buf, "(absent)");
    return buf;
}

#define AAC8 "aacfix=1 pid=8 resolved=1 aac_players=1 starts=1 configs=1 errors=0 push_fail=0 oversize=0 no_config=0 " \
             "bad_config=0 playing=1 start_ms=900 playing_ms=950 pcm_media_players=1 "
/* the arrival fields: byte and gap counts per session as deltas; the longest gap and its CLOCK_MONOTONIC
 * stamp only when it is new since the last row (the adapter keeps them per player, not per session) */
static void arrivals(const char *aac)
{
    put(aac, AAC8 "wrapped=50 pcm_media_pushes=0 aac_bytes=20000 pcm_bytes=0 audio_ms=1066 gap200=1 gap1000=0 "
                  "gap_max=420 gap_at=123456");
    stream_session_end(1, 1);
    CHECK(last_row("aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=aac why=- misses=0 aac_bytes=20000 pcm_bytes=0 "
                  "audio_ms=1066 gap200=1 gap1000=0 gap_max=420 gap_at=123456 push_wait=0 wait_run=0 defaulted=0 config_len=0 first_len=0 first_bytes=-"), "the first arrival row");
    put(aac, AAC8 "wrapped=2850 pcm_media_pushes=0 aac_bytes=1220000 pcm_bytes=0 audio_ms=61066 gap200=4 gap1000=2 "
                  "gap_max=2600 gap_at=170000");
    stream_session_end(1, 1);
    CHECK(last_row("aac_frames=2800 aac_err=0 aac_starts=0 playing=0 next=aac why=- misses=0 aac_bytes=1200000 pcm_bytes=0 "
                  "audio_ms=60000 gap200=3 gap1000=2 gap_max=2600 gap_at=170000 push_wait=0 wait_run=0 defaulted=0 config_len=0 first_len=0 first_bytes=-"), "deltas and the new longest gap");
    /* nothing arrived since: the old longest gap is not repeated */
    stream_session_end(1, 1);
    CHECK(last_row("aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=aac why=- misses=0 aac_bytes=0 pcm_bytes=0 "
                  "audio_ms=0 gap200=0 gap1000=0 gap_max=0 gap_at=- push_wait=0 wait_run=0 defaulted=0 config_len=0 first_len=0 first_bytes=-"), "a stale longest gap was reported again");
    put(aac, AAC8 "wrapped=2850 pcm_media_pushes=500 aac_bytes=1220000 pcm_bytes=4096000 audio_ms=82399 gap200=4 "
                  "gap1000=2 gap_max=310 gap_at=250000");
    stream_session_end(1, 1);
    CHECK(last_row("aac_bytes=0 pcm_bytes=4096000 audio_ms=21333 gap200=0 gap1000=0 gap_max=310 gap_at=250000 push_wait=0 wait_run=0 defaulted=0 config_len=0 first_len=0 first_bytes=-"),
          "a new player's smaller longest gap");
    printf("ok the arrival fields: bytes, play time and gap counts per session, the longest gap and when it ended only "
           "when new, an older adapter state reads as none\n");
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
    CHECK(has_row("stream mode=aac xml=derived media=aac aac_frames=300 aac_err=0 aac_starts=1 playing=1 next=aac why=- misses=0 "
                  "aac_bytes=0 pcm_bytes=0 audio_ms=0 gap200=0 gap1000=0 gap_max=0 gap_at=- push_wait=0 wait_run=0 defaulted=0 config_len=0 first_len=0 first_bytes=-\n"),
          "row of a good AAC session missing (an older adapter state without the arrival fields reads as none)");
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
    arrivals(aac);
    /* the counts are this offer's: PCM a wired session pushed before the offer starts is not charged to it */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=10 resolved=1 aac_players=1 pcm_media_players=1 pcm_media_pushes=0 starts=0 wrapped=0\n");
    stream_offer_start();
    stream_session_end(1, 1);
    put(aac, "aacfix=1 pid=10 resolved=1 aac_players=1 pcm_media_players=1 pcm_media_pushes=900 starts=0 wrapped=0\n");
    stream_offer_start(); /* the wired PCM above came before this offer */
    stream_session_end(1, 1);
    CHECK(!strcmp(mode_text(), "aac\n") && last_row("next=aac why=- misses=0 aac_bytes=0 pcm_bytes=0 audio_ms=0 gap200=0 "
          "gap1000=0 gap_max=0 gap_at=- push_wait=0 wait_run=0 defaulted=0 config_len=0 first_len=0 first_bytes=-"), "PCM from before the offer charged to it: %s", mode_text());
    put(aac, "aacfix=1 pid=10 resolved=1 aac_players=1 pcm_media_players=1 pcm_media_pushes=1200 starts=0 wrapped=0\n");
    stream_session_end(1, 1);
    CHECK(!strcmp(mode_text(), "stock\nwhy=phone-pcm\n"), "PCM of the offer itself not judged: %s", mode_text());
    /* -2 answers of the stock push: a per-session count and the run at the session's end */
    put(aac, "aacfix=1 pid=10 resolved=1 pcm_media_pushes=1200 starts=0 wrapped=0 push_wait=40 wait_run=0\n");
    stream_session_end(1, 1);
    put(aac, "aacfix=1 pid=10 resolved=1 pcm_media_pushes=1200 starts=0 wrapped=0 push_wait=340 wait_run=300\n");
    stream_session_end(1, 1);
    CHECK(last_row("gap_max=0 gap_at=- push_wait=300 wait_run=300 defaulted=0 config_len=0 first_len=0 first_bytes=-"), "the -2 fields");
    /* what the phone sent after its latest Start: the first buffer's length and first two bytes, the size of a
     * configuration taken, and the units wrapped with the advertised default format */
    put(aac, "aacfix=1 pid=11 resolved=1 starts=1 start_ms=2000 playing=1 playing_ms=2100 wrapped=600 defaulted=600 "
             "config_len=0 first_len=371 first_bytes=2117\n");
    stream_session_end(1, 1);
    CHECK(last_row("push_wait=0 wait_run=0 defaulted=600 config_len=0 first_len=371 first_bytes=2117"), "first buffer fields");
    /* no Start in this session: the last Start's first buffer is not repeated */
    stream_session_end(1, 1);
    CHECK(last_row("defaulted=0 config_len=0 first_len=0 first_bytes=-"), "a stale first buffer was reported");
    /* the latest Start's first audio (unit_ms) is what PLAYING is judged against, ADTS frames included */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=9 resolved=1 aac_players=1 starts=1 configs=0 wrapped=0 adts=300 errors=0 push_fail=0 "
             "oversize=0 no_config=0 bad_config=0 playing=0 start_ms=3000 unit_ms=3500 playing_ms=0\n");
    stream_session_end(1, 1);
    CHECK(has_row("aac_starts=1 playing=0 next=stock why=aac-not-playing"), "ADTS without PLAYING was not judged");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-not-playing\n"), "mode: %s", mode_text());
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
