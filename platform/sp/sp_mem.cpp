// SPDX-License-Identifier: GPL-3.0-or-later
// GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
// GALAXY_MEMLOG=<seconds>: what the game's memory goes to, in the log every
// so many seconds.  The long test of 2026-12-17 ran out of memory after eight
// levels.
#include <dirent.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <string>
#include <thread>
#include <vector>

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

// GALAXY_HEATLOG=1: twice a second, each heat sensor, the clocks and how busy
// each thread was: what a load heats the SP with.
extern "C" int port_vi_rest(void);  // vi.cpp

static long readNumber(const std::string& path) {
    long v = -1;
    if (FILE* f = fopen(path.c_str(), "r")) {
        if (fscanf(f, "%ld", &v) != 1) v = -1;
        fclose(f);
    }
    return v;
}

static void startHeatLog() {
    if (!getenv("GALAXY_HEATLOG") || atoi(getenv("GALAXY_HEATLOG")) < 1) return;
    std::thread([] {
        PortHostAllocScope host;
        pthread_setname_np(pthread_self(), "heat-log");
        std::map<int, long long> before;
        for (;;) {
            std::string out;
            char text[96];
            for (int z = 0; z < 8; z++) {
                const long mc = readNumber("/sys/class/thermal/thermal_zone" + std::to_string(z) + "/temp");
                if (mc < 0) continue;
                snprintf(text, sizeof(text), "%s%.1f", out.empty() ? "" : "/", mc / 1000.0);
                out += text;
            }
            snprintf(text, sizeof(text), " C, cpu %ld gpu %ld MHz, rest %d, idle %lld ms;", readNumber("/sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq") / 1000,
                     readNumber("/sys/class/devfreq/gpu/cur_freq") / 1000000, port_vi_rest(), (long long)(port_scene_idle_ns() / 1000000));
            out += text;
            std::map<int, long long> now;
            std::vector<std::pair<long long, std::string>> busy;
            if (DIR* d = opendir("/proc/self/task")) {
                while (dirent* e = readdir(d)) {
                    const int tid = atoi(e->d_name);
                    if (tid <= 0) continue;
                    char line[256] = "", name[32] = "";
                    unsigned long long ran = 0;
                    const std::string dir = std::string("/proc/self/task/") + e->d_name;
                    // schedstat counts in ns; stat's ticks are 10 ms
                    if (FILE* f = fopen((dir + "/schedstat").c_str(), "r")) {
                        if (fgets(line, sizeof(line), f)) sscanf(line, "%llu", &ran);
                        fclose(f);
                    }
                    if (FILE* f = fopen((dir + "/comm").c_str(), "r")) {
                        if (fgets(name, sizeof(name), f)) name[strcspn(name, "\n")] = 0;
                        fclose(f);
                    }
                    now[tid] = (long long)ran;
                    auto was = before.find(tid);
                    if (was != before.end()) busy.push_back({(long long)ran - was->second, name});
                }
                closedir(d);
            }
            before.swap(now);
            std::sort(busy.rbegin(), busy.rend());
            for (size_t i = 0; i < busy.size() && i < 8 && busy[i].first >= 5000000; i++) {
                snprintf(text, sizeof(text), " %s %lld%%", busy[i].second.c_str(), busy[i].first / 5000000);
                out += text;
            }
            port_log("heatlog: %s", out.c_str());
            port_host_sleep_ns(500000000ll);
        }
    }).detach();
}

void startMemLog() {
    startTrim();
    startHeatLog();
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
