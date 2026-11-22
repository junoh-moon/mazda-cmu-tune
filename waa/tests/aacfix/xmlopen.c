/* Test only (ARM, under qemu-user on the stock rootfs): a process that maps the STOCK libaap_adplayer.so (linked
 * like aap_service) and opens a path twice with fopen, as aap_service's XML parse does (ales_osal_get_file_size,
 * then ales_osal_fopen): prints "TEST xml <first line>" per open. Used by gate.py case O (the offer guard with the
 * slot repair armed). Not aap_service, so chswap must leave the executable alone.
 *   xmlopen <path> [unknown]
 * unknown: then pushes to two player objects whose construction the adapter never saw (no bus watch: a fingerprint
 * or wrapping change), three to a guidance player (stream 0xa02) and four to a media player (stream 0xa03, codec
 * AAC), the last after more than a second (the adapter publishes at most about once a second). The stock push
 * answers -2 for them (no appsrc at +4: its own check) and touches nothing else. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int gst_media_audio_player_push_buffer(void *p, int hi, const uint8_t *d, size_t n, uint32_t lo, uint32_t th);

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int k = 0; k < 2; k++) {
        char line[128] = "";
        FILE *f = fopen(argv[1], "r");
        if (!f || !fgets(line, sizeof line, f)) printf("TEST xml (none)\n");
        else printf("TEST xml %s", line);
        if (f) fclose(f);
    }
    if (argc > 2 && !strcmp(argv[2], "unknown")) {
        static uint32_t guidance[5] = {1, 16000, 16, 3, 0xa02}, media[5] = {2, 48000, 16, 1, 0xa03};
        static uint8_t g[0x80] __attribute__((aligned(8))), m[0x80] __attribute__((aligned(8))), data[100];
        uint32_t *gp = guidance, *mp = media;
        memcpy(g + 0x6c, &gp, sizeof gp);
        memcpy(m + 0x6c, &mp, sizeof mp);
        int r = 0;
        for (int i = 0; i < 3; i++) r |= gst_media_audio_player_push_buffer(g, 0, data, sizeof data, 0, 0) != -2;
        for (int i = 0; i < 4; i++) {
            if (i == 3) usleep(1100000);
            r |= gst_media_audio_player_push_buffer(m, 0, data, sizeof data, 0, 0) != -2;
        }
        printf("TEST unknown pushes %s\n", r ? "answered otherwise" : "answered -2");
    }
    return 0;
}
