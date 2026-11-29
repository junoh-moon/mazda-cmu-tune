/* QEMU fixture in the checksum-pinned aap_service. Exercise one of the
 * receiver's real protobuf serializers before starting hardware services. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

__attribute__((constructor)) static void serialize(void)
{
    const char *kind = getenv("WAA_TEST_SERIALIZER");
    if (!kind || (strcmp(kind, "Ack") && strcmp(kind, "InputReport"))) _exit(2);
    int is_report = !strcmp(kind, "InputReport");

    /* Addresses from the pinned aap_service symbols. Field 31 is unknown
     * to both messages and makes string::data() return bytes we can check. */
    static const unsigned char payload[] = {8, 123, 0xf8, 0x01, 0x2a};
    unsigned long long message[32];
    unsigned char bytes[sizeof payload] = {0};
    void (*construct)(void *) = is_report ? (void *)0xc4354 : (void *)0xbc128;
    int (*parse)(void *, const void *, int) = (void *)0x1907f0;
    int (*to_array)(const void *, void *, int) = (void *)0x191318;

    construct(message);
    if (!parse(message, payload, sizeof payload)) _exit(2);
    errno = ERANGE;
    if (!to_array(message, bytes, sizeof bytes) || errno != ERANGE || memcmp(bytes, payload, sizeof bytes)) {
        printf("FAIL stock %s bytes or errno changed: unknown field %02x %02x %02x\n",
               kind, bytes[2], bytes[3], bytes[4]);
        fflush(stdout);
        _exit(2);
    }

    /* A silent window closes after one second. Allow the same bounded
     * publication window when verifying that Ack leaves no episode. */
    for (int i = 0; i < 80; i++) {
        FILE *f = fopen("/tmp/waa-aac/inputs", "r");
        if (f) {
            char header[96], episode[96];
            int good = fgets(header, sizeof header, f) && fgets(episode, sizeof episode, f) &&
                       strstr(episode, " -1 -1 0 -1 1000 -1\n") && fgetc(f) == EOF;
            fclose(f);
            if (is_report && good) {
                puts("stock InputReport bytes and errno unchanged, 1 silent episode");
                fflush(stdout);
                _exit(0);
            }
            printf("FAIL stock %s published unexpected input state\n", kind);
            fflush(stdout);
            _exit(1);
        }
        usleep(50000);
    }
    puts(is_report ? "FAIL stock InputReport missing silent episode" :
                     "stock Ack bytes and errno unchanged, 0 episodes");
    fflush(stdout);
    _exit(is_report);
}
