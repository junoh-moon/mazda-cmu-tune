/* Test only (host): own_sched.c's rule for the own decode thread (waa/aacfix/aacfix.c own_probe, at its first buffer):
 * whatever policy and CPUs it carries (the stock audio code's SCHED_RR 16 on CPU 0, the media work thread's SCHED_FIFO
 * 15), it takes SCHED_OTHER priority 0 and every online CPU, and reports what it carried before and observes
 * afterwards ("<before>><after>"); a refused call is reported (">fail"); the value is at most 22 characters. The pthread and sched calls are this program's own (interposed: an unprivileged test can neither hold
 * a real-time policy nor see the car's two CPUs). Run by gate.py (case SC):
 *   host_sched
 * Prints "ok ..." per check and "SCHED PASS". */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int waa_own_sched(char *out, size_t n, unsigned *aff); /* own_sched.c */

static int pol_now, prio_now, set_calls, refuse_pol, refuse_aff;
static unsigned mask_now;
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
    if (refuse_pol) return 1; /* EPERM */
    pol_now = pol;
    prio_now = sp->sched_priority;
    return 0;
}
long sysconf(int name) { return name == _SC_NPROCESSORS_ONLN ? 2 : -1; } /* the car's two CPUs */
int sched_setaffinity(pid_t pid, size_t n, const cpu_set_t *s)
{
    (void)pid; (void)n;
    if (refuse_aff) return -1;
    mask_now = 0;
    for (int i = 0; i < 32; i++)
        if (CPU_ISSET(i, s)) mask_now |= 1u << i;
    return 0;
}
int sched_getaffinity(pid_t pid, size_t n, cpu_set_t *s)
{
    (void)pid; (void)n;
    CPU_ZERO(s);
    for (int i = 0; i < 32; i++)
        if (mask_now & (1u << i)) CPU_SET(i, s);
    return 0;
}

static int fails;
#define REPORT(c, ...) do { printf((c) ? "ok " : "FAIL "); printf(__VA_ARGS__); printf("\n"); fails += !(c); } while (0)

int main(void)
{
    struct { int pol, prio; unsigned mask; int rp, ra; const char *want; unsigned want_aff; int calls; } cases[] = {
        {SCHED_OTHER, 0, 0x1, 0, 0, "other/0>other/0", 0x3, 0},          /* a normal thread pinned to CPU 0 */
        {SCHED_RR, 16, 0x1, 0, 0, "rr/16>other/0", 0x3, 1},              /* the stock audio code's policy, CPU 0 */
        {SCHED_FIFO, 15, 0x1, 0, 0, "fifo/15>other/0", 0x3, 1},          /* the media work thread's */
        {SCHED_RR, 16, 0x1, 1, 0, "rr/16>rr/16>fail", 0x3, 1},           /* the policy call refused */
        {SCHED_OTHER, 0, 0x1, 0, 1, "other/0>other/0>fail", 0x1, 0},     /* the affinity call refused */
        /* the widest value (the daemon rejects 24 characters or more; gate.py STATE_STR own_sched = 22): the longest
         * policy name, a priority shown at most as 99, and a refused call */
        {SCHED_OTHER, 12345, 0x1, 1, 0, "other/99>other/99>fail", 0x3, 1},
    };
    for (unsigned k = 0; k < sizeof cases / sizeof *cases; k++) {
        char out[24];
        unsigned aff = 0;
        pol_now = cases[k].pol, prio_now = cases[k].prio, mask_now = cases[k].mask;
        refuse_pol = cases[k].rp, refuse_aff = cases[k].ra, set_calls = 0;
        int r = waa_own_sched(out, sizeof out, &aff);
        REPORT(!strcmp(out, cases[k].want) && strlen(out) <= 22 && aff == cases[k].want_aff && set_calls == cases[k].calls &&
               r == (cases[k].rp || cases[k].ra) && pol_now != SCHED_FIFO && (pol_now != SCHED_RR || cases[k].rp),
               "from policy %d/%d on 0x%x: \"%s\" on 0x%x, %d policy call(s), returned %d", cases[k].pol,
               cases[k].prio, cases[k].mask, out, aff, set_calls, r);
    }
    printf(fails ? "SCHED FAIL\n" : "SCHED PASS\n");
    return fails != 0;
}
