#ifndef MX5_RUNTIME_PROC_MEM_H
#define MX5_RUNTIME_PROC_MEM_H
// The host process's memory for the health row (survey 2026-11-25, "rows
// still missing": jciAAPA's RSS grew 9.0 -> 12.9 MB on the 2026-11-24 drive).
// /proc/self/statm ("size resident shared text lib data dt", pages): resident
// set and data (heap, anonymous mappings and stacks) of jciAAPA, in which AA
// DR runs; not AA DR alone. No allocation, no malloc lock (mallinfo would
// take every arena's lock): one open/read/close of a 40-byte file per health
// row that carries it (every 60 s).
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

namespace mx5 { namespace runtime {

struct ProcMem { unsigned long rss_kb, data_kb; };

inline bool proc_statm_kb(const char* path, ProcMem* out) {
    char buf[128];
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n;
    do n = read(fd, buf, sizeof buf - 1); while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0) return false;
    buf[n] = 0;
    unsigned long v[6];
    const char* p = buf;
    for (unsigned i = 0; i < 6; ++i) {
        while (*p == ' ') ++p;
        if (*p < '0' || *p > '9') return false;
        char* end = 0;
        v[i] = strtoul(p, &end, 10);
        if (end == p) return false;
        p = end;
    }
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return false;
    out->rss_kb = v[1] * (unsigned long)(page / 1024);
    out->data_kb = v[5] * (unsigned long)(page / 1024);
    return true;
}

// The health row's field, compact for the log budget: ,"mem":[rss_kb,data_kb]
// or ,"mem":null.
inline void proc_mem_json(bool ok, const ProcMem& m, char* out, size_t cap) {
    if (ok) snprintf(out, cap, ",\"mem\":[%lu,%lu]", m.rss_kb, m.data_kb);
    else snprintf(out, cap, ",\"mem\":null");
}
// Every 60 s of health rows (the persistent profile keeps one every 10 s):
// about 20 bytes a minute, 0.3 B/s of the journal.
static const unsigned long long PROC_MEM_PERIOD_NS = 60000000000ULL;
inline bool proc_mem_due(unsigned long long now, unsigned long long* last) {
    if (*last && now >= *last && now - *last < PROC_MEM_PERIOD_NS) return false;
    *last = now ? now : 1;
    return true;
}

} }
#endif
