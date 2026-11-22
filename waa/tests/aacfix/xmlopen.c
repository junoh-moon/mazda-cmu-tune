/* Test only (ARM, under qemu-user on the stock rootfs): a process that maps the STOCK libaap_adplayer.so (linked
 * like aap_service) and opens a path twice with fopen, as aap_service's XML parse does (ales_osal_get_file_size,
 * then ales_osal_fopen): prints "TEST xml <first line>" per open. Used by gate.py case O (the offer guard with the
 * slot repair armed). Not aap_service, so chswap must leave the executable alone.
 *   xmlopen <path> */
#include <stdio.h>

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
    return 0;
}
