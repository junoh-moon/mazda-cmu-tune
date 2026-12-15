/* Test only (host): the daemon's stream-mode table and its files (waa/daemon/stream.c), with the real
 * storage (note() rows into WAA_STATE/daemon.log, read_text, setting). Prints "ok ..." per case and
 * "STREAM PASS". Run by test_stream.py in a temporary directory with WAA_STATE, WAA_DIR,
 * WAA_AAC_DIR and WAA_STREAM_MODE pointing into it. */
#define _GNU_SOURCE
#include "daemon.h"
#include "stream.h"
#include "swin.h"
#include "fwread.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
static int64_t writer_clock;
int64_t __real_wpp_now_ms(void);
int64_t __wrap_wpp_now_ms(void)
{
    return writer_clock ? writer_clock : __real_wpp_now_ms();
}
/* The D7 poll cost: count the daemon's opendir("/proc") calls (the live-producer lookup) without changing
 * stream.c. The stream_fixture target links with -Wl,--wrap=opendir. */
static int g_proc_walks, g_count_proc;
DIR *__real_opendir(const char *path);
DIR *__wrap_opendir(const char *path)
{
    if (g_count_proc) g_proc_walks++; /* the fixture points WAA_PROC at a private directory */
    return __real_opendir(path);
}
/* C10: count the syncs of daemon.log (the fixture links with -Wl,--wrap=fsync) */
static int g_log_syncs;
int __real_fsync(int fd);
static int g_dir_fsync_fail; /* G5: a directory fsync fails with EIO */
static int g_dir_fsyncs;     /* H4: directory fsync attempts */
int __wrap_fsync(int fd)
{
    struct stat st;
    int dir = !fstat(fd, &st) && S_ISDIR(st.st_mode);
    g_dir_fsyncs += dir;
    if (g_dir_fsync_fail && dir) {
        errno = EIO;
        return -1;
    }
    char link[64], target[512];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, target, sizeof target - 1);
    if (n > 11 && (target[n] = 0, !strcmp(target + n - 11, "/daemon.log")))
        g_log_syncs++;
    return __real_fsync(fd);
}
static const char *strike_path(void);
static const char *flag_path(void);
static void put_strike(const char *text);
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; return; } } while (0)

static struct stream_in base(void)
{
    struct stream_in in;
    memset(&in, 0, sizeof in);
    strcpy(in.xml, "derived");
    strcpy(in.mode, "aac");
    strcpy(in.file_mode, "aac");
    strcpy(in.advert, "-"); strcpy(in.path, "-"); strcpy(in.verdict, "-"); strcpy(in.offer_why, "-"); in.own_first_ms = -1;
    strcpy(in.gen, "4242"); strcpy(in.verdict_why, "-"); strcpy(in.switch_why, "-"); in.sess = 1;
    in.wireless = 1;
    in.accepted = in.connected = 1;
    in.now_ms = 100000;
    return in;
}

/* SPEC.md "The design" 3-5: the new AAC-only advert and its one playback path (own decoder produced PCM). */
static void n0(struct stream_in *in)
{
    strcpy(in->advert, "aac"); strcpy(in->path, "own");
    in->starts = 1; in->wrapped = 500; in->start_ms = 1000; in->playing_ms = 1500; in->playing = 1;
    in->own_units = 500; in->own_pcm = 1024000; in->own_first_ms = 21;
}
/* a verdict from the adapter, and PCM sent into the AAC-only sink and rescued without any AAC units */
static void n2(struct stream_in *in)
{
    strcpy(in->advert, "aac"); strcpy(in->path, "none"); strcpy(in->verdict, "aac-dead"); in->verdict_ms = 123456;
    strcpy(in->verdict_why, "own-noout"); in->verdict_fresh = 1; in->win_units = 235; in->win_out = 0;
}
static void n2k(struct stream_in *in) { n2(in); in->strike_n = 2; }
static void n3(struct stream_in *in) { strcpy(in->advert, "aac"); strcpy(in->path, "pcm"); in->rescued = 300; in->pcm_bytes = 2457600; }
static void n4(struct stream_in *in) { n2(in); n3(in); }
static void n5(struct stream_in *in) { n0(in); in->rescued = 5; }
/* The preload's real state lines (support/REPORT-3-preload.md). `rescued` counts EVERY PCM buffer the
 * rescue player played, including the own decoder's: a healthy own session has rescued=140 with
 * wrapped=adts=0, because the own path never feeds the stock player. Judge from path/own_units/own_pcm. */
static void l_own(struct stream_in *in)
{
    strcpy(in->advert, "aac"); strcpy(in->path, "own");
    in->own_units = 142; in->own_pcm = 573440; in->own_first_ms = 122; in->own_err = 0;
    in->rescued = 140; in->switched = 0;
}
static void l_pcm(struct stream_in *in)
{
    strcpy(in->advert, "aac"); strcpy(in->path, "pcm"); in->rescued = 71; in->own_first_ms = -1;
}
static void l_verdict(struct stream_in *in)
{
    strcpy(in->advert, "pcm"); strcpy(in->path, "none"); strcpy(in->verdict, "aac-dead");
    strcpy(in->verdict_why, "own-noout"); in->verdict_fresh = 1;
    in->verdict_ms = 123456; in->switched = 1; in->starts = 1; in->wrapped = 4;
}
static void l_verdict2(struct stream_in *in) { l_verdict(in); in->strike_n = 2; }
/* the preload refused the derived file: its marker was not pass (REPORT-3-preload.md's "no marker" line).
 * The installer/daemon self-test owns the mode: the daemon reports why but writes no fallback here. */
static void l_selftest(struct stream_in *in)
{
    strcpy(in->offer, "stock"); strcpy(in->offer_why, "selftest");
    strcpy(in->advert, "stock"); strcpy(in->path, "none"); in->own_wait = 3;
}
/* Codex A01 area 3: three good units, zero PCM, an accepted own session and six elapsed seconds.
 * Fable S1: an own path with no PCM yet, a Start and no PLAYING. Both are healthy because the path
 * reports itself; the older 5 s counter rule must never judge it (SPEC2 principle 6). */
static void a01(struct stream_in *in)
{
    strcpy(in->advert, "aac"); strcpy(in->path, "own"); in->own_units = 3; in->own_pcm = 0;
    in->starts = 1; in->wrapped = 3; in->start_ms = 1000; in->unit_ms = 94000; in->now_ms = 100000;
    in->playing = 0;
}
static void s1(struct stream_in *in)
{
    strcpy(in->advert, "aac"); strcpy(in->path, "own"); in->own_units = 3; in->own_pcm = 0;
    in->starts = 1; in->wrapped = 3; in->start_ms = 1000; in->unit_ms = 1000; in->playing = 0;
}
/* Fable F11: the idle stock AAC player is never fed on the own path. On the car it publishes old
 * EOS/parser errors (1 at first, 9 after eight pauses in a long session) and unplayed=1 with
 * playing=0. These are not decoder faults: no old counter rule may lower the mode or vote for any
 * path-bearing state; only verdict (through strikes) and phone-pcm may. */
static void f11_idle_aac(struct stream_in *in)
{
    strcpy(in->advert, "aac"); strcpy(in->path, "own");
    in->own_units = 3; in->own_pcm = 0; in->own_first_ms = -1;
    in->starts = 1; in->wrapped = 3; in->start_ms = 1000; in->unit_ms = 94000; in->now_ms = 100000;
    in->playing = 0; in->unplayed = 1; in->errors = 1;
}
static void f11_idle_pauses(struct stream_in *in) { f11_idle_aac(in); in->errors = 9; }
static void f11_idle_pcm(struct stream_in *in)
{
    strcpy(in->advert, "aac"); strcpy(in->path, "pcm"); in->pcm_bytes = 2457600; in->rescued = 0;
    in->starts = 1; in->playing = 0; in->unplayed = 1; in->errors = 9;
}
static void f11_idle_none(struct stream_in *in)
{
    strcpy(in->advert, "aac"); strcpy(in->path, "none"); in->own_units = 3; in->own_pcm = 0;
    in->starts = 1; in->playing = 0; in->unplayed = 1; in->errors = 9;
}
static void r0(struct stream_in *in) { in->starts = 1; in->wrapped = 500; in->start_ms = 1000; in->playing_ms = 1500; in->playing = 1; }
static void r1(struct stream_in *in) { in->pcm_media_players = 1; }
static void r2(struct stream_in *in) { (void)in; }
static void r3(struct stream_in *in) { in->starts = 1; in->wrapped = 9; in->errors = 1; in->start_ms = 1000; in->playing = 1; }
/* push_fail: the pinned stock push returns only 0 or -2 (Fable F8), so the count stays 0 and is no rule */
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
/* AAC frames beside a few PCM pushes: the phone used AAC */
static void r26(struct stream_in *in) { r0(in); in->pcm_media_pushes = 3; }
/* an error on the AAC bus in a session never accepted: no media fallback */
static void r27(struct stream_in *in) { r3(in); in->accepted = 0; in->connected = 0; }
/* the stock push kept buffers for later (-2) before PLAYING after the latest Start (waiting for the activation):
 * counted on the row, never a fallback */
static void r28(struct stream_in *in) { r0(in); in->playing = 0; in->playing_ms = 0; in->push_wait = 4000; in->wait_run = 3000; }
/* Codex A01: after PLAYING the stock push refused every unit (-2, its only refusal) for 500 in a row (about 10 s of
 * AAC-LC 48 kHz units): silent while the phone sends -> stock */
static void r35(struct stream_in *in) { r0(in); in->push_wait = AAC_WAIT_RUN; in->wait_run = AAC_WAIT_RUN; }
static void r36(struct stream_in *in) { r0(in); in->push_wait = AAC_WAIT_RUN - 1; in->wait_run = AAC_WAIT_RUN - 1; }
/* an earlier Start's audio never reached PLAYING within 5 s, then a quiet Start replaced it (unplayed) */
static void r37(struct stream_in *in) { r21(in); in->unplayed = 1; }
/* audio arrived 4.9 s ago, the Start long before it: judged from the audio */
static void r23(struct stream_in *in) { in->starts = 1; in->wrapped = 200; in->start_ms = 50000; in->unit_ms = 100000 - AAC_PLAY_MS + 100; }
static void r10(struct stream_in *in) { in->accepted = 1; in->connected = 1; }
static void r11(struct stream_in *in) { in->connected = 0; }
static void r12(struct stream_in *in) { in->connected = 0; in->misses = 1; strcpy(in->miss_boot, "boot-0"); strcpy(in->boot, "boot-1"); }
/* G2: a miss counts at most once per boot */
static void r12b(struct stream_in *in) { r12(in); strcpy(in->miss_boot, "boot-1"); }
/* H8 (adv17c codex C11, opus N6): a saved miss without a boot id (the previous format) is unproven */
static void r12c(struct stream_in *in) { r12(in); in->miss_boot[0] = 0; }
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
/* the adapter opened the live file although the shim handed on the derived one (the slot repair not armed): a
 * stock start, said on the row; the file is not touched */
static void r29(struct stream_in *in) { r18(in); strcpy(in->offer, "stock"); strcpy(in->armed, "0"); }
/* the phone's media went to a media player whose construction the adapter did not see (no kind: a fingerprint or
 * wrapping change): its AAC passes raw and no other counter moves, so only this count shows it (hy4 R5) */
static void r31(struct stream_in *in) { in->unknown_media_pushes = 300; }
/* unknown pushes beside AAC that played: the media reached a known player */
static void r33(struct stream_in *in) { r0(in); in->unknown_media_pushes = 5; }
/* unknown pushes in a session never accepted: no media fallback */
static void r34(struct stream_in *in) { r31(in); in->accepted = 0; in->connected = 0; }
static void table(void)
{
    struct { const char *what; void (*set)(struct stream_in *); const char *next, *why, *media; unsigned misses; } rows[] = {
        {"AAC played: the mode stays", r0, "aac", "-", "aac", 0},
        {"a PCM media player exists but carried nothing: the mode stays", r1, "aac", "-", "pcm", 0},
        /* old "both sinks" row removed: an aac advert no longer lists a second PCM media sink, so PCM media
         * pushes are not the signal; the rescue count of the AAC-only sink is (n3, below) */
        {"no media at all", r2, "aac", "-", "none", 0},
        {"an error on the AAC player's bus", r3, "stock", "aac-error", "aac", 0},
        {"push_fail (never counted on this firmware) is no rule", r4, "aac", "-", "aac", 0},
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
        {"AAC frames beside a few PCM pushes: AAC was used", r26, "aac", "-", "aac", 0},
        {"an AAC error in a session never accepted: no media fallback", r27, "aac", "-", "aac", 0},
        {"a long run of -2 before PLAYING after the latest Start: on the row only", r28, "aac", "-", "aac", 0},
        {"500 -2 answers in a row after PLAYING: stock", r35, "stock", "aac-push-wait", "aac", 0},
        {"499 -2 answers in a row after PLAYING: not yet", r36, "aac", "-", "aac", 0},
        {"an earlier Start unmet PLAYING, a quiet Start after it: aac-not-playing", r37, "stock", "aac-not-playing", "aac", 0},
        {"no AAC start at all (the owner played no music): nothing to judge", r10, "aac", "-", "none", 0},
        {"accepted, never CONNECTED: one miss", r11, "aac", "-", "none", 1},
        {"the second miss in a row, on another boot: stock", r12, "stock", "derived-no-connect", "none", 2},
        {"a second miss in the same boot: still one", r12b, "aac", "-", "none", 1},
        {"a saved miss without a boot id: this loss is the first", r12c, "aac", "-", "none", 1},
        {"CONNECTED clears the misses", r13, "aac", "-", "none", 0},
        {"not accepted (no phone): no miss", r14, "aac", "-", "none", 1},
        {"a stock start (shim xml=stock): never judged", r15, "aac", "-", "none", 1},
        {"the file already says stock: nothing lifts it", r16, "stock", "-", "none", 0},
        {"AAC played with long arrival gaps and almost no bytes: the gaps never lower the mode", r19, "aac", "-", "aac", 0},
        {"PCM in a stock-file start with arrival gaps: nothing", r20, "stock", "-", "pcm", 0},
        {"the adapter kept the stock file (slot repair unarmed): no judgement, the row says why", r29, "aac", "slot-unarmed", "pcm", 0},
        {"media pushes only to a player of unknown kind: aac-unknown-player", r31, "stock", "aac-unknown-player", "none", 0},
        {"unknown pushes beside AAC that played: the mode stays", r33, "aac", "-", "aac", 0},
        {"unknown pushes in a session never accepted: no media fallback", r34, "aac", "-", "none", 0},
        /* the new AAC-only world (SPEC.md "The design" 3-5) */
        {"a healthy own-decoder path: stay aac", n0, "aac", "-", "aac", 0},
        {"a first verdict is a strike, not an immediate switch", n2, "aac", "-", "none", 0},
        {"a second verdict on another boot lowers the mode", n2k, "stock", "own-noout", "none", 0},
        {"one PCM session is not enough to settle on phone-pcm", n3, "aac", "-", "pcm", 0},
        {"a verdict beats a rescue", n4, "aac", "-", "pcm", 0},
        {"a rescue beside AAC that played is not phone-pcm", n5, "aac", "-", "aac", 0},
        /* the preload's real state lines: rescued includes own-path PCM; it is not phone-pcm */
        {"the preload's healthy own line: rescued=140, wrapped=adts=0", l_own, "aac", "-", "aac", 0},
        {"the preload's pcm line: no AAC unit at all", l_pcm, "aac", "-", "pcm", 0},
        {"the preload's verdict line: first strike keeps aac", l_verdict, "aac", "-", "aac", 0},
        {"the preload's verdict line: second strike lowers", l_verdict2, "stock", "own-noout", "aac", 0},
        {"the preload refused the offer: the marker was not pass", l_selftest, "aac", "selftest", "none", 0},
        /* SPEC2 principle 6: a path-bearing state is judged only by the preload, never by the old counters */
        {"Codex A01: 3 own units, zero PCM, six seconds, path=own", a01, "aac", "-", "aac", 0},
        {"Fable S1: own path, no PCM yet, a Start and no PLAYING", s1, "aac", "-", "aac", 0},
        /* Fable F11: the stock player's idle errors, unplayed and no PLAYING are not decoder faults */
        {"F11: idle stock player errors=1, unplayed=1 on the own path", f11_idle_aac, "aac", "-", "aac", 0},
        {"F11: errors=9 after eight pauses on the own path", f11_idle_pauses, "aac", "-", "aac", 0},
        {"F11: the same idle counters on a path=pcm session", f11_idle_pcm, "aac", "-", "pcm", 0},
        {"F11: the same idle counters on a path=none session", f11_idle_none, "aac", "-", "aac", 0},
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
    struct { long long starts, pcm_starts; const char *player; } pl[] = {
        {0, 0, "none"}, {1, 0, "aac"}, {0, 3, "pcm"}, {2, 1, "both"}};
    for (unsigned i = 0; i < sizeof pl / sizeof *pl; i++) {
        struct stream_in in = base();
        struct stream_out out;
        in.starts = pl[i].starts;
        in.pcm_starts = pl[i].pcm_starts;
        stream_decide(&in, &out);
        CHECK(out.player && !strcmp(out.player, pl[i].player), "media_player for %lld AAC and %lld PCM Starts: %s",
              pl[i].starts, pl[i].pcm_starts, out.player ? out.player : "(null)");
    }
    printf("ok media_player: which media player the phone's Starts reached\n");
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
static int count_rows(const char *want)
{
    char path[512], buf[65536];
    int n = 0;
    snprintf(path, sizeof path, "%s/daemon.log", getenv("WAA_STATE"));
    if (read_text(path, buf, sizeof buf) > 0)
        for (const char *at = buf; (at = strstr(at, want)); at++) n++;
    return n;
}
/* the newest row ends with want */
static int last_row_any(const char *want)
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
/* the newest row that is not a stream-repair row ends with want */
static int last_row(const char *want)
{
    char path[512], buf[65536];
    snprintf(path, sizeof path, "%s/daemon.log", getenv("WAA_STATE"));
    ssize_t n = read_text(path, buf, sizeof buf);
    if (n <= 0 || buf[n - 1] != '\n') return 0;
    buf[n - 1] = 0;
    for (char *row; (row = strrchr(buf, '\n')) || buf[0];) {
        char *r = row ? row + 1 : buf;
        if (!strstr(r, " stream-repair ") && !strstr(r, " stream-aac ") && !strstr(r, " stream-aac2 ") &&
            !strstr(r, " stream-aac3 ")) {
            size_t k = strlen(r), w = strlen(want);
            return k >= w && !strcmp(r + k - w, want);
        }
        if (!row) return 0;
        *row = 0;
    }
    return 0;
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
    stream_session_end(1, 1, "wireless");
    CHECK(last_row("aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=aac why=- own_fail=- misses=0 aac_bytes=20000 pcm_bytes=0 "
                  "audio_ms=1066 gap200=1 gap1000=0 gap_max=420 gap_at=123456 push_wait=0 wait_run=0"), "the first arrival row");
    put(aac, AAC8 "wrapped=2850 pcm_media_pushes=0 aac_bytes=1220000 pcm_bytes=0 audio_ms=61066 gap200=4 gap1000=2 "
                  "gap_max=2600 gap_at=170000");
    stream_session_end(1, 1, "wireless");
    CHECK(last_row("aac_frames=2800 aac_err=0 aac_starts=0 playing=0 next=aac why=- own_fail=- misses=0 aac_bytes=1200000 pcm_bytes=0 "
                  "audio_ms=60000 gap200=3 gap1000=2 gap_max=2600 gap_at=170000 push_wait=0 wait_run=0"), "deltas and the new longest gap");
    /* nothing arrived since: the old longest gap is not repeated */
    stream_session_end(1, 1, "wireless");
    CHECK(last_row("aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=aac why=- own_fail=- misses=0 aac_bytes=0 pcm_bytes=0 "
                  "audio_ms=0 gap200=0 gap1000=0 gap_max=0 gap_at=- push_wait=0 wait_run=0"), "a stale longest gap was reported again");
    put(aac, AAC8 "wrapped=2850 pcm_media_pushes=500 aac_bytes=1220000 pcm_bytes=4096000 audio_ms=82399 gap200=4 "
                  "gap1000=2 gap_max=310 gap_at=250000");
    stream_session_end(1, 1, "wireless");
    CHECK(last_row("aac_bytes=0 pcm_bytes=4096000 audio_ms=21333 gap200=0 gap1000=0 gap_max=310 gap_at=250000 push_wait=0 wait_run=0"),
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
    stream_offer_start(); /* the counts before the first session are not this daemon's */
    put(aac, "aacfix=1 pid=7 resolved=1 aac_players=1 starts=2 configs=2 wrapped=310 errors=0 push_fail=0 oversize=0 "
             "no_config=0 bad_config=0 playing=2 start_ms=5 playing_ms=6\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("stream mode=aac xml=derived media=aac aac_frames=300 aac_err=0 aac_starts=1 playing=1 next=aac why=- own_fail=- misses=0 "
                  "aac_bytes=0 pcm_bytes=0 audio_ms=0 gap200=0 gap1000=0 gap_max=0 gap_at=- push_wait=0 wait_run=0\n"),
          "row of a good AAC session missing (an older adapter state without the arrival fields reads as none)");
    CHECK(!strcmp(mode_text(), "aac\n"), "mode changed: %s", mode_text());
    put(aac, "aacfix=1 pid=7 resolved=1 aac_players=1 starts=2 configs=2 wrapped=320 errors=1 push_fail=0 oversize=0 "
             "no_config=0 bad_config=0 playing=2 start_ms=5 playing_ms=6\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("media=aac aac_frames=10 aac_err=1 aac_starts=0 playing=0 next=stock why=aac-error"), "no aac-error row");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-error\n"), "mode not lowered for the next start: %s", mode_text());
    /* the running start keeps what the shim chose: a later session of it still reports xml=derived, and
     * the lowered file stays (nothing writes aac again: no installer path writes it) */
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("stream mode=aac xml=derived media=none aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=stock why=- own_fail=- misses=0"),
          "second session row");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-error\n"), "lifted: %s", mode_text());
    /* never created: TURN OFF removed it */
    unlink(mode);
    stream_session_end(1, 0, "wireless");
    CHECK(access(mode, F_OK) && has_row("next=- why=-"), "the daemon created stream-mode");
    /* misses persist across starts in the file and clear */
    put(mode, "aac\n");
    stream_set_boot("boot-1");
    stream_session_end(1, 0, "wireless");
    CHECK(!strcmp(mode_text(), "aac\nmisses=1 boot=boot-1\n"), "one miss: %s", mode_text());
    stream_set_boot("boot-2");
    stream_session_end(1, 0, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=derived-no-connect\n"), "two misses: %s", mode_text());
    put(mode, "aac\nmisses=1\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "cleared: %s", mode_text());
    /* an unsafe mode file is not touched */
    put(mode, "aac\nmisses=1\n");
    chmod(mode, 0666);
    stream_session_end(1, 0, "wireless");
    chmod(mode, 0600);
    CHECK(!strcmp(mode_text(), "aac\nmisses=1\n"), "an other-writable file was rewritten: %s", mode_text());
    /* aap_service restarted (another pid): its counts start again from zero */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=8 resolved=1 aac_players=1 starts=1 configs=1 wrapped=50 errors=0 push_fail=0 oversize=0 "
             "no_config=0 bad_config=0 playing=1 start_ms=900 playing_ms=950\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("media=aac aac_frames=50 aac_err=0 aac_starts=1 playing=1 next=aac"), "restart counts");
    arrivals(aac);
    /* the counts are this offer's: PCM a wired session rescued before the offer starts is not charged to it */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=10 resolved=1 aac_players=1 advert=aac path=none rescued=0 starts=0 wrapped=0\n");
    stream_offer_start();
    stream_session_end(1, 1, "wireless");
    put(aac, "aacfix=1 pid=10 resolved=1 aac_players=1 advert=aac path=pcm rescued=900 starts=0 wrapped=0\n");
    stream_offer_start(); /* the wired PCM above came before this offer */
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && last_row("next=aac why=- own_fail=- misses=0 aac_bytes=0 pcm_bytes=0 audio_ms=0 gap200=0 "
          "gap1000=0 gap_max=0 gap_at=- push_wait=0 wait_run=0"), "PCM from before the offer charged to it: %s", mode_text());
    /* SPEC2: two wireless PCM sessions in a row, not one, settle on phone-pcm */
    put(aac, "aacfix=1 pid=10 resolved=1 aac_players=1 advert=aac path=pcm rescued=1000 starts=0 wrapped=0\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "one PCM session lowered the mode: %s", mode_text());
    put(aac, "aacfix=1 pid=10 resolved=1 aac_players=1 advert=aac path=pcm rescued=1200 starts=0 wrapped=0\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=phone-pcm\n"), "PCM of two offers not judged: %s", mode_text());
    /* -2 answers of the stock push: a per-session count and the run at the session's end */
    put(aac, "aacfix=1 pid=10 resolved=1 pcm_media_pushes=1200 starts=0 wrapped=0 push_wait=40 wait_run=0\n");
    stream_session_end(1, 1, "wireless");
    put(aac, "aacfix=1 pid=10 resolved=1 pcm_media_pushes=1200 starts=0 wrapped=0 push_wait=340 wait_run=300\n");
    stream_session_end(1, 1, "wireless");
    CHECK(last_row("gap_max=0 gap_at=- push_wait=300 wait_run=300"), "the -2 fields");
    /* PCM sent into the AAC-only media sink is caught by the rescue player (SPEC.md "The design" 4): 2,664
     * 8192-byte buffers, no AAC units at all -> stock why=phone-pcm after TWO sessions in a row */
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=12 resolved=1 aac_players=0 advert=aac path=none rescued=0 starts=0 wrapped=0\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=12 resolved=1 aac_players=1 advert=aac path=pcm rescued=2664 starts=0 configs=0 bad_config=0 "
             "no_config=0 wrapped=0 adts=0 oversize=0 push_fail=0 errors=0 playing=0 start_ms=0 playing_ms=0 "
             "pcm_bytes=21823488\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=aac why=- own_fail=- misses=0 aac_bytes=0 "
                  "pcm_bytes=21823488 "), "the first rescued PCM session row");
    put(aac, "aacfix=1 pid=12 resolved=1 aac_players=1 advert=aac path=pcm rescued=3000 starts=0 configs=0 bad_config=0 "
             "no_config=0 wrapped=0 adts=0 oversize=0 push_fail=0 errors=0 playing=0 start_ms=0 playing_ms=0 "
             "pcm_bytes=24576000\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=stock why=phone-pcm own_fail=- misses=0 aac_bytes=0 "),
          "the second rescued PCM session row");
    CHECK(!strcmp(mode_text(), "stock\nwhy=phone-pcm\n"), "mode after two car PCM sessions: %s", mode_text());
    /* the latest Start's first audio (unit_ms) is what PLAYING is judged against, ADTS frames included */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=9 resolved=1 aac_players=1 starts=1 configs=0 wrapped=0 adts=300 errors=0 push_fail=0 "
             "oversize=0 no_config=0 bad_config=0 playing=0 start_ms=1000 unit_ms=1500 playing_ms=0\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("aac_starts=1 playing=0 next=stock why=aac-not-playing"), "ADTS without PLAYING was not judged");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-not-playing\n"), "mode: %s", mode_text());
    printf("ok the files: one row per session; a broken AAC session lowers stream-mode to stock for the next start "
           "with its reason, the running start's rows keep xml=derived, nothing lifts stock, an absent or unsafe file "
           "is never written, misses persist and clear\n");
}


/* The slot repair's row (stream-repair), in its own process (the daemon's row credit, storage.c admit_row, is
 * one burst of 6 KiB: files() spends most of it). Written after the stream row only when the adapter took part
 * in an AAC offer (offer=aac|stock) or repaired the slot; never in a stock start. */
static void repair_rows(void)
{
    char shim[512], aac[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    const char *mode = getenv("WAA_STREAM_MODE");
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    /* PCM sent into the AAC-only sink: the rescue player plays it, no AAC units arrive */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=12 resolved=1 aac_players=0 advert=aac path=none rescued=0 starts=0 wrapped=0 "
             "armed=1 offer=aac first=aac\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=12 resolved=1 aac_players=1 advert=aac path=pcm rescued=2664 starts=0 configs=0 bad_config=0 "
             "no_config=0 wrapped=0 adts=0 oversize=0 push_fail=0 errors=0 playing=0 start_ms=0 playing_ms=0 "
             "pcm_bytes=21823488 armed=1 pcm_starts=4 slot_moved=1 reactivated=0 offer=aac first=aac\n");
    stream_session_end(1, 1, "wireless");
    put(aac, "aacfix=1 pid=12 resolved=1 aac_players=1 advert=aac path=pcm rescued=3000 starts=0 configs=0 bad_config=0 "
             "no_config=0 wrapped=0 adts=0 oversize=0 push_fail=0 errors=0 playing=0 start_ms=0 playing_ms=0 "
             "pcm_bytes=24576000 armed=1 pcm_starts=4 slot_moved=1 reactivated=0 offer=aac first=aac\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=stock why=phone-pcm own_fail=- misses=0 ")
          && has_row("stream-repair media_player=pcm slot_moved=1 reactivated=0 armed=1 offer=aac first=aac defaulted=0 asc=- unknown=0"),
          "the slot repair's row after the car's PCM session");
    CHECK(!strcmp(mode_text(), "stock\nwhy=phone-pcm\n"), "mode after the car's PCM session: %s", mode_text());
    /* the adapter kept the stock file (offer=stock): a stock start, why=slot-unarmed, the file untouched */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=13 resolved=1 aac_players=0 pcm_media_players=0 starts=0 wrapped=0 pcm_media_pushes=0 "
             "armed=0 offer=stock first=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=13 resolved=1 aac_players=0 pcm_media_players=1 starts=0 wrapped=0 pcm_media_pushes=900 "
             "pcm_starts=1 armed=0 offer=stock first=-\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=aac why=slot-unarmed own_fail=- misses=0 ")
          && last_row_any("stream-repair media_player=pcm slot_moved=0 reactivated=0 armed=0 offer=stock first=-"
                       " defaulted=0 asc=- unknown=0"),
          "the slot-unarmed row");
    CHECK(!strcmp(mode_text(), "aac\n"), "the mode file changed in a slot-unarmed start: %s", mode_text());
    /* AAC without a configuration from the phone: framed with the advertised default, said on the row */
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=15 resolved=1 aac_players=1 starts=0 wrapped=0 armed=1 offer=aac first=aac defaulted=0\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=15 resolved=1 aac_players=1 starts=1 wrapped=400 configs=0 playing=1 start_ms=1000 "
             "playing_ms=1100 unit_ms=1050 armed=1 offer=aac first=aac defaulted=1\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("media=aac aac_frames=400 aac_err=0 aac_starts=1 playing=1 next=aac why=- ")
          && last_row_any("stream-repair media_player=aac slot_moved=0 reactivated=0 armed=1 offer=aac first=aac "
                          "defaulted=1 asc=- unknown=0"), "the default-framing row");
    /* a stock start (no offer, nothing repaired): no stream-repair row */
    put(shim, "gen=x seq=1 ready=1 xml=stock stream=stock xml_why=mode-stock\n");
    put(aac, "aacfix=1 pid=14 resolved=1 pcm_media_players=1 pcm_media_pushes=0 pcm_starts=0 armed=1\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=14 resolved=1 pcm_media_players=1 pcm_media_pushes=500 pcm_starts=1 armed=1\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("stream mode=stock xml=stock media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=aac why=- own_fail=- misses=0 aac_bytes=0 pcm_bytes=0 audio_ms=0 gap200=0 gap1000=0 gap_max=0 "
                       "gap_at=- push_wait=0 wait_run=0 xml_why=mode-stock"), "xml_why on a stock row");
    printf("ok the slot repair's row: after the stream row of an AAC offer (media_player, slot moves, armed, offer, "
           "first), slot-unarmed keeps the file, none in a stock start\n");
}

/* The in-session judgement (Fable F1): the daemon's minute sample of an active wireless session runs
 * stream_session_check, which writes stock as soon as AAC is seen broken, so a session that ends with the CMU going
 * down (ignition off: finish never runs) does not leave aac for a silent next start. Its own process (row credit). */
static void session_rows(void)
{
    char shim[512], aac[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    const char *mode = getenv("WAA_STREAM_MODE");
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    /* media pushes to a player of unknown kind: counted on the repair row, and the next start is stock */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=16 resolved=1 aac_players=1 starts=0 wrapped=0 armed=1 offer=aac first=aac unknown_media_pushes=0\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=16 resolved=1 aac_players=1 starts=0 wrapped=0 armed=1 offer=aac first=aac "
             "unknown_media_pushes=2664\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("media=none aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=stock why=aac-unknown-player ")
          && last_row_any("stream-repair media_player=none slot_moved=0 reactivated=0 armed=1 offer=aac first=aac "
                          "defaulted=0 asc=- unknown=2664")
          && !strcmp(mode_text(), "stock\nwhy=aac-unknown-player\n"), "the unknown-player row: %s", mode_text());
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=20 resolved=1 aac_players=1 starts=0 wrapped=0 errors=0 armed=1 offer=aac first=aac\n");
    stream_offer_start();
    stream_offer_start();
    /* AAC playing well: nothing changes, also at the second minute */
    put(aac, "aacfix=1 pid=20 resolved=1 aac_players=1 starts=1 wrapped=3000 errors=0 playing=1 start_ms=1 playing_ms=2 "
             "unit_ms=1 armed=1 offer=aac first=aac\n");
    stream_session_check("wireless");
    stream_session_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && !has_row("stream_lowered"), "a good session lowered the mode: %s", mode_text());
    /* an error on the AAC bus mid-session: stock at once, before any finish */
    put(aac, "aacfix=1 pid=20 resolved=1 aac_players=1 starts=1 wrapped=3100 errors=1 playing=1 start_ms=1 playing_ms=2 "
             "unit_ms=1 armed=1 offer=aac first=aac\n");
    stream_session_check("wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-error\n") && last_row_any("stream_lowered why=aac-error session=wireless"),
          "an AAC error in the session did not lower the mode at once: %s", mode_text());
    /* the session's end keeps it (not lifted, not rewritten) and its row says why */
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-error\n") && has_row("next=stock why=aac-error own_fail=- misses=0 "),
          "finish after the in-session lowering: %s", mode_text());
    /* the next session of the same start (the file says stock now): never judged again */
    stream_session_check("wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-error\n"), "rewritten: %s", mode_text());
    /* no PLAYING 5 s after the first audio: stock in the session (the CMU then goes down: no finish) */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=21 resolved=1 aac_players=1 starts=0 wrapped=0 armed=1 offer=aac first=aac\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=21 resolved=1 aac_players=1 starts=1 wrapped=400 playing=0 start_ms=10 unit_ms=10 "
             "armed=1 offer=aac first=aac\n");
    stream_session_check("wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-not-playing\n"), "not playing: %s", mode_text());
    stream_session_end(1, 1, "wireless"); /* (the file was written before it: a CMU going down here loses nothing) */
    /* media pushed only to a player of unknown kind: stock in the session */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=22 resolved=1 aac_players=0 armed=1 offer=aac first=aac unknown_media_pushes=0\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=22 resolved=1 aac_players=0 armed=1 offer=aac first=aac unknown_media_pushes=900\n");
    stream_session_check("wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-unknown-player\n"), "unknown player: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* PCM rescued from the AAC-only sink is audible: not a broken session, judged at the session's end only */
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=23 resolved=1 advert=aac path=none rescued=0 armed=1 offer=aac first=aac\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=23 resolved=1 advert=aac path=pcm rescued=900 armed=1 offer=aac first=aac\n");
    stream_session_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "phone-pcm judged in the session: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "one PCM session lowered the mode: %s", mode_text());
    put(aac, "aacfix=1 pid=23 resolved=1 advert=aac path=pcm rescued=1000 armed=1 offer=aac first=aac\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=phone-pcm\n"), "phone-pcm after two sessions: %s", mode_text());
    /* a verdict of the live producer is a strike: the first keeps aac, the second (on another boot)
     * writes stock. The row names the verdict's reason and the evidence window. */
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=own own_pcm=1000 own_units=100 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=own own_pcm=1000 own_units=100 verdict=-\n");
    stream_verdict_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "verdict written with no verdict: %s", mode_text());
    put(aac, "aacfix=1 gen=4242 sess=1 advert=pcm path=none verdict=aac-dead verdict_why=own-noout "
             "win_units=235 win_out=0 verdict_ms=55555 switch=0\n");
    stream_verdict_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n") &&
          has_row("stream_verdict why=own-noout first_why=- strike=1 at=55555 session=wireless win_units=235 win_out=0"),
          "the first strike changed the mode or missed its row: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "the first strike was lifted: %s", mode_text());
    /* another boot, same producer generation: the second strike lowers the mode */
    put_strike("n=1 boot=boot-0 pcm=0\n"); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=pcm path=none verdict=aac-dead verdict_why=own-noout "
             "win_units=235 win_out=0 verdict_ms=55555 switch=0\n");
    stream_verdict_check("wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-dead\n"), "the second strike did not lower: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-dead\n"), "the end lifted the second strike: %s", mode_text());
    /* a wired session is judged the same way, with its own row label. The prior boot-3 verdict left a
     * durable n=2: the new aac mode implies the transition was completed, so start from a clean debt. */
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=own own_pcm=2048 own_units=100 verdict=- verdict_ms=0\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=pcm rescued=400 verdict=- verdict_ms=0\n");
    stream_session_check("wired");
    CHECK(!strcmp(mode_text(), "aac\n"), "phone-pcm judged in a wired session: %s", mode_text());
    stream_session_end(1, 1, "wired");
    CHECK(!strcmp(mode_text(), "aac\n") &&
          has_row("stream-aac gen=4242 sess=1 advert=aac path=pcm own_units=0 own_pcm=0 own_skip=0 own_first_ms=-1 "
                  "own_err=0 own_wait=0 rescued=400 resc_ok=0 resc_wait=0 switch=0 switch_why=- verdict=- "
                  "verdict_why=- offer_why=- session=wired"),
          "a wired PCM session was judged as phone-pcm: %s", mode_text());
    /* a stock start and a slot-unarmed start: the check changes nothing */
    put(mode, "aac\n");
    put(shim, "gen=x seq=1 ready=1 xml=stock stream=stock xml_why=mode-stock\n");
    put(aac, "aacfix=1 pid=24 resolved=1 aac_players=1 errors=0 armed=1\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=24 resolved=1 aac_players=1 errors=5 armed=1\n");
    stream_session_check("wireless");
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    put(aac, "aacfix=1 pid=24 resolved=1 aac_players=1 errors=5 armed=0 offer=stock first=-\n");
    stream_session_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "a stock or slot-unarmed start was judged: %s", mode_text());
    /* a healthy own-decoder session: the new row carries all seven fields and the mode stays aac */
    put(mode, "aac\n");
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    put(aac, "aacfix=1 pid=27 resolved=1 advert=aac path=none verdict=- verdict_ms=0\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=27 resolved=1 advert=aac path=own own_units=900 own_pcm=1843200 own_err=0 "
             "own_first_ms=22 rescued=0 switch=0 verdict=- verdict_ms=0 starts=1 wrapped=900 start_ms=1 playing=1 "
             "playing_ms=50\n");
    stream_session_check("wireless");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n") &&
          has_row("stream-aac gen=- sess=0 advert=aac path=own own_units=900 own_pcm=1843200 own_skip=0 own_first_ms=22 "
                  "own_err=0 own_wait=0 rescued=0 resc_ok=0 resc_wait=0 switch=0 switch_why=- verdict=- "
                  "verdict_why=- offer_why=- session=wireless"), "the healthy own-path row: %s", mode_text());
    printf("ok the in-session judgement: a broken AAC session writes stock at the minute sample (error, not playing, "
           "unknown player) with a stream_lowered row; the session's end keeps it and says why; phone-pcm, stock and "
           "slot-unarmed starts wait for the end\n");
}

/* The preload's real state lines, read through the daemon's state-file parser (not just constructed
 * structs): the row's media/aac_frames and the next mode must tell the truth for the own path. */
static void real_state_lines(void)
{
    char shim[512], aac[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    const char *mode = getenv("WAA_STREAM_MODE");
    static const struct { const char *what, *baseline, *line, *want_mode, *want_row; } cases[] = {
        {"own", "aacfix=1 pid=30 offer=aac advert=aac path=none verdict=-\n",
         "aacfix=1 pid=30 starts=0 wrapped=0 adts=0 errors=0 playing=0 offer=aac offer_why=- advert=aac "
                "path=own own_units=142 own_pcm=573440 own_skip=0 own_first_ms=122 own_err=0 own_wait=0 rescued=140 switch=0 "
                "verdict=- verdict_ms=0",
         "aac\n", "media=aac aac_frames=142 aac_err=0 aac_starts=- playing=- next=aac why=-"},
        {"pcm", "aacfix=1 pid=32 offer=aac advert=aac path=none verdict=-\n",
         "aacfix=1 pid=32 starts=0 wrapped=0 adts=0 errors=0 playing=0 offer=aac offer_why=- advert=aac "
                "path=pcm own_units=0 own_pcm=0 own_skip=0 own_first_ms=-1 own_err=0 own_wait=0 rescued=71 switch=0 "
                "verdict=- verdict_ms=0",
         "aac\n", "media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=aac why=-"},
        {"verdict", "aacfix=1 pid=33 offer=aac advert=aac path=none verdict=-\n",
         "aacfix=1 pid=33 starts=1 wrapped=4 adts=0 errors=0 playing=0 offer=aac offer_why=- advert=pcm "
                "path=none own_units=4 own_pcm=0 own_skip=0 own_first_ms=-1 own_err=1 own_wait=0 rescued=0 switch=0 "
                "verdict=aac-dead verdict_ms=123456",
         "aac\n", "next=aac why=-"},
        {"selftest", "aacfix=1 pid=34 offer=stock advert=stock path=none verdict=-\n",
         "aacfix=1 pid=34 starts=0 wrapped=0 adts=0 errors=0 playing=0 offer=stock offer_why=selftest "
                "advert=stock path=none own_units=0 own_pcm=0 own_skip=0 own_first_ms=-1 own_err=0 own_wait=3 rescued=0 "
                "switch=0 verdict=- verdict_ms=0",
         "aac\n", "next=aac why=selftest"},
    };
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        put(mode, "aac\n");
        /* the offer starts before this session's units arrive: the baseline line has the same aap_service
         * pid and no counts, so the real line below is this offer's delta, not a zero delta */
        put(aac, cases[i].baseline);
        stream_offer_start();
        put(aac, cases[i].line);
        stream_session_end(1, 1, "wireless");
        CHECK(!strcmp(mode_text(), cases[i].want_mode) && has_row(cases[i].want_row),
              "%s: mode=%s, no row %s", cases[i].what, mode_text(), cases[i].want_row);
        if (!strcmp(cases[i].what, "selftest"))
            CHECK(has_row("stream-aac gen=- sess=0 advert=stock path=none own_units=0 own_pcm=0 own_skip=0 own_first_ms=-1 "
                          "own_err=0 own_wait=3 rescued=0 resc_ok=0 resc_wait=0 switch=0 switch_why=- verdict=- "
                          "verdict_why=- offer_why=selftest session=wireless"),
                  "the refused offer's keys are missing from the stream-aac row");
    }
    printf("ok the preload's real state lines: own_pcm/own_units decide, rescued includes own-path PCM\n");
}

/* ---- SPEC2 strikes, phone-pcm, wired sessions and minute rows -------------------------------- */
static const char *strike_path(void) { return getenv("WAA_AAC_STRIKE"); }
static const char *flag_path(void)
{
    static char p[512];
    snprintf(p, sizeof p, "%s/strike-recorded", getenv("WAA_AAC_DIR"));
    return p;
}
static void put_strike(const char *text) { put(strike_path(), text); }
static const char *strike_text(void)
{
    static char buf[256];
    if (read_text(strike_path(), buf, sizeof buf) < 0) strcpy(buf, "(absent)");
    return buf;
}
static int has_row_count(const char *want, int n)
{
    char path[512], buf[65536];
    snprintf(path, sizeof path, "%s/daemon.log", getenv("WAA_STATE"));
    if (read_text(path, buf, sizeof buf) <= 0) return 0;
    int count = 0;
    for (char *p = buf; (p = strstr(p, want)); p += strlen(want)) count++;
    return count == n;
}
/* A verdict line of the LIVE producer (gen=4242, sess=1). The preload's key names are exact. */
#define VERDICT_LINE "aacfix=1 gen=4242 sess=1 offer=aac advert=pcm path=none own_units=235 own_pcm=0 " \
                     "own_first_ms=-1 own_err=1 resc_ok=0 resc_wait=0 verdict=aac-dead verdict_why=own-noout " \
                     "win_units=235 win_out=0 verdict_ms=55555 switch=0 start_ms=1 playing=1 playing_ms=2 armed=1 offer=aac"
#define HEALTHY_OWN "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=own own_units=142 own_pcm=573440 " \
                    "own_first_ms=122 own_err=0 resc_ok=140 resc_wait=0 verdict=- verdict_ms=0 switch=0 " \
                    "starts=1 wrapped=142 start_ms=1 playing=0 playing_ms=0 first_write_ms=150 armed=1 offer=aac"

static void strike_table(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    /* boot 1: a live verdict adds one strike, keeps mode aac, names the reason and the evidence */
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && strstr(strike_text(), "n=1") && strstr(strike_text(), "boot=boot-1") &&
          has_row("stream_verdict why=own-noout first_why=- strike=1 at=55555 session=wireless win_units=235 win_out=0"),
          "boot 1 verdict: mode=%s strike=%s", mode_text(), strike_text());
    /* a second verdict in the same boot is not a second strike (flag) */
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && strstr(strike_text(), "n=1") &&
          has_row_count("stream_verdict why=own-noout first_why=- strike=", 1), "two strikes in one boot: %s", strike_text());
    /* boot 2: a healthy own session clears the strike */
    stream_set_boot("boot-2");
    unlink(flag_path()); stream_set_boot("boot-2"); /* a new boot sees an absent tmpfs flag */
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, HEALTHY_OWN "\n");
    stream_session_end(1, 1, "wireless");
    CHECK(access(strike_path(), F_OK) && has_row("stream_strike cleared") && !strcmp(mode_text(), "aac\n"),
          "a healthy session did not clear the strike: %s", strike_text());
    /* boot 2 verdict after that clear (C11, adv17 fable N5): the boot's cleared n=1 of boot 1 counts, so
     * this is strike 2 of another boot (a fault that appears later in every session reaches 2) */
    unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-dead\n") && strstr(strike_text(), "n=2") &&
          strstr(strike_text(), "boot=boot-2"), "the cleared strike of this boot did not count: %s", strike_text());
    put_strike("n=1 boot=boot-2 pcm=0 why=own-noout\n"); /* the third boot below starts from one strike */
    /* a verdict on a THIRD boot: two strikes on different boots -> stock for the next start */
    stream_set_boot("boot-3");
    unlink(flag_path()); stream_set_boot("boot-3");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-dead\n") && strstr(strike_text(), "n=2") &&
          strstr(strike_text(), "why=own-noout") &&
          has_row("stream_verdict why=own-noout first_why=own-noout strike=2"),
          "the second strike did not lower the mode or name the first reason: %s / %s", mode_text(), strike_text());
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-dead\n"), "the end lifted the second strike: %s", mode_text());
    /* a stale gen (another aap_service) adds nothing */
    put_strike("n=0 boot=boot-2 pcm=0\n"); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=999 sess=1 advert=pcm path=none verdict=aac-dead verdict_why=not-routed "
             "win_units=235 win_out=0 verdict_ms=55555 switch=0\n");
    stream_verdict_check("wireless");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && strstr(strike_text(), "n=0") && !has_row("stream_verdict why=not-routed"),
          "a stale gen recorded a strike: %s / %s", mode_text(), strike_text());
    /* a daemon restart in the same boot finds the flag: no new strike */
    put_strike("n=1 boot=boot-2 pcm=0\n");
    put(flag_path(), "n=1\n");
    put(mode, "aac\n");
    put(aac, VERDICT_LINE "\n");
    stream_offer_start();
    stream_verdict_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && strstr(strike_text(), "n=1"), "a restart recorded again: %s", strike_text());
    /* a garbled strike file is the safe side: zero strikes, rewritten cleanly */
    stream_set_boot("boot-2");
    put_strike("this is not a strike line\n"); unlink(flag_path()); stream_set_boot("boot-2");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    CHECK(strstr(strike_text(), "n=1") && strstr(strike_text(), "boot=boot-2"),
          "a garbled strike file was not rewritten: %s", strike_text());
    printf("ok the strike rule: one per boot, two boots to lower, healthy clears, stale and restart do nothing, "
           "a garbled file is treated as zero\n");
}

static void pcm_and_wired(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    /* one wireless PCM session is not enough evidence of the phone's choice */
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=pcm own_units=0 own_pcm=0 rescued=71 resc_ok=71 "
             "verdict=- verdict_ms=0\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "one wireless PCM session lowered the mode: %s", mode_text());
    /* two in a row settle on PCM */
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=pcm own_units=0 own_pcm=0 rescued=72 resc_ok=72 "
             "verdict=- verdict_ms=0\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=phone-pcm\n"), "two wireless PCM sessions did not lower: %s", mode_text());
    /* two successful USB sessions never count as wireless connection misses (Codex A04): the shim's
     * aap_session=1 with activated=0 is passed as accepted=1/connected=0 by main.c:1274 */
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=own own_units=142 own_pcm=573440 resc_ok=140 verdict=-\n");
    stream_session_end(1, 0, "wired");
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=own own_units=142 own_pcm=573440 resc_ok=140 verdict=-\n");
    stream_session_end(1, 0, "wired");
    CHECK(!strcmp(mode_text(), "aac\n") && has_row("stream-aac gen=4242 sess=1 advert=aac path=own own_units=142 "
          "own_pcm=573440 own_skip=0 own_first_ms=-1 own_err=0 own_wait=0 rescued=0 resc_ok=140 resc_wait=0 switch=0 "
          "switch_why=- verdict=- verdict_why=- offer_why=- session=wired"),
          "two wired sessions became misses: %s", mode_text());
    printf("ok phone-pcm needs two wireless sessions; two wired sessions are not connection misses\n");
}

/* B01: PCM arrived at the AAC-only media sink, but the rescue player could not init/start, so
 * `rescued` and `resc_ok` stay 0: the old rule saw no vote at all and called the session "none".
 * `pcm_bytes` is incremented by the preload's PCM-into-AAC-sink hook BEFORE it tries the rescue
 * player (aacfix.c:964-969), so it is the arrival evidence. Two such wireless sessions in a row
 * must settle on phone-pcm and the summary row must call them PCM. */
static void pcm_arrival(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=none pcm_bytes=0 rescued=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=pcm pcm_bytes=2457600 rescued=0 resc_ok=0 "
             "own_units=0 wrapped=0 adts=0 starts=0 verdict=- verdict_ms=0\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n") &&
          has_row("stream mode=aac xml=derived media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=aac why=-"),
          "PCM arrival with no rescue player was not read as a PCM session: %s", mode_text());
    put(aac, "aacfix=1 pid=42 gen=4242 sess=2 advert=aac path=pcm pcm_bytes=4915200 rescued=0 resc_ok=0 "
             "own_units=0 wrapped=0 adts=0 starts=0 verdict=- verdict_ms=0\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=phone-pcm\n"), "two PCM-arrival sessions did not lower: %s", mode_text());
    printf("ok PCM at the AAC-only sink is a PCM session even when the rescue player never started\n");
}

/* B04: a cut after the self-test wrote its PASS marker but before the mode was replaced leaves a
 * current-build pass marker with stock why=selftest-timeout. The next start must finish it WITHOUT
 * another self-test, and say "repaired" only when the derived files are there too. */
static void pass_marker_repair(void)
{
    char inst[512], script[512], marker[256] = "", line[256];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(inst, sizeof inst, "%s", mode);
    char *slash = strrchr(inst, '/');
    if (slash) *slash = 0;
    snprintf(script, sizeof script, "%s/aac-selftest.sh", getenv("WAA_PAYLOAD_DIR"));
    put(script, "#!/bin/sh\necho 'fail why=error ms=1'\nexit 1\n"); /* must NOT run */
    snprintf(line, sizeof line, "pass ms=1530 bytes=581632 build=%s\n", build_id());
    put(getenv("WAA_SELFTEST"), line);
    put(mode, "stock\nwhy=selftest-timeout\n");
    /* F2 (adv17): the real derived files are several KB (the shim refuses one under 256 bytes); the
     * header test must not depend on the whole file fitting a small buffer. */
    char derived[512], body[4096];
    int k = snprintf(body, sizeof body, "<?xml version=\"1.0\"?>\n<!-- waa-derived mode=aac src-sha256=%064d "
                     "body-sha256=%064d -->\n", 0, 0);
    memset(body + k, 'x', 2400);
    strcpy(body + k + 2400, "\n<stream_media/>\n");
    snprintf(derived, sizeof derived, "%s/aap-ucp.aac.xml", getenv("WAA_PAYLOAD_DIR"));
    put(derived, body);
    snprintf(derived, sizeof derived, "%s/aap-plain.aac.xml", getenv("WAA_PAYLOAD_DIR"));
    put(derived, body);
    stream_selftest_start();
    stream_selftest_reap(1);
    read_text(getenv("WAA_SELFTEST"), marker, sizeof marker);
    CHECK(!strcmp(mode_text(), "aac\n") && !strncmp(marker, "pass ms=1530 bytes=581632", 25) &&
          has_row_count("stream_selftest_repair mode=aac next=start", 1) && !has_row("stream_selftest_result"),
          "the pass-marker repair re-tested or lied: %s / %s", mode_text(), marker);
    /* without the derived files the shim would serve stock: no repair, no "repaired" row */
    unlink(derived);
    put(mode, "stock\nwhy=selftest-timeout\n");
    put(getenv("WAA_SELFTEST"), line);
    stream_selftest_start();
    stream_selftest_reap(1);
    CHECK(!strcmp(mode_text(), "stock\nwhy=selftest-timeout\n") &&
          has_row_count("stream_selftest_repair mode=aac next=start", 1),
          "a repair without derived files was announced: %s", mode_text());
    printf("ok a cut pass-marker repair completes once, and only with the derived files present\n");
}

/* F11 at the MINUTE sample: the idle stock player's errors/unplayed/no-PLAYING and the minute check
 * itself must never lower a path-bearing own session, with own_pcm=0 (three units, then a gap) or a
 * cold decoder (no first PCM yet). Only a verdict/strike or phone-pcm may act on it. */
static void idle_minute(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    /* errors=9 is the idle stock AAC player after eight pauses; unplayed=1 and the 6 s gap would be
     * aac-not-playing in a pathless state. own_pcm=0 keeps the deficit from being health either. */
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=own starts=1 wrapped=3 errors=9 unplayed=1 "
             "playing=0 start_ms=1000 unit_ms=94000 playing_ms=0 now_ms=100000 own_units=3 own_pcm=0 "
             "first_write_ms=-1 verdict=- verdict_ms=0\n");
    stream_session_check("wireless");
    stream_minute_row("wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && !has_row("stream_lowered") && !has_row("aac-error"),
          "idle stock errors lowered the mode at the minute sample: %s", mode_text());
    /* a cold decoder at the minute sample: still path=own, no PCM, no verdict */
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=own starts=1 own_units=3 own_pcm=0 errors=1 "
             "unplayed=0 playing=0 verdict=- verdict_ms=0\n");
    stream_session_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && !has_row("stream_lowered"),
          "a cold decoder lowered the mode at the minute sample: %s", mode_text());
    printf("ok idle stock counters and a cold decoder never lower a path-bearing session at a minute\n");
}

/* B11 / Fable B3(1): on the car the daemon starts BEFORE aap_service, so /tmp/waa-aac does not exist
 * when the repair token is claimed. The daemon must create and validate the private 0700 directory
 * itself, then run the re-test, and must remove leftover *.new.<pid>.<n> write temps at startup. */
static void private_dir(void)
{
    char aac[512], shim[512], inst[512], script[512], marker[256] = "";
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(inst, sizeof inst, "%s", mode);
    char *slash = strrchr(inst, '/');
    if (slash) *slash = 0;
    snprintf(script, sizeof script, "%s/aac-selftest.sh", getenv("WAA_PAYLOAD_DIR"));
    put(script, "#!/bin/sh\necho 'pass ms=1530 bytes=581632'\nexit 0\n");
    char line[256];
    snprintf(line, sizeof line, "fail why=timeout ms=17000 build=%s\n", build_id());
    put(getenv("WAA_SELFTEST"), line);
    put(mode, "stock\nwhy=selftest-timeout\n");
    put(shim, "gen=x seq=1 ready=1 xml=stock stream=stock xml_why=mode-stock\n");
    /* leftover temps of an interrupted mode/strike write, plus one file that must survive */
    char t[1024];
    snprintf(t, sizeof t, "%s/stream-mode.new.123.1", inst); put(t, "x");
    snprintf(t, sizeof t, "%s/aac-strike.new.123.2", inst); put(t, "x");
    snprintf(t, sizeof t, "%s/keep.txt", inst); put(t, "keep");
    DIR *d = opendir(aac);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(t, sizeof t, "%s/%s", aac, e->d_name);
        unlink(t);
    }
    if (d) closedir(d);
    CHECK(!rmdir(aac), "the fixture's private directory could not be removed");
    stream_selftest_start();
    stream_selftest_reap(1);
    struct stat st;
    CHECK(!lstat(aac, &st) && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077),
          "the daemon did not create a private 0700 per-boot directory");
    read_text(getenv("WAA_SELFTEST"), marker, sizeof marker);
    CHECK(!strncmp(marker, "pass ms=1530 bytes=581632", 25) && !strcmp(mode_text(), "aac\n") &&
          has_row("stream_selftest_repair mode=aac next=start"),
          "the repair did not run with the directory absent: %s / %s", marker, mode_text());
    snprintf(t, sizeof t, "%s/stream-mode.new.123.1", inst);
    CHECK(access(t, F_OK), "leftover mode temp was not removed");
    snprintf(t, sizeof t, "%s/aac-strike.new.123.2", inst);
    CHECK(access(t, F_OK), "leftover strike temp was not removed");
    snprintf(t, sizeof t, "%s/keep.txt", inst);
    CHECK(!access(t, F_OK), "an unrelated file was removed");
    printf("ok the daemon makes its private directory, re-tests with it absent, and cleans write temps\n");
}

/* B10: the end-only path (no 1 s poll) records the second strike and lowers the mode. The canonical
 * reason is aac-dead; the specific verdict_why stays in the verdict row, not in the mode file. */
static void end_only_reason(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(flag_path());
    put_strike("n=1 boot=boot-0 pcm=0 why=own-noout\n");
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-dead\n") &&
          has_row("stream_verdict why=own-noout first_why=own-noout strike=2 at=55555 session=wireless"),
          "end-only verdict wrote the detailed reason into the mode file: %s", mode_text());
    printf("ok an end-only verdict keeps aac-dead in the mode and its detail in the verdict row\n");
}

/* B10: a power cut after the durable second strike but before the mode write leaves n=2 with mode aac.
 * The next daemon start must finish that transition with one row and no self-test re-run. */
static void startup_n2(void)
{
    char inst[512], script[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(inst, sizeof inst, "%s", mode);
    char *slash = strrchr(inst, '/');
    if (slash) *slash = 0;
    snprintf(script, sizeof script, "%s/aac-selftest.sh", getenv("WAA_PAYLOAD_DIR"));
    put(script, "#!/bin/sh\necho 'pass ms=1530 bytes=581632'\nexit 0\n");
    put_strike("n=2 boot=boot-0 pcm=0 why=own-noout\n");
    unlink(flag_path());
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    stream_selftest_start();
    stream_selftest_reap(1);
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-dead\n") &&
          has_row_count("stream_selftest_repair mode=stock why=aac-dead n=2", 1),
          "a durable n=2 was not completed at startup: %s", mode_text());
    printf("ok a durable n=2 with mode aac is completed once at daemon start\n");
}

/* B10: a failed strike write must not consume the per-boot flag; the verdict is retried after a backoff. */
static void strike_write_retry(void)
{
    char aac[512], shim[512], inst[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(inst, sizeof inst, "%s", mode);
    char *slash = strrchr(inst, '/');
    if (slash) *slash = 0;
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    setenv("WAA_WRITE_BACKOFF_MS", "20", 1);
    if (chmod(inst, 0500)) { printf("FAIL strike_write_retry: chmod\n"); fails++; return; }
    stream_verdict_check("wireless");
    CHECK(access(flag_path(), F_OK) && !strcmp(mode_text(), "aac\n"),
          "a failed strike write consumed the boot flag: %s", mode_text());
    chmod(inst, 0700);
    usleep(60000);
    stream_verdict_check("wireless");
    CHECK(!access(flag_path(), F_OK) && strstr(strike_text(), "n=1"),
          "a failed strike write was not retried: %s", strike_text());
    unsetenv("WAA_WRITE_BACKOFF_MS");
    printf("ok a failed strike write keeps the flag free and is retried after a backoff\n");
}

/* F4 (adv17 W): while a failed strike write is backed off, the 1 s poll makes no attempt and must not
 * write a `stream_verdict ... write=failed` row each second (a full or read-only flash). */
static void strike_fail_rows(void)
{
    char aac[512], shim[512], inst[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(inst, sizeof inst, "%s", mode);
    char *slash = strrchr(inst, '/');
    if (slash) *slash = 0;
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    setenv("WAA_WRITE_BACKOFF_MS", "60000", 1);
    if (chmod(inst, 0500)) { printf("FAIL strike_fail_rows: chmod\n"); fails++; return; }
    for (int i = 0; i < 20; i++)
        stream_verdict_check("wireless");
    chmod(inst, 0700);
    unsetenv("WAA_WRITE_BACKOFF_MS");
    /* C7: the failed attempt's verdict row is the full row with commit=fail (one row format) */
    CHECK(has_row_count("stream_strike write=failed", 1) && has_row_count(" stream_verdict ", 1) &&
          has_row("stream_verdict why=own-noout first_why=- strike=1 at=55555 session=wireless win_units=235 "
                  "win_out=0 own_nz=0 own_nz0=0 dev_nz=0 act_ms=0 gen=4242 sess=1 commit=fail"),
          "20 polls inside the backoff wrote more than one attempt's rows, or the failed row lacks its evidence");
    printf("ok F4: a backed-off strike write writes no row per poll\n");
}

/* B07: a partly recognisable but malformed strike line must read as ZERO strikes. Each case starts
 * with a current-boot verdict: if the file were kept, the stored other-boot n=1 would become strike 2
 * and write stock for good. A valid record is the control. */
static void malformed_strike(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    stream_set_boot("boot-1");
    static const struct { const char *what; const char *line; int valid; } cases[] = {
        {"no boot field", "n=2 pcm=0\n", 0},
        {"a question mark as boot id", "n=1 boot=? pcm=0\n", 0},
        {"a non-numeric pcm", "n=1 boot=boot-0 pcm=?\n", 0},
        {"a negative pcm", "n=1 boot=boot-0 pcm=-1\n", 0},
        {"a second line", "n=1 boot=boot-0 pcm=0\njunk\n", 0},
        {"a reason on a second line", "n=1 boot=boot-0 pcm=0\nwhy=own-noout\n", 0},
        {"a valid other-boot record", "n=1 boot=boot-0 pcm=0 why=own-noout\n", 1},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        unlink(strike_path()); unlink(flag_path());
        put_strike(cases[i].line);
        put(mode, "aac\n");
        put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
        stream_offer_start();
        put(aac, VERDICT_LINE "\n");
        stream_verdict_check("wireless");
        CHECK(!strcmp(mode_text(), cases[i].valid ? "stock\nwhy=aac-dead\n" : "aac\n") &&
              strstr(strike_text(), cases[i].valid ? "n=2" : "n=1"),
              "%s: mode=%s strike=%s", cases[i].what, mode_text(), strike_text());
    }
    printf("ok a malformed strike line reads as zero; a complete valid record is kept\n");
}

/* B08: a wired end must never add a derived-no-connect miss, even when the preload's state file is
 * unavailable (then the state reports no path and the old counter rules are active). The wireless
 * control with the same mode and no state must still count its second miss. */
static void miss_wired(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path()); unlink(aac);
    put(mode, "aac\nmisses=1\n");
    stream_session_end(1, 0, "wired");
    CHECK(!strcmp(mode_text(), "aac\nmisses=1\n") && !has_row("derived-no-connect"),
          "a wired end with no adapter state counted a miss: %s", mode_text());
    put(mode, "aac\nmisses=1 boot=boot-0\n");
    stream_session_end(1, 0, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=derived-no-connect\n"),
          "a wireless end with no adapter state did not count its miss: %s", mode_text());
    /* H8: the previous format (no boot id) is rewritten as one miss of this boot, not lowered */
    put(mode, "aac\nmisses=1\n");
    stream_session_end(1, 0, "wireless");
    CHECK(!strcmp(mode_text(), "aac\nmisses=1 boot=boot-1\n"), "a miss without a boot id lowered: %s", mode_text());
    printf("ok connection misses count wireless ends only, even with no adapter state\n");
}

/* B06: the phone-pcm run belongs to wireless sessions only. A wired healthy end used to unlink the
 * shared strike file (clearing both n and pcm) and a wired PCM end could add to or clear the run. */
static void wired_streak(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(flag_path());
    stream_set_boot("boot-1");
    put_strike("n=0 boot=boot-1 pcm=2\n");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, HEALTHY_OWN "\n");
    stream_session_end(1, 1, "wired");
    CHECK(strstr(strike_text(), "pcm=2") && !strcmp(mode_text(), "aac\n"),
          "a wired healthy end erased the wireless PCM run: %s / %s", strike_text(), mode_text());
    put_strike("n=1 boot=boot-1 pcm=2 why=own-noout\n"); unlink(flag_path());
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=pcm pcm_bytes=2457600 rescued=300 resc_ok=300 "
             "own_units=0 verdict=- verdict_ms=0\n");
    stream_session_end(1, 1, "wired");
    CHECK(strstr(strike_text(), "pcm=2") && !strcmp(mode_text(), "aac\n"),
          "a wired PCM end changed the wireless PCM run: %s / %s", strike_text(), mode_text());
    printf("ok a wired session leaves the wireless PCM run alone, healthy or PCM\n");
}

/* Codex A10 / Fable N5: one row then back off on a failed mode write, and unique temp names. */
static void write_failure(void)
{
    char aac[512], shim[512], inst[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(inst, sizeof inst, "%s", getenv("WAA_STREAM_MODE"));
    char dir[512];
    snprintf(dir, sizeof dir, "%s", mode);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    put(mode, "aac\n");
    put_strike("n=2 boot=boot-0 pcm=0 why=own-noout\n"); /* a durable second strike: the mode write is the one that fails */
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=pcm path=none verdict=aac-dead verdict_why=own-noout "
             "win_units=235 win_out=0 verdict_ms=55555 switch=0\n");
    if (chmod(dir, 0500)) { printf("FAIL write_failure: chmod\n"); fails++; return; }
    stream_verdict_check("wireless");
    stream_verdict_check("wireless"); /* one second has not passed: no second row, no second write */
    chmod(dir, 0700);
    CHECK(has_row_count("stream_mode_write_failed why=aac-dead", 1) && !strcmp(mode_text(), "aac\n"),
          "a failed mode write retried or spammed rows: %s", mode_text());
    /* a successful write uses a unique temp and leaves none behind (the parent and the re-run child
     * can both write a mode file: the child writes stock on fail or aac on a repair pass) */
    put(mode, "aac\n");
    stream_session_end(1, 1, "wireless");
    DIR *d = opendir(dir);
    struct dirent *e;
    int leftovers = 0;
    while (d && (e = readdir(d)))
        if (strstr(e->d_name, ".new.")) leftovers++;
    if (d) closedir(d);
    CHECK(!leftovers, "a mode-write temp file was left behind");
    printf("ok the failed mode write: one row and no per-second retry; unique temps leave nothing behind\n");
    (void)inst;
}

/* Fable S4: the path evidence must also be written at each minute sample, with SPEC2's keys. */
static void minute_rows(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac offer_why=- advert=aac path=own own_units=142 own_pcm=573440 "
             "own_first_ms=122 own_err=0 own_wait=0 rescued=140 resc_ok=140 resc_wait=0 own_drop=0 own_cpu_ms=1234 "
             "first_write_ms=150 switch_why=- verdict_why=- win_units=0 win_out=0 xrun=0 own_q_max=2 "
             "own_sched=1/0 own_aff=2 verdict=- verdict_ms=0 switch=0 start_ms=1 playing=0 "
             "ag200=5 ag300=4 ag500=3 ag700=2 ag1000=1 ag2000=0 "
             "zr200=1 zr300=0 zr500=0 zr700=0 zr1000=0 zr2000=7\n");
    stream_session_check("wireless");
    stream_minute_row("wireless"); /* main.c does both at each minute sample */
    /* the session histograms are omitted from the ordinary minute to fit the writer budget */
    CHECK(!has_row("stream-cush"), "unexpected minute histogram row");
    /* C4 (adv17 codex F6): the minute form leaves out the constants (switch=0 switch_why=-, own_wait; the
     * session's own_sched/own_aff stay on the early and end rows) and carries the CHANGING arrival
     * fields on stream-aac3 instead (stops rx pcm_bytes act_max own_fail pcm_vote) */
    CHECK(has_row("stream-aac gen=4242 sess=1 advert=aac path=own own_units=142 own_pcm=573440 own_skip=0 own_first_ms=122 "
                  "own_err=0 rescued=140 resc_ok=140 resc_wait=0 verdict=- "
                  "verdict_why=- offer_why=-\n") &&
          has_row("stream-aac2 gen=4242 sess=1 verdict_ms=0 own_drop=0 own_cpu_ms=1234 first_write_ms=150 win_units=0 win_out=0 "
                  "xrun=0 own_q_max=2 own_rebuild=0 stop_ms_max=0 dev_nz=0 own_nz=0 "
                   "idle_err=0\n") &&
          /* the arrival gaps are on the minute's agap row, not repeated on the minute stream-aac3 */
          has_row("stream-aac3 starts=0 stops=0 rx=0 aac_bytes=0 pcm_bytes=0 act_ms=-1 act_max=-1 own_fail=- "
                  "own_nz0=0 pcm_vote=0\n"),
          "no minute stream-aac row with every SPEC2 key");
    stream_minute_row("wireless");
    CHECK(count_rows(" stream-aac3 starts=") == 1, "unchanged minute repeated its receive counters");
    put(aac, "aacfix=1 gen=4242 sess=1 own_rx=1 own_fail=build\n");
    stream_minute_row("wireless");
    CHECK(count_rows(" stream-aac3 starts=") == 2 && has_row(" stops=0 rx=1 "),
          "changed minute lost its receive counters");
    put(aac, "aacfix=1 gen=4242 sess=2 own_rx=1 own_fail=build\n");
    stream_minute_row("wireless");
    CHECK(count_rows(" stream-aac3 starts=") == 3, "new producer session lacks a baseline");
    stream_offer_start();
    stream_minute_row("wired");
    CHECK(has_row("pcm_vote=0 session=wired\n"), "wired minute lost its session tag");
    unlink(mode);
    stream_minute_row("wired");
    stream_minute_row("wired");
    CHECK(count_rows(" stream-aac3 state=unavailable session=wired") == 1, "missing mode left stale counters");
    put(mode, "aac\n");
    stream_minute_row("wired");
    CHECK(count_rows("pcm_vote=0 session=wired\n") == 2, "returning mode did not restore counters");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "the minute row changed the mode: %s", mode_text());
    printf("ok the minute stream-aac row carries every SPEC2 key and does not judge the mode\n");
}

/* The storage design minute has continuous music. Use the same changed path fields
 * as its car workload and the producer's U7/L10 envelope (V3_MAX_BASE below). */
static void budget_music_minute(void)
{
    char path[512];
    snprintf(path, sizeof path, "%s/state", getenv("WAA_AAC_DIR"));
    put(getenv("WAA_STREAM_MODE"), "aac\n");
    put(path, "aacfix=1 pid=99999 gen=99999 sess=9999999 path=own advert=aac\n");
    stream_offer_start();
    stream_early_sample("wireless");
    put(path, "aacfix=1 pid=99999 gen=99999 sess=9999999 path=own advert=aac start_ms=1 "
              "own_units=9999999 own_pcm=9999999999 rescued=9999999 resc_ok=9999999 "
              "own_cpu_ms=9999999 own_q_max=9999999 dev_nz=9999999999 own_nz=9999999 "
              "starts=9999999 stops=9999999 own_rx=9999999 aac_bytes=9999999999 pcm_bytes=9999999999 "
              "act_ms=9999999999 act_max=9999999999 own_fail=own-stall own_nz0=9999999\n");
    stream_minute_row("wireless");
}

/* The daemon accepts older producer lines in a 4096-byte buffer. Exercise verdict and healthy states at the
 * reader limit with the longest words v3 can print.
 * pad_line() grows them to exactly 4088 bytes (an ignored extra key) plus the newline. */
#define V3_VERDICT_BASE \
    "aacfix=1 pid=4242 gen=4242 sess=1 starts=1 wrapped=235 errors=1 push_fail=0 oversize=0 no_config=0 " \
    "bad_config=0 pcm_media_players=0 pcm_media_pushes=0 aac_bytes=0 pcm_bytes=0 audio_ms=0 gap200=0 " \
    "gap1000=0 adts=0 push_wait=0 pcm_starts=0 slot_moved=0 reactivated=0 defaulted=0 " \
    "unknown_media_pushes=0 unplayed=0 own_units=235 own_pcm=0 own_err=1 own_first_ms=-1 rescued=0 " \
    "switch=0 verdict_ms=55555 start_ms=1 playing_ms=0 gap_max=0 gap_at=0 unit_ms=0 wait_run=0 " \
    "armed=1 offer=aac first=aac asc=- advert=pcm path=none verdict=aac-unknown-player playing=0 " \
    "resc_ok=0 resc_wait=0 own_drop=0 own_cpu_ms=12 first_write_ms=-1 switch_why=- verdict_why=- " \
    "win_units=235 win_out=0 advert_req=- own_rebuild=1 stop_ms_max=612 dev_nz=0 own_nz=0 " \
    "own_q_max=141 xrun=0 resolved=1 aac_players=1 configs=1 offer_why=- own_wait=0 " \
    "own_aff=0xffffffff own_sched=2/16>other>fail"
#define V3_HEALTHY_BASE \
    "aacfix=1 pid=4242 gen=4242 sess=1 starts=1 wrapped=142 errors=0 push_fail=0 oversize=0 no_config=0 " \
    "bad_config=0 pcm_media_players=0 pcm_media_pushes=0 aac_bytes=0 pcm_bytes=0 audio_ms=0 gap200=0 " \
    "gap1000=0 adts=0 push_wait=0 pcm_starts=0 slot_moved=0 reactivated=0 defaulted=0 " \
    "unknown_media_pushes=0 unplayed=0 own_units=142 own_pcm=573440 own_err=0 own_first_ms=122 rescued=0 " \
    "switch=0 verdict_ms=0 start_ms=1 playing_ms=0 gap_max=0 gap_at=0 unit_ms=0 wait_run=0 " \
    "armed=1 offer=aac first=aac asc=- advert=aac path=own verdict=- playing=0 " \
    "resc_ok=140 resc_wait=0 own_drop=0 own_cpu_ms=12 first_write_ms=-1 switch_why=- verdict_why=- " \
    "win_units=0 win_out=0 advert_req=- own_rebuild=0 stop_ms_max=612 dev_nz=140 own_nz=142 " \
    "own_q_max=2 xrun=0 resolved=1 aac_players=1 configs=1 offer_why=- own_wait=0 " \
    "own_aff=0xffffffff own_sched=2/16>other>fail"

/* c242069's real envelope: every U7 at 7 digits, every L10 at 10, the longest words and the new
 * Start key own_nz0. 1284 bytes plus LF, under the preload's 2048-byte formatter and the daemon's reader. */
#define V3_MAX_BASE \
    "aacfix=1 pid=99999 gen=99999 sess=9999999 starts=9999999 wrapped=9999999 errors=9999999 push_fail=9999999 " \
    "oversize=9999999 no_config=9999999 bad_config=9999999 pcm_media_players=9999999 pcm_media_pushes=9999999 " \
    "aac_bytes=9999999999 pcm_bytes=9999999999 audio_ms=9999999999 gap200=9999999 gap1000=9999999 adts=9999999 " \
    "push_wait=9999999 pcm_starts=9999999 slot_moved=9999999 reactivated=9999999 defaulted=9999999 " \
    "unknown_media_pushes=9999999 unplayed=9999999 own_units=9999999 own_pcm=9999999999 own_err=9999999 " \
    "own_first_ms=9999999999 rescued=9999999 switch=0 verdict_ms=9999999999 start_ms=9999999999 " \
    "playing_ms=9999999999 gap_max=9999999999 gap_at=9999999999 unit_ms=9999999999 wait_run=9999999 " \
    "armed=1 offer=aac first=aac asc=1122334455 advert=pcm path=none verdict=aac-unknown-player playing=9999999 " \
    "resc_ok=9999999 resc_wait=9999999 own_drop=9999999 own_skip=9999999 own_cpu_ms=9999999 " \
    "first_write_ms=9999999999 switch_why=- verdict_why=aac-unknown-player win_units=9999999 win_out=9999999999 " \
    "advert_req=- own_rebuild=9999999 own_fail=own-stall stop_ms_max=9999999999 dev_nz=9999999999 " \
    "own_nz=9999999 own_nz0=9999999 own_q_max=9999999 xrun=9999999 resolved=1 aac_players=9999999 configs=9999999 " \
    "offer_why=slot-unarmed own_wait=9999999 own_aff=0xffffffff own_sched=2/16>other>fail"

static void pad_line(const char *path, const char *base, size_t total)
{
    char line[4200];
    size_t n = strlen(base), pad = total - n;
    if (n > total - 5 || pad < 6) { printf("FAIL pad_line: base is %zu bytes\n", n); fails++; return; }
    memcpy(line, base, n);
    int k = snprintf(line + n, sizeof line - n, " pad=");
    size_t z = n + (size_t)k, x = pad - 5;
    for (size_t i = 0; i < x; i++) line[z + i] = 'x';
    line[z + x] = '\n';
    line[z + x + 1] = 0;
    put(path, line);
}

/* Items 1 and 2: a whole 4088-byte line must be read (a shorter reader rejects it whole), and every
 * word copied from it must hold v3's longest value: aac-unknown-player (18), 2/16>other>fail (15),
 * 0xffffffff (10). A truncated verdict must not read as another verdict or as no verdict at all. */
static void v3_state(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    pad_line(aac, V3_VERDICT_BASE, 4088);
    stream_verdict_check("wireless");
    CHECK(has_row("stream_verdict why=aac-unknown-player first_why=- strike=1 at=55555 session=wireless win_units=235 win_out=0"),
          "the 4088-byte v3 verdict line was ignored (no full verdict word / no state at all): %s", mode_text());
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("stream-aac gen=4242 sess=1 advert=pcm path=none own_units=235 own_pcm=0 own_skip=0 own_first_ms=-1 "
                  "own_err=1 own_wait=0 rescued=0 resc_ok=0 resc_wait=0 switch=0 switch_why=- "
                  "verdict=aac-unknown-player verdict_why=- offer_why=- session=wireless") &&
          has_row("stream-aac2 gen=4242 sess=1 verdict_ms=55555 own_drop=0 own_cpu_ms=12 first_write_ms=-1 "
                  "win_units=235 win_out=0 xrun=0 own_q_max=141 own_rebuild=1 stop_ms_max=612 dev_nz=0 own_nz=0 "
                  "own_sched=2/16>other>fail own_aff=0xffffffff idle_err=0 session=wireless"),
          "a v3 verdict word or path-evidence word was truncated in the rows");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    pad_line(aac, V3_HEALTHY_BASE, 4088);
    stream_minute_row("wireless");
    CHECK(has_row("stream-aac gen=4242 sess=1 advert=aac path=own own_units=142 own_pcm=573440 own_skip=0 own_first_ms=122 "
                  "own_err=0 rescued=0 resc_ok=140 resc_wait=0 verdict=- "
                  "verdict_why=- offer_why=-\n") &&
          has_row("stream-aac2 gen=4242 sess=1 verdict_ms=0 own_drop=0 own_cpu_ms=12 first_write_ms=-1 "
                  "win_units=0 win_out=0 xrun=0 own_q_max=2 own_rebuild=0 stop_ms_max=612 dev_nz=140 own_nz=142 "
                  "idle_err=0\n"),
          "a 4088-byte healthy v3 line produced no minute row with every key");
    /* Phase 4's decision stands in v3: aac-he is a strike like aac-dead/aac-unknown-player, recorded
     * under its own verdict_why, and one strike keeps the mode aac. */
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=aac-he verdict_why=he-aac "
             "win_units=141 win_out=0 verdict_ms=4321\n");
    stream_verdict_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n") &&
          has_row("stream_verdict why=he-aac first_why=- strike=1 at=4321 session=wireless win_units=141 win_out=0"),
          "aac-he was not kept as one strike: %s", mode_text());
    printf("ok the 4088-byte v3 line: every key read, the longest verdict and path words kept whole\n");
}

/* c242069's actual maximum-width state line: every value at U7/L10 width, every word at its longest,
 * 1293 bytes with the trailing x-pad. The 4096-byte reader and every word() buffer must still hold it,
 * and the two not-routed counters (own_nz / own_nz0) must survive on the verdict row. */
static void state_width_max(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    stream_set_boot("boot-1");
    setenv("WAA_AAP_PID", "99999", 1);
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=99999 gen=99999 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    pad_line(aac, V3_MAX_BASE, 1293);
    stream_verdict_check("wireless");
    CHECK(has_row("stream_verdict why=aac-unknown-player first_why=- strike=1 at=9999999999 session=wireless "
                  "win_units=9999999 win_out=9999999999 own_nz=9999999 own_nz0=9999999"),
          "the 1293-byte state line lost a word or a Start counter");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("verdict=aac-unknown-player") && has_row("own_sched=2/16>other>fail own_aff=0xffffffff") &&
          has_row("verdict_why=aac-unknown-player offer_why=slot-unarmed"),
          "the longest words were truncated on the end rows");
    unsetenv("WAA_AAP_PID");
    setenv("WAA_AAP_PID", "4242", 1);
    printf("ok the 1293-byte state line at maximum widths: every word and Start counter read whole\n");
}

/* Item 4: what clears a strike under v3. Both sides of every bound (141 units, half the DECODED-ELIGIBLE
 * units' PCM with own_drop subtracted, a rescue accept, no verdict, path=own). */
static void healthy_v3(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    static const struct { const char *what; const char *line; int clears; } cases[] = {
        {"140 units", "aacfix=1 gen=4242 sess=1 advert=aac path=own verdict=- own_units=140 own_pcm=286720 "
                      "own_drop=0 resc_ok=140\n", 0},
        {"141 units, PCM one byte short", "aacfix=1 gen=4242 sess=1 advert=aac path=own verdict=- own_units=141 "
                      "own_pcm=288767 own_drop=0 resc_ok=140\n", 0},
        {"141 units, PCM exactly half", "aacfix=1 gen=4242 sess=1 advert=aac path=own verdict=- own_units=141 "
                      "own_pcm=288768 own_drop=0 resc_ok=140 first_write_ms=150\n", 1},
        {"no first write to the media device", "aacfix=1 gen=4242 sess=1 advert=aac path=own verdict=- own_units=141 "
                      "own_pcm=288768 own_drop=0 resc_ok=140\n", 0},
        {"no rescue accept", "aacfix=1 gen=4242 sess=1 advert=aac path=own verdict=- own_units=141 "
                      "own_pcm=288768 own_drop=0 resc_ok=0 first_write_ms=150\n", 0},
        {"a verdict is never health", "aacfix=1 gen=4242 sess=1 advert=aac path=own verdict=aac-dead "
                      "verdict_why=own-noout own_units=141 own_pcm=288768 own_drop=0 resc_ok=140\n", 0},
        {"path=pcm is not the own path", "aacfix=1 gen=4242 sess=1 advert=aac path=pcm verdict=- "
                      "own_units=141 own_pcm=288768 own_drop=0 resc_ok=140\n", 0},
        {"185 accepted but unrouted units: no device write", "aacfix=1 gen=4242 sess=1 advert=aac path=own "
                       "verdict=- own_units=185 own_pcm=757760 own_drop=0 resc_ok=140 first_write_ms=-1\n", 0},
        {"141 fed, 160 dropped, one decoded buffer", "aacfix=1 gen=4242 sess=1 advert=aac path=own "
                       "verdict=- own_units=141 own_pcm=4096 own_drop=160 resc_ok=140 first_write_ms=150\n", 0},
        {"160 dropped but half of 141 units decoded: clear", "aacfix=1 gen=4242 sess=1 advert=aac path=own "
                      "verdict=- own_units=141 own_pcm=288768 own_drop=160 resc_ok=140 first_write_ms=150\n", 1},
        {"a decoder with a small fraction over many units is the preload's verdict", "aacfix=1 gen=4242 sess=1 "
                      "advert=aac path=own verdict=- own_units=1410 own_pcm=288768 own_drop=0 resc_ok=140 "
                      "first_write_ms=150\n", 1},
    };
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        put_strike("n=1 boot=boot-1 pcm=0\n"); unlink(flag_path());
        put(mode, "aac\n");
        put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
        stream_offer_start();
        put(aac, cases[i].line);
        stream_session_end(1, 1, "wireless");
        CHECK(!!access(strike_path(), F_OK) == (unsigned)cases[i].clears, "%s: strike file %s (expected %s): %s",
              cases[i].what, access(strike_path(), F_OK) ? "absent" : "present",
              cases[i].clears ? "cleared" : "kept", strike_text());
    }
    printf("ok v3 health: 141 units, half the eligible PCM, a rescue accept, no verdict, path=own\n");
}

/* adv16 opus-b exp/drv/run1: a full v3 line with C.* (lifetime) and S.* (per-session) keys. */
static void full_session_line(const char *path, unsigned sess, unsigned units, unsigned long long pcm,
                              unsigned rescued, unsigned resc_ok, unsigned cpu, unsigned long long dev_nz,
                              unsigned own_nz)
{
    char b[1600];
    snprintf(b, sizeof b,
        "aacfix=1 pid=4242 gen=4242 sess=%u starts=3 wrapped=0 errors=0 push_fail=0 oversize=0 no_config=0 "
        "bad_config=0 pcm_media_players=1 pcm_media_pushes=0 aac_bytes=0 pcm_bytes=0 audio_ms=0 gap200=0 "
        "gap1000=0 adts=0 push_wait=0 pcm_starts=0 slot_moved=0 reactivated=0 defaulted=1 "
        "unknown_media_pushes=0 unplayed=0 own_units=%u own_pcm=%llu own_err=0 own_first_ms=120 rescued=%u "
        "switch=0 verdict_ms=0 start_ms=900 playing_ms=0 gap_max=0 gap_at=0 unit_ms=901 wait_run=0 "
        "armed=1 offer=aac first=aac asc=1190 advert=aac path=own verdict=- playing=0 resc_ok=%u resc_wait=0 "
        "own_drop=0 own_cpu_ms=%u first_write_ms=150 switch_why=- verdict_why=- win_units=0 win_out=0 "
        "advert_req=- own_rebuild=0 stop_ms_max=600 dev_nz=%llu own_nz=%u own_q_max=3 xrun=0 resolved=1 "
        "aac_players=1 configs=1 offer_why=- own_wait=0 own_aff=0x3 own_sched=0/0\n",
        sess, units, pcm, rescued, resc_ok, cpu, dev_nz, own_nz);
    put(path, b);
}

static void session2(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    stream_set_boot("bootB");
    unlink(strike_path()); unlink(flag_path());
    put_strike("n=1 boot=bootA pcm=0\n");
    put(mode, "aac\n");
    full_session_line(aac, 0, 0, 0, 0, 0, 0, 0, 0);
    stream_offer_start();
    full_session_line(aac, 1, 3000, 3000ULL * 4096, 2900, 2900, 10, 5000, 100);
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("stream-aac gen=4242 sess=1 advert=aac path=own own_units=3000 own_pcm=12288000 own_skip=0 own_first_ms=120 "
                  "own_err=0 own_wait=0 rescued=2900 resc_ok=2900 resc_wait=0"), "session 1's keys");
    /* the same aap_service: the preload reset S.* but kept growing C.*. The daemon used to subtract the
     * previous session's S.* values, so session 2 showed resc_ok=0, own_cpu_ms=0, dev_nz=0, own_nz=0. */
    put_strike("n=1 boot=bootA pcm=0\n");
    stream_offer_start();
    full_session_line(aac, 2, 3600, 3600ULL * 4096, 3490, 590, 20, 4000, 100);
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("stream-aac gen=4242 sess=2 advert=aac path=own own_units=600 own_pcm=2457600 own_skip=0 own_first_ms=120 "
                  "own_err=0 own_wait=0 rescued=590 resc_ok=590 resc_wait=0") &&
          has_row("stream-aac2 gen=4242 sess=2 verdict_ms=0 own_drop=0 own_cpu_ms=20 first_write_ms=150 win_units=0 "
                  "win_out=0 xrun=0 own_q_max=3 own_rebuild=0 stop_ms_max=600 dev_nz=4000 own_nz=100"),
          "session 2 was read as a delta of the previous session's per-session keys");
    printf("ok session 2: per-session keys are absolute, lifetime C.* keys remain deltas\n");
}

/* D1: a drive normally ends with the CMU losing power: no session end runs. A healthy session must clear the
 * strike at the minute sample too, once, so a verdict on the next boot is only strike 1. */
static void minclear(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    /* boot 1: a verdict, no session end */
    stream_set_boot("boot-one");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    CHECK(strstr(strike_text(), "n=1") && strstr(strike_text(), "boot=boot-one"),
          "boot 1 did not record one strike: %s", strike_text());
    /* boot 2: a healthy session with only minute samples, then the daemon is killed (no end) */
    unlink(flag_path()); stream_set_boot("boot-two");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, HEALTHY_OWN "\n");
    stream_session_check("wireless");
    stream_minute_row("wireless");
    CHECK(access(strike_path(), F_OK) && has_row_count("stream_strike cleared", 1),
          "the minute sample did not clear the strike: %s", strike_text());
    stream_session_check("wireless");
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_strike cleared", 1), "more than one clear row for one strike");
    /* boot 3: the verdict is strike 1, not 2; the mode stays aac */
    unlink(flag_path()); stream_set_boot("boot-three");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && strstr(strike_text(), "n=1") &&
          strstr(strike_text(), "boot=boot-three"), "the minute-clear was not durable: %s / %s",
          mode_text(), strike_text());
    printf("ok the minute sample clears a healthy session's strike once, durably\n");
}

/* adv16 opus-b exp/drv/run2: a n=1 file whose boot field is over 40 characters is rewritten to zero, but the
 * caller used to keep the parsed n=1 and the long boot, so ONE verdict became strike 2 and wrote stock. */
static void damaged_strike(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(flag_path());
    put(mode, "aac\n");
    put_strike("n=1 boot=0123456789012345678901234567890123456789abcde pcm=0\n");
    stream_set_boot("bootX");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && strstr(strike_text(), "n=1") &&
          strstr(strike_text(), "boot=bootX") && !strstr(strike_text(), "abcde"),
          "the damaged boot field was kept as a strike: %s / %s", mode_text(), strike_text());
    printf("ok a damaged strike file starts at zero with this boot's id\n");
}

/* D6: phone-pcm is two wireless PCM sessions IN A ROW. An earlier PCM session's count must be forgotten when
 * a later wireless session carried AAC units, even when that session was not healthy enough to clear a strike. */
static void pcm_reset(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put_strike("n=0 boot=boot-1 pcm=1\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    /* AAC reached the sink, but too little PCM to be healthy: this must still break the PCM run */
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=own own_units=50 own_pcm=0 rescued=0 "
             "resc_ok=0 verdict=- verdict_ms=0\n");
    stream_session_end(1, 1, "wireless");
    CHECK(access(strike_path(), F_OK) || strstr(strike_text(), "pcm=0"),
          "AAC units did not reset the PCM run: %s", strike_text());
    CHECK(!strcmp(mode_text(), "aac\n"), "the AAC session lowered the mode: %s", mode_text());
    /* a PCM session after a fresh pcm=1 is still the second in a row: stock */
    put_strike("n=0 boot=boot-1 pcm=1\n"); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=pcm own_units=0 own_pcm=0 rescued=300 "
             "resc_ok=300 verdict=- verdict_ms=0\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=phone-pcm\n"), "two PCM sessions did not lower: %s", mode_text());
    printf("ok a wireless AAC session breaks the PCM run; two consecutive PCM sessions still settle on phone-pcm\n");
}

/* D7: once this boot has a strike, the 1 s verdict poll must not walk /proc on every remaining second. */
static void proc_cost(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    /* a private /proc with one live aap_service (pid 4242): no WAA_AAP_PID shortcut, so fresh_verdict must walk */
    char proc[512], pid_dir[576];
    snprintf(proc, sizeof proc, "%s/proc", getenv("WAA_STATE"));
    snprintf(pid_dir, sizeof pid_dir, "%s/4242", proc);
    mkdir(proc, 0700); mkdir(pid_dir, 0700);
    char comm[576];
    if (snprintf(comm, sizeof comm, "%s/comm", pid_dir) >= (int)sizeof comm) { fails++; return; }
    put(comm, "aap_service\n");
    setenv("WAA_PROC", proc, 1);
    unsetenv("WAA_AAP_PID");
    put_strike("n=0 boot=boot-1 pcm=0\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    g_proc_walks = 0;
    g_count_proc = 1;
    stream_verdict_check("wireless"); /* the first verdict checks the live producer and sets the flag */
    CHECK(g_proc_walks == 1, "the first verdict did not look up the live producer: %d", g_proc_walks);
    g_proc_walks = 0;
    for (int i = 0; i < 50; i++)
        stream_verdict_check("wireless"); /* the state still carries the same verdict */
    CHECK(g_proc_walks == 0, "the 1 s poll walked /proc %d times after the strike was recorded", g_proc_walks);
    CHECK(has_row_count("stream_verdict why=own-noout first_why=- strike=", 1), "a second strike was recorded in this boot");
    printf("ok the verdict poll stops walking /proc after this boot's strike (50 polls: %d walks)\n", g_proc_walks);
}

/* D10: aap_service restarts while the daemon keeps running. Its session numbers start again, so a verdict in
 * the new process's session 1 must not be compared with the old process's watched session 10. */
static void gen_change(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    /* the old process reached session 10: the daemon watches sess >= 10 */
    put(aac, "aacfix=1 gen=4242 sess=10 advert=aac path=none verdict=-\n");
    setenv("WAA_AAP_PID", "4242", 1);
    stream_offer_start();
    /* a new aap_service (new pid and gen) starts at session 1 and delivers a verdict there */
    put(aac, "aacfix=1 gen=5252 sess=1 advert=pcm path=none verdict=aac-dead verdict_why=own-noout "
             "win_units=235 win_out=0 verdict_ms=55555\n");
    setenv("WAA_AAP_PID", "5252", 1);
    stream_verdict_check("wireless");
    CHECK(strstr(strike_text(), "n=1") && !strcmp(mode_text(), "aac\n") &&
          has_row("stream_verdict why=own-noout first_why=- strike=1 at=55555 session=wireless"),
          "the new process's session 1 was taken for a stale verdict: %s / %s", strike_text(), mode_text());
    printf("ok a new aap_service generation restarts the watched session number\n");
}

/* D10a: the startup row says what strike record this boot inherited, including a reason carried from an
 * earlier boot and the old file with no why= field. */
static void startup_row(void)
{
    const char *mode = getenv("WAA_STREAM_MODE");
    char pass[256];
    snprintf(pass, sizeof pass, "pass ms=1 bytes=1 build=%s\n", build_id());
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(getenv("WAA_SELFTEST"), pass); /* a current-build marker: no child re-run in this row test */
    put_strike("n=1 boot=boot-0 pcm=2 why=own-stall\n");
    stream_set_boot("boot-1");
    stream_selftest_start();
    stream_selftest_reap(1);
    CHECK(has_row(" mode=aac why=- strike=1 pcm=2 strike_boot=other strike_why=own-stall"),
          "the startup row did not show the saved mode and the strike carried from another boot");
    /* a file written before why= existed stays valid, and an absent file is a clean zero */
    put_strike("n=1 boot=boot-1 pcm=0\n");
    put(mode, "aac\n"); put(getenv("WAA_SELFTEST"), pass);
    stream_selftest_start();
    stream_selftest_reap(1);
    CHECK(has_row(" mode=aac why=- strike=1 pcm=0 strike_boot=same strike_why=-"),
          "an old strike file without why= was rejected");
    unlink(strike_path());
    put(mode, "aac\n"); put(getenv("WAA_SELFTEST"), pass);
    stream_selftest_start();
    stream_selftest_reap(1);
    CHECK(has_row(" mode=aac why=- strike=0 pcm=0 strike_boot=none strike_why=-"),
          "an absent strike file was not shown as zero");
    put(mode, "stock\nwhy=selftest-error\n");
    stream_selftest_start();
    stream_selftest_reap(1);
    CHECK(has_row(" mode=stock why=selftest-error strike=0 pcm=0 strike_boot=none strike_why=-"),
          "the saved mode reason was not on the startup row");
    printf("ok the startup row carries the saved mode and reason and the strike record\n");
}

/* Fable B5: a verdict ignored as stale used to be silent: one row per session says why nothing was
 * recorded, then the same verdict of the live generation is recorded normally. */
static void stale_row(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=999 sess=7 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=999 sess=7 advert=pcm path=none verdict=aac-dead verdict_why=own-noout "
             "win_units=235 win_out=0 verdict_ms=55555 switch=0\n");
    stream_verdict_check("wireless");
    stream_verdict_check("wireless");
    CHECK(has_row_count("stream_verdict_stale gen=999 sess=7", 1) && !has_row("stream_verdict why=own-noout"),
          "a stale verdict was silent or repeated: %s", strike_text());
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    CHECK(strstr(strike_text(), "n=1") && has_row("stream_verdict why=own-noout first_why=- strike=1"),
          "the live verdict after the stale one was lost: %s", strike_text());
    printf("ok a stale verdict gets one row per session, then the live verdict is recorded\n");
}

/* H6: three rows that mislead. (a) the verdict is process-latched, so a later
 * session of the same aap_service must mark it `prev`; (b) starts/playing/waits
 * on the own path describe the idle stock player, not our decode; (c) a measured
 * 0 ms first-write/first-unit latency is 0, never -1. */
static void h6(void)
{
    char aac[512], shim[512], mode[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(mode, sizeof mode, "%s", getenv("WAA_STREAM_MODE"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own own_units=142 own_pcm=573440 "
             "starts=1 playing=1 push_wait=7 wait_run=3 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own own_units=142 own_pcm=573440 "
             "starts=1 playing=1 push_wait=7 wait_run=3 verdict=-\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("aac_starts=- playing=- next=aac"), "own path printed the idle stock player's starts/playing");
    CHECK(has_row("push_wait=- wait_run=-"), "own path printed the idle stock player's waits");
    /* a verdict created in session 1, still latched in session 2 of the process */
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=aac-dead verdict_why=own-noout "
             "verdict_ms=55555 win_units=235 win_out=0\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=aac-dead verdict_why=own-noout "
             "verdict_ms=55555 win_units=235 win_out=0\n");
    stream_verdict_check("wireless");
    stream_session_end(1, 1, "wireless");
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=none verdict=aac-dead verdict_why=own-noout "
             "verdict_ms=55555 win_units=235 win_out=0\n");
    stream_minute_row("wireless");
    CHECK(has_row("sess=2 advert=aac path=none own_units=0 own_pcm=0") &&
          has_row("verdict=prev verdict_why=own-noout offer_why=-\n"),
          "a verdict of an earlier session was not marked prev");
    /* a measured zero must stay zero */
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=own own_units=142 own_pcm=573440 "
             "first_write_ms=0 own_first_ms=0 verdict=-\n");
    stream_minute_row("wireless");
    /* (the minute form prints the fields that changed since the session's previous row) */
    CHECK(has_row(" first_write_ms=0 "), "a measured 0 ms first write became -1");
    CHECK(has_row(" own_first_ms=0 "), "a measured 0 ms first unit became -1");
    printf("ok H6: stale verdict=prev, own path hides stock counters, 0 ms stays 0\n");
}

/* H7: a phone-pcm session is voted at the FIRST minute sample, not only at an
 * orderly end. A drive that ends with a power cut must still leave the run count. */
static void h7(void)
{
    char aac[512], shim[512], mode[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(mode, sizeof mode, "%s", getenv("WAA_STREAM_MODE"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=pcm pcm_bytes=0 rescued=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=pcm pcm_bytes=2457600 rescued=300 verdict=-\n");
    stream_session_check("wireless");
    CHECK(strstr(strike_text(), "pcm=1"), "phone-pcm not counted at the minute: %s", strike_text());
    stream_session_check("wireless");
    CHECK(strstr(strike_text(), "pcm=1") && !strstr(strike_text(), "pcm=2"),
          "the same session was counted twice at two minutes: %s", strike_text());
    printf("ok H7: the phone-pcm run is durable at the first minute sample, once per session\n");
}

/* F3 (adv17 V): the END stream-aac row of a later session of the same aap_service must mark the
 * process-latched verdict `prev` too, not only its minute rows. */
static void prev_end(void)
{
    char aac[512], shim[512], mode[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(mode, sizeof mode, "%s", getenv("WAA_STREAM_MODE"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=aac-dead verdict_why=own-noout "
             "verdict_ms=55555 win_units=235 win_out=0\n");
    stream_verdict_check("wireless");
    stream_session_end(1, 1, "wireless");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=none verdict=aac-dead verdict_why=own-noout "
             "verdict_ms=55555 win_units=235 win_out=0\n");
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("sess=2 advert=aac path=none") &&
          has_row("verdict=prev verdict_why=own-noout offer_why=- session=wireless\n"),
          "the end row of session 2 did not mark the earlier verdict prev");
    printf("ok F3: the end row of a later session marks the latched verdict prev\n");
}

/* C11 (adv17 fable N5): a healthy minute clears the strike (D1), so a fault that appears LATER in each
 * session would give strike 1 on every boot and never 2. A verdict after a clear of the same boot counts
 * from the cleared record; a boot without a verdict leaves it cleared. */
static void clear_then_verdict(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(flag_path());
    put_strike("n=1 boot=boot-0 pcm=0 why=own-noout\n"); /* boot A's verdict */
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, HEALTHY_OWN "\n");
    stream_session_check("wireless"); /* a healthy minute: cleared */
    CHECK(access(strike_path(), F_OK) && has_row("stream_strike cleared"), "no clear: %s", strike_text());
    /* the control half first: with no verdict the record stays cleared */
    stream_session_check("wireless");
    CHECK(access(strike_path(), F_OK), "a healthy minute brought the record back: %s", strike_text());
    /* later in the session the fault appears: strike 2 of another boot */
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    CHECK(strstr(strike_text(), "n=2") && !strcmp(mode_text(), "stock\nwhy=aac-dead\n"),
          "a verdict after this boot's clear counted from zero: %s / %s", strike_text(), mode_text());
    printf("ok C11: a verdict after a same-boot clear counts from the cleared record\n");
}

/* G4 (adv17b codex D3): the remembered cleared strike belongs to the session whose healthy minute cleared
 * it. When that session ends, a LATER separate session's fault starts from nothing. */
static void clear_end_then_verdict(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(flag_path());
    put_strike("n=1 boot=boot-0 pcm=0 why=own-noout\n");
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, HEALTHY_OWN "\n");
    stream_session_check("wireless");
    CHECK(access(strike_path(), F_OK), "no clear: %s", strike_text());
    stream_session_end(1, 1, "wireless"); /* the healthy session ends */
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=none verdict=-\n");
    stream_offer_start();
    char line[600];
    snprintf(line, sizeof line, "%s\n", VERDICT_LINE);
    char *p = strstr(line, "sess=1");
    if (p) p[5] = '2';
    put(aac, line);
    stream_verdict_check("wireless");
    CHECK(strstr(strike_text(), "n=1 boot=boot-1") && !strcmp(mode_text(), "aac\n"),
          "a later session inherited the cleared strike: %s / %s", strike_text(), mode_text());
    printf("ok G4: a later session's fault starts from nothing after a healthy session ended\n");
}

/* H4 (adv17c codex C3/C5/C8, opus N1): a rename that is visible IS the write for every in-memory decision.
 * A failed directory fsync is one `stream_dirsync failed` row and a retry with the write backoff until it
 * succeeds (one `stream_dirsync ok` row); nothing is counted or written again. */
static void dir_sync_fail(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    /* (a) the mode writer: done, one row; a persistent error is not retried every tick (backoff) */
    put(mode, "aac\n");
    g_dir_fsync_fail = 1;
    int rc = mode_write(mode, "stock", 0, "x");
    int rc2 = mode_write(mode, "stock", 0, "y");
    CHECK(rc == 0 && rc2 == 0 && !strcmp(mode_text(), "stock\nwhy=y\n") &&
          has_row_count("stream_dirsync failed what=mode\n", 1), "a visible rename was not done (%d %d)", rc, rc2);
    int tries = g_dir_fsyncs;
    for (int i = 0; i < 10; i++)
        stream_verdict_check("wireless");
    CHECK(g_dir_fsyncs - tries <= 1, "%d directory fsyncs in ten ticks", g_dir_fsyncs - tries);
    g_dir_fsync_fail = 0;
    usleep(2100000); /* the first step of the write backoff (2 s) */
    setenv("WAA_WRITE_BACKOFF_MS", "1", 1);
    stream_verdict_check("wireless");
    stream_verdict_check("wireless");
    CHECK(has_row_count("stream_dirsync ok\n", 1), "the directory sync was not retried");
    /* (b) strike 2 with the directory fsync failing: committed at once (commit=ok, the flag, the lowering) */
    unlink(flag_path());
    put_strike("n=1 boot=boot-0 pcm=0 why=own-noout\n");
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    g_dir_fsync_fail = 1;
    stream_verdict_check("wireless");
    g_dir_fsync_fail = 0;
    CHECK(has_row_count("commit=ok", 1) && !has_row("commit=fail") && !access(flag_path(), F_OK) &&
          strstr(strike_text(), "n=2 boot=boot-1") && !strcmp(mode_text(), "stock\nwhy=aac-dead\n") &&
          has_row_count("stream_dirsync failed what=strike\n", 1),
          "a visible strike was not committed: %s / %s", strike_text(), mode_text());
    usleep(5000);
    stream_verdict_check("wireless");
    CHECK(has_row_count("commit=ok", 1) && has_row_count("stream_dirsync ok\n", 2), "the retry: %s", strike_text());
    stream_session_end(1, 1, "wireless");
    /* (c) a wireless clear: unlink done, directory fsync failed: cleared, and the session's memory stays */
    unlink(flag_path());
    put_strike("n=1 boot=boot-0 pcm=0 why=own-noout\n");
    stream_set_boot("boot-2");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, HEALTHY_OWN "\n");
    g_dir_fsync_fail = 1;
    stream_session_check("wireless");
    g_dir_fsync_fail = 0;
    CHECK(has_row_count("stream_strike cleared", 1) && !has_row("clear=failed") && access(strike_path(), F_OK),
          "the clear: %s", strike_text());
    put(aac, VERDICT_LINE "\n");
    stream_verdict_check("wireless");
    CHECK(strstr(strike_text(), "n=2 boot=boot-2"), "the memory of the clear was dropped: %s", strike_text());
    stream_session_end(1, 1, "wireless");
    /* (d) codex C3: the first PCM vote's rename lands, its directory fsync fails once: one vote, not two */
    unlink(strike_path()); unlink(flag_path());
    stream_set_boot("boot-3");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=none pcm_bytes=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=pcm pcm_bytes=2457600 rescued=300 verdict=-\n");
    g_dir_fsync_fail = 1;
    stream_session_check("wireless");
    g_dir_fsync_fail = 0;
    usleep(5000);
    stream_session_check("wireless");
    CHECK(strstr(strike_text(), "pcm=1") && !strcmp(mode_text(), "aac\n") && !has_row("stream_pcm_vote write=failed"),
          "one PCM vote counted twice in one session: %s / %s", strike_text(), mode_text());
    stream_session_end(1, 1, "wireless");
    CHECK(strstr(strike_text(), "pcm=1") && !strcmp(mode_text(), "aac\n"), "the end counted it again: %s", strike_text());
    /* (e) the END's second PCM vote and its lowering with the directory fsync failing: file and row agree */
    put_strike("n=0 boot=boot-3 pcm=1 why=-\n");
    put(mode, "aac\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=3 advert=aac path=pcm pcm_bytes=4915200 rescued=600 verdict=-\n");
    g_dir_fsync_fail = 1;
    stream_session_end(1, 1, "wireless");
    g_dir_fsync_fail = 0;
    CHECK(strstr(strike_text(), "pcm=2") && !strcmp(mode_text(), "stock\nwhy=phone-pcm\n") &&
          has_row("next=stock why=phone-pcm"), "the end row and the files disagree: %s / %s", strike_text(), mode_text());
    unsetenv("WAA_WRITE_BACKOFF_MS");
    printf("ok H4: a visible rename is the write; a failed directory fsync is one row and a backed-off retry\n");
}

/* G6 (adv17b codex D5): the END path's phone-pcm lowering follows the committed vote, as at the minute:
 * a denied second vote leaves pcm=1 AND mode aac, never pcm=1 beside stock why=phone-pcm. */
static void end_pcm_commit(void)
{
    char aac[512], shim[512], dir[512], strike[600];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(dir, sizeof dir, "%s/strike", getenv("WAA_STATE"));
    mkdir(dir, 0700);
    snprintf(strike, sizeof strike, "%s/aac-strike", dir);
    setenv("WAA_AAC_STRIKE", strike, 1);
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none pcm_bytes=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=pcm pcm_bytes=81920 rescued=10 verdict=-\n");
    stream_session_end(1, 1, "wireless");
    CHECK(strstr(strike_text(), "pcm=1"), "no first vote: %s", strike_text());
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=pcm pcm_bytes=163840 rescued=20 verdict=-\n");
    setenv("WAA_WRITE_BACKOFF_MS", "1", 1);
    chmod(dir, 0500);
    stream_session_end(1, 1, "wireless");
    chmod(dir, 0700);
    CHECK(strstr(strike_text(), "pcm=1") && !strcmp(mode_text(), "aac\n") && !has_row("why=phone-pcm"),
          "a denied second vote lowered: %s / %s", strike_text(), mode_text());
    usleep(5000);
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=3 advert=aac path=pcm pcm_bytes=245760 rescued=30 verdict=-\n");
    stream_session_end(1, 1, "wireless");
    CHECK(strstr(strike_text(), "pcm=2") && !strcmp(mode_text(), "stock\nwhy=phone-pcm\n") &&
          has_row("next=stock why=phone-pcm"), "the committed vote: %s / %s", strike_text(), mode_text());
    unsetenv("WAA_WRITE_BACKOFF_MS");
    printf("ok G6: the end lowers for phone-pcm only from the committed vote\n");
}

/* G7 (adv17b codex D6): a lowering newly committed outside an already synced batch gets one log sync: the
 * poll's retry after commit=fail, and a lowering first written at a session end. */
static void lowering_sync(void)
{
    char aac[512], shim[512], dir[512], strike[600], mdir[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(dir, sizeof dir, "%s/strike", getenv("WAA_STATE"));
    mkdir(dir, 0700);
    snprintf(strike, sizeof strike, "%s/aac-strike", dir);
    setenv("WAA_AAC_STRIKE", strike, 1);
    snprintf(mdir, sizeof mdir, "%s", mode);
    *strrchr(mdir, '/') = 0;
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(flag_path());
    put_strike("n=1 boot=boot-0 pcm=0 why=own-noout\n");
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    setenv("WAA_WRITE_BACKOFF_MS", "1", 1);
    chmod(mdir, 0500);
    stream_verdict_check("wireless");
    chmod(mdir, 0700);
    CHECK(has_row("commit=fail") && !strcmp(mode_text(), "aac\n"), "the fixture's mode write did not fail");
    usleep(5000);
    int before = g_log_syncs;
    stream_verdict_check("wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=aac-dead\n") && g_log_syncs == before + 1,
          "the retried lowering was not synced (%d syncs)", g_log_syncs - before);
    stream_session_end(1, 1, "wireless");
    /* a lowering first written at an end (two misses on two boots) */
    put(mode, "aac\nmisses=1 boot=boot-0\n");
    unlink(strike_path()); unlink(flag_path());
    put(aac, "aacfix=1 gen=4242 sess=2 offer=aac advert=aac path=none own_units=0 verdict=-\n");
    stream_offer_start();
    before = g_log_syncs;
    stream_session_end(1, 0, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=derived-no-connect\n") && g_log_syncs == before + 1,
          "the end's lowering was not synced (%d syncs)", g_log_syncs - before);
    unsetenv("WAA_WRITE_BACKOFF_MS");
    printf("ok G7: one sync after a lowering committed outside a synced batch\n");
}

/* C10 (adv17 fable F4): the verdict row carries numbers found on no other row and the 1 s poll writes it
 * between minute syncs: one sync of daemon.log follows it, so a power cut before the minute keeps it. */
static void verdict_sync(void)
{
    char aac[512], shim[512];
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(getenv("WAA_STREAM_MODE"), "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    int before = g_log_syncs;
    stream_verdict_check("wireless");
    CHECK(has_row("stream_verdict why=own-noout") && g_log_syncs == before + 1,
          "the verdict row was not synced (%d syncs)", g_log_syncs - before);
    stream_verdict_check("wireless"); /* recorded: no more rows, no more syncs */
    CHECK(g_log_syncs == before + 1, "a second sync without a row");
    printf("ok C10: one sync after the verdict row\n");
}

/* C9 (adv17 fable M1/F2): the preload publishes its state at the offer with path=none own_units=0, so
 * every aac start "reports a path". A wireless session accepted (TCP) but never CONNECTED must still count
 * a connection miss when no path is in use; two in a row lower the mode. A CONNECTED session between them
 * clears the count; a wired session never counts. */
static void miss_published(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none own_units=0 verdict=-\n");
    stream_set_boot("boot-1");
    stream_offer_start();
    stream_session_end(1, 0, "wireless");
    CHECK(!strcmp(mode_text(), "aac\nmisses=1 boot=boot-1\n"), "the first miss was not counted: %s", mode_text());
    stream_offer_start();
    stream_session_end(1, 1, "wireless"); /* CONNECTED: clears */
    CHECK(!strcmp(mode_text(), "aac\n"), "a connected session did not clear the misses: %s", mode_text());
    stream_offer_start();
    stream_session_end(1, 0, "wireless");
    stream_session_end(1, 0, "wired");
    CHECK(!strcmp(mode_text(), "aac\nmisses=1 boot=boot-1\n"), "a wired end changed the miss count: %s", mode_text());
    stream_set_boot("boot-2");
    stream_offer_start();
    stream_session_end(1, 0, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=derived-no-connect\n") && has_row("next=stock why=derived-no-connect"),
          "two accepted-never-connected sessions did not lower: %s", mode_text());
    printf("ok C9: connection misses count under a published path=none state\n");
}

/* G2 (adv17b codex D1, hy4 N-C9): ordinary losses must not lower. A miss counts at most once per boot,
 * and a CONNECTED wireless session clears the saved count when CONNECTED is seen, not at its end (a drive
 * ends with a power cut). */
static void miss_boots(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none own_units=0 verdict=-\n");
    /* two links lost right after the accept, in one boot */
    stream_set_boot("boot-1");
    stream_offer_start();
    stream_session_end(1, 0, "wireless");
    stream_offer_start();
    stream_session_end(1, 0, "wireless");
    CHECK(!strcmp(mode_text(), "aac\nmisses=1 boot=boot-1\n"), "two losses in one boot: %s", mode_text());
    /* a good drive on the next boot, ended by a power cut (no session end) */
    stream_set_boot("boot-2");
    stream_offer_start();
    stream_connected();
    CHECK(!strcmp(mode_text(), "aac\n"), "CONNECTED did not clear the miss at once: %s", mode_text());
    /* one loss on the boot after it */
    stream_set_boot("boot-3");
    stream_offer_start();
    stream_session_end(1, 0, "wireless");
    stream_session_end(1, 0, "wired");
    CHECK(!strcmp(mode_text(), "aac\nmisses=1 boot=boot-3\n"), "loss, good drive, loss: %s", mode_text());
    /* every attempt of the next boot fails too: two boots in a row without CONNECTED */
    stream_set_boot("boot-4");
    stream_offer_start();
    stream_session_end(1, 0, "wireless");
    CHECK(!strcmp(mode_text(), "stock\nwhy=derived-no-connect\n"), "two failed boots did not lower: %s", mode_text());
    printf("ok G2: a miss counts once per boot; CONNECTED clears it at once\n");
}

/* H5 (adv17c codex C4, opus N7): the miss clear at a wireless CONNECTED that fails (or falls inside a write
 * backoff) stays due and is retried at the following samples while the saved miss still matches. */
static void miss_clear_retry(void)
{
    char aac[512], shim[512], dir[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(dir, sizeof dir, "%s", mode);
    *strrchr(dir, '/') = 0;
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\nmisses=1 boot=boot-A\n");
    setenv("WAA_WRITE_BACKOFF_MS", "1", 1);
    /* boot B: CONNECTED, the clear's rename fails once; a healthy minute; a power cut */
    stream_set_boot("boot-B");
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none own_units=0 verdict=-\n");
    stream_offer_start();
    chmod(dir, 0500);
    stream_connected();
    chmod(dir, 0700);
    CHECK(!strcmp(mode_text(), "aac\nmisses=1 boot=boot-A\n"), "the fixture's clear did not fail: %s", mode_text());
    usleep(5000);
    put(aac, HEALTHY_OWN "\n");
    stream_session_check("wireless");
    stream_minute_row("wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "the failed clear was not retried at the minute: %s", mode_text());
    /* boot C: an ordinary loss is one miss of C, not a lowering */
    stream_set_boot("boot-C");
    put(aac, "aacfix=1 gen=4242 sess=2 offer=aac advert=aac path=none own_units=0 verdict=-\n");
    stream_offer_start();
    stream_session_end(1, 0, "wireless");
    CHECK(!strcmp(mode_text(), "aac\nmisses=1 boot=boot-C\n"), "loss, good drive with a failed clear, loss: %s",
          mode_text());
    unsetenv("WAA_WRITE_BACKOFF_MS");
    printf("ok H5: a failed CONNECTED clear is retried at the samples while the miss matches\n");
}

/* H9 (simplify review): when the adapter state cannot be read, the presence flags of the previous read
 * must not make own_first_ms / first_write_ms read 0 (measured) instead of -1 (unavailable). */
static void absent_state(void)
{
    char aac[512], shim[512];
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    put(getenv("WAA_STREAM_MODE"), "aac\n");
    put(aac, HEALTHY_OWN "\n");
    stream_offer_start();
    unlink(aac);
    stream_minute_row("wireless");
    CHECK(has_row("own_first_ms=-1 ") && has_row("first_write_ms=-1 ") && !has_row("own_first_ms=0 ") &&
          !has_row("first_write_ms=0 "), "stale presence flags read as measured zeros");
    printf("ok H9: an unreadable state reads its latencies as unavailable\n");
}

/* H13 (Fable S1, walkG2 e/f): boot A ends with one accepted-never-CONNECTED attempt; boot B's first attempt
 * fails too and lowers (derived-no-connect); a retry that CONNECTS in boot B, still an aac start, brings
 * aac back (memory only). No CONNECTED in B, or another boot: the lowering stays. */
static void connect_revoke(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    for (int c = 0; c < 3; c++) {
        put(mode, "aac\nmisses=1 boot=boot-A\n");
        stream_set_boot("boot-B");
        put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none own_units=0 verdict=-\n");
        stream_offer_start();
        stream_session_end(1, 0, "wireless");
        CHECK(!strcmp(mode_text(), "stock\nwhy=derived-no-connect\n"), "B's first loss did not lower: %s", mode_text());
        if (c == 2)
            stream_set_boot("boot-C");
        put(aac, "aacfix=1 gen=4242 sess=2 offer=aac advert=aac path=none own_units=0 verdict=-\n");
        stream_offer_start();
        if (c != 1)
            stream_connected();
        if (c == 0)
            CHECK(!strcmp(mode_text(), "aac\n") && has_row_count("stream_connect_revoked session=wireless", 1),
                  "a CONNECTED retry in the same boot kept stock: %s", mode_text());
        else
            CHECK(!strcmp(mode_text(), "stock\nwhy=derived-no-connect\n") &&
                  has_row_count("stream_connect_revoked", 1), "%s: %s", c == 1 ? "no CONNECTED" : "another boot",
                  mode_text());
        stream_session_end(1, c != 1, "wireless");
    }
    printf("ok H13: a CONNECTED retry in the same boot revokes a derived-no-connect lowering\n");
}

/* H14 (Fable N7): the shim refuses a mode file over 64 bytes (waa_shim.c, st_size > 64). The widest file
 * the daemon writes (two-digit misses and the longest boot id it keeps) must stay within it, and a boot id
 * longer than the printed one must still match itself (one miss per boot). */
static void mode_width(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    const char *longest = "0123456789abcdef0123456789abcdef0123456789abcde"; /* 47: g_boot's own limit */
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    struct stat st;
    mode_write_boot(mode, "aac", 99, longest, "-");
    CHECK(!stat(mode, &st) && st.st_size <= 64, "the widest mode file has %lld bytes", (long long)st.st_size);
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 offer=aac advert=aac path=none own_units=0 verdict=-\n");
    stream_set_boot(longest);
    stream_offer_start();
    stream_session_end(1, 0, "wireless");
    stream_offer_start();
    stream_session_end(1, 0, "wireless");
    CHECK(!strncmp(mode_text(), "aac\nmisses=1 boot=", 18), "two losses in one boot with a long id: %s", mode_text());
    printf("ok H14: the widest mode file fits the shim's 64 bytes\n");
}

/* Early rows and minute deltas share a carry-forward contract. Hold the real
 * writer clock still while spending key credit, then allow the next refill. */
static void exhaust_key_credit(void)
{
    while (note("finish reason=fill%0330d", 0)) {}
    while (note("finish")) {}
}
static void aac_refused(void)
{
    char aac[512], shim[512];
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    put(getenv("WAA_STREAM_MODE"), "aac\n");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own verdict=-\n");
    stream_offer_start();
    writer_clock = __real_wpp_now_ms();
    exhaust_key_credit();
    stream_early_sample("wireless");
    CHECK(!has_row("stream-aac gen=4242") && !has_row("stream-aac2 gen=4242"), "early rows unexpectedly admitted");
    writer_clock += 60000;
    stream_minute_row("wireless");
    CHECK(has_row(" stream-aac3 starts=") && has_row("stream-aac gen=4242 sess=1 advert=aac") &&
          has_row("stream-aac2 gen=4242 sess=1 verdict_ms="),
          "first admitted minute omitted fields from refused early rows");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own own_units=7 own_drop=3 own_rx=9 verdict=-\n");
    exhaust_key_credit();
    stream_minute_row("wireless");
    CHECK(!has_row("own_units=7") && !has_row("own_drop=3"), "changed values unexpectedly admitted");
    writer_clock += 60000;
    stream_minute_row("wireless");
    CHECK(has_row(" stops=0 rx=9 ") && has_row("stream-aac gen=4242 sess=1 own_units=7") &&
          has_row("stream-aac2 gen=4242 sess=1 own_drop=3"),
          "admitted delta omitted changes from a refused minute");
    stream_early_sample("wireless");
    stream_minute_row("wireless");
    CHECK(count_rows(" stream-aac3 starts=") == 2, "unchanged receive counters repeated after early sample");
    printf("ok first admitted AAC rows recover values from refused observations\n");
}

/* C7: a stream_stop row the writer refused (no credit) is not published: the count does not advance and
 * the minute's credit of six is not spent, so a later poll writes it. */
static void stop_refused(void)
{
    char aac[512], shim[512];
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(getenv("WAA_STREAM_MODE"), "aac\n");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own verdict=-\n");
    stream_offer_start();
    put_strike("n=1 boot=boot-1 pcm=0 why=own-noout\n"); put(flag_path(), "1\n"); /* no /proc walk */
    while (note("bca fill=xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"))
        ; /* the ordinary credit is spent */
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own verdict=- ls_n=1 ls_dur=1800 ls_act=7 "
             "ls_stop=12 ls_units=141 ls_nz0=5 ls_nz=140 ls_dev=2 ls_wait=3\n");
    stream_verdict_check("wireless");
    CHECK(!has_row("stream_stop gen=4242"), "the fixture did not exhaust the credit");
    sleep(7); /* 56 B/s: room for one ordinary row again */
    stream_verdict_check("wireless");
    CHECK(has_row_count("stream_stop gen=4242 sess=1 n=1 dur=1800", 1), "a refused stop row was never written");
    printf("ok C7: a refused stream_stop row is written at a later poll\n");
}

/* N1/G1: the stock receiver logs, at session start, which audio streams the phone set up: two adjacent Std
 * lines (evidence: the shape of the owner's car logs, q9bt/oem/all.log lines 11272-11273 and
 * q9bt/fable/oem-f7c4/all.log 12213-12214, private; the values here are invented). Guidance set up with no
 * media setup means the phone opened no media stream under the AAC-only advert. The daemon FOLLOWS the
 * live log from the offer on (G1). The stock logger (/jci/tools/process-log, fed by syslog-ng) appends in
 * chunks of up to 1 KiB; past 512 KiB it archives `log` into log_NNNN.tar.gz, advances count.bin and
 * removes `log`; the next chunk creates a new `log`. So a rotation cuts mid-line, the old file stays
 * readable through a held descriptor, and count.bin says how many rotations happened. oem_rotate() does
 * exactly that. */
#define SETUP_LINE(t, type) t " Std[] Info (: ) INF::ADSINK_CB::208::Setup callback for StreamType=AAP_AUDIO_STREAM_" \
                            type ". CodecType=1\n"
#define OTHER_LINE(t) t " Std[] Info (: ) INF::AC_PH_CB::289::Phone status callback called\n"
static char g_oem[512];
static void oem_count(unsigned n)
{
    char path[600];
    unsigned char b[4] = {(unsigned char)n, (unsigned char)(n >> 8), 0, 0};
    snprintf(path, sizeof path, "%s/count.bin", getenv("WAA_STATE"));
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(b, 1, 4, f); fclose(f); }
}
static unsigned g_oem_n;
static void oem_append(const char *text)
{
    int fd = open(g_oem, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd >= 0) { if (write(fd, text, strlen(text)) < 0) {} close(fd); }
}
/* process-log's order: archive, count.bin + steps, remove; the next chunk creates the new file */
static void oem_rotate(unsigned steps, const char *head)
{
    oem_count(g_oem_n += steps);
    unlink(g_oem);
    if (head) oem_append(head);
}
static void setup_session(const char *before_offer)
{
    char aac[512], shim[512];
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(g_oem, sizeof g_oem, "%s/log", getenv("WAA_STATE"));
    setenv("WAA_OEM_LOG", g_oem, 1);
    unlink(g_oem);
    oem_count(g_oem_n = 7);
    oem_append(OTHER_LINE("00:00:59.000"));
    oem_append(before_offer);
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(getenv("WAA_STREAM_MODE"), "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none own_units=0 verdict=-\n");
}
static void tick(void) { stream_verdict_check("wireless"); }
static const char *aac_state(void)
{
    static char p[512];
    snprintf(p, sizeof p, "%s/state", getenv("WAA_AAC_DIR"));
    return p;
}
static int lowered(void) { return !strcmp(mode_text(), "stock\nwhy=no-media-setup\n"); }
/* the shapes that must never lower: both Setups seen, in any timing or file */
static void setup_rows(void)
{
    /* (1) the ordinary pair */
    setup_session("");
    oem_append(OTHER_LINE("00:01:08.200") SETUP_LINE("00:01:08.233", "MEDIA") SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_early_sample("wireless");
    CHECK(has_row_count("stream_setup media=1 guidance=1 cov=ok session=wireless\n", 1) && !strcmp(mode_text(), "aac\n"),
          "media+guidance: %s", mode_text());
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup ", 1), "a second stream_setup row in one session");
    stream_session_end(1, 1, "wireless");
    /* (2) the q9BT shape: the pair, and the stock segment sealed 0.6 s later, mid-line, before any tick */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "MEDIA") SETUP_LINE("00:01:08.233", "GUIDANCE") "00:01:08.868 Std[] Info (: ) INF::AC_");
    oem_rotate(1, "PH_CB::289::Phone status callback called\n" OTHER_LINE("00:01:09.000"));
    oem_append(OTHER_LINE("00:01:20.000"));
    tick();
    stream_early_sample("wireless");
    CHECK(has_row_count("stream_setup media=1 guidance=1 cov=ok session=wireless\n", 2) && !strcmp(mode_text(), "aac\n"),
          "the pair sealed into the archive was lost: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (3) media at .999, guidance at the next .000 */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.999", "MEDIA") SETUP_LINE("00:01:09.000", "GUIDANCE"));
    tick();
    stream_early_sample("wireless");
    CHECK(has_row_count("stream_setup media=1 guidance=1 cov=ok session=wireless\n", 3) && !strcmp(mode_text(), "aac\n"),
          "a pair across a second boundary: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (4) guidance first, media 2 s later: the early sample right after the guidance waits */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.000", "GUIDANCE"));
    tick();
    stream_early_sample("wireless");
    CHECK(!has_row_count("stream_setup ", 4) && !strcmp(mode_text(), "aac\n"),
          "decided on a guidance line read moments ago: %s", mode_text());
    oem_append(SETUP_LINE("00:01:10.000", "MEDIA"));
    tick();
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup media=1 guidance=1 cov=ok session=wireless\n", 4) && !strcmp(mode_text(), "aac\n"),
          "media 2 s after guidance: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (5) media in the old file, a rotation, a new file that begins with the guidance line */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "MEDIA"));
    oem_rotate(1, SETUP_LINE("00:01:08.234", "GUIDANCE"));
    tick();
    stream_early_sample("wireless");
    CHECK(has_row_count("stream_setup media=1 guidance=1 cov=ok session=wireless\n", 5) && !strcmp(mode_text(), "aac\n"),
          "a new file beginning with guidance: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (6) an older session's guidance before this offer, this session's media after it */
    setup_session(SETUP_LINE("00:00:59.500", "GUIDANCE"));
    oem_append(SETUP_LINE("00:01:08.233", "MEDIA"));
    tick();
    stream_early_sample("wireless");
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup media=1 guidance=none cov=ok session=wireless\n", 1) && !strcmp(mode_text(), "aac\n"),
          "an older session's guidance decided: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (7) guidance only, but the preload saw media arrive (150 fed AAC units): the veto */
    setenv("WAA_SETUP_HOLD_MS", "0", 1);
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    put(aac_state(), "aacfix=1 gen=4242 sess=1 advert=aac path=own own_units=150 own_rx=150 own_pcm=614400 "
                     "starts=1 start_ms=5 verdict=-\n");
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup media=none guidance=1 cov=ok session=wireless\n", 1) && !strcmp(mode_text(), "aac\n"),
          "guidance only beside fed AAC units lowered: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    unsetenv("WAA_SETUP_HOLD_MS");
    printf("ok G1: the Setup lines are followed from the offer; no false lowering in seven shapes\n");
}
static void setup_late(void)
{
    /* (8) Fable: lines flushed between the early and the minute sample (023c1cab shape) */
    setup_session("");
    oem_append(OTHER_LINE("00:01:08.000"));
    tick();
    stream_early_sample("wireless");
    oem_append(SETUP_LINE("00:01:50.000", "MEDIA") SETUP_LINE("00:01:50.000", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup media=1 guidance=1 cov=ok session=wireless\n", 1), "late lines: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (9) the 1fd3515b shape: read at a tick, the segment sealed 7 s later, the next ticks go on */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "MEDIA") SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    oem_rotate(1, OTHER_LINE("00:01:15.600"));
    tick();
    stream_early_sample("wireless");
    CHECK(has_row_count("stream_setup media=1 guidance=1 cov=ok session=wireless\n", 2), "read then sealed");
    stream_session_end(1, 1, "wireless");
    /* (10) guidance alone, read moments before the minute: no decision before 5 s; media in a later batch
     * still counts */
    setup_session("");
    oem_append(SETUP_LINE("00:01:58.000", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup ", 2) && !strcmp(mode_text(), "aac\n"), "decided 0 s after the guidance");
    oem_append(SETUP_LINE("00:01:59.000", "MEDIA"));
    tick();
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup media=1 guidance=1 cov=ok session=wireless\n", 3) && !strcmp(mode_text(), "aac\n"),
          "media in a later batch: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (11) hy4 G1-R2: guidance alone, read moments before the first minute and nothing after it: no row at
     * that minute, the row and the lowering at the next one (the hold delays a minute decision once) */
    setenv("WAA_SETUP_HOLD_MS", "300", 1);
    setup_session("");
    oem_append(SETUP_LINE("00:01:58.000", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup ", 3) && !strcmp(mode_text(), "aac\n"), "decided on a young guidance line");
    usleep(400000);
    tick();
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup media=none guidance=1 cov=ok session=wireless\n", 1) && lowered(),
          "a guidance line young at the first minute was never decided: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    unsetenv("WAA_SETUP_HOLD_MS");
    printf("ok G1: late lines, a segment sealed after the read, and the 5 s hold\n");
}
/* the shapes that lower, and the ones whose coverage is not proven */
static void setup_lower(void)
{
    setenv("WAA_SETUP_HOLD_MS", "0", 1); /* the 5 s hold is setup_rows (10)'s business */
    /* (0) neither line in the early and two minute samples: no row yet (H11: n/a why=absent comes at the
     * third minute, setup_minutes), no change */
    setup_session("");
    oem_append(OTHER_LINE("00:01:08.000"));
    tick();
    stream_early_sample("wireless");
    stream_minute_row("wireless");
    stream_minute_row("wireless");
    CHECK(!has_row("stream_setup ") && !strcmp(mode_text(), "aac\n"), "neither: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (1) guidance only after a rotation (the guidance line itself split across the two files) */
    setup_session("");
    oem_append(OTHER_LINE("00:01:00.000") "00:01:08.233 Std[] Info (: ) INF::ADSINK_CB::208::Setup callback for St");
    tick();
    oem_rotate(1, "reamType=AAP_AUDIO_STREAM_GUIDANCE. CodecType=1\n" OTHER_LINE("00:01:08.300"));
    tick();
    stream_early_sample("wireless");
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup media=none guidance=1 cov=ok session=wireless\n", 1) && lowered() &&
          has_row("stream_lowered why=no-media-setup"), "guidance only across a rotation: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    CHECK(lowered() && has_row("next=stock why=no-media-setup"), "the end changed the mode: %s", mode_text());
    /* (2) truncation in place: continuity is not proven */
    setup_session("");
    oem_append(OTHER_LINE("00:01:00.000"));
    tick();
    if (truncate(g_oem, 0)) {}
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup n/a why=lost session=wireless\n", 1) && !strcmp(mode_text(), "aac\n"),
          "a truncated log lowered: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (3) two rotations between ticks (count.bin + 2): a whole file was never read */
    setup_session("");
    tick();
    oem_rotate(2, SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup n/a why=lost session=wireless\n", 2) && !strcmp(mode_text(), "aac\n"),
          "a skipped file lowered: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (4) the daemon joined a running session (its start, or a wired session already active) */
    setup_session("");
    stream_setup_joined();
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup n/a why=lost session=wireless\n", 3) && !strcmp(mode_text(), "aac\n"),
          "a session joined mid-way lowered: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* (5) a confirmed lowering whose mode write fails is retried at the next sample */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    char dir[512];
    snprintf(dir, sizeof dir, "%s", getenv("WAA_STREAM_MODE"));
    *strrchr(dir, '/') = 0;
    setenv("WAA_WRITE_BACKOFF_MS", "1", 1);
    chmod(dir, 0500);
    stream_minute_row("wireless");
    chmod(dir, 0700);
    CHECK(!strcmp(mode_text(), "aac\n") && has_row_count("stream_lowered why=no-media-setup", 1),
          "the fixture's write did not fail: %s", mode_text());
    usleep(5000);
    stream_minute_row("wireless");
    CHECK(lowered() && has_row_count("stream_lowered why=no-media-setup", 2), "the failed lowering was not retried: %s",
          mode_text());
    unsetenv("WAA_WRITE_BACKOFF_MS");
    stream_session_end(1, 1, "wireless");
    /* (6) Fable N1-C: a wired session (another phone on the cable) writes the row and never lowers */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_minute_row("wired");
    CHECK(has_row_count("stream_setup media=none guidance=1 cov=ok session=wired\n", 1) && !strcmp(mode_text(), "aac\n"),
          "a wired session lowered: %s", mode_text());
    stream_session_end(1, 1, "wired");
    printf("ok G1: guidance only lowers across a rotation; truncation, a skipped file, a joined session do not; a "
           "failed write is retried\n");
}

/* G1(g) (Fable): a phone that sets media up lazily. A no-media-setup lowering of THIS boot is revoked
 * when a wireless session of this boot then shows media arrival at the 1 s poll. */
static void setup_revoke(void)
{
    setenv("WAA_SETUP_HOLD_MS", "0", 1);
    stream_set_boot("boot-1");
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(lowered(), "not lowered: %s", mode_text());
    /* the same session: media arrives later */
    put(aac_state(), "aacfix=1 gen=4242 sess=1 advert=aac path=own own_rx=3 own_units=0 verdict=-\n");
    int syncs = g_log_syncs;
    tick();
    CHECK(!strcmp(mode_text(), "aac\n") && has_row_count("stream_setup_revoked session=wireless", 1) &&
          g_log_syncs > syncs, "not revoked in the session: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    CHECK(has_row("next=aac why=-"), "the end row still says lowered");
    /* a later session of the same boot: lowered, ended; the next session (mode stock) shows PCM arrival */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(lowered(), "not lowered again: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    put(aac_state(), "aacfix=1 gen=4242 sess=2 advert=aac path=none pcm_bytes=0 verdict=-\n");
    CHECK(stream_offer_start(), "the poll is not armed for a revocable lowering");
    put(aac_state(), "aacfix=1 gen=4242 sess=2 advert=aac path=pcm pcm_bytes=81920 rescued=10 verdict=-\n");
    tick();
    CHECK(!strcmp(mode_text(), "aac\n") && has_row_count("stream_setup_revoked session=wireless", 2),
          "not revoked in a later session: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* another boot: the lowering stays */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    stream_session_end(1, 1, "wireless");
    stream_set_boot("boot-2");
    put(aac_state(), "aacfix=1 gen=4242 sess=3 advert=aac path=none pcm_bytes=0 verdict=-\n");
    stream_offer_start();
    put(aac_state(), "aacfix=1 gen=4242 sess=3 advert=aac path=pcm pcm_bytes=81920 rescued=10 verdict=-\n");
    tick();
    CHECK(lowered() && has_row_count("stream_setup_revoked", 2), "revoked on another boot: %s", mode_text());
    printf("ok G1: a no-media-setup lowering is revoked by media arrival in the same boot\n");
}

/* H2 (adv17c codex C6): an offer can wait minutes for the phone and the stock log rotates every 17-64 s;
 * the Setup lines come seconds after the TCP accept. The follower restarts at the accept, so two rotations
 * between the offer and the accept do not lose the session's coverage. */
static void setup_accept(void)
{
    char chunk[12 * 1024 + 1];
    setenv("WAA_SETUP_HOLD_MS", "0", 1);
    memset(chunk, 'x', sizeof chunk - 1);
    chunk[sizeof chunk - 2] = '\n';
    chunk[sizeof chunk - 1] = 0;
    for (int with_media = 0; with_media < 2; with_media++) {
        stream_set_boot("boot-1");
        setup_session("");
        for (int t = 0; t < 50; t++) { /* 50 s at 12 KiB/s, two segments sealed, no tick before the accept */
            oem_append(chunk);
            if (t == 20 || t == 40)
                oem_rotate(1, NULL);
        }
        stream_accepted();
        if (with_media)
            oem_append(SETUP_LINE("00:02:00.233", "MEDIA"));
        oem_append(SETUP_LINE("00:02:00.233", "GUIDANCE"));
        tick();
        stream_early_sample("wireless");
        stream_minute_row("wireless");
        if (!with_media)
            CHECK(has_row_count("stream_setup media=none guidance=1 cov=ok session=wireless\n", 1) && lowered(),
                  "a guidance-only phone after a slow accept: %s", mode_text());
        else
            CHECK(has_row_count("stream_setup media=1 guidance=1 cov=ok session=wireless\n", 1) &&
                  !strcmp(mode_text(), "aac\n"), "the control with media: %s", mode_text());
        stream_session_end(1, 1, "wireless");
    }
    unsetenv("WAA_SETUP_HOLD_MS");
    printf("ok H2: the Setup follower restarts at the TCP accept\n");
}
/* H11 (hy4 G1-R2, Fable N4): the owner's sessions had the Setup lines up to 51.5 s after activation. With no
 * line read, the minute samples keep following, up to the third; then n/a why=absent. */
static void setup_minutes(void)
{
    setenv("WAA_SETUP_HOLD_MS", "0", 1);
    stream_set_boot("boot-1");
    setup_session("");
    tick();
    stream_early_sample("wireless");
    stream_minute_row("wireless");
    CHECK(!has_row("stream_setup ") && !strcmp(mode_text(), "aac\n"), "decided at the first minute with no line");
    oem_append(SETUP_LINE("00:02:10.000", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup media=none guidance=1 cov=ok session=wireless\n", 1) && lowered(),
          "guidance read after the first minute: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* neither line: n/a why=absent at the third minute sample, once */
    setup_session("");
    tick();
    stream_early_sample("wireless");
    stream_minute_row("wireless");
    stream_minute_row("wireless");
    CHECK(!has_row("stream_setup n/a"), "n/a before the third minute");
    stream_minute_row("wireless");
    stream_minute_row("wireless");
    CHECK(has_row_count("stream_setup n/a why=absent session=wireless\n", 1) && !strcmp(mode_text(), "aac\n"),
          "neither line in three minutes: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    unsetenv("WAA_SETUP_HOLD_MS");
    printf("ok H11: the minute samples keep following until a Setup line, up to the third\n");
}
/* H7 (adv17c codex C10): the log absent at the follower's start AND count.bin unreadable: the first file
 * found cannot be proven the first since the start (a file with the media line may have come and gone):
 * coverage lost. Opus S4: absent but the count readable still follows the new file. */
static void setup_unknown(void)
{
    char count[600];
    snprintf(count, sizeof count, "%s/count.bin", getenv("WAA_STATE"));
    setenv("WAA_SETUP_HOLD_MS", "0", 1);
    stream_set_boot("boot-1");
    for (int readable = 0; readable < 2; readable++) {
        setup_session("");
        unlink(g_oem);
        if (!readable)
            unlink(count);
        stream_offer_start();
        oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
        tick();
        stream_minute_row("wireless");
        if (!readable)
            CHECK(has_row_count("stream_setup n/a why=lost session=wireless\n", 1) && !strcmp(mode_text(), "aac\n"),
                  "an unproven first file decided: %s", mode_text());
        else
            CHECK(has_row_count("stream_setup media=none guidance=1 cov=ok session=wireless\n", 1) && lowered(),
                  "the log absent at the offer, the count readable: %s", mode_text());
        stream_session_end(1, 1, "wireless");
    }
    unsetenv("WAA_SETUP_HOLD_MS");
    printf("ok H7: unknown log and count at the follower's start fail closed\n");
}
/* H3 (adv17c codex C1): the media veto from the freshest state wherever a no-media-setup lowering is
 * retried or kept: a pending write is dropped when media arrived, and the END revokes a lowering of this
 * boot when the end state shows AAC-advert media. One failed read of the mode file does not disarm. */
static void setup_veto(void)
{
    char dir[512];
    snprintf(dir, sizeof dir, "%s", getenv("WAA_STREAM_MODE"));
    *strrchr(dir, '/') = 0;
    setenv("WAA_SETUP_HOLD_MS", "0", 1);
    setenv("WAA_WRITE_BACKOFF_MS", "1", 1);
    stream_set_boot("boot-1");
    /* (1) the lowering's mode write is denied; three AAC units arrive; polls; the end */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    chmod(dir, 0500);
    stream_minute_row("wireless");
    chmod(dir, 0700);
    CHECK(!strcmp(mode_text(), "aac\n"), "the fixture's write did not fail: %s", mode_text());
    put(aac_state(), "aacfix=1 gen=4242 sess=1 advert=aac path=own own_rx=3 own_units=3 verdict=-\n");
    usleep(5000);
    tick();
    tick();
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && !has_row("why=no-media-setup session=wireless\n") &&
          !has_row("next=stock why=no-media-setup"), "a pending lowering survived AAC units: %s", mode_text());
    /* (2) lowered; three AAC units after the last poll; the end */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(lowered(), "not lowered: %s", mode_text());
    put(aac_state(), "aacfix=1 gen=4242 sess=2 advert=aac path=own own_rx=3 own_units=3 verdict=-\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && has_row_count("stream_setup_revoked session=wireless", 1) &&
          !has_row("next=stock why=no-media-setup") && has_row("next=aac why=-"),
          "AAC units at the end kept the lowering: %s", mode_text());
    /* (3) lowered; one read of the mode file fails while media arrives; the next poll revokes */
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(lowered(), "not lowered: %s", mode_text());
    put(aac_state(), "aacfix=1 gen=4242 sess=3 advert=aac path=own own_rx=3 own_units=0 verdict=-\n");
    chmod(getenv("WAA_STREAM_MODE"), 0);
    tick();
    chmod(getenv("WAA_STREAM_MODE"), 0600);
    tick();
    CHECK(!strcmp(mode_text(), "aac\n") && has_row_count("stream_setup_revoked session=wireless", 2),
          "one failed read disarmed the revocation: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    unsetenv("WAA_WRITE_BACKOFF_MS");
    unsetenv("WAA_SETUP_HOLD_MS");
    printf("ok H3: the media veto from the freshest state at a retry and at the end; a failed read keeps it armed\n");
}
/* H1 (adv17c opus R1/S8, codex C7): only media arriving under an AAC-only advert revokes a no-media-setup
 * lowering; PCM played under the stock advert of a later session proves nothing about AAC media. */
static void revoke_advert(void)
{
    setenv("WAA_SETUP_HOLD_MS", "0", 1);
    stream_set_boot("boot-1");
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    stream_minute_row("wireless");
    CHECK(lowered(), "not lowered: %s", mode_text());
    stream_session_end(1, 1, "wireless");
    /* the next session of the boot is a stock start: the receiver advertises PCM and the phone plays it */
    put(aac_state(), "aacfix=1 gen=4242 sess=2 advert=stock path=none pcm_bytes=0 verdict=-\n");
    stream_offer_start();
    put(aac_state(), "aacfix=1 gen=4242 sess=2 advert=stock path=pcm pcm_bytes=81920 rescued=10 pcm_starts=1 verdict=-\n");
    tick();
    stream_session_end(1, 1, "wireless");
    CHECK(lowered() && !has_row("stream_setup_revoked"), "PCM under a stock advert revoked the lowering: %s", mode_text());
    /* control: the same boot, an AAC-only advert, AAC arrives: revoked */
    put(aac_state(), "aacfix=1 gen=4242 sess=3 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac_state(), "aacfix=1 gen=4242 sess=3 advert=aac path=own own_rx=3 own_units=3 verdict=-\n");
    tick();
    CHECK(!strcmp(mode_text(), "aac\n") && has_row_count("stream_setup_revoked session=wireless", 1),
          "AAC under the aac advert did not revoke: %s", mode_text());
    unsetenv("WAA_SETUP_HOLD_MS");
    printf("ok H1: only media under an AAC-only advert revokes a no-media-setup lowering\n");
}

/* H4 (adv17c codex C5, opus N1): a no-media-setup mode rename whose directory fsync fails is the lowering:
 * its stream_lowered row, g_lowered and the revocation all follow, and a later AAC arrival revokes it. */
static void dir_sync_setup(void)
{
    setenv("WAA_SETUP_HOLD_MS", "0", 1);
    setenv("WAA_WRITE_BACKOFF_MS", "1", 1);
    stream_set_boot("boot-1");
    setup_session("");
    oem_append(SETUP_LINE("00:01:08.233", "GUIDANCE"));
    tick();
    g_dir_fsync_fail = 1;
    stream_minute_row("wireless");
    g_dir_fsync_fail = 0;
    CHECK(lowered() && has_row_count("stream_lowered why=no-media-setup session=wireless", 1) &&
          has_row_count("stream_dirsync failed what=mode\n", 1), "the visible lowering was not done: %s", mode_text());
    usleep(5000);
    tick();
    stream_minute_row("wireless");
    CHECK(lowered() && has_row_count("stream_lowered why=no-media-setup", 1) && has_row_count("stream_dirsync ok\n", 1),
          "the directory retry: %s", mode_text());
    put(aac_state(), "aacfix=1 gen=4242 sess=1 advert=aac path=own own_rx=3 own_units=0 verdict=-\n");
    tick();
    CHECK(!strcmp(mode_text(), "aac\n") && has_row_count("stream_setup_revoked session=wireless", 1),
          "the lowering was not revocable: %s", mode_text());
    unsetenv("WAA_WRITE_BACKOFF_MS");
    unsetenv("WAA_SETUP_HOLD_MS");
    printf("ok H4: a no-media-setup lowering with a failed directory fsync is lowered and revocable\n");
}

/* C5 (adv17 codex F7): (a) a healthy clear whose unlink fails is not announced as a clear; (b) after
 * this boot's strike the 1 s poll does not re-read the durable strike file every second to see whether
 * a lowering is pending: once it found none, only a new strike write makes it look again. */
static void clear_and_poll(void)
{
    char aac[512], shim[512], dir[512], strike[600];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(dir, sizeof dir, "%s/strike", getenv("WAA_STATE"));
    mkdir(dir, 0700);
    snprintf(strike, sizeof strike, "%s/aac-strike", dir);
    setenv("WAA_AAC_STRIKE", strike, 1);
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(flag_path());
    put_strike("n=1 boot=boot-0 pcm=0 why=own-noout\n");
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, HEALTHY_OWN "\n");
    chmod(dir, 0500);
    stream_session_check("wireless");
    chmod(dir, 0700);
    CHECK(!has_row("stream_strike cleared") && strstr(strike_text(), "n=1"),
          "a failed clear was announced: %s", strike_text());
    /* (b) this boot's strike, then polls: one look, no more */
    unlink(strike_path()); unlink(flag_path());
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    put(aac, "aacfix=1 gen=4242 sess=2 offer=aac advert=pcm path=none own_units=235 verdict=aac-dead "
             "verdict_why=own-noout win_units=235 win_out=0 verdict_ms=55556\n");
    stream_verdict_check("wireless");
    CHECK(strstr(strike_text(), "n=1"), "no strike: %s", strike_text());
    stream_verdict_check("wireless");
    put_strike("garbage\n"); /* a read of the file from now on would show as an unreadable-reset row */
    for (int i = 0; i < 5; i++)
        stream_verdict_check("wireless");
    CHECK(!has_row("stream_strike unreadable"), "the poll re-read the strike file every second");
    printf("ok C5: a failed clear is not announced; the poll does not re-read the strike each second\n");
}

/* C3 (adv17 codex F3c): AAC that arrived (own_rx > 0) but was never fed (the first build failed,
 * own_units = 0) still shows the phone chose AAC: it breaks the phone-pcm run like fed units do. */
static void rx_breaks_pcm(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none pcm_bytes=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=pcm pcm_bytes=2457600 rescued=300 verdict=-\n");
    stream_session_end(1, 1, "wireless");
    CHECK(strstr(strike_text(), "pcm=1"), "no first vote: %s", strike_text());
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=own own_rx=1 own_units=0 own_fail=build "
             "pcm_bytes=2457600 rescued=300 verdict=-\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strstr(strike_text(), "pcm=1"), "AAC arrival did not break the PCM run: %s", strike_text());
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=3 advert=aac path=pcm pcm_bytes=4915200 rescued=600 verdict=-\n");
    stream_session_end(1, 1, "wireless");
    CHECK(!strcmp(mode_text(), "aac\n"), "two PCM sessions apart were joined: %s", mode_text());
    printf("ok C3: AAC arrival without a fed unit breaks the phone-pcm run\n");
}

/* G3 (adv17b codex D2, hy4 N-C3): AAC observed at a sample of a wireless session breaks the saved
 * phone-pcm run then, not only at an orderly end (a drive ends with a power cut). Decoder debt stays. */
static void rx_breaks_pcm_cut(void)
{
    char aac[512], shim[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    stream_set_boot("boot-1");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none pcm_bytes=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=pcm pcm_bytes=2457600 rescued=300 verdict=-\n");
    stream_session_check("wireless"); /* PCM drive, cut */
    CHECK(strstr(strike_text(), "pcm=1"), "no first vote: %s", strike_text());
    stream_set_boot("boot-2");
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=none pcm_bytes=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=own own_rx=1 own_units=0 own_fail=build verdict=-\n");
    stream_session_check("wireless"); /* AAC arrived, unfed; cut */
    CHECK(access(strike_path(), F_OK), "AAC at the minute did not break the PCM run: %s", strike_text());
    stream_set_boot("boot-3");
    put(aac, "aacfix=1 gen=4242 sess=3 advert=aac path=none pcm_bytes=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=3 advert=aac path=pcm pcm_bytes=2457600 rescued=300 verdict=-\n");
    stream_session_check("wireless");
    CHECK(!strcmp(mode_text(), "aac\n") && strstr(strike_text(), "pcm=1"), "two PCM drives apart were joined: %s / %s",
          mode_text(), strike_text());
    /* decoder debt survives; the early sample breaks the run too */
    put_strike("n=1 boot=boot-0 pcm=1 why=own-noout\n");
    stream_set_boot("boot-4");
    put(aac, "aacfix=1 gen=4242 sess=4 advert=aac path=none pcm_bytes=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=4 advert=aac path=own own_rx=60 own_units=60 verdict=-\n");
    stream_early_sample("wireless");
    CHECK(!strcmp(strike_text(), "n=1 boot=boot-0 pcm=0 why=own-noout\n"), "the early sample: %s", strike_text());
    printf("ok G3: AAC seen at a sample breaks the phone-pcm run, decoder debt kept\n");
}

/* C2 (adv17 codex F3b): at a session end only the second strike's write fails. The durable record still
 * says n=1, so nothing may lower the mode from the proposed count (it used to write `stock why=own-noout`,
 * the detailed reason, beside n=1). The one canonical verdict mode write is finish_lowering's aac-dead. */
static void end_strike_fail(void)
{
    char aac[512], shim[512], dir[512], strike[600];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(dir, sizeof dir, "%s/strike", getenv("WAA_STATE"));
    mkdir(dir, 0700);
    snprintf(strike, sizeof strike, "%s/aac-strike", dir);
    setenv("WAA_AAC_STRIKE", strike, 1);
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(flag_path());
    put_strike("n=1 boot=boot-0 pcm=0 why=own-noout\n");
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, VERDICT_LINE "\n");
    setenv("WAA_WRITE_BACKOFF_MS", "1", 1);
    chmod(dir, 0500);
    stream_session_end(1, 1, "wireless");
    chmod(dir, 0700);
    usleep(5000);
    CHECK(!strcmp(strike_text(), "n=1 boot=boot-0 pcm=0 why=own-noout\n"), "the strike changed: %s", strike_text());
    CHECK(!strcmp(mode_text(), "aac\n"), "a failed second strike lowered the mode: %s", mode_text());
    /* the write succeeds at the next end: the canonical reason */
    stream_session_end(1, 1, "wireless");
    CHECK(strstr(strike_text(), "n=2") && !strcmp(mode_text(), "stock\nwhy=aac-dead\n") &&
          has_row("next=stock why=aac-dead"),
          "the committed second strike did not lower with aac-dead: %s / %s", strike_text(), mode_text());
    unsetenv("WAA_WRITE_BACKOFF_MS");
    printf("ok C2: the end lowers from the committed strike count only, with the canonical reason\n");
}

/* C1 (adv17 codex F2): the repair pair can fail the other way round. (a) The re-run passes but its
 * marker write fails: the old timeout marker stays, so the mode must stay stock (an aac mode with a
 * non-pass marker makes the shim choose derived while the preload opens stock). (b) That mismatch
 * (mode aac, this build's non-pass marker) found at a start is reconciled by a re-test, not skipped. */
static void repair_pair(void)
{
    char script[512], dir[512], marker[600], line[256], got[256] = "";
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(dir, sizeof dir, "%s/marker", getenv("WAA_STATE"));
    mkdir(dir, 0700);
    snprintf(marker, sizeof marker, "%s/aac-selftest", dir);
    setenv("WAA_SELFTEST", marker, 1);
    snprintf(script, sizeof script, "%s/aac-selftest.sh", getenv("WAA_PAYLOAD_DIR"));
    /* the marker's directory turns read-only while the test runs: the marker write fails */
    put(script, "#!/bin/sh\nchmod 0500 \"${WAA_SELFTEST%/*}\"\necho 'pass ms=1530 bytes=581632'\nexit 0\n");
    snprintf(line, sizeof line, "fail why=timeout ms=17000 build=%s\n", build_id());
    put(marker, line);
    put(mode, "stock\nwhy=selftest-timeout\n");
    stream_selftest_start();
    stream_selftest_reap(1);
    chmod(dir, 0700);
    read_text(marker, got, sizeof got);
    CHECK(!strcmp(got, line), "the marker changed: %s", got);
    CHECK(!strcmp(mode_text(), "stock\nwhy=selftest-timeout\n") && !has_row("stream_selftest_repair mode=aac"),
          "a repair without its pass marker wrote aac: %s", mode_text());
    /* (b) the mismatched pair at the next start: a re-test settles it */
    put(script, "#!/bin/sh\necho 'pass ms=1530 bytes=581632'\nexit 0\n");
    put(mode, "aac\n");
    stream_selftest_start();
    stream_selftest_reap(1);
    read_text(marker, got, sizeof got);
    CHECK(!strncmp(got, "pass ms=1530 bytes=581632", 25) && !strcmp(mode_text(), "aac\n"),
          "mode aac with this build's timeout marker was not re-tested: %s / %s", got, mode_text());
    printf("ok C1: no aac without its pass marker; an aac mode with a non-pass marker is re-tested\n");
}

/* G9 (adv17b codex D8): a passing repair re-run whose mode write fails must not announce next=aac. */
static void repair_mode_fail(void)
{
    char script[512], dir[512], marker[600], line[1024], mdir[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(dir, sizeof dir, "%s/marker", getenv("WAA_STATE"));
    mkdir(dir, 0700);
    snprintf(marker, sizeof marker, "%s/aac-selftest", dir);
    setenv("WAA_SELFTEST", marker, 1);
    snprintf(mdir, sizeof mdir, "%s", mode);
    *strrchr(mdir, '/') = 0;
    snprintf(script, sizeof script, "%s/aac-selftest.sh", getenv("WAA_PAYLOAD_DIR"));
    /* the mode's directory turns read-only while the test runs: the aac write fails */
    snprintf(line, sizeof line, "#!/bin/sh\nchmod 0500 '%s'\necho 'pass ms=1530 bytes=581632'\nexit 0\n", mdir);
    put(script, line);
    snprintf(line, sizeof line, "fail why=timeout ms=17000 build=%s\n", build_id());
    put(marker, line);
    put(mode, "stock\nwhy=selftest-timeout\n");
    stream_selftest_start();
    stream_selftest_reap(1);
    chmod(mdir, 0700);
    CHECK(!strcmp(mode_text(), "stock\nwhy=selftest-timeout\n"), "the fixture's mode write did not fail: %s", mode_text());
    CHECK(has_row("stream_selftest_result pass") && !has_row("next=aac"), "next=aac without the mode write");
    printf("ok G9: next=aac only after the repair's mode write succeeded\n");
}

/* F1 (adv17 P): wireless PCM drives that each end with a power cut (the normal end of a drive). The
 * second one's minute sample makes the run durable at pcm=2: it must also lower the mode there, as the
 * orderly end would, or no later boot ever settles it. */
static void pcm_cut(void)
{
    char aac[512], shim[512], mode[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(mode, sizeof mode, "%s", getenv("WAA_STREAM_MODE"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    stream_set_boot("boot-1");
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=none pcm_bytes=0 rescued=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=1 advert=aac path=pcm pcm_bytes=2457600 rescued=300 verdict=-\n");
    stream_session_check("wireless"); /* the drive ends here with a power cut */
    CHECK(strstr(strike_text(), "pcm=1") && !strcmp(mode_text(), "aac\n"),
          "first PCM drive: %s / %s", strike_text(), mode_text());
    stream_set_boot("boot-2");
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=none pcm_bytes=2457600 rescued=300 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=2 advert=aac path=pcm pcm_bytes=4915200 rescued=600 verdict=-\n");
    stream_session_check("wireless");
    CHECK(strstr(strike_text(), "pcm=2") && !strcmp(mode_text(), "stock\nwhy=phone-pcm\n"),
          "the second cut PCM drive left pcm=2 with mode aac: %s / %s", strike_text(), mode_text());
    printf("ok F1: the second cut PCM drive lowers to phone-pcm at its minute sample\n");
}

/* F1 (adv17 P3): a durable pcm=2 with mode aac (a cut between the strike and the mode write, or an
 * older build). The minute vote of a third PCM session must not write pcm=3, which the reader treats
 * as damaged and resets, wiping the decoder strike of another boot with it. It finishes the lowering. */
static void pcm_three(void)
{
    char aac[512], shim[512], mode[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(mode, sizeof mode, "%s", getenv("WAA_STREAM_MODE"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(flag_path());
    put_strike("n=1 boot=boot-0 pcm=2 why=own-noout\n");
    put(mode, "aac\n");
    stream_set_boot("boot-3");
    put(aac, "aacfix=1 gen=4242 sess=3 advert=aac path=none pcm_bytes=0 rescued=0 verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 gen=4242 sess=3 advert=aac path=pcm pcm_bytes=2457600 rescued=300 verdict=-\n");
    stream_session_check("wireless");
    stream_session_check("wireless");
    CHECK(!has_row("stream_strike unreadable") && !strcmp(strike_text(), "n=1 boot=boot-0 pcm=2 why=own-noout\n"),
          "the minute vote overflowed the pcm run: %s", strike_text());
    CHECK(!strcmp(mode_text(), "stock\nwhy=phone-pcm\n") &&
          has_row_count("stream_selftest_repair mode=stock why=phone-pcm pcm=2", 1),
          "a durable pcm=2 with mode aac was not finished at the minute: %s", mode_text());
    printf("ok F1: a durable pcm=2 is never raised to 3 and is finished at the minute sample\n");
}

/* F1: the same durable pcm=2 with mode aac is finished at daemon start, like a durable n=2. */
static void pcm_start(void)
{
    char script[512];
    const char *mode = getenv("WAA_STREAM_MODE");
    snprintf(script, sizeof script, "%s/aac-selftest.sh", getenv("WAA_PAYLOAD_DIR"));
    put(script, "#!/bin/sh\necho 'pass ms=1530 bytes=581632'\nexit 0\n");
    put_strike("n=0 boot=boot-0 pcm=2 why=-\n");
    unlink(flag_path());
    stream_set_boot("boot-1");
    put(mode, "aac\n");
    stream_selftest_start();
    stream_selftest_reap(1);
    CHECK(!strcmp(mode_text(), "stock\nwhy=phone-pcm\n") &&
          has_row_count("stream_selftest_repair mode=stock why=phone-pcm pcm=2", 1),
          "a durable pcm=2 was not completed at startup: %s", mode_text());
    printf("ok F1: a durable pcm=2 with mode aac is completed once at daemon start\n");
}

/* H2/H3: one early sample per session writes the two AAC rows, the new third
 * row with the arrival evidence that used to be end-only, and the repair row
 * once. All three carry sample=early and reach flash before the extra sync. */
static void h23(void)
{
    char aac[512], shim[512], mode[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(mode, sizeof mode, "%s", getenv("WAA_STREAM_MODE"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own own_units=142 own_pcm=573440 "
             "aac_bytes=20000 pcm_bytes=100000 audio_ms=1000 gap200=1 gap1000=0 gap_max=420 gap_at=123456 "
             "start_ms=1000 starts=1 stops=0 own_rx=142 act_ms=7 act_max=7 pi=1 own_nz0=5 offer=aac armed=1 first=aac "
             "own_fail=- verdict=-\n");
    stream_early_sample("wireless");
    CHECK(has_row("stream-aac gen=4242 sess=1 advert=aac path=own own_units=142")
          && has_row("session=wireless sample=early"),
          "no early stream-aac row");
    CHECK(has_row("stream-aac2 gen=4242 sess=1 verdict_ms=0") && has_row("idle_err=0 session=wireless sample=early"), "no early stream-aac2 row");
    CHECK(has_row("stream-aac3 gen=4242 sess=1 starts=1 stops=0 rx=142 aac_bytes=20000 pcm_bytes=100000 "
                  "audio_ms=1000 gap200=1 gap1000=0 gap_max=420 gap_at=123456 act_ms=7 act_max=7 "
                  "own_fail=- own_nz0=5 pi=1 pcm_vote=0 sample=early session=wireless"),
          "no early third row with the arrival evidence");
    CHECK(has_row("stream-repair media_player=aac slot_moved=0 reactivated=0 armed=1 offer=aac first=aac "
                  "defaulted=0 asc=- unknown=0 sample=early"), "no early repair row");
    CHECK(!has_row("stream-cush"), "a histogram row for a state without histogram keys");
    /* The early row carries both session histograms. */
    char wide[2200];
    int n = snprintf(wide, sizeof wide, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own own_units=142 own_pcm=573440 "
             "start_ms=1000 starts=1 stops=0 own_rx=142 act_ms=7 act_max=7 pi=1 own_nz0=5 offer=aac armed=1 first=aac "
             "own_fail=- verdict=- "
             "ag200=5 ag300=4 ag500=3 ag700=2 ag1000=1 ag2000=0 zr200=1 zr300=0 zr500=0 zr700=0 zr1000=0 zr2000=7");
    /* Older preload states can exceed 2048 bytes; unlike the shim file
     * this is WAA_AAC_DIR/state. The end, minute and early readers share it. */
    memset(wide + n, ' ', 2104 - n);
    strcpy(wide + 2104, "\n");
    put(aac, wide);
    stream_early_sample("wireless");
    CHECK(has_row("stream-cush gen=4242 sess=1 ag=5/4/3/2/1/0 zr=1/0/0/0/0/7 sample=early session=wireless"), "no early histogram row");
    printf("ok H2/H3: the early sample carries all three rows with sample=early\n");
}

/* The first drive's fatal audio gap (cmu-20261124): it ended at a media push 341 ms after shim_ended, 207 ms
 * after the end read of the state, so session 1's end rows missed it and session 2's early row showed it as its
 * own (gap_max=4062 gap_at=2300655). One re-read about 2.5 s after the end (main.c) names it for the ENDED
 * session and moves the base, also when the next offer has already started. */
/* test_agap.py: the preload's gap file (gap_test's) read by the daemon twice (the second read prints nothing new);
 * lost: only its first record, then only its third, then the first of another process */
static void music_case(const char *file, int miss)
{
    /* Real reader and writer; synthetic history per patches/wl12xx_diag.s (WTR2/WSH1).
       One successful peer completion per bin. Time advances in 10 s reads, just
       as radio_ten_seconds does, past the end of the 90 s startup eligibility. */
    char node[512], path[512], text[16384];
    const char *root = getenv("WAA_DIR");
    snprintf(node, sizeof node, "%s/ieee80211/phy0/wl12xx/txdiag_v2", root);
    snprintf(path, sizeof path, "%s/gaps", getenv("WAA_AAC_DIR"));
    setenv("WAA_IEEE80211_SYS", root, 1);
    writer_clock = 60000;
    swin_accept(writer_clock, 1);
    swin_active(writer_clock);
    for (; writer_clock <= 300000; writer_clock += 10000) {
        if (miss && (writer_clock == 240000 || writer_clock == 250000))
            continue;
        uint32_t w[34 + 32 * 12] = {0};
        memcpy(w, "WTR2", 4);
        w[2] = (uint32_t)(writer_clock / 10);
        memcpy(w + 33, "WSH1", 4);
        for (unsigned i = 0; i < 32; i++) {
            unsigned bin = w[2] / 64 - i, k = 34 + (bin % 32) * 12;
            w[k] = bin + 1;
            w[k + 1] = 1;
            w[k + 4] = bin + 1; /* status serial, offset zero, peer awake */
            w[k + 5] = bin * 64;
            w[k + 7] = UINT32_MAX;
        }
        FILE *fp = fopen(node, "wb");
        if (!fp || fwrite(w, sizeof w, 1, fp) != 1 || fclose(fp)) abort();
        fwr_begin_pass(0);
        if (writer_clock == 60000)
            fwr_session_start(root, "phy0");
        else
            fwr_diag_sample(writer_clock);
        swin_tick(NULL);
    }
    writer_clock = 300000;
    CHECK(fwr_history_until() == writer_clock, "no diagnostic snapshot");
    if (read_text(file, text, sizeof text) <= 0) abort();
    put(path, text);
    stream_gap_rows();
    stream_gap_rows();
    swin_end();
    swin_flush();
    fwr_session_end();
    swin_exit();
}
static void agap_case(const char *file, int lost)
{
    char path[512], text[16384], *line[16];
    unsigned n = 0;
    snprintf(path, sizeof path, "%s/gaps", getenv("WAA_AAC_DIR"));
    if (read_text(file, text, sizeof text) <= 0) { printf("FAIL agap: no %s\n", file); fails++; return; }
    if (!lost) {
        put(path, text);
        stream_gap_rows();
        int before = count_rows(" agap ");
        stream_gap_rows();
        CHECK(count_rows(" agap ") == before, "agap: a second read printed records again");
        return;
    }
    for (char *save, *l = strtok_r(text, "\n", &save); l && n < 16; l = strtok_r(NULL, "\n", &save)) line[n++] = l;
    CHECK(n >= 4, "agap lost: %u lines", n);
    if (n < 4) return;
    char out[4096];
    snprintf(out, sizeof out, "gaps=1 pid=4242 rseq=1\n%s\n", line[1]);
    put(path, out);
    stream_gap_rows();
    snprintf(out, sizeof out, "gaps=1 pid=4242 rseq=3\n%s\n", line[3]);
    put(path, out);
    stream_gap_rows();
    snprintf(out, sizeof out, "gaps=1 pid=4243 rseq=1\n%s\n", line[1]);
    put(path, out);
    stream_gap_rows();
}

static void late_gap(void)
{
    char aac[512], shim[512], mode[512], line[1024], want[256];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(mode, sizeof mode, "%s", getenv("WAA_STREAM_MODE"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    const char *own = "aacfix=1 pid=42 gen=4242 advert=aac path=own own_units=142 own_pcm=573440 start_ms=1000 "
                      "starts=1 own_rx=142 offer=aac armed=1 first=aac own_fail=- verdict=-";
    long long old_at = (long long)wpp_now_ms() - 50000;
    snprintf(line, sizeof line, "%s sess=1 gap_max=1748 gap_at=%lld\n", own, old_at);
    put(aac, line);
    stream_offer_start();
    /* an end with nothing after its read: no late row */
    stream_session_end(1, 1, "wireless");
    usleep(2000);
    stream_end_reread();
    CHECK(!has_row("stream_late_gap"), "a late row without a later gap");
    /* the next offer starts, then the ended session's gap ends after its end read */
    stream_offer_start();
    stream_session_end(1, 1, "wireless");
    stream_offer_start(); /* the next session's offer before the re-read (a quick redial) */
    usleep(2000);
    long long late_at = (long long)wpp_now_ms();
    snprintf(line, sizeof line, "%s sess=1 gap_max=4062 gap_at=%lld\n", own, late_at);
    put(aac, line);
    stream_end_reread();
    snprintf(want, sizeof want, "stream_late_gap gen=4242 sess=1 gap_max=4062 gap_at=%lld after_ms=", late_at);
    CHECK(has_row(want) && has_row(" session=wireless\n"), "no late row for the ended session's gap");
    stream_end_reread(); /* one re-read per end */
    CHECK(count_rows("stream_late_gap") == 1, "a second late row");
    /* the next session (the preload keeps the gap until its next media player) does not show it as its own */
    snprintf(line, sizeof line, "%s sess=2 gap_max=4062 gap_at=%lld\n", own, late_at);
    put(aac, line);
    stream_early_sample("wireless");
    CHECK(has_row("stream-aac3 gen=4242 sess=2 starts=0 stops=0 rx=142 aac_bytes=0 pcm_bytes=0 audio_ms=0 gap200=0 "
                  "gap1000=0 gap_max=0 gap_at=0 "), "the next session's early row showed the late gap as its own");
    /* a re-read that finds another session's state names nothing */
    stream_session_end(1, 1, "wireless");
    usleep(2000);
    snprintf(line, sizeof line, "%s sess=3 gap_max=900 gap_at=%lld\n", own, (long long)wpp_now_ms());
    put(aac, line);
    stream_end_reread();
    CHECK(!has_row("stream_late_gap gen=4242 sess=3"), "a late row from the next session's state");
    printf("ok the late gap: one re-read after the end names the ended session's gap that ended after the end read; "
           "the next session does not show it\n");
}

/* H4: finished Starts are published by the 1 s poll even after this boot's
 * strike; the poll stops walking /proc then, but keeps reading the state. */
static void h4(void)
{
    char aac[512], shim[512], mode[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(mode, sizeof mode, "%s", getenv("WAA_STREAM_MODE"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own verdict=-\n");
    stream_offer_start();
    /* a strike recorded this boot must not stop the stop-row poll */
    put_strike("n=1 boot=boot-1 pcm=0 why=own-noout\n"); put(flag_path(), "1\n");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own verdict=- ls_n=2 ls_dur=1800 ls_act=7 "
             "ls_stop=12 ls_units=141 ls_nz0=5 ls_nz=140 ls_dev=2 ls_wait=3\n");
    stream_verdict_check("wireless");
    CHECK(has_row("stream_stop gen=4242 sess=1 n=2 dur=1800 act_ms=7 stop_ms=12 units=141 "
                  "own_nz0=5 own_nz=140 dev_nz=2 resc_wait=3 ag=-1/-1/-1/-1/-1/-1 "
                  "zr=-1/-1/-1/-1/-1/-1 session=wireless"),
          "no stop row after the strike (older preload without histograms)");
    /* the same count at the next poll writes nothing; a jump writes one row with the new n */
    stream_verdict_check("wireless");
    CHECK(has_row_count("stream_stop gen=4242 sess=1", 1), "a finished Start was reported twice");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=own verdict=- ls_n=4 ls_dur=1900 ls_act=8 "
             "ls_stop=13 ls_units=142 ls_nz0=6 ls_nz=141 ls_dev=3 ls_wait=4 "
             "ag200=9 ag300=8 ag500=7 ag700=6 ag1000=5 ag2000=4 "
             "zr200=3 zr300=2 zr500=1 zr700=0 zr1000=0 zr2000=1\n");
    stream_verdict_check("wireless");
    CHECK(has_row_count("stream_stop gen=4242 sess=1", 2) && has_row("stream_stop gen=4242 sess=1 n=4"),
          "a jump in finished Starts did not advance the row");
    CHECK(has_row("resc_wait=4 ag=9/8/7/6/5/4 zr=3/2/1/0/0/1 session=wireless"),
          "session histograms missing from the stop row");
    /* the phone reconnects in the same boot: the state still shows the earlier session until the next
     * one opens. Its last Start is not reported again, and the next session counts from nothing. */
    stream_offer_start();
    stream_verdict_check("wireless");
    CHECK(has_row_count("stream_stop gen=4242 sess=1", 2), "the earlier session's Start was reported again");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=2 advert=aac path=own verdict=- ls_n=1 ls_dur=900 ls_act=9 "
             "ls_stop=14 ls_units=40 ls_nz0=7 ls_nz=39 ls_dev=4 ls_wait=0\n");
    stream_verdict_check("wireless");
    CHECK(has_row("stream_stop gen=4242 sess=2 n=1 dur=900"), "the next session's first finished Start has no row");
    printf("ok H4: finished Starts are read at the poll even after this boot's strike\n");
}

/* H5: the verdict row carries the device/activation evidence and the result
 * of the strike + mode write; a boot that finishes a carried n=2 writes one. */
static void h5(void)
{
    char aac[512], shim[512], mode[512];
    snprintf(shim, sizeof shim, "%s/state", getenv("WAA_DIR"));
    snprintf(aac, sizeof aac, "%s/state", getenv("WAA_AAC_DIR"));
    snprintf(mode, sizeof mode, "%s", getenv("WAA_STREAM_MODE"));
    put(shim, "gen=x seq=1 ready=1 xml=derived stream=aac xml_why=ok\n");
    unlink(strike_path()); unlink(flag_path());
    put(mode, "aac\n");
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=none verdict=-\n");
    stream_offer_start();
    put(aac, "aacfix=1 pid=42 gen=4242 sess=1 advert=aac path=none verdict=aac-dead verdict_why=own-noout "
             "verdict_ms=55555 win_units=235 win_out=0 own_nz=5 own_nz0=140 dev_nz=0 act_ms=7\n");
    stream_verdict_check("wireless");
    CHECK(has_row("stream_verdict why=own-noout first_why=- strike=1 at=55555 session=wireless "
                  "win_units=235 win_out=0 own_nz=5 own_nz0=140 dev_nz=0 act_ms=7 gen=4242 sess=1 commit=ok"),
          "the verdict row lacks the device/activation evidence or the write result");
    printf("ok H5: the verdict row names its evidence and its write result\n");
}

int main(int argc, char **argv)
{
    struct record r;
    memset(&r, 0, sizeof r);
    if (storage_open(&r)) { printf("FAIL storage_open\n"); return 1; }
    stream_set_boot(NULL);
    if (argc > 1 && !strcmp(argv[1], "repair"))
        repair_rows();
    else if (argc > 1 && !strcmp(argv[1], "session"))
        session_rows();
    else if (argc > 1 && !strcmp(argv[1], "real"))
        real_state_lines();
    else if (argc > 1 && !strcmp(argv[1], "strike"))
        strike_table();
    else if (argc > 1 && !strcmp(argv[1], "aacrefused"))
        aac_refused();
    else if (argc > 1 && !strcmp(argv[1], "budget-minute"))
        budget_music_minute();
    else if (argc > 1 && !strcmp(argv[1], "minute"))
        minute_rows();
    else if (argc > 1 && !strcmp(argv[1], "v3"))
        v3_state();
    else if (argc > 1 && !strcmp(argv[1], "healthy"))
        healthy_v3();
    else if (argc > 1 && !strcmp(argv[1], "writefail"))
        write_failure();
    else if (argc > 1 && !strcmp(argv[1], "pcmarrival"))
        pcm_arrival();
    else if (argc > 1 && !strcmp(argv[1], "wiredstreak"))
        wired_streak();
    else if (argc > 1 && !strcmp(argv[1], "misswired"))
        miss_wired();
    else if (argc > 1 && !strcmp(argv[1], "malformed"))
        malformed_strike();
    else if (argc > 1 && !strcmp(argv[1], "endonly"))
        end_only_reason();
    else if (argc > 1 && !strcmp(argv[1], "startupn2"))
        startup_n2();
    else if (argc > 1 && !strcmp(argv[1], "strikefail"))
        strike_write_retry();
    else if (argc > 1 && !strcmp(argv[1], "privatedir"))
        private_dir();
    else if (argc > 1 && !strcmp(argv[1], "passrepair"))
        pass_marker_repair();
    else if (argc > 1 && !strcmp(argv[1], "stalerow"))
        stale_row();
    else if (argc > 1 && !strcmp(argv[1], "widthmax"))
        state_width_max();
    else if (argc > 1 && !strcmp(argv[1], "idleminute"))
        idle_minute();
    else if (argc > 1 && !strcmp(argv[1], "h6"))
        h6();
    else if (argc > 1 && !strcmp(argv[1], "h7"))
        h7();
    else if (argc > 1 && !strcmp(argv[1], "clearverdict"))
        clear_then_verdict();
    else if (argc > 1 && !strcmp(argv[1], "clearend"))
        clear_end_then_verdict();
    else if (argc > 1 && !strcmp(argv[1], "dirsync"))
        dir_sync_fail();
    else if (argc > 1 && !strcmp(argv[1], "setupaccept"))
        setup_accept();
    else if (argc > 1 && !strcmp(argv[1], "setupminutes"))
        setup_minutes();
    else if (argc > 1 && !strcmp(argv[1], "setupunknown"))
        setup_unknown();
    else if (argc > 1 && !strcmp(argv[1], "setupveto"))
        setup_veto();
    else if (argc > 1 && !strcmp(argv[1], "revokeadvert"))
        revoke_advert();
    else if (argc > 1 && !strcmp(argv[1], "dirsyncsetup"))
        dir_sync_setup();
    else if (argc > 1 && !strcmp(argv[1], "endpcm"))
        end_pcm_commit();
    else if (argc > 1 && !strcmp(argv[1], "lowersync"))
        lowering_sync();
    else if (argc > 1 && !strcmp(argv[1], "verdictsync"))
        verdict_sync();
    else if (argc > 1 && !strcmp(argv[1], "misspublished"))
        miss_published();
    else if (argc > 1 && !strcmp(argv[1], "absentstate"))
        absent_state();
    else if (argc > 1 && !strcmp(argv[1], "connectrevoke"))
        connect_revoke();
    else if (argc > 1 && !strcmp(argv[1], "modewidth"))
        mode_width();
    else if (argc > 1 && !strcmp(argv[1], "missclear"))
        miss_clear_retry();
    else if (argc > 1 && !strcmp(argv[1], "missboots"))
        miss_boots();
    else if (argc > 1 && !strcmp(argv[1], "stoprefused"))
        stop_refused();
    else if (argc > 1 && !strcmp(argv[1], "setup"))
        setup_rows();
    else if (argc > 1 && !strcmp(argv[1], "setuplate"))
        setup_late();
    else if (argc > 1 && !strcmp(argv[1], "setuprevoke"))
        setup_revoke();
    else if (argc > 1 && !strcmp(argv[1], "setuplower"))
        setup_lower();
    else if (argc > 1 && !strcmp(argv[1], "clearpoll"))
        clear_and_poll();
    else if (argc > 1 && !strcmp(argv[1], "rxcut"))
        rx_breaks_pcm_cut();
    else if (argc > 1 && !strcmp(argv[1], "rxbreakspcm"))
        rx_breaks_pcm();
    else if (argc > 1 && !strcmp(argv[1], "endstrikefail"))
        end_strike_fail();
    else if (argc > 1 && !strcmp(argv[1], "repairmode"))
        repair_mode_fail();
    else if (argc > 1 && !strcmp(argv[1], "repairpair"))
        repair_pair();
    else if (argc > 1 && !strcmp(argv[1], "strikefailrows"))
        strike_fail_rows();
    else if (argc > 1 && !strcmp(argv[1], "prevend"))
        prev_end();
    else if (argc > 1 && !strcmp(argv[1], "pcmcut"))
        pcm_cut();
    else if (argc > 1 && !strcmp(argv[1], "pcm3"))
        pcm_three();
    else if (argc > 1 && !strcmp(argv[1], "pcmstart"))
        pcm_start();
    else if (argc > 1 && !strcmp(argv[1], "h23"))
        h23();
    else if (argc > 1 && !strcmp(argv[1], "h4"))
        h4();
    else if (argc > 1 && !strcmp(argv[1], "h5"))
        h5();
    else if (argc > 3 && !strcmp(argv[1], "agap") && !strcmp(argv[3], "music"))
        music_case(argv[2], argc > 4 && !strcmp(argv[4], "miss"));
    else if (argc > 2 && !strcmp(argv[1], "agap"))
        agap_case(argv[2], argc > 3 && !strcmp(argv[3], "lost"));
    else if (argc > 1 && !strcmp(argv[1], "lategap"))
        late_gap();
    else if (argc > 1 && !strcmp(argv[1], "selftest-race")) {
        /* A child that prints pass and exits a moment later: the old parent read the line, killed the
         * process group and called the resulting signal 9 a timeout. */
        const char *payload = getenv("WAA_PAYLOAD_DIR");
        char script[512];
        snprintf(script, sizeof script, "%s/aac-selftest.sh", payload);
        put(script, "#!/bin/sh\necho 'pass ms=10 bytes=100'\nsleep 1\nexit 0\n");
        put(getenv("WAA_SELFTEST"), "pass ms=1 bytes=1 build=stale\n");
        put(getenv("WAA_STREAM_MODE"), "aac\n");
        stream_selftest_start();
        stream_selftest_reap(1);
        char marker[256] = "(absent)";
        read_text(getenv("WAA_SELFTEST"), marker, sizeof marker);
        printf("marker=%s", marker);
        if (strncmp(marker, "pass ms=10 bytes=100", 20)) {
            printf("FAIL selftest-race: a passing child was killed: %s\n", marker);
            fails++;
        }
        if (!has_row("stream_selftest_result pass why=- ms=10 bytes=100")) {
            printf("FAIL selftest-race: the result row omitted the new marker's ms/bytes\n");
            fails++;
        }
    }
    else if (argc > 1 && !strcmp(argv[1], "session2"))
        session2();
    else if (argc > 1 && !strcmp(argv[1], "minclear"))
        minclear();
    else if (argc > 1 && !strcmp(argv[1], "damaged"))
        damaged_strike();
    else if (argc > 1 && !strcmp(argv[1], "pcmreset"))
        pcm_reset();
    else if (argc > 1 && !strcmp(argv[1], "proccost"))
        proc_cost();
    else if (argc > 1 && !strcmp(argv[1], "genchange"))
        gen_change();
    else if (argc > 1 && !strcmp(argv[1], "startuprow"))
        startup_row();
    else if (argc > 1 && !strcmp(argv[1], "pcm"))
        pcm_and_wired();
    else if (argc > 1 && !strcmp(argv[1], "selftest-live")) {
        /* the real aac-selftest.sh under the stock BusyBox ash (built for ARM and run under qemu/proot) */
        stream_selftest_start();
        stream_selftest_reap(1);
        char marker[256] = "(absent)";
        read_text(getenv("WAA_SELFTEST"), marker, sizeof marker);
        printf("marker=%s", marker);
        if (strncmp(marker, "pass ms=", 8) || !strstr(marker, "bytes=581632")) {
            printf("FAIL selftest-live: the real self-test was killed: %s\n", marker);
            fails++;
        }
    }
    else {
        table();
        files();
    }
    printf(fails ? "STREAM FAIL\n" : "STREAM PASS\n");
    return fails != 0;
}
