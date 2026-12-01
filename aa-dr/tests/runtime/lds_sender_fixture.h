#ifndef MX5DR_TEST_LDS_SENDER_FIXTURE_H
#define MX5DR_TEST_LDS_SENDER_FIXTURE_H

#include "runtime/lds_association_channel.h"
#include "runtime/lds_sideband.h"

// Link lds_sender_fixture.cpp with --wrap=sendto and --wrap=sendmsg.
// Scope this to fixture input so the actual sender can assign its sequence,
// loss counters and offer timestamp once, even when the socket needs a retry.
class FixtureLdsSend {
public:
    FixtureLdsSend();
    ~FixtureLdsSend();
    FixtureLdsSend(const FixtureLdsSend&)=delete;
    FixtureLdsSend& operator=(const FixtureLdsSend&)=delete;
private:
    const bool previous_;
};

inline bool send_fixture_lds(mx5::runtime::lds_sideband::Sender& sender,
                      const mx5::runtime::lds_sideband::Record& record) {
    const FixtureLdsSend retry;
    return sender.try_send(record);
}
inline bool offer_fixture_lds(mx5::runtime::lds_association::Publisher& publisher,
                       const char* channel,uint64_t now) {
    const FixtureLdsSend retry;
    return publisher.offer(channel,now);
}

void send_fixture_malformed_lds(const char* channel);

#endif
