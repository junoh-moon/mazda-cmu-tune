#ifndef MX5_RUNTIME_WHEEL_SCALE_STORE_H
#define MX5_RUNTIME_WHEEL_SCALE_STORE_H
// The wheel scale store (validation/WHEEL_SCALE_2026-12-11.md 2.3 and 2.5):
// one line in <package>/logs/wheel-scale.v1, read once at worker start and
// written by the G3 store thread (mailbox target G3_TARGET_WHEEL_SCALE, the
// same temp-file-and-rename write as g3-heading.v1), never by the worker.
//   MX5WS 1 <k_ppm> <sg_dm> <sw_dm> <writes> <crc32 hex8>\n
// k in millionths, S_G and S_W in 0.1 m, writes = successful writes so far.
// The CRC32 (g3_crc32) covers every byte before the space that precedes it,
// as in the G3 record. Anything that does not decode, or decodes to a state
// the learner would refuse, starts the learner from k = 1.000.
// WheelScaleKeeper runs on the worker: when to ask for a write, and the
// wheel_scale journal rows (diagnostic; a row that does not fit is dropped
// and counted, never j.fail()).
#include "navigation/wheel_scale.h"
#include "runtime/g3_heading.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mx5 { namespace runtime {

static const size_t WHEEL_SCALE_LINE_MAX=96;
static const uint64_t WHEEL_SCALE_STILL_NS=5000000000ULL;   // first write
// the fsync rewrite uses G3_FSYNC_MIN_STOP_NS (60 s), as the G3 store
static const unsigned WHEEL_SCALE_FAILURES_MAX=3;           // per worker
// Mailbox seqs: WHEEL_SCALE_SEQ_BIT | n, n from 1. Apart from every G3 seq in
// the store thread's one result slot: G3 records count up from 1 and G3
// tokens up from G3_TOKEN_SEQ_BASE (0x80000000), so 0x80000000 itself would
// meet the second token request.
static const uint32_t WHEEL_SCALE_SEQ_BIT=0xC0000000u;
static const size_t WHEEL_SCALE_ROW_MAX=512;
static const uint64_t WHEEL_SCALE_K_PPM_MIN=970000, WHEEL_SCALE_K_PPM_MAX=1030000;

enum WheelScaleLoad { WS_LOAD_OK=0, WS_LOAD_MISSING, WS_LOAD_UNREADABLE, WS_LOAD_CORRUPT, WS_LOAD_RANGE };
inline const char* wheel_scale_load_name(WheelScaleLoad l) {
    static const char* const names[]={"ok","missing","unreadable","corrupt","range"};
    return unsigned(l)<sizeof names/sizeof names[0]?names[l]:"unknown";
}
// The store line for s and writes in out (with its NUL); its length, or 0
// when out has no room or s is a state the learner would refuse.
inline size_t wheel_scale_encode(const navigation::WheelScaleState& s,uint32_t writes,char* out,size_t cap) {
    if(!out || !navigation::wheel_scale_state_ok(s))return 0;
    char body[WHEEL_SCALE_LINE_MAX];
    const int b=snprintf(body,sizeof body,"MX5WS 1 %lld %lld %lld %lu",llround(s.k*1e6),llround(s.sg_m*10.0),
                         llround(s.sw_m*10.0),(unsigned long)writes);
    if(b<=0 || size_t(b)>=sizeof body)return 0;
    const int n=snprintf(out,cap,"%s %08lx\n",body,(unsigned long)g3_crc32(body,size_t(b)));
    return n>0 && size_t(n)<cap?size_t(n):0;
}
// Strict: one line of seven tokens with single spaces, unsigned decimals
// without signs or leading zeros, a lowercase hex8 CRC. out and writes are
// set only on WS_LOAD_OK.
inline WheelScaleLoad wheel_scale_decode(const char* s,size_t n,navigation::WheelScaleState* out,uint32_t* writes) {
    if(!s || !n || n>WHEEL_SCALE_LINE_MAX || s[n-1]!='\n')return WS_LOAD_CORRUPT;
    const char* tok[7];size_t len[7];size_t count=0,start=0;
    for(size_t i=0;i+1<n;++i) {
        if(s[i]==' ') {
            if(i==start || count==6)return WS_LOAD_CORRUPT;   // an empty token, or an eighth
            tok[count]=s+start;len[count++]=i-start;start=i+1;
        } else if(s[i]<'!' || s[i]>'~') return WS_LOAD_CORRUPT;   // a second line, a NUL, a control byte
    }
    if(count!=6 || start+1>=n)return WS_LOAD_CORRUPT;
    tok[6]=s+start;len[6]=n-1-start;
    if(len[0]!=5 || memcmp(tok[0],"MX5WS",5) || len[1]!=1 || tok[1][0]!='1' || !g3_detail::hex8(tok[6],len[6]))
        return WS_LOAD_CORRUPT;
    uint32_t crc=0;
    for(size_t i=0;i<8;++i) { const char c=tok[6][i];crc=(crc<<4)|uint32_t(c<='9'?c-'0':c-'a'+10); }
    if(g3_crc32(s,size_t(tok[6]-s)-1)!=crc)return WS_LOAD_CORRUPT;
    uint64_t k,sg,sw,w;
    if(!g3_detail::parse_u64(tok[2],len[2],UINT64_MAX,&k) || !g3_detail::parse_u64(tok[3],len[3],UINT64_MAX,&sg) ||
       !g3_detail::parse_u64(tok[4],len[4],UINT64_MAX,&sw) || !g3_detail::parse_u64(tok[5],len[5],0xFFFFFFFFu,&w))
        return WS_LOAD_CORRUPT;
    if(k<WHEEL_SCALE_K_PPM_MIN || k>WHEEL_SCALE_K_PPM_MAX)return WS_LOAD_RANGE;
    navigation::WheelScaleState st;
    st.sg_m=double(sg)/10.0;st.sw_m=double(sw)/10.0;st.k=double(k)/1e6;
    if(!navigation::wheel_scale_state_ok(st))return WS_LOAD_RANGE;
    *out=st;*writes=uint32_t(w);
    return WS_LOAD_OK;
}
// dir/wheel-scale.v1, never followed, regular files only. Anything but
// WS_LOAD_OK leaves the initial state {0, 0, 1.0} and writes 0.
inline WheelScaleLoad wheel_scale_load_at(const char* dir,navigation::WheelScaleState* out,uint32_t* writes) {
    *out=navigation::wheel_scale_initial();*writes=0;
    char path[512];
    const int p=dir?snprintf(path,sizeof path,"%s/%s",dir,WHEEL_SCALE_STORE_NAME):-1;
    if(p<=0 || size_t(p)>=sizeof path)return WS_LOAD_UNREADABLE;
    const int fd=open(path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if(fd<0)return errno==ENOENT?WS_LOAD_MISSING:WS_LOAD_UNREADABLE;
    struct stat st;
    if(fstat(fd,&st) || !S_ISREG(st.st_mode)) { close(fd);return WS_LOAD_UNREADABLE; }
    char buf[WHEEL_SCALE_LINE_MAX+1];
    size_t n=0;
    for(;;) {
        const ssize_t got=read(fd,buf+n,sizeof buf-n);
        if(got<0 && errno==EINTR)continue;
        if(got<0) { close(fd);return WS_LOAD_UNREADABLE; }
        if(!got)break;
        n+=size_t(got);
        if(n==sizeof buf) { close(fd);return WS_LOAD_CORRUPT; }   // over the size limit
    }
    close(fd);
    return wheel_scale_decode(buf,n,out,writes);
}
// <root>/logs/wheel-scale.v1.
inline WheelScaleLoad wheel_scale_load(const char* root,navigation::WheelScaleState* out,uint32_t* writes) {
    char dir[512];
    const int p=root?snprintf(dir,sizeof dir,"%s/logs",root):-1;
    if(p<=0 || size_t(p)>=sizeof dir) { *out=navigation::wheel_scale_initial();*writes=0;return WS_LOAD_UNREADABLE; }
    return wheel_scale_load_at(dir,out,writes);
}
// Synchronous write of one store line (the replay tool; the product writes
// through the G3 store thread).
inline G3IoResult wheel_scale_write_io(const char* dir,const char* line,size_t n,bool sync) {
    return g3_write_atomic_at(dir,WHEEL_SCALE_STORE_NAME,WHEEL_SCALE_STORE_TEMP,line,n,0,0,0,sync);
}

// Worker side. Call take_request on every worker tick (it notices the stops),
// post the line to the G3 mailbox with target G3_TARGET_WHEEL_SCALE, call
// cancel() on every tick the request is in flight, and hand the mailbox
// result to result(); on success the worker passes *stored_report_seq to
// WheelScale::stored().
//   first write: dirty, wheels exactly 0 for 5 s, no successful write in
//     this stop yet; no fsync.
//   fsync rewrite: the last successful write was this stop's and had no
//     fsync, and the stop reaches 60 s (G3_FSYNC_MIN_STOP_NS).
// Only while the mailbox is idle, no G3 request is in flight and the G3 I/O
// block is clear. Failed writes count over the worker's whole life (not
// only in a row); after WHEEL_SCALE_FAILURES_MAX the worker writes no more.
// As in the G3 store, cancelled or stale results are not failures (the stop
// asks again) and stopped (capture stop or worker exit) ends the writes.
// After any result that is not a success, the next request waits
// G3_WRITE_MIN_NS from that result (G3 spaces its requests the same way), so
// one passing fault cannot spend every failure in three ticks.
class WheelScaleKeeper {
public:
    WheelScaleKeeper() { reset(false); }
    // Once per worker, with the load result and the state the learner began
    // from. Off: no requests and no rows.
    template<class J> void begin(J& j,bool on,WheelScaleLoad load,const navigation::WheelScaleState& s,
                                 uint32_t writes) {
        reset(on);writes_=writes;
        if(on)row(j,",\"event\":\"start\",\"on\":true,\"load\":\"%s\",\"k\":%.6f,\"sg_m\":%.1f,\"sw_m\":%.1f,"
                  "\"writes\":%lu}",wheel_scale_load_name(load),s.k,s.sg_m,s.sw_m,(unsigned long)writes);
    }
    // One row per closed block not written yet; blocks that fell out of the
    // report ring are counted in the next row's "lost".
    template<class J> void block_rows(J& j,const navigation::WheelScale& ws) {
        if(!on_)return;
        const uint32_t last=ws.report_seq();
        uint32_t lost=0;
        const uint32_t ring=uint32_t(navigation::WS_REPORT_RING);
        if(last>rows_seq_ && last-rows_seq_>ring) { lost=last-ring-rows_seq_;rows_seq_=last-ring; }
        while(rows_seq_<last) {
            navigation::WheelScaleReport r;
            if(ws.report(++rows_seq_,&r)) { block_row(j,r,lost);lost=0; }
            else ++lost;
        }
    }
    // One block row (block_rows; public for the row tests).
    template<class J> void block_row(J& j,const navigation::WheelScaleReport& r,uint32_t lost) {
        const navigation::WheelScaleCounts& c=r.counts;
        row(j,",\"event\":\"block\",\"seq\":%lu,\"t_ns\":%llu,\"result\":\"%s\",\"r\":%.5f,\"g_m\":%.1f,\"w_m\":%.1f,"
              "\"k\":%.6f,\"sg_m\":%.1f,\"sw_m\":%.1f,\"boot_m\":[%.1f,%.1f],"
              "\"pairs\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu],\"acc_m\":%.1f,\"lost\":%lu}",
            (unsigned long)r.seq,(unsigned long long)r.t_ns,navigation::wheel_scale_result_name(r.result),r.r,r.g_m,
            r.w_m,r.state.k,r.state.sg_m,r.state.sw_m,r.boot_g_m,r.boot_w_m,(unsigned long)c.accepted,
            (unsigned long)c.untimed,(unsigned long)c.gate[0],(unsigned long)c.gate[1],(unsigned long)c.gate[2],
            (unsigned long)c.gate[3],(unsigned long)c.gate[4],(unsigned long)c.gate[5],(unsigned long)c.gate[6],
            (unsigned long)c.gate[7],(unsigned long)c.gate[8],(unsigned long)c.gate[9],c.accepted_w_m,
            (unsigned long)lost);
    }
    // A store line for the G3 mailbox (the learner's current state and
    // writes()+1), or false. A true return puts the request in flight.
    bool take_request(uint64_t now_ns,const navigation::WheelScale& ws,bool mailbox_idle,bool g3_in_flight,
                      const char* io_block,char* line,size_t cap,size_t* n,uint32_t* seq,bool* sync) {
        const bool still=ws.still(now_ns,WHEEL_SCALE_STILL_NS);
        if(still && !was_still_)++stop_;
        was_still_=still;
        if(!on_ || stopped_ || in_flight_ || !mailbox_idle || g3_in_flight || io_block || !still ||
           failures_>=WHEEL_SCALE_FAILURES_MAX)return false;
        if(retry_wait_ && now_ns>=retry_from_ns_ && now_ns-retry_from_ns_<G3_WRITE_MIN_NS)return false;
        bool want_sync;
        if(ws.dirty() && written_stop_!=stop_)want_sync=false;
        else if(unsynced_ && written_stop_==stop_ && ws.still(now_ns,G3_FSYNC_MIN_STOP_NS))want_sync=true;
        else return false;
        const navigation::WheelScaleState s=ws.learner().state();
        const size_t got=wheel_scale_encode(s,writes_+1,line,cap);
        if(!got)return false;
        if(++requests_>uint32_t(~WHEEL_SCALE_SEQ_BIT))requests_=1;
        in_flight_=true;flight_seq_=WHEEL_SCALE_SEQ_BIT|requests_;flight_sync_=want_sync;flight_state_=s;
        flight_report_seq_=ws.report_seq();flight_stop_=stop_;cancel_why_=0;
        *n=got;*seq=flight_seq_;*sync=want_sync;
        return true;
    }
    // While a request is in flight, every worker turn before its result is
    // collected: the request's own rule again, as the G3 cancel does
    // (io_block: g3_io_block not strict; the stop the request needed, 5 s or
    // 60 s for the fsync rewrite). When it fails, cancel_gen moves, so the
    // store thread drops the write at its next gated step (open, fsync,
    // rename) and the value stays dirty for the next qualifying stop. The
    // first reason goes in the store row ("why"). Returns the reason, or 0.
    const char* cancel(uint64_t now_ns,const navigation::WheelScale& ws,const char* io_block,G3Mailbox& m) {
        if(!in_flight_)return 0;
        const char* why=io_block;
        if(!why && !ws.still(now_ns,flight_sync_?G3_FSYNC_MIN_STOP_NS:WHEEL_SCALE_STILL_NS))why="not_still";
        if(!why)return 0;
        if(!cancel_why_)cancel_why_=why;
        m.cancel_gen.fetch_add(1,std::memory_order_acq_rel);
        return why;
    }
    // The mailbox refused the request: nothing in flight, asked again next turn.
    void post_failed() { in_flight_=false; }
    bool in_flight(uint32_t* seq) const { if(in_flight_)*seq=flight_seq_;return in_flight_; }
    // The store thread's result for seq: a store row; true when written, and
    // then *stored_report_seq is the report seq at the request.
    template<class J> bool result(J& j,uint64_t now_ns,uint32_t seq,const G3IoResult& r,uint32_t* stored_report_seq) {
        if(!in_flight_ || seq!=flight_seq_)return false;
        in_flight_=false;
        const bool written=r.stage==G3_IO_OK;
        retry_wait_=!written;retry_from_ns_=now_ns;
        if(written) {
            ++writes_;unsynced_=!flight_sync_;written_stop_=flight_stop_;
            *stored_report_seq=flight_report_seq_;
        } else if(r.stage==G3_IO_STOPPED) stopped_=true;
        else if(r.stage!=G3_IO_CANCELLED && r.stage!=G3_IO_STALE) ++failures_;
        char why[48]="";
        if(r.stage==G3_IO_CANCELLED)snprintf(why,sizeof why,",\"why\":\"%s\"",cancel_why_?cancel_why_:"unknown");
        row(j,",\"event\":\"store\",\"t_ns\":%llu,\"result\":\"%s\",\"stage\":\"%s\",\"step\":\"%s\",\"errno\":%d,"
              "\"sync\":%d,\"k\":%.6f,\"sw_m\":%.1f,\"writes\":%lu%s}",
            (unsigned long long)now_ns,written?"written":"failed",g3_io_stage_name(r.stage),g3_step_name(r.step),
            r.error,flight_sync_?1:0,flight_state_.k,flight_state_.sw_m,(unsigned long)writes_,why);
        if(failures_>=WHEEL_SCALE_FAILURES_MAX && !off_row_) {
            off_row_=true;
            row(j,",\"event\":\"store_off\",\"failures\":%u}",failures_);
        }
        return written;
    }
    uint32_t writes() const { return writes_; }
    unsigned failures() const { return failures_; }
    unsigned dropped_rows() const { return dropped_; }
private:
    void reset(bool on) {
        on_=on;stopped_=in_flight_=flight_sync_=was_still_=unsynced_=off_row_=retry_wait_=false;
        writes_=requests_=flight_seq_=flight_report_seq_=rows_seq_=0;
        failures_=dropped_=0;stop_=written_stop_=flight_stop_=retry_from_ns_=0;
        flight_state_=navigation::wheel_scale_initial();cancel_why_=0;
    }
    template<class J> void row(J& j,const char* fmt,...) __attribute__((format(printf,3,4)));
    bool on_, stopped_, in_flight_, flight_sync_, was_still_, unsynced_, off_row_, retry_wait_;
    uint32_t writes_, requests_, flight_seq_, flight_report_seq_, rows_seq_;
    unsigned failures_, dropped_;
    uint64_t stop_, written_stop_, flight_stop_;   // stop_: stops seen (still(5 s) turned true)
    uint64_t retry_from_ns_;                       // the last result's time (retry_wait_: not a success)
    navigation::WheelScaleState flight_state_;
    const char* cancel_why_;                       // cancel(): the first reason for the request in flight
};
template<class J> void WheelScaleKeeper::row(J& j,const char* fmt,...) {
    char line[WHEEL_SCALE_ROW_MAX];
    static const char head[]="{\"kind\":\"wheel_scale\"";
    memcpy(line,head,sizeof head);
    va_list ap;
    va_start(ap,fmt);
    const int n=vsnprintf(line+sizeof head-1,sizeof line-(sizeof head-1),fmt,ap);
    va_end(ap);
    if(n<=0 || sizeof head-1+size_t(n)>=sizeof line) { ++dropped_;return; }
    j.line(line);
}
}}
#endif
