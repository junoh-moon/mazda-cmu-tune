#define _GNU_SOURCE
#include "daemon.h"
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

/* cwd is the verified private directory for the lifetime of this process. */
void note(const char *fmt, ...)
{
    char line[384];
    int n = snprintf(line, sizeof line, "%lld ", (long long)wpp_now_ms());
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    strcat(line, "\n");
    struct stat st;
    if (!lstat("daemon.log", &st) && st.st_size + (off_t)strlen(line) > 32768)
        if (rename("daemon.log", "daemon.log.1"))
            return;
    int fd = open("daemon.log", O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        if (write(fd, line, strlen(line)) < 0)
            perror("daemon.log");
        close(fd);
    } else
        perror("daemon.log");
}

static int atomic_file(const char *name, const char *data)
{
    int fd = open(".new", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return -1;
    size_t len = strlen(data);
    int bad = write(fd, data, len) != (ssize_t)len || fsync(fd);
    if (close(fd) || bad || rename(".new", name))
        return -1;
    fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    bad = fsync(fd);
    close(fd);
    return bad;
}

int save_record(const struct record *r)
{
    char text[240];
    snprintf(text, sizeof text, "%s %u %u %ld %llu %s %u %u\n", r->boot, r->failures, r->stopped,
             r->pid, r->born, r->reason, r->signal_seen, r->radio);
    return atomic_file("state", text);
}

/* Presence latches the launcher off across boots; preserve the first incident.
 */
int mark_bds_restart(const struct record *r)
{
    struct stat st;
    if (!lstat("bt-fail", &st))
        return 0;
    if (errno != ENOENT)
        return -1;
    char buf[128];
    snprintf(buf, sizeof buf, "reason=bds-restarted boot=%s count=1\n", r->boot);
    return atomic_file("bt-fail", buf);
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
        unsigned char bytes[20];
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return -1;
        ssize_t n = read(fd, bytes, sizeof bytes);
        close(fd);
        if (n != sizeof bytes)
            return -1;
        char hex[41];
        for (unsigned i = 0; i < sizeof bytes; i++)
            sprintf(hex + 2 * i, "%02x", bytes[i]);
        snprintf(text, sizeof text, "Mazda-AA-%.8s\n%s\n", hex, hex + 8);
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
