// Test reader for the RAW stream files (src/runtime/raw_hold.h): every
// logs/raw.<N>.jsonl.gz in index order, member by member, through the host's
// zlib (loaded with dlopen, as the product does). A member that does not end
// (a truncated file) contributes nothing; complete members before it count.
#ifndef MX5_TESTS_RAW_READER_H
#define MX5_TESTS_RAW_READER_H
#include "runtime/zlib_dyn.h"
#include <algorithm>
#include <cassert>
#include <dirent.h>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace raw_reader {
struct Result { std::vector<std::string> lines;unsigned members,truncated,files; };
// Decodes one file's bytes; appends complete members' lines.
inline void decode(const std::string& bytes,Result* r) {
    static mx5::zlibdyn::Api z;static bool loaded=false;
    if(!loaded) { assert(mx5::zlibdyn::load(z));loaded=true; }
    size_t at=0;
    while(at<bytes.size()) {
        z_stream s;memset(&s,0,sizeof s);
        assert(z.inflate_init2(&s,15+16,ZLIB_VERSION,int(sizeof s))==Z_OK);
        s.next_in=reinterpret_cast<Bytef*>(const_cast<char*>(bytes.data()+at));s.avail_in=uInt(bytes.size()-at);
        std::string text;char out[65536];int rc;
        do {
            s.next_out=reinterpret_cast<Bytef*>(out);s.avail_out=sizeof out;
            rc=z.inflate_step(&s,Z_NO_FLUSH);
            text.append(out,sizeof out-s.avail_out);
        } while(rc==Z_OK && s.avail_in);
        if(rc==Z_OK && !s.avail_in) {   // input ended inside a member
            s.next_out=reinterpret_cast<Bytef*>(out);s.avail_out=sizeof out;
            rc=z.inflate_step(&s,Z_NO_FLUSH);
        }
        const size_t used=bytes.size()-at-s.avail_in;
        z.inflate_end(&s);
        if(rc!=Z_STREAM_END) { ++r->truncated;return; }
        ++r->members;at+=used;
        size_t p=0;
        while(p<text.size()) {
            const size_t e=text.find('\n',p);
            if(e==std::string::npos) { r->lines.push_back(text.substr(p));break; }
            r->lines.push_back(text.substr(p,e-p));p=e+1;
        }
    }
}
inline std::vector<std::pair<unsigned,std::string> > files(const std::string& logs) {
    std::vector<std::pair<unsigned,std::string> > out;
    DIR* d=opendir(logs.c_str());
    if(!d)return out;
    while(struct dirent* e=readdir(d)) {
        const std::string n=e->d_name;
        if(n.compare(0,4,"raw.") || n.size()<14 || n.compare(n.size()-9,9,".jsonl.gz"))continue;
        out.push_back(std::make_pair(unsigned(strtoul(n.c_str()+4,0,10)),logs+"/"+n));
    }
    closedir(d);
    std::sort(out.begin(),out.end());
    return out;
}
inline Result read(const std::string& logs) {
    Result r=Result();
    const std::vector<std::pair<unsigned,std::string> > f=files(logs);
    for(size_t i=0;i<f.size();++i) {
        std::ifstream in(f[i].second.c_str(),std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)),std::istreambuf_iterator<char>());
        decode(bytes,&r);++r.files;
    }
    return r;
}
inline void clear(const std::string& logs) {
    const std::vector<std::pair<unsigned,std::string> > f=files(logs);
    for(size_t i=0;i<f.size();++i)unlink(f[i].second.c_str());
}
}
#endif
