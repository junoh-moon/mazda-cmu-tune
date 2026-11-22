/* Test only (host): the daemon's video rows (waa/daemon/video.c) with the real storage (note() rows into
 * ./daemon.log) and a simulated clock. Commands on stdin, one per line:
 *   t <ms>                         set the monotonic clock
 *   w <text>                       replace $WAA_AAC_DIR/video by <text> and a newline (by rename)
 *   rm                             remove $WAA_AAC_DIR/video
 *   s <transport> <active|minute|end>  video_sample, as resource_sample calls it
 *   b                              video_session_begin (main.c: the session reached CONNECTED)
 *   c                              video_session_count, printed as "count <rc> <pid> <frames> <starts>"
 * Run by test_video.py in a temporary directory. */
#define _GNU_SOURCE
#include "daemon.h"
#include "video.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
        else if (!strcmp(line, "b"))
            video_session_begin();
        else if (!strcmp(line, "c")) {
            struct video_count v = {-9, -9, -9};
            int rc = video_session_count(&v);
            printf("count %d %lld %lld %lld\n", rc, v.pid, v.frames, v.starts);
        } else if (sscanf(line, "s %15s %15s", a, b) == 2)
            video_sample(a, !strcmp(b, "active") ? SAMPLE_ACTIVE : !strcmp(b, "end") ? SAMPLE_END : SAMPLE_MINUTE);
        else
            return 2;
    }
    return 0;
}
