#define _GNU_SOURCE
#include "daemon.h"
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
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

/* The first failure of a boot keeps its own copy (adv2 E5). The caller
   decides (adv3 D1): a charged end of an offered attempt or an unrecoverable
   incident, never a name ("disconnected" is also the normal end after
   activation). Recoverable pre-offer incidents (ap-unavailable, hold
   overflow) do not take the slot: it is reserved, never superseded. */
static int decisive;
void snapshot_first_next(void)
{
    decisive = 1;
}

static int sensitive(const char *s, const char *ssid, const char *key)
{
    return (*ssid && strcasestr(s, ssid)) || (*key && strcasestr(s, key)) ||
           strcasestr(s, "ssid=") || strcasestr(s, "passphrase") ||
           strcasestr(s, "password") || strcasestr(s, "psk=") ||
           strcasestr(s, "hexdump");
}

/* The first entry of a fixed word list that find() locates in s, or NULL. */
static const char *first_of(const char *s, const char *const *list, size_t n,
                            char *(*find)(const char *, const char *))
{
    for (size_t i = 0; i < n; i++)
        if (find(s, list[i]))
            return list[i];
    return NULL;
}
#define FIRST(s, list, find) first_of(s, list, sizeof list / sizeof *list, find)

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
            const char *label = FIRST(p, events, strcasestr);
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
/* Separators ':' (1-2 hex digits per octet: bluego prints "8c:1:3a:..."),
   '-' or ' ' (exactly 2 digits, or a 0x prefix). Not the BLM_TIME clock row
   "hh:mm:ss 0 0 0 0 0" (adv3 opus-a J1). */
static size_t mac_at(const char *p)
{
    const char *q = p;
    char sep = 0;
    int prefixed = 0;
    for (int g = 0; g < 6; g++) {
        if (g) {
            if (!sep && (*q == ':' || *q == '-' || *q == ' '))
                sep = *q;
            if (!sep || *q != sep)
                return 0;
            q++;
        }
        if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X') && hex(q[2])) {
            q += 2;
            prefixed = 1;
        }
        if (!hex(*q))
            return 0;
        if (!hex(q[1]) && sep != ':' && !prefixed && (g || (q[1] != ':')))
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
                size_t h0 = in[0] == '0' && (in[1] == 'x' || in[1] == 'X') ? 2 : 0;
                for (h = h0; hex(in[h]);)
                    h++;
                if (h - h0 < 12)
                    h = h0 ? 0 : h;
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
                const char *id = NULL;
                static const char *const ids[] = {"serialId=", "Serial=", "Serial: "};
                for (unsigned i = 0; i < sizeof ids / sizeof *ids && !id; i++) {
                    size_t k = strlen(ids[i]);
                    if ((size_t)(in - line) >= k && !strncmp(in - k, ids[i], k) && word(*in))
                        id = ids[i];
                }
                size_t sn = 0;
                while (id && (word(in[sn]) || in[sn] == '-' || in[sn] == '_'))
                    sn++;
                /* The BLM's saved-device lists carry every device serial
                   (adv4 fable-b N2): the whole value goes. */
                static const char *const lists[] = {"settingsBuf=", "setStr="};
                for (unsigned i = 0; i < sizeof lists / sizeof *lists && !id; i++) {
                    size_t k = strlen(lists[i]);
                    if ((size_t)(in - line) >= k && !strncmp(in - k, lists[i], k) && *in && *in != ' ') {
                        id = lists[i];
                        sn = strcspn(in, " \t");
                    }
                }
                if (id)
                    n = sn, tag = "<serial>";
                else if (h >= 12 && !word(in[h]))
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
                                        "linkKey", "passkey", "pin code", "DeviceName", "Device Name",
                                        "EntryLogInfo", "devmgrID", "Mark prev linkkey",
                                        "PIN: " /* bds deviceCommandAuthenticate, pairing (adv6 fable-a) */};
    return FIRST(s, never, strcasestr) != NULL;
}

/* Bluetooth zones also carry phonebook and message content. */
static int bluetooth_private(const char *s)
{
    static const char *const never[] = {"vCard", "Phonebook", "Entry ID", "Contact", "Message", "PIM"};
    return FIRST(s, never, strcasestr) != NULL;
}

/* Kernel ring lines (also used for the OEM "kernel" zone). */
static int kernel_line(const char *s)
{
    static const char *const words[] = {"wl1271", "wl12xx", "wlcore", "cfg80211", "mac80211", "mmc",
                                        "Bluetooth", "rfcomm", "oom-killer", "Out of memory",
                                        "Killed process", "wlan0"};
    /* The stock wl12xx beacon errors say "SSID" but carry none ("No SSID in
       beacon", "missing hidden SSID", "got a null SSID"); a real SSID is the
       credential check's (sensitive()). So no blanket ssid/scan drop here
       (adv3 D2); names and keys still are. */
    static const char *const never[] = {"name:", "name=", "linkKey", "passkey", "EntryLogInfo", "devmgrID",
                                        "DeviceName"};
    return !FIRST(s, never, strcasestr) && FIRST(s, words, strcasestr);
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

/* BCA writes few lines worth keeping: the Handsfree and wireless AA
   connection status, its own display debug rows for them, pairing, and its
   side of the receiver's Bluetooth start: the AAPA handler's callbacks
   (StartBtConnection, session status) and their state-machine postings
   (adv5 opus-b E-c1; a function name and an event code, about 6 a session). */
static int bca_line(const char *s)
{
    if (strstr(s, "(bca_aapa_handler.c:") || strstr(s, ")-(BCA_AAPA_"))
        return 1;
    int service = service_number(s);
    if ((service == 1 || service == 16) &&
        (strstr(s, "ConnectionStatus") || strstr(s, "updateConnectionStatus")))
        return 1;
    if (strstr(s, "BCA_DispDbg") && (strstr(s, ") Handsfree ") || strstr(s, ") AA Wireless ")))
        return 1;
    /* No "AuthResult" or "pairing result": no BCA log call prints them
       (adv6 fable-a). */
    return strcasestr(s, "PairingResult") || strcasestr(s, "AA Wireless") ||
           strstr(s, "AndroidAuto pairing") || strstr(s, "BT pairing request");
}

/* Clock correlation needs only the newest event rows (75-85 per boot). */
static const char *const clock_rows[] = {"blm_time_event"};
/* Vehicle-state and touch rows (BCM callbacks, gear, drive level, touch
   input) are about a third of the kept bytes and explain no wireless
   failure (adv4 opus-a E3). */
static const char *const aapa_noise[] = {"(VehicleDataManagerDbusVbsBcm.cpp:", "(VehicleDataManagerSendGearInfo.cpp:",
                                         "(VehicleDataManagerSendDriveLevel.cpp:", " SendTouchInput) "};
/* The radio's owners on this car (adv4 fable-b): the stock network service
   logs as NMS, the BLM network manager as Generic from its blm_nms_* sources. */
static const char *const blm_nms[] = {" (blm_nms"};
/* The receiver aap_service logs under "Std" (a tag several processes share,
   flush-time stamps): only its session, control and transport modules
   identify it. Its wireless projection endpoint (WIFI: constructor,
   registration, credential request; the line with the credentials says
   "SSID", which private_text() drops) and its socket errors (adv5 fable-a 3;
   its per-call send/receive lines are level 4 and never print here). */
static const char *const aap_modules[] = {"::AAP_SESSION::", "::AAP_SESS_WORK::", "::SESSION_CB::",
                                          "::CC_IFACE::", "::CC_CTRL::", "::TRANS_", "::VIDEOSINK",
                                          "::WIFI::", "ERR::OSAL_SOCKET::"};
/* Only words a line printed at the car's level can carry (adv5 fable-a 1):
   logLevel="info" is level 5, so the stack prints classes 0x02-0x10. Its
   LEVEL3 refusal and re-authentication lines (class 0x20/0x40, the old
   security phrases, "pairing mode" etc.) never print on this car: such a
   refusal shows as Handsfree connected with no service-16 row, and a bond
   removal as the BDS "Link Key Deleted on Authentication Lost" line.
   "rfcomm" and "Security" matched only the hands-free AT parser and A2DP
   stream security; the serial-port lines carry "(bgspp.c:", kept by BGSPP. */
static const char *const bluego_words[] = {"serial", "BGSPP", "SPP_", "ServiceConnect", "Authenticat"};
static const char *const bds_words[] = {"Service Connected", "Connected the service", "Service Disconnected",
                                        "SIGOUT_CONNECT", "SIGOUT_DISCONNECT", "AA Wireless",
                                        "Serial", "Authenticat", "Pairing", "hciError",
                                        "Disconnected with status"};

struct words {
    const char *const *list;
    size_t n;
    char *(*find)(const char *, const char *);
};
#define WORDS(list, find) {list, sizeof list / sizeof *list, find}
/* Every zone goes through private_text() unless it opts out (adv5 codex-b
   table note): only the kernel row does, with its own name screen. */
enum { UNSCREENED = 1, BLUETOOTH = 2 };

/* An allowlist by zone AND content (adv2 opus-a N1, fable-b N2). The zone is
   the second field; a line of no listed zone is dropped. In its zone a line
   goes through, in this order:
     1. drop: one of the zone's drop words              -> dropped
     2. private_text() (unless UNSCREENED: kernel only)  -> dropped
     3. bluetooth_private() (BLUETOOTH zones)           -> dropped
     4. the zone's own rule, or else its keep words     -> kept if one matches
        (a zone with neither is kept whole)
   Kept lines return the zone's class: 1 as is, 2 with phone-number masking
   too (adv3 opus-a J1, fable-b N2), 3 a clock row (the newest two only).
   Zone tags never prefix one another, so the table order does not matter. */
static const struct zone {
    const char *tag;
    int kept, screens;
    struct words drop, keep;
    int (*rule)(const char *);
} zones[] = {
    /* not the hub_events spam (~30 B/s on this car); its own name screen */
    {"kernel[", 1, UNSCREENED, {0}, {0}, kernel_line},
    {"hostapd", 1, 0, {0}, {0}, NULL},
    {"udhcpd", 1, 0, {0}, {0}, NULL},
    {"AAPVIDEO", 1, 0, {0}, {0}, NULL},
    {"BLM_TIME[", 3, 0, {0}, WORDS(clock_rows, strstr), NULL},
    {"BLM_AAPA[", 2, 0, WORDS(aapa_noise, strstr), {0}, NULL},
    {"MMUI_ANDROIDAUTO[", 2, 0, {0}, {0}, NULL},
    {"NMS[", 2, 0, {0}, {0}, NULL},
    {"Generic[", 2, 0, {0}, WORDS(blm_nms, strstr), NULL},
    {"Std[", 2, 0, {0}, WORDS(aap_modules, strstr), NULL},
    {"BLUEGO[", 2, BLUETOOTH, {0}, WORDS(bluego_words, strcasestr), NULL},
    {"BCA[", 2, BLUETOOTH, {0}, {0}, bca_line},
    {"BDS[", 2, BLUETOOTH, {0}, WORDS(bds_words, strcasestr), NULL},
};

static int has(const char *s, const struct words *w)
{
    return w->n && first_of(s, w->list, w->n, w->find);
}

/* Returns 0 to drop, else the zone's class (see the table). */
static int oem_line(const char *s)
{
    /* Decide the zone before any content check (most of a segment is other
       zones; this keeps the scan cheap). The set holds every tag's first letter. */
    const char *zone = strchr(s, ' ');
    if (!zone || !strchr("hukBASMNG", zone[1]))
        return 0;
    for (const struct zone *z = zones; z < zones + sizeof zones / sizeof *zones; z++) {
        if (strncmp(zone + 1, z->tag, strlen(z->tag)))
            continue;
        if (has(s, &z->drop) || (!(z->screens & UNSCREENED) && private_text(s)))
            return 0;
        if ((z->screens & BLUETOOTH) && bluetooth_private(s))
            return 0;
        if (z->rule ? !z->rule(s) : z->keep.n && !has(s, &z->keep))
            return 0;
        return z->kept;
    }
    return 0;
}

/* The i-th keep word of the zone table and its zone, NULL past the last
   (the real-corpus test checks each one against the owner's logs, adv5 E6). */
const char *oem_keep_word(unsigned i, const char **zone, int *nocase)
{
    for (const struct zone *z = zones; z < zones + sizeof zones / sizeof *zones; i -= z->keep.n, z++)
        if (i < z->keep.n) {
            *zone = z->tag;
            *nocase = z->keep.find == strcasestr;
            return z->keep.list[i];
        }
    return NULL;
}

/* One OEM line through the snapshot's verdict and masks (the real-corpus
   test, adv4 E4): 0 when dropped, else the masked line in out. */
int oem_filter(const char *line, char *out, size_t cap)
{
    int kept = oem_line(line);
    if (kept)
        mask_line(line, kept == 2, out, cap);
    return kept;
}

/* Filtered tail of external text: complete lines only, through sensitive()
   and MAC masking, the newest kept lines within budget. Fixed memory. */
static struct {
    char buf[2 * OEM_TAIL];
    size_t len, lines, redacted, clocks;
    char clock[2][512];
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
    if (kept == 3) { /* keep the newest two clock rows only, printed last */
        if (strlen(line) < sizeof acc.clock[0]) {
            strcpy(acc.clock[acc.clocks % 2], line);
            acc.clocks++;
        }
        return;
    }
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
    for (size_t i = acc.clocks > 2 ? acc.clocks - 2 : 0; i < acc.clocks; i++)
        n += sprintf(out + n, "%s\n", acc.clock[i % 2]);
    n += sprintf(out + n, "matched_lines=%zu redacted_lines=%zu clock_rows=%zu\n", acc.lines, acc.redacted,
                 acc.clocks);
    acc.len = acc.lines = acc.redacted = acc.clocks = 0;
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

/* At the first failure of a boot, keep the newest archived OEM segments as
   they are (adv3 fable-b T1): early in a boot the live segment rotates every
   16-60 s, so the attempt's start is already in log_NNNN.tar.gz files the
   OEM ring drops after ~8-10 minutes. Raw copies on tmpfs (they hold the
   stock bds device-entry lines), never parsed here; the private export
   takes them like the raw live segment. Owner bundles: 25-86 KiB each
   (median 42 KiB); at most KEEP_SEGMENTS of at most KEEP_BYTES each. */
enum { KEEP_SEGMENTS = 3, KEEP_BYTES = 128 * 1024 };
/* One receipt row (adv4 codex-b 3, opus-a E2): names kept with bytes, names
   skipped with the reason, never content. The newest KEEP_SEGMENTS by
   modification time are the candidates; an oversize one is skipped and
   recorded, never backfilled by an older segment. A segment whose size or
   time changes during the copy (the logger may still be writing it) is
   dropped. Called at the first failure, by the AP guard when the daemon is
   gone, and once when no dial came (why=). */
void keep_oem_archives(const char *why)
{
    char dir[PATH_MAX], path[PATH_MAX], dest[PATH_MAX];
    snprintf(dir, sizeof dir, "%s", setting("WAA_OEM_LOG", "/var/log/running_log/log"));
    char *slash = strrchr(dir, '/');
    if (!slash)
        return;
    *slash = 0;
    const char *keep = setting("WAA_OEM_KEEP", "/tmp/waa-oem");
    struct { char name[64]; time_t when; } best[KEEP_SEGMENTS];
    unsigned have = 0, seen = 0;
    DIR *d = opendir(dir);
    if (!d) {
        note_receipt("oem_archives why=%s kept=none skipped=none candidates=0 kept_bytes=0 dir=unreadable", why);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t len = strlen(e->d_name);
        struct stat st;
        if (strncmp(e->d_name, "log_", 4) || len < 11 || len >= sizeof best[0].name ||
            strcmp(e->d_name + len - 7, ".tar.gz"))
            continue;
        if (snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= (int)sizeof path || lstat(path, &st) ||
            !S_ISREG(st.st_mode))
            continue;
        seen++;
        unsigned at = have < KEEP_SEGMENTS ? have++ : KEEP_SEGMENTS;
        if (at == KEEP_SEGMENTS) { /* replace the oldest kept one if this is newer */
            unsigned oldest = 0;
            for (unsigned i = 1; i < KEEP_SEGMENTS; i++)
                if (best[i].when < best[oldest].when)
                    oldest = i;
            if (st.st_mtime <= best[oldest].when)
                continue;
            at = oldest;
        }
        strcpy(best[at].name, e->d_name);
        best[at].when = st.st_mtime;
    }
    closedir(d);
    char kept[3 * 96] = "", skipped[3 * 96] = "";
    size_t kn = 0, sk = 0;
    unsigned long long bytes = 0;
    struct stat st;
    int ready = have && !((mkdir(keep, 0700) && errno != EEXIST) || lstat(keep, &st) || !S_ISDIR(st.st_mode) ||
                          st.st_uid != geteuid() || (st.st_mode & 0077));
    for (unsigned i = 0; i < have; i++) {
        const char *reason = NULL;
        struct stat before, after, copy;
        char part[PATH_MAX];
        if (!ready)
            reason = "keep-dir";
        else if (snprintf(path, sizeof path, "%s/%s", dir, best[i].name) >= (int)sizeof path ||
                 snprintf(dest, sizeof dest, "%s/%s", keep, best[i].name) >= (int)sizeof dest ||
                 snprintf(part, sizeof part, "%s/.%s.part", keep, best[i].name) >= (int)sizeof part)
            reason = "name";
        /* Only complete copies ever carry a final name (adv5 codex-b 2). */
        else if (!lstat(dest, &copy))
            reason = S_ISREG(copy.st_mode) ? "kept-earlier" : "name";
        int in = reason ? -1 : open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (!reason && (in < 0 || fstat(in, &before)))
            reason = "open";
        else if (!reason && before.st_size > KEEP_BYTES)
            reason = "size";
        /* Copied under a dot name, which the exporter's glob does not select:
           a copy killed half-way is never taken; the next keep overwrites it. */
        int out = reason ? -1 : open(part, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (!reason && out < 0)
            reason = "write";
        ssize_t n = 0;
        while (out >= 0 && (n = read(in, chunk, CHUNK)) > 0 && write(out, chunk, (size_t)n) == n) {}
        if (out >= 0) {
            if (n)
                reason = "write";
            else if (stat(path, &after) || after.st_size != before.st_size || after.st_mtime != before.st_mtime)
                reason = "changed";
            else if (fstat(out, &copy) || copy.st_size != before.st_size)
                reason = "write";
        }
        if (in >= 0)
            close(in);
        if (out >= 0) {
            if (close(out) && !reason)
                reason = "write";
            if (!reason && rename(part, dest))
                reason = "write";
            if (reason)
                unlink(part); /* a partial or moving copy is not evidence */
        }
        char size[24];
        if (!reason) {
            bytes += (unsigned long long)before.st_size;
            snprintf(size, sizeof size, "%lld", (long long)before.st_size);
        }
        char *list = reason ? skipped : kept;
        size_t *at = reason ? &sk : &kn;
        if (*at < sizeof kept - 96)
            *at += (size_t)snprintf(list + *at, sizeof kept - *at, "%s%s:%s", *at ? "," : "", best[i].name,
                                    reason ? reason : size);
    }
    note_receipt("oem_archives why=%s kept=%s skipped=%s candidates=%u kept_bytes=%llu", why, kn ? kept : "none",
         sk ? skipped : "none", seen, bytes);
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
    int first = decisive && same_boot("volatile.first", boot) != 1;
    decisive = 0;
    /* The kernel tail is cheap (16 KiB, in memory) and an OOM kill or a
       wl12xx error in a quiet session must reach flash (adv3 D3): it is part
       of the comparison. Only the OEM tail, which always differs, is not; a
       snapshot whose own content is unchanged is suppressed before the
       1 MiB OEM scan runs (adv2 E8). */
    static char kern[KERNEL_TAIL + 1024];
    size_t k = snprintf(kern, sizeof kern, "[kernel]\n");
    if (*ssid && *key)
        k += kernel_tail(kern + k, ssid, key);
    if (!first && read_text("volatile.snap", previous, sizeof previous) >= 0) {
        char *mark = strstr(previous, "\nclock ");
        char *eol = mark ? strchr(mark + 1, '\n') : NULL;
        char *oem = eol ? strstr(eol, "\n[oem]\n") : NULL;
        char *kp = oem ? strstr(oem, "\n[kernel]\n") : NULL;
        char *dec = kp ? strstr(kp, "\n[decisions]\n") : NULL;
        if (dec && (size_t)(mark + 1 - previous) == clock_at && !memcmp(previous, text, clock_at) &&
            (size_t)(oem + 1 - (eol + 1)) == n - clock_end &&
            !memcmp(eol + 1, text + clock_end, n - clock_end) &&
            (size_t)(dec - kp) == k && !memcmp(kp + 1, kern, k) && !strcmp(dec + 1, rest))
            return 0;
    }
    n += snprintf(text + n, sizeof text - n, "[oem]\n");
    if (*ssid && *key)
        n += oem_tail(text + n, ssid, key);
    if (n + k + r + 8 > sizeof text) /* not reached with the fixed budgets */
        return -1;
    memcpy(text + n, kern, k);
    n += k;
    strcpy(text + n, rest);
    /* The rolling snapshot first (adv3 D4): a short partition keeps it. */
    int rc = atomic_file("volatile.snap", text);
    if (first) {
        if (atomic_file("volatile.first", text))
            rc = -1;
        keep_oem_archives("first-failure");
    }
    return rc;
}
