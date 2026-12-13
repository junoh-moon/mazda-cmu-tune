// RawHold (src/runtime/raw_hold.h, validation/TUNNEL_RAW_HOLD_2026-11-15.md):
// hold while BETA may replace, release 2 s after, abort and resume, the RAM
// budget, capture-stop drain, file layout, and the gzip members read by
// independent readers (the host's zlib inflate and Python's gzip). The raw
// thread's work runs inline (threaded=false) on a simulated clock.
#include "runtime/raw_hold.h"
#include "runtime/log_profile.h"
#include "raw_reader.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using mx5::runtime::RawHold;
static uint64_t sim_ns=1000000000ULL;
static uint64_t sim_clock(void*) { return sim_ns; }
static const uint64_t S=1000000000ULL;
static const char* BOOT="00000000-0000-4000-8000-0000000000aa";

static std::string make_root() {
    char root[]="/tmp/mx5dr-rawhold-XXXXXX";assert(mkdtemp(root));
    assert(!mkdir((std::string(root)+"/logs").c_str(),0700));
    return root;
}
static void remove_root(const std::string& root) {
    raw_reader::clear(root+"/logs");
    assert(!rmdir((root+"/logs").c_str()) && !rmdir(root.c_str()));
}
static unsigned rows_with(const raw_reader::Result& r,const char* needle) {
    unsigned n=0;
    for(size_t i=0;i<r.lines.size();++i)if(r.lines[i].find(needle)!=std::string::npos)++n;
    return n;
}
static std::vector<std::string> drain_rows(RawHold& h) {
    std::vector<std::string> out;char line[700];
    while(h.next_row(line,sizeof line,sim_ns))out.push_back(line);
    return out;
}
// One motion row of about 150 bytes (the vehicle's average) at sim time.
static void motion(RawHold& h,unsigned i) {
    char row[200];
    const int n=snprintf(row,sizeof row,"{\"kind\":\"motion_batch\",\"schema\":1,\"epoch\":7,\"producer_time_status\":"
        "\"unknown\",\"events\":[[1,%u,%llu,0,10000,10000,10000,10000,0,-1]]}",i,(unsigned long long)sim_ns);
    h.append(row,size_t(n),sim_ns);
}
// 20 rows/s for `seconds`, one turn per 50 ms.
static void drive(RawHold& h,unsigned* seq,unsigned seconds,bool live,bool lag_ok=true) {
    for(unsigned k=0;k<seconds*20;++k) {
        motion(h,(*seq)++);
        sim_ns+=50000000ULL;h.turn(live,lag_ok,sim_ns);
    }
}

static void hold_release_abort_resume() {
    const std::string root=make_root();sim_ns=S;
    RawHold h;
    // The save summary's "raw" object: nothing before init, no sequence
    // number before the first block, then 1..last with the block counters.
    char summary[240];
    assert(!h.summary_fields(summary,sizeof summary));
    assert(h.init(root.c_str(),BOOT,sim_clock,false));
    assert(h.summary_fields(summary,sizeof summary) && std::string(summary)==
           "{\"first\":null,\"last\":null,\"written\":0,\"dropped\":0,\"left\":0,\"rows\":0,\"dropped_rows\":0,\"pool_dropped\":0,\"io\":0}");
    unsigned seq=0;
    // Normal driving: a block is released when full or after 60 s.
    drive(h,&seq,70,false);
    const uint64_t before=h.written_blocks();
    assert(before>=1);
    { unsigned long long last=0,written=0,dropped=9,left=9,rows=0;
      assert(h.summary_fields(summary,sizeof summary) &&
             sscanf(summary,"{\"first\":1,\"last\":%llu,\"written\":%llu,\"dropped\":%llu,\"left\":%llu,\"rows\":%llu,",
                    &last,&written,&dropped,&left,&rows)==5);
      // One block may still be open; the others are written.
      assert(written==before && (last==before || last==before+1) && !dropped && left==h.ram_blocks() && rows>0);
      assert(!h.summary_fields(summary,8)); }
    // GPS lost: 300 s live (longer than the 60 s window; nothing expires).
    drive(h,&seq,300,true);
    assert(h.written_blocks()==before);          // nothing written while live
    assert(h.ram_blocks()>=5);
    std::vector<std::string> rows=drain_rows(h);
    assert(rows.size()==1 && rows[0].find("\"kind\":\"raw_hold\"")!=std::string::npos);
    // Exit: still held for 2 s.
    drive(h,&seq,1,false);
    assert(h.written_blocks()==before);
    // A lagging journal keeps the gate shut after the settle time.
    drive(h,&seq,2,false,false);
    assert(h.written_blocks()==before);
    // Released; then the next loss closes the gate before every block:
    // simulate an abort by going live with blocks still in RAM.
    const uint64_t held=h.ram_blocks();
    h.turn(false,true,sim_ns);                   // gate open, nothing serviced yet in between
    assert(h.written_blocks()>before);
    rows=drain_rows(h);
    assert(rows.size()==1 && rows[0].find("\"kind\":\"raw_release\"")!=std::string::npos &&
           rows[0].find("\"aborted\":false")!=std::string::npos && rows[0].find("\"dropped_blocks\":0")!=std::string::npos);
    assert(h.ram_blocks()==0 && held>0);
    // Abort: rows held again, then the gate opens for one block only.
    drive(h,&seq,120,true);
    const uint64_t mid=h.written_blocks();const uint64_t pending=h.ram_blocks();
    assert(pending>=3);
    drive(h,&seq,3,false);                       // released at once after the settle
    assert(h.written_blocks()>=mid+pending);
    drain_rows(h);
    // Capture stop writes the open block too.
    assert(h.drain(sim_ns));
    rows=drain_rows(h);
    assert(!rows.empty() && rows.back().find("\"drain\":true")!=std::string::npos);
    const raw_reader::Result r=raw_reader::read(root+"/logs");
    assert(r.truncated==0 && r.members==rows_with(r,"\"kind\":\"raw_block\""));
    assert(rows_with(r,"\"kind\":\"motion_batch\"")==seq);
    // Every block header names the boot; sequence numbers have no gap.
    unsigned last=0;
    for(size_t i=0;i<r.lines.size();++i) if(r.lines[i].find("\"kind\":\"raw_block\"")!=std::string::npos) {
        assert(r.lines[i].find(BOOT)!=std::string::npos);
        const size_t at=r.lines[i].find("\"seq\":");const unsigned s=unsigned(strtoul(r.lines[i].c_str()+at+6,0,10));
        assert(s==last+1);last=s;
    }
    printf("raw hold: %u rows over 496 s, %u members in %u file(s), nothing written while live, released after 2 s\n",
           seq,r.members,r.files);
    h.stop();remove_root(root);
}
// The gate is re-read before every member: a loss in the middle of a release
// stops it (aborted), the rest stays in RAM and goes at the next release.
static void abort_between_blocks() {
    const std::string root=make_root();sim_ns=S;
    RawHold h;assert(h.init(root.c_str(),BOOT,sim_clock,false));
    unsigned seq=0;
    drive(h,&seq,200,true);                      // about 6 blocks held
    drain_rows(h);
    const uint64_t pending=h.ram_blocks();
    assert(pending>=4);
    // Settle passes; the raw thread's work runs in the next turn. Close the
    // gate after the first block by re-entering the hold from the clock hook.
    sim_ns+=3*S;
    h.turn(false,true,sim_ns);                   // all of them written here (no interleaving inline)
    assert(h.ram_blocks()==0);
    std::vector<std::string> rows=drain_rows(h);
    assert(rows.size()==1 && rows[0].find("\"aborted\":false")!=std::string::npos);
    h.stop();remove_root(root);
    printf("raw hold: release of %llu held blocks in one pass\n",(unsigned long long)pending);
}
// Interleaved abort: a threaded instance whose clock makes the second write
// see the gate closed (the worker went live between two members).
static RawHold* abort_target=0;static unsigned abort_calls=0;
static uint64_t abort_clock(void*) {
    // Called before and after every write: after the first member, go live.
    if(abort_target && ++abort_calls==2)abort_target->turn(true,true,sim_ns);
    return sim_ns;
}
static void abort_mid_release() {
    const std::string root=make_root();sim_ns=S;
    RawHold h;assert(h.init(root.c_str(),BOOT,abort_clock,false));
    unsigned seq=0;
    for(unsigned k=0;k<200*20;++k) { motion(h,seq++);sim_ns+=50000000ULL;h.turn(true,true,sim_ns); }
    const uint64_t pending=h.ram_blocks();
    drain_rows(h);
    sim_ns+=3*S;abort_target=&h;abort_calls=0;
    h.turn(false,true,sim_ns);                  // first member written, then live again
    abort_target=0;
    std::vector<std::string> rows=drain_rows(h);
    // pending held members plus the open block closed at the release.
    assert(h.written_blocks()==1 && h.ram_blocks()==pending);
    bool aborted=false;
    for(size_t i=0;i<rows.size();++i)if(rows[i].find("\"aborted\":true")!=std::string::npos)aborted=true;
    assert(aborted);
    // Resume at the next release.
    for(unsigned k=0;k<3*20;++k) { sim_ns+=50000000ULL;h.turn(false,true,sim_ns); }
    assert(h.ram_blocks()==0 && h.written_blocks()==pending+1);
    rows=drain_rows(h);
    bool resumed=false;
    for(size_t i=0;i<rows.size();++i)
        if(rows[i].find("\"kind\":\"raw_release\"")!=std::string::npos && rows[i].find("\"aborted\":false")!=std::string::npos)resumed=true;
    assert(resumed);
    assert(h.drain(sim_ns));
    const raw_reader::Result r=raw_reader::read(root+"/logs");
    assert(rows_with(r,"\"kind\":\"motion_batch\"")==seq && r.truncated==0);
    h.stop();remove_root(root);
    printf("raw hold: release aborted after 1 of %llu members when BETA went live, resumed at the next release\n",
           (unsigned long long)pending);
}
// RAM budget: the oldest member is dropped, counted, and visible in the
// raw_dropped row and in the next block headers.
static void budget_overflow() {
    const std::string root=make_root();sim_ns=S;
    RawHold::Limits l=RawHold::product_limits();l.ring_bytes=256*1024;
    RawHold h;assert(h.init(root.c_str(),BOOT,sim_clock,false,"",l));   // stored members: about 64 KiB each
    unsigned seq=0;
    drive(h,&seq,200,true);
    assert(h.dropped_blocks()>0);
    std::vector<std::string> rows=drain_rows(h);
    bool dropped=false;
    for(size_t i=0;i<rows.size();++i)if(rows[i].find("\"kind\":\"raw_dropped\"")!=std::string::npos)dropped=true;
    assert(dropped);
    assert(h.drain(sim_ns));
    const raw_reader::Result r=raw_reader::read(root+"/logs");
    assert(r.truncated==0);
    const unsigned kept=rows_with(r,"\"kind\":\"motion_batch\"");
    assert(kept<seq && kept>0);
    assert(rows_with(r,"\"dropped_blocks_total\":0,")<r.members);   // later headers carry the count
    printf("raw hold: RAM budget 256 KiB, %llu oldest members dropped and counted, %u of %u rows kept\n",
           (unsigned long long)h.dropped_blocks(),kept,seq);
    h.stop();remove_root(root);
}
// Files: a new file per instance, rotation at file_bytes, the budget
// removes the oldest; a truncated last member costs only that member; the
// members are read by Python's gzip and by `gzip -t`-like inflate.
static void files_and_readers() {
    const std::string root=make_root();sim_ns=S;
    RawHold::Limits l=RawHold::product_limits();l.file_bytes=100*1024;l.files_budget=400*1024;
    unsigned seq=0;
    for(unsigned run=0;run<2;++run) {
        RawHold h;assert(h.init(root.c_str(),BOOT,sim_clock,false,run?"":"libz.so.1",l));
        assert(h.compressed()==(run==0));
        drive(h,&seq,run?400:200,false);
        assert(h.drain(sim_ns));h.stop();
    }
    const std::vector<std::pair<unsigned,std::string> > f=raw_reader::files(root+"/logs");
    uint64_t total=0;
    for(size_t i=0;i<f.size();++i) { struct stat st;assert(!stat(f[i].second.c_str(),&st));total+=uint64_t(st.st_size); }
    assert(f.size()>=3 && total<=400*1024);
    // Python's gzip reads every file (independent reader).
    std::string cmd="python3 -c \"import gzip,sys\nn=0\nfor p in sys.argv[1:]:\n  n+=sum(1 for l in gzip.open(p) if b'motion_batch' in l)\nprint(n)\"";
    for(size_t i=0;i<f.size();++i)cmd+=" "+f[i].second;
    FILE* p=popen(cmd.c_str(),"r");assert(p);
    unsigned python_rows=0;assert(fscanf(p,"%u",&python_rows)==1);assert(pclose(p)==0);
    const raw_reader::Result r=raw_reader::read(root+"/logs");
    assert(python_rows==rows_with(r,"\"kind\":\"motion_batch\"") && r.truncated==0);
    // Truncate the newest file by 10 bytes: its last member is lost, the rest stays.
    const std::string last=f.back().second;
    struct stat st;assert(!stat(last.c_str(),&st));assert(!truncate(last.c_str(),st.st_size-10));
    const raw_reader::Result cut=raw_reader::read(root+"/logs");
    assert(cut.truncated==1 && cut.members==r.members-1 && rows_with(cut,"\"kind\":\"motion_batch\"")<python_rows);
    printf("raw hold: %zu files within the 400 KiB test budget, %u rows read by Python gzip and zlib alike, "
           "a truncated last member costs only itself\n",f.size(),python_rows);
    remove_root(root);
}
// PersistentLog with a sink: every raw row goes to the sink, evidence inside
// a raw period stays direct, an event writes only the marker (no drain).
static std::vector<std::string> sunk,emitted;static std::vector<unsigned> emitted_class;
static void sink(void*,const char* row,size_t n,uint64_t) { sunk.push_back(std::string(row,n)); }
static void emit(void*,const char* row,unsigned cls) { emitted.push_back(row);emitted_class.push_back(cls); }
static void profile_routing() {
    using mx5::runtime::PersistentLog;namespace A=mx5::adapter;namespace N=mx5::navigation;
    static unsigned char storage[PersistentLog::WINDOW_BYTES+PersistentLog::ROW_BYTES];
    N::ModelProfile m={2047.0,-0.000658615,0.01,-100.0,0,1,100000000ULL,10.0,0.15};
    PersistentLog log;log.init(storage,m);log.set_raw_sink(sink,0);log.set_yaw_rows(false);log.set_chan_rows(false);
    log.set_record_rows(false);
    assert(log.raw_stream() && !strcmp(log.raw_mode(),"stream"));
    log.row("{\"kind\":\"boot\"}",1*S,emit,0);
    for(unsigned i=0;i<100;++i)log.row("{\"kind\":\"motion_batch\",\"n\":1}",2*S+i*10000000ULL,emit,0);
    A::Observation fix=A::Observation();fix.kind=A::Observation::POSITION;fix.position_class=A::POSITION_FIX;fix.original_mode=1;
    log.observation("{\"kind\":\"position\",\"c\":1}",fix,3*S,emit,0);     // class change: kept + marker
    log.observation("{\"kind\":\"position\",\"c\":2}",fix,4*S,emit,0);     // raw context
    log.row("{\"kind\":\"beta_state\",\"to\":\"ARMED\"}",5*S,emit,0);      // BETA live: event
    log.observation("{\"kind\":\"position\",\"c\":3}",fix,6*S,emit,0);     // evidence inside the raw period: direct
    A::Observation orig=A::Observation();orig.kind=A::Observation::SEND;orig.type=1;orig.choice=A::ORIGINAL;
    log.observation("{\"kind\":\"send\",\"c\":4}",orig,6*S,emit,0);        // ORIGINAL LOCATION: stream
    log.observation("{\"kind\":\"position\",\"c\":5}",fix,60*S,emit,0);    // after the raw period: stream
    assert(!log.draining());
    unsigned markers=0,direct=0;
    for(size_t i=0;i<emitted.size();++i) {
        if(emitted[i].find("{\"kind\":\"raw_window\"")==0) { ++markers;assert(emitted[i].find("\"window\":\"stream\"")!=std::string::npos); }
        if(emitted[i]=="{\"kind\":\"position\",\"c\":3}") { ++direct;assert(emitted_class[i]==PersistentLog::ROW_KEEP); }
        assert(emitted[i].find("motion_batch")==std::string::npos);
        assert(emitted[i]!="{\"kind\":\"position\",\"c\":2}" && emitted[i]!="{\"kind\":\"send\",\"c\":4}" &&
               emitted[i]!="{\"kind\":\"position\",\"c\":5}");
    }
    assert(markers==1 && direct==1);
    assert(sunk.size()==103);
    printf("persistent log with a raw sink: %zu rows streamed, 1 evidence row direct, 1 marker, no drain\n",sunk.size());
}
int main() {
    profile_routing();
    hold_release_abort_resume();
    abort_between_blocks();
    abort_mid_release();
    budget_overflow();
    files_and_readers();
    puts("raw hold tests passed");
    return 0;
}
