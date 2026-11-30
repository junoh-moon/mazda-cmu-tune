#define _GNU_SOURCE
#include "receiver_pin.h"
#include "waa_abi.h"
#include <errno.h>
#include <sys/file.h>

/* A metadata match cannot by itself exclude a same-tick write. The kernel will
 * not grant a writer access while an ACTIVE READ lease is held on the inode. */
static int active_leases(const struct receiver_pin *p, const struct pin_mapping maps[2])
{
    FILE *f = fopen("/proc/locks", "r");
    int seen = 0;
    char line[256];
    if (!f) return 0;
    while (seen != 3 && fgets(line, sizeof line, f)) {
        int pid;
        struct pin_mapping m;
        if (sscanf(line, "%*u: LEASE ACTIVE READ %d %x:%x:%llu",
                   &pid, &m.major, &m.minor, &m.ino) != 4 || pid != p->pid) continue;
        for (int i = 0; i < 2; i++)
            if (maps[i].major == m.major && maps[i].minor == m.minor && maps[i].ino == m.ino)
                seen |= 1 << i;
    }
    fclose(f);
    return seen == 3;
}

static struct pin_check check_record(int fd, const struct receiver_pin *p, const uintptr_t addr[2],
                                     long long *ms)
{
    const char *paths[] = {WAA_BLM_PATH, WAA_IFACE_PATH};
    struct stat64 s;
    char boot[37];
    if (p->pid <= 0 || p->hash_ms < 0 ||
        memcmp(p->blm_hash, WAA_BLM_SHA256, sizeof p->blm_hash) ||
        memcmp(p->iface_hash, WAA_IFACE_SHA256, sizeof p->iface_hash))
        return (struct pin_check){.fallback = "invalid verifier record"};
    if (!pin_boot(boot) || memcmp(boot, p->boot, sizeof boot))
        return (struct pin_check){.fallback = "stale verifier record"};
    *ms = p->hash_ms;
    switch (p->verdict) {
    case PIN_VERIFIED: break;
    case PIN_BLM_LEASE: return (struct pin_check){.fallback = "blmjciaapa.so lease unavailable"};
    case PIN_IFACE_LEASE: return (struct pin_check){.fallback = "libaap_interface.so lease unavailable"};
    case PIN_BLM_DIGEST: return (struct pin_check){.mismatch = "blmjciaapa.so sha256 mismatch"};
    case PIN_IFACE_DIGEST: return (struct pin_check){.mismatch = "libaap_interface.so sha256 mismatch"};
    case PIN_MAPPING: return (struct pin_check){.fallback = "verifier mapping unavailable"};
    case PIN_FILE_UNAVAILABLE: return (struct pin_check){.fallback = "verifier file unavailable"};
    case PIN_FILE_CHANGED: return (struct pin_check){.mismatch = "verified file changed"};
    default: return (struct pin_check){.fallback = "invalid verifier record"};
    }
    struct pin_mapping maps[2];
    if (!pin_mappings(addr, maps)) return (struct pin_check){.fallback = "mapping unavailable"};
    for (int i = 0; i < 2; i++) {
        const struct pin_file *id = &p->files[i];
        if (lstat64(paths[i], &s)) return (struct pin_check){.fallback = "verified path unavailable"};
        if (!pin_same_file(id, &s)) return (struct pin_check){.mismatch = "verified file changed"};
        if (maps[i].major != id->mapping.major || maps[i].minor != id->mapping.minor ||
            maps[i].ino != id->mapping.ino)
            return (struct pin_check){.mismatch = "mapped inode changed"};
    }
    int leased = active_leases(p, maps);
    /* Test the lock on this exact publication last. The verifier must have lived
     * through the kernel lookup, even if a PID is subsequently reused. */
    if (flock(fd, LOCK_SH | LOCK_NB) == 0 || errno != EWOULDBLOCK)
        return (struct pin_check){.fallback = "invalid verifier record"};
    if (!leased) return (struct pin_check){.fallback = "verifier lease lost"};
    return (struct pin_check){0};
}

struct pin_check receiver_pin_check(uintptr_t blm, uintptr_t iface, long long *ms)
{
    struct stat64 s;
    if (lstat64(PIN_DIR, &s) || !pin_private(&s, S_IFDIR))
        return (struct pin_check){.fallback = "no verifier record"};
    int fd = open(PIN_READY, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return (struct pin_check){.fallback = "no verifier record"};
    struct receiver_pin p;
    const uintptr_t addr[] = {blm, iface};
    struct pin_check result = {.fallback = "invalid verifier record"};
    if (!fstat64(fd, &s) && pin_private(&s, S_IFREG) && s.st_size == sizeof p &&
        read(fd, &p, sizeof p) == sizeof p)
        result = check_record(fd, &p, addr, ms);
    close(fd);
    return result;
}
