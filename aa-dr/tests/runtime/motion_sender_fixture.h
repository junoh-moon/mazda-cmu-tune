#ifndef MX5DR_TEST_MOTION_SENDER_FIXTURE_H
#define MX5DR_TEST_MOTION_SENDER_FIXTURE_H

// Include after runtime.cpp for the fixture's monotonic clock.
struct FixtureMotionRetryObserver {
    void (*on_full)(const N::RawEvent&,void*);
    void* context;
};

// Fixture-only delivery policy. Never change product MotionSender loss behavior.
// Retry only while the observed elapsed time is below 100 ms. Scheduling can
// extend wall time; the receiver still enforces its 250 ms age limit. Preserve
// the same datagram and record retries; never refresh timestamps to hide delay.
static bool send_fixture_motion(N::MotionSender& sender,const N::RawEvent& raw,
                                const FixtureMotionRetryObserver* observer=0) {
    const uint64_t start=clock_ns(0);unsigned retries=0;int last_errno=0;
    for(;;) {
        if(retries) {
            const uint64_t now=clock_ns(0);
            if(now<start||now-start>=100000000ULL)break;
        }
        errno=0;
        if(sender.send_event(raw)) {
            if(retries)fprintf(stderr,"fixture_motion_backpressure seq=%llu retries=%u elapsed_ns=%llu\n",
                (unsigned long long)raw.receive_seq,retries,(unsigned long long)(clock_ns(0)-start));
            return true;
        }
        last_errno=errno;
        if(observer&&(last_errno==EAGAIN||last_errno==EWOULDBLOCK))
            observer->on_full(raw,observer->context);
        const uint64_t now=clock_ns(0);
        if((last_errno!=EAGAIN&&last_errno!=EWOULDBLOCK&&last_errno!=EINTR)||
           now<start||now-start>=100000000ULL)break;
        ++retries;const timespec pause={0,1000000};nanosleep(&pause,0);
    }
    fprintf(stderr,"fixture_motion_failure seq=%llu sensor=%u errno=%d retries=%u received_ns=%llu now_ns=%llu\n",
        (unsigned long long)raw.receive_seq,unsigned(raw.kind),last_errno,retries,
        (unsigned long long)raw.received_ns,(unsigned long long)clock_ns(0));
    errno=last_errno;return false;
}

#endif
