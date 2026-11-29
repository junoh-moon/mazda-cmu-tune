#ifndef MX5DR_TEST_MOTION_SENDER_FIXTURE_H
#define MX5DR_TEST_MOTION_SENDER_FIXTURE_H

#include "datagram_sender_fixture.h"
#include "navigation/channel.h"

struct FixtureMotionRetryObserver {
    void (*on_full)(const mx5::navigation::RawEvent&,void*);
    void* context;
};

inline bool send_fixture_motion(mx5::navigation::MotionSender& sender,
                                const mx5::navigation::RawEvent& raw,
                                const FixtureMotionRetryObserver* observer=0) {
    if(send_fixture_datagram("motion",[&]{ return sender.send_event(raw); },[&]{
        if(observer)observer->on_full(raw,observer->context);
    },raw.receive_seq))return true;

    const int error=errno;
    fprintf(stderr,"fixture_motion_failure seq=%llu sensor=%u errno=%d received_ns=%llu now_ns=%llu\n",
        (unsigned long long)raw.receive_seq,unsigned(raw.kind),error,
        (unsigned long long)raw.received_ns,(unsigned long long)fixture_sender_clock_ns());
    fflush(stderr);
    errno=error;
    return false;
}

#endif
