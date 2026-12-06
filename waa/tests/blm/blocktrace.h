/* Test only, included by peer_stubs.c. Records, per thread, the blocking call it is currently in
 * (lock, condition, semaphore, poll/select/read/msgrcv, libdbus blocking calls), with the caller's
 * return address and the mutex owner, without any syscall on the fast path (a sequence number marks
 * progress). When the BLM worker misses its ping for 5 s the watchdog prints every thread that has
 * stayed inside the same call for at least one sampling interval:
 *   PEER block tid=<tid> role=<worker|service|other> d=<depth> op=<call> obj=<p> owner=<tid> from <dso+off> (<sym>)
 * This is the in-guest substitute for a debugger (PRoot already ptraces the qemu-user process). */
#include <poll.h>
#include <semaphore.h>
#include <sys/select.h>

enum { BT_MUTEX = 1, BT_COND, BT_CONDT, BT_SEM, BT_POLL, BT_SELECT, BT_READ, BT_MSGRCV, BT_DBUS_SWRB,
       BT_DBUS_PEND, BT_DBUS_MATCH, BT_DBUS_FLUSH };
static const char *const bt_name[] = {"", "pthread_mutex_lock", "pthread_cond_wait", "pthread_cond_timedwait",
    "sem_wait", "poll", "select", "read", "msgrcv", "dbus_connection_send_with_reply_and_block",
    "dbus_pending_call_block", "dbus_bus_add_match", "dbus_connection_flush"};
#define BT_THREADS 96
#define BT_DEPTH 4
struct bt_op { volatile int code; void *volatile obj; void *volatile ra; volatile long arg; };
struct bt_thread { volatile long tid; volatile int depth; volatile unsigned seq; volatile int provoke_next;
                   struct bt_op op[BT_DEPTH]; };
static struct bt_thread bt_tab[BT_THREADS];
static volatile int bt_n;
static __thread struct bt_thread *bt_me;
static volatile long bt_worker_tid, bt_service_tid;
static struct bt_thread *bt_self(void)
{
    if (!bt_me) {
        int i = __sync_fetch_and_add(&bt_n, 1);
        if (i >= BT_THREADS) return 0;
        bt_tab[i].tid = syscall(SYS_gettid);
        bt_me = &bt_tab[i];
    }
    return bt_me;
}
static int bt_enter(int code, void *obj, long arg, void *ra)
{
    struct bt_thread *t = bt_self();
    if (!t) return -1;
    int d = t->depth;
    if (d < BT_DEPTH) { t->op[d].code = code; t->op[d].obj = obj; t->op[d].ra = ra; t->op[d].arg = arg; }
    t->seq++;
    t->depth = d + 1;
    return d;
}
static void bt_leave(int d)
{
    if (d < 0 || !bt_me) return;
    bt_me->depth = d;
    bt_me->seq++;
}
static void bt_io_note(int op, int fd, long n, void *ra);
#define BT_REAL(type, name, args) \
    static type (*real_)args; \
    if (!real_) real_ = (type (*)args)dlsym(RTLD_NEXT, name)

/* Experiments only (stalls/NOTES.md): WAA_BT_PROVOKE=<ms> delays every lock a thread takes while it is
 * inside dbus_pending_call_block but not yet in its poll, i.e. widens the window between libdbus's
 * flush of the request and its blocking read, so that another thread can read the reply first. */
static int bt_provoke_ms = -1;
EXPORT int pthread_mutex_lock(pthread_mutex_t *m)
{
    BT_REAL(int, "pthread_mutex_lock", (pthread_mutex_t *));
    if (bt_provoke_ms < 0) { const char *e = getenv("WAA_BT_PROVOKE"); bt_provoke_ms = e ? atoi(e) : 0; }
    if (bt_provoke_ms && bt_me && bt_me->depth > 0 && bt_me->depth <= BT_DEPTH &&
        bt_me->op[bt_me->depth - 1].code == BT_DBUS_PEND)
        usleep((useconds_t)bt_provoke_ms * 1000);
    if (bt_me && bt_me->provoke_next) { /* WAA_BT_PROVOKE_AFTER_SEND: first lock after a blocking call's send */
        int ms = bt_me->provoke_next;
        bt_me->provoke_next = 0;
        usleep((useconds_t)ms * 1000);
    }
    int d = bt_enter(BT_MUTEX, m, 0, __builtin_return_address(0));
    int r = real_(m);
    bt_leave(d);
    return r;
}
EXPORT int pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m)
{
    BT_REAL(int, "pthread_cond_wait", (pthread_cond_t *, pthread_mutex_t *));
    int d = bt_enter(BT_COND, c, (long)m, __builtin_return_address(0));
    int r = real_(c, m);
    bt_leave(d);
    return r;
}
EXPORT int pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *ts)
{
    BT_REAL(int, "pthread_cond_timedwait", (pthread_cond_t *, pthread_mutex_t *, const struct timespec *));
    int d = bt_enter(BT_CONDT, c, (long)m, __builtin_return_address(0));
    int r = real_(c, m, ts);
    bt_leave(d);
    return r;
}
EXPORT int sem_wait(sem_t *s)
{
    BT_REAL(int, "sem_wait", (sem_t *));
    int d = bt_enter(BT_SEM, s, 0, __builtin_return_address(0));
    int r = real_(s);
    bt_leave(d);
    return r;
}
EXPORT int poll(struct pollfd *f, nfds_t n, int to)
{
    BT_REAL(int, "poll", (struct pollfd *, nfds_t, int));
    int d = bt_enter(BT_POLL, (void *)(intptr_t)to, n ? f[0].fd : -1, __builtin_return_address(0)); /* obj=timeout, arg=fd */
    int r = real_(f, n, to);
    bt_leave(d);
    return r;
}
EXPORT int select(int n, fd_set *r_, fd_set *w, fd_set *e, struct timeval *tv)
{
    BT_REAL(int, "select", (int, fd_set *, fd_set *, fd_set *, struct timeval *));
    int d = bt_enter(BT_SELECT, 0, n, __builtin_return_address(0));
    int r = real_(n, r_, w, e, tv);
    bt_leave(d);
    return r;
}
EXPORT ssize_t read(int fd, void *b, size_t n)
{
    BT_REAL(ssize_t, "read", (int, void *, size_t));
    int d = bt_enter(BT_READ, b, fd, __builtin_return_address(0));
    ssize_t r = real_(fd, b, n);
    bt_leave(d);
    if (r > 0 && fd > 2) { int e = errno; struct stat st; if (!fstat(fd, &st) && S_ISSOCK(st.st_mode)) bt_io_note('r', fd, r, __builtin_return_address(0)); errno = e; }
    return r;
}
EXPORT ssize_t msgrcv(int id, void *m, size_t sz, long type, int fl)
{
    BT_REAL(ssize_t, "msgrcv", (int, void *, size_t, long, int));
    int d = bt_enter(BT_MSGRCV, m, id, __builtin_return_address(0));
    ssize_t r = real_(id, m, sz, type, fl);
    bt_leave(d);
    return r;
}
/* I/O ring: who moved bytes on which fd, when (dumped for the fd a stalled thread polls). */
#include <sys/socket.h>
#include <sys/uio.h>
struct bt_io { long ms, tid; int fd, op; long n; void *ra; };
static struct bt_io bt_ring[1024];
static volatile unsigned bt_ring_w;
static void bt_io_note(int op, int fd, long n, void *ra)
{
    struct timespec t;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
    unsigned i = __sync_fetch_and_add(&bt_ring_w, 1) % 1024;
    bt_ring[i].ms = t.tv_sec * 1000L + t.tv_nsec / 1000000;
    bt_ring[i].tid = bt_me ? bt_me->tid : syscall(SYS_gettid);
    bt_ring[i].fd = fd; bt_ring[i].op = op; bt_ring[i].n = n; bt_ring[i].ra = ra;
}
EXPORT ssize_t recvmsg(int fd, struct msghdr *m, int fl)
{
    BT_REAL(ssize_t, "recvmsg", (int, struct msghdr *, int));
    bt_self();
    ssize_t r = real_(fd, m, fl);
    if (r != -1 || errno != EAGAIN) bt_io_note('r', fd, r, __builtin_return_address(0));
    return r;
}
EXPORT ssize_t sendmsg(int fd, const struct msghdr *m, int fl)
{
    BT_REAL(ssize_t, "sendmsg", (int, const struct msghdr *, int));
    bt_self();
    ssize_t r = real_(fd, m, fl);
    bt_io_note('s', fd, r, __builtin_return_address(0));
    static int after = -1;
    if (after < 0) { const char *e = getenv("WAA_BT_PROVOKE_AFTER_SEND"); after = e ? atoi(e) : 0; }
    if (after && bt_me)
        for (int i = 0; i < bt_me->depth && i < BT_DEPTH; i++)
            if (bt_me->op[i].code == BT_DBUS_SWRB) { bt_me->provoke_next = after; break; }
    return r;
}
EXPORT ssize_t writev(int fd, const struct iovec *v, int n)
{
    BT_REAL(ssize_t, "writev", (int, const struct iovec *, int));
    bt_self();
    ssize_t r = real_(fd, v, n);
    bt_io_note('w', fd, r, __builtin_return_address(0));
    return r;
}
static void bt_where(char *out, size_t n, void *a);
static void bt_io_dump(int fd)
{
    unsigned w = bt_ring_w, from = w > 1024 ? w - 1024 : 0;
    for (unsigned i = from; i < w; i++) {
        struct bt_io *e = &bt_ring[i % 1024];
        if (e->fd == fd) {
            char w[160];
            bt_where(w, sizeof w, e->ra);
            printf("PEER block   io fd=%d @%ld tid=%ld %s %ld from %s\n", fd, e->ms, e->tid,
                   e->op == 'r' ? "recvmsg/read" : e->op == 's' ? "sendmsg" : "writev", e->n, w);
        }
    }
}

/* libdbus is in the BLM's local scope: resolve through its handle */
static void *bt_dbus(const char *n)
{
    void *h = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_NOLOAD);
    return h ? dlsym(h, n) : 0;
}
EXPORT void *dbus_connection_send_with_reply_and_block(void *c, void *msg, int to, void *err)
{
    static void *(*r)(void *, void *, int, void *);
    if (!r) r = (void *(*)(void *, void *, int, void *))bt_dbus("dbus_connection_send_with_reply_and_block");
    int d = bt_enter(BT_DBUS_SWRB, c, to, __builtin_return_address(0));
    void *x = r ? r(c, msg, to, err) : 0;
    bt_leave(d);
    return x;
}
/* Test knob (e2e E11-stock-stall): the outcome of the stock libdbus reply race (stalls/NOTES.md), made
 * deterministic. WAA_BT_STALL_MATCH=<text> arms the first dbus_bus_add_match whose rule contains <text>:
 * its caller then waits WAA_BT_STALL_MS (default 25000 = libdbus's default reply timeout) inside
 * dbus_pending_call_block, recorded as a poll on the connection's socket, before libdbus blocks. The
 * request was already written, so the thread that dispatches the connection reads and completes the reply
 * meanwhile, and libdbus returns at once afterwards: the same thread states, I/O ring and 25 s delay as the
 * race. The race itself cannot be forced (it needs the dispatch thread to pop the reply between the waiter's
 * checks, libdbus 1.6.4 complete_pending_call_and_unlock / the NULL re-block at libdbus+0xc434). */
static volatile int bt_stall_done;
static __thread int bt_stall_fd = -1;
EXPORT void dbus_pending_call_block(void *p)
{
    static void (*r)(void *);
    if (!r) r = (void (*)(void *))bt_dbus("dbus_pending_call_block");
    int d = bt_enter(BT_DBUS_PEND, p, 0, __builtin_return_address(0));
    if (bt_stall_fd >= 0) {
        const char *e = getenv("WAA_BT_STALL_MS");
        int ms = e ? atoi(e) : 25000, fd = bt_stall_fd;
        bt_stall_fd = -1;
        int dp = bt_enter(BT_POLL, (void *)(intptr_t)ms, fd, __builtin_return_address(0));
        struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
        while (nanosleep(&ts, &ts) && errno == EINTR) {}
        bt_leave(dp);
        printf("PEER injected-stall end fd=%d ms=%d\n", fd, ms);
        fflush(stdout);
    }
    if (r) r(p);
    bt_leave(d);
}
EXPORT void dbus_bus_add_match(void *c, const char *rule, void *err)
{
    static void (*r)(void *, const char *, void *);
    if (!r) r = (void (*)(void *, const char *, void *))bt_dbus("dbus_bus_add_match");
    const char *s = getenv("WAA_BT_STALL_MATCH");
    if (s && *s && rule && strstr(rule, s) && __sync_bool_compare_and_swap(&bt_stall_done, 0, 1)) {
        int (*gs)(void *, int *) = (int (*)(void *, int *))bt_dbus("dbus_connection_get_socket");
        int fd = -1;
        if (gs && gs(c, &fd) && fd >= 0) bt_stall_fd = fd;
        printf("PEER injected-stall armed fd=%d rule=%s\n", fd, rule);
        fflush(stdout);
    }
    int d = bt_enter(BT_DBUS_MATCH, c, (long)rule, __builtin_return_address(0));
    if (r) r(c, rule, err);
    bt_leave(d);
}
/* Experiments only: WAA_BT_PROVOKE_DISPATCH=<ms> delays dbus_connection_dispatch (the step that turns a
 * reply already read into the incoming queue into a completed pending call). */
EXPORT int dbus_connection_dispatch(void *c)
{
    static int (*r)(void *);
    static int ms = -1;
    if (!r) r = (int (*)(void *))bt_dbus("dbus_connection_dispatch");
    if (ms < 0) { const char *e = getenv("WAA_BT_PROVOKE_DISPATCH"); ms = e ? atoi(e) : 0; }
    if (ms) usleep((useconds_t)ms * 1000);
    return r ? r(c) : 2;
}
EXPORT void dbus_connection_flush(void *c)
{
    static void (*r)(void *);
    if (!r) r = (void (*)(void *))bt_dbus("dbus_connection_flush");
    int d = bt_enter(BT_DBUS_FLUSH, c, 0, __builtin_return_address(0));
    if (r) r(c);
    bt_leave(d);
}

static void bt_where(char *out, size_t n, void *a)
{
    Dl_info i;
    if (dladdr(a, &i) && i.dli_fname) {
        const char *b = strrchr(i.dli_fname, '/');
        snprintf(out, n, "%s+%#lx (%s)", b ? b + 1 : i.dli_fname, (unsigned long)a - (unsigned long)i.dli_fbase,
                 i.dli_sname ? i.dli_sname : "?");
    } else snprintf(out, n, "%p", a);
}
/* The kernel's view of a socket fd: both TCP rows of the connection with their tx/rx queues
 * (rx on our side = data the peer sent that nobody has read; tx = written but not yet acknowledged). */
static void bt_socket(int fd)
{
    char p[64], l[64];
    snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(p, l, sizeof l - 1);
    if (n <= 0) { printf("PEER block   fd=%d: no link\n", fd); return; }
    l[n] = 0;
    unsigned long ino = 0;
    if (sscanf(l, "socket:[%lu]", &ino) != 1) { printf("PEER block   fd=%d -> %s\n", fd, l); return; }
    FILE *f = fopen("/proc/net/tcp", "r");
    char line[256], mine[64] = "";
    unsigned lport = 0, rport = 0;
    while (f && fgets(line, sizeof line, f)) { /* our row first */
        unsigned long i = 0;
        unsigned la, lp, ra, rp, st, tx, rx;
        if (sscanf(line, " %*u: %X:%X %X:%X %X %X:%X %*X:%*X %*X %*u %*u %lu", &la, &lp, &ra, &rp, &st, &tx, &rx, &i) == 8 &&
            i == ino) {
            lport = lp; rport = rp;
            snprintf(mine, sizeof mine, "local %u -> %u st=%X tx=%u rx=%u", lp, rp, st, tx, rx);
        }
    }
    if (f) rewind(f);
    char peer[64] = "peer row not found";
    while (f && lport && fgets(line, sizeof line, f)) {
        unsigned la, lp, ra, rp, st, tx, rx;
        if (sscanf(line, " %*u: %X:%X %X:%X %X %X:%X", &la, &lp, &ra, &rp, &st, &tx, &rx) == 7 && lp == rport && rp == lport)
            snprintf(peer, sizeof peer, "peer %u -> %u st=%X tx=%u rx=%u", lp, rp, st, tx, rx);
    }
    if (f) fclose(f);
    printf("PEER block   fd=%d socket:[%lu] %s; %s\n", fd, ino, mine[0] ? mine : "not in /proc/net/tcp", peer);
}

/* Two samples 1 s apart: a thread whose sequence did not move is inside the recorded calls. */
static void bt_dump(const char *why)
{
    static unsigned seq0[BT_THREADS];
    int n = bt_n < BT_THREADS ? bt_n : BT_THREADS;
    for (int i = 0; i < n; i++) seq0[i] = bt_tab[i].seq;
    usleep(1000000);
    printf("PEER block-dump begin (%s) worker=%ld service=%ld threads=%d\n", why, bt_worker_tid, bt_service_tid, n);
    for (int i = 0; i < n; i++) {
        struct bt_thread *t = &bt_tab[i];
        int depth = t->depth;
        if (!depth || t->seq != seq0[i]) continue;
        const char *role = t->tid == bt_worker_tid ? "worker" : t->tid == bt_service_tid ? "service" : "other";
        for (int d = 0; d < depth && d < BT_DEPTH; d++) {
            char w[200];
            bt_where(w, sizeof w, t->op[d].ra);
            long owner = 0;
            if (t->op[d].code == BT_MUTEX) owner = ((volatile int *)t->op[d].obj)[2];
            printf("PEER block tid=%ld role=%s d=%d op=%s obj=%p arg=%#lx owner=%ld from %s\n", t->tid, role, d,
                   t->op[d].code < (int)(sizeof bt_name / sizeof *bt_name) ? bt_name[t->op[d].code] : "?",
                   t->op[d].obj, (unsigned long)t->op[d].arg, owner, w);
            if (t->op[d].code == BT_POLL && t->op[d].arg >= 0) { bt_socket((int)t->op[d].arg); bt_io_dump((int)t->op[d].arg); }
            for (int j = 0; owner && j < n; j++) /* what the lock owner is doing */
                if (bt_tab[j].tid == owner) {
                    int od = bt_tab[j].depth;
                    if (!od) printf("PEER block   owner tid=%ld is in no recorded call\n", owner);
                    for (int k = 0; k < od && k < BT_DEPTH; k++) {
                        char ow[200];
                        bt_where(ow, sizeof ow, bt_tab[j].op[k].ra);
                        printf("PEER block   owner tid=%ld d=%d op=%s obj=%p from %s\n", owner, k,
                               bt_tab[j].op[k].code < (int)(sizeof bt_name / sizeof *bt_name) ? bt_name[bt_tab[j].op[k].code] : "?",
                               bt_tab[j].op[k].obj, ow);
                    }
                }
        }
    }
    printf("PEER block-dump end\n");
    fflush(stdout);
}
