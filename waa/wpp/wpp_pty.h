/*
 * I/O glue between an RFCOMM PTY slave (as the stock Bluetooth daemon hands it out) and a wpp_hu
 * session. Non-blocking, poll() driven; the daemon calls wpp_pty_step in its loop.
 */
#ifndef WPP_PTY_H
#define WPP_PTY_H

#include <stdint.h>

#include "wpp_hu.h"

/* Opens a PTY slave read/write, non-blocking, without making it our controlling tty, and switches it
   to raw mode (the stock daemon's PTY is cooked: echo, ICRNL/ONLCR and signal characters would
   corrupt binary frames). Returns the fd, or -1 with errno set (ENODEV: not a character device;
   ENOTTY: not a terminal). */
int wpp_pty_open(const char *path);

/* Monotonic clock in ms (CLOCK_MONOTONIC). */
int64_t wpp_now_ms(void);

/* Reads (of up to one maximal frame each) handled in one wpp_pty_step; the rest waits for the next
   step (poll is level-triggered), so replies, timers and the caller's other work keep running. */
#define WPP_PTY_MAX_READS_PER_STEP 4

enum wpp_pty_status {
    WPP_PTY_OK = 0,
    WPP_PTY_CLOSED = 1, /* the master side went away (EOF, EIO or POLLHUP): wpp_hu_on_disconnect done */
    WPP_PTY_ERROR = -1  /* unexpected errno from poll/read/write; the caller decides */
};

/* One iteration: writes queued output, waits up to max_wait_ms (or less when a wpp_hu timer is due)
   for input or writability, reads up to WPP_PTY_MAX_READS_PER_STEP chunks into the session, ticks its
   timers and flushes again.
   Never blocks longer than max_wait_ms; max_wait_ms < 0 waits only for the session timers. */
enum wpp_pty_status wpp_pty_step(int fd, struct wpp_hu *h, int max_wait_ms);

#endif
