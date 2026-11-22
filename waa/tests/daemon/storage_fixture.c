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
/* The car's worst ordinary minute for the video rows: three new long arrival gaps (written the next
   minute, at most three) and display gaps, in a 25 fps session. */
static void car_video_state(int minute, int last)
{
    static char text[4096];
    const char *dir = getenv("WAA_AAC_DIR");
    long long sec = now / 1000;
    int at = snprintf(text, sizeof text,
        "vidmon=1 pid=3733 resolved=1 probe=1 sid=1 ended=%d starts=1 frames=%lld out=%lld bytes=%lld keys=%lld "
        "fails=0 frame_max=131072 gap100=%d gap250=%d gap500=%d gap_max=1734 gap_at=%lld out_gap100=%d "
        "out_gap250=%d out_gap500=%d out_max=1802 out_at=%lld first_ms=1000001500 last_ms=%lld sec=%lld",
        last, sec * 25, sec * 25 - 40, sec * 250000, sec / 2, 9 * minute, 3 * minute, minute, (long long)now - 9000,
        9 * minute, 3 * minute, minute, (long long)now - 8900, (long long)now, sec);
    const char *names[] = {" fin=", " fout=", " kib=", " fmax="};
    for (unsigned k = 0; k < 4; k++) {
        at += snprintf(text + at, sizeof text - at, "%s", names[k]);
        for (unsigned i = 0; i < 64; i++) {
            unsigned v[] = {i % 7 ? 27 : 9, i % 7 ? 26 : 8, i % 11 ? 247 : 1312, i % 13 ? 38 : 128};
            at += snprintf(text + at, sizeof text - at, "%s%u", i ? "," : "", v[k]);
        }
    }
    /* longest first: this minute's three (minute m's at 10, 25 and 40 s of it) and up to seven of the
       minutes before, written already */
    at += snprintf(text + at, sizeof text - at, " worst=");
    for (unsigned i = 0; i < 10 && minute - (int)i / 3 >= 1; i++) {
        long long t = 1000000000LL + 60000LL * (minute - (int)i / 3) - 50000 + (i % 3) * 15000;
        at += snprintf(text + at, sizeof text - at, "%s%lld/%u/%u/%u/%u/%u/%u/%u/%d/%u", i ? "," : "", t, 1734 - i * 97,
                       48213 + i * 1111, 27 - i, 1176 + i * 13, 25 + i, 1390 + i * 7, i == 0, i == 0 ? 15000 : -1,
                       i == 0 ? 1700 : 33);
    }
    at += snprintf(text + at, sizeof text - at, " oworst=");
    for (unsigned i = 0; i < 10; i++)
        at += snprintf(text + at, sizeof text - at, "%s%lld/%u", i ? "," : "", (long long)now - 49900 + i * 5000,
                       1802 - i * 60);
    at += snprintf(text + at, sizeof text - at, " burst=%lld/%lld/31/1180/495/1000,0/0/0/0/0/0", sec / 60,
                   (long long)now - 30000);
    char path[512], tmp[520];
    snprintf(path, sizeof path, "%s/video", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (f && fprintf(f, "%s\n", text) > 0 && !fclose(f))
        rename(tmp, path);
}
/* A row of the car's length (cmu-20261123-f7c4 daemon.log, the v1.6.3 session): synthetic words, no content. */
static void car_row(const char *kind, int length)
{
    char row[400];
    int n = snprintf(row, sizeof row, "%s", kind);
    for (int i = 0; n < length - 14 && n < (int)sizeof row - 10; i++) /* "1000000000 " and the newline */
        n += snprintf(row + n, sizeof row - n, " f%d=%d", i % 10, 100 + i);
    note("%s", row);
}
/* WAA_PROC for the sample of minute m: $FIXTURE_PROC/<m> (test_storage.py writes the car's counters per
   minute there); this process is the daemon in each. */
static void car_proc(int m)
{
    static char path[512], self[600];
    snprintf(path, sizeof path, "%s/%d", getenv("FIXTURE_PROC"), m);
    snprintf(self, sizeof self, "%s/%d", path, (int)getpid());
    if (symlink("daemon", self) && errno != EEXIST)
        perror("car_proc");
    setenv("WAA_PROC", path, 1);
}
static void car_rx(long long bytes)
{
    char path[512];
    snprintf(path, sizeof path, "%s/statistics/rx_bytes", getenv("WAA_WLAN_SYS"));
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%lld\n", bytes);
        fclose(f);
    }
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
    if (!strcmp(argv[1], "car")) {
        /* A car session of argv[2] minutes with the car's row mix (the v1.6.3 session of cmu-20261123-f7c4:
           per minute 10 task, 7 irq, 6 memory and 3 cpu rows; its event rows at their lengths) and every
           row of this build, the worst ordinary minute for the event rows: three long video gaps a minute. */
        int minutes = atoi(argv[2]);
        long long rx = 12733;
        note("first_session_row");
        car_row("projection_activated", 45);
        bca_state(1, 3);
        bca_state(2, 3);
        bca_state(4, 3);
        bca_state(6, 3);
        bca_state(16, 3);
        car_proc(0);
        car_rx(rx);
        resource_sample("wireless", SAMPLE_ACTIVE);
        for (int minute = 1; minute <= minutes; minute++) {
            for (int second = 0; second < 60; second++) {
                int64_t until = INT64_MAX;
                now += 1000;
                rx += 400000 + (second % 9) * 70000;
                car_rx(rx);
                link_tick(&until);
                if (second == 20 || second == 50) /* the stock segments' keeper: receipt rows */
                    note_receipt("oem_keep why=tick kept=log_0003.tar.gz:46463 skipped=none kept_bytes=46463 "
                                 "total_bytes=580221 files=8");
            }
            if (minute % 10 == 2) /* the stock Bluetooth policy drops and restores profiles (7 rows) */
                for (int i = 0; i < 7; i++)
                    car_row("bca", 63);
            car_video_state(minute, 0);
            car_proc(minute);
            resource_sample("wireless", SAMPLE_MINUTE);
            /* The probe's row at the car's length with tonight's noise field. */
            note("radio sta=1 sig=-83 txr=72.2 ina=40 mcs=7 sgi=1 noise=-92 rtt=3.835/29.013/92.478 rx=3/3");
        }
        /* The end as the car wrote it (daemon.log lines 854-903 of that session, at their lengths), with
           this build's stream rows and the channel-switch probe at teardown; 42 s after the last minute. */
        for (int second = 0; second < 42; second++) {
            int64_t until = INT64_MAX;
            now += 1000;
            link_tick(&until);
        }
        car_row("ap", 51);
        car_row("shim=idle", 35);
        car_row("shim_ended", 48);
        car_video_state(minutes, 1);
        car_proc(minutes + 1);
        resource_sample("wireless", SAMPLE_END);
        note("stream mode=stock xml=derived media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=stock "
             "why=stock-start misses=0 aac_bytes=0 pcm_bytes=47185920 audio_ms=1795000 gap200=12 gap1000=1 "
             "gap_max=1312 gap_at=1001234567 push_wait=0 wait_run=0");
        note("stream-repair media_player=pcm slot_moved=0 reactivated=0 armed=1 offer=stock first=pcm defaulted=0 "
             "asc=-");
        car_row("finish", 182);
        for (int i = 0; i < 7; i++)
            car_row("bca", 63);
        car_row("ap_cmd", 38);
        car_row("ap", 44);
        car_row("ap chsw_probe", 120);
        car_row("ap sta_summary", 128);
        car_row("ap teardown", 112);
        car_row("ap teardown_kernel", 60);
        car_row("ap", 36);
        car_row("ap_worker_exit", 30);
        car_row("rfcomm_down", 95);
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
    if (!strcmp(argv[1], "priority")) {
        /* At one instant: a minute's detail rows more than the credit holds, then the event rows of a
           session end (a gap, the stream row); then a quiet minute and one more row. */
        for (int i = 0; i < 60; i++)
            note_detail("task transport=wireless n=10 ticks=aap_service:180/106,jciAAPA:73/107,row:%d", i);
        note("video_gap sid=1 at=999998500 ms=1734 step=33 size=48213 before=27/1176 after=25/1390 key=1 "
             "quiet=15000 kbps=5933/120/4200 rxq=0/0/2900");
        note("stream mode=stock xml=derived media=pcm aac_frames=0 aac_err=0 aac_starts=0 playing=0 next=stock");
        now += 60000;
        note("finish reason=disconnected");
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
