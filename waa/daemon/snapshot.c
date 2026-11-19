#define _GNU_SOURCE
#include "daemon.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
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

/* A snapshot file from an earlier Linux boot moves to <name>.1 once. */
static int same_boot(const char *name, const char *boot)
{
    char want[80], header[80];
    int n = snprintf(want, sizeof want, "waa-snapshot-v1 boot=%s\n", boot);
    int fd = open(name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    ssize_t got = read(fd, header, n);
    close(fd);
    if (got < 0)
        return -1;
    return got == n && !memcmp(header, want, n) ? 1 : 2;
}

static int rotate(const char *name, const char *older, const char *boot)
{
    int same = same_boot(name, boot);
    if (same < 0)
        return -1;
    if (same != 2)
        return 0; /* absent, or a re-launch in the same Linux boot */
    if (rename(name, older))
        return -1;
    int fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

int snapshot_start(const char *boot)
{
    return rotate("volatile.snap", "volatile.snap.1", boot) ||
           rotate("volatile.first", "volatile.first.1", boot) ? -1 : 0;
}

/* The first failure of a boot keeps its own copy (adv2 E5): a charged end of
   an offered attempt or an incident (breaker, fences, AP or shim loss, stop
   error). Routine checkpoints, orderly ends, probes and pre-admission waits
   are not failures. Decided from the event names main.c already uses. */
static int failure_event(const char *event)
{
    static const char *const failures[] = {
        "tcp-timeout", "phone-silent", "phone-status", "wpp-error", "pty-drop", "activation-timeout",
        "ap-lost", "first-frame-timeout", "hmi-disconnect", "bca-owner-changed", "shim-identity-changed",
        "shim-state-unavailable", "invalid-ap", "missing-start", "ap-unavailable", "hold-overflow",
        "ap-retry-exhausted", "bds-restarted", "pin-failed", "drain-stalled", "fifo-loss", "stop-error",
        "low-memory", "start-timeout", "start-error"};
    for (unsigned i = 0; i < sizeof failures / sizeof *failures; i++)
        if (!strcmp(event, failures[i]))
            return 1;
    return 0;
}

static int sensitive(const char *s, const char *ssid, const char *key)
{
    return (*ssid && strcasestr(s, ssid)) || (*key && strcasestr(s, key)) ||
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

/* Identifiers in kept OEM/kernel text (adv2 opus-a N1): MAC addresses in any
   common spelling (1-2 hex digits per octet, ':', '-' or ' ' separators,
   optional 0x), runs of 12+ hex digits (bare MACs, link keys, key halves),
   base64-like runs of 16+ characters, and, from Bluetooth zones, digit runs
   of 7+ that can be phone numbers. Written to out (cap bytes). */
static int hex(char c)
{
    return c && strchr("0123456789abcdefABCDEF", c);
}
static int word(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
static size_t mac_at(const char *p)
{
    const char *q = p;
    char sep = 0;
    for (int g = 0; g < 6; g++) {
        if (g) {
            if (!sep && (*q == ':' || *q == '-' || *q == ' '))
                sep = *q;
            if (!sep || *q != sep)
                return 0;
            q++;
        }
        if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X') && hex(q[2]))
            q += 2;
        if (!hex(*q))
            return 0;
        q += hex(q[1]) ? 2 : 1;
    }
    return word(*q) ? 0 : (size_t)(q - p);
}
static void mask_line(const char *line, int phone, char *out, size_t cap)
{
    const char *in = line;
    char *end = out + cap - 1;
    while (*in && out < end) {
        if (in == line || !word(in[-1])) {
            size_t n = mac_at(in), h = 0, b = 0, d = 0, digits = 0, letters = 0;
            const char *tag = NULL;
            if (n)
                tag = "xx:xx:xx:xx:xx:xx";
            else {
                while (hex(in[h]))
                    h++;
                while (word(in[b]) || in[b] == '+' || in[b] == '/') {
                    digits += in[b] >= '0' && in[b] <= '9';
                    letters += !(in[b] >= '0' && in[b] <= '9') && word(in[b]);
                    b++;
                }
                while (in[b] == '=')
                    b++;
                size_t phone_digits = 0;
                if (phone) {
                    d = in[0] == '+';
                    while ((in[d] >= '0' && in[d] <= '9') || ((in[d] == '-' || in[d] == ' ') &&
                                                            in[d + 1] >= '0' && in[d + 1] <= '9' && phone_digits))
                        phone_digits += in[d++] != '-' && in[d - 1] != ' ';
                }
                if (h >= 12 && !word(in[h]))
                    n = h, tag = "<hex>";
                else if (b >= 16 && digits && letters)
                    n = b, tag = "<b64>";
                else if (phone_digits >= 7 && !word(in[d]))
                    n = d, tag = "<num>";
            }
            if (tag) {
                size_t t = strlen(tag) < (size_t)(end - out) ? strlen(tag) : (size_t)(end - out);
                memcpy(out, tag, t);
                out += t;
                in += n;
                continue;
            }
        }
        *out++ = *in++;
    }
    *out = 0;
}

/* Never kept from any zone: hands-free AT traffic (caller numbers and names),
   Wi-Fi scan results, device names, link keys, phonebook/message content. */
static int private_text(const char *s)
{
    static const char *const never[] = {"ATPRINT", "AT+", "+CLCC", "+CLIP", "+CNUM", "+CCWA", "+COPS",
                                        "+BINP", "scan", "ssid", "name:", "name=", "name :",
                                        "linkKey", "link key", "passkey", "pin code", "DeviceName",
                                        "Device Name"};
    for (unsigned i = 0; i < sizeof never / sizeof *never; i++)
        if (strcasestr(s, never[i]))
            return 1;
    return 0;
}

/* Bluetooth zones also carry phonebook and message content. */
static int bluetooth_private(const char *s)
{
    static const char *const never[] = {"vCard", "Phonebook", "Entry ID", "Contact", "Message", "PIM"};
    for (unsigned i = 0; i < sizeof never / sizeof *never; i++)
        if (strcasestr(s, never[i]))
            return 1;
    return 0;
}

/* Kernel ring lines (also used for the OEM "kernel" zone). */
static int kernel_line(const char *s)
{
    static const char *const words[] = {"wl1271", "wl12xx", "wlcore", "cfg80211", "mac80211", "mmc",
                                        "Bluetooth", "rfcomm", "oom-killer", "Out of memory",
                                        "Killed process", "wlan0"};
    for (unsigned i = 0; i < sizeof words / sizeof *words; i++)
        if (strcasestr(s, words[i]))
            return private_text(s) ? 0 : 1;
    return 0;
}

/* First number after "ervice" (BCA writes service NUMBERS: "Service Id :16",
   "Received Service ID : 1, Device ID: 1"). */
static int service_number(const char *s)
{
    const char *p = strcasestr(s, "ervice id");
    if (!p)
        return -1;
    p += 9;
    p += strspn(p, " :");
    return *p >= '0' && *p <= '9' ? atoi(p) : -1;
}

/* An allowlist by zone AND content (adv2 opus-a N1, fable-b N2). Returns 0 to
   drop, 1 to keep, 2 to keep with phone-number masking (Bluetooth zones). */
static int oem_line(const char *s)
{
    /* The zone is the second field: decide it before any content check
       (most of a segment is other zones; this keeps the scan cheap). */
    const char *zone = strchr(s, ' ');
    if (!zone || !strchr(" hukBASMb", zone[1]))
        return 0;
    const char *z = zone + 1;
#define AT(tag) (!strncmp(z, tag, sizeof tag - 1))
    if (!(AT("hostapd") || AT("udhcpd") || AT("kernel[") || AT("BLM_AAPA[") || AT("AAPVIDEO") ||
          AT("MMUI_ANDROIDAUTO[") || AT("BLM_TIME[") || AT("BLM_NMS") || AT("Std[") ||
          AT("BLUEGO[") || AT("BCA[") || AT("BDS[")))
        return 0;
    if (private_text(s))
        return 0;
    if (AT("hostapd") || AT("udhcpd") || AT("BLM_AAPA[") || AT("AAPVIDEO") ||
        AT("MMUI_ANDROIDAUTO[") || AT("BLM_TIME["))
        return 1;
    if (AT("kernel[")) /* not the hub_events spam (~30 B/s on this car) */
        return kernel_line(s);
    if (AT("BLM_NMS")) /* radio ownership and mode only */
        return strcasestr(s, "mode") || strstr(s, "wlan0");
    /* The receiver aap_service logs under "Std" (a tag several processes
       share, flush-time stamps): only its session, control and transport
       modules identify it. */
    if (AT("Std[")) {
        static const char *const modules[] = {"::AAP_SESSION::", "::AAP_SESS_WORK::", "::SESSION_CB::",
                                              "::CC_IFACE::", "::CC_CTRL::", "::TRANS_", "::SSL",
                                              "::TLS", "::AAP_AUTH"};
        for (unsigned i = 0; i < sizeof modules / sizeof *modules; i++)
            if (strstr(s, modules[i]))
                return 1;
        return 0;
    }
    if ((AT("BLUEGO[") || AT("BCA[") || AT("BDS[")) && bluetooth_private(s))
        return 0;
    if (AT("BLUEGO[")) {
        static const char *const words[] = {"rfcomm", "serial", "BGSPP", "SPP_", "ServiceConnect",
                                            "Accepting channel", "Security", "Authenticat"};
        for (unsigned i = 0; i < sizeof words / sizeof *words; i++)
            if (strcasestr(s, words[i]))
                return 2;
        return 0;
    }
    if (AT("BCA[")) {
        int service = service_number(s);
        if ((service == 1 || service == 16) &&
            (strstr(s, "ConnectionStatus") || strstr(s, "updateConnectionStatus")))
            return 2;
        if (strstr(s, "BCA_DispDbg") && (strstr(s, ") Handsfree ") || strstr(s, ") AA Wireless ")))
            return 2;
        if (strcasestr(s, "PairingResult") || strcasestr(s, "pairing result") ||
            strcasestr(s, "AuthResult") || strcasestr(s, "AA Wireless"))
            return 2;
        return 0;
    }
    if (AT("BDS[")) {
        static const char *const words[] = {"Service Connected", "Service connected", "Connected the service",
                                            "Service Disconnected", "Service disconnected", "SIGOUT_CONNECT",
                                            "SIGOUT_DISCONNECT", "SIGOUT_SERIAL", "AA Wireless", "rfcomm",
                                            "Serial", "Authenticat", "Security", "Pairing"};
        for (unsigned i = 0; i < sizeof words / sizeof *words; i++)
            if (strstr(s, words[i]))
                return 2;
        return 0;
    }
    return 0;
#undef AT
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
    int kept = keep(line);
    if (!kept)
        return;
    if (sensitive(line, ssid, key)) {
        acc.redacted++;
        return;
    }
    static char masked[CHUNK + 64];
    mask_line(line, kept == 2, masked, sizeof masked);
    line = masked;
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
    /* The shim rotates log to log.1 (2 x 128 KiB). One SHIM_TAIL budget for
       both, newest first: log.1 only gets what log leaves, printed oldest first. */
    char path[PATH_MAX];
    struct stat current;
    snprintf(path, sizeof path, "%s/log", shim);
    size_t newest = stat(path, &current) ? 0 : current.st_size > SHIM_TAIL ? SHIM_TAIL : (size_t)current.st_size;
    const struct { const char *dir, *file; size_t budget; } inputs[] = {
        {shim, "state", 2048}, {shim, "log.1", SHIM_TAIL - newest}, {shim, "log", SHIM_TAIL},
        {ap, "hostapd.log", CHILD_TAIL}, {ap, "dhcp.log", CHILD_TAIL}
    };
    for (unsigned i = 0; i < sizeof inputs / sizeof *inputs; i++) {
        n += snprintf(text + n, sizeof text - n, "[%s]\n", inputs[i].file);
        /* If credentials could not be validated, raw external text cannot
           safely be screened. The local failure decision still survives. */
        if (*ssid && *key && inputs[i].budget)
            n += tail(text + n, inputs[i].dir, inputs[i].file, inputs[i].budget, ssid, key, i >= 3);
    }
    /* Decisions and end marker first, kept aside: the comparison below
       must not need the OEM scan (adv2 E8). */
    static char rest[DECISIONS + 64];
    size_t r = snprintf(rest, sizeof rest, "[decisions]\n");
    for (const char *p = decisions, *nl; (nl = strchr(p, '\n')); p = nl + 1) {
        char line[384];
        size_t bytes = nl - p;
        if (bytes >= sizeof line)
            continue;
        memcpy(line, p, bytes);
        line[bytes] = 0;
        if (!sensitive(line, ssid, key) && r + bytes + 1 < sizeof rest - 8) {
            memcpy(rest + r, p, bytes + 1);
            r += bytes + 1;
        }
    }
    strcpy(rest + r, "[end]\n");
    int first = failure_event(event) && same_boot("volatile.first", boot) != 1;
    /* The OEM and kernel tails always differ: a snapshot whose own content
       (event, shim and child tails, decisions) is unchanged is not rewritten,
       and is suppressed before the OEM scan runs. */
    if (!first && read_text("volatile.snap", previous, sizeof previous) >= 0) {
        char *mark = strstr(previous, "\nclock ");
        char *eol = mark ? strchr(mark + 1, '\n') : NULL;
        char *oem = eol ? strstr(eol, "\n[oem]\n") : NULL;
        char *dec = oem ? strstr(oem, "\n[decisions]\n") : NULL;
        if (dec && (size_t)(mark + 1 - previous) == clock_at && !memcmp(previous, text, clock_at) &&
            (size_t)(oem + 1 - (eol + 1)) == n - clock_end &&
            !memcmp(eol + 1, text + clock_end, n - clock_end) && !strcmp(dec + 1, rest))
            return 0;
    }
    n += snprintf(text + n, sizeof text - n, "[oem]\n");
    if (*ssid && *key)
        n += oem_tail(text + n, ssid, key);
    n += snprintf(text + n, sizeof text - n, "[kernel]\n");
    if (*ssid && *key)
        n += kernel_tail(text + n, ssid, key);
    if (n + r + 8 > sizeof text) /* not reached with the fixed budgets */
        return -1;
    strcpy(text + n, rest);
    if (first && atomic_file("volatile.first", text))
        return -1;
    return atomic_file("volatile.snap", text);
}
