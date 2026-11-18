#define _GNU_SOURCE
#include "daemon.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Fixed input budgets leave space for headings, decisions and an end marker.
   Read complete lines only, including when a tail begins inside a secret. */
enum { SHIM_TAIL = 32768, CHILD_TAIL = 8192, DECISIONS = 4096, SNAP_LIMIT = 65536 };
static char decisions[DECISIONS];
static size_t used;

void remember_decision(const char *line, const char *message)
{
    static const char *const sample[] = {"resources ", "cpu ", "task ", "memory ", "irq ", "tcp ", "wlan "};
    for (unsigned i = 0; i < sizeof sample / sizeof *sample; i++)
        if (!strncmp(message, sample[i], strlen(sample[i])))
            return;
    size_t n = strlen(line);
    if (n >= sizeof decisions)
        return;
    while (used + n >= sizeof decisions) {
        size_t drop = strcspn(decisions, "\n") + 1;
        memmove(decisions, decisions + drop, used + 1 - drop);
        used -= drop;
    }
    memcpy(decisions + used, line, n + 1);
    used += n;
}

int snapshot_start(const char *boot)
{
    char want[80], header[80];
    int n = snprintf(want, sizeof want, "waa-snapshot-v1 boot=%s\n", boot);
    int fd = open("volatile.snap", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    ssize_t got = read(fd, header, n);
    close(fd);
    if (got < 0)
        return -1;
    if (got == n && !memcmp(header, want, n))
        return 0; /* Re-launch in the same Linux boot preserves the older boot. */
    if (rename("volatile.snap", "volatile.snap.1"))
        return -1;
    fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

static int sensitive(const char *s, const char *ssid, const char *key)
{
    return (*ssid && strstr(s, ssid)) || (*key && strcasestr(s, key)) ||
           strcasestr(s, "ssid=") || strcasestr(s, "passphrase") ||
           strcasestr(s, "password") || strcasestr(s, "psk=") ||
           strcasestr(s, "hexdump");
}

/* No globbing. The AP journal also contains hostapd.conf and private leases.
   Close the directory substitution race and reject pipes/devices/symlinks. */
static size_t tail(char *out, const char *directory, const char *leaf, size_t budget,
                   const char *ssid, const char *key, int child)
{
    int dir = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0)
        return 0;
    struct stat st;
    int fd = -1;
    if (!fstat(dir, &st) && st.st_uid == geteuid() && !(st.st_mode & 0077))
        fd = openat(dir, leaf, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    close(dir);
    if (fd < 0)
        return 0;
    static char buf[SHIM_TAIL + 1];
    ssize_t got = -1;
    off_t offset = 0;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_uid == geteuid()) {
        offset = st.st_size > (off_t)budget ? st.st_size - budget : 0;
        got = pread(fd, buf, budget, offset);
    }
    close(fd);
    if (got <= 0)
        return 0;
    size_t written = 0;
    unsigned unknown = 0;
    for (char *p = buf, *end = buf + got, *nl; p < end; p = nl + 1) {
        nl = memchr(p, '\n', end - p);
        if (!nl)
            break;
        *nl = 0;
        if ((offset && p == buf) || strlen(p) != (size_t)(nl - p) || sensitive(p, ssid, key))
            continue;
        /* Child stderr is free-form and can echo an old SSID, PSK or
           configuration line after reprovisioning. Preserve the ordered tail
           of recognizable events, never its arbitrary arguments. */
        if (child) {
            static const char *const events[] = {
                "AP-ENABLED", "AP-DISABLED", "AP-STA-CONNECTED", "AP-STA-DISCONNECTED",
                "WPA: pairwise key handshake completed", "authentication failed",
                "Could not configure driver mode", "Failed to initialize interface",
                "Failed to set beacon parameters", "interface state", "Configuration file:",
                "Sending OFFER", "Sending ACK", "Sending NAK", "sending OFFER", "sending ACK",
                "sending NAK", "no free IP addresses", "bind", "failed", "error", "started"
            };
            const char *label = NULL;
            for (unsigned i = 0; i < sizeof events / sizeof *events; i++)
                if (strcasestr(p, events[i])) {
                    label = events[i];
                    break;
                }
            if (!label) {
                unknown++;
                continue;
            }
            size_t bytes = strlen(label);
            memcpy(out + written, label, bytes);
            written += bytes;
            out[written++] = '\n';
            continue;
        }
        size_t bytes = nl - p;
        memcpy(out + written, p, bytes);
        written += bytes;
        out[written++] = '\n';
    }
    if (unknown)
        written += sprintf(out + written, "unclassified_lines=%u\n", unknown);
    return written;
}

int snapshot_save(const char *boot, const char *event, const char *ssid, const char *key)
{
    static char text[SNAP_LIMIT + 1], previous[SNAP_LIMIT + 1];
    if (sensitive(event, ssid, key))
        event = "redacted";
    size_t n = snprintf(text, sizeof text, "waa-snapshot-v1 boot=%s\nevent=%s\n", boot, event);
    const char *shim = setting("WAA_DIR", "/tmp/waa"), *ap = setting("WAA_AP_RUN", "/var/run/waa-ap");
    const struct { const char *dir, *file; size_t budget; } inputs[] = {
        {shim, "state", 2048}, {shim, "log", SHIM_TAIL},
        {ap, "hostapd.log", CHILD_TAIL}, {ap, "dhcp.log", CHILD_TAIL}
    };
    for (unsigned i = 0; i < sizeof inputs / sizeof *inputs; i++) {
        n += snprintf(text + n, sizeof text - n, "[%s]\n", inputs[i].file);
        /* If credentials could not be validated, raw external text cannot
           safely be screened. The local failure decision still survives. */
        if (*ssid && *key)
            n += tail(text + n, inputs[i].dir, inputs[i].file, inputs[i].budget, ssid, key, i >= 2);
    }
    n += snprintf(text + n, sizeof text - n, "[decisions]\n");
    for (const char *p = decisions, *nl; (nl = strchr(p, '\n')); p = nl + 1) {
        char line[384];
        size_t bytes = nl - p;
        if (bytes >= sizeof line)
            continue;
        memcpy(line, p, bytes);
        line[bytes] = 0;
        if (!sensitive(line, ssid, key)) {
            memcpy(text + n, p, bytes + 1);
            n += bytes + 1;
        }
    }
    strcpy(text + n, "[end]\n");
    if (read_text("volatile.snap", previous, sizeof previous) >= 0 && !strcmp(previous, text))
        return 0;
    return atomic_file("volatile.snap", text);
}
