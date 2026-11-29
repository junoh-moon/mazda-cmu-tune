#define _GNU_SOURCE
#include "receiver_pin.h"
#include "../shim/receiver_pin.h"
#include "../shim/sha256.h"
#include "../shim/waa_abi.h"
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static enum pin_verdict verify_files(struct receiver_pin *pin)
{
    const char *paths[] = {WAA_BLM_PATH, WAA_IFACE_PATH};
    const char *want[] = {WAA_BLM_SHA256, WAA_IFACE_SHA256};
    uintptr_t addr[2];
    struct pin_mapping map[2];
    struct stat64 s;
    for (int i = 0; i < 2; i++) {
        char hash[65];
        int fd = open(paths[i], O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0 || fstat64(fd, &s) || !S_ISREG(s.st_mode) || s.st_size < 4 ||
            fcntl(fd, F_SETOWN, pin->pid) || fcntl(fd, F_SETLEASE, F_RDLCK))
            return i ? PIN_IFACE_LEASE : PIN_BLM_LEASE;
        pin->files[i] = (struct pin_file){
            .dev = s.st_dev, .ino = s.st_ino, .size = s.st_size,
            .mtime = s.st_mtim.tv_sec, .mtime_ns = s.st_mtim.tv_nsec,
            .ctime = s.st_ctim.tv_sec, .ctime_ns = s.st_ctim.tv_nsec
        };
        void *p = mmap(NULL, 1, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) return PIN_MAPPING;
        addr[i] = (uintptr_t)p;
        if (!waa_sha256_fd(fd, hash)) return PIN_FILE_UNAVAILABLE;
        if (strcmp(hash, want[i]))
            return i ? PIN_IFACE_DIGEST : PIN_BLM_DIGEST;
    }
    if (!pin_mappings(addr, map)) return PIN_MAPPING;
    for (int i = 0; i < 2; i++) {
        munmap((void *)addr[i], 1);
        if (lstat64(paths[i], &s)) return PIN_FILE_UNAVAILABLE;
        if (!pin_same_file(&pin->files[i], &s)) return PIN_FILE_CHANGED;
        pin->files[i].mapping = map[i];
    }
    return PIN_VERIFIED;
}

/* Write intent sends this dedicated process SIGIO. Its default termination releases the
 * read leases without waiting for the coordinator. The shim checks their kernel state. */
int receiver_pin_verify(void)
{
    struct receiver_pin pin;
    struct stat64 s;
    memset(&pin, 0, sizeof pin);
    (void)prctl(PR_SET_NAME, "waa-pin"); /* resource samples distinguish the AP guard */
    cpu_set_t core;
    CPU_ZERO(&core);
    CPU_SET(1, &core);
    (void)sched_setaffinity(0, sizeof core, &core);
    sigset_t io;
    sigemptyset(&io);
    sigaddset(&io, SIGIO);
    if (signal(SIGIO, SIG_DFL) == SIG_ERR || sigprocmask(SIG_UNBLOCK, &io, NULL) ||
        !pin_boot(pin.boot)) return 1;
    pin.pid = getpid();
    long long start = now_ms();
    pin.verdict = verify_files(&pin);
    pin.hash_ms = now_ms() - start;
    strcpy(pin.blm_hash, WAA_BLM_SHA256);
    strcpy(pin.iface_hash, WAA_IFACE_SHA256);
    if ((mkdir(PIN_DIR, 0700) && errno != EEXIST) || lstat64(PIN_DIR, &s) ||
        !pin_private(&s, S_IFDIR)) return 1;
    char tmp[] = PIN_DIR "/.pin-XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return 1;
    /* Holding the record's own lock also ties it to this invocation on PID reuse. */
    if (flock(fd, LOCK_EX | LOCK_NB) || write(fd, &pin, sizeof pin) != sizeof pin ||
        rename(tmp, PIN_READY)) { unlink(tmp); return 1; }
    if (pin.verdict != PIN_VERIFIED) return 1;
    for (;;) pause();
}

/* The coordinator watches the read end in its existing poll set. The verifier
 * keeps the write end through exec. Its exit wakes the coordinator exactly once. */
static pid_t verifier;
static int exit_fd = -1;

int receiver_pin_start(void)
{
    int pipefd[2];
    if (access(WAA_BLM_PATH, R_OK) || pipe2(pipefd, O_CLOEXEC)) return -1;
    pid_t parent = getpid();
    verifier = fork();
    if (!verifier) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent ||
            fcntl(pipefd[1], F_SETFD, 0)) _exit(1);
        execl("/proc/self/exe", "waa-daemon", "--receiver-pin", (char *)NULL);
        _exit(1);
    }
    close(pipefd[1]);
    if (verifier < 0) { close(pipefd[0]); return -1; }
    exit_fd = pipefd[0];
    return exit_fd;
}

void receiver_pin_stop(void)
{
    if (verifier <= 0) return;
    kill(verifier, SIGKILL);
    while (waitpid(verifier, NULL, 0) < 0 && errno == EINTR) {}
    close(exit_fd);
    verifier = 0;
}
