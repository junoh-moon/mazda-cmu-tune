#define _GNU_SOURCE
#include "operation.h"
#include "md5.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef RADIO_TEST
#include "radio_native_fault.h"
#else
#define barrier(point, side) (0)
#define fixture_cancel(pid) kill(pid, SIGKILL)
#define replied(op) ((void)0)
#endif

/* Each message authorizes one operation. An orphan may finish it. EOF
 * never authorizes the next rename, insertion or reply. */
struct request {
    enum operation op;
    size_t name, arg, point;
};

static int transfer(int fd, void *data, size_t size, int writing)
{
    char *p = data;
    while (size) {
        ssize_t n = writing ? write(fd, p, size) : read(fd, p, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        size -= n;
    }
    return 0;
}

static char *receive(int fd, size_t n)
{
    if (!n)
        return NULL;
    char *s = malloc(n);
    if (!s || transfer(fd, s, n, 0) || s[n - 1]) {
        free(s);
        return NULL;
    }
    return s;
}

static int insert_module(const char *name)
{
#ifdef RADIO_TEST
    return fixture_insert(name);
#else
    int fd = open(name, O_RDONLY);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return -1;
    }
    size_t len = st.st_size;
    void *image = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (image == MAP_FAILED)
        return -1;
    int rc = syscall(SYS_init_module, image, len, "");
    munmap(image, len);
    return rc;
#endif
}

/* ash's read skips NUL bytes. Compare a witness line as ash sees it. */
ssize_t drop_nul(char *line, ssize_t n)
{
    ssize_t kept = 0;
    for (ssize_t i = 0; i < n; i++)
        if (line[i])
            line[kept++] = line[i];
    if (n >= 0)
        line[kept] = 0;
    return n < 0 ? n : kept;
}

/* As ash reads it: one newline-terminated line and nothing after it. */
int only_line(const char *name, char *out, size_t size)
{
    FILE *f = fopen(name, "r");
    if (!f)
        return -1;
    char *line = NULL;
    size_t capacity = 0;
    ssize_t n = getline(&line, &capacity, f);
    n = drop_nul(line, n);
    int rc = n > 0 && line[n - 1] == '\n' && (size_t)n <= size && getc(f) == EOF && !ferror(f) ? 0 : -1;
    if (!rc) {
        memcpy(out, line, n - 1);
        out[n - 1] = 0;
    }
    free(line);
    fclose(f);
    return rc;
}

static int record_sum(const char *name, int lines, char sum[33])
{
    /* The reference pipes head -n to md5sum. A failed head after all its
     * output still leaves a valid digest. A failed md5sum vetoes the read. */
    int pipefd[2];
    if (pipe(pipefd))
        return -1;
    pid_t reader = fork();
    if (!reader) {
        close(pipefd[0]);
        /* The checksum consumer can finish with bytes already delivered
         * even if the body reader subsequently dies. */
        if (!barrier("read-record-body", "before")) {
            FILE *f = fopen(name, "rb");
            if (f) {
                char *line = NULL;
                size_t capacity = 0;
                ssize_t n;
                while (lines-- > 0 && (n = getline(&line, &capacity, f)) >= 0)
                    if (transfer(pipefd[1], line, n, 1))
                        break;
                free(line);
                fclose(f);
            }
            (void)barrier("read-record-body", "after");
        }
        _exit(0);
    }
    close(pipefd[1]);
    if (reader < 0) {
        close(pipefd[0]);
        return -1;
    }
    struct md5 ctx;
    md5_start(&ctx);
    unsigned char buf[4096];
    ssize_t n;
    while ((n = read(pipefd[0], buf, sizeof(buf))) != 0) {
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        md5_update(&ctx, buf, n);
    }
    close(pipefd[0]);
    while (waitpid(reader, NULL, 0) < 0 && errno == EINTR) {
    }
    if (n < 0)
        return -1;
    md5_finish(&ctx, sum);
    return 0;
}

static int execute(enum operation op, const char *name, char *arg, const char *point,
                   struct answer *reply)
{
    if (op == HANDOFF)
        return coordinate(name, atoi(arg), reply);
    (void)point;
    /* The shell checks the overrides and the pin before it reads the image. */
    char pin[33];
    if (op == STOCK_IMAGE && stock_pin(pin))
        return -1;
    int fd = -1;
    if (op == WRITE_BODY || op == APPEND_SUM) {
        fd = open(name, O_WRONLY | O_CREAT | (op == WRITE_BODY ? O_TRUNC : O_APPEND), 0600);
        if (fd < 0)
            return -1;
    }
    int rc = -1;
    if (!barrier(point, "before")) {
        switch (op) {
        case HANDOFF:
            break; /* handled before individual operation barriers */
        case BODY_HASH:
            rc = record_sum(name, atoi(arg), reply->sum);
            break;
        case FILE_HASH:
            rc = md5_file(name, reply->sum);
            break;
        case STOCK_IMAGE:
            rc = md5_file(name, reply->sum);
            if (!rc && strcmp(reply->sum, pin))
                rc = 1;
            break;
        case READ_LINE:
            rc = only_line(name, reply->line, sizeof(reply->line));
            break;
        case WRITE_BODY:
        case APPEND_SUM:
            rc = transfer(fd, arg, strlen(arg), 1);
            break;
        case SYNC:
            fd = open(name, O_RDONLY);
            if (fd >= 0)
                rc = fsync(fd);
            break;
        case RENAME:
            rc = rename(name, arg);
            break;
        case INSERT:
            rc = insert_module(name);
            break;
        case REPLY:
#ifdef RADIO_TEST
            if (getenv("CASE_DIR") && !access(case_path("full"), F_OK))
                break;
#endif
            rc = transfer(STDOUT_FILENO, arg, strlen(arg), 1);
            break;
        }
        if (barrier(point, "after"))
            rc = -1;
    }
    if (fd >= 0 && close(fd))
        rc = -1;
    return rc;
}

static void serve(int fd)
{
    struct request r;
    while (!transfer(fd, &r, sizeof(r), 0)) {
        char *name = receive(fd, r.name), *arg = receive(fd, r.arg), *point = receive(fd, r.point);
        if (!name || !arg || !point)
            _exit(1);
        struct answer answer = {.finished = NO_CLOCK, .handoff_ms = -1, .insert_ms = -1};
        answer.status = execute(r.op, name, arg, point, &answer);
        if (!strcmp(point, "stock-hash") || !strcmp(point, "diag-hash"))
            answer.finished = radio_now();
        free(name);
        free(arg);
        free(point);
        if (transfer(fd, &answer, sizeof(answer), 1))
            break;
        replied(r.op);
    }
    _exit(0);
}

/* This process's actor command sockets. A new actor closes them. */
static int sockets[8], held;
static void hold(int fd, int on)
{
    for (int i = 0; i < held; i++)
        if (sockets[i] == fd) {
            sockets[i] = sockets[--held];
            break;
        }
    if (on && held < 8)
        sockets[held++] = fd;
}

static int start(struct actor *a)
{
    int socks[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, socks))
        return -1;
    pid_t p = fork();
    if (!p) {
        close(socks[0]);
        /* Other actors can be alive. Inheriting their command sockets
         * would hold them open after the selector dies. Like the shell's
         * helpers, an actor keeps the launcher's wake writer. */
        for (int i = 0; i < held; i++)
            if (sockets[i] != socks[1])
                close(sockets[i]);
        held = 0;
        if (socks[1] != 3) {
            if (dup2(socks[1], 3) < 0)
                _exit(1);
            close(socks[1]);
        }
        /* The firmware reader may outlive the worker in flash I/O. Like the
         * shell's (6>&-) it holds no inherited descriptor, in particular not
         * the launcher's wake. */
        for (int i = 4; a->alone && i <= 1023; i++)
            close(i);
        serve(3);
    }
    close(socks[1]);
    if (p < 0) {
        close(socks[0]);
        return -1;
    }
    a->fd = socks[0];
    a->pid = p;
    hold(a->fd, 1);
    return 0;
}

int issue(struct actor *a, enum operation op, const char *name, const char *arg, const char *point)
{
    if (a->fd < 0 && start(a))
        return -1;
    struct request r = {op, strlen(name) + 1, strlen(arg) + 1, strlen(point) + 1};
    if (transfer(a->fd, &r, sizeof(r), 1) || transfer(a->fd, (void *)name, r.name, 1) ||
        transfer(a->fd, (void *)arg, r.arg, 1) || transfer(a->fd, (void *)point, r.point, 1)) {
        stop_actor(a);
        return -1;
    }
    return 0;
}

void stop_actor(struct actor *a)
{
    if (a->fd >= 0) {
        hold(a->fd, 0);
        close(a->fd);
    }
    if (a->pid > 0) {
        while (waitpid(a->pid, NULL, 0) < 0 && errno == EINTR) {
        }
    }
    a->fd = -1;
    a->pid = 0;
}

int answered(struct actor *a)
{
    struct pollfd p = {a->fd, POLLIN, 0};
    return a->fd >= 0 && poll(&p, 1, 0) == 1;
}

/* Never wait for an actor that may be stuck in a read: kill and forget it. */
void abandon(struct actor *a)
{
    if (a->pid > 0)
        fixture_cancel(a->pid);
    if (a->fd >= 0) {
        hold(a->fd, 0);
        close(a->fd);
    }
    a->fd = -1;
    a->pid = 0;
}

struct answer collect(struct actor *a)
{
    struct answer reply;
    if (a->fd >= 0 && !transfer(a->fd, &reply, sizeof(reply), 0))
        return reply;
    stop_actor(a);
    return (struct answer){.status = -2, .finished = NO_CLOCK, .handoff_ms = -1, .insert_ms = -1};
}

struct answer perform(struct actor *a, enum operation op, const char *name, const char *arg,
                      const char *point)
{
    if (issue(a, op, name, arg, point))
        return (struct answer){.status = -2, .finished = NO_CLOCK, .handoff_ms = -1, .insert_ms = -1};
    return collect(a);
}
