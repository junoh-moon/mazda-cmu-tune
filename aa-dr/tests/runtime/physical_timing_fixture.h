#ifndef MX5DR_PHYSICAL_TIMING_FIXTURE_H
#define MX5DR_PHYSICAL_TIMING_FIXTURE_H

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

namespace physical_timing {
enum Verdict { PASS, INCONCLUSIVE, FAIL };
inline bool lane_enabled() {
    const char* lane = std::getenv("MX5_PHYSICAL_LANE");
    const char* emulated = std::getenv("MX5DR_TEST_EMULATED");
    return lane && std::strcmp(lane, "1") == 0 && !emulated;
}
inline const sigset_t& continue_signal() {
    static const sigset_t signal = [] {
        sigset_t set;
        assert(sigemptyset(&set) == 0);
        assert(sigaddset(&set, SIGCONT) == 0);
        return set;
    }();
    return signal;
}

inline void observe_suspension() {
    // SIGCONT resumes a stopped process even while blocked. Leave it
    // pending so the measuring thread can collect it at either endpoint.
    assert(pthread_sigmask(SIG_BLOCK, &continue_signal(), 0) == 0);
}
inline unsigned suspension_count() {
    static std::atomic<unsigned> resumed(0);
    const timespec no_wait = {0, 0};
    if(sigtimedwait(&continue_signal(), 0, &no_wait) == SIGCONT)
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
    const bool scheduler_;
    int fd_;
    clockid_t cpu_;
public:
    struct Stamp {
        uint64_t wall, cpu, queued;
        long involuntary;
        unsigned continued;
        bool schedstat;
    };

    explicit ThreadClock(bool scheduler = true):
        scheduler_(scheduler), fd_(-1), cpu_(CLOCK_THREAD_CPUTIME_ID) {}
    ~ThreadClock() { if(fd_ >= 0) close(fd_); }
    void bind(bool cross_thread = false) {
        if(!scheduler_)return;
        if(cross_thread)assert(pthread_getcpuclockid(pthread_self(), &cpu_) == 0);
        fd_ = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
        if(fd_ < 0) {
            static std::atomic<bool> reported(false);
            if(!reported.exchange(true))
                std::fputs("PHYSICAL source unavailable: /proc/thread-self/schedstat\n", stderr);
        }
    }
    Stamp counters(bool same_thread) const {
        Stamp stamp = Stamp();
        if(!scheduler_)return stamp;
        const int saved_errno = errno;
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

    Sample():wall(0),cpu(0),queued(0),suspended(false),unaccounted_switch(false) {}

    Sample(const ThreadClock::Stamp& begin, const ThreadClock::Stamp& end):
        wall(end.wall - begin.wall), cpu(end.cpu - begin.cpu),
        queued(0), suspended(false), unaccounted_switch(false) {
        include_scheduler(begin,end);
    }

    // CPU time belongs to the primary thread. Other actors can overlap it;
    // only their run-queue and suspension evidence qualifies the interval.
    void include_scheduler(const ThreadClock::Stamp& begin,const ThreadClock::Stamp& end) {
        if(end.queued >= begin.queued)queued += end.queued - begin.queued;
        suspended |= begin.continued != end.continued;
        unaccounted_switch |= !begin.schedstat || !end.schedstat ||
                              (!end.queued && end.involuntary != begin.involuntary);
    }

    Verdict classify(uint64_t limit, bool inclusive = false) const {
        const uint64_t first_failure = limit + (inclusive ? 1 : 0);
        if(!lane_enabled() || wall < first_failure) return PASS;
        if(cpu >= first_failure) return FAIL;
        // Runnable time spent waiting for a CPU is scheduler time. Time in a
        // product wait (poll, sleep, mutex, I/O) stays charged to the product.
        // An over-limit observation with insufficient evidence stays inconclusive.
        if(suspended || unaccounted_switch || queued > wall - first_failure)
            return INCONCLUSIVE;
        return FAIL;
    }

    Verdict verdict(const char* what, uint64_t limit, bool inclusive = false) const {
        const Verdict result = classify(limit, inclusive);
        if(result == PASS) {
            const bool over = inclusive ? wall > limit : wall >= limit;
            std::printf("PHYSICAL %s %s %.3fms %.3fms%s\n",
                        over ? "not-judged" : "ok", what, wall / 1e6, limit / 1e6,
                        over ? " (shared mode; the physical lane judges)" : "");
        }
        return result;
    }
};

// A case with several samples reports one value per bound. In the lane
// an undisturbed failure still wins if a worse sample was disturbed.
class MaxSample {
    const uint64_t limit_;
    Sample sample_;
    Verdict result_;
public:
    explicit MaxSample(uint64_t limit):
        limit_(limit), result_(PASS) {}
    void add(const Sample& sample) {
        const Verdict result = sample.classify(limit_);
        if(result > result_ || (result == result_ && sample.wall > sample_.wall)) {
            sample_ = sample;
            result_ = result;
        }
    }
    uint64_t wall() const { return sample_.wall; }
    Verdict verdict(const char* what) const {
        const Verdict result = sample_.verdict(what, limit_);
        if(result != PASS)
            std::fprintf(stderr,"%s %.3f ms, bound < %.3f ms (cpu=%.3f queued=%.3f%s)\n",
                         what,sample_.wall/1e6,limit_/1e6,sample_.cpu/1e6,sample_.queued/1e6,
                         result==INCONCLUSIVE?" interrupted":"");
        return result;
    }
};
}

#endif
