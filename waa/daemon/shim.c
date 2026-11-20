#define _GNU_SOURCE
#include "daemon.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Pin the directory while opening the endpoint; the shim replaces state by
 * rename. */
static int endpoint(const char *leaf, int mode, mode_t type)
{
    struct stat st;
    int dir = open(setting("WAA_DIR", "/tmp/waa"), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0)
        return -1;
    int fd = -1;
    if (!fstat(dir, &st) && st.st_uid == geteuid() && (st.st_mode & 0777) == 0700) {
        fd = openat(dir, leaf, mode | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        if (fd >= 0 && (fstat(fd, &st) || (st.st_mode & S_IFMT) != type || st.st_uid != geteuid() ||
                        (st.st_mode & 0777) != 0600)) {
            close(fd);
            fd = -1;
        }
    }
    close(dir);
    return fd;
}

/* The state snapshot survives ServiceTerm. Opening the writer without sending
   a command distinguishes a stale FIFO from a live control thread. */
int shim_control_gone(void)
{
    int fd = endpoint("ctl", O_WRONLY, S_IFIFO);
    if (fd < 0)
        return errno == ENXIO || errno == ENOENT;
    close(fd);
    return 0;
}

int shim_command(const char *cmd)
{
    int fd = endpoint("ctl", O_WRONLY, S_IFIFO);
    if (fd < 0)
        return -1;
    size_t n = strlen(cmd);
    int ok = n <= 255 && write(fd, cmd, n) == (ssize_t)n;
    close(fd);
    return ok ? 0 : -1;
}

int shim_state_btstart(struct receiver *s, int *btstart)
{
    int fd = endpoint("state", O_RDONLY, S_IFREG);
    if (fd < 0)
        return -1;
    char buf[2048];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0 || n == (ssize_t)sizeof(buf) - 1)
        return -1;
    buf[n] = 0;
    /* The contract names fields; a later shim may append or reorder them. */
    static const char *const names[] = {
        "seq", "cmd_seq", "ended",    "wired_busy",  "teardown", "ready", "retired", "overflow", "state",
        "pin", "serial",  "last_end", "last_detail", "last_cmd", "gen",   "cleanup", "why", "drain"};
    int *optional[] = {&s->aap_session, &s->activated, &s->pairreq, btstart};
    const char *opt_names[] = {"aap_session", "activated", "pairreq", "btstart"};
    s->aap_session = s->activated = s->pairreq = *btstart = -1;
    char *values[sizeof names / sizeof names[0]] = {0}, *save = NULL;
    for (char *t = strtok_r(buf, " \t\r\n", &save); t; t = strtok_r(NULL, " \t\r\n", &save)) {
        char *eq = strchr(t, '=');
        if (!eq)
            return -1;
        *eq++ = 0;
        for (unsigned i = 0; i < sizeof optional / sizeof optional[0]; i++) {
            if (strcmp(t, opt_names[i]))
                continue;
            if (*optional[i] != -1 || (strcmp(eq, "0") && strcmp(eq, "1")))
                return -1;
            *optional[i] = eq[0] - '0';
        }
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
            if (strcmp(t, names[i]))
                continue;
            if (values[i] || !*eq)
                return -1;
            values[i] = eq;
        }
    }
    for (unsigned i = 0; i < sizeof values / sizeof values[0]; i++)
        if (!values[i])
            return -1;
    unsigned long num[8];
    for (unsigned i = 0; i < 8; i++) {
        char *end;
        errno = 0;
        num[i] = strtoul(values[i], &end, 10);
        if (*end || values[i][0] < '0' || values[i][0] > '9' || errno || (i >= 3 && num[i] > 1))
            return -1;
    }
    s->seq = num[0];
    s->cmd_seq = num[1];
    s->ended = num[2];
    s->wired = (int)num[3];
    s->teardown = (int)num[4];
    s->ready = (int)num[5];
    s->retired = (int)num[6];
    s->overflow = (int)num[7];
    struct {
        char *dst;
        size_t size;
    } fields[] = {{s->state, sizeof s->state},   {s->pin, sizeof s->pin},
                  {s->serial, sizeof s->serial}, {s->last_end, sizeof s->last_end},
                  {s->detail, sizeof s->detail}, {s->reply, sizeof s->reply},
                  {s->gen, sizeof s->gen},       {s->cleanup, sizeof s->cleanup},
                  {s->why, sizeof s->why}};
    for (unsigned i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        if (strlen(values[i + 8]) >= fields[i].size)
            return -1;
        strcpy(fields[i].dst, values[i + 8]);
    }
    const char *drain = values[sizeof names / sizeof names[0] - 1];
    s->stalled = !strcmp(drain, "stalled");
    if (!s->stalled && strcmp(drain, "ok"))
        return -1;
    return 0;
}

int shim_state(struct receiver *s)
{
    int btstart;
    return shim_state_btstart(s, &btstart);
}

const char *shim_blocked(const struct receiver *s)
{
    if (s->retired)
        return "retired";
    if (s->overflow)
        return "hold-overflow";
    if (!strcmp(s->pin, "failed"))
        return "pin-failed";
    return s->ready ? NULL : s->why;
}
