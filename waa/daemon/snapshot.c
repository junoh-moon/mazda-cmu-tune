#define _GNU_SOURCE
#include "daemon.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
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

/* "name:" or "name=" with any prefix (remoteName:, btName=), except the audio manager's DBus label
   "methodName:", which names a method (H10). */
static int names_something(const char *s)
{
    for (const char *p = s; (p = strcasestr(p, "name")) != NULL; p += 4)
        if ((p[4] == ':' || p[4] == '=') && !(p - s >= 6 && !strncasecmp(p - 6, "method", 6)))
            return 1;
    return 0;
}

/* Never kept from any zone: hands-free AT traffic (caller numbers and names),
   Wi-Fi scan results, device names, link keys, phonebook/message content. */
static int private_text(const char *s)
{
    static const char *const never[] = {"ATPRINT", "AT+", "+CLCC", "+CLIP", "+CNUM", "+CCWA", "+COPS",
                                        "+BINP", "scan", "ssid", "name :",
                                        "linkKey", "passkey", "pin code", "DeviceName", "Device Name",
                                        "EntryLogInfo", "devmgrID", "Mark prev linkkey",
                                        "PIN: " /* bds deviceCommandAuthenticate, pairing (adv6 fable-a) */};
    return names_something(s) || FIRST(s, never, strcasestr) != NULL;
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
    for (const char *ssid = s; (ssid = strcasestr(ssid, "ssid")); ssid += 4) {
        if (ssid > s && (ssid[-1] == 'b' || ssid[-1] == 'B'))
            continue;
        static const char *const errors[] = {"wl12xx: ERROR No SSID in beacon!",
                                             "wl12xx: ERROR missing hidden SSID",
                                             "wl12xx: ERROR got a null SSID from beacon/bss"};
        const char *error = FIRST(s, errors, strstr);
        if (!error || strcmp(strstr(s, error), error))
            return 0;
    }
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
                                          "::WIFI::", "ERR::OSAL_SOCKET::",
                                          /* H10: the media sink's codec setup and the audio thread's
                                           * priority/affinity are the only Std lines that explain why a
                                           * session using AAC was or was not routed to the device. */
                                          "::ADSINK_CB::", "::AUDIO_SINK::"};
/* H10: the audio manager's activation/focus/mode changes and the amplifier's
   mute transitions are the evidence below our ALSA hook. Narrow to the words
   that name a state change (not every focus request/response pair). */
static const char *const audio_mgr_words[] = {"methodName: audioActive", "methodName: onModeChange",
                                              "methodName: onAudioFocusChange",
                                              "methodName: onRequestAudioFocusResult"};
static const char *const vbs_mute_words[] = {"SetMute", "SetUnMute", "EventMute_On", "EventMute_Off"};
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
        (a zone with neither admits all of its events)
   Every admitted message is projected onto its event vocabulary and typed
   fields below. Class 3 designates a clock row (the newest two only).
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
    /* H10: below-hook audio evidence from the stock audio manager. */
    {"AUDIO_MGR[", 2, 0, {0}, WORDS(audio_mgr_words, strstr), NULL},
    {"VBS_BUS_AM[", 2, 0, {0}, WORDS(vbs_mute_words, strstr), NULL},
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
static const struct zone *oem_zone(const char *line)
{
    const char *sep = strchr(line, ' ');
    if (!sep || !strchr("hukBASMVNG", sep[1]))
        return NULL;
    for (const struct zone *z = zones; z < zones + sizeof zones / sizeof *zones; z++)
        if (!strncmp(sep + 1, z->tag, strlen(z->tag)))
            return z;
    return NULL;
}

static int oem_line(const char *s)
{
    const struct zone *z = oem_zone(s);
    if (!z || has(s, &z->drop) || (!(z->screens & UNSCREENED) && private_text(s)))
        return 0;
    if ((z->screens & BLUETOOTH) && bluetooth_private(s))
        return 0;
    if (z->rule ? !z->rule(s) : z->keep.n && !has(s, &z->keep))
        return 0;
    return z->kept;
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

/* A projection row copies only a validated stock timestamp/PID, fixed words
   from the zone's event vocabulary and bounded numbers belonging to those
   events. Even an accepted stock message can end in a name or a secret. */
static void label(char *out, size_t cap, const char *value)
{
    size_t n = strlen(out);
    if (n < cap)
        snprintf(out + n, cap - n, "%s%s", n ? " " : "", value);
}
static void labels(char *out, size_t cap, const char *line, struct words words)
{
    for (size_t i = 0; i < words.n; i++) {
        const char *p = line;
        while ((p = words.find(p, words.list[i]))) {
            if (p == line || !isalpha((unsigned char)p[-1])) {
                label(out, cap, words.list[i]);
                break;
            }
            p++;
        }
    }
}
static void number(char *out, size_t cap, const char *line, const char *key, const char *name, int max)
{
    const char *p = strcasestr(line, key);
    if (!p) return;
    p += strlen(key);
    p += strspn(p, " :=");
    int neg = *p == '-';
    p += neg;
    size_t digits = strspn(p, "0123456789");
    if (!digits || digits > 5 || (p[digits] && !strchr(" ,)\t|.]", p[digits])) ||
        (p[digits] == '.' && p[digits + 1] >= '0' && p[digits + 1] <= '9'))
        return;
    int value = atoi(p);
    if (value > max) return;
    char field[48];
    snprintf(field, sizeof field, "%s=%d", name, neg ? -value : value);
    label(out, cap, field);
}
static int digits_at(const char *text, const char *pattern)
{
    for (; *pattern; pattern++, text++)
        if (*pattern == '#' ? *text < '0' || *text > '9' : *text != *pattern)
            return 0;
    return 1;
}
static void clock_field(const char *line, const char *prefix, char *out, size_t cap)
{
    const char *p = strstr(line, prefix);
    if (!p || !digits_at(p + strlen(prefix), "####.##.## ##:##:##)"))
        return;
    char field[32];
    snprintf(field, sizeof field, "%.*s=%.19s", (int)strspn(prefix + 1, "abcdefghijklmnopqrstuvwxyz"), prefix + 1, p + strlen(prefix));
    label(out, cap, field);
}

static const char *const kernel_sources[] = {"wl1271", "wl12xx", "wlcore", "cfg80211", "mac80211", "wlan0",
                                              "mmc", "Bluetooth", "rfcomm", "oom-killer", "Out of memory"};
static const char *const kernel_events[] = {"ERROR No SSID in beacon!", "ERROR missing hidden SSID",
    "ERROR got a null SSID from beacon/bss", "ERROR SCAN failed", "ERROR firmware boot failed",
    "card claims to support voltages below the defined range", "queuing unknown CIS tuple", "wext will not work",
    "ERROR ELP wakeup timeout", "ERROR Tx stuck", "ERROR command complete timeout", "ERROR command timed out",
    "ERROR failed to initiate cmd remove peer", "watchdog interrupt received", "Reading FW panic log", "Powering on",
    "Powering off", "removing interface", "link is not ready", "link becomes ready", "moving STA",
    /* the rest of the ring around them: rfkill, the driver's load banner, the oops header */
    "RF turn on", "RF turn off", "Backport based on", "driver version", "compilation time", "Modules linked in",
    "firmware booted", "hardware recovery", "remove peer", "deauth", "disconnected", "ERROR", "WARNING", "loaded", "down"};
static const char *const blm_events[] = {"StartSession", "ReceiveSessionStatus", "SessionStatusCb", "SelectConnectMode",
    "ProjectionStatusCb", "StartBTConnection", "ActivateAapSession", "DeactivateAapSession", "PhoneStatusCb",
    "ReceiveCdrpConnectedDevice", "FindConnectedDeviceSettings", "ReceiveDeviceSettings", "SetDeviceSettings",
    "SaveResumeInfo", "ResumeLastMode", "setLastModeStack", "location"};
static const char *const bca_events[] = {"BCA_StartBtConnection_cb", "BCA_AOASessionStatus_cb",
    "BCA_AAPA_START_BT_CONNECTION", "BCA_SendSignal_ConnectionStatusResp", "BCA_sendConnectionStatusResp",
    "AndroidAuto pairing", "BT pairing request", "PairingResult", "Handsfree", "AA Wireless"};
static const char *const bds_events[] = {"BDS_SIGOUT_DISCONNECTED", "Connected the service", "AA Wireless connected",
    "status: Success", "Disconnected the service", "status: Not Found", "status: Disallowed", "status: Failure", "authentication failed", "User-Terminated", "status: Disconnected"};
static const char *const receiver_events[] = {"Control channel open", "Wifi projection endpoint is registered",
    "Socket connect failed", "Successfully started the video player", "Successfully set video focus",
    "Starting session", "Setup callback", "Read failed", "Video data push failed", "Wifi projection init failed",
    "Invalid IP address", "LIBUSB_ERROR_IO", "LIBUSB_ERROR_NO_DEVICE"};
static const char *const radio_events[] = {"AP-STA-DISCONNECTED", "AP-STA-CONNECTED", "IEEE 802.11: associated",
    "WPA: pairwise key handshake completed", "Sending OFFER", "Sending ACK", "Sending NAK",
    "WPA: group key handshake completed", "IEEE 802.11: authenticated", "RADIUS: starting accounting session",
    "AP-ENABLED", "AP-DISABLED", "authentication failed", "no free IP addresses"};

static void kernel_projection(const char *line, char *out, size_t cap)
{
    /* For the kernel ring retain the optional severity and its boot stamp.
       A stock OEM kernel row already has the logger clock. */
    const char *p = line;
    if (!*out) {
        if (p[0] == '<' && p[1] >= '0' && p[1] <= '7' && p[2] == '>') p += 3;
        if (*p == '[') {
            p += 1 + strspn(p + 1, " ");
            size_t seconds = strspn(p, "0123456789");
            if (seconds && seconds <= 8 && p[seconds] == '.') {
                p += seconds + 1;
                size_t fraction = strspn(p, "0123456789");
                if (fraction && fraction <= 6 && p[fraction] == ']' && p + fraction - line < 32)
                    snprintf(out, cap, "%.*s", (int)(p + fraction + 1 - line), line);
            }
        }
    }
    const char *source = FIRST(line, kernel_sources, strcasestr);
    /* An oops frame, "[<addr>] (function+off) from [<addr>] (function+off)": no argument copied. */
    const char *event = strstr(line, ") from [<") ? "backtrace" : FIRST(line, kernel_events, strcasestr);
    char observed[112];
    if (strstr(line, "Killed process")) {
        label(out, cap, "Out of memory");
        number(out, cap, line, "Killed process", "killed_pid", 65535);
    } else {
        snprintf(observed, sizeof observed, "%s: %s", source ? source : "kernel", event ? event : "event");
        label(out, cap, observed);
        number(out, cap, line, "state:", "state", 255);
        number(out, cap, line, "to state", "state", 255);
    }
}

/* Read the logger header only at the PID boundary. Parenthesized text in
   the message (including a peer-supplied name) is never a source tag. */
static void logger_header(const char *p, char *out, size_t cap)
{
    static const char *const levels[] = {"Info", "Warn", "Error", "Debug", "Fatal"};
    const char *level = NULL;
    for (size_t i = 0; i < sizeof levels / sizeof *levels; i++)
        if (!strncmp(p, levels[i], strlen(levels[i])) && p[strlen(levels[i])] == ' ') {
            level = levels[i];
            break;
        }
    if (!level) return;
    label(out, cap, level);
    p += strlen(level) + 1;
    if (*p != '(') return;
    const char *end = p + 1;
    while (isalnum((unsigned char)*end) || *end == '_') end++;
    if (end == p + 1) return;
    if (!strncmp(end, ".cpp:", 5)) end += 5;
    else if (!strncmp(end, ".c:", 3) || !strncmp(end, ".h:", 3)) end += 3;
    else return;
    size_t digits = strspn(end, "0123456789");
    if (!digits || digits > 5 || end[digits] != ' ') return;
    const char *fn = end + digits + 1;
    end = fn;
    while (isalnum((unsigned char)*end) || (*end && strchr("_~:", *end))) end++;
    if (end == fn || *end != ')' || end - p >= 150) return;
    char source[152];
    snprintf(source, sizeof source, "%.*s", (int)(end - p + 1), p);
    label(out, cap, source);
}

static void receiver_token(const char *line, char *out, size_t cap)
{
    static const char *const modules[] = {"AAP_SESSION", "AAP_SESS_WORK", "SESSION_CB", "CC_IFACE",
        "CC_CTRL", "TRANS_ACC", "TRANS_IFACE", "TRANS_MGR", "TRANS_USB_ACC", "TRANS_TCP_LISTENER", "TRANS_WIFI_ACC", "VIDEOSINK",
        "VIDEOSINKCB", "WIFI", "OSAL_SOCKET", "ADSINK_CB", "AUDIO_SINK"};
    static const char *const levels[] = {"ERR::", "WARN::", "INF::"};
    for (size_t i = 0; i < sizeof levels / sizeof *levels; i++) {
        const char *p = strstr(line, levels[i]);
        if (!p) continue;
        p += strlen(levels[i]);
        for (size_t j = 0; j < sizeof modules / sizeof *modules; j++) {
            size_t n = strlen(modules[j]);
            if (!strncmp(p, modules[j], n) && !strncmp(p + n, "::", 2)) {
                /* The log macro's statement number, a firmware constant (LEVEL::MODULE::<n>::). */
                const char *stmt = p + n + 2;
                size_t digits = strspn(stmt, "0123456789");
                if (digits > 5 || strncmp(stmt + digits, "::", 2)) digits = 0;
                char token[48];
                snprintf(token, sizeof token, "%s%s::%.*s%s", levels[i], modules[j], (int)digits, stmt,
                         digits ? "::" : "");
                label(out, cap, token);
                return;
            }
        }
    }
    labels(out, cap, line, (struct words)WORDS(aap_modules, strstr));
}

static void external_line(const char *line, int kernel, char *out, size_t cap)
{
    if (cap > 383) cap = 383; /* including the newline on disk */
    out[0] = 0;
    if (kernel) {
        kernel_projection(line, out, cap);
        return;
    }
    const struct zone *z = oem_zone(line);
    if (!z) return;
    const char *sep = strchr(line, ' '), *tag = sep + 1;
    const char *bracket = strchr(tag, '[');
    size_t pid = bracket ? strspn(bracket + 1, "0123456789") : 0;
    size_t name = strcspn(z->tag, "[");
    if (bracket != tag + name || pid > 6 || bracket[pid + 1] != ']') pid = 0;
    int clock = sep - line == 12 && digits_at(line, "##:##:##.###") ? 12 : 0;
    snprintf(out, cap, "%.*s %.*s[%.*s]", clock ? clock : 1, clock ? line : "-", (int)name, z->tag,
             (int)pid, pid ? bracket + 1 : "");
    size_t before = strlen(out);
    if (bracket == tag + name && bracket[1 + pid] == ']' && bracket[2 + pid] == ' ')
        logger_header(bracket + pid + 3, out, cap);
    if (z->rule == kernel_line) {
        kernel_projection(line, out, cap);
        return;
    }
    /* Emit the existing zone/content selectors themselves. Generic's selector
       begins a source filename, so give it its fixed module label. */
    if (z->keep.list == blm_nms) label(out, cap, "blm_nms");
    else if (z->keep.list == aap_modules) receiver_token(line, out, cap);
    else labels(out, cap, line, z->keep);
    if (z->kept == 3) {
        clock_field(line, "(mae ", out, cap);
        clock_field(line, "(ts ", out, cap);
    } else if (z->rule == bca_line) {
        labels(out, cap, line, (struct words)WORDS(bca_events, strstr));
        if (strstr(line, "|CONNECTED")) label(out, cap, "CONNECTED");
        if (strstr(line, "|DISCONNECTED")) label(out, cap, "DISCONNECTED");
        number(out, cap, line, "Service Id", "service", 255);
        number(out, cap, line, "Connection Status", "status", 255);
        number(out, cap, line, "Device Id", "device", 255);
        number(out, cap, line, "Posting Event:(", "event", 255);
        number(out, cap, line, ") enable", "enable", 1);
        number(out, cap, line, "pairing status is", "pairing_status", 255);
    } else if (z->keep.list == bds_words) {
        labels(out, cap, line, (struct words)WORDS(bds_events, strcasestr));
        number(out, cap, line, "hciError", "hciError", 255);
    } else if (z->keep.list == aap_modules) {
        labels(out, cap, line, (struct words)WORDS(receiver_events, strstr));
        if (strstr(line, "ERR::")) {
            if (strstr(line, "certificate is not yet valid")) label(out, cap, "cert_time=not_yet_valid");
            else if (strstr(line, "Verify returned: certificate has expired")) label(out, cap, "cert_time=expired");
        }
        number(out, cap, line, "Session state changed to", "state", 255);
        number(out, cap, line, "Read failed rc", "rc", 4095);
        number(out, cap, line, "Errno", "errno", 4095);
        number(out, cap, line, "bIsSolicited", "bIsSolicited", 1);
    } else if (z->keep.list == blm_nms) {
        if (strstr(line, "STATE TRAN (Disconnected)")) label(out, cap, "STATE TRAN (Disconnected)");
        number(out, cap, line, "Update WifiIfcId", "WifiIfcId", 255);
    } else if (!strcmp(z->tag, "hostapd") || !strcmp(z->tag, "udhcpd")) {
        labels(out, cap, line, (struct words)WORDS(radio_events, strcasestr));
    } else if (!strcmp(z->tag, "NMS[") && strstr(line, "Interface Name[wlan0]")) {
        label(out, cap, "Interface wlan0");
    } else if (z->keep.list == bluego_words) {
        if (strstr(line, "BLUEGO_SERVICE_SERIAL_PORT")) label(out, cap, "BLUEGO_SERVICE_SERIAL_PORT");
    } else if (!z->keep.n) {
        labels(out, cap, line, (struct words)WORDS(blm_events, strstr));
        if (strstr(line, "SessionStatusCb")) {
            static const char *const states[] = {"AAP_SESSION_STATE_CONNECTED", "AAP_SESSION_STATE_CONNECTING",
                "AAP_SESSION_STATE_DISCONNECTED", "AAP_SESSION_STATE_INVALID"};
            labels(out, cap, line, (struct words)WORDS(states, strstr));
            number(out, cap, line, "eCurStatus", "eCurStatus", 65535);
            number(out, cap, line, "iStatus", "iStatus", 65535);
        }
        if (strstr(line, "OnErrorCb")) number(out, cap, line, "iErrorCode", "iErrorCode", 65535);
        number(out, cap, line, "aap_start_session returns", "start_rc", 65535);
    }
    if (strlen(out) == before) label(out, cap, "event");
}

/* The same admitted OEM representation for the real-corpus coverage test. */
int oem_filter(const char *line, char *out, size_t cap)
{
    int kept = oem_line(line);
    if (kept)
        external_line(line, 0, out, cap);
    return kept;
}

/* Keep the newest complete event projections within budget. Fixed memory. */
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
    char projected[512];
    external_line(line, keep == kernel_line, projected, sizeof projected);
    line = projected;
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

/* The stock logger's archived segments (log_NNNN.tar.gz, 512 KiB of text
   each, 25-86 KiB compressed; owner bundles: median 42 KiB) are kept on flash
   for the whole wireless start (owner 2026-11-21): the ring is on the RAM
   disk, drops old segments after ~8-10 minutes and is gone at a reset. Raw
   copies, never parsed here (they hold the stock bds device-entry lines), in
   a root-only directory; only the private export takes them, and deletes
   them after a verified save. Every complete segment not kept yet, oldest
   first, including those from before the daemon started. The stock numbering
   restarts every boot: a kept name is <seq>.<boot>.<segment>, seq orders
   kept files across boots without trusting the wall clock (never set on this
   car). Bounds: KEEP_BUDGET for the directory (oldest kept files go first),
   KEEP_FILE per segment, and the free-space floor AA DR's runtime keeps on
   the same partition (8 MiB + 64 KiB, aa-dr/src/runtime/storage.h). */
#define KEEP_BUDGET (32ULL * 1024 * 1024)
#define KEEP_FLOOR (8ULL * 1024 * 1024 + 64 * 1024)
/* A row fits the 384-byte log line: about 8 kept and 3 skipped names, then +N. */
enum { KEEP_FILE = 256 * 1024, KEEP_RING = 64, KEPT_LIST = 192, SKIPPED_LIST = 64 };

/* A trigger (first failure, no dial) asks the coordinator for a look; it
   starts one in its keeper child at the next pass (keep_tick, main.c). */
static const char *keep_request;
void oem_keep_soon(const char *why)
{
    keep_request = why;
}
const char *oem_keep_requested(void)
{
    const char *why = keep_request;
    keep_request = NULL;
    return why;
}

static const char *keep_path(void)
{
    static char path[PATH_MAX];
    const char *set = getenv("WAA_OEM_KEEP");
    if (set && *set)
        return set;
    snprintf(path, sizeof path, "%s/oem", setting("WAA_STATE", "/data_persist/waa"));
    return path;
}

/* log_NNNN.tar.gz -> NNNN, else -1. */
static long segment_number(const char *name)
{
    size_t len = strlen(name);
    if (strncmp(name, "log_", 4) || len < 12 || len > 24 || strcmp(name + len - 7, ".tar.gz"))
        return -1;
    long n = 0;
    for (const char *p = name + 4; p < name + len - 7; p++) {
        if (*p < '0' || *p > '9')
            return -1;
        n = n * 10 + (*p - '0');
    }
    return n;
}

static int ring_dir(char *dir, size_t cap)
{
    snprintf(dir, cap, "%s", setting("WAA_OEM_LOG", "/var/log/running_log/log"));
    char *slash = strrchr(dir, '/');
    if (!slash)
        return -1;
    *slash = 0;
    return 0;
}

/* The stock log daemon's next segment number (count.bin, four bytes little
   endian). It compresses a segment straight into its final name and advances
   this number only after the compressor succeeded, so a segment at or above
   it may be half written (adv7 codex-a 1; the car: archives 0000-0006 with a
   count of 7). -1 when the file is not there to say. */
static long ring_committed(const char *dir)
{
    char path[PATH_MAX];
    unsigned char b[5];
    if (snprintf(path, sizeof path, "%s/count.bin", dir) >= (int)sizeof path)
        return -1;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    if (n != 4 || (b[3] & 0x80))
        return -1;
    return (long)(b[0] | (unsigned)b[1] << 8 | (unsigned)b[2] << 16 | (unsigned)b[3] << 24);
}

/* The ring's archived segments by number, oldest first (at most KEEP_RING,
   the oldest ones; the ring holds about 10-20). Returns the count, -1 when
   the ring cannot be read. */
static struct segment { long n; char name[32]; } ring[KEEP_RING];
static int ring_list(void)
{
    char dir[PATH_MAX], path[PATH_MAX];
    if (ring_dir(dir, sizeof dir))
        return -1;
    DIR *d = opendir(dir);
    if (!d)
        return -1;
    int have = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        long n = segment_number(e->d_name);
        struct stat st;
        if (n < 0 || snprintf(path, sizeof path, "%s/%s", dir, e->d_name) >= (int)sizeof path ||
            lstat(path, &st) || !S_ISREG(st.st_mode))
            continue;
        int at = have;
        if (have == KEEP_RING) {
            if (n >= ring[KEEP_RING - 1].n)
                continue;
            at = KEEP_RING - 1;
        } else
            have++;
        while (at && ring[at - 1].n > n) {
            ring[at] = ring[at - 1];
            at--;
        }
        ring[at].n = n;
        strcpy(ring[at].name, e->d_name);
    }
    closedir(d);
    return have;
}

/* The newest archived segment's number, -1 when none (the ring is on tmpfs:
   no flash access). The coordinator starts a keeper only when it changed. */
long oem_newest(void)
{
    int have = ring_list();
    return have > 0 ? ring[have - 1].n : -1;
}

/* What the directory holds: final names only (<seq>.<boot>.log_N.tar.gz),
   their bytes, the next seq, this boot's newest kept segment and the oldest
   kept file. Stale copies (dot names) of a killed keeper are removed. */
struct kept {
    unsigned long long bytes;
    unsigned files, next_seq, oldest_seq;
    long high;
    char oldest[NAME_MAX + 1];
};
static int kept_scan(const char *keep, const char *boot, struct kept *k)
{
    memset(k, 0, sizeof *k);
    k->high = -1;
    k->next_seq = 1;
    DIR *d = opendir(keep);
    if (!d)
        return -1;
    struct dirent *e;
    char path[PATH_MAX];
    while ((e = readdir(d))) {
        const char *name = e->d_name;
        size_t len = strlen(name);
        if (snprintf(path, sizeof path, "%s/%s", keep, name) >= (int)sizeof path)
            continue;
        if (*name == '.') {
            if (len > 5 && !strcmp(name + len - 5, ".part"))
                unlink(path);
            continue;
        }
        char *end;
        unsigned long seq = strtoul(name, &end, 10);
        struct stat st;
        if (end != name + 6 || *end != '.' || strlen(end + 1) < 38 || end[37] != '.' ||
            segment_number(end + 38) < 0 || lstat(path, &st) || !S_ISREG(st.st_mode))
            continue;
        k->files++;
        k->bytes += (unsigned long long)st.st_size;
        if (seq >= k->next_seq)
            k->next_seq = (unsigned)seq + 1;
        if (!k->oldest[0] || seq < k->oldest_seq) {
            k->oldest_seq = (unsigned)seq;
            snprintf(k->oldest, sizeof k->oldest, "%s", name);
        }
        if (!strncmp(end + 1, boot, 36) && segment_number(end + 38) > k->high)
            k->high = segment_number(end + 38);
    }
    closedir(d);
    return 0;
}

/* One segment to dest under a dot name, renamed only when complete. NULL or
   the reason it is not kept. A segment whose size or time changes during the
   copy (the logger still writing it) is not evidence. */
static const char *copy_segment(const char *path, const char *part, const char *dest, off_t *bytes)
{
    struct stat before, after, copy;
    int in = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in < 0)
        return errno == ENOENT ? "gone" : "open";
    if (fstat(in, &before)) {
        close(in);
        return "open";
    }
    *bytes = before.st_size;
    /* Where count.bin cannot say whether the stock log daemon has finished
       this segment (it writes straight into the final name, and a look
       follows a new number at once): one written in the last seconds may be
       half done yet unchanged for the milliseconds a copy takes. The next
       look takes it. */
    time_t now = time(NULL);
    if (now >= before.st_mtime && now - before.st_mtime < 3) {
        close(in);
        return "changed";
    }
    const char *reason = NULL;
    int out = open(part, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    ssize_t n = 0;
    while (out >= 0 && (n = read(in, chunk, CHUNK)) > 0 && write(out, chunk, (size_t)n) == n) {}
    if (out < 0 || n)
        reason = "write";
    else if (stat(path, &after) || after.st_size != before.st_size || after.st_mtime != before.st_mtime)
        reason = "changed";
    else if (fstat(out, &copy) || copy.st_size != before.st_size)
        reason = "write";
    close(in);
    if (out >= 0) {
        if (close(out) && !reason)
            reason = "write";
        if (!reason && rename(part, dest))
            reason = "write";
        if (reason)
            unlink(part); /* a partial or moving copy is not evidence */
    }
    return reason;
}

static void list_add(char *list, size_t cap, size_t *at, unsigned *more, const char *name, const char *what)
{
    int n = snprintf(list + *at, cap - *at, "%s%s:%s", *at ? "," : "", name, what);
    if (n > 0 && *at + (size_t)n < cap)
        *at += (size_t)n;
    else {
        list[*at] = 0;
        ++*more;
    }
}

/* One look: copies every archived segment newer than this boot's newest kept
   one, oldest first. One row when it kept or skipped something (names and
   bytes, never content), and always for a named trigger (first-failure,
   no-dial, daemon-gone, stop); rows for budget pruning and the floor. The
   floor row comes once per state change: .floor holds the boot that reached
   it. Returns 0 when everything up to the newest segment was handled, 1 when
   the look stopped early (floor, a changing segment, a write error; the next
   look retries), 2 when the directory is unusable (no RAM fallback). */
int keep_oem_archives(const char *why, const char *boot)
{
    char dir[PATH_MAX], path[PATH_MAX], dest[PATH_MAX], part[PATH_MAX];
    int tick = !strcmp(why, "tick");
    int have = ring_list();
    if (have <= 0 || ring_dir(dir, sizeof dir)) {
        if (!tick)
            note_receipt("oem_keep why=%s kept=none skipped=none ring=%s", why, have ? "unreadable" : "empty");
        return 0;
    }
    const char *keep = keep_path();
    struct stat st;
    char floor_mark[PATH_MAX];
    if (snprintf(floor_mark, sizeof floor_mark, "%s/.floor", keep) >= (int)sizeof floor_mark ||
        (mkdir(keep, 0700) && errno != EEXIST) || lstat(keep, &st) || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0077))
        return 2;
    int lock = open(keep, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (lock < 0)
        return 2;
    /* The guard's look after a death can meet a keeper not yet gone. */
    while (flock(lock, LOCK_EX) && errno == EINTR) {}
    struct kept k;
    if (kept_scan(keep, boot, &k)) {
        close(lock);
        return 2;
    }
    char kept[KEPT_LIST] = "", skipped[SKIPPED_LIST] = "";
    size_t kn = 0, sn = 0;
    unsigned kmore = 0, smore = 0, pruned = 0;
    unsigned long long bytes = 0, pruned_bytes = 0;
    int rc = 0;
    long committed = ring_committed(dir);
    for (int i = 0; i < have && !rc; i++) {
        if (ring[i].n <= k.high)
            continue;
        const char *reason = NULL;
        off_t size = 0;
        struct stat src;
        if (snprintf(path, sizeof path, "%s/%s", dir, ring[i].name) >= (int)sizeof path ||
            snprintf(dest, sizeof dest, "%s/%06u.%.36s.%s", keep, k.next_seq, boot, ring[i].name) >=
                (int)sizeof dest ||
            snprintf(part, sizeof part, "%s/.%06u.part", keep, k.next_seq) >= (int)sizeof part ||
            strlen(boot) != 36)
            reason = "name";
        else if (lstat(path, &src))
            reason = "gone";
        else if (src.st_size > KEEP_FILE)
            reason = "size";
        else if (committed >= 0 && ring[i].n >= committed)
            reason = "open"; /* not finished by the stock log daemon yet */
        if (!reason) {
            struct statvfs v;
            unsigned long long avail = statvfs(keep, &v) ? 0 : (unsigned long long)v.f_bavail * v.f_frsize;
            char text[64];
            if (avail < KEEP_FLOOR + (unsigned long long)src.st_size) {
                if (read_text(floor_mark, text, sizeof text) < 0 || strncmp(text, boot, 36)) {
                    snprintf(text, sizeof text, "%.36s\n", boot);
                    int fd = open(floor_mark, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
                    if (fd >= 0) {
                        if (write(fd, text, strlen(text)) < 0) {}
                        close(fd);
                    }
                    note_receipt("oem_keep_floor state=reached free_kib=%llu floor_kib=%llu next_bytes=%lld",
                                 avail / 1024, KEEP_FLOOR / 1024, (long long)src.st_size);
                }
                rc = 1;
                break;
            }
            if (!lstat(floor_mark, &st) && !unlink(floor_mark))
                note_receipt("oem_keep_floor state=left free_kib=%llu floor_kib=%llu", avail / 1024,
                             KEEP_FLOOR / 1024);
            /* The budget: the oldest kept files go first. */
            while (k.files && k.bytes + (unsigned long long)src.st_size > KEEP_BUDGET) {
                struct kept now;
                char old[PATH_MAX];
                if (snprintf(old, sizeof old, "%s/%s", keep, k.oldest) >= (int)sizeof old ||
                    lstat(old, &st) || unlink(old) || kept_scan(keep, boot, &now))
                    break;
                pruned++;
                pruned_bytes += (unsigned long long)st.st_size;
                now.next_seq = k.next_seq;
                k = now;
            }
            if (k.bytes + (unsigned long long)src.st_size > KEEP_BUDGET)
                reason = "budget";
            else
                reason = copy_segment(path, part, dest, &size);
        }
        if (!reason) {
            bytes += (unsigned long long)size;
            k.bytes += (unsigned long long)size;
            k.files++;
            k.next_seq++;
            char n[24];
            snprintf(n, sizeof n, "%lld", (long long)size);
            list_add(kept, sizeof kept, &kn, &kmore, ring[i].name, n);
            continue;
        }
        /* A periodic look that only found a growing segment will retry it. */
        if (!tick || kn || sn || strcmp(reason, "changed"))
            list_add(skipped, sizeof skipped, &sn, &smore, ring[i].name, reason);
        /* Kept as never-keepable: too big, or dropped by the ring meanwhile.
           Anything else stops the look so no older segment is passed over. */
        if (strcmp(reason, "size") && strcmp(reason, "gone"))
            rc = 1;
    }
    close(lock);
    if (pruned)
        note_receipt("oem_keep_pruned files=%u bytes=%llu budget_bytes=%llu", pruned, pruned_bytes, KEEP_BUDGET);
    if (kn || sn || !tick) {
        char km[16] = "", sm[16] = "";
        if (kmore)
            snprintf(km, sizeof km, ",+%u", kmore);
        if (smore)
            snprintf(sm, sizeof sm, ",+%u", smore);
        note_receipt("oem_keep why=%s kept=%s%s skipped=%s%s kept_bytes=%llu total_bytes=%llu files=%u", why,
                     kn ? kept : "none", km, sn ? skipped : "none", sm, bytes, k.bytes, k.files);
    }
    return rc;
}

int snapshot_save(const char *boot, const char *event, const char *ssid, const char *key, int64_t ap_ready_ms)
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
    if (ap_ready_ms)
        n += snprintf(text + n, sizeof text - n, "ap_ready_ms=%lld\n", (long long)ap_ready_ms);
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
        oem_keep_soon("first-failure");
    }
    return rc;
}
