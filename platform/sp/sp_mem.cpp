// SPDX-License-Identifier: GPL-3.0-or-later
// GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
// GALAXY_MEMLOG=<seconds>: what the game's memory goes to, in the log every
// so many seconds.  The long test of 2026-12-17 ran out of memory after eight
// levels.
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <thread>

#include "port/heap_routing.h"
#include "port/port.h"

std::atomic<unsigned> gTexKept{0}, gTexKeptKB{0}, gTexDropped{0};  // gx_recorder.cpp
std::atomic<unsigned> gProgramsKept{0};                             // gl_renderer.cpp

// Resident memory in MB, without reading the whole map.
extern "C" int port_mem_resident_mb(void) {
    long size = 0, resident = 0;
    if (FILE* f = fopen("/proc/self/statm", "r")) {
        if (fscanf(f, "%ld %ld", &size, &resident) != 2) resident = 0;
        fclose(f);
    }
    return (int)(resident * (sysconf(_SC_PAGESIZE) / 1024) / 1024);
}

static void report() {
    enum { HEAP, ANON, GPU, ARENAS, FILES, KINDS };
    static const char* const kNames[KINDS] = {"heap", "other private", "GPU maps", "the Wii's memory", "files"};
    long kb[KINDS] = {}, swapKB = 0;
    int maps[KINDS] = {}, kind = ANON;
    FILE* f = fopen("/proc/self/smaps", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        unsigned long from, to, inode;
        char perms[8], path[256] = "";
        long v;
        if (sscanf(line, "%lx-%lx %7s %*s %*s %lu %255[^\n]", &from, &to, perms, &inode, path) >= 4) {
            kind = strstr(path, "[heap]") ? HEAP : strstr(path, "mali") && strstr(path, "/dev/") ? GPU : strstr(path, "wii-mem") ? ARENAS : inode ? FILES : ANON;
            maps[kind]++;
        } else if (sscanf(line, "Rss: %ld", &v) == 1) {
            kb[kind] += v;
        } else if (sscanf(line, "Swap: %ld", &v) == 1) {
            swapKB += v;
        }
    }
    fclose(f);
    long avail = 0;
    if ((f = fopen("/proc/meminfo", "r"))) {
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "MemAvailable: %ld", &avail) == 1) break;
        }
        fclose(f);
    }
    char text[400];
    int n = 0;
    for (int k = 0; k < KINDS; k++) n += snprintf(text + n, sizeof(text) - (size_t)n, ", %s %ld MB (%d)", kNames[k], kb[k] / 1024, maps[k]);
    const struct mallinfo mi = mallinfo();
    port_log("memory: %d MB resident%s; swapped %ld MB, %ld MB free for use; malloc's main arena: %u MB used, %u MB free in it, %u MB in maps; %u textures kept, "
             "%u MB, %u dropped so far; %u shader programs",
             port_mem_resident_mb(), text, swapKB / 1024, avail / 1024, (unsigned)mi.uordblks >> 20, (unsigned)mi.fordblks >> 20, (unsigned)mi.hblkhd >> 20,
             gTexKept.load(), gTexKeptKB.load() / 1024, gTexDropped.load(), gProgramsKept.load());
}

extern "C" int64_t port_scene_idle_ns(void);

// Memory freed by the last level goes back to the system once per loading
// screen, where the moment it takes is not seen (70 MB lay idle at the end of
// the 12 level test).  GALAXY_MEMTRIM=0: never.
static void startTrim() {
    if (getenv("GALAXY_MEMTRIM") && atoi(getenv("GALAXY_MEMTRIM")) == 0) return;
    std::thread([] {
        PortHostAllocScope host;
        pthread_setname_np(pthread_self(), "mem-trim");
        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 15);
        bool done = false;
        for (;;) {
            usleep(250000);
            const bool loading = port_scene_idle_ns() > 500000000ll;
            if (loading && !done) {
                const int before = port_mem_resident_mb();
                struct timespec a, b;
                clock_gettime(CLOCK_MONOTONIC, &a);
                malloc_trim(0);
                clock_gettime(CLOCK_MONOTONIC, &b);
                port_log("memory: %d MB given back while loading, in %.0f ms", before - port_mem_resident_mb(),
                         (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6);
            }
            done = loading;
        }
    }).detach();
}

void startMemLog() {
    startTrim();
    const int every = getenv("GALAXY_MEMLOG") ? atoi(getenv("GALAXY_MEMLOG")) : 0;
    if (every < 1) return;
    std::thread([every] {
        PortHostAllocScope host;
        pthread_setname_np(pthread_self(), "mem-log");
        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 15);
        for (;;) {
            report();
            sleep((unsigned)every);
        }
    }).detach();
}
