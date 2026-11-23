/* own_sched.c: the own decode thread's scheduling, affinity and CPU time (aacfix.c "the playback paths"; README.md
 * "Playback paths"). The own pipeline's streaming thread is created by GStreamer on aap_service's media work thread
 * and inherits that thread's policy and affinity (aap_service runs pinned to the second core, sm.conf affinity_mask
 * 0x02). It keeps the affinity: the car's first core is the busy one (README "CPU placement"). A real-time policy is
 * NOT kept: decoding must never run above the video threads, so the thread goes back to SCHED_OTHER (priority 0). */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* Called once on the own streaming thread. out: "<policy>/<priority>" as inherited, then ">other" when a real-time
 * policy was reset (">fail" when the reset was refused). 1 when it reset the policy. */
int waa_own_sched(char *out, size_t n)
{
    int pol = 0;
    struct sched_param sp = {0};
    if (pthread_getschedparam(pthread_self(), &pol, &sp)) {
        snprintf(out, n, "?");
        return 0;
    }
    int rt = pol == SCHED_FIFO || pol == SCHED_RR, reset = 0;
    if (rt) {
        struct sched_param zero = {0};
        reset = !pthread_setschedparam(pthread_self(), SCHED_OTHER, &zero);
    }
    snprintf(out, n, "%s/%d%s", pol == SCHED_FIFO ? "fifo" : pol == SCHED_RR ? "rr" : pol == SCHED_OTHER ? "other" : "x",
             sp.sched_priority, rt ? (reset ? ">other" : ">fail") : "");
    return reset;
}

/* the calling thread's CPU affinity, CPUs 0..31 as a mask (0: unknown) */
unsigned waa_own_aff(void)
{
    cpu_set_t s;
    CPU_ZERO(&s);
    if (sched_getaffinity(0, sizeof s, &s)) return 0;
    unsigned m = 0;
    for (int i = 0; i < 32; i++)
        if (CPU_ISSET(i, &s)) m |= 1u << i;
    return m;
}

/* the calling thread's CPU time in us (CLOCK_THREAD_CPUTIME_ID) */
long long waa_thread_cpu_us(void)
{
    struct timespec t;
    if (syscall(SYS_clock_gettime, CLOCK_THREAD_CPUTIME_ID, &t)) return 0;
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
