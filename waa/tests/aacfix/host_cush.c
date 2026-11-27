/* Test only (host, gate case CU): the playout cushion's state machine (waa/aacfix/aacfix.c "the playout cushion",
 * included here) driven on a simulated clock: the units arrive as player.c pushes them, the feeder ticks as cu_main
 * schedules it (one tick at a unit's arrival when it slept, then every CU_TICK_US while units wait) and runs the
 * product's cu_tick, whose hand-offs go into a model of the stock chain (appsrc, queue, a 200 ms alsasink ring that
 * starts once it is full, plus a start latency) and of the media device: either the gate's alsa_pace.c (no ring:
 * a write returns when its frames have played) or the car's dmix chain (128 ms buffer, 32 ms periods: a write
 * returns as soon as it fits). Without the cushion (the build NO_CUSHION: the fallback's direct push) every unit
 * goes into the chain at decode unless the product's direct catch-up or activation bound discards it.
 * Nothing here depends on the host's timing: the same input gives the same
 * numbers on every run.
 *   host_cush          the checks; prints "CUSH PASS"
 *   host_cush random [count [first_seed]]  random sequential faults and a Stop/Start
 *   host_cush stress [count [first_seed]]  overlapping faults and steady recovery
 *   host_cush legacy [count [first_seed]]  replay the previous round's overlap generator
 *   host_cush shrink seed                reduce a failing legacy seed
 *   host_cush explore                    start latency and stall sweeps, no verdict */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static long long g_now_ns = 1000LL * 1000000000LL; /* the simulated CLOCK_MONOTONIC (from 1000 s: act_ms 0 = unset) */
static int sim_trylock(pthread_mutex_t *mutex);
static int sim_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
static long sim_syscall(long nr, long clock, struct timespec *t)
{
    if (nr != SYS_clock_gettime || clock != CLOCK_MONOTONIC) abort();
    t->tv_sec = (time_t)(g_now_ns / 1000000000LL);
    t->tv_nsec = (long)(g_now_ns % 1000000000LL);
    return 0;
}
#define syscall sim_syscall
#define pthread_mutex_trylock sim_trylock
#define pthread_create sim_create
#include "../../aacfix/aacfix.c"
#undef pthread_create
#undef pthread_mutex_trylock
#undef syscall

/* A real feeder alongside the simulated one makes the same schedule depend
 * on host scheduling. Fail at its creation, even if the two happen to agree. */
static int sim_create(pthread_t *id, const pthread_attr_t *attr, void *(*start)(void *), void *arg)
{
    if (start == cu_main) {
        fputs("FAIL attempted to start a real feeder on the simulated clock\n", stderr);
        exit(1);
    }
    return pthread_create(id, attr, start, arg);
}

/* ---- the model of what lies below the rescue player's push ---- */
static const long long sim_start_ns = 1000LL * 1000000000LL;
enum { RING = 9600, SEG = 480, DMIX_BUF = 6144, DMIX_PERIOD = 1536, MAXU = 339000, SECS = 2048,
       REQUIRED_FIFO = 12, REQUIRED_STOCK = 6, DECODE_NS = 2000000 };
typedef struct {
    int dmix;            /* 0 the gate's device (alsa_pace.c), 1 the car's dmix chain */
    long long start_ns;  /* the sink's start latency after its ring first held RING frames */
    int direct;          /* 1 no cushion: the production direct hand-off and discard decision */
    long long first_ns;  /* ... and at the earliest this long after the first buffer reached it */
    long long freeze_at, freeze_ns; /* the whole process paused (ns after the first unit; 0 none): no arrival, tick or
                                     * sink write runs; the dmix hardware plays on, alsa_pace.c catches up after it */
    long long lose_at, lose_ns;     /* the gate's device only: the sink stops writing (the counter freezes) for lose_ns,
                                     * then starts again as at a Start: once its ring holds RING frames (0 none) */
} model_t;
static struct {
    model_t m;
    /* the stock chain: frames handed and not yet written to the device, as runs of (frames, unit index or -1 zero) */
    int run_u[1 << 16];
    long long run_n[1 << 16];
    unsigned rh, rt;
    long long chain, peak_chain; /* frames in the accepted stock queue */
    long long first_ns, full_ns, start_ns; /* the first buffer; the ring first held RING frames; the sink starts */
    long long writes;            /* segments written */
    long long dmix_fill, dmix_next_ns, dmix_periods; /* dmix: frames in its buffer, the next period boundary */
    unsigned short_hands, wrong_stereo;
    long long shortened_frames;
    long long played;            /* frames the device played (dmix: consumed) */
    /* what the device played: per unit the time its last frame played; silences */
    long long unit_end_ns[MAXU];
    unsigned unit_plays[MAXU];
    int resume_sample;
    int data_seen, last_played, reversed;
    long long last_hole_end, last_wide;
    unsigned preactivation, recovery_trims, sampled_trims, fifo_capped;
    int last_hand, unpaced_trim;
    long long last_trim_ns;
    unsigned char recovered[MAXU]; /* IDs skipped between consecutive hand-offs by a WIDE trim */
    long long zero_open, zero_from_ns; /* zero frames since the last data frame, and their start */
    long long sil_n, sil_frames, sil_max;
    long long sil_at_ns;         /* the first silence's start */
    long long sil_ns[8], sil_len[8]; /* the first eight silences: when they began, frames */
    long long min_chain, min_total; /* in the steady part: the chain's data, the chain's data + the FIFO */
    signed char mode_at[SECS];   /* the cushion's mode at each second (the last tick in it) */
    unsigned kdrop_at[SECS];     /* units shrunk by then */
    long long not_before;        /* the sink starts no earlier (lose_ns: until the stop ends) */
    long long lost_hands;        /* units handed while the sink was stopped */
    long long data_after;        /* frames with sound played after it started again */
    long long first_sound_ns, resume_sound_ns, pre_freeze_stock, freeze_backlog;
    long long release_busy_until, tick_at_freeze;
    long long feed_busy_until, decode_busy_until; /* time occupied by a stock refusal */
    int decoding;
    long long shadow_stock, shadow_fifo, shadow_retry;
    long long shadow_due;
    int shadow_u, shadow_tracking, shadow_blackout;
    long long forced_open, forced_frames;
} D;

/* Independent fault schedules. Zero-initialized for the original gate models. */
static struct {
    long long decode[MAXU]; /* nanoseconds after Start, independently of AAC ingress */
    int separate_decode;
    long long feed_from, feed_until, cut_at;
    int refusals; /* old review controls: hold until this many calls have failed */
    int device_ppm;
    int timed;
    long long boot_until, boot_refuse_until, refuse_from, refuse_until;
} faults;
static long long review_down, review_retained, fifo_floor;
static int stereo_ramp;
static unsigned char played_cush[MAXU], capped[MAXU], capped_cush[MAXU], skipped[MAXU];
static int retry_ids[HOLD], retry_frames[HOLD], retry_n, retry_head, refused;

static int sim_trylock(pthread_mutex_t *mutex)
{
    if (mutex == &g_feed_mx && g_now_ns < D.feed_busy_until) return EBUSY;
    return pthread_mutex_trylock(mutex);
}

static int stock_unavailable(long long at)
{
    return at < faults.boot_refuse_until || (at >= faults.refuse_from && at < faults.refuse_until);
}

static void chain_add(long long frames, int u)
{
    unsigned i = D.rt++ & 0xffff;
    D.run_u[i] = u, D.run_n[i] = frames;
    D.chain += frames;
    if (D.chain > D.peak_chain) D.peak_chain = D.chain;
    if (D.first_ns < 0) D.first_ns = g_now_ns;
    if (D.full_ns < 0 && D.chain >= RING && g_now_ns >= D.not_before) {
        D.full_ns = g_now_ns;
        D.start_ns = g_now_ns + D.m.start_ns;
        if (D.start_ns < D.first_ns + D.m.first_ns) D.start_ns = D.first_ns + D.m.first_ns;
    }
}
static void stock_push_unit(int u, long long frames)
{
    if (D.not_before && g_now_ns < D.not_before) D.lost_hands++;
    if (stock_unavailable(g_now_ns - sim_start_ns) ||
        (faults.refusals && D.not_before && (g_now_ns < D.not_before || refused < faults.refusals))) {
        if (faults.timed) {
            /* libaap_adplayer.so push_buffer 0x3e18: 200 ms on the first
             * refusal, 40 ms thereafter. Only the caller is asleep. */
            long long wake = g_now_ns + (refused ? 40 : 200) * 1000000LL;
            if (D.decoding) D.decode_busy_until = wake + DECODE_NS;
            if (!D.m.direct) D.feed_busy_until = wake;
        }
        refused++;
        if (retry_n == HOLD) {
            capped[retry_ids[retry_head]] = 1;
            retry_head = (retry_head + 1) % HOLD;
            retry_n--;
        }
        int slot = (retry_head + retry_n++) % HOLD;
        retry_ids[slot] = u;
        retry_frames[slot] = (int)frames;
        return;
    }
    while (retry_n) {
        chain_add(retry_frames[retry_head], retry_ids[retry_head]);
        retry_head = (retry_head + 1) % HOLD;
        retry_n--;
    }
    chain_add(frames, u);
}

static int test_push(void *p, int hp, const uint8_t *d, size_t n, uint32_t lo, uint32_t hi)
{
    (void)p, (void)hp, (void)lo, (void)hi;
    int32_t u;
    memcpy(&u, d + n - 4, 4); /* the unit's index + 1 in its last sample (a fade touches only the first 256 frames) */
    if (D.zero_open && u > 0 && D.resume_sample < 0) {
        int16_t sample;
        memcpy(&sample, d, sizeof sample);
        D.resume_sample = sample;
    }
    if (n < UNIT_PCM) {
        D.short_hands++;
        D.shortened_frames += (UNIT_PCM - n) / 4;
        if (stereo_ramp) {
            /* Frame 1023 carries the unit ID. All earlier frames carry
             * opposite ramps in the two channels. Check their time axis. */
            for (unsigned i = 0; i + 1 < n / 4; i++) {
                int16_t lr[2];
                memcpy(lr, d + 4 * i, sizeof lr);
                int want = (int)(40 * i * 1023 / (n / 4 - 1)) - 20460;
                if (abs(lr[0] - want) > 2 || abs(lr[1] + want) > 2) D.wrong_stereo++;
            }
        }
    }
    if (CU.st.kdrop > D.recovery_trims && u > D.last_hand) {
        unsigned trims = CU.st.kdrop - D.recovery_trims;
        for (int id = D.last_hand + 1; id < u && trims; id++) {
            if (capped[id - 1] || skipped[id - 1]) continue;
            D.recovered[id - 1] = 1;
            trims--;
        }
        D.recovery_trims = CU.st.kdrop;
    }
    D.last_hand = u;
    int before = refused;
    stock_push_unit(u - 1, (long long)n / 4);
    return refused == before ? 0 : -2;
}
/* The reference can hand whole units at an eligible callback or feeder
 * tick. Stock delivers its retained retries ahead of the new hand-off. */
static void shadow_refill(long long at, unsigned limit)
{
    const long long unit = UNIT_PCM / 4;
    if (D.shadow_fifo < unit || stock_unavailable(at)) return;
    long long room = D.shadow_fifo;
    if (!D.m.direct) {
        room = limit * unit - D.shadow_stock;
        if (room < unit) return;
        room = room / unit * unit;
    }
    long long added = D.shadow_fifo < room ? D.shadow_fifo : room;
    D.shadow_stock += added + D.shadow_retry;
    D.shadow_fifo -= added;
    D.shadow_retry = 0;
}

/* Exact sample time at either oscillator. Split the division before the ppm
 * adjustment so even a two-hour stream fits in a signed 64-bit count. */
static long long sample_time(long long frames, int ppm)
{
    long long ns = frames * 1000000000LL / 48000;
    return ns - ns * ppm / (1000000 + ppm);
}

/* the content of one device write of SEG frames: what the chain holds, zeros for the rest (an empty ring segment) */
static void play_segment(long long at_ns, long long frame0)
{
    long long left = SEG, f = frame0, forced = 0;
    if (D.shadow_tracking) {
        long long usable = D.shadow_stock < SEG ? D.shadow_stock : SEG;
        D.shadow_stock -= usable;
        if (D.shadow_blackout) forced = SEG - usable;
    }
    while (left) {
        if (D.rh == D.rt) { /* underrun: zeros */
            if (D.data_seen) {
                if (!D.zero_open) D.zero_from_ns = at_ns + sample_time(f - frame0, faults.device_ppm);
                D.zero_open += left;
                D.forced_open += forced < left ? forced : left;
            }
            break;
        }
        unsigned i = D.rh & 0xffff;
        long long k = D.run_n[i] < left ? D.run_n[i] : left;
        D.run_n[i] -= k, left -= k, D.chain -= k, f += k;
        if (D.run_u[i] >= 0) {
            if (D.not_before && at_ns >= D.not_before) {
                if (!D.data_after)
                    D.resume_sound_ns = at_ns + sample_time(f - frame0 - k, faults.device_ppm);
                D.data_after += k;
            }
            if (D.zero_open && D.data_seen) {
                if (!D.sil_n) D.sil_at_ns = at_ns;
                if (D.sil_n < 8) D.sil_ns[D.sil_n] = at_ns - D.zero_open * 1000000000LL / 48000, D.sil_len[D.sil_n] = D.zero_open;
                D.last_hole_end = at_ns + sample_time(f - frame0 - k, faults.device_ppm);
                D.sil_n++, D.sil_frames += D.zero_open;
                D.forced_frames += D.forced_open;
                if (D.zero_open > D.sil_max) D.sil_max = D.zero_open;
            }
            if (!D.data_seen) D.first_sound_ns = at_ns + sample_time(f - frame0 - k, faults.device_ppm);
            D.zero_open = D.forced_open = 0, D.data_seen = 1;
            if (!D.run_n[i] && D.run_u[i] < MAXU) {
                int u = D.run_u[i];
                D.unit_end_ns[u] = at_ns + sample_time(f - frame0, faults.device_ppm);
                D.unit_plays[u]++;
                if (u < D.last_played) D.reversed = 1;
                D.last_played = u;
            }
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
        play_segment(t + sample_time(D.dmix_fill, faults.device_ppm), D.writes * SEG);
        D.writes++;
        D.dmix_fill += SEG;
        __sync_fetch_and_add(&g_dev_frames, SEG);
    }
}

/* ---- the arrivals: player.c's schedule ---- */
typedef struct { int kind; long long v; } op_t; /* kind 'u' units (v count), 'g' gap ms, 'b' burst, 'a' activate, 'p' period
                                                * us, 'i' the first interval in us (default 200 ms, like player.c),
                                                * 'j' jitter: each later unit up to v ms late (0 off), no overtaking */
static long long g_arr_ns[MAXU];
static int g_act_at[MAXU]; /* activation set just before this unit */
static int g_units;
static void schedule(const op_t *ops, int nops, int act_first, long long stall_at, long long stall_ns)
{
    long long now = 0, due = 0, period = 21333000;
    long long pause = 0, burst = 0, jitter = 0, hiccup = 0, first_interval = 200000000;
    unsigned rnd = 12345;
    int n = 0, act_pending = 0;
    memset(g_act_at, 0, sizeof g_act_at);
    for (int k = 0; k < nops; k++) {
        if (ops[k].kind == 'g') { pause = ops[k].v * 1000000; continue; }
        if (ops[k].kind == 'b') { burst = ops[k].v; continue; }
        if (ops[k].kind == 'i') { first_interval = ops[k].v * 1000; continue; }
        if (ops[k].kind == 'p') { period = ops[k].v * 1000; continue; }
        if (ops[k].kind == 'a') { act_pending = 1; continue; }
        if (ops[k].kind == 'j') { jitter = ops[k].v * 1000000; continue; }
        if (ops[k].kind == 'h') { hiccup = ops[k].v * 1000000; continue; } /* every 141st unit that late, then caught up */
        long long count = ops[k].v, gap = k + 1 < nops && ops[k + 1].kind == 'g' ? ops[k + 1].v : 0;
        for (long long j = 0; j < count; j++) {
            /* the gap marker stands before the LAST unit of the run before it (gate.py script) */
            int last = j == count - 1 && gap;
            if (n == stall_at) now += stall_ns; /* the pusher late by stall_ns (it catches up: due + period) */
            g_arr_ns[n] = now;
            if (hiccup && n % 141 == 0) g_arr_ns[n] = now + hiccup; /* the units behind it wait for it */
            if (n && g_arr_ns[n] < g_arr_ns[n - 1]) g_arr_ns[n] = g_arr_ns[n - 1];
            if (jitter) { /* a deterministic draw (an LCG), in order */
                rnd = rnd * 1103515245u + 12345u;
                g_arr_ns[n] = now + (long long)((rnd >> 8) % 1000) * jitter / 1000;
                if (n && g_arr_ns[n] < g_arr_ns[n - 1]) g_arr_ns[n] = g_arr_ns[n - 1];
            }
            g_act_at[n] = act_pending || (act_first && n == 0);
            act_pending = 0;
            n++;
            long long pz = last ? gap * 1000000 : pause;
            if (burst) burst--, due = 0;
            else {
                due = pz || n == 1 || !due ? now + (pz ? pz : n == 1 ? first_interval : period) : due + period;
                if (due > now) now = due;
            }
            pause = 0;
        }
        if (gap) k++; /* its gap consumed */
    }
    g_units = n;
}

/* the delay of the units [a, b) at the device: the end of each one's play minus its arrival (ms; max, or mean) */
static long long delay_ms(int a, int b, int mean)
{
    long long t0 = 1000LL * 1000000000LL, mx = -1, sum = 0, n = 0;
    for (int u = a; u < b && u < g_units; u++)
        if (D.unit_end_ns[u]) {
            long long d = (D.unit_end_ns[u] - t0 - g_arr_ns[u]) / 1000000;
            if (d > mx) mx = d;
            sum += d, n++;
        }
    return mean ? (n ? sum / n : -1) : mx;
}

/* ---- one run ---- */
typedef struct {
    long long sil_frames, forced_frames, resume_frames, frozen_shortage, first_sound_ms;
    long long sil_n, sil_ms10, sil_max_ms10;  /* silences at the device (ms x 10) */
    long long first_sil_ms;
    long long reserve_ms[2];                  /* at the starts of the two gaps (W40): last unit's play end - arrival */
    long long min_chain_ms10, min_total_ms10; /* the steady part's lowest chain data and chain + FIFO */
    unsigned cu_sil, cu_rep, cu_drop, cu_fb;
    unsigned cap_units, direct_skips;
    long long freeze_backlog;
    unsigned long long cu_sil_frames;
    long long cu_pre, cu_max, cu_min, cu_lvl, start_ms;
    long long lost_hands, data_after_ms;
    int mode;
    unsigned wide, sdrop, kdrop;
    long long peak_chain;
    long long dly_ms;                         /* the cushion's own mean delay (FIFO + chain estimate) */
} result_t;

static result_t run(model_t m, const op_t *ops, int nops, int act_first, int gap_unit0, int gap_unit1,
                    long long stall_at, long long stall_ns)
{
    static uint8_t act_obj[0x80], unit[UNIT_PCM], buf[UNIT_PCM];
    result_t r;
    memset(&r, 0, sizeof r);
    memset(&D, 0, sizeof D);
    D.m = m;
    retry_n = retry_head = refused = 0;
    review_down = review_retained = -1;
    fifo_floor = CU_CAP;
    memset(capped, 0, sizeof capped);
    memset(skipped, 0, sizeof skipped);
    D.resume_sample = -1;
    D.first_ns = D.full_ns = D.start_ns = -1;
    D.min_chain = D.min_total = 1LL << 60;
    if (faults.separate_decode != 2) schedule(ops, nops, act_first, stall_at, stall_ns);
    long long t0 = 1000LL * 1000000000LL;
    g_now_ns = t0;
    g_p[0].last = 0;
    memset(act_obj, 0, sizeof act_obj);
    M.pcm[0] = act_obj, M.pcm[1] = 0;
    n_push = test_push;
    __sync_lock_test_and_set(&g_dev_frames, 0);
    cu_flush(CU_COLLECT);
    long long tick_due = -1;
    long long tick_ns = -1; /* the feeder's next tick (-1 asleep) */
    CU.waiting = 1;
    int next_u = 0, next_aac = 0;
    long long callback_ms = 0;
    unsigned direct_hands = 0;
    long long next_write = -1;
    long long end_ns = (faults.separate_decode ? faults.decode[g_units - 1] : g_arr_ns[g_units - 1]) + 3000000000LL;
    long long fz0 = t0 + m.freeze_at, fz1 = fz0 + m.freeze_ns;
    int pending = 0, lost = 0;
    while (1) {
        if (CU.st.kdrop != D.sampled_trims) {
            if (CU.st.kdrop != D.sampled_trims + 1 ||
                (D.last_trim_ns && mono_ms() - D.last_trim_ns / 1000000 < CU_SHRINK_MS))
                D.unpaced_trim = 1;
            D.last_trim_ns = g_now_ns;
            D.sampled_trims = CU.st.kdrop;
        }
        if (m.lose_ns && !lost && g_now_ns >= t0 + m.lose_at) { /* the sink stops: no write, the counter frozen */
            lost = 1;
            D.pre_freeze_stock = D.chain;
            long long nominal = m.lose_at * 48000 / 1000000000LL / (UNIT_PCM / 4) + 1;
            long long offered = next_aac > nominal ? next_aac : nominal;
            D.freeze_backlog = D.chain + (offered - next_u + retry_n + CU.n) * (UNIT_PCM / 4);
            D.tick_at_freeze = tick_ns < 0 ? 0 : tick_ns - t0;
            D.not_before = t0 + m.lose_at + m.lose_ns;
            D.start_ns = D.full_ns = -1, next_write = -1, D.writes = 0;
        }
        if (lost && D.start_ns < 0 && D.chain >= RING && g_now_ns >= D.not_before) /* ... and starts on a full ring */
            D.full_ns = g_now_ns, D.start_ns = g_now_ns + m.start_ns;
        /* the next event: an arrival, a tick, a device write or period */
        long long ta = next_u < g_units ? t0 + (faults.separate_decode ? faults.decode[next_u] : g_arr_ns[next_u]) : 1LL << 62;
        if (ta < D.decode_busy_until) ta = D.decode_busy_until;
        long long ti = next_aac < g_units ? t0 + g_arr_ns[next_aac] : 1LL << 62;
        long long tw = D.start_ns < 0 ? 1LL << 62 : m.dmix ? (next_write < 0 ? D.start_ns : D.dmix_next_ns) :
                       (next_write < 0 ? D.start_ns : next_write);
        long long tt = tick_ns < 0 ? 1LL << 62 : tick_ns;
        if (tt < D.feed_busy_until) tt = D.feed_busy_until;
        long long tl = faults.timed && m.lose_ns && !lost ? t0 + m.lose_at : 1LL << 62;
        long long tr = faults.timed && lost && D.start_ns < 0 && D.chain >= RING && g_now_ns < D.not_before ?
                       D.not_before : 1LL << 62;
        long long at_release = t0 + faults.refuse_until;
        long long ts = faults.timed && faults.refuse_until && g_now_ns < at_release ? at_release : 1LL << 62;
        long long tf = pending ? fz1 : 1LL << 62;
        long long t = ta < tw ? (ta < tt ? ta : tt) : (tw < tt ? tw : tt);
        if (ti < t) t = ti;
        if (tf < t) t = tf;
        if (tl < t) t = tl;
        if (tr < t) t = tr;
        if (ts < t) t = ts;
        if (t > t0 + end_ns || (faults.cut_at && t >= t0 + faults.cut_at)) break;
        int frozen = m.freeze_ns && t >= fz0 && t < fz1;
        g_now_ns = frozen ? fz1 : t; /* software waits for the pause's end, in its order */
        if (t == ts) D.release_busy_until = m.direct ? D.decode_busy_until : D.feed_busy_until;
        if (t == tl || t == tr || t == ts) continue;
        long long since_start = t - t0;
        if (faults.timed && faults.feed_from < faults.feed_until) {
            /* While clocked, a whole normal stock reserve can play before
             * the blackout. Start before the last refills that could have
             * supplied those frames, so their omission earns no credit. */
            long long lead = (long long)REQUIRED_STOCK * (UNIT_PCM / 4) * 1000000000LL / 48000;
            long long begin = faults.feed_from - (m.direct ? 0 : lead);
            int blackout = since_start >= faults.feed_from && since_start < faults.feed_until;
            if (since_start >= begin && since_start < faults.feed_until) {
                if (!D.shadow_tracking) {
                    D.shadow_stock = D.chain;
                    D.shadow_fifo = m.direct ? 0 : (long long)CU.n * (UNIT_PCM / 4);
                    D.shadow_retry = (long long)retry_n * (UNIT_PCM / 4);
                    D.shadow_u = next_u;
                    D.shadow_tracking = 1;
                }
                if (blackout && !D.shadow_blackout) {
                    D.shadow_due = tt == (1LL << 62) ? since_start + CU_ASSIST_MS * 1000000LL :
                                   (tt + 999999) / 1000000 * 1000000 - t0 + CU_TICK_MS * 1000000LL;
                }
                while (D.shadow_u < g_units && faults.decode[D.shadow_u] <= since_start) {
                    long long callback = faults.decode[D.shadow_u++];
                    D.shadow_fifo += UNIT_PCM / 4;
                    unsigned limit = !D.writes ? CU_PRIME :
                                     blackout && callback >= D.shadow_due ? CU_CAP : REQUIRED_STOCK;
                    shadow_refill(callback, limit);
                }
                if (!blackout && !m.direct && t == tt)
                    shadow_refill(since_start, D.writes ? REQUIRED_STOCK : CU_PRIME);
            } else D.shadow_tracking = 0;
            D.shadow_blackout = blackout;
        }
        if (t == tf && !(t == ta || t == tw || t == tt)) { /* the sink after the pause: fills the dmix at once */
            pending = 0;
            dmix_fill_up(t);
            continue;
        }
        if (t == ti) {
            if (g_act_at[next_aac]) {
                D.preactivation = CU.n;
                act_obj[ACTIVATED] = 1;
            }
            if (CU.st.mode) D.last_wide = g_now_ns;
            if (!m.direct) cu_arrival(mono_ms(), arrival_locked(0, mono_ms()));
            next_aac++;
            continue;
        }
        if (t == ta) { /* a unit decoded at its arrival (the activation, when it comes, just before it) */
            memset(unit, 0x11, sizeof unit);
            if (stereo_ramp) {
                for (int i = 0; i < UNIT_PCM / 4 - 1; i++) {
                    int16_t v = 40 * i - 20460;
                    int16_t lr[] = {v, -v};
                    memcpy(unit + 4 * i, lr, sizeof lr);
                }
            }
            int32_t id = next_u + 1;
            memcpy(unit + UNIT_PCM - 4, &id, 4);
            if (faults.timed) D.decode_busy_until = g_now_ns + DECODE_NS;
            D.decoding = 1;
            long long now = mono_ms();
            int act = act_obj[ACTIVATED], fast = callback_ms && now - callback_ms < 10;
            callback_ms = now;
            int direct = m.direct;
            if (!direct) {
                unsigned cap = cu_capacity_locked();
                for (unsigned n = 0; n < CU.n && CU.n - n >= cap; n++) {
                    int32_t oldest;
                    memcpy(&oldest, CU.q[(CU.head + n) % CU_CAP] + UNIT_PCM - 4, 4);
                    capped[oldest - 1] = 1;
                    D.fifo_capped++;
                }
                direct = !cu_put(unit, UNIT_PCM, now, act, own_pending(next_aac, next_u + 1));
                if (!direct && tick_ns < 0) tick_ns = g_now_ns; /* cu_main: a new unit wakes it, a tick now */
            }
            if (direct) {
                if (own_skip_decoded(next_aac, next_u + 1, fast, act, direct_hands)) {
                    skipped[next_u] = 1;
                    r.direct_skips++;
                } else {
                    direct_hands++;
                    if (m.direct) stock_push_unit(next_u, UNIT_PCM / 4);
                    else cu_push_direct(unit, UNIT_PCM);
                }
            }
            D.decoding = 0;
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
                next_write = D.start_ns + sample_time(D.writes * SEG, faults.device_ppm);
            } else { /* dmix: the sink fills the buffer whenever a segment fits; the device frees a period at a time */
                if (next_write < 0) next_write = 0, D.dmix_next_ns = D.start_ns, D.dmix_periods = 0;
                if (t == D.dmix_next_ns && D.writes) {
                    D.dmix_fill -= DMIX_PERIOD;
                    if (D.dmix_fill < 0) { /* the hardware ran dry: it played silence */
                        if (D.data_seen) D.zero_open += -D.dmix_fill;
                        D.dmix_fill = 0;
                    }
                }
                D.dmix_next_ns = D.start_ns + sample_time(++D.dmix_periods * DMIX_PERIOD, faults.device_ppm);
                if (frozen) pending = 1; /* the sink thread is paused too */
                else dmix_fill_up(t);
            }
            continue;
        }
        /* the feeder's tick (cu_main): cu_tick, then on while units wait, else asleep */
        if (since_start < faults.boot_until) {
            tick_ns = t0 + faults.boot_until;
            continue;
        }
        if (since_start >= faults.feed_from && since_start < faults.feed_until) {
            tick_ns = t0 + faults.feed_until;
            continue;
        }
        if (lost && review_down < 0 && D.start_ns >= 0 && D.writes) {
            review_down = CU.down;
            review_retained = D.chain;
        }
        if (faults.timed) {
            /* cu_main sets its deadline to now when woken. On timed ticks
             * it advances the prior deadline, clamped to now when late. */
            if (CU.waiting) tick_due = g_now_ns;
            else {
                tick_due += CU_TICK_US * 1000LL;
                if (tick_due < g_now_ns) tick_due = g_now_ns;
            }
            CU.due_ms = (tick_due + 999999) / 1000000;
        }
        CU.waiting = 0;
        cu_tick(buf);
        long long sec = (g_now_ns - t0) / 1000000000LL;
        if (CU.st.mode && next_aac < g_units) D.last_wide = g_now_ns;
        if (sec >= 10 && next_u < g_units && CU.n < fifo_floor) fifo_floor = CU.n;
        if (sec >= 0 && sec < SECS) D.mode_at[sec] = (signed char)CU.st.mode, D.kdrop_at[sec] = CU.st.kdrop;
        long long wake = faults.timed ? tick_due : g_now_ns + CU_TICK_US * 1000LL;
        /* cu_main's next deadline is already set when stock sleeps. It can
         * retry as soon as the call returns if that deadline has passed. */
        if (wake < D.feed_busy_until) wake = D.feed_busy_until;
        tick_ns = CU.state == CU_IDLE || !CU.n ? -1 : wake;
        CU.waiting = tick_ns < 0;
    }
    struct cu_stat st;
    unsigned drops;
    pthread_mutex_lock(&g_mx);
    cu_snapshot(&st, &drops);
    pthread_mutex_unlock(&g_mx);
    r.peak_chain = D.peak_chain;
    for (int u = 0; u < next_u; u++) r.cap_units += capped[u] != 0;
    r.sil_frames = D.sil_frames, r.forced_frames = D.forced_frames;
    if (faults.timed && faults.cut_at && D.zero_open && D.zero_from_ns < t0 + faults.cut_at) {
        /* A Stop ends an ongoing silence even if sound never came back.
         * Count only the part that played by the Stop on the same clock. */
        long long heard = (t0 + faults.cut_at - D.zero_from_ns) * 48000 / 1000000000LL;
        if (heard > D.zero_open) heard = D.zero_open;
        r.sil_frames += heard;
        /* Forced zeros can be interleaved with other zeros. Only count
         * those that had to have played before the Stop. */
        long long forced = D.forced_open - (D.zero_open - heard);
        if (forced > 0) r.forced_frames += forced;
    }
    if (faults.timed && lost) {
        long long end = (faults.cut_at && faults.cut_at < end_ns ? faults.cut_at : end_ns) + t0;
        long long first = D.resume_sound_ns && D.resume_sound_ns < end ? D.resume_sound_ns : end;
        if (first > D.not_before) r.resume_frames = (first - D.not_before) * 48000 / 1000000000LL;

        /* Stock refused throughout the freeze. A ring that was already full
         * can play at the device-ready time plus the start latency. Otherwise
         * the first possible fill is after acceptance and any in-flight call. */
        if (faults.refuse_until && end > D.not_before) {
            long long release = t0 + faults.refuse_until;
            if (release < D.release_busy_until) release = D.release_busy_until;
            long long audible = D.not_before + m.start_ns;
            if (D.pre_freeze_stock < RING) {
                long long earliest = release + m.start_ns;
                if (earliest > end) earliest = end;
                if (earliest > D.not_before)
                    r.frozen_shortage = (earliest - D.not_before) * 48000 / 1000000000LL;
            } else {
                if (release > end) release = end;
                if (audible > release) audible = release;
                long long available = (release - audible) * 48000 / 1000000000LL;
                if (available > D.pre_freeze_stock) available = D.pre_freeze_stock;
                r.frozen_shortage = (release - D.not_before) * 48000 / 1000000000LL - available;
            }
        } else if (end > D.not_before) {
            /* While the clock can still be between writes, ordinary pacing
             * holds less than a startup ring. If both senders are absent
             * once priming can begin, even instant priming has to wait. */
            long long eligible = m.lose_at + CU_CLOCK_GRACE_MS * 1000000LL;
            long long ready = D.not_before;
            if (!m.direct && D.pre_freeze_stock < RING) {
                long long refill = eligible;
                if (D.tick_at_freeze > 0) {
                    long long period = CU_TICK_US * 1000LL;
                    refill = D.tick_at_freeze;
                    if (refill < eligible) refill += (eligible - refill + period - 1) / period * period;
                }
                if (refill >= faults.feed_from && refill < faults.feed_until) refill = faults.feed_until;
                for (int u = 0; u < g_units && faults.decode[u] < refill; u++) {
                    if (faults.decode[u] >= eligible) {
                        refill = faults.decode[u];
                        break;
                    }
                }
                if (t0 + refill > ready) ready = t0 + refill;
            }
            long long earliest = ready + m.start_ns;
            if (earliest > end) earliest = end;
            r.frozen_shortage = (earliest - D.not_before) * 48000 / 1000000000LL;
        }
    }
    r.freeze_backlog = D.freeze_backlog;
    r.first_sound_ms = D.data_seen ? (D.first_sound_ns - t0) / 1000000 : -1;
    r.sil_n = D.sil_n, r.sil_ms10 = r.sil_frames * 10 / 48, r.sil_max_ms10 = D.sil_max * 10 / 48;
    r.first_sil_ms = D.sil_n ? (D.sil_at_ns - t0) / 1000000 : -1;
    int gu[2] = {gap_unit0, gap_unit1};
    for (int k = 0; k < 2; k++)
        r.reserve_ms[k] = gu[k] >= 0 && D.unit_end_ns[gu[k]] ? (D.unit_end_ns[gu[k]] - t0 - g_arr_ns[gu[k]]) / 1000000 : -1;
    r.min_chain_ms10 = D.min_chain * 10 / 48, r.min_total_ms10 = D.min_total * 10 / 48;
    r.cu_sil_frames = st.sil_frames;
    r.cu_sil = st.sil, r.cu_rep = st.rep, r.cu_drop = st.drop, r.cu_fb = st.fb;
    r.cu_pre = st.pre, r.cu_max = st.max, r.cu_min = st.min, r.cu_lvl = st.lvl;
    r.lost_hands = D.lost_hands, r.data_after_ms = D.data_after / 48;
    r.mode = st.mode, r.wide = st.wide, r.sdrop = st.sdrop, r.kdrop = st.kdrop;
    r.dly_ms = st.dn ? (long long)(st.dsum / st.dn / 48) : -1;
    r.start_ms = D.start_ns < 0 ? -1 : (D.start_ns - t0) / 1000000;
    cu_flush(CU_IDLE);
    return r;
}

/* W40: a start in real time (the activation before the first unit), gaps of 300 and 700 ms with the backlog after */
static void count_units(int first, int *missing, unsigned *repeated)
{
    *missing = 0;
    *repeated = 0;
    for (int u = first; u < g_units; u++) {
        if (!D.unit_plays[u]) (*missing)++;
        else *repeated += D.unit_plays[u] - 1;
    }
}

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

/* The stock player can spend 40 ms refusing a push. Hold its first hand-off until Stop has had
 * a chance to discard the queue, then count how many pushes the feeder actually made. */
static pthread_mutex_t stop_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t stop_cv = PTHREAD_COND_INITIALIZER;
static int stop_hands, stop_release, stop_started;

static int stop_push(void *p, int hp, const uint8_t *d, size_t n, uint32_t lo, uint32_t hi)
{
    (void)p; (void)hp; (void)d; (void)n; (void)lo; (void)hi;
    pthread_mutex_lock(&stop_mx);
    stop_hands++;
    pthread_cond_broadcast(&stop_cv);
    while (!stop_release) pthread_cond_wait(&stop_cv, &stop_mx);
    pthread_mutex_unlock(&stop_mx);
    return -2;
}

static void *stop_feeder(void *arg)
{
    cu_tick(arg);
    return 0;
}

static void *stop_flush(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&stop_mx);
    stop_started = 1;
    pthread_cond_broadcast(&stop_cv);
    pthread_mutex_unlock(&stop_mx);
    cu_flush(CU_IDLE);
    return 0;
}

static void stop_during_fallback(void)
{
    static uint8_t pcm[0x80], unit[UNIT_PCM], out[UNIT_PCM];
    M.pcm[0] = pcm;
    n_push = stop_push;
    for (unsigned n = 12; n <= 47; n += 35) {
        stop_hands = stop_release = stop_started = 0;
        cu_flush(CU_COLLECT);
        for (unsigned i = 0; i < n; i++) cu_put(unit, sizeof unit, mono_ms(), 1, 0);
        CU.state = CU_DIRECT;
        CU.st.fb = 3;
        CU.dev_last = __sync_fetch_and_add(&g_dev_frames, 0);
        pthread_t feeder, stop;
        if (pthread_create(&feeder, 0, stop_feeder, out)) abort();
        pthread_mutex_lock(&stop_mx);
        while (!stop_hands) pthread_cond_wait(&stop_cv, &stop_mx);
        pthread_mutex_unlock(&stop_mx);
        if (pthread_create(&stop, 0, stop_flush, 0)) abort();
        pthread_mutex_lock(&stop_mx);
        while (!stop_started) pthread_cond_wait(&stop_cv, &stop_mx);
        pthread_mutex_unlock(&stop_mx);
        for (int i = 0; i < 200; i++) {
            pthread_mutex_lock(&g_cu_mx);
            int stopped = CU.state == CU_IDLE;
            pthread_mutex_unlock(&g_cu_mx);
            if (stopped) break;
            usleep(1000);
        }
        pthread_mutex_lock(&stop_mx);
        stop_release = 1;
        pthread_cond_broadcast(&stop_cv);
        pthread_mutex_unlock(&stop_mx);
        pthread_join(feeder, 0);
        pthread_join(stop, 0);
        printf("Stop with %u fallback units: %d stock hand-offs\n", n, stop_hands);
        check(stop_hands == 1 && CU.n == 0 && CU.state == CU_IDLE, "Stop waits for only the in-flight hand-off");
    }
}

/* A queued decoder can keep producing PCM during a quiet link, and can stall on a clean link. */
static void separate_arrival_from_decode(void)
{
    static uint8_t aac_player[0x80], unit[UNIT_PCM];
    static const uint8_t adts[] = {0xff, 0xf1, 0x4c, 0x80, 0x01, 0x1f, 0xfc, 0};
    g_offer = 1;
    M.o_off = 1; /* the decoder is modeled; exercise the real media-push ingress only */
    M.path = PATH_OWN;
    construct_locked(aac_player, KIND_AAC);
    for (int wire_gap = 0; wire_gap <= 1; wire_gap++) {
        cu_flush(CU_COLLECT);
        CU.state = CU_RUN;
        CU.dev0 = 0;
        CU.dev_last = SEG;
        CU.down = CU_D0 * (UNIT_PCM / 4);
        __sync_lock_test_and_set(&g_dev_frames, SEG);
        unsigned ag = S.ag[0];
        g_p[find_locked(aac_player)].last = 0;
        for (int i = 0; i <= 11; i++) {
            g_now_ns += 20000000;
            if (!wire_gap || i == 0 || i == 11)
                gst_media_audio_player_push_buffer(aac_player, 0, adts, sizeof adts, 0, 0);
            CU.tick_ms = mono_ms(); /* feeder is healthy in this ingress-only fixture */
            if (wire_gap || i == 0 || i == 11) cu_put(unit, sizeof unit, mono_ms(), 1, 0);
        }
        char line[128];
        snprintf(line, sizeof line, "%s 220 ms gap: arrival histogram +%u, WIDE entries %u",
                 wire_gap ? "AAC ingress" : "PCM callback only", S.ag[0] - ag, CU.st.wide);
        check(S.ag[0] - ag == (unsigned)wire_gap && CU.st.wide == (unsigned)wire_gap, line);
    }
    cu_flush(CU_IDLE);
    g_offer = 0;
}

/* Real-time average with a decoder that alternates between falling behind and catching up.
 * 24/8500 is the independent review's 29.833/12.833 ms schedule. */
static void decoder_bursts(const char *const dev[2], char *line, size_t size)
{
    /* Repeat limits from 133fc11 and delay limits from a7968911 on these same schedules. */
    static const struct { int half, step_us; unsigned old_repeats[2]; int old_delay_ms[2]; } cases[] = {
        {12, 7000, {1, 1}, {371, 371}},
        {24, 8500, {1, 4}, {311, 392}},
        {36, 5000, {1, 4}, {323, 385}},
        {48, 5500, {2, 7}, {302, 398}}
    };
    for (int k = 0; k < 2; k++)
        for (int j = 0; j < N(cases); j++) {
            op_t ops[600] = {{'u', 200}};
            int used = 1, half = cases[j].half, step = cases[j].step_us;
            for (int left = 3400, slow = 1; left > 0; left -= half, slow = !slow) {
                ops[used++] = (op_t){'p', 21333 + (slow ? step : -step)};
                ops[used++] = (op_t){'u', left < half ? left : half};
            }
            model_t m = {k, 200000000, 0, 0, 0, 0, 0, 0};
            result_t r = run(m, ops, used, 1, -1, -1, -1, 0);
            int missing;
            unsigned repeated;
            count_units(0, &missing, &repeated);
            long long mean = delay_ms(200, 3400, 1);
            snprintf(line, size, "decoder burst %s %d x +/- %d us: missing %d, repeats %u, silence %lld, mean %lld ms, "
                     "cu_drop %u, cu_max %lld", dev[k], half, step, missing, repeated, r.sil_n,
                     mean, r.cu_drop, r.cu_max);
            check(missing == 0 && repeated <= cases[j].old_repeats[k] && r.sil_n == 0 && r.wide == 0
                  && mean <= cases[j].old_delay_ms[k], line);
        }
}

/* Once the decoder has PCM, consecutive units can arrive in real time from the first output.
 * The stock rings and device writes are the same as in the W40 sweep below. */
static void realtime_start_reserve(void)
{
    /* The decoder delivers the first post-gap unit separately, then catches up. */
    const op_t ops[] = {{'i', 21333}, {'u', 100}, {'g', 300}, {'p', 5000}, {'u', 1}, {'p', 21333},
                        {'b', 13}, {'u', 139}, {'g', 700}, {'p', 5000}, {'u', 1}, {'p', 21333},
                        {'b', 32}, {'u', 134}};
    const model_t buffered = {0}, direct = {.direct = 1};
    result_t d = run(direct, ops, N(ops), 1, 99, 239, -1, 0);
    long long direct_300 = D.sil_len[0], direct_700 = D.sil_len[1];
    result_t c = run(buffered, ops, N(ops), 1, 99, 239, -1, 0);
    int missing;
    unsigned repeated;
    count_units(0, &missing, &repeated);
    char line[240];
    snprintf(line, sizeof line, "W40 real-time Start on one simulated clock: 300 ms gap 0/%.1f ms, "
             "700 ms gap %.1f/%.1f ms (cushion/direct); reserve %lld/%lld ms, missing %d, repeats %u",
             direct_300 / 48., c.sil_frames / 48., direct_700 / 48.,
             c.reserve_ms[0], d.reserve_ms[0], missing, repeated);
    check(d.sil_n == 2 && c.sil_n == 1 && D.sil_ns[0] - sim_start_ns > g_arr_ns[239] &&
          c.sil_frames < direct_700
          && c.reserve_ms[0] - d.reserve_ms[0] >= (CU_START - 3) * 1024 / 48
          && !missing && !repeated && !c.cu_fb && !c.sdrop, line);
}

/* W47's steady stream, with a 45 ms lag between filling the stock ring and its first
 * device write. A steady decoded stream must keep its startup reserve without trims. */
static void realtime_start_steady(void)
{
    const op_t ops[] = {{'i', 21333}, {'u', 3600}};
    const model_t m = {.start_ns = 45000000};
    result_t r = run(m, ops, N(ops), 1, -1, -1, -1, 0);
    int missing;
    unsigned repeated;
    count_units(0, &missing, &repeated);
    char line[200];
    snprintf(line, sizeof line, "late clock on a paced Start: missing %d, repeats %u, silence %lld, cu_drop %u, "
             "maximum FIFO %lld", missing, repeated, r.sil_n, r.cu_drop, r.cu_max);
    check(!missing && !repeated && !r.sil_n && !r.cu_drop && !r.mode, line);
}

/* The receiver gate's digital silence must not become routing evidence on a repeat. */
static void repeated_silence_routing(void)
{
    int16_t silent[UNIT_PCM / 2] = {0}, next[UNIT_PCM / 2] = {0}, out[UNIT_PCM / 2];
    for (int sound = 0; sound <= 1; sound++) {
        long long now = mono_ms();
        cu_flush(CU_COLLECT);
        CU.state = CU_RUN;
        CU.dev0 = CU.dev_last = 0;
        CU.dev_ms = CU.rep_ms = now;
        int nz;
        cu_put((uint8_t *)silent, sizeof silent, now, 1, 0);
        unsigned handed = cu_next_locked((uint8_t *)out, now, 0, &nz);
        cu_pushed_locked(handed / 4, 0);
        now += CU_REP_MS;
        CU.deficit = 2 * (UNIT_PCM / 4);
        cu_account_locked(UNIT_PCM / 4, now);
        CU.tick_ms = now;
        next[0] = sound ? 1000 : 0;
        /* The feeder owns this hand-off. Sample its actual repeat decision
         * below, even if the decoder tries to assist while enqueuing. */
        pthread_mutex_lock(&g_feed_mx);
        cu_put((uint8_t *)next, sizeof next, now, 1, 0);
        pthread_mutex_unlock(&g_feed_mx);
        unsigned len = cu_next_locked((uint8_t *)out, now, 0, &nz);
        char line[180];
        snprintf(line, sizeof line, "digital silence repeat: fade sample %d, repeats %u, routing evidence %d (want %d)",
                 out[0], CU.st.rep, nz, sound);
        check(len == sizeof out && CU.st.rep == 1 && out[0] == next[0] && nz == sound, line);
    }
    cu_flush(CU_IDLE);
}

static void trim_fades_from_played_tail(void)
{
    int16_t played[UNIT_PCM / 2], dropped[UNIT_PCM / 2], next[UNIT_PCM / 2], out[UNIT_PCM / 2];
    for (unsigned i = 0; i < N(played); i++) {
        played[i] = i < N(played) - CU_XF * 2 ? 100 : 1000 + i % 2;
        dropped[i] = 3000;
        next[i] = 2000;
    }
    cu_flush(CU_COLLECT);
    CU.state = CU_RUN;
    CU.dev_last = CU.dev0 = 0; /* exercise the splice before installing a device clock */
    CU.rep_ms = mono_ms();
    int nz;
    cu_put((uint8_t *)played, sizeof played, mono_ms(), 1, 0);
    cu_next_locked((uint8_t *)out, mono_ms(), 0, &nz);
    cu_put((uint8_t *)dropped, sizeof dropped, mono_ms(), 1, 0);
    cu_put((uint8_t *)next, sizeof next, mono_ms(), 1, 0);
    cu_trim_locked(1, &CU.st.kdrop, mono_ms());
    unsigned len = cu_next_locked((uint8_t *)out, mono_ms(), 0, &nz);
    char line[180];
    snprintf(line, sizeof line, "trim fade from played tail: first stereo %d/%d, midpoint %d, first unfaded %d",
             out[0], out[1], out[CU_XF], out[CU_XF * 2]);
    check(len == sizeof out && CU.st.kdrop == 1 && out[0] == 1000 && out[1] == 1001
          && out[CU_XF] == 1500 && out[CU_XF * 2] == 2000, line);
    cu_flush(CU_IDLE);
}

/* W38's sink can start late, adding reserve before the planned gap. That reserve is healthy audio. */
static void w38_before_gap(void)
{
    const op_t ops[] = {{'u', 36}, {'a', 0}, {'u', 104}, {'g', 1200}, {'b', 56}, {'u', 236}};
    model_t m = {0, 300000000, 0, 0, 0, 0, 0, 0};
    result_t r = run(m, ops, N(ops), 0, 139, -1, -1, 0);
    int missing = 0;
    for (unsigned u = r.sdrop; u <= 139; u++) missing += D.unit_end_ns[u] == 0;
    char line[185];
    snprintf(line, sizeof line, "W38 before the planned gap: missing %d after Start, reserve %lld ms, silence %.1f ms",
             missing, r.reserve_ms[0], r.sil_ms10 / 10.);
    check(missing == 0 && r.sil_n == 1 && r.reserve_ms[0] >= CU_TIGHT * 1024 / 48, line);
}

static void bursts_after_wide(void)
{
    op_t ops[400] = {{'u', 34}, {'a', 0}, {'u', 166}, {'g', 240}, {'b', 11}, {'u', 6000}};
    int used = 6;
    for (int j = 0; j < 70; j++) {
        ops[used++] = (op_t){'p', j % 2 ? 12833 : 29833};
        ops[used++] = (op_t){'u', 24};
    }
    model_t m = {1, 200000000, 0, 0, 0, 0, 0, 0};
    result_t r = run(m, ops, used, 0, -1, -1, -1, 0);
    int missing;
    unsigned repeated;
    count_units(6200, &missing, &repeated);
    char line[220];
    snprintf(line, sizeof line, "decoder bursts after WIDE: missing %d, repeats %u, silence %lld, "
             "mean %lld ms, mode %d, WIDE entries %u", missing, repeated, r.sil_n,
             delay_ms(6200, 7800, 1), r.mode, r.wide);
    check(missing == 0 && repeated <= 4 && r.sil_n == 0 && r.mode == 0 && r.wide == 1
          && delay_ms(6200, 7800, 1) <= 385 + 1024 / 48, line);
}

/* the link-adaptive cushion (README "Playout cushion": TIGHT at a Start, WIDE around real gaps, back after
 * CU_CLEAN_MS) */
static void adaptive(const char *const dev[2], char *line, size_t size)
{
    for (int k = 0; k < 2; k++) {
        /* (1) a clean Start of W37's kind (the first drive's: 16..34 units waited for the activation): the pile above
         * CU_TIGHT goes at the first hand-off, the delay then stays TIGHT's, no silence */
        for (int pile = 16; pile <= 34; pile += 9) {
            op_t ops[] = {{'u', pile}, {'a', 0}, {'u', 3000}};
            model_t m = {k, 100000000, 0, 0, 0, 0, 0, 0};
            result_t r = run(m, ops, 3, 0, -1, -1, -1, 0);
            long long dmax = delay_ms(pile + 100, pile + 2900, 0), dmean = delay_ms(pile + 100, pile + 2900, 1);
            snprintf(line, size, "(1) %s, %d units before the activation: dropped at the Start %u, delay after it max %lld "
                     "mean %lld ms (the cushion's own estimate %lld), silences %lld, mode %d, WIDE entries %u", dev[k],
                     pile, r.sdrop, dmax, dmean, r.dly_ms, r.sil_n, r.mode, r.wide);
            /* at most TIGHT's cap + the stock chain's CU_D0 + one unit late (+ the dmix's 128 ms ahead) */
            check(r.sil_n == 0 && r.mode == 0 && r.wide == 0 && (int)r.sdrop >= pile - REQUIRED_FIFO
                  && (int)r.sdrop <= pile + 2 - REQUIRED_FIFO && dmax <= (REQUIRED_FIFO + REQUIRED_STOCK + 1) * 1024 * 1000 / 48000 + (k ? 128 : 0),
                  line);
        }
        /* (2) a clean Start in real time (the activation first, the first unit, 200 ms, then real time): no silence and
         * the delay of today's start (the direct push's: the device starts when the stock ring is full either way) */
        {
            op_t ops[] = {{'u', 3000}};
            model_t mc = {k, 100000000, 0, 0, 0, 0, 0, 0}, md = {k, 100000000, 1, 0, 0, 0, 0, 0};
            result_t c = run(mc, ops, 1, 1, -1, -1, -1, 0);
            long long dc = delay_ms(100, 2900, 1);
            result_t d = run(md, ops, 1, 1, -1, -1, -1, 0);
            long long dd = delay_ms(100, 2900, 1);
            snprintf(line, size, "(2) %s, a Start in real time: delay %lld ms with the cushion, %lld with the direct push; "
                     "silences %lld/%lld, mode %d, dropped at the Start %u", dev[k], dc, dd, c.sil_n, d.sil_n, c.mode,
                     c.sdrop);
            check(c.sil_n == 0 && c.mode == 0 && c.sdrop == 0 && dc >= dd - 30, line);
        }
        /* (3) TIGHT meets a 300 ms gap (and its backlog), then three 500 ms gaps 10 s apart: WIDE from the first, the
         * reserve rebuilt by the backlog after each silence */
        {
            op_t ops[] = {{'u', 34}, {'a', 0}, {'u', 466}, {'g', 300}, {'b', 14}, {'u', 470}, {'g', 500}, {'b', 23},
                          {'u', 470}, {'g', 500}, {'b', 23}, {'u', 470}, {'g', 500}, {'b', 23}, {'u', 1000}};
            model_t m = {k, 100000000, 0, 0, 0, 0, 0, 0};
            result_t r = run(m, ops, N(ops), 0, -1, -1, -1, 0);
            char at[160] = "";
            for (int i = 0; i < r.sil_n && i < 8; i++)
                snprintf(at + strlen(at), sizeof at - strlen(at), " %lld ms at %.1f s", D.sil_len[i] / 48,
                         (D.sil_ns[i] - 1000LL * 1000000000LL) / 1e9);
            /* the gaps end at about 10.9 s (300 ms), 21.3, 31.8 and 42.3 s (500 ms each) */
            long long first500 = 1000LL * 1000000000LL + g_arr_ns[1004], second500 = 1000LL * 1000000000LL + g_arr_ns[1498];
            int late = 0;
            for (int i = 0; i < r.sil_n && i < 8; i++) late += D.sil_ns[i] > second500 - 600000000LL;
            snprintf(line, size, "(3) %s, TIGHT, a 300 ms gap at about 10 s, then 500 ms gaps 10, 20 and 30 s after it: "
                     "silences %lld:%s; WIDE entries %u, mode %d, the delay after the last gap %lld ms (the first 500 ms "
                     "gap ends at %.1f s)", dev[k], r.sil_n, at, r.wide, r.mode, delay_ms(2700, 3200, 1),
                     (first500 - 1000LL * 1000000000LL) / 1e9);
            /* WIDE from the 300 ms gap; at most the first 500 ms gap is heard (TIGHT's reserve, about 0.35..0.45 s,
             * is less than 500 ms), its silence then rebuilds the reserve and the later ones are bridged */
            check(r.wide == 1 && r.mode == 1 && r.sil_n <= 2 && late == 0, line);
        }
        /* (4) 120 s clean after WIDE: shrink a unit every CU_SHRINK_MS, then TIGHT, no silence; (5) a gap during the
         * shrink: back to WIDE (no new entry), the shrink again 120 s later */
        for (int g = 0; g < 2; g++) {
            op_t ops[] = {{'u', 34}, {'a', 0}, {'u', 466}, {'g', 900}, {'b', 42}, {'u', g ? 6300 : 9000},
                          {'g', g ? 300 : 0}, {'b', g ? 14 : 0}, {'u', g ? 9000 : 10}};
            model_t m = {k, 100000000, 0, 0, 0, 0, 0, 0};
            result_t r = run(m, ops, N(ops), 0, -1, -1, -1, 0);
            int first2 = -1, first0 = -1, max2s = 0;
            for (int t = 0; t < SECS; t++) {
                if (first2 < 0 && D.mode_at[t] == 2) first2 = t;
                if (first2 >= 0 && first0 < 0 && D.mode_at[t] == 0) first0 = t;
                if (t >= 2 && (int)(D.kdrop_at[t] - D.kdrop_at[t - 2]) > max2s) max2s = (int)(D.kdrop_at[t] - D.kdrop_at[t - 2]);
            }
            snprintf(line, size, "(%d) %s, a 900 ms gap at 11 s then clean%s: shrinking from %d s, TIGHT from %d s, units "
                     "shrunk %u (at most %d in any 2 s), silences %lld after the gap's own, WIDE entries %u, mode at the end %d",
                     g ? 5 : 4, dev[k], g ? " with a 300 ms gap at about 145 s" : "", first2, first0, r.kdrop, max2s,
                     r.sil_n - 1, r.wide, r.mode);
            /* shrinking 120 s after the gap's end (about 11 s) or after the later gap (about 145 s), never more than one
             * unit per CU_SHRINK_MS, no silence but the 900 ms gap's own, one entry into WIDE, TIGHT at the end */
            check(max2s <= 1 && r.sil_n == 1 && r.wide == 1 && r.mode == 0 && r.kdrop >= 1
                  && (g ? first0 >= 265 : first2 >= 130 && first2 <= 133 && first0 > first2), line);
        }
        /* (6) W42's drift in WIDE (a 900 ms gap first): no silence */
        {
            op_t ops[] = {{'u', 42}, {'a', 0}, {'u', 100}, {'g', 900}, {'b', 42}, {'p', 21013}, {'u', 604},
                          {'p', 21653}, {'u', 3700}};
            model_t m = {k, 100000000, 0, 0, 0, 0, 0, 0};
            result_t r = run(m, ops, N(ops), 0, -1, -1, -1, 0);
            snprintf(line, size, "(6) %s, W42's drift after a 900 ms gap (WIDE): silences %lld (the gap's own: 1), cu_rep %u "
                     "cu_drop %u, mode %d", dev[k], r.sil_n, r.cu_rep, r.cu_drop, r.mode);
            check(r.sil_n == 1, line);
        }
        /* (8) a WIDE entry through an underrun alone: the source slows to 0.9 x real time (23.7 ms between units, no
         * gap near 200 ms): the repeat rule (one unit a second) cannot hold it, the FIFO and the stock chain run dry,
         * the device plays silence: WIDE (cu_wide 1) without any arrival gap of CU_GAP_MS */
        {
            op_t ops[] = {{'u', 34}, {'a', 0}, {'u', 300}, {'p', 23703}, {'u', 400}, {'p', 21333}, {'u', 300}};
            model_t m = {k, 100000000, 0, 0, 0, 0, 0, 0};
            result_t r = run(m, ops, N(ops), 0, -1, -1, -1, 0);
            long long gmax = 0;
            for (int u = 1; u < g_units; u++)
                if (u > 40 && g_arr_ns[u] - g_arr_ns[u - 1] > gmax) gmax = g_arr_ns[u] - g_arr_ns[u - 1];
            char at[160] = "";
            for (int i = 0; i < r.sil_n && i < 8; i++)
                snprintf(at + strlen(at), sizeof at - strlen(at), " %lld ms at %.1f s", D.sil_len[i] / 48,
                         (D.sil_ns[i] - 1000LL * 1000000000LL) / 1e9);
            snprintf(line, size, "(8) %s, the source at 0.9 x real time for 9.5 s (the longest interval %lld ms): WIDE "
                     "entries %u, mode %d, silences %lld:%s, cu_rep %u", dev[k], gmax / 1000000, r.wide, r.mode,
                     r.sil_n, at, r.cu_rep);
            check(gmax < CU_GAP_MS * 1000000LL && r.wide == 1 && r.mode == 1 && r.sil_n >= 1, line);
        }
        /* the time in WIDE after the Stop (cu_flush, as at the end of every run): the stretch closed there, not the
         * monotonic clock since 0 (gate W36 on da09494: cu_wide_ms=1539016102 after its Stop) */
        {
            op_t ops[] = {{'u', 34}, {'a', 0}, {'u', 100}, {'g', 900}, {'b', 42}, {'u', 300}};
            model_t m = {k, 100000000, 0, 0, 0, 0, 0, 0};
            run(m, ops, N(ops), 0, -1, -1, -1, 0);
            struct cu_stat st;
            unsigned drops;
            pthread_mutex_lock(&g_mx);
            cu_snapshot(&st, &drops);
            pthread_mutex_unlock(&g_mx);
            snprintf(line, size, "%s, after the Stop of a Start that went WIDE at about 3.8 s and stopped at about 12.3 s: mode %d, "
                     "time in WIDE %lld ms", dev[k], st.mode, st.wide_ms);
            check(st.wide_ms >= 8000 && st.wide_ms <= 9000, line);
        }
        /* (7) ordinary jitter (each unit up to 150 ms late) for 300 s: stays TIGHT, no silence */
        {
            op_t ops[] = {{'u', 34}, {'a', 0}, {'j', 150}, {'u', 14000}};
            model_t m = {k, 100000000, 0, 0, 0, 0, 0, 0};
            result_t r = run(m, ops, N(ops), 0, -1, -1, -1, 0);
            snprintf(line, size, "(7) %s, 300 s with every unit up to 150 ms late: WIDE entries %u, silences %lld, the "
                     "delay mean %lld max %lld ms, cu_drop %u cu_rep %u", dev[k], r.wide, r.sil_n, delay_ms(200, 14000, 1),
                     delay_ms(200, 14000, 0), r.cu_drop, r.cu_rep);
            check(r.wide == 0 && r.sil_n == 0 && r.cu_drop == 0, line);
        }
    }
}
static void review_pair(const char *name, model_t m, const op_t *ops, int nops, int act_first)
{
    char line[256];
    int missing, direct_missing;
    unsigned reps, direct_reps;
    result_t c = run(m, ops, nops, act_first, -1, -1, -1, 0);
    count_units(0, &missing, &reps);
    long long delay = delay_ms(200, g_units, 1);
    m.direct = 1;
    result_t d = run(m, ops, nops, act_first, -1, -1, -1, 0);
    count_units(0, &direct_missing, &direct_reps);
    snprintf(line, sizeof line,
             "%s: cushion/direct missing %d/%d repeats %u/%u silence %.1f/%.1f ms delay %lld/%lld ms; peak %lld",
             name, missing, direct_missing, reps, direct_reps, c.sil_ms10 / 10., d.sil_ms10 / 10.,
             delay, delay_ms(200, g_units, 1), c.cu_max);
    check(!missing && !direct_missing && !reps && c.sil_ms10 <= d.sil_ms10 + 214, line);
}

static const char *test_pcm_name(void *p)
{
    (void)p;
    return "androidautoMainAudio";
}

static long test_f2b(void *p, long frames)
{
    (void)p;
    return frames * 4;
}

static long test_epipe(void *p, const void *buf, unsigned long frames)
{
    (void)p; (void)buf; (void)frames;
    return -EPIPE;
}

static int overlap_play(void *p, int h, int a, int b)
{
    (void)p; (void)h; (void)a; (void)b;
    return 0;
}

static int overlap_stop(void *p, int h)
{
    gst_media_audio_player_play(p, h, 0, 0);
    return 0;
}

/* H3 injected extra units, with no compensating hold between bursts. This is
 * an overload fixture. Only the independent 47-unit cap may force bulk drops. */
static void repeated_surplus(void)
{
    const int sizes[] = {5, 12, 24, 40};
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < N(sizes); i++) {
            op_t ops[43] = {{'u', 36}, {'a', 0}, {'u', 100}};
            int used = 3;
            for (int burst = 0; burst < 20; burst++) {
                ops[used++] = (op_t){'b', sizes[i]};
                ops[used++] = (op_t){'u', 140 + sizes[i]};
            }
            const model_t m = {.dmix = k, .start_ns = 100000000};
            result_t r = run(m, ops, used, 0, -1, -1, -1, 0);
            char line[160];
            snprintf(line, sizeof line, "H3 20 extra bursts x %d, %s: FIFO %lld, drops %u, repeats %u, delay %lld ms",
                     sizes[i], k ? "dmix" : "gate", r.cu_max, r.cu_drop, r.cu_rep, delay_ms(200, g_units, 1));
            check(r.cu_max <= CU_CAP && r.cu_drop <= (unsigned)(20 * sizes[i]) && !r.sil_n && !r.cu_rep, line);
        }
}

/* A gap can drain the FIFO to target before the next AAC unit reveals its length. */
static void wide_target_during_gap(void)
{
    uint8_t unit[UNIT_PCM] = {0};
    long long now = mono_ms();
    cu_flush(CU_COLLECT);
    CU.state = CU_RUN;
    CU.dev_last = CU.dev0 = 0; /* fill the FIFO before installing the device clock below */
    CU.tick_ms = now;
    for (int i = 0; i <= CU_TIGHT; i++) cu_put(unit, sizeof unit, now, 1, 0);
    CU.dev0 = 0;
    CU.dev_last = SEG;
    CU.down = (CU_D0 - 1) * (UNIT_PCM / 4);
    CU.dev_ms = now;
    CU.st.wide = 1;
    CU.st.mode = 2;
    CU.wide_at = now - CU_CLEAN_MS - 2000;
    CU.aac_ms = now - 150;
    int nz;
    unsigned handed = cu_next_locked(unit, now, 0, &nz);
    unsigned before = CU.st.mode;
    cu_arrival(now + 90, 240);
    char line[170];
    snprintf(line, sizeof line, "W46 FIFO reached 12 during an open AAC gap: mode before next input %u, "
             "mode after %u, WIDE entries %u", before, CU.st.mode, CU.st.wide);
    check(handed == UNIT_PCM && CU.n == CU_TIGHT && before == 2 && CU.st.mode == 1 && CU.st.wide == 1, line);
    cu_flush(CU_IDLE);
}

static void review_cases(void)
{
    wide_target_during_gap();
    static const op_t steady[] = {{'i', 21333}, {'u', 10800}};
    static const op_t shorter[] = {{'i', 21333}, {'u', 700}};
    static const op_t wide[] = {{'i', 21333}, {'u', 200}, {'g', 900}, {'b', 42}, {'u', 11000}};
    const model_t dmix = {.dmix = 1, .start_ns = 100000000};
    schedule(steady, N(steady), 1, -1, 0);
    faults.separate_decode = 1;
    for (int u = 0; u < g_units; u++) {
        long long release = g_arr_ns[u - u % 140] + 300000000 + u % 140 * 2000000;
        faults.decode[u] = u >= 140 && release > g_arr_ns[u] ? release : g_arr_ns[u];
    }
    review_pair("B3.1 decoder 300 ms / 140 units, 2 ms catch-up", dmix, steady, N(steady), 1);
    faults.separate_decode = 0;
    repeated_surplus();
    char line[256];
    const op_t surplus[] = {{'u', 36}, {'a', 0}, {'u', 100}, {'b', 24}, {'u', 3000}};
    for (int k = 0; k < 2; k++) {
        const model_t m = {.dmix = k, .start_ns = 100000000};
        result_t r = run(m, surplus, N(surplus), 0, -1, -1, -1, 0);
        snprintf(line, sizeof line, "G3 permanent +24 units, %s: Start trims %u, drift trims %u, repeats %u, "
                 "silence %.1f ms, mean delay %lld ms", k ? "dmix" : "gate", r.sdrop, r.cu_drop, r.cu_rep,
                 r.sil_ms10 / 10., delay_ms(200, 3160, 1));
        check(r.cu_drop > 0 && r.cu_drop <= 24 && !r.sil_n && !r.cu_rep && !r.wide, line);
    }
    for (int duration = 270; duration <= 600; duration = duration == 270 ? 410 : duration == 410 ? 600 : 601) {
        faults.feed_until = duration * 1000000LL;
        snprintf(line, sizeof line, "B3.3 late initial feeder %d ms", duration);
        review_pair(line, dmix, shorter, N(shorter), 1);
    }
    faults.feed_from = 5000000000LL;
    const op_t late_activation[] = {{'u', 36}, {'a', 0}, {'u', 700}};
    for (int k = 0; k < 2; k++)
        for (int duration = 50; duration <= 800; duration *= 2) {
            const model_t m = {.dmix = k, .start_ns = 100000000};
            faults.feed_until = faults.feed_from + duration * 1000000LL;
            result_t c = run(m, late_activation, N(late_activation), 0, -1, -1, -1, 0);
            int missing;
            unsigned repeats;
            count_units((int)c.sdrop, &missing, &repeats);
            long long delay = delay_ms(200, 730, 1);
            result_t d = run((model_t){.dmix = k, .start_ns = 100000000, .direct = 1},
                             late_activation, N(late_activation), 0, -1, -1, -1, 0);
            snprintf(line, sizeof line, "G3 feeder stall %d ms, %s: missing after Start %d repeats %u "
                     "silence %.1f/%.1f ms delay %lld/%lld ms", duration, k ? "dmix" : "gate",
                     missing, repeats, c.sil_ms10 / 10., d.sil_ms10 / 10., delay, delay_ms(200, 730, 1));
            check(!missing && !repeats && c.sil_ms10 <= d.sil_ms10 + 214, line);
        }
    faults.feed_until = faults.feed_from + 150000000;
    review_pair("B3.3 feeder stall 150 ms", dmix, shorter, N(shorter), 1);
    faults.feed_from = faults.feed_until = 0;

    for (int n = 100; n <= 200; n += 100) {
        const model_t freezes = {.start_ns = 100000000, .lose_at = 5000000000LL, .lose_ns = 4000000000LL};
        faults.refusals = n;
        result_t c = run(freezes, shorter, N(shorter), 1, -1, -1, -1, 0);
        snprintf(line, sizeof line, "B3.2 %d requested refusals (%d observed), downstream/retained %.1f/%.1f units, sound after %.0f ms, silence %.1f ms",
                 n, refused, (double)review_down / 1024, (double)review_retained / 1024, (double)c.data_after_ms, c.sil_ms10 / 10.);
        check(c.cu_fb == 3 && review_down >= 0 && review_down <= review_retained + 2 * 1024
              && c.data_after_ms > 3000, line);
    }
    faults.refusals = 0;
    const model_t paced = {.start_ns = 45000000};
    run(paced, steady, N(steady), 1, -1, -1, -1, 0);
    snprintf(line, sizeof line, "B3.4 clean steady FIFO floor %lld (target %d)", fifo_floor, REQUIRED_FIFO);
    check(fifo_floor <= REQUIRED_FIFO, line);
    run(dmix, wide, N(wide), 1, -1, -1, -1, 0);
    snprintf(line, sizeof line, "B3.4 still playing at 225 s: mode %d, trims %u", D.mode_at[225], D.kdrop_at[225]);
    check(D.mode_at[225] == 0, line);

    uint8_t pcm[0x80] = {0}, unit[UNIT_PCM] = {0}, out[UNIT_PCM];
    pcm[ACTIVATED] = 1;
    M.pcm[0] = pcm;
    cu_flush(CU_COLLECT);
    CU.state = CU_RUN;
    CU.dev0 = 0;
    CU.dev_last = g_dev_frames;
    CU.dev_ms = mono_ms();
    CU.down = 4640;
    n_writei = test_epipe;
    n_pcm_name = test_pcm_name;
    n_f2b = test_f2b;
    S.push_ms = S.open = 1;
    unsigned before = S.xrun;
    snd_pcm_writei(0, unit, UNIT_PCM / 4);
    cu_tick(out);
    snprintf(line, sizeof line, "B3.5 -EPIPE: xrun +%u, WIDE %u mode %u", S.xrun - before, CU.st.wide, CU.st.mode);
    check(S.xrun == before + 1 && CU.st.wide == 1 && CU.st.mode == 1, line);

    uint32_t cfg[5] = {0, 0, 0, 0, MEDIA};
    uint8_t aac[0x80] = {0};
    const uint32_t *cfgp = cfg;
    memcpy(aac + PLAYER_CFG, &cfgp, sizeof cfgp);
    construct_locked(aac, KIND_AAC);
    M.aac = aac;
    M.pcm[0] = 0;
    S.st.play_ms = mono_ms() - 1;
    CU.st.max = 32;
    CU.st.drop = 4;
    CU.st.fb = 3;
    g_offer = 1;
    n_play = overlap_play;
    n_stop = overlap_stop;
    gst_media_audio_player_stop(aac, 0);
    snprintf(line, sizeof line, "B3.7 overlapping Start: finished max/drop/fb %lld/%u/%u, next Start open %d",
             S.ls.cu.max, S.ls.cu.drop, S.ls.cu.fb, !!S.st.play_ms);
    check(S.ls.cu.max == 32 && S.ls.cu.drop == 4 && S.ls.cu.fb == 3 && S.st.play_ms, line);
    cu_flush(CU_IDLE);
    memset(&M, 0, sizeof M);
    g_offer = 0;
    S.open = S.push_ms = 0;
}

/* True nominal media time does not change with input jitter or decoder stalls.
 * Run a second Start after cutting the first at the same wall time in both arms. Only
 * compare loss through the last audible ID of both arms when Stop deliberately cuts audio. */
static unsigned draw(unsigned *state, unsigned bound)
{
    *state = *state * 1664525u + 1013904223u;
    return (*state >> 8) % bound;
}

enum { SEQUENTIAL, LEGACY_OVERLAP, OVERLAP };

typedef struct {
    model_t m;
    unsigned gap_at, hold_at, jitter_state;
    int phone_ppm, ramp_ms, ramp_from_ms, rise_ms, plateau_ms, fall_ms;
    int gap, hold, jitter, feed_from, feed_until, cut_at, refusals;
    int boot, boot_refuse;
} seed_plan;

static seed_plan make_seed_plan(unsigned *state, int restart, int stress)
{
    seed_plan p = {0};
    p.m.dmix = draw(state, 2);
    p.m.start_ns = draw(state, 151) * 1000000LL;
    p.gap_at = 80 + draw(state, stress ? 130 : 25);
    p.hold_at = (stress ? 90 : 170) + draw(state, stress ? 130 : 35);
    p.gap = draw(state, 420);
    p.hold = draw(state, 300);
    unsigned freeze = draw(state, 10);
    if (freeze < 2 && !p.m.dmix) {
        p.m.lose_at = (stress ? 3600 : 7300) * 1000000LL;
        p.m.lose_ns = (freeze ? 1600 : 300) * 1000000LL;
        p.refusals = freeze ? (int)draw(state, 62) + 1 : 0;
    }
    p.feed_from = restart ? 0 : (stress ? 2700 : 5000) + draw(state, 1100);
    p.feed_until = p.feed_from + draw(state, 550);
    p.cut_at = restart ? 0 : (stress ? 5300 : 10300) + draw(state, stress ? 2700 : 1300);
    p.jitter_state = *state;
    p.jitter = 1;
    for (int u = 0; u < (stress ? 390 : 560); u++) draw(state, 40);
    return p;
}

static void prepare_seed_plan(seed_plan p, const op_t *ops, int nops, int count, int timed)
{
    const long long period = 21333000;
    unsigned state = p.jitter_state;
    faults.timed = timed;
    faults.boot_until = p.boot * 1000000LL;
    faults.boot_refuse_until = p.boot_refuse * 1000000LL;
    if (timed && p.refusals) {
        faults.refuse_from = p.m.lose_at;
        long long refusal_ms = 200 + (p.refusals - 1) * 40;
        long long stall = refusal_ms * 1000000LL;
        faults.refuse_until = p.m.lose_at + (stall > p.m.lose_ns ? stall : p.m.lose_ns);
    } else faults.refusals = p.refusals;
    faults.feed_from = p.feed_from * 1000000LL;
    faults.feed_until = p.feed_until * 1000000LL;
    faults.cut_at = p.cut_at * 1000000LL;
    schedule(ops, nops, 1, -1, 0);
    for (int u = 0; u < count; u++) {
        long long at = timed ? sample_time((long long)u * 1024, p.phone_ppm) : u * period;
        if (p.ramp_ms) {
            long long elapsed = at / 1000000 - p.ramp_from_ms;
            long long fall = elapsed - p.rise_ms - p.plateau_ms;
            if (elapsed >= 0 && fall < p.fall_ms) {
                long long offset = p.ramp_ms * 1000000LL;
                if (elapsed < p.rise_ms) offset = offset * elapsed / p.rise_ms;
                else if (fall >= 0) offset = offset * (p.fall_ms - fall) / p.fall_ms;
                at += offset;
            }
        }
        if (u < 560) at += p.jitter * draw(&state, 40) * 1000000LL;
        if ((unsigned)u >= p.gap_at && at < p.gap_at * period + p.gap * 1000000LL)
            at = p.gap_at * period + p.gap * 1000000LL;
        if (u && at < g_arr_ns[u - 1]) at = g_arr_ns[u - 1];
        g_arr_ns[u] = at;
        long long dec = at;
        if ((unsigned)u >= p.hold_at && dec < p.hold_at * period + p.hold * 1000000LL)
            dec = p.hold_at * period + p.hold * 1000000LL;
        if (dec < faults.boot_until) dec = faults.boot_until;
        if (u && dec < faults.decode[u - 1] + DECODE_NS) dec = faults.decode[u - 1] + DECODE_NS;
        faults.decode[u] = dec;
    }
    faults.separate_decode = 2; /* keep the generated AAC arrivals */
}

static unsigned bounded_losses(seed_plan p, result_t c, result_t d)
{
    const unsigned unit = UNIT_PCM / 4;
    unsigned loss_budget = 0;
    if (p.boot) {
        unsigned boot_units = d.first_sound_ms > 0 ? (d.first_sound_ms * 48 + unit - 1) / unit + 2 : 0;
        if (boot_units > CU_CAP) loss_budget = boot_units - CU_CAP;
        if (d.cap_units + d.direct_skips > loss_budget) loss_budget = d.cap_units + d.direct_skips;
    }
    if (p.m.lose_ns) {
        unsigned outage = p.refusals ? 200 + (p.refusals - 1) * 40 : 0;
        unsigned freeze = p.m.lose_ns / 1000000;
        if (outage < freeze) outage = freeze;
        /* A stopped sink can need a full ring and its configured startup
         * latency before it takes any more audio. */
        unsigned last_refusal = p.refusals ? 40 : 0;
        unsigned units = ((outage + last_refusal + p.m.start_ns / 1000000) * 48 +
                          c.freeze_backlog + RING + unit - 1) / unit;
        if (units > CU_CAP) loss_budget += units - CU_CAP;
    }
    return loss_budget;
}

static int run_seed_plan(seed_plan p, unsigned seed, int restart, int stress, int verbose,
                         unsigned *loss_limit)
{
    const int count = stress ? 390 : 560;
    const op_t ops[] = {{'i', 21333}, {'u', count}};
    model_t m = p.m;
    prepare_seed_plan(p, ops, N(ops), count, stress == OVERLAP);
    result_t c = run(m, ops, N(ops), 1, -1, -1, -1, 0);
    int cushion_refusals = refused;
    int last_c = -1;
    for (int u = 0; u < count; u++) {
        capped_cush[u] = capped[u] || skipped[u];
        played_cush[u] = D.unit_plays[u];
        if (played_cush[u]) last_c = u;
    }
    m.direct = 1;
    result_t d = run(m, ops, N(ops), 1, -1, -1, -1, 0);
    int last_d = -1, missing = 0, cap = 0, repeats = 0;
    for (int u = 0; u < count; u++)
        if (D.unit_plays[u]) last_d = u;
    for (int u = 0; u < count && (restart || (u <= last_c && u <= last_d)); u++) {
        if (D.unit_plays[u] && !played_cush[u]) {
            if (capped_cush[u]) cap++;
            else missing++;
        }
        if (played_cush[u]) repeats += played_cush[u] - 1;
    }
    long long pause_extra = c.forced_frames - d.forced_frames;
    long long restart_extra = c.frozen_shortage - d.frozen_shortage;
    long long forced = (pause_extra > 0 ? pause_extra : 0) + (restart_extra > 0 ? restart_extra : 0);
    /* Input averages one unit per device period. While both stock and
     * the decoder are progressing, bounded jitter earns no cap credit.
     * At boot the direct arm supplies the first possible sounding time.
     * A later clock stop adds its entry inventory and the scheduled
     * outage's arrivals. Leave one callback and one write at the edge. */
    unsigned lost = c.cap_units + c.direct_skips, loss_budget = bounded_losses(p, c, d);
    if (loss_limit) *loss_limit = loss_budget;
    if (verbose)
        printf("CAP seed %u Start %d: cap %u/%u, catch-up %u/%u, cushion loss budget %u\n",
               seed, restart + 1, c.cap_units, d.cap_units, c.direct_skips, d.direct_skips, loss_budget);
    int ok = missing == 0 && lost <= loss_budget && c.sil_frames + c.resume_frames <= d.sil_frames + d.resume_frames + forced + UNIT_PCM / 4 &&
             repeats <= 1
             && c.cu_max <= CU_CAP && c.peak_chain <= (HOLD + CU_CAP + CU_PRIME) * 1024
             && (!restart || c.dly_ms < 1250);
    if (verbose > 1 || (verbose && !ok))
        printf("SEED %u Start %d %s: missing %d cap %d repeats %d silence %.1f/%.1f ms FIFO %lld delay %lld ms "
               "stock peak %lld units; clock freeze %lld ms, refusals %d/%d; last ID %d/%d; "
               "feeder %lld..%lld ms, decoder %lld ms at %u, "
               "gap %d ms at %u; forced %.1f/%.1f ms; first sound %lld/%lld ms, boot %d/%d ms; "
               "waiting for restart %.1f/%.1f ms (forced %.1f/%.1f); lost %u/%u, silence budget %.1f ms\n",
               seed, restart + 1, m.dmix ? "dmix" : "gate", missing, cap, repeats,
               c.sil_ms10 / 10., d.sil_ms10 / 10., c.cu_max, c.dly_ms, c.peak_chain / 1024, m.lose_ns / 1000000,
               cushion_refusals, refused, last_c, last_d, faults.feed_from / 1000000, faults.feed_until / 1000000,
               (long long)p.hold, p.hold_at, p.gap, p.gap_at, c.forced_frames / 48., d.forced_frames / 48.,
               c.first_sound_ms, d.first_sound_ms, p.boot, p.boot_refuse, c.resume_frames / 48., d.resume_frames / 48.,
               c.frozen_shortage / 48., d.frozen_shortage / 48., lost, loss_budget,
               (d.sil_frames + d.resume_frames + forced + UNIT_PCM / 4) / 48.);
    memset(&faults, 0, sizeof faults);
    return !ok;
}

static int shrink_seed(unsigned seed)
{
    unsigned state = seed;
    seed_plan p = make_seed_plan(&state, 0, 1);
    if (!run_seed_plan(p, seed, 0, 1, 1, 0)) return 1;
    /* Preserve the clock/refusal regime while deleting unrelated faults, then
     * shorten the remaining faults one millisecond at a time. */
    int changed;
    do {
        changed = 0;
        seed_plan q = p;
#define REDUCE(field, value) do { \
    q = p; q.field = (value); \
    if (q.field != p.field && run_seed_plan(q, seed, 0, 1, 0, 0)) p = q, changed = 1; \
} while (0)
        REDUCE(gap, 0);
        REDUCE(hold, 0);
        REDUCE(feed_until, p.feed_from);
        REDUCE(jitter, 0);
        REDUCE(m.start_ns, 0);
        if (p.gap) REDUCE(gap, p.gap - 1);
        if (p.hold) REDUCE(hold, p.hold - 1);
        if (p.feed_until > p.feed_from) REDUCE(feed_until, p.feed_until - 1);
#undef REDUCE
    } while (changed);
    printf("Reduced seed %u (%s, start latency %lld ms, jitter %s, Stop %d ms):\n",
           seed, p.m.dmix ? "dmix" : "gate", p.m.start_ns / 1000000, p.jitter ? "on" : "off", p.cut_at);
    run_seed_plan(p, seed, 0, 1, 2, 0);
    return 0;
}

/* After a joint stall the decoder can get its first callback before the
 * second missed tick. If the hardware has used the last accepted unit, this
 * callback is the first chance to put sound back in the stock chain. */
static void decoder_at_dry_tick(void)
{
    static uint8_t pcm[0x80], unit[UNIT_PCM], buf[UNIT_PCM];
    g_now_ns = 1000LL * 1000000000LL;
    g_cu_thread = 1;
    M.pcm[0] = pcm;
    pcm[ACTIVATED] = 1;
    n_push = test_push;
    memset(&D, 0, sizeof D);
    retry_n = retry_head = refused = 0;
    cu_flush(CU_COLLECT);
    int32_t id = 1;
    memcpy(unit + UNIT_PCM - 4, &id, sizeof id);
    CU.waiting = 0;
    cu_put(unit, sizeof unit, mono_ms(), 1, 0);
    CU.dev0 = 0;
    CU.dev_last = 1024;
    CU.down = 1024;
    CU.dev_ms = CU.tick_ms = mono_ms();
    CU.state = CU_RUN;
    g_now_ns += (CU_TICK_US + 1) * 1000LL;
    __sync_lock_test_and_set(&g_dev_frames, 2048);
    id++;
    memcpy(unit + UNIT_PCM - 4, &id, sizeof id);
    cu_put(unit, sizeof unit, mono_ms(), 1, 0);
    char line[128];
    snprintf(line, sizeof line, "decoder at first dry tick: %lld stock frames before the next feeder tick", D.chain);
    check(D.chain >= 1024, line);
    cu_tick(buf);
    CU.state = CU_EMPTY;
    CU.waiting = 1;
    CU.down = 0;
    long long before = D.chain;
    id++;
    memcpy(unit + UNIT_PCM - 4, &id, sizeof id);
    cu_put(unit, sizeof unit, mono_ms(), 1, 0);
    snprintf(line, sizeof line, "decoder wakes an empty FIFO during a feeder pause: %lld stock frames",
             D.chain - before);
    check(D.chain == before + UNIT_PCM / 4, line);
    cu_flush(CU_IDLE);
}

/* Allow one unit of phase quantisation after a discontinuity. Also enforce
 * an absolute ceiling independent of the implementation under test. */
static long long playout_ceiling_ms(int dmix)
{
    return ((REQUIRED_FIFO + REQUIRED_STOCK + 1) * 1024 + SEG + (dmix ? DMIX_BUF : 0)) / 48;
}

/* Two complete 1024-frame units at 48 kHz, rounded up to nanoseconds. */
#define PHASE_NS 42666667LL

/* Replay each episode against the same unperturbed Start, then direct push.
 * Compare every ID and every sounding endpoint through five live seconds.
 * The relative-rate allowance is one 1024-frame splice per unit of drift. */
static int finite_episode(seed_plan p, unsigned seed)
{
    enum { COUNT = 13500, TAIL = 9000 };
    op_t ops[] = {{'u', COUNT}};
    unsigned state = seed;
    p.cut_at = 0;
    p.phone_ppm = (int)draw(&state, 201) - 100;
    p.ramp_ms = 100 + (int)draw(&state, 71);
    p.ramp_from_ms = 54000 + (int)draw(&state, 6001);
    p.rise_ms = 500 + (int)draw(&state, 1501);
    p.plateau_ms = 12000 + (int)draw(&state, 4001);
    p.fall_ms = 500 + (int)draw(&state, 1501);
    if ((seed / 2) % 4 == 0) {
        /* A finite ramp can outlast several clock-estimation windows. */
        p.ramp_from_ms = 16000;
        p.rise_ms = 8000 + (int)draw(&state, 12001);
        p.fall_ms = 8000 + (int)draw(&state, 12001);
    }
    int device_ppm = seed & 1 ? 0 : -p.phone_ppm;
    if (device_ppm) p.phone_ppm = 0;
    seed_plan clean = {.m = {.dmix = p.m.dmix, .start_ns = p.m.start_ns}, .phone_ppm = p.phone_ppm};
    prepare_seed_plan(clean, ops, N(ops), COUNT, 1);
    faults.device_ppm = device_ppm;
    run(clean.m, ops, N(ops), 1, -1, -1, -1, 0);
    long long target[COUNT - TAIL];
    for (int u = TAIL; u < COUNT; u++)
        target[u - TAIL] = D.unit_plays[u] ? D.unit_end_ns[u] - g_arr_ns[u] : 0;
    prepare_seed_plan(p, ops, N(ops), COUNT, 1);
    model_t direct = p.m;
    direct.direct = 1;
    result_t d = run(direct, ops, N(ops), 1, -1, -1, -1, 0);
    result_t c = run(p.m, ops, N(ops), 1, -1, -1, -1, 0);
    const long long unit_ns = 1024000000000LL / 48000;
    long long max_err = 0, max_delay = 0;
    unsigned samples = 0;
    long long deadline = (p.ramp_from_ms + p.rise_ms + p.plateau_ms + p.fall_ms + 200000LL) * 1000000;
    for (int u = TAIL; u < COUNT; u++) {
        if (g_arr_ns[u] < deadline || !D.unit_plays[u] ||
            D.unit_end_ns[u] > sim_start_ns + g_arr_ns[COUNT - 1]) continue;
        long long end = D.unit_end_ns[u] - sim_start_ns - g_arr_ns[u];
        if (end > max_delay) max_delay = end;
        if (!target[u - TAIL]) continue;
        samples++;
        long long err = llabs(end + sim_start_ns - target[u - TAIL]);
        if (err > max_err) max_err = err;
    }
    int ppm = p.phone_ppm - device_ppm;
    unsigned drift_units = (abs(ppm) * (long long)COUNT + 999999) / 1000000;
    unsigned opening = D.preactivation > REQUIRED_FIFO ? D.preactivation - REQUIRED_FIFO : 0;
    unsigned recovery = 0, drops = 0, repeats = 0, bounded = 0;
    int isolated = 1;
    long long previous = -1;
    for (int u = 0; u < COUNT; u++) {
        unsigned plays = D.unit_plays[u];
        if (plays == 1) continue;
        if (!plays) {
            if ((unsigned)u < opening) continue;
            if (D.recovered[u]) { recovery++; continue; }
            if (capped[u] || skipped[u]) { bounded++; continue; }
            drops++;
        } else repeats += plays - 1;
        if (!ppm || plays > 2 || (previous >= 0 && g_arr_ns[u] - previous < unit_ns * 500000 / abs(ppm)))
            isolated = 0;
        previous = g_arr_ns[u];
    }
    long long silence = c.sil_frames + c.resume_frames;
    long long budget = d.sil_frames + d.resume_frames + 1024;
    if (c.forced_frames > d.forced_frames) budget += c.forced_frames - d.forced_frames;
    if (c.frozen_shortage > d.frozen_shortage) budget += c.frozen_shortage - d.frozen_shortage;
    int edits_ok = !D.reversed && !D.unpaced_trim && isolated && c.sdrop == opening &&
                   recovery == c.kdrop && bounded == c.cap_units + c.direct_skips &&
                   bounded <= bounded_losses(p, c, d) && drops + D.fifo_capped == c.cu_drop &&
                   drops <= (ppm > 0 ? drift_units : 0) && repeats <= (ppm < 0 ? drift_units : 0);
    int steady = D.last_wide < sim_start_ns + deadline && D.last_hole_end < sim_start_ns + deadline &&
                 D.last_trim_ns < sim_start_ns + deadline && c.mode == 0;
    int ok = samples >= 235 && max_delay <= playout_ceiling_ms(p.m.dmix) * 1000000 &&
             max_err <= PHASE_NS && steady && edits_ok && silence <= budget;
    if (!ok)
        printf("FAIL finite seed %u %s: peak %.3f/%lld ms, clean error %.3f ms, "
               "steady %d, silence %.3f/%.3f ms, edits %d: cap %u, start %u, recovery %u, "
               "drift -%u/+%u at %+d ppm, freeze %lld ms, boot %d ms\n",
               seed, p.m.dmix ? "dmix" : "gate", max_delay / 1e6, playout_ceiling_ms(p.m.dmix),
               max_err / 1e6, steady, silence / 48., budget / 48., edits_ok, bounded, opening, recovery,
               drops, repeats, ppm, p.m.lose_ns / 1000000, p.boot);
    memset(&faults, 0, sizeof faults);
    return !ok;
}

/* Every synthetic fault ends by unit 560. Leave at most CU_CLEAN_MS for
 * WIDE, one initial above-target window, then one window per possible trim.
 * The stock queue can take up to one retry list, one full FIFO and priming
 * to drain before ordinary pacing resumes. The check samples live output. */
static int overlap_settles(seed_plan p, unsigned seed, unsigned loss_limit)
{
    enum { PERIOD_US = 21333, LAST_FAULT_UNIT = 560,
           RECOVERY_MS = CU_CLEAN_MS + (CU_CAP - CU_TIGHT + 1) * CU_SHRINK_MS +
                         ((HOLD + CU_CAP + CU_PRIME) * 1024 + 47) / 48,
           CHECK_UNIT = LAST_FAULT_UNIT + (RECOVERY_MS * 1000LL + PERIOD_US - 1) / PERIOD_US,
           COUNT = CHECK_UNIT + 160 };
    const op_t ops[] = {{'i', PERIOD_US}, {'u', COUNT}};
    p.cut_at = 0;
    prepare_seed_plan(p, ops, N(ops), COUNT, 1);
    result_t c = run(p.m, ops, N(ops), 1, -1, -1, -1, 0);
    long long delay = delay_ms(CHECK_UNIT, CHECK_UNIT + 80, 0);
    /* The unit can arrive after a feeder tick and its final frame after
     * a segment boundary. dmix can already have its whole hardware buffer. */
    long long limit = ((REQUIRED_FIFO + REQUIRED_STOCK + 1) * (UNIT_PCM / 4) + SEG +
                       (p.m.dmix ? DMIX_BUF : 0)) / 48;
    int sample_sec = (CHECK_UNIT + 40) * PERIOD_US / 1000000;
    int mode = D.mode_at[sample_sec];
    unsigned missing = 0;
    for (int u = 0; u < COUNT; u++)
        missing += !D.unit_plays[u] && !capped[u] && !skipped[u];
    /* The short comparison ends before WIDE can trim. Every uncapped
     * deletion on this older schedule must be a recorded WIDE trim. */
    printf("CAP seed %u settling: cap %u, catch-up %u, cushion loss budget %u\n",
           seed, c.cap_units, c.direct_skips, loss_limit);
    int ok = delay >= 0 && delay <= limit && c.cu_max <= CU_CAP && c.cu_rep <= 1 &&
             c.cap_units + c.direct_skips <= loss_limit && missing == c.kdrop && c.peak_chain <= (HOLD + CU_CAP + CU_PRIME) * (UNIT_PCM / 4);
    if (!ok)
        printf("SEED %u settle: delay %lld/%lld ms %d ms after last fault; mode %d, FIFO %lld, stock %lld; "
               "uncapped missing %u, WIDE trims %u, repeats %u\n",
               seed, delay, limit, RECOVERY_MS, mode, c.cu_max, c.peak_chain / (UNIT_PCM / 4),
               missing, c.kdrop, c.cu_rep);
    memset(&faults, 0, sizeof faults);
    return !ok;
}

static void late_assist_at_frozen_clock(void)
{
    static uint8_t unit[UNIT_PCM], out[UNIT_PCM];
    cu_flush(CU_COLLECT);
    CU.tick_ms = mono_ms();
    cu_put(unit, sizeof unit, mono_ms(), 1, 0);
    CU.state = CU_RUN;
    CU.dev0 = 0;
    CU.dev_last = 1024;
    CU.dev_ms = mono_ms() - CU_CLOCK_GRACE_MS;
    CU.down = CU_PRIME * (UNIT_PCM / 4);
    int nz;
    unsigned handed = cu_next_locked(out, mono_ms(), 1, &nz);
    char line[128];
    snprintf(line, sizeof line, "late assistant with frozen clock and full stock prime: %u more frames", handed / 4);
    check(!handed && CU.n == 1, line);
    cu_flush(CU_IDLE);
}

static void assist_keeps_gate_limits(void)
{
    static uint8_t unit[UNIT_PCM], pcm[0x80], out[UNIT_PCM];
    const unsigned frames = UNIT_PCM / 4;
    long long now = mono_ms();
    int32_t id = 1;
    memcpy(unit + UNIT_PCM - 4, &id, sizeof id);
    n_push = test_push;
    M.pcm[0] = pcm;
    pcm[ACTIVATED] = 1;

    memset(&D, 0, sizeof D);
    cu_flush(CU_COLLECT);
    for (unsigned n = 0; n < CU_START; n++) cu_put(unit, sizeof unit, now, 1, 0);
    CU.dev_last = CU.dev0 = 0;
    CU.tick_ms = now - CU_TICK_US / 1000;
    __sync_lock_test_and_set(&g_dev_frames, 0);
    cu_tick(out);
    char line[140];
    snprintf(line, sizeof line, "W40 first priming tick: %lld units (want 1)", D.chain / frames);
    check(D.chain == frames, line);
    g_now_ns += 1000000;
    cu_tick(out);
    snprintf(line, sizeof line, "W40 decoder and feeder share a priming interval: %lld units", D.chain / frames);
    check(D.chain == frames, line);
    cu_flush(CU_IDLE);
    g_now_ns -= 1000000;

    memset(&D, 0, sizeof D);
    cu_flush(CU_COLLECT);
    CU.waiting = 0;
    for (unsigned n = 0; n < CU_CAP; n++) cu_put(unit, sizeof unit, now, 1, 0);
    CU.state = CU_RUN;
    CU.dev0 = 0;
    CU.dev_last = frames;
    CU.down = CU_D0 * frames;
    CU.tick_ms = now - CU_ASSIST_MS;
    CU.due_ms = now;
    __sync_lock_test_and_set(&g_dev_frames, frames);
    cu_put(unit, sizeof unit, now, 1, 0);
    snprintf(line, sizeof line, "bulk assist at the first missed tick: %lld stock units (want 0)", D.chain / frames);
    check(D.chain == 0, line);
    g_now_ns += 22000000;
    cu_put(unit, sizeof unit, mono_ms(), 1, 0);
    snprintf(line, sizeof line, "bulk assist at the second missed tick: %lld stock units", D.chain / frames);
    check(D.chain > 0, line);
    g_now_ns -= 22000000;
    CU.due_ms = 0;
    CU.tick_ms = now;
    for (unsigned n = 0; n < CU_CAP; n++) cu_put(unit, sizeof unit, now, 1, 0);
    long long retained = CU.down / frames + CU.n;
    snprintf(line, sizeof line, "W39 burst after decoder assistance: %lld retained units (limit %d)",
             retained, CU_CAP + CU_D0);
    check(retained <= CU_CAP + CU_D0, line);
    cu_flush(CU_IDLE);
}

static void account_for_displaced_reserve(void)
{
    static uint8_t unit[UNIT_PCM];
    const unsigned frames = UNIT_PCM / 4;
    long long now = mono_ms();
    char line[140];
    for (int shrinking = 0; shrinking <= 1; shrinking++) {
        cu_flush(CU_COLLECT);
        CU.tick_ms = now;
        for (unsigned n = 0; n < CU_TIGHT + !shrinking; n++) cu_put(unit, sizeof unit, now, 1, 0);
        CU.state = CU_RUN;
        CU.st.sdrop = shrinking ? 0 : 21;
        CU.st.mode = shrinking ? 2 : 0;
        CU.down = (CU_D0 + (shrinking ? 6 : 0)) * frames;
        CU.dev0 = 0;
        CU.dev_last = frames;
        CU.dev_ms = now;
        CU.act_ms = now - 8000;
        CU.aac_ms = CU.aac0_ms = now;
        CU.above_ms = now - CU_SHRINK_MS;
        cu_account_locked(frames, now);
        if (shrinking) {
            snprintf(line, sizeof line, "W46 displaced reserve: recovery trim count %u", CU.st.kdrop);
            check(CU.st.kdrop == 1 && CU.st.mode == 2, line);
        } else {
            snprintf(line, sizeof line, "W44 paced after an activation trim: mode %u", CU.st.mode);
            check(CU.st.mode == 0, line);
        }
    }
    cu_flush(CU_COLLECT);
    CU.tick_ms = now;
    for (unsigned n = 0; n < CU_TIGHT; n++) cu_put(unit, sizeof unit, now, 1, 0);
    CU.state = CU_RUN;
    CU.down = (CU_D0 + 1) * frames;
    CU.dev_last = frames;
    CU.dev_ms = now;
    CU.act_ms = now - 8000;
    CU.aac_ms = CU.aac0_ms = now;
    CU.above_ms = now - CU_SHRINK_MS;
    cu_account_locked(frames, now);
    snprintf(line, sizeof line, "W47 clean FIFO on target with one extra stock unit: mode %u", CU.st.mode);
    check(CU.st.mode == 0, line);
    cu_flush(CU_IDLE);
}

static const seed_plan pre_blackout_gap = {
    .gap_at = 158, .gap = 149, .feed_from = 3393, .feed_until = 3519, .cut_at = 7765
};

static void realistic_clock_drift(void)
{
    const model_t dmix = {.dmix = 1, .start_ns = 100000000};
    const op_t slow[] = {{'i', 21333}, {'u', 600}, {'p', 21344}, {'u', 86000}};
    result_t c = run(dmix, slow, N(slow), 1, -1, -1, -1, 0);
    model_t direct = dmix;
    direct.direct = 1;
    result_t d = run(direct, slow, N(slow), 1, -1, -1, -1, 0);
    char line[256];
    snprintf(line, sizeof line, "500 ppm slow for 30 minutes: %.1f/%.1f ms silence (%lld cushioned holes), %u repeats",
             c.sil_frames / 48., d.sil_frames / 48., c.sil_n, c.cu_rep);
    check(!c.sil_n && c.cu_rep > 0 && c.cu_rep <= 48, line);

    const op_t fast[] = {{'i', 21333}, {'u', 180}, {'g', 2400}, {'b', 112}, {'u', 11500},
                         {'p', 21323}, {'u', 28000}, {'p', 21333}, {'u', 12000}};
    c = run(dmix, fast, N(fast), 1, -1, -1, -1, 0);
    long long clean = delay_ms(50, 170, 1);
    long long gap = delay_ms(11100, 11400, 1);
    long long settled = delay_ms(50000, 51200, 1);
    snprintf(line, sizeof line, "485 ppm fast after a gap: clean %lld ms, after gap %lld ms, settled %lld ms, "
             "mode %d/%d, drops %u, WIDE trims %u",
             clean, gap, settled, D.mode_at[240], D.mode_at[1080], c.cu_drop, c.kdrop);
    long long limit = ((REQUIRED_FIFO + REQUIRED_STOCK + 1) * (UNIT_PCM / 4) + SEG + DMIX_BUF) / 48;
    check(gap >= 0 && settled >= 0 && settled <= gap + 2 * CU_TICK_MS && settled <= limit
          && D.mode_at[240] == 0 && D.mode_at[1080] == 0, line);

    const op_t balanced[] = {{'i', 21333}, {'u', 1100}};
    const seed_plan jitter = {.m = dmix, .gap = 148, .gap_at = 295, .hold = 280, .hold_at = 289};
    prepare_seed_plan(jitter, balanced, N(balanced), 1100, 1);
    c = run(dmix, balanced, N(balanced), 1, -1, -1, -1, 0);
    snprintf(line, sizeof line, "balanced 148 ms arrival hold and 280 ms decoder hold: %u repeats, %u drops, %.1f ms silence",
             c.cu_rep, c.cu_drop, c.sil_frames / 48.);
    check(!c.cu_rep && !c.cu_drop && !c.sil_n, line);
    memset(&faults, 0, sizeof faults);
}

/* Independently clock the source and sink. Count the IDs that reached the
 * device while the stream was live, including every ordinary clock edit. */
static void clock_case_at(int dmix, int pile, int phone, int device, int ramp, int gap, int from_ms)
{
    const int count = 338000; /* includes the complete second hour at either rate */
    const op_t ops[] = {{'u', count}};
    seed_plan p = {.m = {.dmix = dmix, .start_ns = 100000000},
                   .phone_ppm = phone, .gap_at = 2813, .gap = gap, .ramp_ms = ramp, .ramp_from_ms = from_ms,
                   .rise_ms = 1000, .plateau_ms = 19000};
    prepare_seed_plan(p, ops, N(ops), count, 1);
    faults.device_ppm = device;
    g_act_at[0] = pile == 0;
    g_act_at[pile] = 1;
    static long long clean_end[MAXU];
    if (ramp || gap) {
        seed_plan clean = p;
        clean.gap = clean.ramp_ms = 0;
        prepare_seed_plan(clean, ops, N(ops), count, 1);
        g_act_at[0] = pile == 0;
        g_act_at[pile] = 1;
        run(clean.m, ops, N(ops), 1, -1, -1, -1, 0);
        memcpy(clean_end, D.unit_end_ns, count * sizeof *clean_end);
        prepare_seed_plan(p, ops, N(ops), count, 1);
        g_act_at[0] = pile == 0;
        g_act_at[pile] = 1;
    }
    long long tail[2], early[2], holes[2], max_error = 0, fixed_error = 0;
    const int clean_ms = dmix && !pile ? 441 : 398;
    long long end_ns = gap ? g_arr_ns[p.gap_at] :
                       ramp ? (from_ms + p.rise_ms + p.plateau_ms + p.fall_ms) * 1000000LL : 0;
    long long deadline = end_ns + 200000000000LL;
    unsigned lost = 0, dup = 0, max_plays = 0, hourly[2][2] = {{0}};
    int missing[2] = {0};
    unsigned repeats[2] = {0};
    long long last_edit = 0, min_spacing = (1LL << 62);
    result_t c = {0};
    for (int direct = 0; direct <= 1; direct++) {
        p.m.direct = direct;
        result_t r = run(p.m, ops, N(ops), 1, -1, -1, -1, 0);
        holes[direct] = r.sil_n;
        if (!phone && !device) count_units(0, &missing[direct], &repeats[direct]);
        early[direct] = delay_ms(1800, 2200, 1);
        tail[direct] = delay_ms(count - 220, count - 120, 1);
        if (direct) continue;
        c = r;
        for (int u = pile; u < count - 100; u++) {
            if (g_arr_ns[u] >= 7200000000000LL) break;
            int hour = g_arr_ns[u] >= 3600000000000LL;
            if (!phone && !device && D.unit_end_ns[u] &&
                g_arr_ns[u] >= deadline) {
                long long err = llabs(D.unit_end_ns[u] - sim_start_ns - g_arr_ns[u] - clean_ms * 1000000LL);
                if (err > fixed_error) fixed_error = err;
            }
            if ((gap || ramp) && g_arr_ns[u] >= deadline && clean_end[u] && D.unit_end_ns[u]) {
                long long err = llabs(D.unit_end_ns[u] - clean_end[u]);
                if (err > max_error) max_error = err;
            }
            if (D.unit_plays[u] > max_plays) max_plays = D.unit_plays[u];
            if (D.unit_plays[u] != 1) {
                if (last_edit && g_arr_ns[u] - last_edit < min_spacing)
                    min_spacing = g_arr_ns[u] - last_edit;
                last_edit = g_arr_ns[u];
            }
            if (D.unit_plays[u] == 0) lost++, hourly[hour][0]++;
            if (D.unit_plays[u] > 1) dup += D.unit_plays[u] - 1, hourly[hour][1] += D.unit_plays[u] - 1;
        }
    }
    int net = phone - device;
    unsigned budget = (abs(net) * 3600LL * 48000 + 1024000000 - 1) / 1024000000;
    char line[350];
    snprintf(line, sizeof line, "%s pile=%d phone=%+d device=%+d ramp=%d gap=%d: before %lld/%lld settled %lld/%lld ms, "
             "holes %lld/%lld, trims/repeats %u/%u + %u/%u, closest %.1f s, delay error %.1f ms",
             dmix ? "dmix" : "gate", pile, phone, device, ramp, gap, early[0], early[1], tail[0], tail[1],
             holes[0], holes[1], hourly[0][0], hourly[0][1], hourly[1][0], hourly[1][1],
             min_spacing == (1LL << 62) ? 0.0 : min_spacing / 1e9, max_error / 1e6);
    int ok = max_plays <= 2 && (!c.sil_n || gap) && tail[0] > 0 && tail[0] <= playout_ceiling_ms(dmix) + (net ? 1024 / 48 : 0) &&
             c.sdrop == (unsigned)(pile > REQUIRED_FIFO ? pile - REQUIRED_FIFO : 0);
    if (ramp || gap) ok &= max_error <= PHASE_NS;
    if (!net) {
        /* At 100 ms sink startup, delay to the last frame is 398 ms at
         * the twelve-unit target on the gate device and for a waiting
         * dmix Start. The six-unit paced dmix prime gives 441 ms. */
        ok &= fixed_error <= (gap || ramp ? PHASE_NS : 1000000);
        ok &= llabs(tail[0] - clean_ms) <= (gap || ramp ? 43 : 1) && !dup && lost == c.kdrop;
    } else {
        long long clock_target = !pile && dmix && phone >= 16 ? clean_ms - 21 : clean_ms;
        ok &= llabs(tail[0] - clock_target) <= 22;
        for (int h = 0; h < 2; h++)
            ok &= hourly[h][net > 0 ? 0 : 1] <= budget + (h ? 0 : 1);
        ok &= net > 0 ? !dup : !lost;
        /* Half the ideal interval still distinguishes slow corrections
         * from two consecutive splices or a one-second repeat train. */
        ok &= min_spacing >= 1024LL * 1000000000 / 48 * 500 / abs(net);
    }
    check(ok, line);
    if (!net && !ramp && !missing[1] && !repeats[1] && (pile || gap)) {
        snprintf(line, sizeof line, "%s pile=%d ramp=%d gap=%d all IDs: %d missing, %u repeated, "
                 "direct %d/%u; startup %u, recovery %u",
                 dmix ? "dmix" : "gate", pile, ramp, gap, missing[0], repeats[0],
                 missing[1], repeats[1], c.sdrop, c.kdrop);
        check(missing[0] == (int)(c.sdrop + c.kdrop) && !repeats[0], line);
    }
    memset(&faults, 0, sizeof faults);
}

static void clock_case(int dmix, int pile, int phone, int device, int ramp, int gap)
{
    clock_case_at(dmix, pile, phone, device, ramp, gap, 60000);
}

static void standing_audio(void)
{
    const int count = 20000;
    const op_t ops[] = {{'u', count}};
    seed_plan p = {.m = {.start_ns = 100000000}};
    prepare_seed_plan(p, ops, N(ops), count, 1);
    stereo_ramp = 1;
    result_t c = run(p.m, ops, N(ops), 1, -1, -1, -1, 0);
    stereo_ramp = 0;
    int lost;
    unsigned dup;
    count_units(0, &lost, &dup);
    char line[220];
    snprintf(line, sizeof line, "clean gate Start: %d missing IDs, %u repeats, %u shorter hand-offs, "
             "%lld frames recovered, final delay %lld ms", lost, dup, D.short_hands,
             D.shortened_frames, delay_ms(count - 200, count - 100, 1));
    check(!lost && !dup && !c.sil_n && D.shortened_frames >= 1024 &&
          D.shortened_frames % 1024 == 0 && D.shortened_frames <= 16LL * D.short_hands &&
          delay_ms(count - 200, count - 100, 1) <= playout_ceiling_ms(0), line);
    check(!D.wrong_stereo && D.short_hands, "shorter hand-offs preserve both stereo ramps and the last-frame ID");
    memset(&faults, 0, sizeof faults);
}

/* The review's nominal-clock replays. Use the same activation and ring
 * delay on clean, impaired and direct arms, including the stock start gate. */
static void finite_examples(void)
{
    enum { count = 172000 };
    const op_t ops[] = {{'u', count}};
    unsigned state = 8;
    make_seed_plan(&state, 0, SEQUENTIAL);
    seed_plan startup = make_seed_plan(&state, 1, SEQUENTIAL);
    startup.cut_at = startup.gap = startup.hold = 0;
    for (int k = 0; k < 4; k++) {
        int pile = k >= 2 ? 25 : 0;
        seed_plan p = {.m = {.dmix = 1, .start_ns = (k == 1 ? 80 : 100) * 1000000LL}};
        if (!k) p = startup;
        else if (k == 3) { p.gap_at = 3200; p.gap = 900; }
        else {
            p.ramp_from_ms = 60000;
            p.ramp_ms = 150;
            p.rise_ms = p.fall_ms = k == 1 ? 18000 : 12000;
            p.plateau_ms = 10000;
        }
        static long long clean_end[count];
        long long delay[3], silence[3], holes[3], second = 0, worst = 0;
        long long last_fault = k == 0 ? 12000 : k == 3 ? 3200 * 1024 / 48 + 900 :
                               p.ramp_from_ms + p.rise_ms + p.plateau_ms + p.fall_ms;
        long long deadline = (last_fault + 200000) * 1000000;
        unsigned repeats[3];
        int missing[3], ok = 1;
        for (int arm = 0; arm < 3; arm++) {
            seed_plan plan = arm ? p : (seed_plan){.m = p.m};
            plan.m.direct = arm == 2;
            prepare_seed_plan(plan, ops, N(ops), count, 1);
            g_act_at[0] = !pile;
            g_act_at[pile] = 1;
            if (plan.m.direct && k == 2) plan.m.first_ns = g_arr_ns[pile] - faults.decode[0] + plan.m.start_ns;
            result_t v = run(plan.m, ops, N(ops), 1, -1, -1, -1, 0);
            delay[arm] = delay_ms(count - 500, count - 50, 0);
            silence[arm] = v.sil_frames;
            holes[arm] = v.sil_n;
            if (arm == 0) memcpy(clean_end, D.unit_end_ns, sizeof clean_end);
            if (arm == 1) {
                if (holes[arm] > 1) second = D.sil_len[1];
                for (int u = 0; u < count; u++) {
                    if (g_arr_ns[u] < deadline || !clean_end[u] || !D.unit_end_ns[u] ||
                        D.unit_end_ns[u] > sim_start_ns + g_arr_ns[count - 1]) continue;
                    long long delta = llabs(D.unit_end_ns[u] - clean_end[u]);
                    if (delta > worst) worst = delta;
                }
                ok &= D.last_wide < sim_start_ns + deadline && D.last_hole_end < sim_start_ns + deadline;
            }
            count_units(0, &missing[arm], &repeats[arm]);
            ok &= missing[arm] == (int)(v.sdrop + v.kdrop) && repeats[arm] == 0;
            memset(&faults, 0, sizeof faults);
        }
        char line[260];
        snprintf(line, sizeof line, "%s: clean/episode/direct %lld/%lld/%lld ms, repeats %u, "
                 "holes %lld/%lld (second %.3f ms), silence %.3f/%.3f ms",
                 !k ? "469 ms startup stall" : k == 1 ? "18 s transport rise" :
                 k == 2 ? "12 s rise with 25 waiting" : "900 ms gap", delay[0], delay[1], delay[2],
                 repeats[1], holes[1], holes[2], second / 48., silence[1] / 48., silence[2] / 48.);
        check(ok && worst <= PHASE_NS && silence[1] <= silence[2], line);
    }
}

static void clock_matrix(void)
{
    const int ppm[] = {-100, -50, -20, 20, 50, 100};
    for (int k = 0; k <= 1; k++) {
        clock_case(k, 0, 0, 0, 0, 0);
        clock_case(k, 25, 0, 0, 0, 0);
        clock_case(k, 25, 0, 0, 150, 0);
        clock_case(k, 25, -20, 0, 150, 0);
        clock_case(k, 25, 20, 0, 150, 0);
        clock_case_at(k, 25, -100, 0, 150, 0, 2400000);
        clock_case(k, 0, 0, 0, 0, 900);
        clock_case(k, 25, 0, 0, 0, 900);
        for (int j = 0; j < N(ppm); j++) {
            clock_case(k, 0, ppm[j], 0, 0, 0);
            clock_case(k, 0, 0, ppm[j], 0, 0);
            clock_case(k, 25, ppm[j], 0, 0, 0);
            clock_case(k, 25, 0, ppm[j], 0, 0);
        }
    }
}

static void cold_boot_playback(void)
{
    const int count = 390;
    const op_t ops[] = {{'i', 21333}, {'u', count}};
    const seed_plan boot = {.m = {.dmix = 1, .start_ns = 80000000}, .boot = 2400, .boot_refuse = 2900};
    prepare_seed_plan(boot, ops, N(ops), count, 1);
    for (int direct = 0; direct <= 1; direct++) {
        model_t model = boot.m;
        model.direct = direct;
        result_t r = run(model, ops, N(ops), 1, -1, -1, -1, 0);
        int spans = 0, missing = 0;
        printf("CPU-starved boot %s: first sound %lld ms, %.1f ms silence; missing ID spans",
               direct ? "direct" : "cushion", r.first_sound_ms, r.sil_frames / 48.);
        for (int u = 0; u < count; u++) {
            if (D.unit_plays[u]) continue;
            if (!u || D.unit_plays[u - 1]) printf(" [%d..", u), spans++;
            if (u == count - 1 || D.unit_plays[u + 1]) printf("%d]", u);
            missing++;
        }
        printf(" (%d units in %d spans)\n", missing, spans);
        check(spans == 1 && missing > 0 && missing <= 89 && D.unit_plays[0],
              direct ? "cold direct push discards a single contiguous catch-up span" :
                       "cold cushion keeps the opening and discards one contiguous span");
    }
    memset(&faults, 0, sizeof faults);
}

static void overlap_regressions(void)
{
    decoder_at_dry_tick();
    late_assist_at_frozen_clock();
    assist_keeps_gate_limits();
    account_for_displaced_reserve();
    const seed_plan hold = {.m = {.dmix = 1, .start_ns = 149000000}, .hold_at = 175, .hold = 139,
                            .feed_from = 3729, .feed_until = 3872, .cut_at = 6991};
    const seed_plan both = {.m = {.dmix = 1}, .gap_at = 152, .gap = 161, .hold_at = 136, .hold = 279,
                            .feed_from = 3190, .feed_until = 3403, .cut_at = 6345};
    const seed_plan either = {.hold_at = 176, .hold = 105, .feed_from = 3741, .feed_until = 3859,
                              .cut_at = 5916};
    unsigned state = 311;
    const seed_plan before_gap = make_seed_plan(&state, 0, OVERLAP);
    const seed_plan refusal = {.m = {.lose_at = 3600000000LL, .lose_ns = 1600000000LL},
                               .refusals = 61, .feed_from = 3337, .feed_until = 3520, .cut_at = 6518};
    const seed_plan boot = {.m = {.dmix = 1, .start_ns = 80000000}, .boot = 2400, .boot_refuse = 2900};
    check(!run_seed_plan(pre_blackout_gap, 17, 0, OVERLAP, 2, 0), "arrival gap overlaps feeder starvation");
    check(!run_seed_plan(hold, 231, 0, OVERLAP, 2, 0), "decoder hold overlaps feeder starvation");
    check(!run_seed_plan(both, 519, 0, OVERLAP, 2, 0), "arrival gap and decoder hold both overlap feeder starvation");
    check(!run_seed_plan(either, 2589, 0, OVERLAP, 2, 0), "either secondary fault can expose feeder starvation");
    check(!run_seed_plan(before_gap, 311, 0, OVERLAP, 2, 0), "last decoder callback before an overlapping gap");
    check(!run_seed_plan(refusal, 2892, 0, OVERLAP, 2, 0), "feeder pause precedes clock loss and timed stock refusals");
    state = 1937;
    const seed_plan deadline = make_seed_plan(&state, 0, OVERLAP);
    check(!run_seed_plan(deadline, 1937, 0, OVERLAP, 2, 0), "decoder sees the missed feeder deadline before the last callback");
    state = 2355;
    const seed_plan refill = make_seed_plan(&state, 0, OVERLAP);
    check(!run_seed_plan(refill, 2355, 0, OVERLAP, 2, 0), "decoder tops up stock before the last callback goes quiet");
    state = 3696;
    seed_plan priming = make_seed_plan(&state, 0, OVERLAP);
    priming.boot = 2939, priming.boot_refuse = 3390;
    check(!run_seed_plan(priming, 3696, 0, OVERLAP, 2, 0), "late decoder finishes the bounded stock prime");
    state = 2061;
    const seed_plan ring = make_seed_plan(&state, 0, OVERLAP);
    check(!run_seed_plan(ring, 2061, 0, OVERLAP, 2, 0), "stock ring cannot re-prime while both senders are absent");
    state = 256;
    seed_plan refilled = make_seed_plan(&state, 0, OVERLAP);
    refilled.boot = 1767, refilled.boot_refuse = 2323;
    check(!run_seed_plan(refilled, 256, 0, OVERLAP, 2, 0), "stock fallback paces again after delivering the retry list");
    unsigned loss_limit;
    check(!run_seed_plan(boot, 0, 1, OVERLAP, 2, &loss_limit), "boot overlaps decoder/feeder starvation and stock refusals");
    check(!overlap_settles(boot, 0, loss_limit), "boot backlog returns to TIGHT within the recovery deadline");
}

static int seeded_schedules(unsigned first, unsigned count, int stress, int settle)
{
    unsigned bad = 0, prior_bad = 0, recovery_bad = 0;
    for (unsigned i = 0; i < count; i++) {
        unsigned seed = first + i, state = seed;
        seed_plan first_plan = make_seed_plan(&state, 0, stress);
        seed_plan second_plan = make_seed_plan(&state, 1, stress);
        if (stress == OVERLAP && seed % 8 == 0) {
            first_plan.boot = 1600 + (int)draw(&state, 1401);
            first_plan.boot_refuse = first_plan.boot + 250 + (int)draw(&state, 651);
        }
        unsigned loss_limit;
        int first_bad = run_seed_plan(first_plan, seed, 0, stress, 1, &loss_limit);
        int second_bad = run_seed_plan(second_plan, seed, 1, stress, 1, 0);
        int settle_bad = settle && overlap_settles(first_plan, seed, loss_limit);
        int first_recovery = stress != LEGACY_OVERLAP && finite_episode(first_plan, seed);
        int next_recovery = stress != LEGACY_OVERLAP && finite_episode(second_plan, seed);
        prior_bad += first_bad || second_bad || settle_bad;
        recovery_bad += first_recovery || next_recovery;
        bad += first_bad || second_bad || settle_bad || first_recovery || next_recovery;
    }
    printf("seed checks: %u prior failures, %u finite recovery failures\n", prior_bad, recovery_bad);
    printf("%s %s schedules: %u seeds (%u..%u), %u failing%s\n",
           bad ? "FAIL" : "ok", stress ? "overlapping" : "sequential", count, first, first + count - 1, bad,
           settle ? " (including steady recovery)" : "");
    return bad != 0;
}

/* WIDE has 120 seconds of clean time, then at most 35 two-second trims. Use the
 * production constants and sample while audio is still arriving, past that deadline. */
static void seeded_settling(void)
{
    unsigned failures = 0;
    for (unsigned seed = 1; seed <= 16; seed++) {
        unsigned state = seed;
        int gap_at = 160 + (int)draw(&state, 80);
        int gap_ms = 750 + (int)draw(&state, 250);
        const op_t ops[] = {{'u', 34}, {'a', 0}, {'u', gap_at}, {'g', gap_ms},
                            {'b', gap_ms * 1000 / 21333}, {'u', 10000}};
        const model_t m = {.dmix = (int)draw(&state, 2), .start_ns = draw(&state, 100) * 1000000LL};
        result_t r = run(m, ops, N(ops), 0, -1, -1, -1, 0);
        long long tail = delay_ms(9780, 9890, 0);
        long long target = (REQUIRED_FIFO + REQUIRED_STOCK + 1) * 1024 / 48 + (m.dmix ? 128 : 0);
        printf("CAP WIDE seed %u: cap %u, catch-up %u, cushion loss budget 0\n",
               seed, r.cap_units, r.direct_skips);
        if (r.wide != 1 || D.mode_at[207] != 0 || tail < 0 || tail > target || r.cap_units || r.direct_skips) {
            failures++;
            printf("SEED %u settling: WIDE entries %u mode at 207 s %d delay %lld/%lld ms\n",
                   seed, r.wide, D.mode_at[207], tail, target);
        }
    }
    check(!failures, "16 seeded WIDE schedules settle by 207 s, while still playing");
}

int main(int argc, char **argv)
{
    /* cu_flush(CU_COLLECT) may be the first action of any named case. */
    g_cu_thread = 1;
    if (pthread_cond_init(&g_cu_cv, NULL)) abort();
    if (argc > 1 && !strcmp(argv[1], "late-offset")) {
        clock_case_at(1, 25, -100, 0, 150, 0, 2400000);
        return fails != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "examples")) {
        finite_examples();
        return fails != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "standing")) {
        standing_audio();
        return fails != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "offset")) {
        clock_case(1, 25, 0, 0, 150, 0);
        return fails != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "finite")) {
        unsigned count = argc > 2 ? strtoul(argv[2], 0, 0) : 16;
        unsigned first = argc > 3 ? strtoul(argv[3], 0, 0) : 1;
        unsigned bad = 0;
        for (unsigned seed = first; seed - first < count; seed++) {
            unsigned state = seed;
            bad += finite_episode(make_seed_plan(&state, 0, OVERLAP), seed);
        }
        printf("finite: %u seeds, %u failing\n", count, bad);
        return bad != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "clocks")) {
        clock_matrix();
        return fails != 0;
    }
    if (argc > 2 && !strcmp(argv[1], "shrink"))
        return shrink_seed(strtoul(argv[2], 0, 0));
    if (argc > 1 && !strcmp(argv[1], "w40")) {
        realtime_start_reserve();
        return fails != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "pre-blackout"))
        return run_seed_plan(pre_blackout_gap, 17, 0, OVERLAP, 2, 0);
    if (argc > 1 && !strcmp(argv[1], "round-five")) {
        realistic_clock_drift();
        cold_boot_playback();
        assist_keeps_gate_limits();
        return fails != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "overlap-review")) {
        overlap_regressions();
        return fails != 0;
    }
    if (argc > 1 && (!strcmp(argv[1], "random") || !strcmp(argv[1], "stress") || !strcmp(argv[1], "legacy")))
        return seeded_schedules(argc > 3 ? strtoul(argv[3], 0, 0) : 1,
                                argc > 2 ? strtoul(argv[2], 0, 0) : 256,
                                !strcmp(argv[1], "stress") ? OVERLAP :
                                !strcmp(argv[1], "legacy") ? LEGACY_OVERLAP : SEQUENTIAL,
                                !strcmp(argv[1], "stress"));
    if (argc > 1 && !strcmp(argv[1], "review")) {
        review_cases();
        return fails != 0;
    }

    int explore = argc > 1 && !strcmp(argv[1], "explore");
    const char *dev[2] = {"gate device (no ring)", "car dmix (128 ms / 32 ms)"};
    char line[512];
    /* W42: clock drift, no stall: silences and the steady part's margins */
    for (int k = 0; k < 2; k++) {
        model_t m = {k, 100000000, 0, 0, 0, 0, 0, 0};
        result_t r = run(m, W42, N(W42), 0, -1, -1, -1, 0);
        snprintf(line, sizeof line, "W42 drift, %s: device silences %lld (%lld.%lld ms), cu_sil %u cu_rep %u cu_drop %u "
                 "cu_max %lld cu_min %lld; steady margins: chain %lld.%lld ms, chain + FIFO %lld.%lld ms",
                 dev[k], r.sil_n, r.sil_ms10 / 10, r.sil_ms10 % 10, r.cu_sil, r.cu_rep, r.cu_drop, r.cu_max, r.cu_min,
                 r.min_chain_ms10 / 10, r.min_chain_ms10 % 10, r.min_total_ms10 / 10, r.min_total_ms10 % 10);
        /* TIGHT all along: trim a sustained excess while fast; the slow part eventually reaches the repeat rule. */
        check(r.sil_n == 0 && r.cu_sil == 0 && r.mode == 0 && r.cu_rep >= 1 && r.cu_rep <= 60
              && r.cu_max <= CU_CAP && r.cu_drop >= 1 && r.cu_drop <= 30
              && r.min_total_ms10 >= (k ? 2500 : 1300) && r.min_chain_ms10 >= (k ? 2000 : 700), line);
        /* a stall of the pusher longer than that margin late in the slow part: one silence, and the adapter's own
         * count (cu_sil, cu_sil_ms from the device's frames) says so, within a device write */
        r = run(m, W42, N(W42), 0, -1, -1, 4200, 300000000);
        snprintf(line, sizeof line, "W42 drift and a 300 ms stall of the pusher at unit 4200, %s: device silences %lld "
                 "(%lld.%lld ms), cu_sil %u cu_sil_ms %llu", dev[k], r.sil_n, r.sil_ms10 / 10, r.sil_ms10 % 10, r.cu_sil,
                 r.cu_sil_frames / 48);
        check(r.sil_n == 1 && r.cu_sil == 1 && llabs((long long)r.cu_sil_frames * 10 / 48 - r.sil_ms10) <= 110, line);
    }
    /* W42 across the stock sink's startup latency. Trim the sustained excess and keep the hard ceiling. */
    for (long long L = 0; L <= 300; L += 50) {
        model_t m = {0, L * 1000000, 0, 0, 0, 0, 0, 0};
        result_t r = run(m, W42, N(W42), 0, -1, -1, -1, 0);
        snprintf(line, sizeof line, "W42 on the gate's device, the sink's start %lld ms after its ring is full: silences "
                 "%lld, cu_drop %u cu_rep %u cu_max %lld; the level at the first hand-off %lld (the count began it: "
                 "42 units before the activation)", L, r.sil_n, r.cu_drop, r.cu_rep, r.cu_max, r.cu_lvl);
        check(r.sil_n == 0 && r.cu_drop >= 1 && r.cu_drop <= 30 && r.cu_rep >= 1 && r.cu_rep <= 60
              && r.cu_max <= CU_CAP && r.cu_lvl >= CU_START && r.cu_lvl <= CU_CAP && r.sdrop >= 1, line);
    }
    /* a pause of the whole process (qemu-user stops every thread; on the car a starved aap_service), 10 s into a
     * steady stream: on the car's dmix the shortest pause that is heard is about the same with the cushion as with the
     * direct push (its buffer runs dry either way). The synthetic gate device
     * replays the suspended writes after the workers resume. Decoder refill
     * now supplies those writes, like direct push. The real-time gate freezes
     * that simulated clock during a process pause (alsa_pace.c WAA_PAUSE_MS). */
    for (int k = 0; k < 2; k++) {
        long long sc = -1, sd = -1;
        for (long long S = 0; S <= 400 && (sc < 0 || sd < 0); S += 5) {
            model_t mc = {k, 100000000, 0, 0, 10000000000LL, S * 1000000, 0, 0};
            model_t md = {k, 100000000, 1, 0, 10000000000LL, S * 1000000, 0, 0};
            if (sc < 0 && run(mc, STEADY, N(STEADY), 0, -1, -1, -1, 0).sil_n) sc = S;
            if (sd < 0 && run(md, STEADY, N(STEADY), 0, -1, -1, -1, 0).sil_n) sd = S;
        }
        snprintf(line, sizeof line, "a pause of the whole process, %s: heard from %lld ms with the cushion, from %lld ms "
                 "with the direct push (-1: not up to 400 ms)", dev[k], sc, sd);
        check(k ? sc >= 80 && sd >= 80 && llabs(sc - sd) <= 20 : sc < 0 && sd < 0, line);
    }
    /* W40 (a start in real time: the activation, the first unit, 200 ms, then units in real time; gaps of 300 and
     * 700 ms with the backlog after each). This variant supplies one PCM unit before the initial 200 ms pause.
     * The Start timer expires with that unit alone and nothing to pace behind it. The reserve must be at least
     * the direct push's up to TIGHT's target, within the feeder tick and device period tolerance. */
    for (int k = 0; k < 2; k++)
        for (long long L = 0; L <= 300; L += 50) {
            model_t mc = {k, L * 1000000, 0, 0, 0, 0, 0, 0}, md = {k, L * 1000000, 1, 0, 0, 0, 0, 0};
            result_t c = run(mc, W40, N(W40), 1, 99, 239, -1, 0), d = run(md, W40, N(W40), 1, 99, 239, -1, 0);
            snprintf(line, sizeof line, "W40 %s, the sink's start %lld ms after its ring is full: reserve at the 300 ms "
                     "gap cushion %lld direct %lld, at the 700 ms gap cushion %lld direct %lld; cu_pre %lld, the level at "
                     "the first hand-off %lld (the time began it: under %d units)", dev[k], L, c.reserve_ms[0],
                     d.reserve_ms[0], c.reserve_ms[1], d.reserve_ms[1], c.cu_pre, c.cu_lvl, CU_START);
            long long tight = (CU_TIGHT + CU_D0 - 1) * 1024 * 1000 / 48000 + (k ? 96 : 0), lo[2]; /* dmix: 96..128 ms ahead */
            for (int g = 0; g < 2; g++) lo[g] = (d.reserve_ms[g] < tight ? d.reserve_ms[g] : tight) - 30;
            check(c.cu_pre >= CU_START_MS && c.cu_pre <= CU_START_MS + 22 && c.cu_fb == 0 && c.cu_lvl >= 1
                  && c.cu_lvl < CU_START && c.reserve_ms[0] >= lo[0] && c.reserve_ms[1] >= lo[1], line);
        }
    realtime_start_reserve();
    realtime_start_steady();
    trim_fades_from_played_tail();
    repeated_silence_routing();
    adaptive(dev, line, sizeof line);
    decoder_bursts(dev, line, sizeof line);
    bursts_after_wide();
    w38_before_gap();
    /* the media device's counter freezes in mid-Start (the sink stopped: a lost clock, an xrun it does not recover from
     * by itself) for 4 s, and the sink starts again only once its ring is full, as at a Start: the units waiting must
     * not stay in the FIFO for good (Codex on wireless-aa-165-int: "with the counter frozen for four seconds the
     * product code handed off zero of twelve queued units"). The cushion falls back to the direct push 1 s after the
     * counter stopped while units wait (cu_fb 3), hands the FIFO on and the sink plays again. */
    {
        op_t ops[] = {{'u', 34}, {'a', 0}, {'u', 10300}};
        model_t m = {0, 100000000, 0, 0, 0, 0, 5000000000LL, 4000000000LL};
        result_t r = run(m, ops, N(ops), 0, -1, -1, -1, 0);
        long long before = delay_ms(100, 200, 1), resumed = delay_ms(2600, 3050, 1), settled = delay_ms(9600, 10100, 1);
        snprintf(line, sizeof line, "clock frozen for 4 s: hands while frozen %lld, cu_fb %u, sound after it %lld ms, "
                 "delay before/resumed/settled %lld/%lld/%lld ms", r.lost_hands, r.cu_fb, r.data_after_ms,
                 before, resumed, settled);
        check(r.cu_fb == 3 && r.lost_hands >= 12 && r.data_after_ms >= 3000
              && resumed > 0 && resumed <= 1240 && settled > 0 && settled <= before + 45 && r.mode == 0, line);
    }
    {
        op_t ops[] = {{'u', 34}, {'a', 0}, {'u', 100}, {'g', 600}, {'b', 28}, {'u', 180}};
        model_t m = {0, 100000000, 0, 0, 0, 0, 0, 0};
        result_t r = run(m, ops, N(ops), 0, -1, -1, -1, 0);
        snprintf(line, sizeof line, "EMPTY resume after %lld silence: first sample %d", r.sil_n, D.resume_sample);
        check(r.sil_n == 1 && D.resume_sample == 0, line);
    }
    if (explore)
        for (int k = 0; k < 2; k++)
            for (long long h = 50; h <= 190; h += 20) {
                op_t ops[] = {{'u', 34}, {'a', 0}, {'h', h}, {'u', 14000}};
                model_t m = {k, 100000000, 0, 0, 0, 0, 0, 0};
                result_t r = run(m, ops, N(ops), 0, -1, -1, -1, 0);
                printf("explore hiccup %s: every 3 s the units %lld ms late, then their backlog at once (300 s): cu_drop %u, "
                       "WIDE %u, silences %lld, delay mean %lld\n", dev[k], h, r.cu_drop, r.wide, r.sil_n, delay_ms(200, 14000, 1));
            }
    if (explore) {
        /* W42 with one stall of the pusher in the slow part: the shortest stall that is heard, per device */
        for (int k = 0; k < 2; k++)
            for (long long at = 1500; at <= 4400; at += 450) {
                long long s;
                for (s = 0; s <= 400; s += 5) {
                    model_t m = {k, 100000000, 0, 0, 0, 0, 0, 0};
                    if (run(m, W42, N(W42), 0, -1, -1, at, s * 1000000).sil_n) break;
                }
                printf("explore W42 %s: a pusher stall before unit %lld is heard from %lld ms\n", dev[k], at, s);
            }
        /* W40 against the sink's start latency after its ring is full */
        for (int k = 0; k < 2; k++)
            for (long long L = 0; L <= 300; L += 25) {
                model_t mc = {k, L * 1000000, 0, 0, 0, 0, 0, 0}, md = {k, L * 1000000, 1, 0, 0, 0, 0, 0};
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
                model_t mc = {k, 0, 0, X * 1000000, 0, 0, 0, 0}, md = {k, 0, 1, X * 1000000, 0, 0, 0, 0};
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
                    model_t m = {k, 100000000, 0, 0, w ? 90000000000LL : 10000000000LL, S * 1000000, 0, 0};
                    if (s42[w] < 0 && run(m, W42, N(W42), 0, -1, -1, -1, 0).sil_n) s42[w] = S;
                }
                model_t mc = {k, 100000000, 0, 0, 10000000000LL, S * 1000000, 0, 0};
                model_t md = {k, 100000000, 1, 0, 10000000000LL, S * 1000000, 0, 0};
                if (sc < 0 && run(mc, STEADY, N(STEADY), 0, -1, -1, -1, 0).sil_n) sc = S;
                if (sd < 0 && run(md, STEADY, N(STEADY), 0, -1, -1, -1, 0).sil_n) sd = S;
            }
            printf("explore pause %s: W42 heard from %lld ms (10 s, fast part) and %lld ms (90 s, slow part); a steady "
                   "stream from %lld ms with the cushion, %lld ms with the direct push\n", dev[k], s42[0], s42[1], sc, sd);
        }
        return 0;
    }
    separate_arrival_from_decode();
    stop_during_fallback();
    review_cases();
    overlap_regressions();
    realistic_clock_drift();
    cold_boot_playback();
    seeded_settling();
    finite_examples();
    standing_audio();
    if (argc == 1 || strcmp(argv[1], "named")) {
        fails += seeded_schedules(1, 256, SEQUENTIAL, 0);
        fails += seeded_schedules(1, 256, OVERLAP, 1);
        clock_matrix();
    }
    printf(fails ? "CUSH FAIL\n" : "CUSH PASS\n");
    return fails != 0;
}
