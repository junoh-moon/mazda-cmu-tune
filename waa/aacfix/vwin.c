/* vwin: the video window of the stock aap_service (NA 74.00.324A only), part of libwaa-aacfix.so (preloaded
 * only in wireless starts). Contract: README.md "Video window".
 *
 * Android Auto lets the phone keep at most max_unacked video frames unacknowledged; the receiver sends the
 * value in its media Config (0x8003, field 2) when the phone sets up the video channel. The stock receiver
 * stores 4 in CCVideoSink::cc_videosink_init: `mov r3,#4; str r3,[r1,#28]` at 0x400a0 (r1 = the VideoSink,
 * whose +28 MediaSinkBase::sendConfig (0x179a98) reads into Config::set_max_unacked). The setter is a local
 * symbol, so the value is changed where it is stored: the immediate of that one instruction.
 *
 * The constructor (before main, single-threaded) does all of it once per process:
 *   1. not aap_service (/proc/self/exe) -> nothing at all, no state;
 *   2. the mode file (MODE, beside stream-mode): a private regular file of this uid (not a symlink, not
 *      writable by group or others, at most 64 bytes) whose first line is an integer MIN..MAX -> that window;
 *      "stock" -> state "stock why=stock"; absent -> "stock why=absent"; anything else -> "stock why=invalid";
 *   3. the executable must be the pinned build, mapped where it was linked: the main program's first PT_LOAD
 *      at 0x8000, R+X, file size 0x1e3668, load bias 0 (an ET_EXEC; a PIE would have a bias), the entry
 *      0x16d10 in its ELF header, and the 32 bytes 0x40094..0x400b3 (FP) exactly -> else "mismatch";
 *   4. the word at 0x400a0 (ARM mode: every instruction of this function is a 4-byte A32 word, the
 *      executable has no Thumb code there) becomes `mov r3,#<n>` (0xe3a03000 | n): mprotect of its page to
 *      RWX, one aligned 32-bit store, back to R+X, __clear_cache over the word -> "window=<n>";
 *      a failed mprotect -> "error why=mprotect" with nothing changed; a failed restore -> the old word is
 *      written back, "error why=restore".
 * State: /tmp/waa-aac/vwin, one line "<state> [why=<..>|at=<..>] pid=<pid>", replaced by rename. The patched
 * start never changes again; the daemon judges the session and may write "stock" for the NEXT start. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define MODE "/data_persist/mx5-aa-dr/waa/video-window"
#define DIR "/tmp/waa-aac"
#define EXE "/usr/bin/aap_service"
#define VWIN_MIN 4  /* the stock value */
#define VWIN_MAX 12 /* README.md "Video window": the bound and why */
#define AT 0x400a0u
#define FP_AT 0x40094u
static const uint32_t FP[8] = {
    0xe5943018, /* ldr r3,[r4,#24] */
    0xe594100c, /* ldr r1,[r4,#12]   r1 = the VideoSink */
    0xe3530000, /* cmp r3,#0 */
    0xe3a03004, /* mov r3,#4         <- AT: the window */
    0xe581301c, /* str r3,[r1,#28]   VideoSink max_unacked */
    0xe3a03003, /* mov r3,#3 */
    0xe5813014, /* str r3,[r1,#20]   VideoSink codec type (H264_BP; read by VideoSink::addDiscoveryInfo) */
    0x0a000026, /* beq 0x40150 */
};

static void publish(const char *line)
{
    struct stat st;
    char b[96];
    if (mkdir(DIR, 0700) && errno != EEXIST) return;
    if (lstat(DIR, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) return;
    int n = snprintf(b, sizeof b, "%s pid=%d\n", line, (int)getpid());
    int fd = open(DIR "/vwin.tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return;
    int ok = write(fd, b, (size_t)n) == n;
    close(fd);
    if (!ok || rename(DIR "/vwin.tmp", DIR "/vwin")) unlink(DIR "/vwin.tmp");
}

/* the window the mode file asks for; 0 with *why set when the start stays stock */
static unsigned wanted(const char **why)
{
    char b[65];
    struct stat st;
    int fd = open(MODE, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { *why = errno == ENOENT ? "absent" : "invalid"; return 0; }
    ssize_t n = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 022) &&
                st.st_size <= 64 ? read(fd, b, sizeof b - 1) : -1;
    close(fd);
    *why = "invalid";
    if (n <= 0) return 0;
    b[n] = 0;
    b[strcspn(b, "\n")] = 0;
    if (!strcmp(b, "stock")) { *why = "stock"; return 0; }
    unsigned v = 0;
    for (const char *p = b; *p; p++) {
        if (*p < '0' || *p > '9' || v > VWIN_MAX) return 0;
        v = v * 10 + (unsigned)(*p - '0');
    }
    return b[0] && v >= VWIN_MIN && v <= VWIN_MAX ? v : 0;
}

static int is_exe(void)
{
    char p[sizeof EXE + 1];
    ssize_t n = readlink("/proc/self/exe", p, sizeof p);
    return n == (ssize_t)strlen(EXE) && !memcmp(p, EXE, (size_t)n);
}

/* dl_iterate_phdr lists the main program first: its first PT_LOAD is the pinned text mapping */
static int first_object(struct dl_phdr_info *i, size_t size, void *ok)
{
    (void)size;
    for (int k = 0; k < i->dlpi_phnum; k++) {
        const ElfW(Phdr) *h = &i->dlpi_phdr[k];
        if (h->p_type != PT_LOAD) continue;
        *(int *)ok = i->dlpi_addr == 0 && h->p_vaddr == 0x8000 && h->p_offset == 0 && h->p_filesz == 0x1e3668 &&
                     (h->p_flags & (PF_R | PF_W | PF_X)) == (PF_R | PF_X);
        break;
    }
    return 1; /* the first object only */
}

__attribute__((constructor)) static void vwin(void)
{
    int e = errno;
    const char *why = 0;
    if (!is_exe()) goto out;
    unsigned v = wanted(&why);
    char line[64];
    if (!v) {
        snprintf(line, sizeof line, "stock why=%s", why);
        publish(line);
        goto out;
    }
    int same = 0;
    dl_iterate_phdr(first_object, &same);
    const ElfW(Ehdr) *eh = (const ElfW(Ehdr) *)0x8000;
    const volatile uint32_t *fp = (const volatile uint32_t *)FP_AT;
    same = same && eh->e_type == ET_EXEC && eh->e_entry == 0x16d10; /* only read once the mapping is known */
    for (unsigned k = 0; same && k < sizeof FP / sizeof *FP; k++) same = fp[k] == FP[k];
    if (!same) {
        publish("mismatch at=0x400a0");
        goto out;
    }
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t page = AT & ~(uintptr_t)(pg - 1);
    volatile uint32_t *w = (volatile uint32_t *)AT;
    const uint32_t old = FP[3], now = 0xe3a03000u | v;
    if (mprotect((void *)page, (size_t)pg, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        publish("error why=mprotect");
        goto out;
    }
    *w = now;
    if (mprotect((void *)page, (size_t)pg, PROT_READ | PROT_EXEC)) {
        *w = old; /* still writable: leave the stock word */
        __builtin___clear_cache((char *)AT, (char *)AT + 4);
        publish("error why=restore");
        goto out;
    }
    __builtin___clear_cache((char *)AT, (char *)AT + 4);
    snprintf(line, sizeof line, "window=%u", v);
    publish(line);
out:
    errno = e;
}
