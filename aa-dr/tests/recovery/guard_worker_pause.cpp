// Only the worker-descriptor test sets the marker. Every other hang exercises pause normally.
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

extern "C" int __real_pause();
extern "C" int __wrap_pause() {
    const char *marker = std::getenv("GUARD_TEST_WORKER_READY");
    if (!marker) return __real_pause();

    // The test starts the guard as a new session leader. Only its own worker
    // can stop this isolated group after reaching the selected hang point.
    if (getsid(0) != getppid() || getpgrp() != getppid()) _exit(2);
    int fd = open(marker, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || close(fd) != 0 || kill(0, SIGSTOP) != 0) _exit(2);
    _exit(2);
}
