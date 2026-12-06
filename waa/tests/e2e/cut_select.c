/* Stop the installed ARM guard between publishing its attempt and syncing
 * the guard directory (guard.cpp atomic_file). The driver cuts the power. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

int renameat(int oldfd, const char *oldname, int newfd, const char *newname)
{
    int (*rename_file)(int, const char *, int, const char *) = dlsym(RTLD_NEXT, "renameat");
    int rc = rename_file(oldfd, oldname, newfd, newname);
    if (rc == 0 && strcmp(newname, "persist-state") == 0) {
        int fd = open("/tmp/acc-cut", O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0)
            _exit(2);
        close(fd);
        for (;;)
            pause();
    }
    return rc;
}
