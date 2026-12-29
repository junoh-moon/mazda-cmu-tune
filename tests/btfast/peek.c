/* Independent client of the stock settings API for tests/btfast_stock_test.sh (never shipped):
   peek = the timeout, "other" = another BCA setting, "set N" = what another tool would write,
   "poke N" = the same cut before its flush (the value is only in the server's memory). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int SETTINGS_Registry_openDefault(void **);
int SETTINGS_Registry_getU32(void *, int, const char *, unsigned *);
int SETTINGS_Registry_setU32(void *, int, const char *, unsigned, unsigned *);
int SETTINGS_Registry_getU8(void *, int, const char *, unsigned char *);
int SETTINGS_Registry_flush(void *);
#define KEY "com/jci/blm/bca/incomingConnTimeout"
int main(int argc, char **argv)
{
    void *r = 0; unsigned v = 0, old; unsigned char b = 0;
    alarm(15);
    if (SETTINGS_Registry_openDefault(&r) || !r) return 1;
    if (argc > 2 && SETTINGS_Registry_setU32(r, 2, KEY, atoi(argv[2]), &old)) return 1;
    if (argc > 2 && !strcmp(argv[1], "set") && SETTINGS_Registry_flush(r)) return 1;
    if (argc == 2) { if (SETTINGS_Registry_getU8(r, 2, "com/jci/blm/bca/btsetting", &b)) return 1; v = b; }
    else if (SETTINGS_Registry_getU32(r, 2, KEY, &v)) return 1;
    printf("peek=%u\n", v); fflush(stdout);
    _exit(0);
}
