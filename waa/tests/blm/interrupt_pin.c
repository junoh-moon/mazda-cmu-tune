/* Stop the real verifier inside its first full-file hash, with the lease held. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

ssize_t read(int fd, void *buf, size_t n)
{
    static ssize_t (*next)(int, void *, size_t);
    if (!next) next = dlsym(RTLD_NEXT, "read");
    ssize_t got = next(fd, buf, n);
    static int interrupted;
    struct stat64 s;
    if (!interrupted && got > 0 && !fstat64(fd, &s) && s.st_size == 1535286) {
        interrupted = 1;
        static const char row[] = "interrupted during BLM hash\n";
        write(2, row, sizeof row - 1);
        if (getenv("WAA_TEST_PIN_READ_ERROR")) {
            errno = EIO;
            return -1;
        }
        const char *resume = getenv("WAA_TEST_PIN_RESUME");
        if (resume) {
            int gate = open(resume, O_RDONLY);
            char token;
            if (gate < 0 || next(gate, &token, 1) != 1) _exit(2);
            close(gate);
            return got;
        }
        if (getenv("WAA_TEST_PIN_PAUSE"))
            for (;;) pause();  /* independent of the tracer's handling of guest stop signals */
        kill(getpid(), SIGKILL);
    }
    return got;
}
