// The process memory of the health row (survey 2026-11-25, "rows still
// missing": jciAAPA's RSS grew 9.0 -> 12.9 MB over the 2026-11-24 drive and no
// row said whether it was AA DR's). proc_statm_kb reads /proc/self/statm (the
// host process: AA DR runs inside jciAAPA, so this is the process, not AA DR
// alone) without allocating; a health row journals it every 60 s.
#include "runtime/proc_mem.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

namespace R = mx5::runtime;

static void put(const char* path, const char* text) {
    FILE* f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

int main() {
    char path[] = "/tmp/mx5dr-statm-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    const unsigned long page_kb = (unsigned long)sysconf(_SC_PAGESIZE) / 1024;
    R::ProcMem m;
    // statm: size resident shared text lib data dt (pages).
    put(path, "8000 3225 900 50 0 2500 0\n");
    assert(R::proc_statm_kb(path, &m) && m.rss_kb == 3225 * page_kb && m.data_kb == 2500 * page_kb);
    char json[64];
    R::proc_mem_json(true, m, json, sizeof json);
    char want[64];
    snprintf(want, sizeof want, ",\"mem\":[%lu,%lu]", 3225 * page_kb, 2500 * page_kb);
    assert(!strcmp(json, want));
    R::proc_mem_json(false, m, json, sizeof json);
    assert(!strcmp(json, ",\"mem\":null"));
    // Short, garbled or missing files fail, never a partial value.
    const char* bad[] = {"", "8000 3225 900\n", "8000 x 900 50 0 2500 0\n", "8000 3225 900 50 0 -1 0\n"};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i) { put(path, bad[i]); assert(!R::proc_statm_kb(path, &m)); }
    unlink(path);
    assert(!R::proc_statm_kb(path, &m));
    // At most every 60 s (the first row always): health rows come every 10 s.
    unsigned long long last = 0;
    assert(R::proc_mem_due(5000000000ULL, &last) && !R::proc_mem_due(15000000000ULL, &last) &&
           !R::proc_mem_due(64999999999ULL, &last) && R::proc_mem_due(65000000000ULL, &last) &&
           !R::proc_mem_due(70000000000ULL, &last));
    // The real file of this process.
    assert(R::proc_statm_kb("/proc/self/statm", &m) && m.rss_kb > 0 && m.data_kb > 0);
    puts("proc mem tests passed");
    return 0;
}
