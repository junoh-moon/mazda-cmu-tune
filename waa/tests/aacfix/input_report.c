/* QEMU fixture in the checksum-pinned aap_service. Exercise the receiver's
 * real InputReport and serializer before starting hardware services. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

__attribute__((constructor)) static void serialize(void)
{
    unsigned long long report[16];
    unsigned char bytes[8] = {0};
    void (*construct)(void *) = (void *)0xc4354;
    void (*timestamp)(void *, unsigned long long) = (void *)0x13794c;
    int (*to_array)(void *, void *, int) = (void *)0x191318;
    void (*destroy)(void *) = (void *)0xc45a0;
    construct(report);
    timestamp(report, 123);
    int ok = to_array(report, bytes, sizeof bytes);
    destroy(report);
    if (!ok || bytes[0] != 8 || bytes[1] != 123 || bytes[2]) _exit(2);
    char line[96];
    for (int i = 0; i < 80; i++) {
        FILE *f = fopen("/tmp/waa-aac/inputs", "r");
        if (f) {
            int found = fgets(line, sizeof line, f) && fgets(line, sizeof line, f) &&
                        strstr(line, " -1 -1 0 -1 1000 -1");
            fclose(f);
            if (found) { puts("stock input serialized unchanged, silent window published"); fflush(stdout); _exit(0); }
        }
        usleep(50000);
    }
    puts("FAIL stock input serialized unchanged, missing silent window");
    fflush(stdout);
    _exit(1);
}
