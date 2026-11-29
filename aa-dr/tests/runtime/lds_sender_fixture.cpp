#include "lds_sender_fixture.h"
#include "datagram_sender_fixture.h"

#include <cassert>
#include <cstddef>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static thread_local bool fixture_lds_send;

FixtureLdsSend::FixtureLdsSend():previous_(fixture_lds_send) { fixture_lds_send=true; }
FixtureLdsSend::~FixtureLdsSend() { fixture_lds_send=previous_; }

extern "C" ssize_t __real_sendto(int,const void*,size_t,int,const sockaddr*,socklen_t);
extern "C" ssize_t __wrap_sendto(int fd,const void* bytes,size_t size,int flags,
                                  const sockaddr* addr,socklen_t len) {
    if(!fixture_lds_send || !(flags&MSG_DONTWAIT))return __real_sendto(fd,bytes,size,flags,addr,len);
    ssize_t sent;
    send_fixture_datagram("lds",[&]{
        sent=__real_sendto(fd,bytes,size,flags,addr,len);
        return sent>=0;
    },stdout); // The tap fixture captures the product's stderr diagnostic.
    return sent;
}

extern "C" ssize_t __real_sendmsg(int,const msghdr*,int);
extern "C" ssize_t __wrap_sendmsg(int fd,const msghdr* msg,int flags) {
    if(!fixture_lds_send || !(flags&MSG_DONTWAIT))return __real_sendmsg(fd,msg,flags);
    ssize_t sent;
    send_fixture_datagram("lds_offer",[&]{
        sent=__real_sendmsg(fd,msg,flags);
        return sent>=0;
    },stdout);
    return sent;
}

void send_fixture_malformed_lds(const char* channel) {
    const int fd=socket(AF_UNIX,SOCK_DGRAM|SOCK_NONBLOCK,0);assert(fd>=0);
    sockaddr_un addr=sockaddr_un();addr.sun_family=AF_UNIX;
    const size_t length=strlen(channel);memcpy(addr.sun_path+1,channel,length);
    const socklen_t size=static_cast<socklen_t>(offsetof(sockaddr_un,sun_path)+1+length);
    const FixtureLdsSend retry;
    assert(sendto(fd,"bad",3,MSG_DONTWAIT,reinterpret_cast<sockaddr*>(&addr),size)==3);
    assert(!close(fd));
}
