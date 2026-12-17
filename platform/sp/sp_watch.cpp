// SPDX-License-Identifier: GPL-3.0-or-later
// GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
// GALAXY_WATCH=1 (test): who writes over a model's display list records?
// A hardware watchpoint (perf_event_open) on the first pointer of up to four records reports the writing
// code when the value left behind is no address in the game's memory.  port_watch_check() looks at the same
// records in software, for kernels without watchpoints: it names the last step that left them whole.
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

extern "C" void port_log(const char* fmt, ...);

namespace {
constexpr int kMax = 4;
uintptr_t sAddr[kMax];
std::atomic<int> sNum{0};
std::atomic<int> sReports{0};
std::atomic<bool> sDamaged{false};
bool bad(uintptr_t v) { return v < 0x80000000u || v >= 0xA0000000u; }

void onWrite(int, siginfo_t* info, void* ctxv) {
    int err = errno;
    int n = sNum.load();
    for (int i = 0; i < n; i++) {
        uintptr_t v = *(volatile uintptr_t*)sAddr[i];
        if (!bad(v) || sReports.fetch_add(1) >= 8) continue;
        const mcontext_t& m = ((ucontext_t*)ctxv)->uc_mcontext;
        char name[17] = {};
        prctl(PR_GET_NAME, name);
        port_log("watch: record %d at %#lx now holds %#lx, written near pc %#llx lr %#llx, thread \"%s\"", i, (long)sAddr[i], (long)v,
                 (unsigned long long)m.pc, (unsigned long long)m.regs[30], name);
        for (int r = 0; r < 28; r += 4)
            port_log("watch:   x%-2d %#llx %#llx %#llx %#llx", r, (unsigned long long)m.regs[r], (unsigned long long)m.regs[r + 1],
                     (unsigned long long)m.regs[r + 2], (unsigned long long)m.regs[r + 3]);
        uintptr_t fp = m.regs[29], sp = m.sp;
        for (int d = 0; d < 24 && fp >= sp && fp - sp < (64u << 20) && (fp & 7) == 0; d++) {
            uintptr_t next = ((uintptr_t*)fp)[0];
            port_log("watch:   #%02d %#lx", d, (long)((uintptr_t*)fp)[1]);
            if (next <= fp) break;
            fp = next;
        }
    }
    if (info->si_fd > 2) ioctl(info->si_fd, PERF_EVENT_IOC_REFRESH, 1);
    errno = err;
}
}  // namespace

extern "C" int port_watch_on(void) {
    static const bool on = getenv("GALAXY_WATCH") && atoi(getenv("GALAXY_WATCH")) == 1;
    return on;
}

// Every thread alive now is watched, once per run.
extern "C" void port_watch_start(void* const* addrs, int num) {
    if (!port_watch_on() || sNum.load()) return;
    if (num > kMax) num = kMax;
    for (int i = 0; i < num; i++) sAddr[i] = (uintptr_t)addrs[i];
    sNum = num;
    const int sig = SIGRTMIN + 6;
    struct sigaction sa{};
    sa.sa_sigaction = onWrite;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, nullptr);
    int set = 0, failed = 0, why = 0;
    if (DIR* d = opendir("/proc/self/task")) {
        while (dirent* e = readdir(d)) {
            int tid = atoi(e->d_name);
            for (int i = 0; tid > 0 && i < num; i++) {
                perf_event_attr a{};
                a.type = PERF_TYPE_BREAKPOINT;
                a.size = sizeof(a);
                a.bp_type = HW_BREAKPOINT_W;
                a.bp_addr = sAddr[i];
                a.bp_len = HW_BREAKPOINT_LEN_8;
                a.sample_period = 1;
                a.wakeup_events = 1;
                a.disabled = 1;
                a.exclude_kernel = 1;
                a.exclude_hv = 1;
                int fd = (int)syscall(SYS_perf_event_open, &a, tid, -1, -1, PERF_FLAG_FD_CLOEXEC);
                if (fd < 0) {
                    failed++, why = errno;
                    continue;
                }
                f_owner_ex own{F_OWNER_TID, tid};
                fcntl(fd, F_SETFL, O_ASYNC);
                fcntl(fd, F_SETSIG, sig);
                fcntl(fd, F_SETOWN_EX, &own);
                if (ioctl(fd, PERF_EVENT_IOC_REFRESH, 1) != 0) failed++, why = errno;
                else set++;
            }
        }
        closedir(d);
    }
    port_log("watch: %d records from %#lx, %d hardware watches set, %d refused (%s)", num, (long)sAddr[0], set, failed, failed ? strerror(why) : "-");
}

// 1 the first time a record is found damaged.
extern "C" int port_watch_check(const char* where, const void* who) {
    static thread_local const char* lastWhere = "-";
    static thread_local const void* lastWho = nullptr;
    int n = sNum.load(std::memory_order_relaxed);
    if (n == 0 || sDamaged.load(std::memory_order_relaxed)) return 0;
    for (int i = 0; i < n; i++) {
        uintptr_t v = *(volatile uintptr_t*)sAddr[i];
        if (bad(v) && !sDamaged.exchange(true)) {
            port_log("watch: record %d at %#lx damaged (%#lx) at \"%s\" %p; still whole at \"%s\" %p", i, (long)sAddr[i], (long)v, where, who,
                     lastWhere, lastWho);
            return 1;
        }
    }
    lastWhere = where, lastWho = who;
    return 0;
}
