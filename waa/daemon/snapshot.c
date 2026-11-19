#define _GNU_SOURCE
#include "daemon.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Fixed input budgets leave space for headings, decisions and an end marker.
   Read complete lines only, including when a tail begins inside a secret. */
enum { SHIM_TAIL = 16384, CHILD_TAIL = 4096, OEM_TAIL = 16384, KERNEL_TAIL = 8192,
       OEM_SCAN = 1024 * 1024, CHUNK = 16384, DECISIONS = 4096, SNAP_LIMIT = 65536 };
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

/* One correlation row for the OEM log (wall clock, never set on this car),
   the kernel ring (boot time) and our own rows (monotonic ms). */
int clock_row(char *out, size_t cap)
{
#ifndef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME 7
#endif
    static const clockid_t ids[] = {CLOCK_MONOTONIC, CLOCK_REALTIME, CLOCK_BOOTTIME};
    long long ms[3];
    for (unsigned i = 0; i < 3; i++) {
        struct timespec t;
        ms[i] = clock_gettime(ids[i], &t) ? -1 : (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
    }
    return snprintf(out, cap, "clock mono_ms=%lld realtime_ms=%lld boottime_ms=%lld", ms[0], ms[1],
                    ms[2]);
}

/* Phone and radio identifiers in OEM/kernel text: keep the shape, not the
   address (the daemon never records a phone MAC; adv1 C3). */
static void mask_macs(char *p)
{
    for (; *p; p++) {
        int ok = 1;
        for (int i = 0; i < 17 && ok; i++)
            ok = p[i] && (i % 3 == 2 ? p[i] == ':' || p[i] == '-' : !!strchr("0123456789abcdefABCDEF", p[i]));
        if (ok && (!p[17] || !strchr("0123456789abcdefABCDEF:", p[17]))) {
            memcpy(p, "xx:xx:xx:xx:xx:xx", 17);
            p += 16;
        }
    }
}

/* OEM running-log zones and kernel lines that explain an AP, RFCOMM or
   projection failure (adv1 opus-b F2). */
static int kernel_line(const char *s)
{
    static const char *const words[] = {"wl1271", "wl12xx", "wlcore", "cfg80211", "mac80211", "mmc",
                                        "Bluetooth", "rfcomm", "oom-killer", "Out of memory",
                                        "Killed process", "wlan0"};
    for (unsigned i = 0; i < sizeof words / sizeof *words; i++)
        if (strcasestr(s, words[i]))
            return 1;
    return 0;
}
static int oem_line(const char *s)
{
    static const char *const zones[] = {" hostapd", " udhcpd", " BLM_AAPA[", " AAPVIDEO",
                                        " MMUI_ANDROIDAUTO[", " BLM_TIME[", " BLM_NMS", " BLUEGO["};
    for (unsigned i = 0; i < sizeof zones / sizeof *zones; i++)
        if (strstr(s, zones[i]))
            return 1;
    if (strstr(s, " kernel[")) /* not the hub_events spam (~30 B/s on this car) */
        return kernel_line(s);
    return (strstr(s, " BDS[") || strstr(s, " BCA[")) &&
           (strcasestr(s, "AA Wireless") || strcasestr(s, "rfcomm") || strcasestr(s, "serial") ||
            strcasestr(s, "AndroidAuto"));
}

/* Filtered tail of external text: complete lines only, through sensitive()
   and MAC masking, the newest kept lines within budget. Fixed memory. */
static struct {
    char buf[2 * OEM_TAIL];
    size_t len, lines, redacted;
} acc;
static char chunk[CHUNK + 1];

static void acc_line(char *line, size_t budget, int (*keep)(const char *), const char *ssid,
                     const char *key)
{
    if (!keep(line))
        return;
    if (sensitive(line, ssid, key)) {
        acc.redacted++;
        return;
    }
    mask_macs(line);
    size_t n = strlen(line) + 1;
    if (n > budget)
        return;
    if (acc.len + n > sizeof acc.buf) {
        char *cut = memchr(acc.buf + (acc.len - budget), '\n', budget);
        size_t from = cut ? (size_t)(cut + 1 - acc.buf) : acc.len;
        memmove(acc.buf, acc.buf + from, acc.len - from);
        acc.len -= from;
    }
    memcpy(acc.buf + acc.len, line, n - 1);
    acc.buf[acc.len + n - 1] = '\n';
    acc.len += n;
    acc.lines++;
}

/* Split one chunk; returns the length of an unterminated remainder. */
static size_t acc_chunk(char *buf, size_t got, int skip_first, size_t budget,
                        int (*keep)(const char *), const char *ssid, const char *key)
{
    char *p = buf, *end = buf + got, *nl;
    for (; p < end && (nl = memchr(p, '\n', end - p)); p = nl + 1) {
        *nl = 0;
        if (!(skip_first && p == buf) && strlen(p) == (size_t)(nl - p))
            acc_line(p, budget, keep, ssid, key);
    }
    return (size_t)(end - p);
}

static size_t acc_out(char *out, size_t budget)
{
    size_t from = acc.len > budget ? acc.len - budget : 0;
    while (from && from < acc.len && acc.buf[from - 1] != '\n')
        from++;
    memcpy(out, acc.buf + from, acc.len - from);
    size_t n = acc.len - from;
    n += sprintf(out + n, "matched_lines=%zu redacted_lines=%zu\n", acc.lines, acc.redacted);
    acc.len = acc.lines = acc.redacted = 0;
    return n;
}

/* The whole live segment (syslog-ng rotates at 512 KiB), streamed. */
static size_t oem_tail(char *out, const char *ssid, const char *key)
{
    int fd = open(setting("WAA_OEM_LOG", "/var/log/running_log/log"),
                  O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        if (fd >= 0)
            close(fd);
        return sprintf(out, "unavailable\n");
    }
    off_t at = st.st_size > OEM_SCAN ? st.st_size - OEM_SCAN : 0;
    int skip = at != 0;
    size_t carry = 0;
    for (;;) {
        ssize_t got = pread(fd, chunk + carry, CHUNK - carry, at);
        if (got <= 0)
            break;
        at += got;
        size_t len = carry + (size_t)got;
        size_t rest = acc_chunk(chunk, len, skip, OEM_TAIL, oem_line, ssid, key);
        skip = rest == len && skip; /* a line longer than a chunk stays skipped */
        if (rest == CHUNK) {
            rest = 0; /* overlong line: drop it and resynchronise */
            skip = 1;
        } else if (rest != len)
            skip = 0;
        memmove(chunk, chunk + len - rest, rest);
        carry = rest;
    }
    close(fd);
    return acc_out(out, OEM_TAIL);
}

static size_t kernel_tail(char *out, const char *ssid, const char *key)
{
    const char *file = setting("WAA_KLOG_FILE", "");
    int got;
    if (*file) { /* test fixture only */
        int fd = open(file, O_RDONLY | O_CLOEXEC);
        got = fd < 0 ? -1 : (int)read(fd, chunk, CHUNK);
        if (fd >= 0)
            close(fd);
    } else /* SYSLOG_ACTION_READ_ALL: the newest bytes, not consumed */
        got = klogctl(3, chunk, CHUNK);
    if (got < 0)
        return sprintf(out, "unavailable errno=%d\n", errno);
    acc_chunk(chunk, (size_t)got, got == CHUNK, KERNEL_TAIL, kernel_line, ssid, key);
    return acc_out(out, KERNEL_TAIL);
}

int snapshot_save(const char *boot, const char *event, const char *ssid, const char *key)
{
    static char text[SNAP_LIMIT + 1], previous[SNAP_LIMIT + 1];
    if (sensitive(event, ssid, key))
        event = "redacted";
    size_t n = snprintf(text, sizeof text, "waa-snapshot-v1 boot=%s\nevent=%s\n", boot, event);
    /* The clock row changes every write; compare snapshots without it. */
    size_t clock_at = n;
    n += clock_row(text + n, 128);
    text[n++] = '\n';
    size_t clock_end = n;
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
    n += snprintf(text + n, sizeof text - n, "[oem]\n");
    if (*ssid && *key)
        n += oem_tail(text + n, ssid, key);
    n += snprintf(text + n, sizeof text - n, "[kernel]\n");
    if (*ssid && *key)
        n += kernel_tail(text + n, ssid, key);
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
    if (read_text("volatile.snap", previous, sizeof previous) >= 0) {
        char *mark = strstr(previous, "\nclock ");
        char *eol = mark ? strchr(mark + 1, '\n') : NULL;
        if (eol && (size_t)(mark + 1 - previous) == clock_at &&
            !memcmp(previous, text, clock_at) && !strcmp(eol + 1, text + clock_end))
            return 0;
    }
    return atomic_file("volatile.snap", text);
}
