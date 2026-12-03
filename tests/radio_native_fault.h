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
static int barrier(const char *point, const char *side)
{
    if (!getenv("CASE_DIR") || !strcmp(point, "insmod"))
        return 0;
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
