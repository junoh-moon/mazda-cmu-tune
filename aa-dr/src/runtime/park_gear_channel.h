#ifndef MX5_RUNTIME_PARK_GEAR_CHANNEL_H
#define MX5_RUNTIME_PARK_GEAR_CHANNEL_H
#include "../navigation/park_gear.h"
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <time.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>

namespace mx5 { namespace runtime {
inline int gear_socket(const char* root,bool listener,const char* name="g3-gear") {
    sockaddr_un addr=sockaddr_un();addr.sun_family=AF_UNIX;
    int n=snprintf(addr.sun_path+1,sizeof(addr.sun_path)-1,"%s/%s",root,name);
    if(n<=0 || size_t(n)>=sizeof(addr.sun_path)-1)return -1;
    socklen_t len=offsetof(sockaddr_un,sun_path)+1+n;
    int fd=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_NONBLOCK|SOCK_CLOEXEC,0);
    if(fd<0)return -1;
    sockaddr* a=reinterpret_cast<sockaddr*>(&addr);
    if(listener ? (bind(fd,a,len) || listen(fd,1)) : connect(fd,a,len)) {
        close(fd);return -1;
    }
    return fd;
}

// A dead collector closes its connected socket even on SIGKILL. The next
// collector starts a distinct generation, including after a dropped packet.
class ParkGearChannel {
public:
    ~ParkGearChannel() { if(peer_>=0)close(peer_);if(listener_>=0)close(listener_); }
    void open(const char* root,uid_t uid) {
        uid_=uid;listener_=gear_socket(root,true);
        if(listener_<0)return;
        // The collector may have sampled gear before this socket existed.
        // A one-shot wake asks it to connect here and send its latest level.
        int wake=gear_socket(root,false,"g3-gear-ready");
        if(wake>=0)close(wake);
    }
    int fd() const { return peer_>=0?peer_:listener_; }
    template<class Sink> void ready(uint64_t now,Sink sink) {
        if(peer_<0) {
            int fd=accept(listener_,0,0);
            if(fd<0)return;
            ucred cred=ucred();socklen_t n=sizeof cred;
            if(fcntl(fd,F_SETFD,FD_CLOEXEC)<0 || getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&cred,&n) || cred.uid!=uid_) { close(fd);return; }
            peer_=fd;remote_=0;accepted_=now;last_=0;
        }
        for(unsigned i=0;i<32;++i) {
            navigation::ParkGear g=navigation::ParkGear();
            ssize_t n=recv(peer_,&g,sizeof g,MSG_TRUNC|MSG_DONTWAIT);
            if(n<0 && (errno==EAGAIN || errno==EINTR))return;
            if(n==sizeof g && g.ns>now) {
                // The producer can publish the next item after the poll wake.
                timespec checked;
                if(clock_gettime(CLOCK_MONOTONIC,&checked))break;
                now=uint64_t(checked.tv_sec)*1000000000ULL+checked.tv_nsec;
            }
            if(n!=sizeof g || !g.ns || g.ns<last_ || g.ns>now || !g.generation ||
               g.source>2 || g.value>255)break;
            if(g.generation!=remote_) { remote_=g.generation;++gen_; }
            last_=g.ns;g.generation=gen_;sink(g,g.ns<accepted_?accepted_:g.ns);
        }
        close(peer_);peer_=-1;
        sink(navigation::ParkGear{now,++gen_,0,0},now);
    }
private:
    int listener_=-1,peer_=-1;
    uid_t uid_=0;
    uint32_t remote_=0,gen_=0;
    uint64_t last_=0,accepted_=0;
};
} }
#endif
