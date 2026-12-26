#define _GNU_SOURCE
#include "daemon.h"
#include "netdiag.h"
#include "../shim/sha256.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

const char *setting(const char *name, const char *fallback)
{
    const char *s = getenv(name);
    return s && *s ? s : fallback;
}

int read_text(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, buf, cap);
    int err = errno;
    close(fd);
    errno = err;
    if (n < 0)
        return -1;
    if ((size_t)n >= cap) {
        errno = EOVERFLOW;
        return -1;
    }
    buf[n] = 0;
    return (int)n;
}

/* Two segments bound the log on flash. At capacity the oldest goes, so the
   newest rows always stay; a verified export may release it earlier. */
/* 56 B/s (48 before the wireless link rows, about 280 B a minute). One
   segment alone, what is left just after a rotation, holds 10.0 h at the
   limit after the 33 KiB burst and the 8 KiB borrow (the owner requires 10 h
   at all times; 1.25 MiB held 6.5 h). The burst was 6 KiB until 2026-11-25:
   the first drive's fatal end and two reconnects within two minutes spent it
   and its bad minutes never gave it back (70 detail rows refused); both
   20.8 h, a car session's ~1.3 KB a minute 26 h to 53 h (the 2.7 KB of the
   rows before 2026-11-23: 12.9 h to 25.9 h). 33 KiB burst, 2113 KiB segment
   since 2026-12-02: the link row's sto= field (q26f) pushed the
   hour-of-bad-minutes model of test_car_session_fits_the_writer_budget over
   the 32 KiB capacity, and the ten-hour bound is exact, so both grew 1 KiB
   (the segment keeps the retention arithmetic, the burst the bad minutes). */
/* Another 96 KiB per segment holds ten hours of sparse DNS receipts without
   spending the event rate, burst or key debt. See the retention arithmetic. */
/* Another 119 KiB holds the session-start window's own allowance (SWIN_*) for
   ten hours: its 48 KiB burst and 2 B/s, 72,000 bytes in ten hours. */
/* Playback lookbacks: a separate 168 KiB per segment, including queued rows. */
enum { LOG_SEGMENT = 2496 * 1024, BURST_BYTES = 33792, BYTES_PER_SEC = 56 };
/* The session-start window (swin.c) writes after it closes, all of a window or a
   stall or nothing, from this allowance alone: never the event credit, the key
   borrow or the path and short surplus. A window is about 10 KB and a stall's
   car->phone history up to about 1 KB; 48 KiB holds a worst session start with
   twelve stalls twice over, and 2 B/s refills a typical one in about 1.5 h. */
enum { SWIN_BURST = 49152, SWIN_PER_SEC = 2 };
enum { MUSIC_BURST = 49152, MUSIC_PER_SEC = 3 };
/* The credit the bulk rows (note_detail: the per-minute cpu, task, memory,
   irq, wlan and tcp detail) leave to event rows: when the budget runs short
   the detail goes first, never a gap, stream, session or error row first. */
enum { EVENT_RESERVE = 2048 };
/* The rows of a session's boundaries and its errors (key_row) may borrow up
   to KEY_DEBT bytes beyond the credit, repaid at the sustained rate before
   any other row is written again: four reconnects in a minute carry about
   12 KB of event rows against 9.5 KB of credit (test_daemon reconnects),
   and the one row every reader waits for (finish) came last. The long-run
   rate stays 56 B/s; flash takes at most 8 KiB more once. */
enum { KEY_DEBT = 8192 };
/* A refused event or key row writes the pending count alone, uncharged, at most once per COUNT_ALONE_MS
   (about 50 bytes a minute at most, 0.8 B/s beside the 56): a refused finish leaves a trace, and a flood
   that never leaves room for the count beside a row still shows its drops. */
enum { COUNT_ALONE_MS = 60000 };
static int64_t alone_at = INT64_MIN / 2;

/* Millibytes preserve fractional credit on closely spaced events. Keep
   decisions in the snapshot even during a diagnostic flood. Recovery emits
   only a few bounded lines from its forked copy. No idle timer or flash I/O. */
static int64_t credit = BURST_BYTES * 1000;
/* Use only refill the main bucket would discard. Both bursts are included in
   the ten-hour retention bound; short credit starts empty and is never drawn
   again on a same-boot restart. Keep room for a loss receipt. Paths are filled
   first: a short-gap row may spend only the surplus left after the path budget
   is full, so a busy minute's paths are never starved by one. A widest short
   row (69 B) needs its 64 B receipt reserve; 384 B also keeps the boot-87 end
   row and the three-gap car minute, and the retention bound allows 409 B. */
enum { PATH_BURST = 1536, SHORT_BURST = 384, PATH_RECEIPT = 64 };
static int64_t path_credit = PATH_BURST * 1000;
static int64_t short_credit;
static unsigned dropped, dropped_bulk; /* rows not written since the last written row */
/* A refused short-gap row is reported once per gap minute, never once per retry. */
static unsigned short_overflow;
static int64_t short_counted[4]; /* gap minutes already counted (the preload's ring size) */
static int detail_key;                 /* log_detail_key */
/* floor: the credit (bytes) that must remain after the row; negative: debt */
static int spend(size_t bytes, int64_t floor)
{
    static int64_t last = -1;
    int64_t now = wpp_now_ms();
    if (last >= 0) {
        credit += (now - last) * BYTES_PER_SEC;
        if (credit > BURST_BYTES * 1000) {
            int64_t spare = credit - BURST_BYTES * 1000;
            int64_t want = PATH_BURST * 1000 - path_credit;
            int64_t take = spare < want ? spare : want;
            path_credit += take;
            spare -= take;
            short_credit += spare;
            if (short_credit > SHORT_BURST * 1000)
                short_credit = SHORT_BURST * 1000;
            credit = BURST_BYTES * 1000;
        }
    }
    last = now;
    if (credit - (int64_t)bytes * 1000 < floor * 1000)
        return 0;
    credit -= bytes * 1000;
    return 1;
}
enum { ROW_EVENT, ROW_RECEIPT, ROW_BULK, ROW_KEY, ROW_CHECKPOINT, ROW_PATH, ROW_SHORT };
/* row_minute: the gap minute of a video_short row, for its one-per-minute refusal count. */
static int64_t row_minute;
static int64_t row_floor(int kind)
{
    return kind == ROW_BULK ? 80 + EVENT_RESERVE : kind == ROW_KEY ? -KEY_DEBT : 80;
}
/* extra: the pending count row's bytes, written before this row only when both fit the row's floor (*with
   set); otherwise the row alone, and the count waits for the next written row (hy4 F1: charged after the
   row, it took the credit below the floor and the borrow of the next key row). */
static int admit_row(size_t bytes, size_t extra, int kind, int *with)
{
    static int limited;
    int bulk = kind == ROW_BULK;
    *with = extra && spend(bytes + extra, row_floor(kind));
    if (*with || spend(bytes, row_floor(kind))) {
        limited = 0;
        return 1;
    }
    if (bulk) {
        dropped_bulk++;
        return 0;
    }
    dropped++;
    if (!limited && credit >= 80000) {
        credit -= 80000;
        limited = 1;
        return -1;
    }
    return 0;
}
/* Write stalls: the appends and the minute fsync that took 50 ms or more, and the longest, since the
   previous resources row of the same transport (log_write_stats: wireless, wired, the AP's one-off
   points), so a wired and a wireless row of one minute each report their own interval (hy4 F8). The
   clock is the daemon's monotonic ms. */
enum { LOGW_WIRELESS, LOGW_WIRED, LOGW_AP, LOGW_SLOTS };
static unsigned log_stalls[LOGW_SLOTS];
static long long log_max_ms[LOGW_SLOTS];
static void log_timed(int64_t since)
{
    long long ms = (long long)(wpp_now_ms() - since);
    for (unsigned i = 0; i < LOGW_SLOTS; i++) {
        log_stalls[i] += ms >= 50;
        if (ms > log_max_ms[i])
            log_max_ms[i] = ms;
    }
}
void log_write_stats(const char *transport, unsigned *stalls, long long *max_ms)
{
    unsigned i = !strcmp(transport, "wireless") ? LOGW_WIRELESS : !strcmp(transport, "wired") ? LOGW_WIRED : LOGW_AP;
    *stalls = log_stalls[i];
    *max_ms = log_max_ms[i];
    log_stalls[i] = 0;
    log_max_ms[i] = 0;
}
static int sync_log_file(void)
{
    int log = open("daemon.log", O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (log < 0)
        return -1;
    int rc = fsync(log), err = errno;
    close(log);
    errno = err;
    return rc;
}
/* The minute sync of daemon.log (main.c): 0, or -1 with errno. */
int log_sync(void)
{
    int64_t since = wpp_now_ms();
    int rc = sync_log_file(), err = errno;
    log_timed(since);
    errno = err;
    return rc;
}
/* The minute sync will open the new segment. The enclosing append already times this sync. */
static int seal_log(int dir)
{
    return sync_log_file() || rename("daemon.log", "daemon.log.1") || fsync(dir);
}
/* The directory lock covers the write and any rollback, including writes
   from the recovery child. A short append must not swallow the next row. */
static int write_log_row(int fd, const char *row, size_t len)
{
    ssize_t written = write(fd, row, len);
    if (written == (ssize_t)len) return 0;
    if (written > 0) {
        off_t start = lseek(fd, -written, SEEK_CUR);
        if (start < 0 || ftruncate(fd, start)) perror("daemon.log truncate");
        errno = ENOSPC;
    }
    return -1;
}

static int append_log_untimed(const char *line, int durable)
{
    struct stat st;
    int rc = -1;
    int dir = open(".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (dir < 0)
        return -1;
    /* The startup recovery child can log concurrently with its parent. */
    if (flock(dir, LOCK_EX))
        goto done;
    char dropped[80] = "";
    size_t len = strlen(line);
    const off_t reserve = 384;
    const off_t needed = (off_t)len > reserve ? (off_t)len : reserve;
    if (!lstat("daemon.log", &st)) {
        struct stat old;
        int exists = lstat("daemon.log.1", &old);
        if (exists && errno == ENOENT) {
            if (st.st_size > LOG_SEGMENT - needed && seal_log(dir))
                goto done;
        } else {
            /* A sealed segment stays byte-identical; the active log gets the
               rest of the combined cap. That spends a small legacy segment's
               unused share, and after a verified export has reclaimed it a
               larger sealed log shrinks the next active one (codex-b #6). */
            off_t cap = LOG_SEGMENT;
            if (!exists && S_ISREG(old.st_mode) &&
                (old.st_size <= 32768 || old.st_size > LOG_SEGMENT))
                cap = 2 * LOG_SEGMENT - old.st_size;
            /* Both full: the oldest segment goes (fable-b F6). One rename
               replaces it, so a power cut leaves the old pair or the new
               one, never no log and never more than the cap; only the
               marker row after it can be lost. */
            if (st.st_size > cap - needed) {
                if (seal_log(dir))
                    goto done;
                snprintf(dropped, sizeof dropped, "%lld log_rotated_unexported bytes=%lld\n",
                         (long long)wpp_now_ms(), exists ? -1LL : (long long)old.st_size);
            }
        }
    }
    int fd = open("daemon.log", O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        size_t mark = strlen(dropped);
        if (mark && write_log_row(fd, dropped, mark))
            perror("daemon.log rotation row");
        if (write_log_row(fd, line, len))
            perror("daemon.log");
        else if (!durable || (!fsync(fd) && !fsync(dir)))
            rc = 0; /* the current name may have just been created by rotation */
        close(fd);
    } else
        perror("daemon.log");
done:
    close(dir);
    return rc;
}

static int append_log(const char *line, int durable)
{
    int64_t since = wpp_now_ms();
    int rc = append_log_untimed(line, durable);
    log_timed(since);
    return rc;
}

/* At most one receipt per queried minute plus the AP/session boundaries.
 * Their segment allowance is separate from the ordinary writer's credit. */
int netdiag_write(const char *line)
{
    return append_log(line, 0) == 0;
}

/* A session's path from dial to end, its decisions, its outcome or an error: the rows the logs are read
   for (the readers wait for them: car/touch.sh, the trial notes, test_daemon.py), the start's own rows
   (startup, clock, limits) and the session's measurement rows (resources, link, video, radio). The short-gap
   measurement row is deliberately not here: note_measurement spends only surplus the full bucket discards,
   so it yields to every row master writes. Kinds ending
   in '=' match as a prefix (shim=active, wpp=START_SENT, first_frame_ms=...). The chatty rows (bca, lapse,
   listen retries, the keeper's) stay ordinary events; test_storage.py
   test_every_row_kind_the_daemon_writes_is_classified lists them and fails on a kind in neither list. */
int log_key_row(const char *message)
{
    static const char *const kinds[] = {"finish", "shim_ended", "shim-retired", "shim-restarted", "shim=",
                                        "rfcomm", "hold_write_ms=", "first_frame_ms=", "offer_after_hold_ms=",
                                        "arm_pending", "wpp=", "credential_request", "credential_written",
                                        "tcp_accepted", "activation_fallback", "activation_extend", "projection_activated",
                                        "stream", "stream-repair", "stream-aac", "stream-aac2", "stream-aac3", "stream-cush", "stream_late_gap", "stream_setup", "stream_setup_revoked", "stream_connect_revoked", "stream_verdict", "stream_verdict_stale", "stream_strike",
                                        "stream_mode_write_failed", "stream_dirsync", "stream_selftest", "stream_selftest_result", "stream_selftest_repair",
                                         "vwin", "video_session", "video_hold", "video_gap", "video_first", "video_start",
                                        "tcp_tune", "exit", "startup", "rfcomm_down", "offers_suspended",
                                        "offers_stopped", "memory_block", "ap", "ap_cmd", "ap_down",
                                        "ap_worker_exit", "ap_ready", "ap_snapshot", "ap_start", "ap_cpu", "resources", "link", "video",
                                        "video_out_gaps", "radio", "radio_assoc", "radio_ap", "radio_phy", "hfp_source", "call_link",
                                        "radio_coex", "radio_sta", "stream_lowered", "memory_end",
                                        "shim_end_ack", "shim_end_fallback", "shim_end_reconciled",
                                        "hmi_disconnected", "recovered", "ap_retry", "clock", "limits",
                                        "credentials_generated", "bds_config_missing", "bds_restarted", "ap_cleanup_wait",
                                        "no_dial_archives", "stall", "tcp_end", "agap", "wlfw",
                                        /* The selector's timings and core ticks share one key row, charged by strlen. */
                                        "fwgate", "fwread", "txq", "peer", "radio_pick", "radio_confirm",
                                        "radio_identity", "radio_arm_selector_timeout",
                                        /* the chip's AP failure limit raised for the session, or why not */
                                        "maxtx",
                                        /* automatic BT Sniff control decisions and state */
                                        "bt_sniff", "bt_state"};
    char kind[40];
    size_t len = strcspn(message, " \n");
    if (len >= sizeof kind)
        return 0;
    memcpy(kind, message, len);
    kind[len] = 0;
    for (unsigned i = 0; i < sizeof kinds / sizeof *kinds; i++) {
        size_t k = strlen(kinds[i]);
        if (kinds[i][k - 1] == '=' ? !strncmp(kind, kinds[i], k) : !strcmp(kind, kinds[i]))
            return 1;
    }
    return strstr(kind, "fail") || strstr(kind, "timeout") || strstr(kind, "unknown") ||
           strstr(kind, "unavailable") || strstr(kind, "invalid") || strstr(kind, "incident");
}
static int64_t row_at; /* note_at: the row's own time instead of now (0 none) */
static int vnote(int kind, const char *fmt, va_list ap)
{
    char line[384];
    int n = snprintf(line, sizeof line, "%lld ", (long long)(row_at ? row_at : wpp_now_ms()));
    row_at = 0;
    vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    strcat(line, "\n");
    /* The preceding link/core rows refreshed credit at this flush. A path
       cannot consume main credit, borrow, or clear a pending writer receipt. */
    if (kind == ROW_PATH) {
        int64_t cost = (int64_t)strlen(line) * 1000;
        if (credit < (row_floor(ROW_BULK) + (int)sizeof line) * 1000 || path_credit - cost < PATH_RECEIPT * 1000)
            return 0;
        if (append_log(line, 0))
            return 0;
        path_credit -= cost;
        return 1;
    }
    if (kind == ROW_SHORT) {
        int64_t cost = (int64_t)strlen(line) * 1000;
        /* The same rule as a path, but on the surplus left after paths were topped
           up: never main credit, never a borrow, never a log_rate_limited row. */
        if (credit >= (row_floor(ROW_BULK) + (int)sizeof line) * 1000 &&
            short_credit - cost >= PATH_RECEIPT * 1000 && !append_log(line, 0)) {
            short_credit -= cost;
            return 1;
        }
        if (short_counted[row_minute & 3] != row_minute + 1) {
            short_counted[row_minute & 3] = row_minute + 1;
            short_overflow++;
        }
        return 0;
    }
    remember_decision(line, line + n);
    if (kind == ROW_CHECKPOINT)
        return append_log(line, 1) == 0;
    if ((kind == ROW_EVENT && log_key_row(line + n)) || (kind == ROW_BULK && detail_key))
        kind = ROW_KEY;
    /* The rows dropped since the last written one, counted before the next written row (bulk: the
       detail rows the event reserve kept out, which leave no marker of their own); a receipt carries it
       uncharged like itself. */
    char count[96] = "";
    if (dropped || dropped_bulk)
        snprintf(count, sizeof count, "%.*slog_rate_limited dropped=%u bulk=%u\n", n, line, dropped, dropped_bulk);
    int with = kind == ROW_RECEIPT && *count;
    int admit = kind == ROW_RECEIPT ? 1 : admit_row(strlen(line), strlen(count), kind, &with);
    if (admit > 0 && with) {
        if (!append_log(count, 0))
            dropped = dropped_bulk = 0;
        else if (kind != ROW_RECEIPT)
            credit += (int64_t)strlen(count) * 1000;
    }
    int64_t now = wpp_now_ms();
    if (!admit && kind != ROW_BULK && now - alone_at >= COUNT_ALONE_MS) {
        snprintf(count, sizeof count, "%.*slog_rate_limited dropped=%u bulk=%u\n", n, line, dropped, dropped_bulk);
        if (!append_log(count, 0))
            dropped = dropped_bulk = 0;
        alone_at = now; /* bound standalone attempts on a full partition */
    }
    if (admit < 0)
        snprintf(line + n, sizeof line - n, "log_rate_limited detail=volatile.snap\n");
    if (!admit)
        return 0;
    if (append_log(line, 0)) {
        if (admit < 0)
            credit += 80000; /* the reserved rate-limit marker failed */
        else if (kind != ROW_RECEIPT) {
            credit += (int64_t)strlen(line) * 1000;
            if (kind == ROW_BULK)
                dropped_bulk++;
            else
                dropped++;
        }
        return 0;
    }
    return admit > 0;
}

/* 1 when the row was appended, 0 on a budget refusal or an I/O failure */
/* A row stamped with the time of the act it reports, taken just before the act (credentials written,
   activation sent): another process that reacts to the act stamps its reaction later than that, never earlier
   (joined.py shim_evidence orders the two logs by these times). */
int note_at(int64_t at, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    row_at = at;
    int written = vnote(ROW_EVENT, fmt, ap);
    va_end(ap);
    return written;
}

int note(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int written = vnote(ROW_EVENT, fmt, ap);
    va_end(ap);
    return written;
}

/* The end of a session (main.c finish) or of the daemon (exit): the one short row that is always written,
   uncharged, when the end's own row was refused or a count is pending (adv14b2 codex L4): the log never
   lacks both the outcome and the loss counts. At most one per session end or exit, about 80 bytes. */
void log_final(const char *end, int end_written)
{
    if (end_written && !dropped && !dropped_bulk)
        return;
    char row[160];
    snprintf(row, sizeof row, "%lld log_rate_limited dropped=%u bulk=%u end=%.40s%s\n", (long long)wpp_now_ms(),
             dropped, dropped_bulk, end, end_written ? "" : " end_row=dropped");
    if (!append_log(row, 0))
        dropped = dropped_bulk = 0;
}

struct allowance {
    int64_t last, left;
};
static int grant(struct allowance *a, int burst, int rate, size_t bytes)
{
    int64_t now = wpp_now_ms();
    if (a->last >= 0 && now > a->last) {
        a->left += (now - a->last) * rate;
        if (a->left > burst * 1000)
            a->left = burst * 1000;
    }
    a->last = now;
    if (a->left < (int64_t)bytes * 1000)
        return 0;
    a->left -= (int64_t)bytes * 1000;
    return 1;
}

int log_window_grant(size_t bytes)
{
    static struct allowance start = {-1, SWIN_BURST * 1000};
    return grant(&start, SWIN_BURST, SWIN_PER_SEC, bytes);
}

int log_music_grant(size_t bytes)
{
    static struct allowance music = {-1, MUSIC_BURST * 1000};
    return grant(&music, MUSIC_BURST, MUSIC_PER_SEC, bytes);
}

/* A row already paid for at enqueue: appended as it is, uncharged. */
int note_window(const char *fmt, ...)
{
    char line[384];
    int n = snprintf(line, sizeof line, "%lld ", (long long)wpp_now_ms());
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    strcat(line, "\n");
    return append_log(line, 0) == 0;
}

int note_stall_path(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int written = vnote(ROW_PATH, fmt, ap);
    va_end(ap);
    return written;
}

int log_stall_overflow(unsigned total, unsigned budget, int final)
{
    static int64_t last_spare_receipt = INT64_MIN / 2;
    char row[80];
    int64_t now = wpp_now_ms();
    int n = snprintf(row, sizeof row, "%lld stall_overflow n=%u budget=%u\n", (long long)now, total, budget);
    int funded = path_credit >= n * 1000;
    /* The existing standalone count reserves the minute AFTER its write. Use
       the minute BEFORE this flush only if it was unused, at most once.
       Leave alone_at untouched: even an immediate ordinary refusal can report. */
    int spare = now - alone_at >= 2 * COUNT_ALONE_MS && now - last_spare_receipt >= COUNT_ALONE_MS;
    if ((!funded && !spare && !final) || append_log(row, 0))
        return 0;
    if (funded)
        path_credit -= n * 1000;
    else if (spare)
        last_spare_receipt = now;
    return 1;
}

/* A per-minute detail row: written only while the event reserve stays free. */
int note_detail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int written = vnote(ROW_BULK, fmt, ap);
    va_end(ap);
    return written;
}

/* The short-gap histogram is a surplus-funded measurement, like a stall path.
   A refusal leaves no log_rate_limited row; it is counted once per gap minute
   and reported by log_short_overflow at the first session end whose budget can
   pay for that receipt. */
int note_measurement(int64_t minute, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    row_minute = minute;
    int written = vnote(ROW_SHORT, fmt, ap);
    va_end(ap);
    return written;
}

int log_short_overflow(int final)
{
    (void)final;
    char row[80];
    if (!short_overflow)
        return 0;
    int64_t now = wpp_now_ms();
    int n = snprintf(row, sizeof row, "%lld short_overflow n=%u\n", (long long)now, short_overflow);
    /* A receipt is a surplus-funded row like any other. If the budget cannot
       pay, write nothing and keep the count for a later teardown that can. */
    if (short_credit < n * 1000 || append_log(row, 0))
        return 0;
    short_credit -= n * 1000;
    short_overflow = 0;
    return 1;
}

/* The one receipt row of an archive keep, the only record of what was
   kept: outside the ordinary credit (adv5 codex-b 3). Bounded by its
   callers, one row per keep; the capacity cap still applies. The keeper
   of a refused start (--oem-keep) writes none: no daemon owns the log. */
int receipts_muted;
void note_receipt(const char *fmt, ...)
{
    if (receipts_muted)
        return;
    va_list ap;
    va_start(ap, fmt);
    vnote(ROW_RECEIPT, fmt, ap);
    va_end(ap);
}

/* One small receipt per AP readiness edge. Sync the bytes and their name
   under the writer lock, even if this append crossed a segment boundary. */
int note_checkpoint(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int written = vnote(ROW_CHECKPOINT, fmt, ap);
    va_end(ap);
    return written;
}

/* A mode file of the installer directory (stream-mode, video-window: absent means stock): its first line as
   the shim and the preload read it, and with misses the number of its misses= line (0 when none); -1 when
   absent or unusable (not a regular file of ours, group- or world-writable, an empty or long first line). */
int mode_read(const char *path, char mode[8], unsigned *misses)
{
    char buf[128];
    struct stat st;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 022)
                ? read(fd, buf, sizeof buf - 1) : -1;
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = 0;
    size_t k = strcspn(buf, "\n");
    if (k == 0 || k >= 8)
        return -1;
    memcpy(mode, buf, k);
    mode[k] = 0;
    if (misses) {
        const char *m = strstr(buf + k, "\nmisses=");
        char *end;
        long long v = m ? strtoll(m + 8, &end, 10) : 0;
        *misses = m && end != m + 8 && (!*end || *end == '\n' || *end == ' ') && v > 0 && v < 100 ? (unsigned)v : 0;
    }
    return 0;
}
/* C5: a rename or unlink reaches flash only with its directory's fsync. 0, or -1 when the directory
   could not be opened or synced. */
int sync_parent(const char *path)
{
    char dir[512];
    if (snprintf(dir, sizeof dir, "%s", path) >= (int)sizeof dir)
        return -1;
    char *slash = strrchr(dir, '/');
    if (slash)
        *slash = 0;
    int fd = open(slash ? dir : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = fsync(fd);
    close(fd);
    return rc ? -1 : 0;
}
/* B10: a failed write is retried with a growing backoff, never once a second. The fixture may shorten
   the first step with WAA_WRITE_BACKOFF_MS (the clock otherwise is the daemon's monotonic ms). */
long long write_backoff_ms(void)
{
    const char *s = setting("WAA_WRITE_BACKOFF_MS", "");
    long long v = *s ? atoll(s) : 2000;
    return v > 0 ? v : 0;
}
/* H4: a rename that is visible IS the write for every decision of the daemon. Its directory fsync makes
   it durable; when that fails, one `stream_dirsync failed` row, and sync_due_retry() (the 1 s poll and the
   minute sample) syncs the directory again with the write backoff until it succeeds (one `stream_dirsync
   ok` row). Nothing is counted or written again. The strike and mode files share one directory. */
static char g_sync_due[512];
static long long g_sync_at;
static unsigned g_sync_step;
static void sync_backoff(void)
{
    g_sync_at = wpp_now_ms();
    if (!g_sync_step)
        g_sync_step = (unsigned)write_backoff_ms();
    else if (g_sync_step < 60000)
        g_sync_step *= 2;
}
void sync_parent_after(const char *path, const char *what)
{
    if (!sync_parent(path))
        return;
    if (!*g_sync_due) {
        note("stream_dirsync failed what=%s", what);
        sync_backoff();
    }
    snprintf(g_sync_due, sizeof g_sync_due, "%s", path);
}
void sync_due_retry(void)
{
    if (!*g_sync_due || wpp_now_ms() - g_sync_at < g_sync_step)
        return;
    if (sync_parent(g_sync_due)) {
        sync_backoff();
        return;
    }
    g_sync_due[0] = 0;
    g_sync_step = 0;
    note("stream_dirsync ok");
}
/* Replaces a mode file (never creates the directory): "stock" with its why= line, another mode with a
   misses= line when misses is not 0. 0, or -1 with the file unchanged. */
int mode_write(const char *path, const char *mode, unsigned misses, const char *why)
{
    return mode_write_boot(path, mode, misses, NULL, why);
}
/* G2: the misses= line carries the boot of the latest miss (" boot=<id>") when boot is given */
int mode_write_boot(const char *path, const char *mode, unsigned misses, const char *boot, const char *why)
{
    char tmp[256], text[128];
    /* The coordinator and the self-test re-run child can both write a mode file (Codex A10): a shared
     * .new name lets one unlink the other's staging file. Unique names with O_EXCL cannot cross. */
    static unsigned seq;
    int n = !strcmp(mode, "stock") ? snprintf(text, sizeof text, "stock\nwhy=%s\n", why)
          : misses && boot && *boot ? snprintf(text, sizeof text, "%s\nmisses=%u boot=%.*s\n", mode, misses, MODE_BOOT_MAX, boot)
          : misses ? snprintf(text, sizeof text, "%s\nmisses=%u\n", mode, misses) : snprintf(text, sizeof text, "%s\n", mode);
    int fd = -1;
    for (unsigned i = 0; i < 8; i++) {
        if (snprintf(tmp, sizeof tmp, "%s.new.%ld.%u", path, (long)getpid(), ++seq) >= (int)sizeof tmp)
            return -1;
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST)
            break;
    }
    if (fd < 0)
        return -1;
    int ok = write(fd, text, (size_t)n) == n && !fsync(fd);
    close(fd);
    if (!ok || rename(tmp, path)) {
        unlink(tmp);
        return -1;
    }
    sync_parent_after(path, "mode"); /* H4: the new file is in place: done; durable with its directory */
    return 0;
}

int stage_file(const char *stage, const char *data)
{
    int fd = open(stage, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;
    size_t len = strlen(data);
    int bad = write(fd, data, len) != (ssize_t)len || fsync(fd);
    return close(fd) || bad ? -1 : 0;
}

int atomic_file_staged(const char *stage, const char *name, const char *data)
{
    if (stage_file(stage, data) || rename(stage, name))
        return -1;
    return sync_parent(name);
}

int atomic_file(const char *name, const char *data)
{
    return atomic_file_staged(".new", name, data);
}

int save_record(const struct record *r)
{
    char text[240];
    snprintf(text, sizeof text, "%s %u %u %ld %llu %s %u %u\n", r->boot, r->failures, r->stopped,
             r->pid, r->born, r->reason, r->signal_seen, r->radio);
    return atomic_file("state", text);
}

/* Called with the daemon lifetime lock before starting any writer. An
   interrupted export cannot release a different segment with the same size. */
void reclaim_exported_log(void)
{
    char receipt[2048], digest[65], row[96];
    struct stat st;
    int n = read_text("export.verified", receipt, sizeof receipt);
    if (n <= 0 || (size_t)n != strlen(receipt) ||
        strncmp(receipt, "mx5dr-wireless-export-v1\n", sizeof("mx5dr-wireless-export-v1\n") - 1) ||
        lstat("daemon.log.1", &st) || !S_ISREG(st.st_mode) ||
        !waa_sha256_file("daemon.log.1", digest))
        return;
    snprintf(row, sizeof row, "\n%s  daemon.log.1\n", digest);
    if (strstr(receipt, row) && unlink("daemon.log.1"))
        perror("waa: reclaim verified daemon.log.1");
}

int storage_open(struct record *r)
{
    const char *path = setting("WAA_STATE", "/data_persist/waa");
    struct stat st;
    if (*path != '/' || (mkdir(path, 0700) && errno != EEXIST))
        return -1;
    int dir = open(path, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0 || fstat(dir, &st) || st.st_uid != geteuid() || (st.st_mode & 0777) != 0700 ||
        fchdir(dir))
        return -1;
    close(dir);
    int lock = open("lock", O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB))
        return -1;
    char boot[40], text[256];
    if (read_text("/proc/sys/kernel/random/boot_id", boot, sizeof boot) < 0)
        return -1;
    boot[strcspn(boot, "\n")] = 0;
    if (strlen(boot) != 36)
        return -1;
    int n = read_text("state", text, sizeof text);
    if (n < 0 && errno != ENOENT && errno != EOVERFLOW)
        return -1;
    if (n >= 0 || errno == EOVERFLOW) {
        int end = 0;
        int fields = n > 0 ? sscanf(text, "%39s %u %u %ld %llu %79s%n", r->boot, &r->failures,
                                    &r->stopped, &r->pid, &r->born, r->reason, &end)
                           : 0;
        /* Older records omit the signal bit, the radio budget, or both. */
        if (fields == 6) {
            int consumed = 0;
            (void)sscanf(text + end, " %u%n", &r->signal_seen, &consumed);
            end += consumed;
            consumed = 0;
            (void)sscanf(text + end, " %u%n", &r->radio, &consumed);
            end += consumed;
        }
        if (fields == 6 && !strcmp(text + end, "\n") && strlen(text) == (size_t)n &&
            strlen(r->boot) == 36 && r->failures <= FAILURE_LIMIT && r->stopped <= 1 &&
            r->pid >= 0 && (!!r->pid == !!r->born) && r->signal_seen <= 1 &&
            r->radio <= AP_RETRY_USED) {
            if (!strcmp(boot, r->boot))
                return 0;
        } else {
            if (rename("state", "state.bad"))
                return -1;
            note("state_invalid reason=incomplete-or-invalid-record saved=state.bad");
        }
    }
    memset(r, 0, sizeof *r);
    strcpy(r->boot, boot);
    strcpy(r->reason, "boot");
    return save_record(r);
}

int credentials(char ssid[33], char key[64])
{
    char text[128];
    int len = read_text("credentials", text, sizeof text);
    if (len < 0) {
        if (errno != ENOENT)
            return -1;
        /* Kernel 3.0 on this ARM has a tick-granular pool and no saved seed;
           the CAAM hardware RNG feeds nothing (opus-a F3). Mix it into the
           key when it opens, and take the broadcast SSID suffix from separate
           draws so it is no offline check on the key's inputs. */
        unsigned char seed[8 + 20 + 32] = "waa-key", label[9 + 16] = "waa-ssid";
        int fd = open(setting("WAA_URANDOM", "/dev/urandom"), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return -1;
        ssize_t n = read(fd, seed + 8, 20), m = read(fd, label + 9, 16);
        close(fd);
        if (n != 20 || m != 16)
            return -1;
        ssize_t hw = -1;
        fd = open(setting("WAA_HWRNG", "/dev/hwrng"), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            hw = read(fd, seed + 28, 32);
            close(fd);
        }
        char key[65], ssid[65];
        waa_sha256_bytes(seed, 28 + (hw > 0 ? (size_t)hw : 0), key);
        waa_sha256_bytes(label, sizeof label, ssid);
        memset(seed, 0, sizeof seed);
        snprintf(text, sizeof text, "Mazda-AA-%.8s\n%.32s\n", ssid, key);
        memset(key, 0, sizeof key);
        note("credentials_generated hwrng_bytes=%zd", hw);
        len = (int)strlen(text);
        if (atomic_file("credentials", text))
            return -1;
    }
    struct stat st;
    if (lstat("credentials", &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0777) != 0600)
        return -1;
    char *nl = strchr(text, '\n');
    if (!nl || nl == text || nl - text > 32 || len != (int)strlen(text) ||
        len - (nl - text) != 34 || text[len - 1] != '\n')
        return -1;
    *nl++ = 0;
    text[len - 1] = 0;
    if (strspn(text, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-") != strlen(text) ||
        strspn(nl, "0123456789abcdef") != 32)
        return -1;
    strcpy(ssid, text);
    strcpy(key, nl);
    return 0;
}

static unsigned long long identity(long pid)
{
    char path[512], buf[2048];
    const char *proc = setting("WAA_PROC", "/proc");
    if (snprintf(path, sizeof path, "%s/%ld/cmdline", proc, pid) >= (int)sizeof path)
        return 0;
    int n = read_text(path, buf, sizeof buf);
    if (n <= 0 || buf[n - 1])
        return 0;
    const char *base = strrchr(buf, '/');
    if (strcmp(base ? base + 1 : buf, "bds"))
        return 0;
    const char *end = buf + n, *p = buf + strlen(buf) + 1;
    while (p < end && strcmp(p, "-configFilePath"))
        p += strlen(p) + 1;
    if (p >= end || (p += strlen(p) + 1) >= end ||
        strcmp(p, setting("WAA_BDS_XML", "/data_persist/waa/BdsConfiguration.xml")))
        return 0;
    snprintf(path, sizeof path, "%s/%ld/stat", proc, pid);
    if (read_text(path, buf, sizeof buf) <= 0 || !(p = strrchr(buf, ')')))
        return 0;
    for (int f = 3; f <= 22; f++) {
        p = strchr(p, ' ');
        if (!p)
            return 0;
        p++;
    }
    return strtoull(p, NULL, 10);
}

int bds_find(struct record *r)
{
    DIR *d = opendir(setting("WAA_PROC", "/proc"));
    if (!d)
        return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!isdigit((unsigned char)e->d_name[0]))
            continue;
        long pid = atol(e->d_name);
        unsigned long long born = identity(pid);
        if (born && (!r->born || born < r->born || (born == r->born && pid < r->pid))) {
            r->pid = pid;
            r->born = born;
        }
    }
    closedir(d);
    return r->born != 0;
}

int bds_same(const struct record *r)
{
    return r->born && identity(r->pid) == r->born;
}

/* A session that ended before its first minute sample: its end sample is its only one of the minute's
   detail rows (the first drive's 58 s session had none), so they borrow like key rows. */
void log_detail_key(int on)
{
    detail_key = on;
}
