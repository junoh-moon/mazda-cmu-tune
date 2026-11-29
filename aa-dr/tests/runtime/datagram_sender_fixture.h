#ifndef MX5DR_TEST_DATAGRAM_SENDER_FIXTURE_H
#define MX5DR_TEST_DATAGRAM_SENDER_FIXTURE_H

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <time.h>

inline uint64_t fixture_sender_clock_ns() {
    timespec now;
    if(clock_gettime(CLOCK_MONOTONIC,&now))std::abort();
    return uint64_t(now.tv_sec)*1000000000ULL+now.tv_nsec;
}

// The send callable must keep the same payload and stop after a full send.
// Only a rejected datagram may be retried. Time spent descheduled still counts.
template<class Send,class OnFull>
bool send_fixture_datagram(const char* channel,Send send,OnFull on_full,
                           uint64_t sequence=0,FILE* log=stderr) {
    const uint64_t start=fixture_sender_clock_ns(),budget=100000000ULL;
    unsigned retries=0;
    int error;
    bool retryable;
    do {
        errno=0;
        if(send()) {
            if(retries)fprintf(log,"fixture_%s_backpressure seq=%llu retries=%u elapsed_ns=%llu\n",
                channel,(unsigned long long)sequence,retries,
                (unsigned long long)(fixture_sender_clock_ns()-start));
            return true;
        }
        error=errno;
        const bool full=error==EAGAIN || error==EWOULDBLOCK;
        retryable=full || error==EINTR;
        if(full)on_full();
        if(!retryable || fixture_sender_clock_ns()-start>=budget)break;
        ++retries;
        const timespec pause={0,1000000};
        nanosleep(&pause,0);
    } while(fixture_sender_clock_ns()-start<budget);
    if(retries || retryable) {
        fprintf(log,"fixture_%s_retry_failed seq=%llu errno=%d retries=%u elapsed_ns=%llu\n",
            channel,(unsigned long long)sequence,error,retries,
            (unsigned long long)(fixture_sender_clock_ns()-start));
        // The caller can abort before a buffered stream is flushed.
        fflush(log);
    }
    errno=error;
    return false;
}

template<class Send>
bool send_fixture_datagram(const char* channel,Send send,FILE* log=stderr) {
    return send_fixture_datagram(channel,send,[]{},0,log);
}

#endif
