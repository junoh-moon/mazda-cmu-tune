/* RFCOMM PTY glue for wpp_hu. See wpp_pty.h. */
#define _GNU_SOURCE
#include "wpp_pty.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

int64_t wpp_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int wpp_pty_open(const char *path)
{
    struct stat st;
    struct termios t;
    int fd, e;

    fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) < 0)
        goto fail;
    if (!S_ISCHR(st.st_mode)) {
        errno = ENODEV;
        goto fail;
    }
    if (tcgetattr(fd, &t) < 0)
        goto fail; /* ENOTTY */
    cfmakeraw(&t); /* no echo, no CR/NL mapping, no signals, 8 bits, no output processing */
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &t) < 0)
        goto fail;
    return fd;
fail:
    e = errno;
    close(fd);
    errno = e;
    return -1;
}

/* Writes as much queued output as the fd takes now. */
static enum wpp_pty_status pump_out(int fd, struct wpp_hu *h)
{
    const uint8_t *p;
    size_t n;
    ssize_t w;

    while ((n = wpp_hu_out_peek(h, &p)) > 0) {
        w = write(fd, p, n);
        if (w > 0) {
            wpp_hu_out_consume(h, (size_t)w);
            continue;
        }
        if (w < 0 && errno == EINTR)
            continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return WPP_PTY_OK;
        if (w < 0 && errno == EIO)
            return WPP_PTY_CLOSED;
        return WPP_PTY_ERROR;
    }
    return WPP_PTY_OK;
}

/* Reads what is available, at most WPP_PTY_MAX_READS_PER_STEP chunks. */
static enum wpp_pty_status pump_in(int fd, struct wpp_hu *h, int *capped)
{
    uint8_t buf[WPP_MAX_FRAME];
    ssize_t r;
    unsigned reads = 0;

    *capped = 0;

    while (reads < WPP_PTY_MAX_READS_PER_STEP) {
        r = read(fd, buf, sizeof buf);
        if (r > 0) {
            reads++;
            wpp_hu_on_bytes(h, buf, (size_t)r, wpp_now_ms());
            if (wpp_hu_failed(h))
                return WPP_PTY_OK; /* fatal protocol error: the caller closes the link */
            continue;
        }
        if (r == 0)
            return WPP_PTY_CLOSED; /* hung up */
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return WPP_PTY_OK;
        if (errno == EIO)
            return WPP_PTY_CLOSED; /* master closed */
        return WPP_PTY_ERROR;
    }
    *capped = 1;
    return WPP_PTY_OK; /* more may be waiting: the next poll reports it */
}

enum wpp_pty_status wpp_pty_step(int fd, struct wpp_hu *h, int max_wait_ms)
{
    struct pollfd pfd;
    int64_t due;
    int wait = max_wait_ms, rc, capped = 0;
    enum wpp_pty_status st;
    const uint8_t *p;

    st = pump_out(fd, h);
    if (st != WPP_PTY_OK)
        goto out;
    due = wpp_hu_next_deadline_ms(h, wpp_now_ms());
    if (due >= 0 && (wait < 0 || due < wait))
        wait = due > 0x7fffffff ? 0x7fffffff : (int)due;
    pfd.fd = fd;
    pfd.events = (short)(POLLIN | (wpp_hu_out_peek(h, &p) ? POLLOUT : 0));
    pfd.revents = 0;
    rc = poll(&pfd, 1, wait);
    if (rc < 0) {
        if (errno == EINTR)
            return WPP_PTY_OK;
        return WPP_PTY_ERROR;
    }
    if (pfd.revents & POLLNVAL)
        return WPP_PTY_ERROR;
    if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
        /* read first: data the phone sent just before closing is still delivered */
        st = pump_in(fd, h, &capped);
        if (wpp_hu_failed(h))
            return st;
        if (st == WPP_PTY_OK && !capped && (pfd.revents & (POLLHUP | POLLERR)))
            st = WPP_PTY_CLOSED;
        if (st != WPP_PTY_OK)
            goto out;
    }
    wpp_hu_on_tick(h, wpp_now_ms());
    st = pump_out(fd, h);
out:
    if (st == WPP_PTY_CLOSED)
        wpp_hu_on_disconnect(h);
    return st;
}
