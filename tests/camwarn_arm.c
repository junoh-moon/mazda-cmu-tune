/* Run NA 74.00.324A NatG_GetImageDetails directly under qemu-arm. Map only
 * the first LOAD segment. Relocate its switch and table pointers; supply
 * language, libc and logging at the call destinations from stock objdump.
 * No Wayland, camera, or vehicle services run here. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

typedef struct { int x, y; char path[100]; } Image;
typedef Image (*Lookup)(unsigned, unsigned);
static unsigned language;
static unsigned get_language(void) { return language; }
static int log_enabled(void) { return 0; }

static void bind_call(unsigned char *p, uintptr_t fn)
{
    uint32_t jump[] = {0xe51ff004, fn}; /* ldr pc, [pc, #-4] */
    memcpy(p, jump, sizeof jump);
}

static Lookup load(const char *file)
{
    FILE *f = fopen(file, "rb");
    if (!f) return NULL;
    unsigned char *base = mmap(NULL, 0x15584, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE, fileno(f), 0);
    fclose(f);
    if (base == MAP_FAILED) return NULL;
    const int ptrs[] = {0x4ca4, 0x4ca8, 0x4cac, 0x4cb0, 0x4cb4,
                        0x4f34, 0x4f58, 0x4f5c, 0x4f60};
    for (unsigned i = 0; i < sizeof ptrs / sizeof ptrs[0]; i++)
        *(uintptr_t *)(base + ptrs[i]) += (uintptr_t)base;
    bind_call(base + 0x641c, (uintptr_t)get_language);
    bind_call(base + 0x2da8, (uintptr_t)memset);
    bind_call(base + 0x2f28, (uintptr_t)memcpy);
    bind_call(base + 0x2fd0, (uintptr_t)log_enabled);
    __builtin___clear_cache((char *)base, (char *)base + 0x15584);
    if (mprotect(base, 0x15584, PROT_READ | PROT_EXEC)) return NULL;
    return (Lookup)(base + 0x4bb4);
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    Lookup stock = load(argv[1]), patched = load(argv[2]);
    if (!stock || !patched) return 2;
    Image blank = {0};
    unsigned compared = 0, hidden = 0;
    /* 84 entries in imageDetailsList; switch cases 0..4 and default. */
    for (language = 0; language < 48; language++)
        for (unsigned mode = 0; mode <= 5; mode++)
            for (unsigned id = 0; id < 84; id++) {
                Image a = stock(id, mode), b = patched(id, mode);
                if (id == 78 && a.path[0]) hidden++;
                if (memcmp(&b, id == 78 ? &blank : &a, sizeof b)) {
                    fprintf(stderr, "unexpected image: language=%u mode=%u id=%u\n",
                            language, mode, id);
                    return 1;
                }
                compared++;
            }
    printf("camwarn: %u lookups compared, %u localized banners hidden\n", compared, hidden);
    return hidden != 47 * 6;
}
