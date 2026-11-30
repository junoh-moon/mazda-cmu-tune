// Included in the collector after its bounded service-bus helpers. A private
// connection prevents synchronous position polls delaying gear notifications.
class ParkGearBus {
public:
  explicit ParkGearBus(const char* root):root_(root) {}
  ~ParkGearBus() { stop(); }
  void start() {
    if(started_ || pipe(wake_))return;
    if(fcntl(wake_[0],F_SETFD,FD_CLOEXEC)<0 || fcntl(wake_[1],F_SETFD,FD_CLOEXEC)<0) {
      close(wake_[0]);close(wake_[1]);return;
    }
    if(mx5::runtime::create_thread(&thread_,run,this,64u<<10,false))started_=true;
    else { close(wake_[0]);close(wake_[1]); }
  }
  void stop() {
    if(!started_)return;
    close(wake_[1]); // POLLHUP also wakes a waiter.
    pthread_join(thread_,0);
    close(wake_[0]);started_=false;
  }
private:
  const char* root_;
  bool started_=false;
  pthread_t thread_;
  int wake_[2], peer_=-1;
  mx5::navigation::ParkGear latest_={0,0,0,0};
  uint32_t generation_=0,owner_query_=0,gear_query_=0;
  char owner_[256]={};
  static const char* bcm() { return "com.jci.vbs.bcm"; }
  static const char* path() { return "/com/jci/vbs/bcm"; }
  static void* run(void* arg) { static_cast<ParkGearBus*>(arg)->listen();return 0; }
  void publish(unsigned source,unsigned gear) {
    latest_={clock_ns(0),generation_,uint16_t(source),uint16_t(gear)};
    if(peer_>=0 && send(peer_,&latest_,sizeof latest_,MSG_DONTWAIT|MSG_NOSIGNAL)==sizeof latest_)return;
    if(peer_>=0)close(peer_);
    connect_worker();
  }
  void connect_worker() {
    peer_=mx5::runtime::gear_socket(root_,false);
    if(peer_>=0 && send(peer_,&latest_,sizeof latest_,MSG_DONTWAIT|MSG_NOSIGNAL)!=sizeof latest_) {
      close(peer_);peer_=-1;
    }
  }
  void worker_ready(int listener) {
    int wake=accept(listener,0,0);
    if(wake<0)return;
    close(wake);
    if(!latest_.ns)return;
    if(peer_>=0) {
      // If publish won the race it already delivered the level. A previous
      // worker may instead have exited between observations.
      char byte;
      if(recv(peer_,&byte,1,MSG_PEEK|MSG_DONTWAIT)<0 && errno==EAGAIN)return;
      close(peer_);
    }
    connect_worker();
  }
  uint32_t ask(DBusConnection* c,const char* dest,const char* object,const char* iface,
               const char* method,const char* arg=0) {
    DBusMessage* m=dbus_message_new_method_call(dest,object,iface,method);
    if(!m)return 0;
    dbus_message_set_auto_start(m,0);
    dbus_uint32_t serial=0;
    if(!arg || dbus_message_append_args(m,DBUS_TYPE_STRING,&arg,DBUS_TYPE_INVALID))
      dbus_connection_send(c,m,&serial);
    dbus_message_unref(m);return serial;
  }
  void owner(DBusConnection* c,const char* name) {
    owner_query_=gear_query_=0;
    ++generation_;publish(0,0);
    snprintf(owner_,sizeof owner_,"%s",name);
    if(owner_[0])gear_query_=ask(c,owner_,path(),bcm(),"GetGearPos");
  }
  void message(DBusConnection* c,DBusMessage* m) {
    const char *name=0,*old=0,*next=0;
    const uint32_t reply=dbus_message_get_reply_serial(m);
    if(dbus_message_has_sender(m,DBUS_SERVICE_DBUS)) {
      if(dbus_message_is_signal(m,DBUS_INTERFACE_DBUS,"NameOwnerChanged") &&
         dbus_message_get_args(m,0,DBUS_TYPE_STRING,&name,DBUS_TYPE_STRING,&old,
                               DBUS_TYPE_STRING,&next,DBUS_TYPE_INVALID) && !strcmp(name,bcm()))owner(c,next);
      else if(reply && reply==owner_query_ && dbus_message_get_type(m)==DBUS_MESSAGE_TYPE_METHOD_RETURN &&
              dbus_message_get_args(m,0,DBUS_TYPE_STRING,&next,DBUS_TYPE_INVALID))owner(c,next);
      return;
    }
    if(!owner_[0] || !dbus_message_has_sender(m,owner_))return;
    const bool signal=dbus_message_is_signal(m,bcm(),"GearPosNotification") && dbus_message_has_path(m,path());
    if(!signal && !(reply && reply==gear_query_ && dbus_message_get_type(m)==DBUS_MESSAGE_TYPE_METHOD_RETURN))return;
    unsigned char value=255;
    gear_query_=0; // even a malformed notification supersedes the older reply
    if(!dbus_message_get_args(m,0,DBUS_TYPE_BYTE,&value,DBUS_TYPE_INVALID))value=255;
    publish(signal?2:1,value);
  }
  void listen() {
    DBusConnection* c=connect_bus();
    if(!c)return;
    const char* rules[]={
      "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='com.jci.vbs.bcm'",
      "type='signal',sender='com.jci.vbs.bcm',path='/com/jci/vbs/bcm',interface='com.jci.vbs.bcm',member='GearPosNotification'"};
    bool ok=true;
    for(const char* rule:rules) {
      DBusMessage* reply=call(c,DBUS_SERVICE_DBUS,DBUS_PATH_DBUS,DBUS_INTERFACE_DBUS,"AddMatch",rule);
      if(!reply) { ok=false;break; }
      dbus_message_unref(reply);
    }
    int fd=-1;
    if(ok && dbus_connection_get_unix_fd(c,&fd)) {
      int ready=mx5::runtime::gear_socket(root_,true,"g3-gear-ready");
      owner_query_=ask(c,DBUS_SERVICE_DBUS,DBUS_PATH_DBUS,DBUS_INTERFACE_DBUS,"GetNameOwner",bcm());
      while(dbus_connection_read_write(c,0)) {
        while(DBusMessage* m=dbus_connection_pop_message(c)) {
          message(c,m);dbus_message_unref(m);
        }
        pollfd fds[]={{wake_[0],POLLIN,0},{fd,short(POLLIN|(dbus_connection_has_messages_to_send(c)?POLLOUT:0)),0},
                      {ready,POLLIN,0}};
        int n=poll(fds,3,-1);
        if(n<0 && errno==EINTR)continue;
        if(n<0 || fds[0].revents)break;
        if(fds[2].revents&POLLIN)worker_ready(ready);
      }
      if(ready>=0)close(ready);
    }
    if(peer_>=0) { close(peer_);peer_=-1; }
    latest_=mx5::navigation::ParkGear();owner_[0]=0;gear_query_=owner_query_=0;
    dbus_connection_close(c);dbus_connection_unref(c);
  }
};
