/* QEMU fixture in the checksum-pinned aap_service. Exercise the receiver's
 * real InputReport and serializer before starting hardware services. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

__attribute__((constructor)) static void serialize(void)
{
    /* Addresses from the pinned aap_service symbols. Field 31 is unknown
     * to both messages and makes string::data() return bytes we can check. */
    static const unsigned char payload[] = {8, 123, 0xf8, 0x01, 0x2a};
    unsigned long long report[32], ack[32];
    unsigned char bytes[sizeof payload] = {0};
    void (*construct)(void *) = (void *)0xc4354;
    void (*construct_ack)(void *) = (void *)0xbc128;
    int (*parse)(void *, const void *, int) = (void *)0x1907f0;
    int (*to_array)(const void *, void *, int) = (void *)0x191318;
    void (*destroy)(void *) = (void *)0xc45a0;

    construct_ack(ack);
    if (!parse(ack, payload, sizeof payload)) _exit(2);
    errno = ERANGE;
    if (!to_array(ack, bytes, sizeof bytes) || memcmp(bytes, payload, sizeof bytes) || errno != ERANGE) {
        puts("FAIL stock Ack bytes or errno changed");
        fflush(stdout);
        _exit(2);
    }

    construct(report);
    if (!parse(report, payload, sizeof payload)) _exit(2);
    memset(bytes, 0, sizeof bytes);
    errno = ERANGE;
    int ok = to_array(report, bytes, sizeof bytes) && errno == ERANGE;
    destroy(report);
    if (!ok || memcmp(bytes, payload, sizeof bytes)) {
        printf("FAIL InputReport bytes or errno changed: unknown field %02x %02x %02x\n",
               bytes[2], bytes[3], bytes[4]);
        fflush(stdout);
        _exit(2);
    }
    char line[96];
    for (int i = 0; i < 80; i++) {
        FILE *f = fopen("/tmp/waa-aac/inputs", "r");
        if (f) {
            int found = fgets(line, sizeof line, f) && fgets(line, sizeof line, f) &&
                        strstr(line, " -1 -1 0 -1 1000 -1");
            fclose(f);
            if (found) { puts("stock InputReport and Ack bytes and errno unchanged, silent window published"); fflush(stdout); _exit(0); }
        }
        usleep(50000);
    }
    puts("FAIL stock InputReport and Ack bytes and errno unchanged, missing silent window");
    fflush(stdout);
    _exit(1);
}
