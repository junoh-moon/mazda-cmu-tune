/* call_link: the hands-free voice link as the stock Bluetooth stack holds it.

   The stock stack (bds, firmware NA 74.00.324A) keeps its one voice-link slot and its seven ACL entries in the
   global context of /jci/lib/libbluego.so, at fixed places from the library's load address. The stock HCI
   trace loses the events that carry the negotiated link, so the daemon reads the result where the stack
   stored it: read-only, through /proc/<pid>/mem of the stack process (the car's kernel serves it to root
   without ptrace and without stopping the process), on the wireless second that exists anyway. Nothing
   enters the Bluetooth process and nothing is written to it.

   Where the values are, from the context (the library's symbol "bt" at 0x214ba8; each place was filled by the
   stock handlers under qemu from events with a value of its own per field, tests/daemon/calllink_stack.c):
     slot = context + 0x274
       +0x14 state: 0 free, 2 request pending, 3 connected, 4 disconnecting (others while setting up)
       +0x16 handle (16 bit; read only to check the slot, never written to a row)
       +0x18 address of the link's ACL entry
       +0x1c link type as requested: 0 SCO, 2 eSCO
       +0x2c latency, +0x30 retransmission effort, +0x32 packet types: what the car asked for or accepted with
       +0x68 interval, +0x69 retransmission window, in slots of 0.625 ms: stored at completion and at every
             "changed" event of an eSCO link. For a plain SCO link the stack stores other event bytes there,
             and while a request is pending the two bytes are part of the peer's address: they are fetched
             only while the link is a connected eSCO one.
       +0x6a, +0x6c receive and transmit packet length: set only by a "changed" event; until one came they
             hold a byte of the peer's address and its device class. Never fetched (for the 64 kbit/s voice
             link they would say no more than the interval does).
       Air mode and the packet type in use are not stored by the stack.
     ACL entries = context + 0x2ec, seven of 0x230 bytes
       +0x1a role: 0 the car is central, 1 peripheral    +0x1b mode: 0 active, 2 sniff
       +0x26 state: 0 idle, 2 connect pending, 3 connected (other nonzero values are busy)
       (+0x13..+0x18 is the peer's address: never fetched)

   Every look also scans the seven entry states and, when one link is connected, its role and mode, so the
   sniff diagnostic can require a single idle-voice link; the scan reads only +0x1a..+0x1b and +0x26.

   Fail safe: the library is used only when the file the stack mapped has the pinned hash below (computed
   once per stack process by a helper process at the lowest priority, about two megabytes) and the load
   address holds an ELF header. A wrong hash, no mapping, a failed or short read, or values that cannot be
   (in two looks running) end the reading for that stack process with one row "call_link n/a why=...".
   A value is believed only when two looks a second apart agree. */
#define _GNU_SOURCE
#include "daemon.h"
#include "../shim/sha256.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

/* sha256 of /jci/lib/libbluego.so, firmware NA 74.00.324A */
const char calllink_pin[65] = "f0f4d7c40e66880a18bf6711179fcdbc68b13b981a1209cd79df4879821d6cba";

enum {
    CONTEXT = 0x214ba8, SLOT = CONTEXT + 0x274, ACL = CONTEXT + 0x2ec, ACL_SIZE = 0x230, ACL_ENTRIES = 7,
    HEAD_AT = 0x14, HEAD_LEN = 0x20, /* state .. packet types */
    PACE_AT = 0x68,                  /* interval, window */
    ROLE_AT = 0x1a,                  /* role, mode */
    CONNECTED = 3, ESCO = 2,
    CONFIRM_MS = 2500, /* two looks are consecutive within this */
    LINK_ROWS = 8      /* rows one connected link may write */
};
enum phase { FIND, HASH, READ, OFF };

/* What a row says. -1: not part of this row. */
struct tuple {
    int state, type, interval, window, latency, effort, packets, role, mode;
};

static struct {
    long pid;
    unsigned long long born;
    enum phase phase;
    pid_t helper;
    int fd;
    unsigned long long base;
    const char *why;  /* the n/a row still to be written */
    struct tuple seen, written;
    int64_t seen_at;
    int have_seen, have_written, odd; /* odd: the previous look held values that cannot be */
    unsigned link_rows;
    struct acl_now acl;
} cl = {.fd = -1};

static void helper_stop(void)
{
    if (cl.helper > 0) {
        kill(cl.helper, SIGKILL);
        while (waitpid(cl.helper, NULL, 0) < 0 && errno == EINTR) {}
    }
    cl.helper = 0;
}

static void forget(long pid, unsigned long long born)
{
    helper_stop();
    if (cl.fd >= 0)
        close(cl.fd);
    memset(&cl, 0, sizeof cl);
    cl.fd = -1;
    cl.pid = pid;
    cl.born = born;
}

static void off(const char *why)
{
    helper_stop();
    if (cl.fd >= 0)
        close(cl.fd);
    cl.fd = -1;
    cl.phase = OFF;
    cl.why = why;
    cl.acl.valid = 0;
}

/* The library's first mapping (file offset 0) in the stack's maps: its address and the file's path. */
static int mapped(unsigned long long *base, char *file, size_t cap)
{
    char path[512], line[1024];
    if (snprintf(path, sizeof path, "%s/%ld/maps", setting("WAA_PROC", "/proc"), cl.pid) >= (int)sizeof path)
        return 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        unsigned long long start, offset;
        int at = 0;
        if (sscanf(line, "%llx-%*x %*s %llx %*s %*s %n", &start, &offset, &at) < 2 || !at || offset)
            continue;
        size_t n = strcspn(line + at, "\n");
        static const char name[] = "/libbluego.so";
        if (n < sizeof name - 1 || n >= cap || memcmp(line + at + n - (sizeof name - 1), name, sizeof name - 1))
            continue;
        memcpy(file, line + at, n);
        file[n] = 0;
        *base = start;
        found = 1;
    }
    fclose(f);
    return found;
}

/* The file's hash against the pin, in a helper: about two megabytes are not hashed on the daemon's loop.
   Its exit status is the answer: 0 the pinned library, 1 another file, 2 unreadable. */
static void hash_start(const char *file)
{
    pid_t parent = getpid();
    pid_t p = fork();
    if (!p) {
        char hex[65];
        close_inherited(-1);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
            _exit(2);
        if (nice(19) < 0) {}
        _exit(!waa_sha256_file(file, hex) ? 2 : strcmp(hex, calllink_pin) ? 1 : 0);
    }
    if (p < 0) {
        off("hash");
        return;
    }
    cl.helper = p;
    cl.phase = HASH;
}

static int fetch(unsigned long long at, unsigned char *out, size_t n)
{
    ssize_t got;
    while ((got = pread64(cl.fd, out, n, (off64_t)at)) < 0 && errno == EINTR) {}
    return got == (ssize_t)n;
}

static void memory_open(void)
{
    char path[512];
    unsigned char magic[4];
    if (snprintf(path, sizeof path, "%s/%ld/mem", setting("WAA_PROC", "/proc"), cl.pid) >= (int)sizeof path ||
        (cl.fd = open(path, O_RDONLY | O_CLOEXEC | O_LARGEFILE)) < 0) {
        off("read");
        return;
    }
    if (!fetch(cl.base, magic, sizeof magic))
        off("read");
    else if (memcmp(magic, "\177ELF", 4))
        off("map");
    else
        cl.phase = READ;
}

static unsigned u16(const unsigned char *p) { return p[0] | p[1] << 8; }

/* One look: 1 a tuple, 0 values that cannot be, -1 the memory could not be read. The ACL scan reads only
   state (+0x26) and, for the connected link, role and mode (+0x1a..+0x1b): never the peer address. */
static int look(struct tuple *t, struct acl_now *a)
{
    unsigned char head[HEAD_LEN], two[2], st;
    if (!fetch(cl.base + SLOT + HEAD_AT, head, sizeof head))
        return -1;
    *t = (struct tuple){head[0], -1, -1, -1, -1, -1, -1, -1, -1};
    memset(a, 0, sizeof *a);
    a->role = a->mode = a->slot = -1;
    a->valid = 1;
    a->voice = head[0];
    if (t->state > 15)
        return 0;
    int links = 0, busy = 0, single = -1;
    for (unsigned i = 0; i < ACL_ENTRIES; i++) {
        if (!fetch(cl.base + ACL + i * ACL_SIZE + 0x26, &st, 1))
            return -1;
        if (st == CONNECTED)
            links++, single = (int)i;
        else if (st)
            busy++;
    }
    a->links = links;
    a->busy = busy;
    unsigned long long entry = 0;
    int voice_entry = -1;
    if (t->state == CONNECTED) {
        unsigned handle = u16(head + 0x16 - HEAD_AT);
        entry = u16(head + 0x18 - HEAD_AT) | (unsigned long long)u16(head + 0x1a - HEAD_AT) << 16;
        unsigned long long table = cl.base + ACL;
        t->type = head[0x1c - HEAD_AT];
        t->latency = (int)u16(head + 0x2c - HEAD_AT);
        t->effort = head[0x30 - HEAD_AT];
        t->packets = (int)u16(head + 0x32 - HEAD_AT);
        if (handle > 0x0eff || t->type > ESCO || entry < table || entry >= table + ACL_ENTRIES * ACL_SIZE ||
            (entry - table) % ACL_SIZE)
            return 0;
        voice_entry = (int)((entry - table) / ACL_SIZE);
        if (!fetch(entry + ROLE_AT, two, sizeof two))
            return -1;
        t->role = two[0];
        t->mode = two[1];
        if (t->role > 1 || t->mode > 3)
            return 0;
        if (t->type == ESCO) {
            if (!fetch(cl.base + SLOT + PACE_AT, two, sizeof two))
                return -1;
            /* an eSCO interval is an even number of slots and the window lies inside it; anything else is
               not what the event carried and is left out */
            if (two[0] >= 2 && !(two[0] & 1) && !(two[1] & 1) && two[1] <= two[0]) {
                t->interval = two[0];
                t->window = two[1];
            }
        }
    }
    if (links == 1) {
        a->slot = single;
        if (single == voice_entry) {
            a->role = t->role;
            a->mode = t->mode;
        } else {
            if (!fetch(cl.base + ACL + (unsigned)single * ACL_SIZE + ROLE_AT, two, sizeof two))
                return -1;
            if (two[0] > 1 || two[1] > 3) {
                /* A bad non-voice entry invalidates only the ACL snapshot, never the voice-link log. */
                a->valid = 0;
            } else {
                a->role = two[0];
                a->mode = two[1];
            }
        }
    }
    return 1;
}

void calllink_acl(struct acl_now *out)
{
    *out = cl.acl;
}

int calllink_acl_fresh(struct acl_now *out)
{
    if (cl.phase != READ || cl.fd < 0)
        return 0;
    struct tuple t;
    struct acl_now a;
    if (look(&t, &a) <= 0 || !a.valid)
        return 0;
    a.pid = cl.pid;
    a.born = cl.born;
    a.at = wpp_now_ms();
    *out = a;
    return 1;
}

static int row(const struct tuple *t)
{
    char pace[32] = "";
    if (t->state != CONNECTED)
        return note("call_link st=%d", t->state);
    if (t->interval >= 0)
        snprintf(pace, sizeof pace, " ti=%d w=%d", t->interval, t->window);
    return note("call_link st=3 lt=%d%s lat=%d eff=%d pk=%04x role=%d mode=%d", t->type, pace, t->latency,
                t->effort, (unsigned)t->packets, t->role, t->mode);
}

void calllink_tick(long pid, unsigned long long born)
{
    if (!pid)
        return;
    if (pid != cl.pid || born != cl.born)
        forget(pid, born); /* another stack process: one new attempt */
    if (cl.phase == FIND) {
        char file[512];
        if (!mapped(&cl.base, file, sizeof file))
            off("map");
        else
            hash_start(file);
    }
    if (cl.phase == HASH) {
        int status;
        pid_t done = waitpid(cl.helper, &status, WNOHANG);
        if (!done || (done < 0 && errno == EINTR))
            return;
        cl.helper = 0;
        if (done > 0 && WIFEXITED(status) && !WEXITSTATUS(status))
            memory_open();
        else
            off("hash");
    }
    if (cl.phase == READ) {
        struct tuple t;
        struct acl_now a;
        int64_t now = wpp_now_ms();
        int got = look(&t, &a);
        if (got < 0)
            off("read");
        else if (!got) {
            cl.acl.valid = 0;
            if (cl.odd && now - cl.seen_at <= CONFIRM_MS)
                off("range");
            cl.odd = 1;
            cl.have_seen = 0;
            cl.seen_at = now;
        } else {
            a.pid = cl.pid;
            a.born = cl.born;
            a.at = now;
            if (a.valid)
                cl.acl = a;
            else
                cl.acl.valid = 0;
            int same = !cl.odd && cl.have_seen && now - cl.seen_at <= CONFIRM_MS && !memcmp(&t, &cl.seen, sizeof t);
            cl.odd = 0;
            cl.seen = t;
            cl.have_seen = 1;
            cl.seen_at = now;
            if (same && (!cl.have_written || memcmp(&t, &cl.written, sizeof t))) {
                int link = t.state == CONNECTED && cl.have_written && cl.written.state == CONNECTED;
                if (!link)
                    cl.link_rows = 0;
                if (cl.link_rows < LINK_ROWS && row(&t)) {
                    cl.written = t;
                    cl.have_written = 1;
                    cl.link_rows += t.state == CONNECTED;
                }
            }
        }
    }
    if (cl.phase == OFF && cl.why && note("call_link n/a why=%s", cl.why))
        cl.why = NULL;
}
