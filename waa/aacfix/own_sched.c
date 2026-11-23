/* own_sched.c: the own decode thread's scheduling, affinity and CPU time (aacfix.c "the playback path"; README.md
 * "Scheduling"). The own pipeline's streaming thread comes from GLib's shared pool: it may carry what the stock audio
 * code gave a stock task before (SCHED_RR 16 and CPU 0, libaap_adplayer.so's stream-status handler lib+0x2420) or
 * inherit the media work thread's (SCHED_FIFO 15). At its first buffer, before any element works on it, the thread
 * takes SCHED_OTHER priority 0 and every online CPU (the car's CPU 0 is the busy one): never a real-time policy, and
 * no stock thread is touched. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static const char *pol_name(int pol)
{
    return pol == SCHED_FIFO ? "fifo" : pol == SCHED_RR ? "rr" : pol == SCHED_OTHER ? "other" : "x";
}
static int prio_shown(int p) { return p < 0 ? 0 : p > 99 ? 99 : p; } /* Linux priorities are 0..99: two digits */

/* On the own streaming thread. out: "<policy>/<priority>><policy>/<priority>", what the thread carried when it came
 * (inherited) and what it observes after the calls, ">fail" appended when one of them failed: at most 22 characters
 * (other/99>other/99>fail; the daemon takes values under 24); *aff: the CPU mask (CPUs 0..31) as observed after them
 * (0: unknown). 0 when both calls succeeded. */
int waa_own_sched(char *out, size_t n, unsigned *aff)
{
    int pol = -1, fail = 0;
    struct sched_param sp = {0};
    if (pthread_getschedparam(pthread_self(), &pol, &sp)) fail = 1, pol = -1, sp.sched_priority = 0;
    int pol0 = pol, prio0 = sp.sched_priority;
    if (!fail && (pol != SCHED_OTHER || sp.sched_priority)) {
        struct sched_param zero = {0};
        fail = pthread_setschedparam(pthread_self(), SCHED_OTHER, &zero) != 0;
    }
    cpu_set_t s;
    CPU_ZERO(&s);
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    for (long i = 0; i < (cpus > 0 ? cpus : 1) && i < CPU_SETSIZE; i++) CPU_SET(i, &s);
    if (sched_setaffinity(0, sizeof s, &s)) fail = 1;
    if (pthread_getschedparam(pthread_self(), &pol, &sp)) pol = -1, sp.sched_priority = 0;
    *aff = 0;
    CPU_ZERO(&s);
    if (!sched_getaffinity(0, sizeof s, &s))
        for (int i = 0; i < 32; i++)
            if (CPU_ISSET(i, &s)) *aff |= 1u << i;
    snprintf(out, n, "%s/%d>%s/%d%s", pol_name(pol0), prio_shown(prio0), pol_name(pol), prio_shown(sp.sched_priority),
             fail ? ">fail" : "");
    return fail;
}

/* the calling thread's CPU time in us (CLOCK_THREAD_CPUTIME_ID) */
long long waa_thread_cpu_us(void)
{
    struct timespec t;
    if (syscall(SYS_clock_gettime, CLOCK_THREAD_CPUTIME_ID, &t)) return 0;
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
