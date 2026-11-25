/* Test only (host, gate case CU): the playout cushion's state machine (waa/aacfix/aacfix.c "the playout cushion",
 * included here) driven on a simulated clock: the units arrive as player.c pushes them, the feeder ticks as cu_main
 * schedules it (one tick at a unit's arrival when it slept, then every CU_TICK_US while units wait) and runs the
 * product's cu_tick, whose hand-offs go into a model of the stock chain (appsrc, queue, a 200 ms alsasink ring that
 * starts once it is full, plus a start latency) and of the media device: either the gate's alsa_pace.c (no ring:
 * a write returns when its frames have played) or the car's dmix chain (128 ms buffer, 32 ms periods: a write
 * returns as soon as it fits). Without the cushion (the build NO_CUSHION: the fallback's direct push) every unit
 * goes into the chain at its arrival. Nothing here depends on the host's timing: the same input gives the same
 * numbers on every run.
 *   host_cush          the checks; prints "CUSH PASS"
 *   host_cush explore  the sweeps behind them (start latency, stalls), no verdict */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static long long g_now_ns = 1000LL * 1000000000LL; /* the simulated CLOCK_MONOTONIC (from 1000 s: act_ms 0 = unset) */
static long sim_syscall(long nr, ...)
{
    va_list ap;
    va_start(ap, nr);
    long a = va_arg(ap, long), b = va_arg(ap, long), c = va_arg(ap, long), d = va_arg(ap, long);
    long e = va_arg(ap, long), f = va_arg(ap, long);
    va_end(ap);
    if (nr == SYS_clock_gettime) {
        struct timespec *t = (struct timespec *)b;
        t->tv_sec = (time_t)(g_now_ns / 1000000000LL);
        t->tv_nsec = (long)(g_now_ns % 1000000000LL);
        return 0;
    }
    return syscall(nr, a, b, c, d, e, f);
}
#define syscall sim_syscall
#include "../../aacfix/aacfix.c"
#undef syscall

/* ---- the model of what lies below the rescue player's push ---- */
enum { RING = 9600, SEG = 480, DMIX_BUF = 6144, DMIX_PERIOD = 1536, MAXU = 8192 };
typedef struct {
    int dmix;            /* 0 the gate's device (alsa_pace.c), 1 the car's dmix chain */
    long long start_ns;  /* the sink's start latency after its ring first held RING frames */
    int direct;          /* 1 no cushion: every unit into the chain at its arrival */
    long long first_ns;  /* ... and at the earliest this long after the first buffer reached it */
    long long freeze_at, freeze_ns; /* the whole process paused (ns after the first unit; 0 none): no arrival, tick or
                                     * sink write runs; the dmix hardware plays on, alsa_pace.c catches up after it */
} model_t;
static struct {
    model_t m;
    /* the stock chain: frames handed and not yet written to the device, as runs of (frames, unit index or -1 zero) */
    int run_u[1 << 16];
    long long run_n[1 << 16];
    unsigned rh, rt;
    long long chain;             /* frames in it */
    long long first_ns, full_ns, start_ns; /* the first buffer; the ring first held RING frames; the sink starts */
    long long writes;            /* segments written */
    long long dmix_fill, dmix_next_ns; /* dmix: frames in its buffer, the next period boundary */
    long long played;            /* frames the device played (dmix: consumed) */
    /* what the device played: per unit the time its last frame played; silences */
    long long unit_end_ns[MAXU];
    int data_seen;
    long long zero_open;         /* zero frames since the last data frame (a silence when data follows) */
    long long sil_n, sil_frames, sil_max;
    long long sil_at_ns;         /* the first silence's start */
    long long min_chain, min_total; /* in the steady part: the chain's data, the chain's data + the FIFO */
} D;

static void chain_add(long long frames, int u)
{
    unsigned i = D.rt++ & 0xffff;
    D.run_u[i] = u, D.run_n[i] = frames;
    D.chain += frames;
    if (D.first_ns < 0) D.first_ns = g_now_ns;
    if (D.full_ns < 0 && D.chain >= RING) {
        D.full_ns = g_now_ns;
        D.start_ns = g_now_ns + D.m.start_ns;
        if (D.start_ns < D.first_ns + D.m.first_ns) D.start_ns = D.first_ns + D.m.first_ns;
    }
}
static int test_push(void *p, int hp, const uint8_t *d, size_t n, uint32_t lo, uint32_t hi)
{
    (void)p, (void)hp, (void)lo, (void)hi;
    int32_t u;
    memcpy(&u, d + n - 4, 4); /* the unit's index + 1 in its last sample (a fade touches only the first 256 frames) */
    chain_add((long long)n / 4, u - 1);
    return 0;
}
/* the content of one device write of SEG frames: what the chain holds, zeros for the rest (an empty ring segment) */
static void play_segment(long long at_ns, long long frame0)
{
    long long left = SEG, f = frame0;
    while (left) {
        if (D.rh == D.rt) { /* underrun: zeros */
            if (D.data_seen) D.zero_open += left;
            break;
        }
        unsigned i = D.rh & 0xffff;
        long long k = D.run_n[i] < left ? D.run_n[i] : left;
        D.run_n[i] -= k, left -= k, D.chain -= k, f += k;
        if (D.run_u[i] >= 0) {
            if (D.zero_open && D.data_seen) {
                if (!D.sil_n) D.sil_at_ns = at_ns;
                D.sil_n++, D.sil_frames += D.zero_open;
                if (D.zero_open > D.sil_max) D.sil_max = D.zero_open;
            }
            D.zero_open = 0, D.data_seen = 1;
            if (!D.run_n[i] && D.run_u[i] < MAXU) D.unit_end_ns[D.run_u[i]] = at_ns + f * 1000000000LL / 48000 - frame0 * 1000000000LL / 48000;
        }
        if (!D.run_n[i]) D.rh++;
    }
}

/* before a device write takes its frames (the steady part: 2 s after the start, while units still come): the lowest
 * data the chain holds (what a feeder that stalls can lose) and chain + FIFO (what a pusher that stalls can lose); for
 * dmix the device's buffer ahead adds to both */
static void margin(int coming)
{
    if (!coming || D.start_ns < 0 || g_now_ns < D.start_ns + 2000000000LL) return;
    long long ahead = D.m.dmix ? D.dmix_fill : 0, fifo = D.m.direct ? 0 : CU.n * (UNIT_PCM / 4);
    if (D.chain + ahead < D.min_chain) D.min_chain = D.chain + ahead;
    if (D.chain + ahead + fifo < D.min_total) D.min_total = D.chain + ahead + fifo;
}

/* dmix: the sink writes a segment whenever one fits; frames written now play when the buffer ahead of them has */
static void dmix_fill_up(long long t)
{
    while (D.dmix_fill + SEG <= DMIX_BUF) {
        play_segment(t + D.dmix_fill * 1000000000LL / 48000, D.writes * SEG);
        D.writes++;
        D.dmix_fill += SEG;
        __sync_fetch_and_add(&g_dev_frames, SEG);
    }
}

/* ---- the arrivals: player.c's schedule ---- */
typedef struct { int kind; long long v; } op_t; /* kind 'u' units (v count), 'g' gap ms, 'b' burst, 'a' activate, 'p' period us */
static long long g_arr_ns[MAXU];
static int g_act_at[MAXU]; /* activation set just before this unit */
static int g_units;
static void schedule(const op_t *ops, int nops, int act_first, long long stall_at, long long stall_ns)
{
    long long now = 0, due = 0, period = 21333000;
    long long pause = 0, burst = 0;
    int n = 0, act_pending = 0;
    memset(g_act_at, 0, sizeof g_act_at);
    for (int k = 0; k < nops; k++) {
        if (ops[k].kind == 'g') { pause = ops[k].v * 1000000; continue; }
        if (ops[k].kind == 'b') { burst = ops[k].v; continue; }
        if (ops[k].kind == 'p') { period = ops[k].v * 1000; continue; }
        if (ops[k].kind == 'a') { act_pending = 1; continue; }
        long long count = ops[k].v, gap = k + 1 < nops && ops[k + 1].kind == 'g' ? ops[k + 1].v : 0;
        for (long long j = 0; j < count; j++) {
            /* the gap marker stands before the LAST unit of the run before it (gate.py script) */
            int last = j == count - 1 && gap;
            if (n == stall_at) now += stall_ns; /* the pusher late by stall_ns (it catches up: due + period) */
            g_arr_ns[n] = now;
            g_act_at[n] = act_pending || (act_first && n == 0);
            act_pending = 0;
            n++;
            long long pz = last ? gap * 1000000 : pause;
            if (burst) burst--, due = 0;
            else {
                due = pz || n == 1 || !due ? now + (pz ? pz : n == 1 ? 200000000 : period) : due + period;
                if (due > now) now = due;
            }
            pause = 0;
        }
        if (gap) k++; /* its gap consumed */
    }
    g_units = n;
}

/* ---- one run ---- */
typedef struct {
    long long sil_n, sil_ms10, sil_max_ms10;  /* silences at the device (ms x 10) */
    long long first_sil_ms;
    long long reserve_ms[2];                  /* at the starts of the two gaps (W40): last unit's play end - arrival */
    long long min_chain_ms10, min_total_ms10; /* the steady part's lowest chain data and chain + FIFO */
    unsigned cu_sil, cu_rep, cu_drop, cu_fb;
    unsigned long long cu_sil_frames;
    long long cu_pre, cu_max, cu_min, cu_lvl, start_ms;
} result_t;

static result_t run(model_t m, const op_t *ops, int nops, int act_first, int gap_unit0, int gap_unit1,
                    long long stall_at, long long stall_ns)
{
    static uint8_t act_obj[0x80], unit[UNIT_PCM], buf[UNIT_PCM];
    result_t r;
    memset(&r, 0, sizeof r);
    memset(&D, 0, sizeof D);
    D.m = m;
    D.first_ns = D.full_ns = D.start_ns = -1;
    D.min_chain = D.min_total = 1LL << 60;
    schedule(ops, nops, act_first, stall_at, stall_ns);
    long long t0 = 1000LL * 1000000000LL;
    g_now_ns = t0;
    memset(act_obj, 0, sizeof act_obj);
    M.pcm[0] = act_obj, M.pcm[1] = 0;
    n_push = test_push;
    g_cu_thread = 1; /* the feeder "runs": this loop is it */
    __sync_lock_test_and_set(&g_dev_frames, 0);
    cu_flush(CU_COLLECT);
    long long tick_ns = -1; /* the feeder's next tick (-1 asleep) */
    int next_u = 0;
    long long next_write = -1;
    long long end_ns = g_arr_ns[g_units - 1] + 3000000000LL;
    long long fz0 = t0 + m.freeze_at, fz1 = fz0 + m.freeze_ns;
    int pending = 0;
    while (1) {
        /* the next event: an arrival, a tick, a device write or period */
        long long ta = next_u < g_units ? t0 + g_arr_ns[next_u] : 1LL << 62;
        long long tw = D.start_ns < 0 ? 1LL << 62 : m.dmix ? (next_write < 0 ? D.start_ns : D.dmix_next_ns) :
                       (next_write < 0 ? D.start_ns : next_write);
        long long tt = tick_ns < 0 ? 1LL << 62 : tick_ns;
        long long tf = pending ? fz1 : 1LL << 62;
        long long t = ta < tw ? (ta < tt ? ta : tt) : (tw < tt ? tw : tt);
        if (tf < t) t = tf;
        if (t > t0 + end_ns) break;
        int frozen = m.freeze_ns && t >= fz0 && t < fz1;
        g_now_ns = frozen ? fz1 : t; /* software waits for the pause's end, in its order */
        if (t == tf && !(t == ta || t == tw || t == tt)) { /* the sink after the pause: fills the dmix at once */
            pending = 0;
            dmix_fill_up(t);
            continue;
        }
        if (t == ta) { /* a unit decoded at its arrival (the activation, when it comes, just before it) */
            if (g_act_at[next_u]) act_obj[ACTIVATED] = 1;
            memset(unit, 0x11, sizeof unit);
            int32_t id = next_u + 1;
            memcpy(unit + UNIT_PCM - 4, &id, 4);
            if (m.direct) chain_add(UNIT_PCM / 4, next_u);
            else {
                cu_put(unit, UNIT_PCM, mono_ms());
                if (tick_ns < 0) tick_ns = g_now_ns; /* cu_main: a new unit wakes it, a tick now */
            }
            next_u++;
            continue;
        }
        if (t == tw) {
            margin(next_u < g_units);
            if (!m.dmix) { /* alsa_pace.c: write k is called at start + 10k ms (as the last one returned: its frames
                            * counted then) and returns when its frames have played, at start + 10(k+1) ms */
                if (D.writes) __sync_fetch_and_add(&g_dev_frames, SEG);
                play_segment(t, D.writes * SEG);
                D.writes++;
                next_write = D.start_ns + D.writes * SEG * 1000000000LL / 48000;
            } else { /* dmix: the sink fills the buffer whenever a segment fits; the device frees a period at a time */
                if (next_write < 0) next_write = 0, D.dmix_next_ns = D.start_ns;
                if (t == D.dmix_next_ns && D.writes) {
                    D.dmix_fill -= DMIX_PERIOD;
                    if (D.dmix_fill < 0) { /* the hardware ran dry: it played silence */
                        if (D.data_seen) D.zero_open += -D.dmix_fill;
                        D.dmix_fill = 0;
                    }
                }
                D.dmix_next_ns = t + DMIX_PERIOD * 1000000000LL / 48000;
                if (frozen) pending = 1; /* the sink thread is paused too */
                else dmix_fill_up(t);
            }
            continue;
        }
        /* the feeder's tick (cu_main): cu_tick, then on while units wait, else asleep */
        cu_tick(buf);
        tick_ns = CU.state == CU_IDLE || !CU.n ? -1 : g_now_ns + CU_TICK_US * 1000LL;
    }
    struct cu_stat st;
    unsigned drops;
    pthread_mutex_lock(&g_mx);
    cu_snapshot(&st, &drops);
    pthread_mutex_unlock(&g_mx);
    r.sil_n = D.sil_n, r.sil_ms10 = D.sil_frames * 10 / 48, r.sil_max_ms10 = D.sil_max * 10 / 48;
    r.first_sil_ms = D.sil_n ? (D.sil_at_ns - t0) / 1000000 : -1;
    int gu[2] = {gap_unit0, gap_unit1};
    for (int k = 0; k < 2; k++)
        r.reserve_ms[k] = gu[k] >= 0 && D.unit_end_ns[gu[k]] ? (D.unit_end_ns[gu[k]] - t0 - g_arr_ns[gu[k]]) / 1000000 : -1;
    r.min_chain_ms10 = D.min_chain * 10 / 48, r.min_total_ms10 = D.min_total * 10 / 48;
    r.cu_sil_frames = st.sil_frames;
    r.cu_sil = st.sil, r.cu_rep = st.rep, r.cu_drop = st.drop, r.cu_fb = st.fb;
    r.cu_pre = st.pre, r.cu_max = st.max, r.cu_min = st.min, r.cu_lvl = st.lvl;
    r.start_ms = D.start_ns < 0 ? -1 : (D.start_ns - t0) / 1000000;
    cu_flush(CU_IDLE);
    return r;
}

/* W40: a start in real time (the activation before the first unit), gaps of 300 and 700 ms with the backlog after */
static const op_t W40[] = {{'u', 100}, {'g', 300}, {'b', 14}, {'u', 140}, {'g', 700}, {'b', 33}, {'u', 135}};
/* W42: 42 units before the activation, then the phone's clock 1.5 % fast up to unit 746, 1.5 % slow for the rest */
static const op_t W42[] = {{'u', 42}, {'a', 0}, {'p', 21013}, {'u', 704}, {'p', 21653}, {'u', 3700}};
/* a steady stream, the cushion full first (as W37): 36 units before the activation, then 1000 in real time */
static const op_t STEADY[] = {{'u', 36}, {'a', 0}, {'u', 1000}};
#define N(a) (int)(sizeof a / sizeof *a)

static int fails;
static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "ok" : "FAIL", what);
    fails += !ok;
}

int main(int argc, char **argv)
{
    int explore = argc > 1 && !strcmp(argv[1], "explore");
    const char *dev[2] = {"gate device (no ring)", "car dmix (128 ms / 32 ms)"};
    char line[512];
    /* W42: clock drift, no stall: silences and the steady part's margins */
    for (int k = 0; k < 2; k++) {
        model_t m = {k, 100000000, 0, 0, 0, 0};
        result_t r = run(m, W42, N(W42), 0, -1, -1, -1, 0);
        snprintf(line, sizeof line, "W42 drift, %s: device silences %lld (%lld.%lld ms), cu_sil %u cu_rep %u cu_drop %u "
                 "cu_max %lld cu_min %lld; steady margins: chain %lld.%lld ms, chain + FIFO %lld.%lld ms",
                 dev[k], r.sil_n, r.sil_ms10 / 10, r.sil_ms10 % 10, r.cu_sil, r.cu_rep, r.cu_drop, r.cu_max, r.cu_min,
                 r.min_chain_ms10 / 10, r.min_chain_ms10 % 10, r.min_total_ms10 / 10, r.min_total_ms10 % 10);
        /* the gate's device: as W42 (drops at the cap while fast, repeats while slow); the car's dmix holds 128 ms of
         * the reserve itself, so the FIFO need not reach the cap */
        check(r.sil_n == 0 && r.cu_sil == 0 && r.cu_rep >= 1 && r.cu_rep <= 20 && r.cu_max <= CU_CAP + 1
              && (k ? r.cu_drop <= 30 : r.cu_drop >= 1 && r.cu_drop <= 30)
              && r.min_total_ms10 >= (k ? 2500 : 1300) && r.min_chain_ms10 >= (k ? 2000 : 700), line);
        /* a stall of the pusher longer than that margin late in the slow part: one silence, and the adapter's own
         * count (cu_sil, cu_sil_ms from the device's frames) says so, within a device write */
        r = run(m, W42, N(W42), 0, -1, -1, 4200, 300000000);
        snprintf(line, sizeof line, "W42 drift and a 300 ms stall of the pusher at unit 4200, %s: device silences %lld "
                 "(%lld.%lld ms), cu_sil %u cu_sil_ms %llu", dev[k], r.sil_n, r.sil_ms10 / 10, r.sil_ms10 % 10, r.cu_sil,
                 r.cu_sil_frames / 48);
        check(r.sil_n == 1 && r.cu_sil == 1 && llabs((long long)r.cu_sil_frames * 10 / 48 - r.sil_ms10) <= 110, line);
    }
    /* W42's bounds for any start of the stock sink the gate meets (0..300 ms after its ring is full): the fast part
     * reaches the cap (with 36 units before the activation it did not at 0 ms), the level stays within the cap + 3 */
    for (long long L = 0; L <= 300; L += 50) {
        model_t m = {0, L * 1000000, 0, 0, 0, 0};
        result_t r = run(m, W42, N(W42), 0, -1, -1, -1, 0);
        snprintf(line, sizeof line, "W42 on the gate's device, the sink's start %lld ms after its ring is full: silences "
                 "%lld, cu_drop %u cu_rep %u cu_max %lld; the level at the first hand-off %lld (the count began it: "
                 "42 units before the activation)", L, r.sil_n, r.cu_drop, r.cu_rep, r.cu_max, r.cu_lvl);
        check(r.sil_n == 0 && r.cu_drop >= 1 && r.cu_drop <= 30 && r.cu_rep >= 1 && r.cu_rep <= 20
              && r.cu_max <= CU_CAP + 3 && r.cu_lvl >= CU_START && r.cu_lvl <= CU_CAP, line);
    }
    /* a pause of the whole process (qemu-user stops every thread; on the car a starved aap_service), 10 s into a
     * steady stream: on the car's dmix the shortest pause that is heard is about the same with the cushion as with the
     * direct push (its buffer runs dry either way); on the gate's device, which catches up after a pause, the direct
     * push is never heard (its chain holds the whole reserve) and the cushion from about 100 ms: why the cushion cases
     * stop the device's clock during such pauses (alsa_pace.c WAA_PAUSE_MS) */
    for (int k = 0; k < 2; k++) {
        long long sc = -1, sd = -1;
        for (long long S = 0; S <= 400 && (sc < 0 || sd < 0); S += 5) {
            model_t mc = {k, 100000000, 0, 0, 10000000000LL, S * 1000000};
            model_t md = {k, 100000000, 1, 0, 10000000000LL, S * 1000000};
            if (sc < 0 && run(mc, STEADY, N(STEADY), 0, -1, -1, -1, 0).sil_n) sc = S;
            if (sd < 0 && run(md, STEADY, N(STEADY), 0, -1, -1, -1, 0).sil_n) sd = S;
        }
        snprintf(line, sizeof line, "a pause of the whole process, %s: heard from %lld ms with the cushion, from %lld ms "
                 "with the direct push (-1: not up to 400 ms)", dev[k], sc, sd);
        check(k ? sc >= 80 && sd >= 80 && llabs(sc - sd) <= 20 : sc >= 80 && sd < 0, line);
    }
    /* W40 (a start in real time: the activation, the first unit, 200 ms, then units in real time; gaps of 300 and
     * 700 ms with the backlog after each): at the SAME sink start latency the cushion holds the same reserve as the
     * direct push when each gap begins. Its start rule (24 units or 300 ms after the activation) hands the first units
     * 320 ms after the first one, when 7 units (150 ms) wait, and CU_PRIME hands every later one until the device
     * starts: the device starts when the stock ring is full, as without the cushion. The 300 ms gap's silence then
     * sets the reserve to that gap (the backlog) in both. What the qemu gate measured as the cushion's improvement
     * (W40: 70..240 ms) is the stock sink starting at the earliest some time after its FIRST buffer (explore: the
     * cushion's first buffer comes 320 ms later), not the cushion's reserve. */
    for (int k = 0; k < 2; k++)
        for (long long L = 0; L <= 300; L += 50) {
            model_t mc = {k, L * 1000000, 0, 0, 0, 0}, md = {k, L * 1000000, 1, 0, 0, 0};
            result_t c = run(mc, W40, N(W40), 1, 99, 239, -1, 0), d = run(md, W40, N(W40), 1, 99, 239, -1, 0);
            snprintf(line, sizeof line, "W40 %s, the sink's start %lld ms after its ring is full: reserve at the 300 ms "
                     "gap cushion %lld direct %lld, at the 700 ms gap cushion %lld direct %lld; cu_pre %lld, the level at "
                     "the first hand-off %lld (the time began it: under %d units)", dev[k], L, c.reserve_ms[0],
                     d.reserve_ms[0], c.reserve_ms[1], d.reserve_ms[1], c.cu_pre, c.cu_lvl, CU_START);
            check(c.cu_pre >= CU_START_MS && c.cu_pre <= CU_START_MS + 22 && c.cu_fb == 0 && c.cu_lvl >= 1
                  && c.cu_lvl < CU_START
                  && llabs(c.reserve_ms[0] - d.reserve_ms[0]) <= 50 && llabs(c.reserve_ms[1] - d.reserve_ms[1]) <= 30,
                  line);
        }
    if (explore) {
        /* W42 with one stall of the pusher in the slow part: the shortest stall that is heard, per device */
        for (int k = 0; k < 2; k++)
            for (long long at = 1500; at <= 4400; at += 450) {
                long long s;
                for (s = 0; s <= 400; s += 5) {
                    model_t m = {k, 100000000, 0, 0, 0, 0};
                    if (run(m, W42, N(W42), 0, -1, -1, at, s * 1000000).sil_n) break;
                }
                printf("explore W42 %s: a pusher stall before unit %lld is heard from %lld ms\n", dev[k], at, s);
            }
        /* W40 against the sink's start latency after its ring is full */
        for (int k = 0; k < 2; k++)
            for (long long L = 0; L <= 300; L += 25) {
                model_t mc = {k, L * 1000000, 0, 0, 0, 0}, md = {k, L * 1000000, 1, 0, 0, 0};
                result_t c = run(mc, W40, N(W40), 1, 99, 239, -1, 0), d = run(md, W40, N(W40), 1, 99, 239, -1, 0);
                printf("explore W40 %s start latency %3lld ms: reserve at 300/700 cushion %lld/%lld direct %lld/%lld "
                       "(sink start %lld/%lld ms, cu_pre %lld), silence cushion %lld.%lld direct %lld.%lld ms\n",
                       dev[k], L, c.reserve_ms[0], c.reserve_ms[1], d.reserve_ms[0], d.reserve_ms[1], c.start_ms,
                       d.start_ms, c.cu_pre, c.sil_ms10 / 10, c.sil_ms10 % 10, d.sil_ms10 / 10, d.sil_ms10 % 10);
            }
        /* ... against the sink's start latency after the FIRST buffer it got (it starts at the earliest when its ring is
         * full): the cushion's first buffer comes 300 ms after the activation, the direct push's at the first unit */
        for (int k = 0; k < 2; k++)
            for (long long X = 0; X <= 600; X += 50) {
                model_t mc = {k, 0, 0, X * 1000000, 0, 0}, md = {k, 0, 1, X * 1000000, 0, 0};
                result_t c = run(mc, W40, N(W40), 1, 99, 239, -1, 0), d = run(md, W40, N(W40), 1, 99, 239, -1, 0);
                printf("explore W40 %s latency after the first buffer %3lld ms: reserve at 300/700 cushion %lld/%lld "
                       "direct %lld/%lld (sink start %lld/%lld ms), silence cushion %lld.%lld direct %lld.%lld ms\n",
                       dev[k], X, c.reserve_ms[0], c.reserve_ms[1], d.reserve_ms[0], d.reserve_ms[1], c.start_ms,
                       d.start_ms, c.sil_ms10 / 10, c.sil_ms10 % 10, d.sil_ms10 / 10, d.sil_ms10 % 10);
            }
        /* the whole process paused once (qemu-user pauses every thread; on the car a CPU-starved aap_service): the
         * shortest pause that is heard, per device: W42 with the cushion early in the fast part (the FIFO near the cap)
         * and late in the slow part; a steady stream 10 s in with the cushion and with the direct push */
        for (int k = 0; k < 2; k++) {
            long long s42[2] = {-1, -1}, sc = -1, sd = -1;
            for (long long S = 0; S <= 600; S += 5) {
                for (int w = 0; w < 2; w++) {
                    model_t m = {k, 100000000, 0, 0, w ? 90000000000LL : 10000000000LL, S * 1000000};
                    if (s42[w] < 0 && run(m, W42, N(W42), 0, -1, -1, -1, 0).sil_n) s42[w] = S;
                }
                model_t mc = {k, 100000000, 0, 0, 10000000000LL, S * 1000000};
                model_t md = {k, 100000000, 1, 0, 10000000000LL, S * 1000000};
                if (sc < 0 && run(mc, STEADY, N(STEADY), 0, -1, -1, -1, 0).sil_n) sc = S;
                if (sd < 0 && run(md, STEADY, N(STEADY), 0, -1, -1, -1, 0).sil_n) sd = S;
            }
            printf("explore pause %s: W42 heard from %lld ms (10 s, fast part) and %lld ms (90 s, slow part); a steady "
                   "stream from %lld ms with the cushion, %lld ms with the direct push\n", dev[k], s42[0], s42[1], sc, sd);
        }
        return 0;
    }
    printf(fails ? "CUSH FAIL\n" : "CUSH PASS\n");
    return fails != 0;
}
