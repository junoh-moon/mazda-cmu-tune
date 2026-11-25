/* state: the one writer of the preload's state files (/tmp/waa-aac/<name>), part of libwaa-aacfix.so; used by
 * aacfix.c (state, gaps), vidmon.c (video), chswap.c (chswap), vwin.c (vwin) and ping.c (ping). Hidden (-fvisibility=hidden).
 *
 * The directory must be a private directory of this uid (made 0700 when absent; never followed through a symlink);
 * the file is written as <name>.tmp (O_NOFOLLOW, 0600, truncated: a .tmp left by a process that ended during a
 * write is replaced) and renamed over <name>, so a reader sees the old line or the new one, never a part. On any
 * failure the .tmp is removed and nothing else changes. The callers run it on aap_service's own threads, some under
 * a mutex of ours, and aap_service cancels threads (deferred cancellation; Fable F5): cancellation is off for the
 * write, so a cancelled thread never leaves one of our mutexes locked. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef WAA_AAC_DIR /* only the host tests move it */
#define WAA_AAC_DIR "/tmp/waa-aac"
#endif

/* 0 written, -1 not (errno is the caller's to keep) */
int waa_state_write(const char *name, const char *buf, size_t n)
{
    char tmp[sizeof WAA_AAC_DIR + 32], dst[sizeof WAA_AAC_DIR + 32];
    struct stat st;
    int c, r = -1;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &c);
    if (mkdir(WAA_AAC_DIR, 0700) && errno != EEXIST) goto out;
    if (lstat(WAA_AAC_DIR, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) goto out;
    int a = snprintf(tmp, sizeof tmp, "%s/%s.tmp", WAA_AAC_DIR, name);
    int b = snprintf(dst, sizeof dst, "%s/%s", WAA_AAC_DIR, name);
    if (a < 0 || a >= (int)sizeof tmp || b < 0 || b >= (int)sizeof dst) goto out;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) goto out;
    int ok = write(fd, buf, n) == (ssize_t)n;
    close(fd);
    if (ok && !rename(tmp, dst)) r = 0;
    else unlink(tmp);
out:
    pthread_setcancelstate(c, 0);
    return r;
}

/* "<text> pid=<pid>\n" (chswap's, vwin's and ping's one-line states) */
void waa_state_line(const char *name, const char *text)
{
    char b[96];
    int n = snprintf(b, sizeof b, "%s pid=%d\n", text, (int)getpid());
    if (n > 0 && n < (int)sizeof b) waa_state_write(name, b, (size_t)n);
}
