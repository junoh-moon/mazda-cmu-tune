/* Included only by the matrix build. Signals target the process performing
 * the operation. The kernel endpoint is the same fixture as for shell. */
static const char *case_path(const char *file)
{
    static char pathbuf[4096];
    snprintf(pathbuf, sizeof(pathbuf), "%s/%s", getenv("CASE_DIR"), file);
    return pathbuf;
}
static void marker(const char *file, const char *text, int append)
{
    FILE *stream = fopen(case_path(file), append ? "a" : "w");
    if (!stream || fputs(text, stream) < 0 || fclose(stream))
        _exit(99);
}
static int logged(const char *event)
{
    char line[128];
    int found = 0;
    FILE *f = fopen(case_path("events"), "r");
    while (f && !found && fgets(line, sizeof(line), f))
        found = !strncmp(line, event, strlen(event)) && line[strlen(event)] == '\n';
    if (f)
        fclose(f);
    return found;
}
static int barrier(const char *point, const char *side)
{
    if (!getenv("CASE_DIR") || !strcmp(point, "insmod"))
        return 0;
    /* As the shell wrapper: a stock-image-hash fault holds the first step
     * after the module hashes until the firmware reader reached its point. */
    if (!strcmp(point, "record-write") && !strcmp(side, "before") &&
        !strncmp(getenv("FAULT_POINT"), "stock-image-hash/", 17))
        while (access(case_path("hit"), F_OK))
            usleep(30000);
    /* The clean control compares fw=: hold there until the reader has finished. */
    if (!strcmp(point, "record-write") && !strcmp(side, "before") && !*getenv("FAULT_POINT"))
        while (!logged("stock-image-hash/after"))
            usleep(30000);
    char event[100];
    snprintf(event, sizeof(event), "%s/%s\n", point, side);
    marker("events", event, 1);
    event[strlen(event) - 1] = 0;
    if (strcmp(event, getenv("FAULT_POINT")))
        return 0;
    char pid[32];
    snprintf(pid, sizeof(pid), "%ld\n", (long)getpid());
    marker("endpoint", pid, 0);
    marker("hit", "", 0);
    const char *mode = getenv("FAULT_MODE");
    if (!strcmp(mode, "full-tmp")) {
        marker("full", "", 0);
        marker("returned", "", 0);
        return 0;
    }
    if (!strcmp(mode, "fail")) {
        marker("returned", "", 0);
        return -1;
    }
    if (!strcmp(mode, "kill-helper"))
        raise(SIGKILL);
    if (!strcmp(mode, "kill-selector") || !strcmp(mode, "kill-child") ||
        !strcmp(mode, "failed-revocation")) {
        if (!strcmp(mode, "failed-revocation"))
            marker("no-revoke", "", 0);
        FILE *f = fopen(case_path(!strcmp(mode, "kill-child") ? "child" : "selector"), "r");
        int target;
        if (!f || fscanf(f, "%d", &target) != 1 || target <= 1)
            _exit(99);
        fclose(f);
        kill(target, SIGKILL);
    }
    while (access(case_path("release"), F_OK))
        usleep(30000);
    marker("returned", "", 0);
    return 0;
}
static int fixture_insert(const char *name)
{
    char text[4200];
    snprintf(text, sizeof(text), "insmod %s\n", name);
    if (getenv("CASE_DIR"))
        marker("operands", text, 1);
    pid_t p = fork();
    int status;
    if (!p) {
        execlp("insmod", "insmod", name, (char *)NULL);
        _exit(97);
    }
    if (p < 0 || waitpid(p, &status, 0) != p || !WIFEXITED(status))
        return -2;
    return WEXITSTATUS(status) ? -1 : 0;
}
/* The shell matrix leaves SIGKILL pending for a firmware reader held in
 * flash I/O and records its target. Do the same for the native reader. */
static void fixture_cancel(pid_t pid)
{
    const char *point = getenv("FAULT_POINT"), *mode = getenv("FAULT_MODE");
    if (getenv("CASE_DIR") && point && mode && !strncmp(point, "stock-image-hash/", 17) &&
        (!strcmp(mode, "stall") || !strcmp(mode, "release"))) {
        char text[32];
        snprintf(text, sizeof(text), "%ld\n", (long)pid);
        marker("firmware-kill", text, 0);
        return;
    }
    kill(pid, SIGKILL);
}
/* Observed operands: the file an fsync really reaches (its descriptor's
 * path), both names of a rename and the inserted module, in call order. */
__attribute__((unused)) static void operand(const char *text)
{
    if (getenv("CASE_DIR"))
        marker("operands", text, 1);
}
__attribute__((unused)) static int fixture_fsync(int fd)
{
    char link[64], target[4096] = "?", text[4200];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, target, sizeof(target) - 1);
    if (n >= 0)
        target[n] = 0;
    int rc = fsync(fd);
    snprintf(text, sizeof(text), "fsync %s\n", target);
    operand(text);
    return rc;
}
__attribute__((unused)) static int fixture_rename(const char *from, const char *to)
{
    char cwd[4096] = "?", text[12500];
    if (!getcwd(cwd, sizeof(cwd)))
        strcpy(cwd, "?");
    snprintf(text, sizeof(text), "rename %s%s%s %s%s%s\n", *from == '/' ? "" : cwd,
             *from == '/' ? "" : "/", from, *to == '/' ? "" : cwd, *to == '/' ? "" : "/", to);
    operand(text);
    return rename(from, to);
}
#define fsync(fd) fixture_fsync(fd)
#define rename(from, to) fixture_rename(from, to)
