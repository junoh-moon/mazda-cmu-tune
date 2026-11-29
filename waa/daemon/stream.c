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
 *   - PCM sent into the AAC-only media sink (path=pcm, fresh pcm_bytes at that sink and NO AAC unit:
 *     no own_units, no wrapped/ADTS frames) -> stock, why=phone-pcm after the session (SPEC.md "The
 *     design" 4). pcm_bytes is the preload's arrival counter, written before the rescue player is
 *     built, so a session with a rescue player that cannot start still votes. The preload counts EVERY
 *     rescue-player buffer in rescued, including the PCM its own decoder produced: a healthy path=own
 *     (own_pcm>0) session stays aac, whatever rescued says; the older counter rules below are not
 *     applied to a path-bearing state either. SPEC3 removed the stock fallback path:
 *     the preload publishes only path=none|own|pcm, switch=0 and switch_why=-.
 *   - the older counter rules remain for an adapter that reports no path (aac-error, aac-oversize,
 *     aac-bad-config, aac-no-config, aac-not-playing, aac-push-wait, aac-unknown-player); push_fail is no
 *     rule (the pinned stock push returns 0 or -2). Nothing lifts a lowered file.
 *   - N1: in a session of an AAC-only advert, the stock log (followed from the TCP accept, G1/H2) shows the phone's audio Setups at session
 *     start: guidance set up and no media setup in the followed range, nothing of media at the preload ->
 *     stock, why=no-media-setup (decided at the early sample or the first minute); one occurrence suffices.
 *   - A derived WIRELESS session accepted (TCP) but never CONNECTED counts a miss; two in a row -> stock,
 *     why=derived-no-connect; a CONNECTED wireless session clears it. Wired ends never touch the count.
 *   - The adapter kept the stock file although the shim handed on the derived one (offer=stock): a stock
 *     start; why=slot-unarmed on the row, the file is not changed.
 * The aac rules are also judged during an active session, at each minute sample (stream_session_check) for
 * wireless AND wired sessions: the first that holds writes stock at once with a stream_lowered row, so a
 * session that ends with the CMU going down (ignition off, no finish) cannot leave aac. phone-pcm, the
 * verdict at the session's end and the misses wait for that end. The media rules use only the counts since
 * this offer started (stream_offer_start) and only for a session the phone reached (TCP accepted).
 * Row: stream mode=<aac|stock|-> xml=<derived|stock|-> media=<aac|pcm|none> aac_frames=<n> aac_err=<n>
 *      (aac_frames is own_units on the own path: that path never feeds the stock player)
 *      aac_starts=<n> playing=<0|1> next=<aac|stock|-> why=<reason|-> misses=<n>
 *      aac_bytes=<n> pcm_bytes=<n> audio_ms=<n> gap200=<n> gap1000=<n> gap_max=<ms> gap_at=<ms|->
 *      push_wait=<n> wait_run=<n>
 * The new fields do not fit the writer's 384-byte limit, so they get their own key row after it:
 *      stream-aac advert=<aac|pcm|stock|-> path=<none|own|pcm|-> own_units=<n> own_pcm=<n>
 *      own_first_ms=<ms|-1> rescued=<n> switch=<0|1> session=<wireless|wired>
 *      offer_why=<-|slot-unarmed|selftest|advert> own_wait=<n>
 * then, when the adapter took part in an AAC offer (offer=aac|stock) or repaired the slot:
 *      stream-repair media_player=<aac|pcm|both|none> slot_moved=<n> reactivated=<n> armed=<0|1|->
 *      offer=<aac|stock|-> first=<aac|pcm|-> defaulted=<n> asc=<hex|->
 * aac_bytes..wait_run and the repair fields are evidence for the owner (waa/daemon/README.md), never a
 * fallback. The phone's setup codec is not visible to the adapter: the receiver logs it (OEM log,
 * ADSINK_CB "Setup callback for StreamType=AAP_AUDIO_STREAM_MEDIA. CodecType=<n>"). */
#define _GNU_SOURCE
#include "daemon.h"
#include "stream.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The first 30 keys are the v1 counters, kept in place (a delta since the offer); the rest are SPEC2's
 * additive keys, each named exactly as the preload writes it. Numeric keys that are stamps or evidence,
 * not counters (gen, sess, first_write_ms, win_units, win_out), are read as absolute values. */
static const char *const keys[] = {"pid", "starts", "wrapped", "errors", "push_fail", "oversize", "no_config",
                                   "bad_config", "pcm_media_players", "pcm_media_pushes", "aac_bytes",
                                   "pcm_bytes", "audio_ms", "gap200", "gap1000", "adts", "push_wait", "pcm_starts",
                                   "slot_moved", "reactivated", "defaulted", "unknown_media_pushes", "unplayed",
                                   "own_units", "own_pcm", "own_err", "own_first_ms", "rescued", "switch", "verdict_ms", "own_wait",
                                   "gen", "sess", "resc_ok", "resc_wait", "own_drop", "own_cpu_ms", "first_write_ms",
                                   "win_units", "win_out", "xrun", "own_q_max", "own_rebuild", "stop_ms_max", "dev_nz", "own_nz", "own_skip", "own_nz0"};
enum { NKEYS = sizeof keys / sizeof *keys, K_OWN_FIRST = 26, K_VERDICT_MS = 29, K_OLD = 31,
       K_GEN = 31, K_SESS, K_RESC_OK, K_RESC_WAIT, K_OWN_DROP, K_OWN_CPU, K_FIRST_WRITE, K_WIN_UNITS, K_WIN_OUT,
       K_XRUN, K_OWN_Q_MAX, K_OWN_REBUILD, K_STOP_MS_MAX, K_DEV_NZ, K_OWN_NZ, K_OWN_SKIP, K_OWN_NZ0 };
static char g_state_line[4096]; /* H2/H3: this session's state line, for the additive preload keys */
static long long g_last_ls_n;      /* H4: the last finished-Start count published by the poll ... */
static char g_ls_key[40];          /* ... of this preload session (gen/sess): a new one counts from nothing */
static unsigned g_stop_rows;       /* H4: at most six stop rows a minute (reset by the minute sample) */
static long long base_rx, base_rx_pid, base_rx_sess;
static char base_rx_gen[40];
static long long base[NKEYS];   /* the adapter's counters at the end of the previous session */
static int g_present[NKEYS];    /* H6: the key was in this state line, so a measured 0 stays 0 (not -1) */
static int g_has_own_units;  /* the state carried own_units= (a path is reported even when it is zero) */
static long long base_start; /* start_ms already judged */
static long long base_gap_at; /* the longest gap already reported (its stamp) */
/* The end read's view for the one re-read after it (stream_end_reread): the preload stamps a gap when the push
 * that ends it arrives, so a gap that ends a session (the phone silent, then the link dropped) can end after the
 * end read: on the first drive 207 ms after it (cmu-20261124, gap_max=4062). */
static struct {
    int armed;
    long long end_ms, gap_at, sess;
    char gen[16], session[12];
} g_late;
static int absolute_key(unsigned i)
{
    /* The preload zeroes the S.* struct at every session_open (aacfix.c:1019): resc_ok, resc_wait, own_drop,
     * own_cpu_ms, first_write_ms, win_units, win_out, xrun, own_rebuild, dev_nz, own_nz, own_q_max and
     * stop_ms_max are THIS session's values, not lifetime counts. Subtracting the previous session's value
     * shows zero for a healthy session 2 (adv16 opus-b run1). The C.* keys (own_units, own_pcm, own_err,
     * rescued, own_wait and the v1 counters) keep growing, so those stay deltas. */
    return i == K_GEN || i == K_SESS || i == K_FIRST_WRITE || i == K_WIN_UNITS || i == K_WIN_OUT || i == K_OWN_Q_MAX ||
           i == K_STOP_MS_MAX || i == K_RESC_OK || i == K_RESC_WAIT || i == K_OWN_DROP || i == K_OWN_CPU ||
           i == K_XRUN || i == K_OWN_REBUILD || i == K_DEV_NZ || i == K_OWN_NZ || i == K_OWN_NZ0 || i == K_OWN_SKIP;
}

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

/* SPEC2 principle 6: a state that names a path (or carries own_units= at all) was judged by the preload.
 * The daemon's older counter rules, including the minute check and the derived-no-connect misses, must not
 * overrule it; only verdict= (through the two-strike rule) and the phone-pcm rule may lower the mode. */
static int reports_path(const struct stream_in *in)
{
    return (*in->path && strcmp(in->path, "-")) || in->has_own_units;
}
/* PCM bytes at the AAC-only sink of a wireless session the phone reached, no AAC unit, no verdict */
static int phone_pcm_session(const struct stream_in *in)
{
    return in->wireless && in->accepted && !strcmp(in->path, "pcm") && (in->pcm_bytes > 0 || in->rescued > 0) &&
           !in->own_units && !in->wrapped && !in->adts && !strcmp(in->verdict, "-");
}
/* SPEC3: one playback path (own decode -> rescue PCM), so there is no stock health. B02: a healthy own
 * session has 141 fed units, a rescue accept, at least half of those 141 units' PCM in ABSOLUTE terms,
 * and a first write to the media device. own_drop is not a denominator: the preload mixes units that
 * were and were not counted as fed, so own_units - own_drop can reach 0. A decoder that keeps producing
 * a small fraction is the preload's rebuild/verdict business. A verdict is never health. */
static int healthy_aac(const struct stream_in *in)
{
    if (strcmp(in->verdict, "-") || strcmp(in->path, "own"))
        return 0;
    return in->own_units >= 141 && in->resc_ok > 0 && in->first_write_ms >= 0 &&
           in->own_pcm >= 141 * 4096 / 2; /* 288768 bytes: half of 141 units at 48 kHz stereo 16 bit */
}
/* An aac start (the derived file parsed, the file still aac) whose AAC is seen broken in a session the phone reached:
 * the reason, else 0. Judged at each minute sample of an active session (stream_session_check) and at its end. */
static const char *broken(const struct stream_in *in)
{
    if (!in->accepted || strcmp(in->xml, "derived") || strcmp(in->mode, "aac") || strcmp(in->file_mode, "aac") ||
        !strcmp(in->offer, "stock"))
        return 0;
    if (reports_path(in))
        return 0; /* the preload owns this judgement (SPEC2 principle 6) */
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
    /* What the phone sent: AAC frames, else PCM media pushes; an AAC Start or a PCM player without audio
     * only names the sink it opened. The own path feeds the rescue player but never the stock player, so
     * wrapped/adts stay 0 there: its units are the AAC frames, and `rescued` also counts the PCM the own
     * decoder produced (the preload counts every rescue-player buffer). */
    long long frames = in->wrapped + in->adts;
    if (!strcmp(in->path, "own") && in->own_units > 0)
        frames = in->own_units;
    out->aac_frames = frames;
    /* B01: pcm_bytes is the preload's arrival counter for PCM pushed into the AAC-only sink; it is
     * incremented before the rescue player is built, so it still shows arrival when the rescue player
     * could not start and `rescued`/`resc_ok` stay 0. The summary must call such a session PCM. */
    out->media = frames > 0 ? "aac" : in->pcm_bytes > 0 || in->pcm_media_pushes > 0 || in->rescued > 0 ? "pcm"
               : in->starts > 0 ? "aac" : in->pcm_media_players > 0 ? "pcm" : "none";
    out->player = in->starts > 0 && in->pcm_starts > 0 ? "both" : in->starts > 0 ? "aac" : in->pcm_starts > 0 ? "pcm" : "none";
    /* The preload opened the live file because this unit's self-test marker was not pass. The marker
     * rules (INSTALL / the daemon's own re-run) already own the mode: report why on the row, but write
     * no fallback here, so an aac file is not silently rewritten by a session that never got an offer. */
    if (!strcmp(in->verdict, "-") && !strcmp(in->offer_why, "selftest")) {
        out->why = "selftest";
        return;
    }
    if (!strcmp(in->xml, "derived") && !strcmp(in->mode, "aac") && !strcmp(in->offer, "stock")) {
        out->why = "slot-unarmed"; /* the adapter opened the live file instead: a stock start, the file stays */
        return;
    }
    int derived = !strcmp(in->xml, "derived") && !strcmp(in->mode, "aac");
    if (!derived || strcmp(in->file_mode, "aac")) return; /* stock starts and a lowered file: nothing */
    /* media evidence counts only for a session the phone reached (TCP accepted): the counts start at the
     * offer (stream_offer_start), before the phone can send */
    int path = reports_path(in);
    const char *verdict = strcmp(in->verdict, "-") ? (strcmp(in->verdict_why, "-") ? in->verdict_why : in->verdict) : 0;
    /* A verdict is a strike, not an immediate switch: the mode is lowered only at the second strike on
     * another boot (SPEC2 principle 5). The strike itself was recorded by the poll or the end path. */
    const char *bad = verdict && in->verdict_fresh && in->strike_n >= 2 ? verdict : 0;
    /* PCM at the AAC-only sink in a WIRELESS session: the phone's choice, not a decoder fault. B01: the
     * vote rests on fresh PCM BYTES at that sink (pcm_bytes, a process counter read as this session's
     * delta) with no AAC unit, not on `rescued`: a rescue player that cannot init/start leaves every
     * buffer before that count and the drive silent without any vote. Two sessions in a row are needed;
     * wired sessions never count. */
    if (phone_pcm_session(in) && in->pcm_run >= 2) {
        bad = "phone-pcm";
        out->misses = 0;
    }
    /* C9: the preload publishes its state at the offer (path=none own_units=0), so a session the phone
     * never CONNECTED still "reports a path". Connection misses count whenever no path is in use. */
    int unused = (!*in->path || !strcmp(in->path, "-") || !strcmp(in->path, "none")) && !in->own_units &&
                 !in->pcm_bytes;
    /* B08: connection misses are a WIRELESS rule in every branch, also when the state file is
     * unavailable: a wired end leaves the saved miss count untouched. */
    /* G2: a miss counts at most once per boot (the saved miss names its boot): lowering needs an
     * accepted-never-CONNECTED session on two different boots with no CONNECTED wireless session between
     * them (stream_connected clears the count the moment CONNECTED is seen) */
    /* H8: a saved miss without a boot id (the previous format) is unproven: this loss is one miss of
     * this boot (the file is rewritten with its boot), never the second */
    if (in->wireless && in->connected) out->misses = 0;
    else if ((!path || unused) && in->wireless && in->accepted && in->misses && !*in->miss_boot)
        out->misses = 1, out->stamp = 1;
    else if ((!path || unused) && in->wireless && in->accepted &&
             (!in->misses || strncmp(in->miss_boot, in->boot, MODE_BOOT_MAX)))
        out->misses++;
    if (!path && !bad) /* the older counter rules stay only for a preload that reports no path (F11) */
        bad = broken(in);
    if (!bad && (!path || unused) && in->wireless && out->misses >= 2) bad = "derived-no-connect";
    if (!bad) return;
    out->why = bad;
    snprintf(out->next, sizeof out->next, "stock");
}

static const char *mode_path(void)
{
    return setting("WAA_STREAM_MODE", "/data_persist/mx5-aa-dr/waa/stream-mode");
}
/* armed offer first asc, then the new advert path verdict, of the latest state ("-" when absent) */
static char g_words[15][24];
enum { W_ADVERT = 4, W_PATH = 5, W_VERDICT = 6, W_OFFER_WHY = 7, W_GEN = 8, W_SESS = 9, W_SWITCH_WHY = 10,
       W_VERDICT_WHY = 11, W_OWN_SCHED = 12, W_OWN_AFF = 13, W_OWN_FAIL = 14 };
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
    char buf[4096], path[256]; /* SPEC3: a full state line is up to 4088 bytes; read_text rejects a short read whole */
    static const char *const words[15] = {"armed", "offer", "first", "asc", "advert", "path", "verdict", "offer_why",
                                          "gen", "sess", "switch_why", "verdict_why", "own_sched", "own_aff", "own_fail"};
    for (unsigned i = 0; i < 15; i++) strcpy(g_words[i], "-");
    memset(v, 0, NKEYS * sizeof *v);
    *start_ms = *playing_ms = *gap_max = *gap_at = *unit_ms = *wait_run = 0; /* an older adapter lacks the newer fields */
    snprintf(path, sizeof path, "%s/state", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    if (read_text(path, buf, sizeof buf) <= 0) {
        g_has_own_units = 0;
        memset(g_present, 0, sizeof g_present); /* H9: no key of an earlier read is present now */
        g_state_line[0] = 0;
        return;
    }
    snprintf(g_state_line, sizeof g_state_line, "%s", buf);
    for (unsigned i = 0; i < NKEYS; i++) {
        int rc = field(buf, keys[i], &v[i]);
        g_present[i] = !rc;
    }
    {
        long long dummy;
        g_has_own_units = !field(buf, "own_units", &dummy);
    }
    field(buf, "start_ms", start_ms);
    field(buf, "playing_ms", playing_ms);
    field(buf, "gap_max", gap_max);
    field(buf, "gap_at", gap_at);
    field(buf, "unit_ms", unit_ms);
    field(buf, "wait_run", wait_run);
    for (unsigned i = 0; i < 15; i++)
        if (word(buf, words[i], g_words[i], sizeof g_words[i])) strcpy(g_words[i], "-");
}

/* ---- the strike rule (SPEC2 principle 5) ------------------------------------------------------ */
static char g_boot[48];
static int g_setup_revocable; /* G1(g): this boot wrote stock why=no-media-setup (memory only) */
static int g_noconnect_revocable; /* H13: this boot wrote stock why=derived-no-connect (memory only) */
static int g_clear_due;        /* H5: a CONNECTED clear of the saved miss still owed ... */
static char g_clear_boot[48];  /* ... for the miss of this boot= word */
/* C11: the decoder strike a healthy sample cleared in this boot, kept in memory: a fault that appears
 * later in the session must not start again from zero on every boot */
static int g_cleared_n;
static char g_cleared_boot[48];
static char g_cleared_key[40]; /* G4: the producer session (gen/sess) whose healthy sample cleared it */
static int g_flag_at_start; /* a daemon that starts with the flag never records another strike this boot */
static long long g_watch_sess = 1; /* the session the daemon is watching, from the offer's state line */
static unsigned g_unique;

static const char *strike_path(void)
{
    return setting("WAA_AAC_STRIKE", "/data_persist/mx5-aa-dr/waa/aac-strike");
}
static const char *flag_path(void)
{
    static char p[256];
    snprintf(p, sizeof p, "%s/strike-recorded", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    return p;
}
void stream_set_boot(const char *boot)
{
    const char *b = boot && *boot ? boot : setting("WAA_BOOT_ID", "");
    snprintf(g_boot, sizeof g_boot, "%.47s", b);
    g_flag_at_start = !access(flag_path(), F_OK);
    g_cleared_n = 0; /* C11: the memory of a clear is for one boot */
    g_setup_revocable = 0; /* G1(g): so is a revocable no-media-setup lowering */
    g_clear_due = 0;
    g_noconnect_revocable = 0;
}
/* The running aap_service pid. The fixture injects it; the daemon reads /proc, never the state file's own
 * claim: a verdict of a dead producer must not outlive a fresh INSTALL (Codex A07). */
static long long live_producer_pid(void)
{
    const char *injected = setting("WAA_AAP_PID", "");
    if (*injected)
        return atoll(injected);
    const char *proc = setting("WAA_PROC", "/proc");
    DIR *d = opendir(proc);
    if (!d)
        return 0;
    long long pid = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!isdigit((unsigned char)e->d_name[0]))
            continue;
        char path[128], comm[32] = "";
        snprintf(path, sizeof path, "%s/%.16s/comm", proc, e->d_name);
        int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            continue;
        ssize_t n = read(fd, comm, sizeof comm - 1);
        close(fd);
        if (n <= 0)
            continue;
        comm[n] = 0;
        char *end = strchr(comm, '\n');
        if (end)
            *end = 0;
        if (!strcmp(comm, "aap_service")) {
            pid = atoll(e->d_name);
            break;
        }
    }
    closedir(d);
    return pid;
}
/* The in-session lowered mark and the reason it carries (SPEC2). Declared here so the transition
 * helpers below can set it only AFTER the canonical mode write succeeded. */
static const char *g_lowered;
static char g_watch_gen[16] = "-";
static char g_pcm_voted_key[64]; /* H7: gen/sess whose phone-pcm run was already written at a minute */
static int g_setup_state; /* N1: 0 not decided in this session, 2 decided */
static int g_setup_pending; /* G1: a confirmed no-media-setup lowering whose mode write has not succeeded */
static int g_follow_accept; /* H2: this offer's follower starts again at the session's TCP accept */
static int g_setup_minutes; /* H11: the minute samples that looked for this session's Setup lines */
static void setup_revoke(const char *buf, const char *session);
static int setup_revoke_write(const char *session);
static void follow_start(void), follow_close(void), follow_tick(void); /* G1: the stock log follower below */
static int fresh_verdict(const char *gen, long long sess)
{
    long long pid = strtoll(gen, NULL, 10);
    if (pid <= 0)
        return 0;
    /* D10: aap_service can restart while the daemon keeps running. Session numbers start again at 1, so
     * watching the old process's session 10 would reject every verdict of the new process's first sessions. */
    if (strcmp(gen, g_watch_gen)) {
        snprintf(g_watch_gen, sizeof g_watch_gen, "%.15s", gen);
        g_watch_sess = 1;
    }
    return pid == live_producer_pid() && sess > 0 && sess >= g_watch_sess;
}
static int g_lower_checked; /* C5: finish_lowering found nothing to finish in the current record */
/* One durable line: n=<1|2> boot=<boot id> pcm=<0..2> why=<reason of the latest strike>. The phone-pcm
 * count and the reason share the file so that the two decisions cannot disagree after an interrupted write. */
static int strike_write(int n, const char *boot, int pcm, const char *why)
{
    char text[128], tmp[256];
    snprintf(text, sizeof text, "n=%d boot=%s pcm=%d why=%s\n", n, boot, pcm, why && *why ? why : "-");
    int fd = -1;
    for (unsigned i = 0; i < 8; i++) {
        snprintf(tmp, sizeof tmp, "%s.new.%ld.%u", strike_path(), (long)getpid(), ++g_unique);
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST)
            break;
    }
    if (fd < 0)
        return -1;
    size_t len = strlen(text);
    int ok = write(fd, text, len) == (ssize_t)len && !fsync(fd);
    close(fd);
    if (!ok || rename(tmp, strike_path())) {
        unlink(tmp);
        return -1;
    }
    g_lower_checked = 0; /* a new record: finish_lowering looks again */
    sync_parent_after(strike_path(), "strike"); /* C5/H4: visible = written; durable with its directory */
    return 0;
}
/* B10: one growing backoff (doubling to 60 s) per writer */
struct backoff { long long fail_at; unsigned ms; };
static int backoff_wait(const struct backoff *b, long long now)
{
    return b->fail_at && now - b->fail_at < b->ms;
}
/* 0 after a success; -1 after a failure, with the next wait grown */
static int backoff_done(struct backoff *b, long long now, int rc)
{
    if (!rc) {
        b->fail_at = 0;
        b->ms = 0;
        return 0;
    }
    b->fail_at = now;
    if (!b->ms)
        b->ms = (unsigned)write_backoff_ms();
    else if (b->ms < 60000)
        b->ms *= 2;
    return -1;
}
static struct backoff g_strike_bo, g_mode_bo;
/* -1 a failed attempt, -2 no attempt (inside the backoff: F4, the caller writes no row for it) */
static int strike_write_backed(int n, const char *boot, int pcm, const char *why)
{
    long long now = wpp_now_ms();
    if (backoff_wait(&g_strike_bo, now))
        return -2;
    if (!backoff_done(&g_strike_bo, now, strike_write(n, boot, pcm, why)))
        return 0;
    note("stream_strike write=failed why=%s", why);
    return -1;
}
/* B07: a boot id (UUID or the fixture's boot-<name>) and a reason are single tokens: letters, digits,
 * '-' and '_' only. A '?', a space, a control byte or an '=' is not a record this daemon wrote. */
static int strike_token(const char *s)
{
    if (!*s)
        return 0;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && *s != '-' && *s != '_')
            return 0;
    return 1;
}
/* One line only: an optional newline at the end is fine, a second non-empty line is not. */
static int strike_one_line(const char *buf)
{
    const char *p = strchr(buf, '\n');
    if (!p)
        return 1;
    for (; *p; p++)
        if (!isspace((unsigned char)*p))
            return 0;
    return 1;
}
/* An unreadable, garbled or foreign file is evidence we did NOT observe: treat it as zero strikes and
 * rewrite it. The safe side is AAC: a false zero costs at most one more session of fallback, while a
 * false strike would turn compressed audio off for good (the failure the owner must not see). Every
 * field is parsed into a temporary and the whole record validated before anything is published. */
static int strike_read(int *n, char boot[48], int *pcm, char why[24])
{
    char buf[256], w[48], tb[48], tw[24];
    int tn, tpcm = 0;
    *n = 0; *pcm = 0;
    snprintf(why, 24, "-");
    snprintf(boot, 48, "%s", g_boot);
    ssize_t len = read_text(strike_path(), buf, sizeof buf);
    if (len < 0 && errno == ENOENT)
        return -1; /* no strike file yet: a clean zero, nothing to repair (no row on every state read) */
    if (len <= 0 || !*buf || strlen(buf) > 80 || !strike_one_line(buf))
        goto rewrite;
    if (word(buf, "n", w, sizeof w) || (strcmp(w, "0") && strcmp(w, "1") && strcmp(w, "2")))
        goto rewrite;
    tn = atoi(w);
    if (word(buf, "boot", tb, sizeof tb) || !strike_token(tb) || strlen(tb) > 40)
        goto rewrite;
    if (!word(buf, "pcm", w, sizeof w)) {
        if (strlen(w) != 1 || *w < '0' || *w > '2')
            goto rewrite;
        tpcm = *w - '0';
    }
    snprintf(tw, sizeof tw, "-");
    if (!word(buf, "why", tw, sizeof tw) && !strike_token(tw))
        goto rewrite;
    *n = tn;
    *pcm = tpcm;
    snprintf(boot, 48, "%s", tb);
    snprintf(why, 24, "%s", tw);
    return 0;
rewrite:
    /* The rewrite already wrote a clean zero: never hand the damaged parse back to the caller. run2 had
     * n=1 with a 45-character boot field; the caller counted it on another boot and wrote stock at once. */
    *n = 0; *pcm = 0;
    snprintf(why, 24, "-");
    snprintf(boot, 48, "%s", g_boot);
    if (strike_write(0, g_boot, 0, "-"))
        note("stream_strike unreadable write=failed");
    else
        note("stream_strike unreadable reset=0");
    return -1;
}
static void strike_flag_set(void)
{
    int fd = open(flag_path(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0)
        close(fd);
}
/* D9: unlink alone can be lost on this unit's flash. A drive normally ends with the CMU losing power, so
 * the clear must be durable before the next boot reads the strike file. */
static int strike_remove(void)
{
    if (unlink(strike_path()))
        return errno == ENOENT ? 0 : -1;
    g_lower_checked = 0;
    sync_parent_after(strike_path(), "strike"); /* C5/H4: durable with its directory (retried) */
    return 0;
}
/* D1: the same health rule at the minute sample and at the session end. Once the file is gone strike_read
 * gives n=0, so there is one `stream_strike cleared` row however many minute samples follow. */
static int strike_clear_healthy(const struct stream_in *in, int *n, int *pcm, const char *boot)
{
    /* healthy_aac() already requires verdict=- */
    if (!healthy_aac(in) || !in->accepted || (!*n && !*pcm) || (!in->wireless && !*n))
        return 0;
    /* B06: a wired healthy end settles only the decoder strike: the wireless phone-pcm run lives in the
     * same file, so its surviving pcm count is written back instead of removing the file */
    if (in->wireless ? strike_remove() : strike_write(0, g_boot, *pcm, "-")) {
        note("stream_strike clear=failed"); /* C5: the record may still be there next boot */
        return 0;
    }
    if (*n) {
        g_cleared_n = *n;
        snprintf(g_cleared_boot, sizeof g_cleared_boot, "%s", boot);
        snprintf(g_cleared_key, sizeof g_cleared_key, "%s/%lld", in->gen, in->sess);
    }
    *n = 0;
    if (in->wireless)
        *pcm = 0;
    note("stream_strike cleared");
    return 1;
}
/* One mode writer for the parent and the re-run child, at most one attempted write and one row a second
 * (Fable N5, Codex A10). Unique temp names keep the two writers from sharing a pathname. */
static int mode_write_backed(const char *mode, unsigned misses, const char *why)
{
    long long now = wpp_now_ms();
    if (backoff_wait(&g_mode_bo, now))
        return -1;
    if (!backoff_done(&g_mode_bo, now, mode_write_boot(mode_path(), mode, misses, g_boot, why)))
        return 0;
    note("stream_mode_write_failed why=%s", why);
    return -1;
}
/* H5: the saved miss a CONNECTED clear still owes (its boot= word), retried at the samples while the file
 * holds that same miss: a failed write or one inside the write backoff must not survive a good drive */
static void miss_clear(int connected_now)
{
    char m[8], mbuf[128], mb[48] = "";
    unsigned misses = 0;
    if (!connected_now && !g_clear_due)
        return;
    g_clear_due = 0;
    if (mode_read(mode_path(), m, &misses) || strcmp(m, "aac") || !misses)
        return;
    if (read_text(mode_path(), mbuf, sizeof mbuf) > 0)
        word(mbuf, "boot", mb, sizeof mb);
    if (connected_now)
        snprintf(g_clear_boot, sizeof g_clear_boot, "%s", mb);
    else if (strcmp(mb, g_clear_boot))
        return; /* another miss was saved since: not the one this CONNECTED cleared */
    g_clear_due = mode_write_backed("aac", 0, "-") != 0;
}
/* H13 (Fable S1): two ordinary losses (the last of boot A, the first of boot B) lower to
 * derived-no-connect at once; a retry of boot B that CONNECTS in the same aac start proves the advert
 * works: aac again, one synced key row. A true advert failure never reaches CONNECTED. */
static void noconnect_revoke(void)
{
    char shim[2048], path[256], xml[16] = "", st[8] = "", mode[64];
    if (!g_noconnect_revocable)
        return;
    snprintf(path, sizeof path, "%s/state", setting("WAA_DIR", "/tmp/waa"));
    if (read_text(path, shim, sizeof shim) <= 0 || word(shim, "xml", xml, sizeof xml) || strcmp(xml, "derived") ||
        word(shim, "stream", st, sizeof st) || strcmp(st, "aac"))
        return; /* not an aac start: this CONNECTED proves nothing about the advert */
    ssize_t n = read_text(mode_path(), mode, sizeof mode);
    if (n <= 0 && !(n < 0 && errno == ENOENT))
        return;
    if (n <= 0 || strcmp(mode, "stock\nwhy=derived-no-connect\n")) {
        g_noconnect_revocable = 0; /* something else wrote the mode since */
        return;
    }
    if (mode_write_backed("aac", 0, "-"))
        return;
    g_noconnect_revocable = 0;
    note("stream_connect_revoked session=wireless");
    if (log_sync())
        note("connect_log_sync_failed errno=%d", errno);
}
void stream_connected(void)
{
    miss_clear(1);
    noconnect_revoke();
}
/* One writer of the canonical verdict reason. A durable n=2 with mode still aac is a transition that a
 * power cut left half done: finish it (now, or at the next start) without another self-test, and only
 * announce it when marker/debt/mode agree — here the durable strike and the successful mode write.
 * F1: a durable phone-pcm run of 2 is finished the same way (a drive normally ends in a power cut, so
 * the orderly end that used to lower it is rarely reached). */
static void finish_lowering(void)
{
    int n, pcm;
    char boot[48], why[24];
    if (g_lowered || g_lower_checked)
        return;
    if (strike_read(&n, boot, &pcm, why) || (n < 2 && pcm < 2) || !mode_aac()) {
        g_lower_checked = 1; /* C5: nothing pending until the record changes: no read each second */
        return;
    }
    const char *lower = n >= 2 ? "aac-dead" : "phone-pcm";
    if (mode_write_backed("stock", 0, lower))
        return;
    g_lowered = lower;
    note("stream_selftest_repair mode=stock why=%s %s", lower, n >= 2 ? "n=2" : "pcm=2");
}
/* Record one strike for a verdict of the live producer. Called by the 1 s poll and by the end path with
 * the same freshness rule; the flag makes the two calls idempotent for this boot. */
static int record_verdict(const char *why, long long at, const char *session, const char *gen, long long sess,
                          long long win_units, long long win_out, long long own_nz, long long own_nz0,
                           long long dev_nz, long long act_ms)
{
    /* D7: every caller has checked the verdict's freshness; after a strike is recorded no further verdict
     * can count this boot */
    if (g_flag_at_start || !access(flag_path(), F_OK))
        return 0;
    int n, pcm;
    char boot[48], first_why[24];
    strike_read(&n, boot, &pcm, first_why);
    char key[40];
    snprintf(key, sizeof key, "%s/%lld", gen, sess);
    /* C11: this SESSION cleared a strike before the fault appeared: count from it (G4: only that one) */
    if (!n && g_cleared_n && !strcmp(key, g_cleared_key)) {
        n = g_cleared_n;
        snprintf(boot, sizeof boot, "%s", g_cleared_boot);
    }
    int was = n; /* C2: what stays durable when this write fails */
    if (strcmp(boot, g_boot)) {
        n = n >= 2 ? 2 : n + 1;
    } else if (n < 1)
        n = 1;
    int rc = strike_write_backed(n, g_boot, pcm, why), ok = !rc;
    /* H5: one row says whether the strike AND (at n=2) the mode write committed. */
    const char *commit = ok ? "ok" : "fail";
    if (n >= 2 && mode_aac()) { /* (mode stock: a power cut had already finished the lowering) */
        finish_lowering(); /* acts on the DURABLE record only (C2) */
        if (ok)
            commit = g_lowered ? "ok" : "fail";
    }
    if (ok) {
        strike_flag_set();
        g_cleared_n = 0; /* the durable record holds it now */
    }
    if (rc != -2) /* F4: inside the backoff nothing was attempted, so no row each second */
        /* C7: one row format for both results (commit=fail when the strike write failed).
         * c242069/H5: own_nz = non-zero PCM accepted since the rescue player's activation,
         * own_nz0 = non-zero PCM decoded in this Start, dev_nz = device frames in the window,
         * act_ms = the activation delay. All Start-scoped absolutes. */
        note("stream_verdict why=%s first_why=%s strike=%d at=%lld session=%s win_units=%lld win_out=%lld "
             "own_nz=%lld own_nz0=%lld dev_nz=%lld act_ms=%lld gen=%s sess=%lld commit=%s",
             why, first_why, n, at, session, win_units, win_out, own_nz, own_nz0, dev_nz, act_ms, gen, sess,
             commit);
    /* C10: its numbers are on no other row and the poll writes it between minute syncs: one sync (timed
     * into logw like the early sample's). At most once per boot, plus failed attempts after backoff. */
    if (rc != -2 && log_sync())
        note("verdict_log_sync_failed errno=%d", errno);
    return ok ? n : was; /* C2: the committed count, never the proposed one */
}
/* record_verdict for the verdict of a gathered state */
static int record_in(const struct stream_in *in, const char *session)
{
    return record_verdict(strcmp(in->verdict_why, "-") ? in->verdict_why : in->verdict, in->verdict_ms, session,
                          in->gen, in->sess, in->win_units, in->win_out, in->own_nz, in->own_nz0, in->dev_nz, in->act_ms);
}

/* C3/G3: AAC from the phone in this wireless session (fed units, or AAC that arrived unfed: own_rx) with no
 * PCM vote of its own: an earlier PCM session's run is stale. Only the pcm field is cleared (decoder debt
 * stays). One operation for the early/minute samples and the end: 1 when it tried a write. */
static int pcm_run_break(const struct stream_in *in, int n, int *pcm, const char *boot, const char *why)
{
    if (!in->wireless || !in->accepted || !(in->own_units > 0 || in->rx > 0) || in->pcm_run || !*pcm)
        return 0;
    if (!(n ? strike_write_backed(n, boot, 0, why) : strike_remove()))
        *pcm = 0;
    return 1;
}
static void pcm_run_sample(const struct stream_in *in)
{
    int n, pcm;
    char boot[48], why[24];
    strike_read(&n, boot, &pcm, why);
    pcm_run_break(in, n, &pcm, boot, why);
}

/* A wireless offer starts (before the phone can connect), and once at the daemon's start: the adapter's counts
 * so far are not its session's (a wired session in the same start, an earlier offer, an earlier daemon) */
int stream_offer_start(void)
{
    long long s, p, g, u, w;
    counters(base, &s, &p, &g, &base_gap_at, &u, &w);
    base_rx = 0;
    base_rx_pid = base[0];
    base_rx_sess = base[K_SESS];
    field(g_state_line, "own_rx", &base_rx);
    snprintf(base_rx_gen, sizeof base_rx_gen, "%s", g_words[W_GEN]);
    if (s > base_start) base_start = s;
    if (base[K_SESS] > 0)
        g_watch_sess = base[K_SESS];
    g_poll_aac = mode_aac(); /* the poll's one read per second is off in a stock start */
    g_setup_state = 0; /* N1: a new session's Setup lines, followed from here in an aac start (G1) */
    g_setup_pending = 0;
    g_setup_minutes = 0;
    g_follow_accept = g_poll_aac;
    if (g_poll_aac)
        follow_start();
    else
        follow_close();
    /* H4: the state still shows the session before this offer until the next one opens: its finished
     * Starts are not this offer's (the phone reconnecting in one boot) */
    g_last_ls_n = 0;
    field(g_state_line, "ls_n", &g_last_ls_n);
    snprintf(g_ls_key, sizeof g_ls_key, "%s/%lld", g_words[W_GEN], base[K_SESS]);
    return g_poll_aac || g_setup_revocable; /* G1(g): the poll also watches a revocable lowering */
}


/* this session's input: the shim's decision, the mode file (1 when it is usable), the adapter's counts since the
 * offer (v: the counts as read) */
static int gather(struct stream_in *in_, long long v[NKEYS], int accepted, int connected, const char *session)
{
    struct stream_in in;
    char shim[2048], path[256];
    long long extra;
    memset(&in, 0, sizeof in);
    snprintf(in.xml, sizeof in.xml, "-");
    snprintf(in.mode, sizeof in.mode, "-");
    snprintf(in.xml_why, sizeof in.xml_why, "-");
    snprintf(in.own_fail, sizeof in.own_fail, "-");
    strcpy(in.advert, "-"); strcpy(in.path, "-"); strcpy(in.verdict, "-"); in.own_first_ms = -1;
    snprintf(path, sizeof path, "%s/state", setting("WAA_DIR", "/tmp/waa"));
    if (read_text(path, shim, sizeof shim) > 0) {
        word(shim, "xml", in.xml, sizeof in.xml);
        word(shim, "stream", in.mode, sizeof in.mode);
        word(shim, "xml_why", in.xml_why, sizeof in.xml_why);
    }
    int have = !mode_read(mode_path(), in.file_mode, &in.misses);
    if (!have) snprintf(in.file_mode, sizeof in.file_mode, "-");
    snprintf(in.boot, sizeof in.boot, "%s", g_boot);
    if (have && in.misses) {
        char mbuf[128];
        if (read_text(mode_path(), mbuf, sizeof mbuf) > 0)
            word(mbuf, "boot", in.miss_boot, sizeof in.miss_boot);
    }
    counters(v, &in.start_ms, &in.playing_ms, &in.gap_max, &in.gap_at, &in.unit_ms, &in.wait_run);
    /* the adapter keeps the longest gap per media player: one already reported (an earlier session's end or late
     * row) is not this session's on its early and minute rows either */
    if (in.gap_at <= base_gap_at) in.gap_at = in.gap_max = 0;
    /* H2/H3: preload keys P1/P2/P4 absent from an older adapter read 0 (or -1 for a latency). */
    in.act_ms = in.act_max = -1;
    field(g_state_line, "stops", &in.stops);
    field(g_state_line, "own_rx", &in.rx);
    field(g_state_line, "act_ms", &in.act_ms);
    field(g_state_line, "act_max", &in.act_max);
    if (!field(g_state_line, "pi", &extra))
        in.pi = extra != 0;
    if (v[0] != base[0]) memset(base, 0, sizeof base); /* aap_service restarted: its counts restarted */
    long long *d[NKEYS] = {0, &in.starts, &in.wrapped, &in.errors, &in.push_fail, &in.oversize, &in.no_config,
                          &in.bad_config, &in.pcm_media_players, &in.pcm_media_pushes, &in.aac_bytes,
                          &in.pcm_bytes, &in.audio_ms, &in.gap200, &in.gap1000, &in.adts, &in.push_wait,
                          &in.pcm_starts, &in.slot_moved, &in.reactivated, &in.defaulted, &in.unknown_media_pushes, &in.unplayed,
                          &in.own_units, &in.own_pcm, &in.own_err, &in.own_first_ms, &in.rescued, &in.switched, &in.verdict_ms, &in.own_wait,
                          &in.sess /* K_GEN is a string below */, &in.sess, &in.resc_ok, &in.resc_wait, &in.own_drop,
                          &in.own_cpu_ms, &in.first_write_ms, &in.win_units, &in.win_out, &in.xrun, &in.own_q_max, &in.own_rebuild, &in.stop_ms_max, &in.dev_nz, &in.own_nz, &in.own_skip, &in.own_nz0};
    putword(in.armed, sizeof in.armed, g_words[0]);
    putword(in.offer, sizeof in.offer, g_words[1]);
    putword(in.first, sizeof in.first, g_words[2]);
    putword(in.asc, sizeof in.asc, g_words[3]);
    putword(in.offer_why, sizeof in.offer_why, g_words[W_OFFER_WHY]);
    putword(in.gen, sizeof in.gen, g_words[W_GEN]);
    putword(in.switch_why, sizeof in.switch_why, g_words[W_SWITCH_WHY]);
    putword(in.verdict_why, sizeof in.verdict_why, g_words[W_VERDICT_WHY]);
    putword(in.own_sched, sizeof in.own_sched, g_words[W_OWN_SCHED]);
    putword(in.own_aff, sizeof in.own_aff, g_words[W_OWN_AFF]);
    putword(in.own_fail, sizeof in.own_fail, g_words[W_OWN_FAIL]);
    for (unsigned i = 1; i < NKEYS; i++) {
        if (i == K_GEN) continue; /* gen is the string in gen[], not a numeric field */
        *d[i] = absolute_key(i) ? v[i] : (v[i] - base[i] > 0 ? v[i] - base[i] : 0);
    }
    /* H6: a latency of 0 ms is a measurement, not an unavailable value; only an absent
     * (or rejected) key becomes -1. A real 0 ms stamped by the preload is otherwise lost. */
    in.own_first_ms = g_present[K_OWN_FIRST] ? v[K_OWN_FIRST] : -1; /* a latency, not a per-session delta */
    in.first_write_ms = g_present[K_FIRST_WRITE] ? v[K_FIRST_WRITE] : -1;
    in.verdict_ms = v[K_VERDICT_MS];
    in.has_own_units = g_has_own_units;
    putword(in.advert, sizeof in.advert, g_words[W_ADVERT]);
    putword(in.path, sizeof in.path, g_words[W_PATH]);
    putword(in.verdict, sizeof in.verdict, g_words[W_VERDICT]);
    if (in.start_ms <= base_start) in.start_ms = 0, in.starts = 0; /* that start was judged already */
    in.playing = in.start_ms && in.playing_ms >= in.start_ms; /* PLAYING after this AAC start */
    in.accepted = accepted;
    in.connected = connected;
    in.wireless = session && !strcmp(session, "wireless");
    in.verdict_fresh = fresh_verdict(in.gen, in.sess);
    in.now_ms = wpp_now_ms();
    int n, pcm;
    char boot[48], why[24];
    strike_read(&n, boot, &pcm, why);
    in.strike_n = n;
    in.pcm_run = phone_pcm_session(&in) ? pcm + 1 : 0;
    if (in.pcm_run) {
        char key[64];
        snprintf(key, sizeof key, "%s/%lld", in.gen, in.sess);
        if (!strcmp(key, g_pcm_voted_key))
            in.pcm_run = pcm; /* already written by a minute sample of this session */
    }
    *in_ = in;
    return have;
}

/* why this start's mode was lowered during the current session (stream_session_check), 0 none; a failed write is
 * tried no more in the session (its end judges again). g_lowered and its buffer are declared with the
 * strike helpers above: a verdict now sets them only after the canonical mode write succeeded. */
static int g_check_failed;

/* Six duration bins each for media arrival gaps and all-zero runs at the device. */
static void stream_histograms(const char *buf, long long v[12])
{
    static const char *const keys[] = {"ag200", "ag300", "ag500", "ag700", "ag1000", "ag2000",
                                       "zr200", "zr300", "zr500", "zr700", "zr1000", "zr2000"};
    for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++)
        if (field(buf, keys[i], &v[i])) v[i] = -1;
}

/* H4: the 1 s poll keeps reading the state after this boot's strike; only the
 * freshness check's /proc walk is skipped. A finished Start is latched in the
 * preload's ls_* keys; a jump of n folds several Starts into one row. */
static void stream_stop_rows(const char *buf, const char *session)
{
    long long n = 0, dur = 0, act = -1, stop = -1, units = 0, nz0 = 0, nz = 0, dev = 0, wait = 0, sess = 0;
    char gen[16] = "-", key[40];
    field(buf, "ls_n", &n);
    field(buf, "sess", &sess);
    word(buf, "gen", gen, sizeof gen);
    snprintf(key, sizeof key, "%s/%lld", gen, sess);
    if (strcmp(key, g_ls_key)) { /* another preload session: its count starts from nothing */
        snprintf(g_ls_key, sizeof g_ls_key, "%s", key);
        g_last_ls_n = 0;
    }
    if (n <= g_last_ls_n || g_stop_rows >= 6)
        return;
    field(buf, "ls_dur", &dur);
    field(buf, "ls_act", &act);
    field(buf, "ls_stop", &stop);
    field(buf, "ls_units", &units);
    field(buf, "ls_nz0", &nz0);
    field(buf, "ls_nz", &nz);
    field(buf, "ls_dev", &dev);
    field(buf, "ls_wait", &wait);
    long long h[12];
    stream_histograms(buf, h);
    if (!note("stream_stop gen=%s sess=%lld n=%lld dur=%lld act_ms=%lld stop_ms=%lld units=%lld "
              "own_nz0=%lld own_nz=%lld dev_nz=%lld resc_wait=%lld "
              "ag=%lld/%lld/%lld/%lld/%lld/%lld zr=%lld/%lld/%lld/%lld/%lld/%lld session=%s",
              gen, sess, n, dur, act, stop, units, nz0, nz, dev, wait, h[0], h[1], h[2], h[3], h[4], h[5],
              h[6], h[7], h[8], h[9], h[10], h[11], session))
        return; /* C7: refused by the writer: the next poll tries again, the credit of six is not spent */
    g_last_ls_n = n;
    g_stop_rows++;
}

/* A verdict in the LIVE producer's state is recorded at once by the 1 s poll (with the transport as its
 * label). The poll reads one small file; the strike's own I/O is in the child/child-safe helper above. */
void stream_verdict_check(const char *session)
{
    static char stale_key[64]; /* one row per (gen,sess), not one per second */
    char path[256], buf[4096], why[24] = "-", gen[16] = "-", verdict_why[24] = "-";
    long long ms = 0, sess = 0, units = 0, out = 0, nz = 0, nz0 = 0, devnz = 0, act = 0;
    follow_tick(); /* G1: the stock log's new lines while the Setups are awaited */
    sync_due_retry(); /* H4: a rename whose directory fsync failed, with the write backoff */
    snprintf(path, sizeof path, "%s/state", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    if (read_text(path, buf, sizeof buf) <= 0)
        return;
    stream_stop_rows(buf, session);
    setup_revoke(buf, session); /* G1(g) */
    /* D7/H4: once this boot has a strike, no verdict in this boot can count:
     * skip the freshness check's /proc walk, but not the state read above. */
    if (g_lowered || !g_poll_aac || g_flag_at_start || !access(flag_path(), F_OK)) {
        /* the strike is already recorded (or this is a restart): a cut may still have left the durable
         * n=2 with mode aac. Retry that one write with backoff, without another self-test or verdict. */
        int was = g_lowered != 0;
        finish_lowering();
        if (!was && g_lowered && log_sync()) /* G7: its row is outside any synced batch */
            note("verdict_log_sync_failed errno=%d", errno);
        return;
    }
    if (word(buf, "verdict", why, sizeof why) || !strcmp(why, "-"))
        return;
    field(buf, "verdict_ms", &ms);
    field(buf, "sess", &sess);
    field(buf, "win_units", &units);
    field(buf, "win_out", &out);
    field(buf, "own_nz", &nz); /* Start-scoped: unlike the lifetime counters, read as absolute */
    field(buf, "own_nz0", &nz0);
    field(buf, "dev_nz", &devnz); /* H5: Start-scoped device evidence */
    field(buf, "act_ms", &act);
    word(buf, "gen", gen, sizeof gen);
    word(buf, "verdict_why", verdict_why, sizeof verdict_why);
    char key[64];
    snprintf(key, sizeof key, "%s/%lld", gen, sess);
    if (!strcmp(key, stale_key))
        return; /* the same stale verdict was already announced for this session */
    if (!fresh_verdict(gen, sess)) {
        snprintf(stale_key, sizeof stale_key, "%s", key);
        note("stream_verdict_stale gen=%s sess=%lld verdict=%s session=%s", gen, sess, why, session);
        return;
    }
    record_verdict(strcmp(verdict_why, "-") ? verdict_why : why, ms, session, gen, sess, units, out, nz, nz0,
                   devnz, act);
}

/* The full path evidence in two key rows (one row would pass the writer's 384-byte cut): the same keys at
 * each minute sample and at the session's end. `idle_err` is the idle stock player's EOS/parser counter in
 * an own session: it is NOT a decoder fault and is never added to aac_err. */
static void stream_aac_rows(const struct stream_in *in, const char *when, const char *session)
{
    const char *tail = !strcmp(when, "minute") ? " sample=minute"
                     : !strcmp(when, "early") ? " sample=early" : "";
    if (!strcmp(in->advert, "-") && !strcmp(in->path, "-") && !in->own_units && !in->own_pcm && !in->rescued &&
        !in->switched && !strcmp(in->verdict, "-") && !strcmp(in->offer_why, "-") && !in->own_wait && !*when)
        return;
    /* H6: the verdict is latched for the life of the aap_service process. Its stamp does not change
     * across later sessions, so an unchanged verdict_ms (delta 0 against the previous session) is
     * from an earlier session and is marked `prev` rather than presented as this session's verdict. */
    const char *verdict = in->verdict;
    if (strcmp(verdict, "-") && in->verdict_ms > 0 && in->verdict_ms == base[K_VERDICT_MS] &&
        in->sess > base[K_SESS])
        verdict = "prev";
    long long idle_err = !strcmp(in->path, "own") ? in->errors : 0;
    /* the minute form prints only the fields that changed since this session's previous stream-aac/aac2 row (the
     * early row, a minute row or the first minute row, which prints them all): the unchanged ones are on the row
     * before, so a drive ended by a power cut keeps every value to its last minute; the constants (switch,
     * own_wait) and own_sched/own_aff stay on the early and end rows. Room for the agap row in the writer's
     * budget (test_car_session_fits_the_writer_budget). */
    enum { NA = 13, NB = 13 };
    char tok[NA + NB][48], key[64];
    static char base_key[64], base[NA + NB][48];
    snprintf(key, sizeof key, "%s/%lld", in->gen, in->sess);
    snprintf(tok[0], 48, "advert=%s", in->advert);
    snprintf(tok[1], 48, "path=%s", in->path);
    snprintf(tok[2], 48, "own_units=%lld", in->own_units);
    snprintf(tok[3], 48, "own_pcm=%lld", in->own_pcm);
    snprintf(tok[4], 48, "own_skip=%lld", in->own_skip);
    snprintf(tok[5], 48, "own_first_ms=%lld", in->own_first_ms);
    snprintf(tok[6], 48, "own_err=%lld", in->own_err);
    snprintf(tok[7], 48, "rescued=%lld", in->rescued);
    snprintf(tok[8], 48, "resc_ok=%lld", in->resc_ok);
    snprintf(tok[9], 48, "resc_wait=%lld", in->resc_wait);
    snprintf(tok[10], 48, "verdict=%s", verdict);
    snprintf(tok[11], 48, "verdict_why=%s", in->verdict_why);
    snprintf(tok[12], 48, "offer_why=%s", in->offer_why);
    snprintf(tok[13], 48, "verdict_ms=%lld", in->verdict_ms);
    snprintf(tok[14], 48, "own_drop=%lld", in->own_drop);
    snprintf(tok[15], 48, "own_cpu_ms=%lld", in->own_cpu_ms);
    snprintf(tok[16], 48, "first_write_ms=%lld", in->first_write_ms);
    snprintf(tok[17], 48, "win_units=%lld", in->win_units);
    snprintf(tok[18], 48, "win_out=%lld", in->win_out);
    snprintf(tok[19], 48, "xrun=%lld", in->xrun);
    snprintf(tok[20], 48, "own_q_max=%lld", in->own_q_max);
    snprintf(tok[21], 48, "own_rebuild=%lld", in->own_rebuild);
    snprintf(tok[22], 48, "stop_ms_max=%lld", in->stop_ms_max);
    snprintf(tok[23], 48, "dev_nz=%lld", in->dev_nz);
    snprintf(tok[24], 48, "own_nz=%lld", in->own_nz);
    snprintf(tok[25], 48, "idle_err=%lld", idle_err);
    int same = !strcmp(key, base_key);
    snprintf(base_key, sizeof base_key, "%s", key);
    if (!strcmp(when, "minute")) {
        for (int r = 0; r < 2; r++) {
            char row[384];
            int at = snprintf(row, sizeof row, "%s gen=%s sess=%lld", r ? "stream-aac2" : "stream-aac", in->gen,
                              in->sess), any = 0;
            for (int i = r ? NA : 0; i < (r ? NA + NB : NA); i++)
                if (!same || strcmp(tok[i], base[i])) {
                    at += snprintf(row + at, sizeof row - (size_t)at, " %s", tok[i]);
                    any = 1;
                }
            if (any)
                note("%s session=%s%s", row, session, tail);
        }
        memcpy(base, tok, sizeof base);
        return;
    }
    note("stream-aac gen=%s sess=%lld advert=%s path=%s own_units=%lld own_pcm=%lld own_skip=%lld "
         "own_first_ms=%lld own_err=%lld own_wait=%lld rescued=%lld resc_ok=%lld resc_wait=%lld switch=%lld "
         "switch_why=%s verdict=%s verdict_why=%s offer_why=%s session=%s%s", in->gen, in->sess, in->advert,
         in->path, in->own_units, in->own_pcm, in->own_skip, in->own_first_ms, in->own_err, in->own_wait,
         in->rescued, in->resc_ok, in->resc_wait, in->switched, in->switch_why, verdict, in->verdict_why,
         in->offer_why, session, tail);
    note("stream-aac2 gen=%s sess=%lld verdict_ms=%lld own_drop=%lld own_cpu_ms=%lld first_write_ms=%lld "
         "win_units=%lld win_out=%lld xrun=%lld own_q_max=%lld own_rebuild=%lld stop_ms_max=%lld dev_nz=%lld "
         "own_nz=%lld own_sched=%s own_aff=%s idle_err=%lld session=%s%s",
         in->gen, in->sess, in->verdict_ms, in->own_drop, in->own_cpu_ms, in->first_write_ms, in->win_units,
         in->win_out, in->xrun, in->own_q_max, in->own_rebuild, in->stop_ms_max, in->dev_nz, in->own_nz,
         in->own_sched, in->own_aff, idle_err, session, tail);
    memcpy(base, tok, sizeof base);
    if (!*when)
        *base_key = 0; /* a session's end: the next session's first minute row prints every field */
}

/* Keep the journal row name recognized by SAVE LOGS. The minute is reserved for agap. */
static void stream_histogram_row(const struct stream_in *in, const char *when, const char *session)
{
    if (!strcmp(when, "minute") || (strcmp(in->path, "own") && strcmp(in->path, "pcm")))
        return;
    long long h[12];
    stream_histograms(g_state_line, h);
    if (h[0] < 0) return; /* older producer without the session histograms */
    note("stream-cush gen=%s sess=%lld ag=%lld/%lld/%lld/%lld/%lld/%lld zr=%lld/%lld/%lld/%lld/%lld/%lld "
         "sample=%s session=%s", in->gen, in->sess, h[0], h[1], h[2], h[3], h[4], h[5],
         h[6], h[7], h[8], h[9], h[10], h[11], when, session);
}

/* H3: the arrival evidence that today only the end row carries, on a third
 * key row written at the early sample, each minute and at the end. `pcm_vote`
 * is a shadow of the phone-pcm run (the committed vote stays in the strike
 * file). A short drive ending in a power cut still has these numbers. */
static void stream_aac3_row(const struct stream_in *in, const char *when, const char *session)
{
    stream_histogram_row(in, when, session);
    if (!strcmp(when, "minute")) {
        /* H3/C4: only the session constants (gen, sess, pi) go in the early and end rows; every changing
         * field is here, so a drive ended by a power cut keeps them to its last minute */
        /* the arrival gaps (audio_ms gap200 gap1000 gap_max gap_at) are not repeated here: the minute's agap
         * row carries the playing time, the counts and every gap of 100 ms or more with its time
         * (stream_gap_rows); the early and end rows keep them */
        note("stream-aac3 starts=%lld stops=%lld rx=%lld aac_bytes=%lld pcm_bytes=%lld act_ms=%lld act_max=%lld "
             "own_fail=%s own_nz0=%lld pcm_vote=%d sample=%s session=%s",
             in->starts, in->stops, in->rx, in->aac_bytes, in->pcm_bytes, in->act_ms, in->act_max, in->own_fail,
             in->own_nz0, in->pcm_run, when, session);
        return;
    }
    note("stream-aac3 gen=%s sess=%lld starts=%lld stops=%lld rx=%lld aac_bytes=%lld pcm_bytes=%lld "
         "audio_ms=%lld gap200=%lld gap1000=%lld gap_max=%lld gap_at=%lld act_ms=%lld act_max=%lld "
         "own_fail=%s own_nz0=%lld pi=%d pcm_vote=%d sample=%s session=%s",
         in->gen, in->sess, in->starts, in->stops, in->rx, in->aac_bytes, in->pcm_bytes, in->audio_ms,
         in->gap200, in->gap1000, in->gap_max, in->gap_at, in->act_ms, in->act_max, in->own_fail,
         in->own_nz0, in->pi, in->pcm_run, when, session);
}

/* H3: the slot-repair/configuration evidence once at the early sample and at
 * the end (not only at the end, which a power cut never reaches). One writer. */
static void stream_repair_row(const struct stream_in *in, const char *when)
{
    struct stream_out out;
    stream_decide(in, &out);
    const char *tail = !strcmp(when, "early") ? " sample=early" : "";
    note("stream-repair media_player=%s slot_moved=%lld reactivated=%lld armed=%s offer=%s first=%s "
         "defaulted=%lld asc=%s unknown=%lld%s", out.player, in->slot_moved, in->reactivated, in->armed,
         in->offer, in->first, in->defaulted, in->asc, in->unknown_media_pushes, tail);
}

/* N1/G1: which audio streams the phone set up. The stock receiver logs both Setups at session start, long
 * before any music (Std lines):
 *   <hh:mm:ss.mmm> Std[] Info (: ) INF::ADSINK_CB::208::Setup callback for StreamType=AAP_AUDIO_STREAM_MEDIA. CodecType=<n>
 * and the same for AAP_AUDIO_STREAM_GUIDANCE. Under the AAC-only advert, guidance set up with no media
 * setup means the phone opened no media stream: music would be silent in every session.
 * The live log is FOLLOWED from the TCP accept (H2; the offer for a wired session): a one-time scan at the sample missed lines already sealed into
 * an archive (q9BT: 0.6 s after the Setups) and paired lines of other sessions. The stock logger
 * (/jci/tools/process-log under syslog-ng) appends in chunks of up to 1 KiB; past 512 KiB it archives
 * `log` into log_NNNN.tar.gz, advances count.bin (on success) and REMOVES `log`, and the next chunk
 * creates a new one. So the descriptor held here still reads the old file to its end, a rotation cuts
 * mid-line (the partial line carries over), and count.bin tells one rotation from two. */
enum { FOLLOW_TICK = 256 * 1024, SETUP_HOLD_MS = 5000, SETUP_LINE_MAX = 2048 };
static struct {
    int on, fd;            /* following this session; the file read now (-1: the next file is not there yet) */
    dev_t dev;
    ino_t ino;
    off_t at;              /* bytes of that file read */
    long count;            /* the logger's count.bin for that file (-1 unknown) */
    int lost, behind;      /* coverage not proven since the offer; the last tick did not reach the end */
    const char *why;       /* why coverage was lost: open|read|lost */
    int skip;              /* drop bytes up to the next newline */
    size_t len;
    char line[SETUP_LINE_MAX];
    int media, guidance;   /* the codecs seen, -1 none */
    long long guidance_ms; /* when the guidance line was read */
} F = {0, -1, 0, 0, 0, -1, 0, 0, 0, 0, 0, "", -1, -1, 0};
static int setup_line(const char *line, size_t len, int *codec)
{
    static const char tag[] = "::ADSINK_CB::", what[] = "Setup callback for StreamType=AAP_AUDIO_STREAM_";
    const char *t = memmem(line, len, tag, sizeof tag - 1);
    const char *w = t ? memmem(t, len - (size_t)(t - line), what, sizeof what - 1) : NULL;
    if (!w)
        return 0;
    w += sizeof what - 1;
    size_t left = len - (size_t)(w - line);
    int kind = left > 7 && !memcmp(w, "MEDIA. ", 7) ? 1 : left > 10 && !memcmp(w, "GUIDANCE. ", 10) ? 2 : 0;
    const char *c = kind ? memmem(w, left, "CodecType=", 10) : NULL;
    if (!c || c + 10 >= line + len || !isdigit((unsigned char)c[10]))
        return 0;
    long v = 0;
    for (const char *p = c + 10; p < line + len && isdigit((unsigned char)*p) && v <= 999; p++)
        v = v * 10 + (*p - '0');
    if (v > 999) /* the receiver's codec enum is small: anything else is not this line */
        return 0;
    *codec = (int)v;
    return kind;
}
static const char *oem_log(void)
{
    return setting("WAA_OEM_LOG", "/var/log/running_log/log");
}
/* count.bin beside the log: four bytes little endian (snapshot.c ring_committed), -1 when unreadable */
static long oem_count(void)
{
    char path[512];
    unsigned char b[5];
    snprintf(path, sizeof path, "%s", oem_log());
    char *slash = strrchr(path, '/');
    if (!slash || (size_t)(slash - path) + 11 > sizeof path)
        return -1;
    strcpy(slash + 1, "count.bin");
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    if (n != 4 || (b[3] & 0x80))
        return -1;
    return (long)(b[0] | (unsigned)b[1] << 8 | (unsigned)b[2] << 16 | (unsigned)b[3] << 24);
}
static void follow_close(void)
{
    if (F.fd >= 0)
        close(F.fd);
    F.fd = -1;
    F.on = 0;
}
static void follow_lost(const char *why)
{
    follow_close();
    if (!F.lost)
        F.why = why;
    F.lost = 1;
}
static void follow_feed(const char *buf, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char c = buf[i];
        if (F.skip) {
            F.skip = c != '\n';
            continue;
        }
        if (c != '\n') {
            if (F.len == sizeof F.line) { /* not a Setup line: drop it */
                F.len = 0;
                F.skip = 1;
            } else
                F.line[F.len++] = c;
            continue;
        }
        int codec = -1, kind = setup_line(F.line, F.len, &codec); /* set only for a Setup line (kind > 0) */
        F.len = 0;
        if (kind == 1)
            F.media = codec;
        else if (kind == 2) {
            if (F.guidance < 0)
                F.guidance_ms = wpp_now_ms();
            F.guidance = codec;
        }
    }
}
/* read the held file up to `end` within the tick's budget; -1 after a read error */
static int follow_read(off_t end, size_t *budget)
{
    static char buf[16384];
    while (F.at < end && *budget) {
        size_t want = sizeof buf;
        if ((off_t)want > end - F.at) want = (size_t)(end - F.at);
        if (want > *budget) want = *budget;
        ssize_t got = pread(F.fd, buf, want, F.at);
        if (got < 0) {
            follow_lost("read");
            return -1;
        }
        if (!got)
            break;
        follow_feed(buf, (size_t)got);
        F.at += got;
        *budget -= (size_t)got;
    }
    return 0;
}
/* -1, or 0 with the opened file's size in *size */
static int follow_open(off_t *size)
{
    F.fd = open(oem_log(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (F.fd < 0 || fstat(F.fd, &st) || !S_ISREG(st.st_mode)) {
        follow_lost("open");
        return -1;
    }
    F.dev = st.st_dev;
    F.ino = st.st_ino;
    F.at = 0;
    *size = st.st_size;
    return 0;
}
/* at the offer of an aac start: this file from its current end on */
static void follow_start(void)
{
    follow_close();
    F.lost = F.behind = F.skip = 0;
    F.why = "";
    F.len = 0;
    F.media = F.guidance = -1;
    F.on = 1;
    F.count = oem_count();
    struct stat st;
    if (lstat(oem_log(), &st) && errno == ENOENT)
        return; /* removed and not created again yet: all of the next file is this session's */
    off_t size;
    if (follow_open(&size))
        return;
    char last = '\n';
    F.at = size;
    if (F.at && pread(F.fd, &last, 1, F.at - 1) != 1)
        last = 0;
    F.skip = last != '\n'; /* the rest of a line begun before the offer */
}
/* the 1 s tick: what was appended since, across a rotation; one bounded read up to the size seen now */
static void follow_tick(void)
{
    if (!F.on)
        return;
    size_t budget = FOLLOW_TICK;
    struct stat ps;
    int have = !lstat(oem_log(), &ps);
    if (!have && errno != ENOENT) {
        follow_lost("open");
        return;
    }
    F.behind = 0;
    if (F.fd >= 0) {
        struct stat fs;
        if (fstat(F.fd, &fs)) {
            follow_lost("read");
            return;
        }
        if (fs.st_size < F.at) { /* truncated in place: what was written meanwhile is unknown */
            follow_lost("lost");
            return;
        }
        if (follow_read(fs.st_size, &budget))
            return;
        if (F.at < fs.st_size) {
            F.behind = 1; /* the budget ran out: the next tick goes on */
            return;
        }
        if (have && ps.st_dev == F.dev && ps.st_ino == F.ino)
            return;
        /* rotated: this file is complete (the logger removed it); the next one counts one step on */
        long c = oem_count();
        if (F.count < 0 || c != F.count + 1) {
            follow_lost("lost");
            return;
        }
        F.count = c;
        close(F.fd);
        F.fd = -1;
    }
    if (!have)
        return; /* the next file is not created yet */
    /* H7: a file found with the count unknown since the start (the log absent and count.bin unreadable
     * then) cannot be proven the first one since: an earlier file may have come and gone */
    if (!S_ISREG(ps.st_mode) || F.count < 0 || oem_count() != F.count) {
        follow_lost(S_ISREG(ps.st_mode) ? "lost" : "open");
        return;
    }
    off_t size;
    if (follow_open(&size) || follow_read(size, &budget))
        return;
    F.behind = F.at < size;
}
/* the rule's veto: anything of media arrived at the preload in this session (any arrival or a Start of a
 * media player) */
static int media_arrival(const struct stream_in *in)
{
    return in->rx || in->pcm_bytes || in->starts || in->pcm_starts || in->own_units || in->wrapped || in->adts ||
           in->pcm_media_pushes || in->rescued || in->aac_bytes;
}
/* the lowering is retried at every later sample until the mode write succeeds (Codex D8); H3: each retry
 * applies the media veto to the freshest state first */
static void setup_lower(const struct stream_in *in, const char *session)
{
    if (!g_setup_pending)
        return;
    if (g_lowered || media_arrival(in) || !mode_aac()) {
        g_setup_pending = 0;
        return;
    }
    if (mode_write_backed("stock", 0, "no-media-setup"))
        return;
    g_setup_pending = 0;
    g_lowered = "no-media-setup";
    g_setup_revocable = 1;
    note("stream_lowered why=no-media-setup session=%s", session);
}
/* G1(g) (Fable): a phone may set media up lazily. A no-media-setup lowering written in THIS boot is
 * undone when a wireless session of this boot then shows media arriving at the preload (own_rx, PCM
 * bytes, a Start of a media player) under the AAC-only advert (H1) in the state the 1 s poll reads anyway. Kept in memory only: a
 * daemon restarted within the boot leaves the lowering in place. */
static void setup_revoke(const char *buf, const char *session)
{
    long long rx = 0, pcm = 0, starts = 0, pstarts = 0;
    char advert[8];
    /* H1: only media under an AAC-only advert says the phone sets AAC media up; PCM played under the stock
     * advert of a later session proves nothing about it (silent sessions would alternate) */
    if (!g_setup_revocable || strcmp(session, "wireless") || word(buf, "advert", advert, sizeof advert) ||
        strcmp(advert, "aac"))
        return;
    field(buf, "own_rx", &rx);
    field(buf, "pcm_bytes", &pcm);
    field(buf, "starts", &starts);
    field(buf, "pcm_starts", &pstarts);
    if (rx > 0 || pcm > base[11] || starts > base[1] || pstarts > base[17])
        setup_revoke_write(session);
}
/* 1 when the mode went back to aac. H3: a failed read keeps the revocation armed (the next poll or the end
 * tries again); a mode file that is gone or says anything else was written by someone else since. */
static int setup_revoke_write(const char *session)
{
    char mode[64];
    ssize_t n = read_text(mode_path(), mode, sizeof mode);
    if (n <= 0 && !(n < 0 && errno == ENOENT))
        return 0;
    if (n <= 0 || strcmp(mode, "stock\nwhy=no-media-setup\n")) {
        g_setup_revocable = 0;
        return 0;
    }
    if (mode_write_backed("aac", 0, "-"))
        return 0;
    g_setup_revocable = 0;
    if (g_lowered && !strcmp(g_lowered, "no-media-setup"))
        g_lowered = 0;
    note("stream_setup_revoked session=%s", session);
    if (log_sync())
        note("setup_log_sync_failed errno=%d", errno);
    return 1;
}
/* H2: an offer can wait minutes for the phone while the stock log rotates every 17-64 s (and the 1 s tick
 * runs only from the activation): followed from the offer, two rotations before the first tick lose the
 * coverage. The Setup lines come seconds after the accept, so a session's coverage starts there. */
void stream_accepted(void)
{
    if (!g_follow_accept)
        return;
    g_follow_accept = 0;
    follow_start();
}
void stream_setup_joined(void)
{
    g_follow_accept = 0;
    follow_lost("lost");
}
/* at the early sample when guidance was read (and media too, or the guidance is SETUP_HOLD_MS old),
 * else at the first minute sample with a line (up to the third, H11): one row, then the follower stops */
static void stream_setup_check(const struct stream_in *in, const char *session, int minute)
{
    if (g_setup_state == 2) {
        setup_lower(in, session);
        return;
    }
    if (strcmp(in->advert, "aac")) {
        g_setup_state = 2; /* not an AAC-only advert: nothing to ask of this session */
        follow_close();
        return;
    }
    if (!F.on && !F.lost)
        follow_lost("lost"); /* nothing followed this session from its offer */
    follow_tick();
    /* Fable: Setups are flushed in batches; guidance without media is decided no earlier than
     * SETUP_HOLD_MS after the guidance line was read (a media line in a later batch still counts) */
    const char *hs = setting("WAA_SETUP_HOLD_MS", ""); /* fixture-only */
    long long hold = *hs ? atoll(hs) : SETUP_HOLD_MS;
    int young = F.guidance >= 0 && F.media < 0 && wpp_now_ms() - F.guidance_ms < hold;
    /* H11: no line read yet: the minute samples keep following, up to the third (the owner's sessions had
     * them 0.5-51.5 s after the activation); a young guidance line waits one more minute */
    int none = F.guidance < 0 && F.media < 0;
    if (minute && g_setup_minutes < 4)
        g_setup_minutes++;
    if (!F.lost && (young || (!minute && (F.guidance < 0 || F.behind)) || (minute && none && g_setup_minutes < 3)))
        return;
    if (F.behind)
        follow_lost("lost"); /* the minute could not read up to now */
    g_setup_state = 2;
    follow_close();
    if (F.media < 0 && F.guidance < 0) {
        note("stream_setup n/a why=%s session=%s", F.lost ? F.why : "absent", session);
        return;
    }
    char m[12] = "none", g[12] = "none"; /* codecs are 0..999 (setup_line) */
    if (F.media >= 0) snprintf(m, sizeof m, "%d", F.media);
    if (F.guidance >= 0) snprintf(g, sizeof g, "%d", F.guidance);
    note("stream_setup media=%s guidance=%s cov=%s session=%s", m, g, F.lost ? "lost" : "ok", session);
    /* the rule: guidance set up, media not, in a range followed from the accept, and nothing of media
     * arrived at the preload (any arrival or a Start of a media player vetoes) */
    /* Fable N1-C: only a wireless session (a wired one may be another phone on the cable) */
    if (F.lost || F.guidance < 0 || F.media >= 0 || media_arrival(in) || strcmp(session, "wireless") || g_lowered ||
        !mode_aac())
        return;
    g_setup_pending = 1;
    setup_lower(in, session);
}

/* H2: one early sample per session, 20 s after activation (main.c's timer),
 * on the daemon's existing timer path - never a stock thread or a new poll.
 * main.c issues the one extra log_sync() after these rows (counted in logw). */
void stream_early_sample(const char *session)
{
    struct stream_in in;
    long long v[NKEYS];
    if (!gather(&in, v, 1, 1, session))
        return;
    stream_aac_rows(&in, "early", session);
    stream_aac3_row(&in, "early", session);
    if (strcmp(in.offer, "-") || in.slot_moved || in.reactivated)
        stream_repair_row(&in, "early");
    stream_setup_check(&in, session, 0);
    pcm_run_sample(&in); /* G3 */
    miss_clear(0); /* H5 */
}

static int requested_playback;

static int playback_requested(const struct stream_in *in, long long pid)
{
    long long rx_base = pid == base_rx_pid && in->sess == base_rx_sess && !strcmp(in->gen, base_rx_gen) ? base_rx : 0;
    return in->wireless && !in->audio_ms &&
           (in->starts || in->pcm_starts || in->rx > rx_base || in->own_units || in->pcm_media_pushes);
}

int stream_requested_playback(void)
{
    return requested_playback;
}

void stream_minute_row(const char *session)
{
    struct stream_in in;
    long long v[NKEYS];
    requested_playback = 0;
    g_stop_rows = 0; /* H4: a fresh credit of six stop rows each minute */
    stream_gap_rows();
    if (!gather(&in, v, 1, 1, session))
        return;
    requested_playback = playback_requested(&in, v[0]);
    stream_aac_rows(&in, "minute", session);
    stream_aac3_row(&in, "minute", session);
    stream_setup_check(&in, session, 1);
}

/* The minute sample of an active wireless OR wired session (main.c): the same freshness rule as the 1 s poll,
 * and the older counter rules only for a state that reports no path. */
void stream_session_check(const char *session)
{
    struct stream_in in;
    long long v[NKEYS];
    stream_verdict_check(session);
    miss_clear(0); /* H5: a CONNECTED clear that failed, retried while its miss is still saved */
    if (g_lowered || g_check_failed || !gather(&in, v, 1, 1, session)) return;
    if (strcmp(in.verdict, "-") && in.verdict_fresh)
        record_in(&in, session);
    if (g_lowered) return;
    {
        int n, pcm;
        char boot[48], why[24];
        strike_read(&n, boot, &pcm, why);
        if (!strike_clear_healthy(&in, &n, &pcm, boot))
            pcm_run_break(&in, n, &pcm, boot, why); /* G3: at the minute, not only at an orderly end */
        /* H7: a phone-pcm vote reaches flash at the first minute sample, not
         * only at an orderly end (a drive ends with a power cut). pcm_run is
         * the saved count + 1, so after this write the file already holds it:
         * the next minute of the same session writes nothing. */
        int vote = in.pcm_run > 2 ? 2 : in.pcm_run; /* F1: the record holds 0..2, as at the end */
        if (in.wireless && vote > pcm) {
            int rc = strike_write_backed(n, boot, vote, why);
            if (rc == -1) {
                note("stream_pcm_vote write=failed n=%d pcm=%d", n, vote);
            } else if (!rc) {
                snprintf(g_pcm_voted_key, sizeof g_pcm_voted_key, "%s/%lld", in.gen, in.sess);
            }
        }
    }
    /* F1: a durable run of 2 (this minute's vote, or one a cut left with mode aac) lowers now */
    finish_lowering();
    if (g_lowered) return;
    const char *bad = broken(&in);
    if (!bad) return;
    if (mode_write_backed("stock", 0, bad)) {
        g_check_failed = 1;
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
    stream_gap_rows();
    int have = gather(&in, v, accepted, connected, session);
    requested_playback = have && connected && playback_requested(&in, v[0]);
    /* the end path uses exactly the poll's freshness rule: an old verdict cannot undo a fresh INSTALL */
    if (strcmp(in.verdict, "-") && in.verdict_fresh) {
        in.strike_n = record_in(&in, session);
    }
    /* C2: the canonical verdict mode write is finish_lowering's (aac-dead, from the durable record),
     * never stream_decide's detailed reason: finish a committed n=2 here and judge without it */
    if (in.strike_n >= 2)
        finish_lowering();
    in.strike_n = 0;
    g_cleared_n = 0; /* G4: the cleared strike was this session's; a later session starts from nothing */
    /* the adapter keeps the longest gap per player: it is this session's only if it ended after the last row's */
    if (in.gap_at <= base_gap_at) in.gap_at = in.gap_max = 0;
    else base_gap_at = in.gap_at;
    int was_lowered = g_lowered != 0;
    setup_lower(&in, session); /* G1: a confirmed no-media-setup lowering still pending (H3: unless media came) */
    /* H3: media under the AAC-only advert in the end state (after the last poll) revokes this boot's
     * no-media-setup lowering before the end row is formatted */
    if (g_setup_revocable && in.wireless && !strcmp(in.advert, "aac") && media_arrival(&in) &&
        setup_revoke_write(session)) {
        snprintf(in.file_mode, sizeof in.file_mode, "aac");
        in.misses = 0;
    }
    stream_decide(&in, &out);
    /* B10: the canonical aac-dead write already happened in record_verdict/finish_lowering. Do not
     * write the mode a second time with the specific verdict_why: that detail belongs in the verdict
     * row, and the mode file must have one writer. */
    int verdict_lowered = g_lowered != 0;
    if (g_lowered) { /* lowered during the session: the file already says it */
        out.why = g_lowered;
        snprintf(out.next, sizeof out.next, "stock");
    }
    g_lowered = 0;
    g_check_failed = 0;
    g_pcm_voted_key[0] = 0; /* the end closes this session: its next vote (if any) is another one */
    g_setup_state = 0;      /* N1: the next session (a wired one has no offer start) looks again */
    g_setup_pending = 0;
    g_setup_minutes = 0;
    g_follow_accept = 0;
    follow_close();
    {
        int n, pcm, broke = 0;
        char boot[48], why[24];
        strike_read(&n, boot, &pcm, why);
        if (!strike_clear_healthy(&in, &n, &pcm, boot)) {
            /* D6: two WIRELESS PCM sessions in a row; AAC in this session breaks the run (C3/G3) */
            broke = pcm_run_break(&in, n, &pcm, boot, why);
            if (in.pcm_run)
                pcm = in.pcm_run > 2 ? 2 : in.pcm_run;
        }
        int vote = -1;
        if (!broke && in.wireless && (pcm || n))
            vote = strike_write_backed(n, boot, pcm, why);
        if (!verdict_lowered && !strcmp(out.why, "phone-pcm")) {
            /* G6: as at the minute, the vote is committed first and finish_lowering (the one phone-pcm
             * mode writer) lowers from the durable pcm=2; a denied vote lowers nothing */
            if (!vote)
                finish_lowering();
            if (g_lowered) {
                verdict_lowered = 1;
                was_lowered = 0; /* G7: lowered here, at the end */
                g_lowered = 0;
            } else {
                out.why = "-";
                snprintf(out.next, sizeof out.next, "%s", in.file_mode);
                out.misses = in.misses;
            }
        }
    }
    int changed = !verdict_lowered && have && (strcmp(out.next, in.file_mode) || out.misses != in.misses || out.stamp);
    int wrote = changed && !mode_write_backed(out.next, out.misses, out.why);
    /* G7: a lowering first committed at this end (its rows below are in no synced sample batch) */
    int end_lowered = (wrote && !strcmp(out.next, "stock")) || (verdict_lowered && !was_lowered);
    if (wrote && !strcmp(out.why, "derived-no-connect"))
        g_noconnect_revocable = 1; /* H13 */
    char at[24] = "-", tail[40] = "";
    if (in.gap_at) snprintf(at, sizeof at, "%lld", in.gap_at);
    /* D10c: the shim's xml_why (why the stock attribute file was served) on a stock row. One tail field:
     * a stock start never rewrites the mode, so write=failed and xml_why cannot both apply. */
    if (!strcmp(in.xml, "stock"))
        snprintf(tail, sizeof tail, " xml_why=%s", in.xml_why);
    else if (changed && !wrote)
        snprintf(tail, sizeof tail, " write=failed");
    /* H6: on the own path the stock player is idle; its starts/PLAYING/refusal counters
     * describe work we did not do. Print '-' instead of presenting them as ours. */
    int own = !strcmp(in.path, "own");
    char aac_starts[24], playing[8], push_wait[24], wait_run[24];
    if (own) {
        strcpy(aac_starts, "-"); strcpy(playing, "-"); strcpy(push_wait, "-"); strcpy(wait_run, "-");
    } else {
        snprintf(aac_starts, sizeof aac_starts, "%lld", in.starts);
        snprintf(playing, sizeof playing, "%d", (int)in.playing);
        snprintf(push_wait, sizeof push_wait, "%lld", in.push_wait);
        snprintf(wait_run, sizeof wait_run, "%lld", in.wait_run);
    }
    note("stream mode=%s xml=%s media=%s aac_frames=%lld aac_err=%lld aac_starts=%s playing=%s next=%s why=%s "
         "own_fail=%s misses=%u aac_bytes=%lld pcm_bytes=%lld audio_ms=%lld gap200=%lld gap1000=%lld gap_max=%lld "
         "gap_at=%s push_wait=%s wait_run=%s%s",
         in.mode, in.xml, out.media, out.aac_frames,
         own ? 0 : in.errors + in.push_fail + in.oversize + in.no_config + in.bad_config,
         aac_starts, playing, have ? out.next : "-", out.why, in.own_fail, out.misses, in.aac_bytes, in.pcm_bytes,
         in.audio_ms, in.gap200, in.gap1000, in.gap_max, at, push_wait, wait_run, tail);
    stream_aac_rows(&in, "", session);
    stream_aac3_row(&in, "end", session);
    /* the slot repair's row: only when the adapter took part in an AAC offer or repaired the slot */
    if (strcmp(in.offer, "-") || in.slot_moved || in.reactivated)
        stream_repair_row(&in, "end");
    /* F3: the rows above compare against the previous session's base (verdict=prev) */
    memcpy(base, v, sizeof base);
    g_late.armed = g_present[K_SESS];
    g_late.end_ms = in.now_ms;
    g_late.gap_at = base_gap_at;
    g_late.sess = in.sess;
    snprintf(g_late.gen, sizeof g_late.gen, "%s", in.gen);
    snprintf(g_late.session, sizeof g_late.session, "%s", session);
    if (in.start_ms) base_start = in.start_ms;
    if (end_lowered && log_sync())
        note("end_log_sync_failed errno=%d", errno);
}

void stream_end_reread(void)
{
    long long v[NKEYS], s, p, g, at, u, w;
    if (!g_late.armed)
        return;
    g_late.armed = 0;
    stream_gap_rows(); /* the record the deinit finished (the preload's gap thread wakes at the deinit) */
    counters(v, &s, &p, &g, &at, &u, &w);
    long long now = wpp_now_ms();
    /* the ended session's player only (the preload's sess moves at the next session's open), a gap that
     * ended after the end read and before now */
    if (v[K_SESS] != g_late.sess || strcmp(g_words[W_GEN], g_late.gen) || at <= g_late.gap_at ||
        at <= g_late.end_ms || at > now)
        return;
    note("stream_late_gap gen=%s sess=%lld gap_max=%lld gap_at=%lld after_ms=%lld session=%s", g_late.gen,
         g_late.sess, g, at, at - g_late.end_ms, g_late.session);
    if (at > base_gap_at)
        base_gap_at = at; /* the next session's rows: not theirs */
}

/* The daemon's re-run of the on-car self-test (SPEC.md "The design" 1): the installer normally wrote the
 * marker, but a mode file that says aac with no marker (or one of another build) must not reach a session.
 * The work is in one child, at least SELFTEST_BOOT_MS after boot, never in the main loop: file I/O here
 * stalls for seconds on this unit's flash. The script self-bounds at about 15.3 s; our hard bound is 20 s
 * (4.7 s of margin on a car that may be slower than qemu). If the hard bound cuts the script, the marker
 * must read `fail why=timeout` and the whole process group is killed, so no decoder child survives. */
enum { SELFTEST_BOOT_MS = 30000, SELFTEST_LIMIT_MS = 20000 };
static pid_t selftest_child;
static int g_selftest_repair; /* a repair re-run of a timeout marker: a pass writes mode aac for the next start */

static const char *selftest_path(void)
{
    return setting("WAA_SELFTEST", "/data_persist/mx5-aa-dr/waa/aac-selftest");
}
static const char *payload_dir(void)
{
    return setting("WAA_PAYLOAD_DIR", "/data_persist/mx5-aa-dr/waa");
}
static long long boot_ms(void)
{
    const char *override = setting("WAA_SELFTEST_BOOT_MS", ""); /* fixture-only: the car reads CLOCK_BOOTTIME */
    struct timespec t;
#ifndef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME 7
#endif
    if (*override)
        return atoll(override);
    return clock_gettime(CLOCK_BOOTTIME, &t) ? 0 : (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static int atomic_marker(const char *path, const char *text)
{
    char tmp[256];
    if (snprintf(tmp, sizeof tmp, "%s.new.%ld", path, (long)getpid()) >= (int)sizeof tmp)
        return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    size_t len = strlen(text);
    int ok = write(fd, text, len) == (ssize_t)len && !fsync(fd);
    close(fd);
    if (!ok || rename(tmp, path)) {
        unlink(tmp);
        return -1;
    }
    return 0;
}
/* The child: a fail reason is one of the marker's five tokens; "timeout" is our hard bound. */
static void selftest_child_run(void)
{
    pid_t parent = getppid();
    for (int fd = 3; fd < 1024; fd++)
        close(fd);
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
        _exit(1);
    if (nice(19) < 0) {}
    /* A fixture's `WAA_SELFTEST_BOOT_MS=0` means "the boot is already old enough", not "the clock is
     * still at zero": without this the wait loop would sleep until the alarm on a test unit. */
    const char *boot_override = setting("WAA_SELFTEST_BOOT_MS", "");
    int boot_now = *boot_override && !strcmp(boot_override, "0");
    /* Codex A06 / Fable N6: the boot-age wait is NOT part of the script's budget. Arming the alarm here
     * used to kill a healthy child before it had even started. */
    while (!boot_now && boot_ms() < SELFTEST_BOOT_MS)
        sleep(1);
    alarm(SELFTEST_LIMIT_MS / 1000 + 5); /* a backstop if the monotonic clock stops on this unit */
    long long deadline = wpp_now_ms() + SELFTEST_LIMIT_MS; /* absolute, armed after the boot wait */
    char tmpl[128], script[256], clip[256], line[256] = "";
    snprintf(tmpl, sizeof tmpl, "/tmp/waa-selftest.XXXXXX");
    if (!mkdtemp(tmpl))
        _exit(1);
    snprintf(script, sizeof script, "%s/aac-selftest.sh", payload_dir());
    snprintf(clip, sizeof clip, "%s/aac-selftest.aac", payload_dir());
    int p[2];
    if (pipe(p)) {
        rmdir(tmpl);
        _exit(1);
    }
    pid_t g = fork();
    if (g == 0) {
        setpgid(0, 0);
        close(p[0]);
        dup2(p[1], STDOUT_FILENO);
        close(p[1]);
        execl("/bin/sh", "sh", script, clip, tmpl, (char *)NULL);
        _exit(127);
    }
    int status = 0, expired = 0;
    if (g > 0) {
        close(p[1]);
        fcntl(p[0], F_SETFL, O_NONBLOCK);
        size_t used = 0;
        /* Wait for the script's OWN exit up to the deadline. A readable pass line is not a reason to
         * kill the group: the old code read `pass ms=1530 bytes=581632`, SIGKILLed the group and then
         * classified the resulting signal 9 as timeout. */
        for (;;) {
            ssize_t n = read(p[0], line + used, sizeof line - 1 - used);
            if (n > 0) {
                used += (size_t)n;
                line[used] = 0;
            }
            if (waitpid(g, &status, WNOHANG) == g)
                break;
            long long left = deadline - wpp_now_ms();
            if (left <= 0) {
                expired = 1;
                kill(-g, SIGKILL); /* hard backstop: only at the absolute expiry */
                while (waitpid(g, &status, 0) < 0 && errno == EINTR) {}
                break;
            }
            struct pollfd f = {p[0], POLLIN, 0};
            poll(&f, 1, left < 100 ? (int)left : 100);
        }
        /* drain whatever the script wrote before it exited (a pass line and its newline) */
        for (;;) {
            ssize_t n = read(p[0], line + used, sizeof line - 1 - used);
            if (n <= 0) break;
            used += (size_t)n;
            line[used] = 0;
        }
    }
    close(p[0]);
    size_t k = strcspn(line, "\n");
    line[k] = 0;
    char ms[24] = "", bytes[24] = "", why[24] = "";
    int exited = expired ? -1 : (WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    int pass = exited == 0 && !strncmp(line, "pass ms=", 8) &&
               !word(line, "ms", ms, sizeof ms) && !word(line, "bytes", bytes, sizeof bytes);
    if (!pass) {
        word(line, "ms", ms, sizeof ms); /* keep the script's wall time in the marker */
        if (exited < 0)
            snprintf(why, sizeof why, "timeout");
        else if (word(line, "why", why, sizeof why))
            snprintf(why, sizeof why, "missing");
        if (strcmp(why, "eos") && strcmp(why, "error") && strcmp(why, "short") &&
            strcmp(why, "timeout") && strcmp(why, "missing"))
            snprintf(why, sizeof why, "missing");
        snprintf(line, sizeof line, "fail why=%s ms=%s", why, *ms ? ms : "0");
    }
    char marker[320];
    snprintf(marker, sizeof marker, "%s build=%s\n", line, build_id());
    int marked = !atomic_marker(selftest_path(), marker);
    /* SPEC2 Additions: a pass in the repair run writes aac for the NEXT start (this start is stock).
     * C1: only over its own pass marker: aac beside a non-pass marker makes the shim choose the derived
     * files while the preload opens stock. G9: next=aac is announced only after that write succeeded. */
    int next_aac = pass && g_selftest_repair && marked && !mode_write_backed("aac", 0, "-");
    if (marked)
        /* the new marker's measured ms/bytes belong in the same-boot result row too (Codex B09) */
        note("stream_selftest_result %s why=%s ms=%s bytes=%s%s", pass ? "pass" : "fail", pass ? "-" : why,
             *ms ? ms : "0", pass ? bytes : "0", next_aac ? " next=aac" : "");
    if (!pass) {
        char reason[48];
        snprintf(reason, sizeof reason, "selftest-%s", why);
        mode_write_backed("stock", 0, reason);
    } else if (next_aac)
        note("stream_selftest_repair mode=aac next=start");
    rmdir(tmpl);
    _exit(0);
}
void stream_selftest_reap(int block)
{
    if (!selftest_child)
        return;
    int status;
    pid_t done;
    while ((done = waitpid(selftest_child, &status, block ? 0 : WNOHANG)) < 0 && errno == EINTR) {}
    if (!done)
        return;
    selftest_child = 0;
}

/* B11: on the car the daemon starts before aap_service, so the preload has not made /tmp/waa-aac yet.
 * Make and validate the same private directory (0700, this uid, no group/other bits, never a symlink)
 * the preload expects in state.c before claiming the once-per-boot repair token. */
static int aac_dir_ready(void)
{
    const char *dir = setting("WAA_AAC_DIR", "/tmp/waa-aac");
    struct stat st;
    if (mkdir(dir, 0700) && errno != EEXIST)
        return 0;
    return !lstat(dir, &st) && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077);
}
/* Fable B10: a cut between the temp write and the rename of a mode/strike file leaves
 * <name>.new.<pid>.<n>. Those are ours, unlike any other file in the installer directory. */
static void cleanup_write_temps(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d)
        return;
    while ((e = readdir(d))) {
        char *p = strstr(e->d_name, ".new.");
        if (!p)
            continue;
        const char *q = p + 5;
        if (!isdigit((unsigned char)*q))
            continue;
        while (isdigit((unsigned char)*q)) q++;
        if (*q++ != '.' || !isdigit((unsigned char)*q))
            continue;
        while (isdigit((unsigned char)*q)) q++;
        if (*q)
            continue;
        char path[512];
        if (snprintf(path, sizeof path, "%s/%s", dir, e->d_name) < (int)sizeof path)
            unlink(path);
    }
    closedir(d);
}
/* B04: a pass marker only proves repair when this build wrote it AND INSTALL's derived attribute
 * files are still there — without them the shim would serve stock even after mode says aac. */
static int derived_ready(void)
{
    const char *dir = payload_dir();
    static const char *const names[] = {"aap-ucp.aac.xml", "aap-plain.aac.xml"};
    char path[512], buf[256];
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) {
        struct stat st;
        if (snprintf(path, sizeof path, "%s/%s", dir, names[i]) >= (int)sizeof path)
            return 0;
        if (lstat(path, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 022))
            return 0;
        /* F2: the files are several KB; only the header (line 2) is needed, so read just its first
         * bytes (read_text refuses a file that fills the buffer) */
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            return 0;
        ssize_t n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n <= 0)
            return 0;
        buf[n] = 0;
        if (!strstr(buf, "waa-derived mode=aac"))
            return 0;
    }
    return 1;
}
static void cleanup_own_temps(const char *path)
{
    char dir[512];
    if (snprintf(dir, sizeof dir, "%s", path) >= (int)sizeof dir)
        return;
    char *slash = strrchr(dir, '/');
    if (slash)
        *slash = 0;
    cleanup_write_temps(dir);
}
void stream_selftest_start(void)
{
    char path[256], buf[512], line[256] = "(absent)", want[16] = "-", mode[512] = "";
    int dir_ok = aac_dir_ready();
    cleanup_own_temps(mode_path());
    cleanup_own_temps(strike_path());
    snprintf(path, sizeof path, "%s", selftest_path());
    if (read_text(path, buf, sizeof buf) > 0) {
        size_t k = strcspn(buf, "\n");
        if (k && k < sizeof line) {
            memcpy(line, buf, k);
            line[k] = 0;
        }
    }
    /* One row at every daemon start, with the strike record as read (a count carried from an earlier boot
     * was invisible before): strike_boot says whether it belongs to this boot, why= is its latest reason. */
    int strike_n = 0, strike_pcm = 0;
    char sboot[48], swhy[24] = "-", s_boot[8] = "none";
    if (!access(strike_path(), F_OK)) {
        strike_read(&strike_n, sboot, &strike_pcm, swhy);
        snprintf(s_boot, sizeof s_boot, "%s", strcmp(sboot, g_boot) ? "other" : "same");
    }
    /* Fable B5: one startup row also says which mode (and why) this start saved, so a later stock-only
     * drive can still explain a lowering whose deciding row has rotated away. */
    char smode[8] = "-", smode_why[24] = "-", mbuf[128];
    if (read_text(mode_path(), mbuf, sizeof mbuf) > 0) {
        size_t k = strcspn(mbuf, "\n");
        if (k && k < sizeof smode) {
            memcpy(smode, mbuf, k);
            smode[k] = 0;
        }
        word(mbuf, "why", smode_why, sizeof smode_why);
    }
    note("stream_selftest %s mode=%s why=%s strike=%d pcm=%d strike_boot=%s strike_why=%s", line, smode,
         smode_why, strike_n, strike_pcm, s_boot, swhy);
    /* B10: a power cut between the durable second strike and the mode replacement is finished here,
     * before any session, with one row and no self-test re-run. */
    finish_lowering();
    if (!dir_ok) {
        note("stream_selftest private_dir=failed");
        return;
    }
    int aac = mode_aac();
    if (!aac) {
        char retry[256], why[24] = "-", ms[24] = "-", bytes[24] = "-";
        snprintf(retry, sizeof retry, "%s/selftest-retry", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
        snprintf(path, sizeof path, "%s", mode_path());
        int have_mode = read_text(path, mode, sizeof mode) > 0;
        word(line, "build", want, sizeof want);
        /* B04: a power cut between INSTALL's/child's PASS marker and the mode write leaves both files
         * disagreeing. Finish the transition from that marker: no second self-test, and no "repaired"
         * row unless the marker, the derived files and the saved mode all agree. */
        if (have_mode && !strncmp(mode, "stock\n", 6) && !word(mode, "why", why, sizeof why) &&
            !strcmp(why, "selftest-timeout") && !strncmp(line, "pass ms=", 8) &&
            !word(line, "ms", ms, sizeof ms) && !word(line, "bytes", bytes, sizeof bytes) &&
            !strcmp(want, build_id()) && derived_ready()) {
            if (!mode_write_backed("aac", 0, "-"))
                note("stream_selftest_repair mode=aac next=start");
            return;
        }
        /* SPEC2 Additions: one repair re-run per boot when INSTALL settled on stock because the test
         * timed out and this build's marker still says timeout. */
        if (!have_mode || strncmp(mode, "stock\n", 6) ||
            word(mode, "why", why, sizeof why) || strcmp(why, "selftest-timeout") ||
            !access(retry, F_OK))
            return;
        if (strcmp(want, build_id()) || strncmp(line, "fail why=timeout", 16))
            return;
        int fd = open(retry, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0)
            return;
        close(fd);
        g_selftest_repair = 1;
    } else {
        word(line, "build", want, sizeof want);
        if (!strcmp(want, build_id()) && !strncmp(line, "pass ms=", 8))
            return; /* a fresh marker from this build's INSTALL */
        /* C1: mode aac beside this build's non-pass marker (a cut or a failed marker write between
         * the pair) is re-tested like a stale marker: a pass writes the marker, a fail writes stock */
    }
    pid_t p = fork();
    if (p < 0)
        return;
    if (!p) {
        selftest_child_run();
        _exit(0);
    }
    selftest_child = p;
}

/* The preload's arrival-gap records (waa/aacfix/README.md "Every arrival gap"; gaps.c writes <WAA_AAC_DIR>/gaps: a
 * header "gaps=1 pid=<pid> rseq=<newest>" and the newest GAP_KEEP finished records, one a line). Each record not
 * printed yet (by its rseq within the preload's pid) becomes one agap row and, for a long list, continuation rows
 * agap r=<rseq>.<i> (at most 240 list characters on the first and 330 on each next; the histogram can
 * shorten the first part to fit the writer's 383-byte limit). lost= records the file no longer held. A restarted daemon prints the
 * file's records again (the reader drops a record seen twice). */
static struct { int pid; unsigned long long rseq; unsigned closed; long long minute_end; } g_gap;
/* Touch publishes the score boundary immediately. Consult it at scoring
 * time even while the stop helper is still collecting and has not fenced
 * daemon shutdown. Keep the fallback for stops without a touch dialog. */
static long long radio_stop;
static int radio_tail_missing;
void stream_radio_stop(long long at)
{
    if (radio_stop) return;
    char path[512], text[32], newline, extra;
    long long owner_at;
    if (snprintf(path, sizeof path, "%s/radio-stop", setting("WAA_AAC_DIR", "/tmp/waa-aac")) >= (int)sizeof path)
        return;
    if (read_text(path, text, sizeof text) > 0 &&
        sscanf(text, "%lld%c%c", &owner_at, &newline, &extra) == 2 && newline == '\n' && owner_at > 0 && owner_at <= wpp_now_ms()) {
        radio_stop = owner_at;
    } else if (at > 0) {
        radio_stop = at;
        snprintf(text, sizeof text, "%lld\n", at);
        if (aac_dir_ready()) atomic_marker(path, text);
    }
}

long long stream_radio_duration(long long at, long long ms)
{
    stream_radio_stop(0);
    if (!radio_stop) return ms;
    if (at >= radio_stop) return 0;
    return ms > radio_stop - at ? radio_stop - at : ms;
}

void (*gap_preview_hook)(int pid, unsigned long long r, long long from, long long to,
                         unsigned n200, unsigned n1000);
void (*gap_hook)(int pid, unsigned long long r, long long from, long long to,
                 long long play_ms, unsigned n200, unsigned n1000);
static void read_gap_rows(int changed_only)
{
    static char text[16384];
    static struct stat seen;
    char path[512];
    snprintf(path, sizeof path, "%s/gaps", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    struct stat file;
    if (changed_only && (stat(path, &file) ||
        (file.st_ino == seen.st_ino && file.st_mtim.tv_sec == seen.st_mtim.tv_sec &&
         file.st_mtim.tv_nsec == seen.st_mtim.tv_nsec))) return;
    g_gap.closed = 0;
    if (read_text(path, text, sizeof text) <= 0)
        return;
    /* Read after taking the producer snapshot, before crediting any of it. */
    stream_radio_stop(0);
    int pid = 0;
    char *save, *l = strtok_r(text, "\n", &save);
    if (!l || sscanf(l, "gaps=1 pid=%d", &pid) != 1)
        return;
    unsigned long long published = 0;
    unsigned closed = 0;
    sscanf(l, "gaps=1 pid=%*d rseq=%llu closed=%u", &published, &closed);
    unsigned partial2, partial1;
    long long live_from = 0, live_to = 0;
    char *live = strstr(l, " live=");
    int preview = live && sscanf(live, " live=%u/%u live_at=%lld live_to=%lld",
                                 &partial2, &partial1, &live_from, &live_to) >= 2;
    if (changed_only) seen = file;
    if (pid != g_gap.pid)
        g_gap.pid = pid, g_gap.rseq = 0; /* another aap_service: its records count from 1 */
    while ((l = strtok_r(NULL, "\n", &save))) {
        unsigned long long r, ov;
        long long from, to, ms;
        unsigned n1, n2, n3, thr, g0, crc;
        char list[1024];
        int end = 0;
        if (sscanf(l, "%llu %lld %lld %lld %u %u %u %u %llu %u %x %1023s%n", &r, &from, &to, &ms, &n1, &n2, &n3, &thr,
                   &ov, &g0, &crc, list, &end) != 12 || r <= g_gap.rseq)
            continue;
        unsigned short_count[5], short_ms;
        char hist[80] = "";
        if (sscanf(l + end, " h=%u/%u/%u/%u/%u/%u", &short_count[0], &short_count[1], &short_count[2],
                   &short_count[3], &short_count[4], &short_ms) == 6)
            snprintf(hist, sizeof hist, " h=%u/%u/%u/%u/%u/%u", short_count[0], short_count[1], short_count[2],
                     short_count[3], short_count[4], short_ms);
        char head[320];
        int width = snprintf(head, sizeof head, "r=%llu t=%lld/%lld ms=%lld n=%u/%u/%u l=%u ov=%llu lost=%llu g=%u%s",
                             r, from, to, ms, n1, n2, n3, thr, ov, r - g_gap.rseq - 1, g0, hist);
        /* Optional playback observations. The same list ordering applies to
         * its endpoint pairs. Split both strings across the existing parts so
         * older readers can still concatenate d and verify its CRC. */
        char q[16], z[80], tail[16], pairs[601] = "";
        const char *obs = strstr(l + end, " q=");
        if (obs && sscanf(obs, " q=%15[0-9A-Za-z_/-] z=%79[0-9,/-]", q, z) == 2) {
            width += snprintf(head + width, sizeof head - (size_t)width, " q=%s z=%s", q, z);
            const char *t = strstr(obs, " tail="), *p = strstr(obs, " p=");
            if ((size_t)width >= sizeof head) continue;
            if (t && sscanf(t, " tail=%15[0-9]", tail) == 1)
                width += snprintf(head + width, sizeof head - (size_t)width, " tail=%s", tail);
            if ((size_t)width >= sizeof head) continue;
            const char *ad = strstr(obs, " ad=");
            unsigned offset, frames;
            if (ad && sscanf(ad, " ad=%u/%u", &offset, &frames) == 2)
                width += snprintf(head + width, sizeof head - (size_t)width, " ad=%u/%u", offset, frames);
            if (p) sscanf(p, " p=%600[0-9A-Za-z_-]", pairs);
        }
        if (width < 0 || (size_t)width >= sizeof head) continue;
        size_t len = strcmp(list, "-") ? strlen(list) : 0, plen = strlen(pairs);
        size_t first = 383 - sizeof("00000000000 agap  k=1 c=12345678 d= p=") - (size_t)width;
        if (first > 240) first = 240;
        size_t total = len + plen;
        unsigned k = total <= first ? 1 : 1 + (unsigned)((total - first + 329) / 330);
        for (unsigned i = 0; i < k; i++) {
            size_t at = i ? first + (i - 1) * 330u : 0, cap = i ? 330 : first;
            size_t d = at >= len ? 0 : len - at;
            if (d > cap) d = cap;
            size_t pos = at > len ? at - len : 0;
            size_t part = plen - pos;
            if (part > cap - d) part = cap - d;
            if (!i)
                note("agap %s k=%u c=%08x d=%.*s%s%.*s", head, k, crc, len ? (int)d : 1,
                     len ? list : "-", part ? " p=" : "", (int)part, pairs + pos);
            else
                note("agap r=%llu.%u d=%.*s%s%.*s", r, i+1, (int)d, list + (at < len ? at : len),
                     part ? " p=" : "", (int)part, pairs + pos);
        }
        g_gap.rseq = r;
        if (to > g_gap.minute_end && !(to % 60000)) g_gap.minute_end = to;
        if (radio_stop && to > radio_stop) {
            const char *prefix = strstr(l + end, " score=");
            long long at, play;
            unsigned short_gaps, long_gaps;
            if (!prefix || sscanf(prefix, " score=%lld/%lld/%u/%u", &at, &play, &short_gaps, &long_gaps) != 4 ||
                at != radio_stop || play < 0 || play > ms || short_gaps > n2 || long_gaps > n3 || long_gaps > short_gaps) {
                radio_tail_missing = 1;
                continue;
            }
            ms = play;
            to = radio_stop;
            n2 = short_gaps;
            n3 = long_gaps;
        }
        long long score_from, score_to;
        const char *bounds = strstr(l + end, " bounds=");
        if (bounds && sscanf(bounds, " bounds=%lld/%lld", &score_from, &score_to) == 2 &&
            score_from >= 0 && score_to > score_from) {
            from = score_from;
            if (score_to < to) to = score_to;
        }
        if (gap_hook) gap_hook(pid, r, from, to, ms, n2, n3);
    }
    if (g_gap.rseq == published) {
        g_gap.closed = closed;
        if (!radio_stop && preview && gap_preview_hook)
            gap_preview_hook(pid, published, live_from, live_to, partial2, partial1);
    }
}

void stream_gap_rows(void)
{
    read_gap_rows(0);
}

/* The preload publishes by atomic rename in tmpfs. Observe it on the
 * existing link tick. Open counts go to the preview hook; report minute completion separately. */
int stream_radio_published(void)
{
    static long long consumed;
    read_gap_rows(1);
    if (g_gap.minute_end <= consumed) return 0;
    consumed = g_gap.minute_end;
    return 1;
}

/* A stop alone cannot prove that the audio producer published its partial minute. */
int stream_radio_flushed(void)
{
    stream_gap_rows();
    char pid[16];
    snprintf(pid, sizeof pid, "%d", g_gap.pid);
    return !radio_tail_missing && g_gap.closed && g_late.sess == g_gap.closed && !strcmp(g_late.gen, pid) &&
           !strcmp(g_late.session, "wireless");
}
