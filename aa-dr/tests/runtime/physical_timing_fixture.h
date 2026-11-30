#ifndef MX5DR_PHYSICAL_TIMING_FIXTURE_H
#define MX5DR_PHYSICAL_TIMING_FIXTURE_H

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

namespace physical_timing {
enum Verdict { PASS, FAIL, INCONCLUSIVE };
static sigset_t continue_signal;
static std::atomic<unsigned> resumed(0);

inline void observe_suspension() {
    assert(sigemptyset(&continue_signal) == 0);
    assert(sigaddset(&continue_signal, SIGCONT) == 0);
    // SIGCONT resumes a stopped process even while blocked. Leave it
    // pending so the measuring thread can collect it at either endpoint.
    assert(pthread_sigmask(SIG_BLOCK, &continue_signal, 0) == 0);
}
inline unsigned suspension_count() {
    const timespec no_wait = {0, 0};
    if(sigtimedwait(&continue_signal, 0, &no_wait) == SIGCONT)
        resumed.fetch_add(1, std::memory_order_relaxed);
    return resumed.load(std::memory_order_relaxed);
}
inline uint64_t ns(clockid_t clock) {
    timespec t;
    assert(clock_gettime(clock, &t) == 0);
    return uint64_t(t.tv_sec) * 1000000000ULL + t.tv_nsec;
}

// Open on the product thread. For a cross-thread stimulus the producer can
// sample this same thread's scheduler counters without waiting for a turn.
class ThreadClock {
    int fd_;
    clockid_t cpu_;
public:
    struct Stamp {
        uint64_t wall, cpu, queued;
        long involuntary;
        unsigned continued;
        bool schedstat;
    };

    ThreadClock(): fd_(-1), cpu_(CLOCK_THREAD_CPUTIME_ID) {}
    ~ThreadClock() { if(fd_ >= 0) close(fd_); }
    void bind(bool cross_thread = false) {
        if(cross_thread)assert(pthread_getcpuclockid(pthread_self(), &cpu_) == 0);
        fd_ = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
    }
    Stamp counters(bool same_thread) const {
        const int saved_errno = errno;
        Stamp stamp = Stamp();
        char text[96];
        const ssize_t len = fd_ < 0 ? -1 : pread(fd_, text, sizeof text - 1, 0);
        if(len > 0) {
            text[len] = '\0';
            unsigned long long cpu, queued;
            if(std::sscanf(text, "%llu %llu", &cpu, &queued) == 2) {
                stamp.queued = queued;
                stamp.schedstat = true;
            }
        }
        stamp.cpu = ns(cpu_);
        stamp.continued = suspension_count();
        if(same_thread) {
            struct rusage usage;
            assert(getrusage(RUSAGE_THREAD, &usage) == 0);
            stamp.involuntary = usage.ru_nivcsw;
        }
        errno = saved_errno;
        return stamp;
    }
    Stamp start(bool same_thread = true) const {
        Stamp stamp = counters(same_thread);
        stamp.wall = ns(CLOCK_MONOTONIC);
        return stamp;
    }
    Stamp finish(bool same_thread = true) const {
        const uint64_t wall = ns(CLOCK_MONOTONIC);
        Stamp stamp = counters(same_thread);
        stamp.wall = wall;
        return stamp;
    }
};

struct Sample {
    uint64_t wall, cpu, queued;
    bool suspended, unaccounted_switch;

    Sample(const ThreadClock::Stamp& begin, const ThreadClock::Stamp& end):
        wall(end.wall - begin.wall), cpu(end.cpu - begin.cpu),
        queued(end.queued >= begin.queued ? end.queued - begin.queued : 0),
        suspended(begin.continued != end.continued),
        unaccounted_switch(!begin.schedstat || !end.schedstat ||
                           (!end.queued && end.involuntary != begin.involuntary)) {}

    Verdict verdict(uint64_t limit, bool inclusive = false) const {
        const uint64_t first_failure = limit + (inclusive ? 1 : 0);
        if(wall < first_failure) return PASS;
        if(cpu >= first_failure) return FAIL;
        // Runnable time spent waiting for a CPU is scheduler time. Time in a
        // product wait (poll, sleep, mutex, I/O) stays charged to the product.
        // An over-limit observation with insufficient evidence stays inconclusive.
        if(suspended || unaccounted_switch || queued > wall - first_failure)
            return INCONCLUSIVE;
        return FAIL;
    }
};
}

#endif
