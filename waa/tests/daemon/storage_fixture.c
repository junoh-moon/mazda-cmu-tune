/* Isolated temp-directory writer. Kill at publication boundaries including a
   partial temporary write; the production objects carry no fault switches. */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int64_t now = 1000000000;
int64_t wpp_now_ms(void) { return now; }
static const char *cut;
static void boundary(const char *name)
{
    if (cut && !strcmp(name, cut))
        raise(SIGKILL);
}
int __real_fsync(int fd);
int __wrap_fsync(int fd)
{
    struct stat st;
    int dir = !fstat(fd, &st) && S_ISDIR(st.st_mode);
    boundary(dir ? "before-dir-sync" : "before-sync");
    int rc = __real_fsync(fd);
    boundary(dir ? "after-dir-sync" : "after-sync");
    return rc;
}
int __real_rename(const char *src, const char *dest);
int __wrap_rename(const char *src, const char *dest)
{
    boundary("before-rename");
    int rc = __real_rename(src, dest);
    boundary("after-rename");
    return rc;
}
ssize_t __real_write(int fd, const void *buf, size_t n);
ssize_t __wrap_write(int fd, const void *buf, size_t n)
{
    if (cut && !strcmp(cut, "partial")) {
        (void)__real_write(fd, buf, n / 2);
        raise(SIGKILL);
    }
    return __real_write(fd, buf, n);
}
int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    if (!strcmp(argv[1], "retention")) {
        note("first_session_row");
        resource_sample("wireless", SAMPLE_ACTIVE);
        for (int minute = 0; minute < 600; minute++) {
            now += 60000;
            resource_sample("wireless", SAMPLE_MINUTE);
        }
        resource_sample("wireless", SAMPLE_END);
        note("last_session_row");
        return 0;
    }
    if (!strcmp(argv[1], "burst")) {
        for (int i = 0; i < 120000; i++) {
            now += 100;
            note("rfcomm source=signal device=7 status=0 redial_interval_ms=%d", i);
        }
        return 0;
    }
    if (!strcmp(argv[1], "credentials")) {
        char ssid[33], key[64];
        return credentials(ssid, key) ? 1 : printf("%s %s\n", ssid, key) < 0;
    }
    if (!strcmp(argv[1], "reclaim")) {
        reclaim_exported_log();
        return 0;
    }
    cut = getenv("CUT");
    if (!strcmp(argv[1], "rotate"))
        return snapshot_start(argv[2]) != 0;
    return snapshot_save("fixture-boot", argv[2], "Mazda-AA-12345678",
                         "0123456789abcdef0123456789abcdef") != 0;
}
