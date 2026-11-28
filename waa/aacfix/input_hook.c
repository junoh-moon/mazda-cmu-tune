/* InputSource::sendInputReport calls the receiver's own protobuf serializer.
 * At its common exit the serializer calls libstdc++ string::data() through
 * the PLT, once for every report. Observe just that caller on the pinned ELF.
 * No string contents, input arguments, code or object fields are accessed. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>

int waa_aap_exe(void);
int waa_pinned_text(void);
void waa_driver_input(void);
void waa_input_start(void);

typedef const char *(*string_data_fn)(const void *);
static string_data_fn stock_data;
static uintptr_t input_return;

__attribute__((constructor)) static void resolve_input(void)
{
    int e = errno;
    stock_data = (string_data_fn)dlsym(RTLD_NEXT, "_ZNKSs4dataEv");
    if (waa_aap_exe() && waa_pinned_text() &&
        (uintptr_t)dlsym(RTLD_DEFAULT, "_ZTV11InputReport") == 0x1f5e60) {
        waa_input_start();
        input_return = 0xc586c;
    }
    errno = e;
}

__attribute__((visibility("default"))) const char *_ZNKSs4dataEv(const void *s)
{
    string_data_fn next = stock_data;
    if (!next) { /* a dependent library's constructor can precede ours */
        int e = errno;
        next = (string_data_fn)dlsym(RTLD_NEXT, "_ZNKSs4dataEv");
        errno = e;
    }
    const char *p = next(s); /* required by the stock executable's libstdc++ ABI */
    if ((uintptr_t)__builtin_return_address(0) == input_return) {
        int e = errno;
        waa_driver_input();
        errno = e;
    }
    return p;
}
