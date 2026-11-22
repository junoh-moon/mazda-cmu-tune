/* Thin-stream TCP recovery for the length of a wireless session.

   fps-20261123 (fable REPORT 2.4, A1): the CMU's replies to the phone (one
   acknowledgement per video frame, with at most 4 frames unacknowledged)
   are a thin stream. Linux repairs a lost segment of such a stream only
   after three duplicate acknowledgements or the retransmission timer (200 ms
   and more), and the phone's video waits that long. tcp_thin_dupack=1
   retransmits after the first duplicate when fewer than 4 segments are in
   flight; tcp_thin_linear_timeouts=1 stops the timer doubling for such a
   stream. Both are in the kernel since 2.6.34 (the car runs 3.0.35) and
   act only when a segment is lost: the unit's other TCP is loopback.

   The options are system-wide, so the original values go to a note in a
   tmpfs (/var/run) before anything is written, and come back at the
   session's end, at every stop, and at the next daemon start of the same
   boot if a daemon died with them set. Without a readable original, or
   without the note, nothing is written. A note that a failed restore left
   behind is kept and holds the originals: the knobs may still read 1/1. */
#define _GNU_SOURCE
#include "tune.h"
#include "daemon.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *const knob[2] = {"tcp_thin_dupack", "tcp_thin_linear_timeouts"};
static int applied, was[2];

static void knob_path(char *out, size_t cap, unsigned i)
{
    snprintf(out, cap, "%s/sys/net/ipv4/%s", setting("WAA_PROC", "/proc"), knob[i]);
}

static void note_path(char *out, size_t cap)
{
    snprintf(out, cap, "%s/waa-tcp-tune", setting("WAA_VAR_RUN", "/var/run"));
}

/* One non-negative integer and a newline, as the kernel prints it. */
static int parse(const char *text, int *value)
{
    char *end;
    errno = 0;
    long v = strtol(text, &end, 10);
    if (errno || end == text || v < 0 || v > INT_MAX || (*end && strcmp(end, "\n")))
        return -1;
    *value = (int)v;
    return 0;
}

static int write_value(int fd, int value)
{
    char text[16];
    int n = snprintf(text, sizeof text, "%d\n", value);
    return write(fd, text, (size_t)n) == n ? 0 : -1;
}

static int set_both(const int value[2])
{
    int rc = 0;
    for (unsigned i = 0; i < 2; i++) {
        char path[PATH_MAX];
        knob_path(path, sizeof path, i);
        int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
        if (fd < 0 || write_value(fd, value[i]))
            rc = -1;
        if (fd >= 0 && close(fd))
            rc = -1;
    }
    return rc;
}

static int write_note(const int value[2])
{
    char path[PATH_MAX], tmp[PATH_MAX + 4], text[32];
    note_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int n = snprintf(text, sizeof text, "%d %d\n", value[0], value[1]);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    int ok = write(fd, text, (size_t)n) == n;
    if (close(fd) || !ok || rename(tmp, path)) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* The note's two values; -1 without a readable note (errno ENOENT: none). */
static int read_note(int value[2])
{
    char path[PATH_MAX], text[32], *end;
    note_path(path, sizeof path);
    if (read_text(path, text, sizeof text) < 0)
        return -1;
    errno = 0;
    long a = strtol(text, &end, 10), b = *end == ' ' ? strtol(end + 1, &end, 10) : -1;
    if (errno || a < 0 || b < 0 || a > INT_MAX || b > INT_MAX || strcmp(end, "\n")) {
        errno = EINVAL;
        return -1;
    }
    value[0] = (int)a;
    value[1] = (int)b;
    return 0;
}

static void drop_note(void)
{
    char path[PATH_MAX];
    note_path(path, sizeof path);
    unlink(path);
}

void tune_session_start(void)
{
    if (applied)
        return;
    int fd[2] = {-1, -1}, now[2];
    const char *why = NULL;
    for (unsigned i = 0; i < 2 && !why; i++) {
        char path[PATH_MAX], text[32];
        knob_path(path, sizeof path, i);
        if (read_text(path, text, sizeof text) < 0)
            why = errno == ENOENT ? "absent" : "unreadable";
        else if (parse(text, &now[i]))
            why = "unreadable";
    }
    /* A note left by a failed restore holds the boot's originals; the knobs may still read
       1/1 from that session. It is kept and its values are the ones to restore (adv14 C-1). */
    int kept = !why && !read_note(was);
    if (!why && !kept)
        memcpy(was, now, sizeof was);
    /* Both files must take a write before either changes. */
    for (unsigned i = 0; i < 2 && !why; i++) {
        char path[PATH_MAX];
        knob_path(path, sizeof path, i);
        fd[i] = open(path, O_WRONLY | O_CLOEXEC); /* no truncation before both opened */
        if (fd[i] < 0)
            why = errno == ENOENT ? "absent" : "read-only";
    }
    if (!why && !kept && write_note(was))
        why = "note";
    if (!why) {
        int ok = 1;
        for (unsigned i = 0; i < 2; i++)
            ok &= !write_value(fd[i], 1);
        if (!ok) {
            why = "write";
            if (!set_both(was))
                drop_note(); /* otherwise the note stays for the next start */
        }
    }
    for (unsigned i = 0; i < 2; i++)
        if (fd[i] >= 0)
            close(fd[i]);
    if (why) {
        note("tcp_tune n/a why=%s", why);
        return;
    }
    applied = 1;
    note("tcp_tune thin=1/1 was=%d/%d%s", was[0], was[1], kept ? " from=note" : "");
}

static void restore(const int value[2], const char *why)
{
    if (set_both(value)) {
        note("tcp_tune restore=failed want=%d/%d why=%s", value[0], value[1], why);
        return; /* the note stays: the next start tries again */
    }
    drop_note();
    note("tcp_tune restored=%d/%d why=%s", value[0], value[1], why);
}

void tune_session_end(const char *why)
{
    if (!applied)
        return;
    applied = 0;
    restore(was, why);
}

void tune_recover(void)
{
    int value[2];
    if (read_note(value)) {
        if (errno != ENOENT)
            note("tcp_tune restore=failed why=previous-daemon note=unreadable");
        return;
    }
    restore(value, "previous-daemon");
}
