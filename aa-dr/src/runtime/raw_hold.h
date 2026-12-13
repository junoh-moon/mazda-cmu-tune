#ifndef MX5_RUNTIME_RAW_HOLD_H
#define MX5_RUNTIME_RAW_HOLD_H
// RAW rows of the persistent profile as a compressed stream that is held in
// RAM while BETA may replace (validation/TUNNEL_RAW_HOLD_2026-11-15.md).
//
// Why: the RAW window of log_profile.h was drained at the GPS loss itself
// (paced, about 170-410 KB of text), and 17 of the 18 journal-lag episodes
// that began inside a tunnel began during that drain (2026-11-14 study,
// private/research/aa-dr-1010-logging-20261114/NOTES.md); 24 % of the engaged
// seconds had no raw rows at all. Now every raw row (motion batches, ORIGINAL
// LOCATION sends, raw-context POSITION rows that are not written as evidence)
// goes here instead:
//  * the journal worker appends the row's text to the open 64 KiB text block
//    (memcpy only; a short mutex is taken only to hand a block over);
//  * a full block, or the open block when a hold ends or after OPEN_MAX_NS,
//    is closed and compressed by the raw thread (nice +10, never the worker,
//    never the journal writer, no lock held while compressing or writing) into
//    one self-contained gzip member (zlib level 1 through the CMU's own
//    libz.so.1 already mapped by aap_service; a stored-deflate gzip member
//    without zlib) kept in an 8 MiB RAM ring; when the ring is full the oldest
//    member is dropped and counted (raw_dropped rows, the next block header);
//  * members are appended, oldest first and one write() each, to
//    logs/raw.<N>.jsonl.gz only while the release gate is open: BETA not live
//    for SETTLE_NS and the journal writer lag below RELEASE_LAG_NS. The gate
//    is re-read before every member: when BETA goes live again the rest
//    stays in RAM until the next release (raw_release "aborted":true). No
//    fsync on this path; capture stop (drain()) writes everything and fsyncs
//    once, before capture.done.
// Files: raw.<N>.jsonl.gz, N increasing (a new file per worker start and per
// FILE_BYTES); concatenated gzip members of the same JSON lines as the trace,
// each member starting with a raw_block header row (boot_id, block seq, drop
// totals), so zcat and Python gzip read them and a truncated last member costs
// only that member. The oldest files are removed beyond FILES_BUDGET.
// Evidence rows never come here; the journal is unchanged.
#include "runtime/zlib_dyn.h"
#include "runtime/storage.h"
#include "runtime/worker_thread.h"
#include <atomic>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <new>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace mx5 { namespace runtime {

class RawHold {
public:
    // 64 KiB of text per gzip member: 9.1-10.3x on the vehicle's engaged rows
    // in 64 KiB-1 MiB blocks, 7.5x on motion rows at level 1 (2026-11-14
    // measurement); about 9 s of rows at the full raw rate (7.4 KB/s).
    static const size_t BLOCK_TEXT=65536;
    // Text blocks: one open, the rest closed and waiting for the raw thread
    // (about 70 s of raw rows if the raw thread is blocked in a write).
    static const unsigned TEXT_BLOCKS=8;
    // Compressed RAM ring: about two hours of raw rows at the measured ratio.
    static const size_t RING_BYTES=8u*1024u*1024u;
    static const size_t OUT_BYTES=BLOCK_TEXT+4096;
    // Release 2 s after BETA stopped being live: the shortest gap between two
    // stored outages was 4.0 s (68 gaps, none under 2 s).
    static const uint64_t SETTLE_NS=2000000000ULL;
    // Outside holds a block is released when full or after 60 s.
    static const uint64_t OPEN_MAX_NS=60000000000ULL;
    // The G3 store's idle bound (G3_WRITER_IDLE_LAG_NS): above the writer's
    // own 250 ms age flush.
    static const uint64_t RELEASE_LAG_NS=300000000ULL;
    static const uint64_t FILE_BYTES=4ULL*1024*1024;
    // 64 MiB: ten hours at the full raw rate down to a 4.2x ratio
    // (validation/TUNNEL_RAW_HOLD_2026-11-15.md, retention).
    static const uint64_t FILES_BUDGET=64ULL*1024*1024;
    static const unsigned FILES_MAX=400;
    static const size_t HEADER_RESERVE=320;
    static const unsigned EVENTS=8;
    static const uint64_t DROP_ROW_NS=10000000000ULL;
    typedef uint64_t (*Clock)(void*);

    RawHold() {
        ready_=threaded_=thread_started_=false;clock_=0;limits_=product_limits();pool_=0;ring_=0;out_=0;files_=0;
        open_=-1;free_n_=0;closed_head_=closed_n_=0;hold_=false;last_live_=hold_start_ns_=seq_=0;
        stop_.store(false);drain_.store(false);drained_.store(false);zlib_=false;
        ring_head_=ring_used_=0;ring_count_=0;fd_=-1;file_index_=0;file_bytes_=0;index_known_=io_off_=false;
        io_error_=0;hold_done_seq_=0;dropped_since_event_=0;events_n_=0;gate_.store(false);hold_seq_.store(0);
        pending_hold_ns_.store(0);hold_start_rows_=0;hold_row_due_=false;
        rows_.store(0);pool_dropped_rows_.store(0);long_rows_.store(0);dropped_blocks_.store(0);dropped_rows_.store(0);
        written_blocks_.store(0);written_bytes_.store(0);written_raw_.store(0);write_max_ms_.store(0);
        ring_bytes_atomic_.store(0);ring_blocks_atomic_.store(0);file_atomic_.store(0);io_state_.store(0);
        last_drop_row_ns_=reported_dropped_blocks_=reported_pool_rows_=0;
        root_[0]=logs_[0]=0;strcpy(boot_id_,"unknown");
        memset(&z_,0,sizeof z_);memset(text_,0,sizeof text_);memset(events_,0,sizeof events_);memset(crc_,0,sizeof crc_);
        pthread_mutex_init(&mutex_,0);
    }
    ~RawHold() { stop();release_memory();pthread_mutex_destroy(&mutex_); }

    // root: the package directory (logs/ below it). threaded: start the raw
    // thread (product); false: the caller's turn() does the raw thread's work
    // inline (unit tests, the simulated-clock rate harness). false: no
    // stream (allocation, zlib-less stored members are still a stream).
    // Limits (tests shrink them; the product uses the defaults).
    struct Limits { size_t ring_bytes;uint64_t file_bytes,files_budget; };
    static Limits product_limits() { Limits l={RING_BYTES,FILE_BYTES,FILES_BUDGET};return l; }
    bool init(const char* root,const char* boot_id,Clock clock,bool threaded,const char* zlib_path="libz.so.1",
              Limits limits=product_limits()) {
        if(ready_ || !root || !clock)return false;
        if(snprintf(root_,sizeof root_,"%s",root)>=int(sizeof root_) ||
           snprintf(logs_,sizeof logs_,"%s/logs",root)>=int(sizeof logs_))return false;
        if(boot_id && strlen(boot_id)<sizeof boot_id_)strcpy(boot_id_,boot_id);
        clock_=clock;threaded_=threaded;limits_=limits;
        if(limits_.ring_bytes<OUT_BYTES+ENTRY || limits_.file_bytes<OUT_BYTES)return false;
        pool_=new(std::nothrow) char[TEXT_BLOCKS*BLOCK_TEXT];
        ring_=new(std::nothrow) unsigned char[limits_.ring_bytes];
        out_=new(std::nothrow) unsigned char[OUT_BYTES];
        files_=new(std::nothrow) FileEntry[FILES_MAX+1];
        if(!pool_ || !ring_ || !out_ || !files_) { release_memory();return false; }
        for(unsigned i=0;i<TEXT_BLOCKS;++i) { text_[i].data=pool_+i*BLOCK_TEXT;free_[free_n_++]=int(i); }
        zlib_=zlib_path && *zlib_path && zlibdyn::load(z_,zlib_path);
        crc_table();
        ready_=true;
        if(threaded) {
            if(!create_thread(&thread_,thread_main,this,256u<<10,false)) { ready_=false;release_memory();return false; }
            thread_started_=true;
        }
        return true;
    }
    bool active() const { return ready_; }
    bool compressed() const { return zlib_; }

    // ---- journal worker ----------------------------------------------------
    // PersistentLog raw-row sink (context: this object).
    static void sink(void* self,const char* row,size_t n,uint64_t now) { static_cast<RawHold*>(self)->append(row,n,now); }
    void append(const char* row,size_t n,uint64_t now) {
        if(!ready_ || drain_)return;
        if(n+1+HEADER_RESERVE>BLOCK_TEXT) { long_rows_.fetch_add(1,std::memory_order_relaxed);return; }
        if(open_>=0 && text_[open_].used+n+1>BLOCK_TEXT)close_open();
        if(open_<0 && !open_block(now)) { pool_dropped_rows_.fetch_add(1,std::memory_order_relaxed);return; }
        Text& t=text_[open_];
        memcpy(t.data+t.used,row,n);t.used+=n;t.data[t.used++]='\n';
        ++t.rows;t.last_ns=now;rows_.fetch_add(1,std::memory_order_relaxed);
    }
    // Every worker turn. live: BETA may replace (GPS_LOST, ENGAGED, NO_FIX,
    // SPEED_ENGAGED); lag_ok: the journal is current and its writer lag is
    // below RELEASE_LAG_NS.
    void turn(bool live,bool lag_ok,uint64_t now) {
        if(!ready_)return;
        if(live)last_live_=now?now:1;
        const bool held=live || (last_live_ && now>=last_live_ && now-last_live_<SETTLE_NS);
        if(held && !hold_) {
            hold_=true;hold_row_due_=true;hold_start_ns_=now;
            hold_start_rows_=open_>=0?text_[open_].rows:0;
            uint64_t none=0;pending_hold_ns_.compare_exchange_strong(none,now?now:1);
            hold_seq_.fetch_add(1,std::memory_order_acq_rel);
        }
        if(!held && hold_) { hold_=false;if(open_>=0)close_open(); }
        if(!held && open_>=0 && now>=text_[open_].first_ns && now-text_[open_].first_ns>=OPEN_MAX_NS)close_open();
        gate_.store(!held && lag_ok,std::memory_order_release);
        if(!threaded_)service(now);
    }
    bool held() const { return hold_; }
    // Capture stop: every row written (gate ignored) and the file fsynced.
    // The worker waits for the raw thread: timeout_ns bounds this loop, but
    // the caller's stop() then joins the raw thread after its current write
    // pass and fsync, so the real bound is that pass (one write per held
    // member; only megabytes held on a stalled flash would approach the 15 s
    // finish_capture.sh allows). true when the raw thread finished, also when
    // writing was already off (low space, a write error: the raw_release row
    // carries the error).
    bool drain(uint64_t now,uint64_t timeout_ns=10000000000ULL) {
        if(!ready_)return false;
        if(open_>=0)close_open();
        drain_.store(true,std::memory_order_release);
        if(!threaded_) { service(now);return drained_.load(std::memory_order_acquire); }
        const uint64_t begin=clock_(0);
        while(!drained_.load(std::memory_order_acquire)) {
            if(clock_(0)-begin>timeout_ns)return false;
            const struct timespec pause={0,1000000};nanosleep(&pause,0);
        }
        return true;
    }
    // Rows for the journal, one per call (false: none now): raw_hold at a hold
    // start, raw_release per hold release (or drain), raw_dropped when drop
    // counters advanced (at most one per DROP_ROW_NS).
    bool next_row(char* line,size_t cap,uint64_t now) {
        if(!ready_)return false;
        if(hold_row_due_) {
            hold_row_due_=false;
            const int n=snprintf(line,cap,"{\"kind\":\"raw_hold\",\"schema\":1,\"mono_ns\":%llu,\"event\":\"start\","
                "\"open_rows\":%u,\"ram_blocks\":%llu,\"ram_bytes\":%llu}",(unsigned long long)hold_start_ns_,
                hold_start_rows_,(unsigned long long)ring_blocks_atomic_.load(),(unsigned long long)ring_bytes_atomic_.load());
            return n>0 && size_t(n)<cap;
        }
        Release r;
        if(pop_event(&r)) {
            const uint64_t held_ms=r.hold_start_ns && r.at_ns>r.hold_start_ns?(r.at_ns-r.hold_start_ns)/1000000ULL:0;
            const int n=snprintf(line,cap,"{\"kind\":\"raw_release\",\"schema\":1,\"mono_ns\":%llu,\"held_ms\":%llu,"
                "\"blocks\":%llu,\"bytes_in\":%llu,\"bytes_out\":%llu,\"rows\":%llu,\"dropped_blocks\":%llu,"
                "\"write_max_ms\":%llu,\"aborted\":%s,\"drain\":%s,\"left_blocks\":%llu,\"file\":%u,\"error\":%d}",
                (unsigned long long)r.at_ns,(unsigned long long)held_ms,(unsigned long long)r.blocks,
                (unsigned long long)r.bytes_in,(unsigned long long)r.bytes_out,(unsigned long long)r.rows,
                (unsigned long long)r.dropped_blocks,(unsigned long long)r.write_max_ms,r.aborted?"true":"false",
                r.drain?"true":"false",(unsigned long long)r.left_blocks,r.file,r.error);
            return n>0 && size_t(n)<cap;
        }
        const uint64_t blocks=dropped_blocks_.load(),pool=pool_dropped_rows_.load();
        if((blocks!=reported_dropped_blocks_ || pool!=reported_pool_rows_) &&
           (!last_drop_row_ns_ || now<last_drop_row_ns_ || now-last_drop_row_ns_>=DROP_ROW_NS)) {
            last_drop_row_ns_=now?now:1;reported_dropped_blocks_=blocks;reported_pool_rows_=pool;
            const int n=snprintf(line,cap,"{\"kind\":\"raw_dropped\",\"schema\":1,\"mono_ns\":%llu,"
                "\"dropped_blocks_total\":%llu,\"dropped_rows_total\":%llu,\"pool_dropped_rows_total\":%llu,"
                "\"ram_budget\":%llu}",(unsigned long long)now,(unsigned long long)blocks,
                (unsigned long long)dropped_rows_.load(),(unsigned long long)pool,(unsigned long long)limits_.ring_bytes);
            return n>0 && size_t(n)<cap;
        }
        return false;
    }
    // log_digest fields (",\"raw_stream\":{...}"); the write maximum restarts
    // with each digest. Returns the length (0: does not fit).
    size_t digest_fields(char* out,size_t cap) {
        if(!ready_)return 0;
        const int n=snprintf(out,cap,",\"raw_stream\":{\"rows\":%llu,\"held\":%s,\"ram_blocks\":%llu,\"ram_bytes\":%llu,"
            "\"written_blocks\":%llu,\"written_bytes\":%llu,\"written_text\":%llu,\"dropped_blocks\":%llu,"
            "\"dropped_rows\":%llu,\"pool_dropped_rows\":%llu,\"long_rows\":%llu,\"write_max_ms\":%llu,"
            "\"zlib\":%s,\"file\":%u,\"io\":%d}",
            (unsigned long long)rows_.load(),hold_?"true":"false",(unsigned long long)ring_blocks_atomic_.load(),
            (unsigned long long)ring_bytes_atomic_.load(),(unsigned long long)written_blocks_.load(),
            (unsigned long long)written_bytes_.load(),(unsigned long long)written_raw_.load(),
            (unsigned long long)dropped_blocks_.load(),(unsigned long long)dropped_rows_.load(),
            (unsigned long long)pool_dropped_rows_.load(),(unsigned long long)long_rows_.load(),
            (unsigned long long)write_max_ms_.exchange(0),zlib_?"true":"false",file_atomic_.load(),io_state_.load());
        return n>0 && size_t(n)<cap?size_t(n):0;
    }
    static size_t digest_extra(void* self,char* out,size_t cap) { return static_cast<RawHold*>(self)->digest_fields(out,cap); }
    // save_summary "raw" object (worker, at the capture stop after drain()):
    // the block sequence numbers this worker used (1..last; null without a
    // block) and what became of the blocks. Counters only; no file is read.
    // Returns the length (0: no raw stream or it does not fit).
    size_t summary_fields(char* out,size_t cap) const {
        if(!ready_)return 0;
        char last[24]="null";
        if(seq_)snprintf(last,sizeof last,"%llu",(unsigned long long)seq_);
        const int n=snprintf(out,cap,"{\"first\":%s,\"last\":%s,\"written\":%llu,\"dropped\":%llu,\"left\":%llu,"
            "\"rows\":%llu,\"dropped_rows\":%llu,\"pool_dropped\":%llu,\"io\":%d}",seq_?"1":"null",last,
            (unsigned long long)written_blocks_.load(),(unsigned long long)dropped_blocks_.load(),
            (unsigned long long)ring_blocks_atomic_.load(),(unsigned long long)rows_.load(),
            (unsigned long long)dropped_rows_.load(),(unsigned long long)pool_dropped_rows_.load(),io_state_.load());
        return n>0 && size_t(n)<cap?size_t(n):0;
    }
    uint64_t dropped_blocks() const { return dropped_blocks_.load(); }
    uint64_t written_blocks() const { return written_blocks_.load(); }
    uint64_t ram_blocks() const { return ring_blocks_atomic_.load(); }
    // Stops the raw thread (rows still in RAM are not written: drain() first).
    void stop() {
        if(thread_started_) {
            stop_.store(true,std::memory_order_release);
            pthread_join(thread_,0);thread_started_=false;
        }
        if(fd_>=0) { close(fd_);fd_=-1; }
    }
    // tests: the raw thread's work, inline.
    void service(uint64_t now) {
        Text* t;
        while((t=take_closed())!=0) {
            const size_t n=compress(*t);
            if(n)push_ring(out_,n,*t);
            give_back(t);
        }
        if(ring_count_ && !io_off_ && (gate_.load(std::memory_order_acquire) || drain_))write_pass(now);
        if(drain_ && !drained_.load() && (io_off_ || (!ring_count_ && !closed_waiting()))) {
            if(fd_>=0)fsync(fd_);
            drained_.store(true,std::memory_order_release);
        }
    }

private:
    struct Text { char* data;size_t used;uint64_t first_ns,last_ns;uint32_t rows;uint64_t seq; };
    struct Release { uint64_t at_ns,hold_start_ns,blocks,bytes_in,bytes_out,rows,dropped_blocks,write_max_ms,left_blocks;
                     bool aborted,drain;unsigned file;int error; };
    struct FileEntry { unsigned index;uint64_t bytes; };
    static const size_t ENTRY=48;   // u32 len, u32 raw, u32 rows, u32 pad, u64 first, last, seq, pad

    static void* thread_main(void* self) {
        RawHold& h=*static_cast<RawHold*>(self);
#ifdef SYS_gettid
        setpriority(PRIO_PROCESS,id_t(syscall(SYS_gettid)),10);
#endif
        while(!h.stop_.load(std::memory_order_acquire)) {
            h.service(h.clock_(0));
            const struct timespec pause={0,50000000};nanosleep(&pause,0);
        }
        return 0;
    }
    void release_memory() {
        if(zlib_ && z_.handle) { dlclose(z_.handle);memset(&z_,0,sizeof z_); }
        zlib_=false;
        delete[] pool_;delete[] ring_;delete[] out_;delete[] files_;pool_=0;ring_=0;out_=0;files_=0;
    }
    bool open_block(uint64_t now) {
        int b=-1;
        pthread_mutex_lock(&mutex_);
        if(free_n_)b=free_[--free_n_];
        pthread_mutex_unlock(&mutex_);
        if(b<0)return false;
        Text& t=text_[b];
        t.used=0;t.rows=0;t.first_ns=t.last_ns=now;t.seq=++seq_;
        const int n=snprintf(t.data,HEADER_RESERVE,"{\"kind\":\"raw_block\",\"schema\":1,\"boot_id\":\"%s\",\"seq\":%llu,"
            "\"mono_ns\":%llu,\"dropped_blocks_total\":%llu,\"dropped_rows_total\":%llu,\"pool_dropped_rows_total\":%llu}\n",
            boot_id_,(unsigned long long)t.seq,(unsigned long long)now,(unsigned long long)dropped_blocks_.load(),
            (unsigned long long)dropped_rows_.load(),(unsigned long long)pool_dropped_rows_.load());
        t.used=n>0 && size_t(n)<HEADER_RESERVE?size_t(n):0;
        open_=b;
        return true;
    }
    void close_open() {
        if(open_<0)return;
        pthread_mutex_lock(&mutex_);
        closed_[(closed_head_+closed_n_)%TEXT_BLOCKS]=open_;++closed_n_;
        pthread_mutex_unlock(&mutex_);
        open_=-1;
    }
    Text* take_closed() {
        Text* t=0;
        pthread_mutex_lock(&mutex_);
        if(closed_n_) { t=&text_[closed_[closed_head_]];closed_head_=(closed_head_+1)%TEXT_BLOCKS;--closed_n_; }
        pthread_mutex_unlock(&mutex_);
        return t;
    }
    bool closed_waiting() {
        pthread_mutex_lock(&mutex_);const bool w=closed_n_!=0;pthread_mutex_unlock(&mutex_);
        return w;
    }
    void give_back(Text* t) {
        pthread_mutex_lock(&mutex_);free_[free_n_++]=int(t-text_);pthread_mutex_unlock(&mutex_);
    }
    // ---- gzip member -------------------------------------------------------
    uint32_t crc_[256];
    void crc_table() {
        for(uint32_t i=0;i<256;++i) {
            uint32_t c=i;
            for(unsigned k=0;k<8;++k)c=(c>>1)^(0xEDB88320u&(0u-(c&1u)));
            crc_[i]=c;
        }
    }
    uint32_t crc32(const unsigned char* p,size_t n) const {
        uint32_t c=0xFFFFFFFFu;
        for(size_t i=0;i<n;++i)c=crc_[(c^p[i])&0xFFu]^(c>>8);
        return c^0xFFFFFFFFu;
    }
    static void put32(unsigned char* p,uint32_t v) { for(unsigned i=0;i<4;++i)p[i]=uint8_t(v>>(8*i)); }
    // Deflate level 1, or a stored-deflate member when zlib is unavailable or
    // fails. Returns the member length (0: nothing).
    size_t compress(const Text& t) {
        if(!t.used)return 0;
        if(zlib_) {
            z_stream s;memset(&s,0,sizeof s);
            if(z_.deflate_init2(&s,1,Z_DEFLATED,15+16,8,Z_DEFAULT_STRATEGY,ZLIB_VERSION,int(sizeof s))==Z_OK) {
                s.next_in=reinterpret_cast<Bytef*>(t.data);s.avail_in=uInt(t.used);
                s.next_out=out_;s.avail_out=uInt(OUT_BYTES);
                const int rc=z_.deflate_step(&s,Z_FINISH);
                const size_t n=OUT_BYTES-s.avail_out;
                z_.deflate_end(&s);
                if(rc==Z_STREAM_END && n)return n;
            }
        }
        // gzip header, stored blocks of at most 65535 bytes, CRC32, ISIZE.
        static const unsigned char head[10]={0x1f,0x8b,8,0,0,0,0,0,0,0xff};
        size_t o=0;memcpy(out_,head,10);o=10;
        const unsigned char* p=reinterpret_cast<const unsigned char*>(t.data);
        size_t left=t.used;
        while(left) {
            const size_t k=left>65535?65535:left;left-=k;
            out_[o++]=left?0:1;
            out_[o++]=uint8_t(k);out_[o++]=uint8_t(k>>8);out_[o++]=uint8_t(~k);out_[o++]=uint8_t((~k)>>8);
            memcpy(out_+o,p,k);o+=k;p+=k;
        }
        put32(out_+o,crc32(reinterpret_cast<const unsigned char*>(t.data),t.used));o+=4;
        put32(out_+o,uint32_t(t.used));o+=4;
        return o;
    }
    // ---- compressed ring (raw thread only) ----------------------------------
    void ring_put(const void* p,size_t n) {
        const unsigned char* s=static_cast<const unsigned char*>(p);
        const size_t tail=(ring_head_+ring_used_)%limits_.ring_bytes,first=n<limits_.ring_bytes-tail?n:limits_.ring_bytes-tail;
        memcpy(ring_+tail,s,first);memcpy(ring_,s+first,n-first);ring_used_+=n;
    }
    void ring_get(size_t at,void* p,size_t n) const {
        unsigned char* d=static_cast<unsigned char*>(p);
        const size_t first=n<limits_.ring_bytes-at?n:limits_.ring_bytes-at;
        memcpy(d,ring_+at,first);memcpy(d+first,ring_,n-first);
    }
    struct Entry { uint32_t len,raw,rows,pad;uint64_t first,last,seq,pad2; };
    static_assert(sizeof(Entry)==ENTRY,"ring entry header size");
    Entry ring_head_entry() const { Entry e;ring_get(ring_head_,&e,sizeof e);return e; }
    void ring_pop() {
        const Entry e=ring_head_entry();
        ring_head_=(ring_head_+ENTRY+e.len)%limits_.ring_bytes;ring_used_-=ENTRY+e.len;--ring_count_;
        publish_ring();
    }
    void publish_ring() { ring_bytes_atomic_.store(ring_used_);ring_blocks_atomic_.store(ring_count_); }
    void push_ring(const unsigned char* data,size_t n,const Text& t) {
        const size_t total=ENTRY+n;
        if(total>limits_.ring_bytes)return;
        while(limits_.ring_bytes-ring_used_<total) {
            const Entry e=ring_head_entry();
            dropped_blocks_.fetch_add(1);dropped_rows_.fetch_add(e.rows);++dropped_since_event_;
            ring_pop();
        }
        Entry e;memset(&e,0,sizeof e);
        e.len=uint32_t(n);e.raw=uint32_t(t.used);e.rows=t.rows;e.first=t.first_ns;e.last=t.last_ns;e.seq=t.seq;
        ring_put(&e,sizeof e);ring_put(data,n);++ring_count_;
        publish_ring();
    }
    // ---- files (raw thread only) -------------------------------------------
    static bool raw_name(const char* name,unsigned* index) {
        static const char pre[]="raw.",suf[]=".jsonl.gz";
        const size_t n=strlen(name),p=sizeof pre-1,s=sizeof suf-1;
        if(n<=p+s || memcmp(name,pre,p) || strcmp(name+n-s,suf))return false;
        unsigned v=0;
        for(size_t i=p;i<n-s;++i) {
            if(name[i]<'0' || name[i]>'9' || v>100000000u)return false;
            v=v*10+unsigned(name[i]-'0');
        }
        *index=v;return true;
    }
    // Lists raw files (ascending index); returns the count.
    unsigned list_files() {
        unsigned n=0;
        DIR* d=opendir(logs_);
        if(!d)return 0;
        while(struct dirent* e=readdir(d)) {
            unsigned index;
            if(!raw_name(e->d_name,&index))continue;
            char path[600];snprintf(path,sizeof path,"%s/%s",logs_,e->d_name);
            struct stat st;
            if(lstat(path,&st) || !S_ISREG(st.st_mode))continue;
            if(n>FILES_MAX)break;
            unsigned k=n++;
            while(k && files_[k-1].index>index) { files_[k]=files_[k-1];--k; }
            files_[k].index=index;files_[k].bytes=uint64_t(st.st_size);
        }
        closedir(d);
        return n;
    }
    // Before a new file: drop the oldest files so the new one fits the budget.
    void enforce_budget(unsigned n) {
        uint64_t total=0;
        for(unsigned i=0;i<n;++i)total+=files_[i].bytes;
        unsigned i=0;
        while(i<n && (total+limits_.file_bytes>limits_.files_budget || n-i+1>FILES_MAX)) {
            char path[600];snprintf(path,sizeof path,"%s/raw.%u.jsonl.gz",logs_,files_[i].index);
            unlink(path);total-=files_[i].bytes;++i;
        }
    }
    bool open_file(size_t need) {
        const StorageSpace space=storage_space(root_,need);
        if(space.reason) { io_state_.store(-1);return false; }
        const unsigned n=list_files();
        if(!index_known_) {
            unsigned max=0;
            for(unsigned i=0;i<n;++i)if(files_[i].index>max)max=files_[i].index;
            file_index_=max;index_known_=true;
        }
        enforce_budget(n);
        for(unsigned attempt=0;attempt<16;++attempt) {
            ++file_index_;
            char path[600];snprintf(path,sizeof path,"%s/raw.%u.jsonl.gz",logs_,file_index_);
            fd_=open(path,O_WRONLY|O_CREAT|O_EXCL|O_APPEND|O_NOFOLLOW|O_CLOEXEC,0600);
            if(fd_>=0) { file_bytes_=0;file_atomic_.store(file_index_);return true; }
            if(errno!=EEXIST)break;
        }
        io_error_=errno;io_state_.store(errno?errno:EIO);
        return false;
    }
    bool write_member(const unsigned char* p,size_t n) {
        if(io_off_)return false;
        // The journal's free-space reserve (storage.h) before every member,
        // not only at a file open: an open file grows by up to file_bytes.
        if(storage_space(root_,n).reason) {
            io_state_.store(-1);io_error_=ENOSPC;io_off_=true;
            if(fd_>=0) { close(fd_);fd_=-1; }
            return false;
        }
        if(fd_>=0 && file_bytes_ && file_bytes_+n>limits_.file_bytes) { close(fd_);fd_=-1; }
        if(fd_<0 && !open_file(n)) { io_off_=true;return false; }
        size_t left=n;
        while(left) {
            const ssize_t w=write(fd_,p,left);
            if(w<0 && errno==EINTR)continue;
            if(w<=0) { io_error_=w<0?errno:EIO;io_state_.store(io_error_);io_off_=true;close(fd_);fd_=-1;return false; }
            p+=w;left-=size_t(w);
        }
        file_bytes_+=n;
        return true;
    }
    void write_pass(uint64_t now) {
        const uint32_t seq=hold_seq_.load(std::memory_order_acquire);
        const bool hold_release=seq!=hold_done_seq_ || drain_;
        Release r;memset(&r,0,sizeof r);
        r.hold_start_ns=pending_hold_ns_.load();r.drain=drain_;
        while(ring_count_) {
            if(!drain_ && !gate_.load(std::memory_order_acquire)) { r.aborted=r.blocks!=0;break; }
            const Entry e=ring_head_entry();
            ring_get((ring_head_+ENTRY)%limits_.ring_bytes,out_,e.len);
            const uint64_t t0=clock_(0);
            const bool ok=write_member(out_,e.len);
            const uint64_t t1=clock_(0);
            const uint64_t ms=t1>t0?(t1-t0)/1000000ULL:0;
            if(!ok) { r.error=io_error_?io_error_:EIO;break; }
            if(ms>r.write_max_ms)r.write_max_ms=ms;
            uint64_t prev=write_max_ms_.load();
            while(ms>prev && !write_max_ms_.compare_exchange_weak(prev,ms)) {}
            ++r.blocks;r.bytes_in+=e.raw;r.bytes_out+=e.len;r.rows+=e.rows;
            written_blocks_.fetch_add(1);written_bytes_.fetch_add(e.len);written_raw_.fetch_add(e.raw);
            ring_pop();
        }
        if(!hold_release || (!r.blocks && !r.aborted && !r.error))return;
        const bool complete=!ring_count_ && !closed_waiting() && !r.aborted && !r.error;
        r.at_ns=threaded_?clock_(0):now;
        r.dropped_blocks=dropped_since_event_;dropped_since_event_=0;
        r.left_blocks=ring_count_;r.file=file_index_;
        if(complete) { hold_done_seq_=seq;if(hold_seq_.load(std::memory_order_acquire)==seq)pending_hold_ns_.store(0); }
        push_event(r);
    }
    void push_event(const Release& r) {
        pthread_mutex_lock(&mutex_);
        if(events_n_<EVENTS)events_[events_n_++]=r;
        else { memmove(events_,events_+1,sizeof(Release)*(EVENTS-1));events_[EVENTS-1]=r; }
        pthread_mutex_unlock(&mutex_);
    }
    bool pop_event(Release* r) {
        bool got=false;
        pthread_mutex_lock(&mutex_);
        if(events_n_) { *r=events_[0];memmove(events_,events_+1,sizeof(Release)*(events_n_-1));--events_n_;got=true; }
        pthread_mutex_unlock(&mutex_);
        return got;
    }

    bool ready_,threaded_,thread_started_;
    Clock clock_;Limits limits_;
    char root_[512],logs_[520],boot_id_[37];
    char* pool_;unsigned char* ring_;unsigned char* out_;FileEntry* files_;
    Text text_[TEXT_BLOCKS];
    int open_,free_[TEXT_BLOCKS],free_n_,closed_[TEXT_BLOCKS];
    unsigned closed_head_,closed_n_;
    bool hold_;uint64_t last_live_,hold_start_ns_,seq_;
    std::atomic<uint32_t> stop_;
    std::atomic<uint32_t> drain_,drained_;
    zlibdyn::Api z_;bool zlib_;
    size_t ring_head_,ring_used_;uint64_t ring_count_;
    int fd_;unsigned file_index_;uint64_t file_bytes_;bool index_known_,io_off_;int io_error_;
    uint32_t hold_done_seq_;uint64_t dropped_since_event_;
    Release events_[EVENTS];unsigned events_n_;
    std::atomic<uint32_t> gate_,hold_seq_;std::atomic<uint64_t> pending_hold_ns_;
    unsigned hold_start_rows_;bool hold_row_due_;
    std::atomic<uint64_t> rows_,pool_dropped_rows_,long_rows_,dropped_blocks_,dropped_rows_,written_blocks_,
                          written_bytes_,written_raw_,write_max_ms_,ring_bytes_atomic_,ring_blocks_atomic_;
    std::atomic<unsigned> file_atomic_;std::atomic<int> io_state_;
    uint64_t last_drop_row_ns_,reported_dropped_blocks_,reported_pool_rows_;
    pthread_mutex_t mutex_;pthread_t thread_;
    RawHold(const RawHold&);
    RawHold& operator=(const RawHold&);
};

} }
#endif
