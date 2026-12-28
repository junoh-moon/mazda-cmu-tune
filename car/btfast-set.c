/* Item btfast (car/lib.sh setting_*): one stock setting through the stock settings service.
 *   btfast-set get|on|off
 * The service (/jci/settings, "settings" in sm.conf) keeps the value in its own store and writes
 * that store itself, so the value is changed only by its C API, never in a file. The key and the
 * two values are fixed at build time (tools/build_package.py SETTING); any other value is another
 * tool's and is left alone. on and off flush also when the value is already right, so that a call
 * cut between set and flush is finished by the next one.
 * Prints "btfast=stock", "btfast=ours" or "btfast=other:N" only for a value it read back (after a
 * flush for on and off). Exit 0 = done, 1 = no answer or failed, 3 = another tool's value.
 * alarm() ends a call the service never answers. Run with LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib. */
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SYSTEM 2   /* the settings owner "System", as jciBCA reads it */

static int (*open_)(void **), (*get_)(void *, int, const char *, unsigned *),
    (*set_)(void *, int, const char *, unsigned, unsigned *), (*flush_)(void *);

static int say(unsigned v)
{
    if (v == STOCK) puts("btfast=stock");
    else if (v == OURS) puts("btfast=ours");
    else printf("btfast=other:%u\n", v);
    fflush(stdout);
    return v == STOCK || v == OURS ? 0 : 3;
}

static int work(const char *cmd)
{
    void *lib, *r = 0;
    unsigned v = 0, flag = 0, to = OURS, from = STOCK;

    if (!(lib = dlopen("/jci/lib/libjcisettings.so", RTLD_NOW))) return 1;
    *(void **)&open_ = dlsym(lib, "SETTINGS_Registry_openDefault");
    *(void **)&get_ = dlsym(lib, "SETTINGS_Registry_getU32");
    *(void **)&set_ = dlsym(lib, "SETTINGS_Registry_setU32");
    *(void **)&flush_ = dlsym(lib, "SETTINGS_Registry_flush");
    if (!open_ || !get_ || !set_ || !flush_ || open_(&r) || !r || get_(r, SYSTEM, KEY, &v)) return 1;
    if (!strcmp(cmd, "get") || (v != STOCK && v != OURS)) return say(v);
    if (!strcmp(cmd, "off")) { to = STOCK; from = OURS; }
    /* set's last argument returns a flag (1 on the stock service), NOT the previous value */
    if (v == from && set_(r, SYSTEM, KEY, to, &flag)) return 1;
    if (flush_(r)) {
        if (v == from) set_(r, SYSTEM, KEY, from, &flag);
        return 1;
    }
    if (get_(r, SYSTEM, KEY, &v)) return 1;
    return say(v) || v != to;
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "get") && strcmp(argv[1], "on") && strcmp(argv[1], "off"))) return 2;
    alarm(10);
    _exit(work(argv[1]));   /* no exit handlers: the client library's threads are still running */
}
