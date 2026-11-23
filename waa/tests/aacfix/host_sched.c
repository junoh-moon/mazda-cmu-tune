/* Test only (host): own_sched.c's scheduling rule for the own decode thread (waa/aacfix/aacfix.c own_buffer): an
 * inherited real-time policy goes back to SCHED_OTHER, a normal one is left alone, a refused reset is reported. The
 * pthread calls are this program's own (interposed: an unprivileged test cannot hold a real-time policy). Run by
 * gate.py (case SC):
 *   host_sched
 * Prints "ok ..." per check and "SCHED PASS". */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>

int waa_own_sched(char *out, size_t n); /* own_sched.c */
unsigned waa_own_aff(void);

static int pol_now, prio_now, set_calls, set_pol, refuse;
int pthread_getschedparam(pthread_t t, int *pol, struct sched_param *sp)
{
    (void)t;
    *pol = pol_now;
    sp->sched_priority = prio_now;
    return 0;
}
int pthread_setschedparam(pthread_t t, int pol, const struct sched_param *sp)
{
    (void)t;
    set_calls++;
    set_pol = pol;
    if (refuse) return 1; /* EPERM */
    pol_now = pol;
    prio_now = sp->sched_priority;
    return 0;
}

static int fails;
#define REPORT(c, ...) do { printf((c) ? "ok " : "FAIL "); printf(__VA_ARGS__); printf("\n"); fails += !(c); } while (0)

int main(void)
{
    struct { int pol, prio, refuse; const char *want; int calls, reset; } cases[] = {
        {SCHED_OTHER, 0, 0, "other/0", 0, 0},
        {SCHED_FIFO, 50, 0, "fifo/50>other", 1, 1},
        {SCHED_RR, 10, 0, "rr/10>other", 1, 1},
        {SCHED_FIFO, 60, 1, "fifo/60>fail", 1, 0},
    };
    for (unsigned k = 0; k < sizeof cases / sizeof *cases; k++) {
        char out[16];
        pol_now = cases[k].pol, prio_now = cases[k].prio, refuse = cases[k].refuse, set_calls = 0, set_pol = -1;
        int r = waa_own_sched(out, sizeof out);
        REPORT(!strcmp(out, cases[k].want) && set_calls == cases[k].calls && r == cases[k].reset &&
               (!set_calls || set_pol == SCHED_OTHER),
               "%s: \"%s\", %d reset call(s) to policy %d, returned %d", cases[k].want, out, set_calls, set_pol, r);
    }
    unsigned aff = waa_own_aff();
    REPORT(aff != 0, "the affinity mask of this thread: 0x%x", aff);
    printf(fails ? "SCHED FAIL\n" : "SCHED PASS\n");
    return fails != 0;
}
