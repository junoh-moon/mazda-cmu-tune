/* The daemon's reader of the hands-free voice link (daemon/calllink.c) against a constructed /proc tree:
   <WAA_PROC>/<pid>/maps and a sparse <pid>/mem that holds the slot at the address the maps line gives.
   No Bluetooth stack here (tests/daemon/calllink_stack.c runs the same reader beside the stock ARM one).
   The pinned hash is the stock library's, which this host test does not have: the fixture's library
   directory "good" hashes to the pin (--wrap=waa_sha256_file), every other file to its real hash.
   Every pread64 of the reader is recorded (--wrap=pread64): how many a tick costs and which bytes it
   never touches. The clock is the test's.
   "rows": the production rows of one call, for the writer budget (tests/daemon/test_storage.py). */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include "../../shim/sha256.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
#define CHECK(name, cond) do { if (cond) { passed++; printf("ok   %s\n", name); } \
    else { failed++; printf("FAIL %s (line %d)\n", name, __LINE__); } } while (0)

extern const char calllink_pin[65];

/* ---- the daemon's services calllink.c uses */
static char rows[64][400];
static int nrows, refuse;
int note(const char *fmt, ...)
{
    if (refuse)
        return 0; /* the writer's budget refused the row */
    va_list ap;
    va_start(ap, fmt);
    if (nrows < 64)
        vsnprintf(rows[nrows++], sizeof rows[0], fmt, ap);
    va_end(ap);
    return 1;
}
const char *setting(const char *name, const char *fallback)
{
    const char *v = getenv(name);
    return v && *v ? v : fallback;
}
static int64_t now_ms = 100000;
int64_t wpp_now_ms(void) { return now_ms; }
void close_inherited(int keep) { (void)keep; }

int __real_waa_sha256_file(const char *path, char hex[65]);
int __wrap_waa_sha256_file(const char *path, char hex[65]);
int __wrap_waa_sha256_file(const char *path, char hex[65])
{
    if (!__real_waa_sha256_file(path, hex))
        return 0;
    if (strstr(path, "/good/"))
        memcpy(hex, calllink_pin, 65);
    return 1;
}

/* every read of the stack's memory: offset and length */
static struct { long long at; size_t n; } reads[4096];
static unsigned nreads;
ssize_t __real_pread64(int fd, void *buf, size_t n, off64_t at);
ssize_t __wrap_pread64(int fd, void *buf, size_t n, off64_t at);
ssize_t __wrap_pread64(int fd, void *buf, size_t n, off64_t at)
{
    if (nreads < 4096) {
        reads[nreads].at = at;
        reads[nreads++].n = n;
    }
    return __real_pread64(fd, buf, n, at);
}

/* ---- the constructed stack process */
enum { BASE = 0x40a00000, CTX = 0x214ba8, SLOT = CTX + 0x274, ACL = CTX + 0x2ec, ACL_SIZE = 0x230 };
static char root[256];
static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f || fputs(text, f) < 0 || fclose(f))
        abort();
}
static void poke(long pid, long long at, const void *data, size_t n)
{
    char path[400];
    snprintf(path, sizeof path, "%s/proc/%ld/mem", root, pid);
    int fd = open(path, O_WRONLY | O_CREAT, 0600);
    if (fd < 0 || pwrite(fd, data, n, BASE + at) != (ssize_t)n || close(fd))
        abort();
}
static void poke8(long pid, long long at, unsigned v) { unsigned char b = (unsigned char)v; poke(pid, at, &b, 1); }
static void poke16(long pid, long long at, unsigned v) { unsigned char b[2] = {v & 255, v >> 8}; poke(pid, at, b, 2); }
static void poke32(long pid, long long at, unsigned long v)
{
    unsigned char b[4] = {v & 255, v >> 8 & 255, v >> 16 & 255, v >> 24};
    poke(pid, at, b, 4);
}
/* A process with the library mapped at BASE: its executable first, then the library's text and data. */
static void process(long pid, const char *library)
{
    char path[400], maps[1200];
    snprintf(path, sizeof path, "%s/proc/%ld", root, pid);
    mkdir(path, 0700);
    snprintf(maps, sizeof maps,
             "00008000-00064000 r-xp 00000000 b3:01 1337       /jci/bds/bds\n"
             "%08x-%08x r-xp 00000000 b3:01 4242       %s/%s/libbluego.so\n"
             "%08x-%08x rw-p 001c8000 b3:01 4242       %s/%s/libbluego.so\n"
             "7e8ed000-7e90e000 rw-p 00000000 00:00 0          [stack]\n",
             BASE, BASE + 0x1c8000, root, library, BASE + 0x1c8000, BASE + 0x58e000, root, library);
    snprintf(path, sizeof path, "%s/proc/%ld/maps", root, pid);
    write_file(path, maps);
    poke(pid, 0, "\177ELF", 4);
    poke8(pid, ACL + 7 * ACL_SIZE, 0); /* the file reaches past the last entry: an idle stack reads as zeros */
}
/* The slot as the stock handlers leave it (calllink_stack.c): state, handle, the ACL entry, the type, what the
   car asked for, and interval and window. The bytes after them and the entry's first bytes stand for the
   request's address and device class, which the reader must never fetch. */
static void link_set(long pid, unsigned state, unsigned entry, unsigned type, unsigned interval, unsigned window,
                     unsigned latency, unsigned effort, unsigned packets)
{
    poke16(pid, SLOT + 0x16, state == 3 ? 0x0141 : 0x0852);
    poke32(pid, SLOT + 0x18, BASE + ACL + entry * ACL_SIZE);
    poke8(pid, SLOT + 0x1c, type);
    poke16(pid, SLOT + 0x2c, latency);
    poke8(pid, SLOT + 0x30, effort);
    poke16(pid, SLOT + 0x32, packets);
    poke8(pid, SLOT + 0x68, interval);
    poke8(pid, SLOT + 0x69, window);
    poke(pid, SLOT + 0x6a, "\xa6\xc1\xc2\xc3", 4);
    poke(pid, ACL + entry * ACL_SIZE + 0x13, "\xa1\xa2\xa3\xa4\xa5\xa6", 6);
    poke8(pid, SLOT + 0x14, state);
    poke8(pid, ACL + entry * ACL_SIZE + 0x26, state);
}
static void acl_set(long pid, unsigned entry, unsigned role, unsigned mode)
{
    poke8(pid, ACL + entry * ACL_SIZE + 0x1a, role);
    poke8(pid, ACL + entry * ACL_SIZE + 0x1b, mode);
}
static void acl_state(long pid, unsigned entry, unsigned state)
{
    poke8(pid, ACL + entry * ACL_SIZE + 0x26, state);
}

static void tick(long pid)
{
    now_ms += 1000;
    calllink_tick(pid, 77);
}
/* The library's hash is computed by a forked child: tick until the reader has read the stack's memory. */
static void ready(long pid)
{
    unsigned before = nreads;
    int rows_before = nrows;
    for (int i = 0; i < 400 && nreads == before && nrows == rows_before; i++) {
        tick(pid);
        if (nreads == before && nrows == rows_before)
            usleep(10000);
    }
}
static int row_is(int i, const char *want) { return i < nrows && !strcmp(rows[i], want); }
static void show(void)
{
    for (int i = 0; i < nrows; i++)
        printf("     row %d: %s\n", i, rows[i]);
}

/* The ACL view the sniff guard consumes: every connected entry, not only the voice link's. */
static void acl_case(void)
{
    long pid = 1500;
    struct acl_now a;
    nrows = 0;
    process(pid, "good");
    ready(pid);
    tick(pid);
    calllink_acl(&a);
    CHECK("idle ACL: no link", a.valid && !a.links && !a.busy && a.voice == 0);
    acl_set(pid, 2, 1, 2);
    link_set(pid, 3, 2, 2, 12, 2, 12, 2, 0x038d);
    tick(pid);
    calllink_acl(&a);
    CHECK("one connected ACL link: role and mode", a.valid && a.links == 1 && !a.busy && a.role == 1 && a.mode == 2 && a.voice == 3);
    acl_set(pid, 2, 0, 0);
    tick(pid);
    calllink_acl(&a);
    CHECK("an ACL mode change is seen on the next sample", a.valid && a.links == 1 && a.role == 0 && a.mode == 0);
    acl_state(pid, 4, 3);
    acl_set(pid, 4, 0, 0);
    tick(pid);
    calllink_acl(&a);
    CHECK("a second connected ACL link is counted and hides the single-link role/mode",
          a.valid && a.links == 2 && !a.busy && a.role == -1 && a.mode == -1);
    acl_state(pid, 4, 2);
    tick(pid);
    calllink_acl(&a);
    CHECK("a pending ACL connection is busy, not a link", a.valid && a.links == 1 && a.busy == 1);
    acl_state(pid, 4, 0);
    acl_state(pid, 2, 0);
    tick(pid);
    calllink_acl(&a);
    CHECK("a disconnected link frees the ACL guard", a.valid && a.links == 0 && !a.busy && a.mode == -1 && a.role == -1);
    link_set(pid, 0, 2, 2, 12, 2, 12, 2, 0x038d);
    acl_state(pid, 3, 3);
    acl_set(pid, 3, 9, 0);
    tick(pid);
    tick(pid);
    calllink_acl(&a);
    CHECK("a bad non-voice single link clears only the ACL snapshot", !a.valid && !(nrows && strstr(rows[nrows - 1], "n/a")));
    acl_state(pid, 3, 0);
    link_set(pid, 3, 2, 2, 12, 2, 12, 2, 0x038d);
    tick(pid);
    tick(pid);
    calllink_acl(&a);
    CHECK("the voice-link log still reads after a bad non-voice role", a.valid && a.links == 1 && a.role == 0 && a.mode == 0);
}

static void call_case(void)
{
    long pid = 1913;
    nrows = 0;
    process(pid, "good");
    ready(pid);
    CHECK("no row from the first read alone", nrows == 0);
    tick(pid);
    CHECK("an idle stack: one row once two reads agree", nrows == 1 && row_is(0, "call_link st=0"));
    for (int i = 0; i < 5; i++)
        tick(pid);
    CHECK("an unchanged idle stack writes nothing more", nrows == 1);
    acl_set(pid, 2, 0, 0);
    link_set(pid, 3, 2, 2, 12, 2, 12, 2, 0x038d);
    tick(pid);
    CHECK("a link seen once is not journaled", nrows == 1);
    tick(pid);
    CHECK("connected: the tuple in force", nrows == 2 &&
          row_is(1, "call_link st=3 lt=2 ti=12 w=2 lat=12 eff=2 pk=038d role=0 mode=0"));
    for (int i = 0; i < 30; i++)
        tick(pid);
    CHECK("a steady call writes nothing more", nrows == 2);
    link_set(pid, 3, 2, 2, 12, 4, 12, 2, 0x038d); /* the stack processed a "changed" event */
    tick(pid);
    tick(pid);
    CHECK("a changed tuple is one row", nrows == 3 &&
          row_is(2, "call_link st=3 lt=2 ti=12 w=4 lat=12 eff=2 pk=038d role=0 mode=0"));
    acl_set(pid, 2, 1, 2);
    tick(pid);
    tick(pid);
    CHECK("role and mode of the link's own ACL entry", nrows == 4 &&
          row_is(3, "call_link st=3 lt=2 ti=12 w=4 lat=12 eff=2 pk=038d role=1 mode=2"));
    link_set(pid, 0, 2, 2, 12, 4, 12, 2, 0x038d);
    tick(pid);
    tick(pid);
    CHECK("disconnected: the state alone, the stale tuple is not repeated", nrows == 5 && row_is(4, "call_link st=0"));
    if (failed)
        show();
}

static void unequal_case(void)
{
    long pid = 2001;
    nrows = 0;
    process(pid, "good");
    ready(pid);
    tick(pid);
    acl_set(pid, 0, 0, 0);
    for (int i = 0; i < 6; i++) { /* the tuple differs at every look */
        link_set(pid, 3, 0, 2, 12, i & 1 ? 2 : 4, 12, 2, 0x038d);
        tick(pid);
    }
    CHECK("unequal consecutive reads are not journaled", nrows == 1 && row_is(0, "call_link st=0"));
    tick(pid);
    CHECK("the first two equal reads are", nrows == 2 && strstr(rows[1], " w=2 "));
    /* equal values across a pause in the ticks (between two sessions) are not consecutive reads */
    link_set(pid, 3, 0, 2, 6, 2, 12, 2, 0x038d);
    tick(pid);
    now_ms += 60000;
    tick(pid);
    CHECK("reads a minute apart do not confirm each other", nrows == 2);
    tick(pid);
    CHECK("the next second does", nrows == 3 && strstr(rows[2], " ti=6 w=2 "));
    /* one look that caught the stack between two stores must not end the reading */
    poke8(pid, SLOT + 0x14, 0x55);
    tick(pid);
    poke8(pid, SLOT + 0x14, 3);
    tick(pid);
    tick(pid);
    CHECK("one look at values that cannot be ends nothing", nrows == 3);
}

static void refused_case(const char *name, const char *library, const char *why, int state)
{
    static long pid = 3000;
    char want[80], check[160];
    pid++;
    nrows = 0;
    process(pid, library);
    if (!strcmp(name, "not mapped")) {
        char path[400];
        snprintf(path, sizeof path, "%s/proc/%ld/maps", root, pid);
        write_file(path, "00008000-00064000 r-xp 00000000 b3:01 1337       /jci/bds/bds\n"
                         "40a00000-40b00000 r-xp 00000000 b3:01 4243       /jci/lib/libjcibds.so\n"
                         "40c00000-40d00000 r-xp 00001000 b3:01 4242       /jci/lib/libbluego.so\n");
    }
    if (!strcmp(name, "no header"))
        poke(pid, 0, "\0\0\0\0", 4);
    if (!strcmp(name, "short")) {
        char path[400];
        snprintf(path, sizeof path, "%s/proc/%ld/mem", root, pid);
        if (truncate(path, BASE + SLOT + 0x20))
            abort();
    }
    if (state >= 0) {
        acl_set(pid, 0, 0, 0);
        link_set(pid, 3, 0, 2, 12, 2, 12, 2, 0x038d);
        if (!strcmp(name, "state"))
            poke8(pid, SLOT + 0x14, 0x55);
        if (!strcmp(name, "type"))
            poke8(pid, SLOT + 0x1c, 7);
        if (!strcmp(name, "entry"))
            poke32(pid, SLOT + 0x18, BASE + ACL + 3 * ACL_SIZE + 4);
        if (!strcmp(name, "past the table")) { /* aligned, readable, role and mode in range: only the bounds refuse it */
            poke32(pid, SLOT + 0x18, BASE + ACL + 7 * ACL_SIZE);
            acl_set(pid, 7, 0, 0);
        }
        if (!strcmp(name, "handle"))
            poke16(pid, SLOT + 0x16, 0x1f00);
        if (!strcmp(name, "role"))
            acl_set(pid, 0, 9, 0);
    }
    ready(pid);
    for (int i = 0; i < 3; i++)
        tick(pid);
    snprintf(want, sizeof want, "call_link n/a why=%s", why);
    snprintf(check, sizeof check, "%s: one row %s", name, want);
    CHECK(check, nrows == 1 && row_is(0, want));
    /* nothing after it: a stack that would now read well is not read again */
    unsigned before = nreads;
    process(pid, "good");
    acl_set(pid, 0, 0, 0);
    link_set(pid, 3, 0, 2, 12, 2, 12, 2, 0x038d);
    for (int i = 0; i < 5; i++) {
        tick(pid);
        usleep(2000);
    }
    snprintf(check, sizeof check, "%s: no further reads and rows for this stack", name);
    CHECK(check, nreads == before && nrows == 1);
    if (nrows != 1)
        show();
}

static void gone_case(void)
{
    long pid = 4001;
    char path[400];
    nrows = 0;
    process(pid, "good");
    ready(pid);
    tick(pid);
    CHECK("gone: the stack was being read", nrows == 1 && row_is(0, "call_link st=0"));
    snprintf(path, sizeof path, "%s/proc/%ld/mem", root, pid);
    if (truncate(path, 0)) /* an exited process: its memory reads as nothing */
        abort();
    tick(pid);
    tick(pid);
    tick(pid);
    CHECK("gone: one n/a row, then silence", nrows == 2 && row_is(1, "call_link n/a why=read"));
    /* the stack restarted: another pid (and start time) is a new attempt */
    long next = 4002;
    process(next, "good");
    acl_set(next, 1, 0, 0);
    link_set(next, 3, 1, 2, 12, 2, 12, 2, 0x038d);
    ready(next);
    tick(next);
    CHECK("restarted: the new stack process is read", nrows == 3 &&
          row_is(2, "call_link st=3 lt=2 ti=12 w=2 lat=12 eff=2 pk=038d role=0 mode=0"));
    /* a stack replaced while its library is still being hashed: the helper does not outlive the change */
    process(4003, "good");
    process(4004, "good");
    tick(4003);
    ready(4004);
    tick(4004);
    CHECK("replaced during the hash: the newer stack is read", nrows == 4 && row_is(3, "call_link st=0"));
    usleep(50000);
    errno = 0;
    CHECK("no helper process is left behind", waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    nrows = 0;
    calllink_tick(0, 0);
    CHECK("no stack known: nothing is read or written", nrows == 0);
}

static void fields_case(void)
{
    long pid = 5001;
    nrows = 0;
    process(pid, "good");
    ready(pid);
    tick(pid);
    acl_set(pid, 6, 1, 0);
    unsigned plain = nreads;
    link_set(pid, 3, 6, 0, 0xa4, 0xa5, 7, 0, 0x03c5); /* plain SCO: the two bytes are not interval and window */
    tick(pid);
    tick(pid);
    CHECK("a plain SCO link has no interval and window", nrows == 2 &&
          row_is(1, "call_link st=3 lt=0 lat=7 eff=0 pk=03c5 role=1 mode=0"));
    int fetched = 0;
    for (unsigned i = plain; i < nreads; i++)
        fetched |= reads[i].at - BASE < SLOT + 0x6a && reads[i].at - BASE + (long long)reads[i].n > SLOT + 0x68;
    CHECK("a plain SCO link's bytes at the interval's place are not fetched", !fetched && nreads - plain == 18);
    link_set(pid, 3, 6, 2, 1, 0xa5, 12, 2, 0x038d); /* not an eSCO interval: even, window inside it */
    tick(pid);
    tick(pid);
    CHECK("an implausible interval or window is left out", nrows == 3 &&
          row_is(2, "call_link st=3 lt=2 lat=12 eff=2 pk=038d role=1 mode=0"));
    link_set(pid, 2, 6, 2, 0xa4, 0xa5, 12, 2, 0x038d); /* a pending request: the bytes hold the peer's address */
    tick(pid);
    tick(pid);
    CHECK("a state other than connected is the state alone", nrows == 4 && row_is(3, "call_link st=2"));
    /* a row the writer refuses is written at the next tick instead of being lost */
    link_set(pid, 3, 6, 2, 12, 2, 12, 2, 0x038d);
    refuse = 1;
    tick(pid);
    tick(pid);
    tick(pid);
    CHECK("a refused row is not counted as written", nrows == 4);
    refuse = 0;
    tick(pid);
    CHECK("it is written once the writer admits it", nrows == 5 && strstr(rows[4], " ti=12 w=2 "));
    /* a link whose tuple keeps changing cannot flood the journal */
    for (int i = 0; i < 40; i++) {
        acl_set(pid, 6, i & 1, 0);
        tick(pid);
        tick(pid);
    }
    CHECK("at most eight rows for one link", nrows == 5 + 7);
    link_set(pid, 0, 6, 2, 12, 2, 12, 2, 0x038d);
    tick(pid);
    tick(pid);
    CHECK("its end is still written", nrows == 5 + 8 && row_is(12, "call_link st=0"));
}

/* What the reads cost and what they never fetch. */
static void cost_case(void)
{
    long pid = 6001;
    nrows = 0;
    process(pid, "good");
    ready(pid);
    tick(pid);
    unsigned idle = nreads;
    for (int i = 0; i < 10; i++)
        tick(pid);
    CHECK("an idle second costs eight reads", nreads - idle == 80);
    acl_set(pid, 0, 0, 0);
    link_set(pid, 3, 0, 2, 12, 2, 12, 2, 0x038d);
    tick(pid);
    unsigned call = nreads;
    for (int i = 0; i < 10; i++)
        tick(pid);
    CHECK("a second in a call costs ten reads", nreads - call == 100);
    size_t most = 0;
    int private_bytes = 0;
    for (unsigned i = 0; i < nreads; i++) {
        long long a = reads[i].at - BASE, b = a + (long long)reads[i].n;
        if (reads[i].n > most)
            most = reads[i].n;
        private_bytes |= a < SLOT + 0x6e && b > SLOT + 0x6a; /* request bytes kept after interval and window */
        for (unsigned e = 0; e < 7; e++)
            private_bytes |= a < ACL + e * ACL_SIZE + 0x19 && b > ACL + e * ACL_SIZE + 0x13; /* the peer's address */
    }
    CHECK("no read is longer than 32 bytes", most && most <= 32);
    CHECK("no read touches the address bytes of an entry or the bytes after the window", !private_bytes);
    /* interval and window are fetched only while the link is a connected eSCO one */
    link_set(pid, 2, 0, 2, 0xa4, 0xa5, 12, 2, 0x038d);
    tick(pid);
    unsigned pending = nreads;
    for (int i = 0; i < 5; i++)
        tick(pid);
    int fetched = 0;
    for (unsigned i = pending; i < nreads; i++)
        fetched |= reads[i].at - BASE < SLOT + 0x6a && reads[i].at - BASE + (long long)reads[i].n > SLOT + 0x68;
    CHECK("a pending request's bytes at the interval's place are not fetched", !fetched && nreads - pending == 40);
}

static int rows_mode(void)
{
    long pid = 7001;
    process(pid, "good");
    ready(pid);
    tick(pid);
    acl_set(pid, 0, 1, 2);
    link_set(pid, 3, 0, 2, 254, 254, 65535, 255, 0xffff); /* the widest row */
    tick(pid);
    tick(pid);
    link_set(pid, 3, 0, 2, 12, 4, 12, 2, 0x038d);
    tick(pid);
    tick(pid);
    link_set(pid, 0, 0, 2, 12, 4, 12, 2, 0x038d);
    tick(pid);
    tick(pid);
    for (int i = 0; i < nrows; i++)
        puts(rows[i]);
    return nrows == 4 ? 0 : 1;
}

int main(int argc, char **argv)
{
    char path[400];
    snprintf(root, sizeof root, "/tmp/calllink-test-XXXXXX");
    if (!mkdtemp(root))
        abort();
    snprintf(path, sizeof path, "%s/proc", root);
    mkdir(path, 0700);
    setenv("WAA_PROC", path, 1);
    for (const char *const *d = (const char *const[]){"good", "other", NULL}; *d; d++) {
        snprintf(path, sizeof path, "%s/%s", root, *d);
        mkdir(path, 0700);
        snprintf(path, sizeof path, "%s/%s/libbluego.so", root, *d);
        write_file(path, *d);
    }
    int rc;
    if (argc > 1 && !strcmp(argv[1], "rows"))
        rc = rows_mode();
    else {
        call_case();
        acl_case();
        unequal_case();
        refused_case("another library", "other", "hash", -1);
        refused_case("unreadable library", "missing", "hash", -1);
        refused_case("not mapped", "good", "map", -1);
        refused_case("no header", "good", "map", -1);
        refused_case("short", "good", "read", -1);
        refused_case("state", "good", "range", 3);
        refused_case("type", "good", "range", 3);
        refused_case("entry", "good", "range", 3);
        refused_case("past the table", "good", "range", 3);
        refused_case("handle", "good", "range", 3);
        refused_case("role", "good", "range", 3);
        gone_case();
        fields_case();
        cost_case();
        printf("%d passed, %d failed\n", passed, failed);
        rc = failed ? 1 : 0;
    }
    snprintf(path, sizeof path, "rm -rf '%s'", root);
    if (system(path)) {}
    return rc;
}
