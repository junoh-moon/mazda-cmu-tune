/* Private, same-boot ABI between the ARM daemon verifier and the receiver shim. */
#ifndef WAA_RECEIVER_PIN_H
#define WAA_RECEIVER_PIN_H
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PIN_DIR "/tmp/waa-receiver-pin"
#define PIN_READY PIN_DIR "/ready"
#define PIN_BOOT "/proc/sys/kernel/random/boot_id"

struct pin_mapping { unsigned major, minor; unsigned long long ino; };
struct pin_file {
    unsigned long long dev, ino, size;
    long long mtime, ctime;
    long mtime_ns, ctime_ns;
    struct pin_mapping mapping;
};
enum pin_verdict { PIN_VERIFIED = 1, PIN_BLM_LEASE, PIN_IFACE_LEASE, PIN_BLM_DIGEST,
                   PIN_IFACE_DIGEST, PIN_MAPPING, PIN_FILE_CHANGED, PIN_FILE_UNAVAILABLE };
struct receiver_pin {
    char boot[37], blm_hash[65], iface_hash[65];
    int pid, verdict;
    long long hash_ms;
    struct pin_file files[2];
};

static inline int pin_private(const struct stat64 *s, mode_t type)
{
    return (s->st_mode & S_IFMT) == type && s->st_uid == geteuid() && !(s->st_mode & 077);
}

static inline int pin_boot(char boot[37])
{
    int fd = open(PIN_BOOT, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, boot, 37);
    close(fd);
    if (n != 37 || boot[36] != '\n') return 0;
    boot[36] = 0;
    return 1;
}

/* Use the actual VMA device. A stacked filesystem can expose a different st_dev on its path. */
static inline int pin_mappings(const uintptr_t addr[2], struct pin_mapping result[2])
{
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    int seen = 0;
    if (!f) return 0;
    while (seen != 3 && fgets(line, sizeof line, f)) {
        unsigned long lo, hi, offset;
        struct pin_mapping m;
        if (sscanf(line, "%lx-%lx %*4s %lx %x:%x %llu", &lo, &hi, &offset,
                   &m.major, &m.minor, &m.ino) != 6 || offset || !m.ino) continue;
        for (int i = 0; i < 2; i++)
            if (addr[i] == lo && hi > lo) { result[i] = m; seen |= 1 << i; }
    }
    fclose(f);
    return seen == 3;
}

static inline int pin_same_file(const struct pin_file *p, const struct stat64 *s)
{
    return S_ISREG(s->st_mode) && p->dev == s->st_dev && p->ino == s->st_ino &&
           p->size == (unsigned long long)s->st_size && p->mtime == s->st_mtim.tv_sec &&
           p->mtime_ns == s->st_mtim.tv_nsec && p->ctime == s->st_ctim.tv_sec &&
           p->ctime_ns == s->st_ctim.tv_nsec;
}
/* Both fields are NULL for a verified pair. Only a mismatch rules out self-verification. */
struct pin_check { const char *mismatch, *fallback; };
struct pin_check receiver_pin_check(uintptr_t blm, uintptr_t iface, long long *ms);
#endif
