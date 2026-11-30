/* Test fixtures only. Process CPU includes every thread; child CPU includes
 * descendants whose usage has been collected by wait. */
#ifndef WAA_TEST_PHYSICAL_CLOCK_H
#define WAA_TEST_PHYSICAL_CLOCK_H

#include <stdlib.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static inline long long physical_clock_us(clockid_t id)
{
    struct timespec t;
    if (syscall(SYS_clock_gettime, id, &t)) abort();
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static inline long long physical_children_cpu_us(void)
{
    struct rusage children;
    if (getrusage(RUSAGE_CHILDREN, &children)) abort();
    return ((long long)children.ru_utime.tv_sec + children.ru_stime.tv_sec) * 1000000
        + children.ru_utime.tv_usec + children.ru_stime.tv_usec;
}

static inline long long physical_cpu_us(void)
{
    return physical_clock_us(CLOCK_PROCESS_CPUTIME_ID) + physical_children_cpu_us();
}

#endif
