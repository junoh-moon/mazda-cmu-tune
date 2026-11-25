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

int main(void)
{
    const uint64_t minute = 60000, first = 95 * minute, current = 133 * minute;
    const uint64_t pause = 120 * minute + 20000;
    uint64_t t;
    int fuel = 1, odo = 1;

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
