#define _GNU_SOURCE
#include "daemon.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Pin the directory while opening the endpoint; the shim replaces state by rename. */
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

int shim_state(struct receiver *s)
{
    int fd = endpoint("state", O_RDONLY, S_IFREG);
    if (fd < 0)
        return -1;
    char buf[512];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0 || n == (ssize_t)sizeof(buf) - 1)
        return -1;
    buf[n] = 0;
    s->gen[0] = 0;
    /* The contract names fields; a later shim may append or reorder them. */
    static const char *const names[] = {"seq",      "cmd_seq",     "ended",   "wired_busy",
                                        "teardown", "state",       "pin",     "serial",
                                        "last_end", "last_detail", "last_cmd"};
    char *values[sizeof names / sizeof names[0]] = {0}, *save = NULL;
    for (char *t = strtok_r(buf, " \r\n", &save); t; t = strtok_r(NULL, " \r\n", &save)) {
        char *eq = strchr(t, '=');
        if (!eq)
            return -1;
        *eq++ = 0;
        if (!strcmp(t, "gen")) {
            if (!*eq || s->gen[0] || strlen(eq) >= sizeof s->gen)
                return -1;
            strcpy(s->gen, eq);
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
    unsigned long num[5];
    for (unsigned i = 0; i < 5; i++) {
        char *end;
        errno = 0;
        num[i] = strtoul(values[i], &end, 10);
        if (*end || values[i][0] < '0' || values[i][0] > '9' || errno)
            return -1;
    }
    if (num[3] > 1 || num[4] > 1)
        return -1;
    s->seq = num[0];
    s->cmd_seq = num[1];
    s->ended = num[2];
    s->wired = (int)num[3];
    s->teardown = (int)num[4];
    struct {
        char *dst;
        size_t size;
    } fields[] = {{s->state, sizeof s->state},   {s->pin, sizeof s->pin},
                  {s->serial, sizeof s->serial}, {s->last_end, sizeof s->last_end},
                  {s->detail, sizeof s->detail}, {s->reply, sizeof s->reply}};
    for (unsigned i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        if (strlen(values[i + 5]) >= fields[i].size)
            return -1;
        strcpy(fields[i].dst, values[i + 5]);
    }
    return 0;
}

const char *shim_blocked(const struct receiver *s)
{
    if (s->teardown)
        return "teardown-wait";
    if (strcmp(s->pin, "ok"))
        return !strcmp(s->pin, "failed") ? "pin-failed" : "pin-pending";
    if (s->wired)
        return "wired-session";
    if (strcmp(s->state, "idle"))
        return "shim-busy";
    return NULL;
}
