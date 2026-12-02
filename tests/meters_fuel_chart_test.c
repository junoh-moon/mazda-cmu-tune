/* Exercise the daemon's minute buckets and FUEL message with explicit sample times. */
#define main cmumetersd_main
#include "../meters/daemon/cmumetersd.c"
#undef main

static void sample(uint64_t t, int fuel, int odo)
{
    g_fld[F_FUEL].raw = fuel % 255;
    g_fld[F_ODO].raw = odo % 255;
    fuel_tick(t, 0, 0, 0, 0, 0, 0, -2);
}

static int print_chart(uint64_t t)
{
    char frame[640];
    if (fuel_message(frame, sizeof frame, t) <= 0)
        return 0;
    puts(frame);
    return 1;
}

static int cut_test(const char *log)
{
    uint64_t t = 1000;
    int fuel = 0, odo = 0;
    int pause, i;

    log_init(log);
    fuel_init();
    g_fld[F_FUEL].have = g_fld[F_ODO].have = 1;
    sample(t, fuel, odo);
    t += 100;
    sample(t, ++fuel, ++odo);
    /* 2026-11-27 car log: one pause crossed 15 km/h four times at about 1950 rpm.
     * A later pause crossed once. Both pauses still count their eligible distance. */
    for (pause = 0; pause < 2; pause++) {
        for (i = 1; i <= 33; i++) {
            int above = i == 23 || (pause == 0 && (i == 25 || i == 28 || i == 31));
            t += 100;
            g_fld[F_ODO].raw = (odo += 2) % 255;
            fuel_tick(t, 1, above ? 15.2 : 14.9, 1, 1950, 1, 0, 1);
        }
        t += 100;
        sample(t, ++fuel, ++odo);
    }
    printf("%u %llu\n", g_r_cut, (unsigned long long)g_cut_odo);
    return 0;
}

/* The last fuel change is at 1100. Keep the odometer moving and sample
 * through the threshold, then deliver fuel on the very next sample. */
static int cut_boundary_test(const char *log)
{
    const uint64_t last = 1100;
    int odo = 1, early, due, offset;

    log_init(log);
    fuel_init();
    g_fld[F_FUEL].have = g_fld[F_ODO].have = 1;
    sample(1000, 0, 0);
    sample(last, 1, odo);
    for (offset = 100; offset < 1500; offset += 100) {
        g_fld[F_ODO].raw = ++odo;
        fuel_tick(last + offset, 1, 60, 1, 2000, 1, 15, -1);
    }
    g_fld[F_ODO].raw = ++odo;
    fuel_tick(last + 1499, 1, 60, 1, 2000, 1, 15, -1);
    early = g_cut;
    fuel_tick(last + 1500, 1, 60, 1, 2000, 1, 15, -1);
    due = g_cut;
    g_fld[F_FUEL].raw = 2;
    fuel_tick(last + 1501, 1, 60, 1, 2000, 1, 15, -1);
    printf("%d %d %d\n", early, due, g_cut);
    return 0;
}

int main(int argc, char **argv)
{
    const uint64_t minute = 60000, first = 95 * minute, current = 133 * minute;
    const uint64_t pause = 120 * minute + 20000;
    uint64_t t;
    int fuel = 1, odo = 1;

    if (argc == 3 && !strcmp(argv[2], "threshold"))
        return cut_boundary_test(argv[1]);
    if (argc == 2)
        return cut_test(argv[1]);
    fuel_init();
    g_fld[F_FUEL].have = g_fld[F_ODO].have = 1;
    sample(first - 200, 0, 0);
    sample(first - 100, fuel, odo);
    for (t = first; t < current; t += 100) {
        int m = (int)(t / minute);
        /* Idle for five minutes, then drive at a different ratio in each minute.
         * A late fixture writer leaves both counters unchanged for 900 ms. */
        if (t < pause || t >= pause + 900) {
            fuel++;
            odo += m < 100 ? 0 : m - 98;
        }
        sample(t, fuel, odo);
    }
    if (!print_chart(t))
        return 1;
    sample(t, fuel + 1, odo + 35);
    return print_chart(t) ? 0 : 1;
}
