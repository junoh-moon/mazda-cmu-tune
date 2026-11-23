/* Test only (host): the daemon's video rows (waa/daemon/video.c) with the real storage (note() rows into
 * ./daemon.log) and a simulated clock. Commands on stdin, one per line:
 *   t <ms>                         set the monotonic clock
 *   w <text>                       replace $WAA_AAC_DIR/video by <text> and a newline (by rename)
 *   rm                             remove $WAA_AAC_DIR/video
 *   age <ms>                       set its modification time <ms> before the wall clock's now (the last
 *                                  publication; video.c compares it with the wall clock at its read)
 *   s <transport> <active|minute|end>  video_sample, as resource_sample calls it
 *   b                              video_session_begin (main.c: the session reached CONNECTED)
 *   c                              video_session_count, printed as "count <rc> <pid> <frames> <starts>"
 *   e <transport>                  video_early (main.c: the 20 s early sample)
 *   fill                           spend the writer's key-row credit (key rows until one is refused)
 * Run by test_video.py in a temporary directory. */
#define _GNU_SOURCE
#include "daemon.h"
#include "video.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int64_t now = 1000;
int64_t wpp_now_ms(void) { return now; }

int main(void)
{
    static char line[8192], path[512], tmp[520];
    snprintf(path, sizeof path, "%s/video", setting("WAA_AAC_DIR", "/tmp/waa-aac"));
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\n")] = 0;
        char a[16], b[16];
        if (!strncmp(line, "t ", 2))
            now = strtoll(line + 2, NULL, 10);
        else if (!strncmp(line, "w ", 2)) {
            FILE *f = fopen(tmp, "w");
            if (!f || fprintf(f, "%s\n", line + 2) < 0 || fclose(f) || rename(tmp, path))
                return 1;
        } else if (!strcmp(line, "rm"))
            unlink(path);
        else if (!strncmp(line, "age ", 4)) {
            long long ms = strtoll(line + 4, NULL, 10);
            struct timespec t[2];
            clock_gettime(CLOCK_REALTIME, &t[0]);
            long long at = (long long)t[0].tv_sec * 1000 + t[0].tv_nsec / 1000000 - ms;
            t[0].tv_sec = (time_t)(at / 1000), t[0].tv_nsec = (long)(at % 1000) * 1000000;
            t[1] = t[0];
            if (utimensat(AT_FDCWD, path, t, 0))
                return 1;
        } else if (!strcmp(line, "b"))
            video_session_begin();
        else if (!strcmp(line, "c")) {
            struct video_count v = {-9, -9, -9};
            int rc = video_session_count(&v);
            printf("count %d %lld %lld %lld\n", rc, v.pid, v.frames, v.starts);
        } else if (!strcmp(line, "fill")) {
            while (note("video fill xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"))
                ;
        } else if (sscanf(line, "e %15s", a) == 1)
            video_early(a);
        else if (sscanf(line, "s %15s %15s", a, b) == 2)
            video_sample(a, !strcmp(b, "active") ? SAMPLE_ACTIVE : !strcmp(b, "end") ? SAMPLE_END : SAMPLE_MINUTE);
        else
            return 2;
    }
    return 0;
}
