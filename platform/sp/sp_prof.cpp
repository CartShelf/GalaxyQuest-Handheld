// SPDX-License-Identifier: GPL-3.0-or-later
// GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
// PETARI_PROF=<thread names, comma separated> (profiling only): samples the
// named threads' program counters about 1000 times a second of their CPU time
// and logs the most frequent addresses every 20 s ("prof <thread>: ...").
// The binary is not position independent, so the addresses symbolise
// directly (llvm-symbolizer -e galaxy.aarch64).  Threads opt in by calling
// port_prof_thread(name) once they run.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <thread>
#include <utility>
#include <vector>

#include "port/heap_routing.h"
#include "port/port.h"

#ifndef sigev_notify_thread_id
#define sigev_notify_thread_id _sigev_un._tid
#endif

namespace {

constexpr int kMaxThreads = 6;
constexpr size_t kSamples = 1 << 16;

struct Slot {
    char name[16];
    pid_t tid;
    timer_t timer;
    std::atomic<uint32_t> count{0};
    uint64_t pcs[kSamples];
    uint64_t lrs[kSamples];  // the link register: who called, for samples in a leaf or a library
};
Slot* sSlots[kMaxThreads];
std::atomic<int> sUsed{0};

void onSample(int, siginfo_t* si, void* ctx) {
    int slot = si->si_value.sival_int;
    if (slot < 0 || slot >= kMaxThreads || !sSlots[slot]) return;
    Slot* s = sSlots[slot];
    uint32_t i = s->count.fetch_add(1, std::memory_order_relaxed);
    if (i < kSamples) {
        s->pcs[i] = (uint64_t)((ucontext_t*)ctx)->uc_mcontext.pc;
        s->lrs[i] = (uint64_t)((ucontext_t*)ctx)->uc_mcontext.regs[30];
    }
}

void reporter() {
    pthread_setname_np(pthread_self(), "prof-report");
    for (;;) {
        sleep(20);
        int n = sUsed.load();
        for (int k = 0; k < n; k++) {
            Slot* s = sSlots[k];
            if (!s) continue;
            uint32_t total = s->count.exchange(0);
            if (total > kSamples) total = kSamples;
            if (!total) continue;
            // PETARI_PROF_RAW=<file>: every sample too, as "thread pc lr"
            // lines, and where the libraries are, in <file>.maps.
            static const char* rawPath = getenv("PETARI_PROF_RAW");
            if (rawPath && *rawPath) {
                static FILE* out = [] {
                    char path[512];
                    snprintf(path, sizeof(path), "%s.maps", rawPath);
                    FILE* m = fopen(path, "w");
                    FILE* f = fopen("/proc/self/maps", "r");
                    if (m && f) {
                        char l[512];
                        while (fgets(l, sizeof(l), f))
                            if (strstr(l, "r-xp")) fputs(l, m);
                    }
                    if (f) fclose(f);
                    if (m) fclose(m);
                    return fopen(rawPath, "w");
                }();
                if (out) {
                    for (uint32_t i = 0; i < total; i++) fprintf(out, "%s %llx %llx\n", s->name, (unsigned long long)s->pcs[i], (unsigned long long)s->lrs[i]);
                    fflush(out);
                }
            }
            std::vector<uint64_t> v(s->pcs, s->pcs + total);
            std::sort(v.begin(), v.end());
            std::vector<std::pair<uint32_t, uint64_t>> hist;
            for (size_t i = 0; i < v.size();) {
                size_t j = i;
                while (j < v.size() && v[j] == v[i]) j++;
                hist.push_back({(uint32_t)(j - i), v[i]});
                i = j;
            }
            std::sort(hist.begin(), hist.end(), [](const std::pair<uint32_t, uint64_t>& a, const std::pair<uint32_t, uint64_t>& b) { return a.first > b.first; });
            char line[2048];
            size_t len = 0;
            int shown = 0;
            for (auto& h : hist) {
                if (shown == 60) break;
                Dl_info di;
                const char* lib = nullptr;
                if (h.second >= 0x7f00000000ull && dladdr((void*)h.second, &di) && di.dli_fname) {
                    lib = strrchr(di.dli_fname, '/');
                    lib = lib ? lib + 1 : di.dli_fname;
                }
                if (lib) {
                    len += snprintf(line + len, sizeof(line) - len, " %s+%s:%u", lib, di.dli_sname ? di.dli_sname : "?", h.first);
                } else {
                    len += snprintf(line + len, sizeof(line) - len, " %llx:%u", (unsigned long long)h.second, h.first);
                }
                shown++;
                if (shown % 12 == 0 || shown == (int)hist.size() || shown == 60) {
                    port_log("prof %s (%u samples):%s", s->name, total, line);
                    len = 0;
                }
            }
            if (len) port_log("prof %s (%u samples):%s", s->name, total, line);
        }
    }
}

bool wanted(const char* name) {
    const char* list = getenv("PETARI_PROF");
    if (!list || !*list) return false;
    size_t n = strlen(name);
    for (const char* p = list; *p;) {
        const char* e = strchr(p, ',');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == n && strncmp(p, name, n) == 0) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

}  // namespace

extern "C" void port_prof_thread(const char* name) {
    if (!wanted(name)) return;
    PortHostAllocScope hostAlloc;  // game threads would allocate from the game's heap
    static std::atomic<bool> once{false};
    if (!once.exchange(true)) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = onSample;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGRTMIN + 5, &sa, nullptr);
        std::thread(reporter).detach();
    }
    int slot = sUsed.fetch_add(1);
    if (slot >= kMaxThreads) return;
    Slot* s = (Slot*)calloc(1, sizeof(Slot));
    strncpy(s->name, name, sizeof(s->name) - 1);
    s->tid = (pid_t)syscall(SYS_gettid);
    sSlots[slot] = s;
    clockid_t clk;
    if (pthread_getcpuclockid(pthread_self(), &clk) != 0) clk = CLOCK_MONOTONIC;
    struct sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGRTMIN + 5;
    sev.sigev_value.sival_int = slot;
    sev.sigev_notify_thread_id = s->tid;
    if (timer_create(clk, &sev, &s->timer) != 0) {
        port_log("prof: timer for %s failed", name);
        return;
    }
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_interval.tv_nsec = 1000000;
    its.it_value.tv_nsec = 1000000;
    timer_settime(s->timer, 0, &its, nullptr);
    port_log("prof: sampling thread %s (tid %d)", name, (int)s->tid);
}
