/* Isolated temp-directory writer. Kill at publication boundaries including a
   partial temporary write; the production objects carry no fault switches. */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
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
    /* A partition with room for one snapshot only: the rename into
       volatile.first fails (adv3 D4). */
    if (getenv("FIXTURE_FAIL_FIRST") && !strcmp(dest, "volatile.first")) {
        errno = ENOSPC;
        return -1;
    }
    int rc = __real_rename(src, dest);
    boundary("after-rename");
    return rc;
}
ssize_t __real_write(int fd, const void *buf, size_t n);
ssize_t __wrap_write(int fd, const void *buf, size_t n)
{
    /* The stock logger still writing a segment while it is copied (adv4 E1). */
    const char *grow = getenv("FIXTURE_GROW");
    static int grown;
    if (grow && !grown && n >= 4 && !memcmp(buf, "\x09\x09\x09\x09", 4)) { /* while copying it */
        grown = 1;
        int g = open(grow, O_WRONLY | O_APPEND);
        if (g >= 0) {
            (void)__real_write(g, "more", 4);
            close(g);
        }
    }
    /* A keeper killed after its first archive write (adv5 codex-b 2). */
    if (getenv("FIXTURE_DIE_COPYING") && n >= 4 && !memcmp(buf, "\x0a\x0a\x0a\x0a", 4)) {
        (void)__real_write(fd, buf, n);
        raise(SIGKILL);
    }
    if (cut && !strcmp(cut, "partial")) {
        (void)__real_write(fd, buf, n / 2);
        raise(SIGKILL);
    }
    return __real_write(fd, buf, n);
}
/* The keeper's free-space look (FIXTURE_FREE_KIB: what the partition has free). */
int __real_statvfs(const char *path, struct statvfs *v);
int __wrap_statvfs(const char *path, struct statvfs *v)
{
    int rc = __real_statvfs(path, v);
    const char *free_kib = getenv("FIXTURE_FREE_KIB");
    if (!rc && free_kib) {
        v->f_frsize = 1024;
        v->f_bavail = strtoul(free_kib, NULL, 10);
    }
    return rc;
}
/* The aap_service preload's video state (waa/aacfix/vidmon.c layout, the keys checked against the real
   preload by the aacfix gate) as a 30 fps session leaves it: written before each minute sample, and at
   the end; ten long arrival gaps and ten display gaps early in the session, written once. */
static void video_state(int last)
{
    static char text[4096];
    const char *dir = getenv("WAA_AAC_DIR");
    if (!dir)
        return;
    long long sec = now / 1000;
    int at = snprintf(text, sizeof text,
        "vidmon=1 pid=3733 resolved=1 probe=1 sid=1 ended=%d starts=1 frames=%lld out=%lld bytes=%lld keys=%lld "
        "fails=0 frame_max=98765 gap100=123 gap250=45 gap500=6 gap_max=1234 gap_at=1000123456 out_gap100=234 "
        "out_gap250=56 out_gap500=7 out_max=2345 out_at=1000234567 first_ms=1000000500 last_ms=%lld sec=%lld",
        last, sec * 30, sec * 30, sec * 300000, sec / 2, (long long)now, sec);
    const char *names[] = {" fin=", " fout=", " kib=", " fmax="};
    unsigned values[] = {30, 30, 293, 41};
    for (unsigned k = 0; k < 4; k++) {
        at += snprintf(text + at, sizeof text - at, "%s", names[k]);
        for (unsigned i = 0; i < 64; i++)
            at += snprintf(text + at, sizeof text - at, "%s%u", i ? "," : "", values[k]);
    }
    at += snprintf(text + at, sizeof text - at, " worst=");
    for (unsigned i = 0; i < 10; i++)
        at += snprintf(text + at, sizeof text - at, "%s%lld/%u/48213/25/176/30/390/1/15000/33", i ? "," : "",
                       1000100000LL + i * 1000, 1234 - i);
    at += snprintf(text + at, sizeof text - at, " oworst=");
    for (unsigned i = 0; i < 10; i++)
        at += snprintf(text + at, sizeof text - at, "%s%lld/%u", i ? "," : "", 1000200000LL + i, 2345 - i);
    at += snprintf(text + at, sizeof text - at, " burst=%lld/%lld/31/1180/495/1000,0/0/0/0/0/0", sec / 60,
                   (long long)now - 30000);
    char path[512], tmp[520];
    snprintf(path, sizeof path, "%s/video", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (f && fprintf(f, "%s\n", text) > 0 && !fclose(f))
        rename(tmp, path);
}
static const char *fixture_boot(void)
{
    const char *boot = getenv("FIXTURE_BOOT");
    return boot ? boot : "11111111-2222-3333-4444-555555555555";
}
int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    if (!strcmp(argv[1], "retention")) {
        note("first_session_row");
        /* The stock Bluetooth manager's services as a car session has them (bus.c passes them on). */
        bca_state(1, 3);
        bca_state(2, 3);
        bca_state(4, 0);
        bca_state(6, 3);
        bca_state(16, 3);
        resource_sample("wireless", SAMPLE_ACTIVE);
        for (int minute = 0; minute < 600; minute++) {
            for (int second = 0; second < 60; second++) {
                int64_t until = INT64_MAX;
                now += 1000;
                link_tick(&until);
            }
            video_state(0);
            resource_sample("wireless", SAMPLE_MINUTE);
            /* The radio probe's row as test_daemon.py's car fixture makes it
               (test_wireless_link_rows); the probe itself runs from main.c. */
            note("radio sta=1 sig=-45 txr=65.0 ina=304 mcs=7 sgi=1 noise=-92 rtt=1.234/62.345/203.456 rx=3/3");
        }
        video_state(1);
        resource_sample("wireless", SAMPLE_END);
        note("last_session_row");
        return 0;
    }
    if (!strcmp(argv[1], "diag")) {
        /* The sampler's receive queue from this host's real kernel: a loopback
           connection on the receiver port with 1234 bytes the server has not read,
           found once in /proc/net/tcp (WAA_PROC=/proc) and then asked for by inet_diag. */
        int l = socket(AF_INET, SOCK_STREAM, 0), one = 1;
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(RECEIVER_PORT)};
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (l < 0 || setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) ||
            bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 1))
            return 3;
        int c = socket(AF_INET, SOCK_STREAM, 0);
        if (c < 0 || connect(c, (struct sockaddr *)&a, sizeof a))
            return 4;
        int srv = accept(l, NULL, NULL);
        static char data[1234];
        if (srv < 0 || send(c, data, sizeof data, 0) != (ssize_t)sizeof data)
            return 5;
        usleep(200000);
        int found = receiver_find();
        printf("found=%d rxq=%ld\n", found, receiver_rxq());
        return 0;
    }
    if (!strcmp(argv[1], "burst")) {
        for (int i = 0; i < 120000; i++) {
            now += 100;
            note("rfcomm source=signal device=7 status=0 redial_interval_ms=%d", i);
        }
        return 0;
    }
    if (!strcmp(argv[1], "burst-keep")) { /* the credit spent at one instant, then a look */
        for (int i = 0; i < 200; i++)
            note("rfcomm source=signal device=7 status=0 redial_interval_ms=%d", i);
        return keep_oem_archives(argv[2], fixture_boot());
    }
    if (!strcmp(argv[1], "filter")) { /* stdin lines -> kept, masked lines on stdout */
        static char line[65536], out[70000];
        while (fgets(line, sizeof line, stdin)) {
            line[strcspn(line, "\n")] = 0;
            int kept = oem_filter(line, out, sizeof out);
            if (kept)
                printf("%d %s\n", kept, out);
        }
        return 0;
    }
    if (!strcmp(argv[1], "words")) { /* the zone table's keep words */
        const char *zone, *word;
        int nocase;
        for (unsigned i = 0; (word = oem_keep_word(i, &zone, &nocase)); i++)
            printf("%s\t%d\t%s\n", zone, nocase, word);
        return 0;
    }
    if (!strcmp(argv[1], "credentials")) {
        char ssid[33], key[64];
        return credentials(ssid, key) ? 1 : printf("%s %s\n", ssid, key) < 0;
    }
    if (!strcmp(argv[1], "keep")) /* one look (the keeper child's or the guard's) */
        return keep_oem_archives(argv[2], fixture_boot());
    if (!strcmp(argv[1], "reclaim")) {
        reclaim_exported_log();
        return 0;
    }
    cut = getenv("CUT");
    if (!strcmp(argv[1], "row")) { /* one admitted row, killable at CUT */
        note("%s", argv[2]);
        return 0;
    }
    if (!strcmp(argv[1], "rotate"))
        return snapshot_start(argv[2]) != 0;
    /* "first:EVENT": the caller's decision that this is a charged or
       unrecoverable failure (main.c finish/stop_offers, adv3 D1). */
    const char *event = argv[2];
    if (!strncmp(event, "first:", 6)) {
        snapshot_first_next();
        event += 6;
    }
    int rc = snapshot_save("fixture-boot", event, "Mazda-AA-12345678",
                           "0123456789abcdef0123456789abcdef") != 0;
    const char *look = oem_keep_requested(); /* a trigger asks the coordinator for a look */
    if (look)
        printf("look=%s\n", look);
    return rc;
}
