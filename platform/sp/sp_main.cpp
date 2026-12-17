// SPDX-License-Identifier: GPL-3.0-or-later
// GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
#include <sys/uio.h>
#include <time.h>
#include <algorithm>
#include <pthread.h>
// Flat-screen frontend for Linux handhelds (first target: Anbernic RG34XX-SP, 720x480 3:2, d-pad + buttons, no
// sticks, Mali-G31 GLES 3.2).  Kept apart from the game code: it only uses the platform layer's C interface
// (port_boot, port_input_set, port_vi_retrace, the renderer) so other GC/Wii ports can reuse it.
//
// The executable itself is linked at 0x98000000, the game library slot of the Wii-like 32-bit window
// (port/port.h), so the game's own code and data have 32-bit addresses as Ptr32 needs.  Before anything else
// the rest of the window is reserved; for that the process runs with address randomisation off, so the C
// heap starts right after the image and can't land inside the window.
#include <SDL2/SDL.h>
#include <GLES3/gl32.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <dirent.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "../src/gx/gl_renderer.h"
#include "port/input.h"
#include "port/input_script.h"
#include "port/compat.h"
#include "port/port.h"

namespace gpu {
extern std::atomic<float> gDeviceTemp;  // gl_renderer.cpp
}
extern "C" void port_prof_thread(const char*) __attribute__((weak));
extern "C" void port_profile_start(void);  // prof_write.c: recording for a profile-guided build
extern "C" void port_profile_end(void);

extern "C" void port_boot(const char* dataRoot, const char* saveRoot);
extern "C" void port_mem_set_reserved_window(uintptr_t base, size_t size);

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

namespace {

const uintptr_t kWindowBase = 0x80000000u;
const size_t kWindowSize = 0x60010000u;  // .. 0xE0010000 (locked cache included)

bool reserve(uintptr_t from, uintptr_t to) {
    void* p = mmap((void*)from, to - from, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != (void*)from) {
        fprintf(stderr, "galaxy: can't reserve %#lx-%#lx (%s)\n", (unsigned long)from, (unsigned long)to, strerror(errno));
        return false;
    }
    return true;
}

// Runs before the C++ runtime's and SDL's constructors.
__attribute__((constructor(101))) void reserveWindow() {
    int pers = personality(0xffffffff);
    if (pers != -1 && !(pers & ADDR_NO_RANDOMIZE) && !getenv("GALAXY_NO_REEXEC")) {
        personality(pers | ADDR_NO_RANDOMIZE);
        setenv("GALAXY_NO_REEXEC", "1", 1);
        static char* argv[] = {(char*)"/proc/self/exe", nullptr};
        // the real arguments: /proc/self/cmdline
        FILE* f = fopen("/proc/self/cmdline", "rb");
        static char buf[4096];
        static char* args[64];
        int n = 0;
        if (f) {
            size_t len = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            buf[len] = 0;
            for (size_t i = 0; i < len && n < 63; i += strlen(buf + i) + 1) args[n++] = buf + i;
        }
        args[n] = nullptr;
        execv("/proc/self/exe", n ? args : argv);
        fprintf(stderr, "galaxy: re-exec without ASLR failed (%s); trying anyway\n", strerror(errno));
    }
    // 0x98000000..0xA0000000 is this image (and the C heap after it)
    if (!reserve(kWindowBase, 0x98000000u) || !reserve(0xA0000000u, kWindowBase + kWindowSize)) _exit(70);
    port_mem_set_reserved_window(kWindowBase, kWindowSize);
}

// ---------------------------------------------------------------------------
// Crash report: the faulting thread, address, registers and a frame-pointer walk, into the log and stderr.
// The executable is not position independent, so the addresses symbolise directly on the PC
// (llvm-symbolizer --obj=galaxy.aarch64 0x...).
// ---------------------------------------------------------------------------
extern "C" void port_log_flush(void);  // os_alarm.cpp
void crashLine(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void crashLine(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    port_log("%s", buf);
}

bool plausible(uintptr_t p) { return p >= 0x10000 && p < (1ull << 48) && (p & 7) == 0; }

void onCrash(int sig, siginfo_t* info, void* ctxv) {
    static volatile int once = 0;
    if (once++) _exit(128 + sig);
    port_log_flush();  // what is still waiting, and from here on line by line
    ucontext_t* uc = (ucontext_t*)ctxv;
    char name[17] = {};
    prctl(PR_GET_NAME, name);
    const mcontext_t& m = uc->uc_mcontext;
    crashLine("CRASH: signal %d (code %d) at address %p, thread \"%s\" (tid %ld)", sig, info->si_code, info->si_addr, name,
              (long)syscall(SYS_gettid));
    crashLine("  pc %#llx  lr %#llx  sp %#llx  fp %#llx", (unsigned long long)m.pc, (unsigned long long)m.regs[30],
              (unsigned long long)m.sp, (unsigned long long)m.regs[29]);
    for (int i = 0; i < 29; i += 4) {
        crashLine("  x%-2d %#18llx  x%-2d %#18llx  x%-2d %#18llx  x%-2d %#18llx", i, (unsigned long long)m.regs[i], i + 1,
                  (unsigned long long)m.regs[i + 1], i + 2, (unsigned long long)m.regs[i + 2], i + 3,
                  (unsigned long long)(i + 3 < 31 ? m.regs[i + 3] : 0));
    }
    // frame records: [fp] = previous fp, [fp + 8] = return address
    uintptr_t fp = m.regs[29];
    uintptr_t sp = m.sp;
    for (int depth = 0; depth < 32 && plausible(fp) && fp >= sp && fp - sp < (64u << 20); depth++) {
        uintptr_t next = ((uintptr_t*)fp)[0], ret = ((uintptr_t*)fp)[1];
        crashLine("  #%02d %#llx", depth, (unsigned long long)ret);
        if (next <= fp) break;
        fp = next;
    }
    fflush(nullptr);
    signal(sig, SIG_DFL);
    raise(sig);
}

// What a stuck thread is doing: where it is, its registers, its callers, and
// the bytes behind every register that points into the game's memory.
void onStuck(int, siginfo_t*, void* ctxv) {
    const int err = errno;
    const mcontext_t& m = ((ucontext_t*)ctxv)->uc_mcontext;
    char name[17] = {};
    prctl(PR_GET_NAME, name);
    crashLine("STUCK: thread \"%s\" pc %#llx lr %#llx", name, (unsigned long long)m.pc, (unsigned long long)m.regs[30]);
    for (int i = 0; i < 28; i += 4)
        crashLine("  x%-2d %#llx %#llx %#llx %#llx", i, (unsigned long long)m.regs[i], (unsigned long long)m.regs[i + 1],
                  (unsigned long long)m.regs[i + 2], (unsigned long long)m.regs[i + 3]);
    uintptr_t fp = m.regs[29], sp = m.sp;
    for (int d = 0; d < 24 && plausible(fp) && fp >= sp && fp - sp < (64u << 20); d++) {
        uintptr_t next = ((uintptr_t*)fp)[0];
        crashLine("  #%02d %#llx", d, (unsigned long long)((uintptr_t*)fp)[1]);
        if (next <= fp) break;
        fp = next;
    }
    for (int r = 0; r < 29; r++) {
        const uintptr_t v = m.regs[r];
        if (v < 0x80000000u || v >= 0xA0000000u) continue;
        unsigned char b[48];
        struct iovec to = {b, sizeof(b)}, from = {(void*)v, sizeof(b)};
        if (syscall(SYS_process_vm_readv, (long)getpid(), &to, 1L, &from, 1L, 0L) != (long)sizeof(b)) continue;
        char hex[3 * sizeof(b) + 1];
        for (size_t k = 0; k < sizeof(b); k++) snprintf(hex + 3 * k, 4, "%02x ", b[k]);
        crashLine("  [x%d] %s", r, hex);
    }
    errno = err;
}

void installCrashHandler() {
    static char altStack[64 * 1024];
    stack_t ss{};
    ss.ss_sp = altStack;
    ss.ss_size = sizeof(altStack);
    sigaltstack(&ss, nullptr);  // the main thread's; game threads report on their own stacks
    struct sigaction sa{};
    sa.sa_sigaction = onCrash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) sigaction(s, &sa, nullptr);
    sa.sa_sigaction = onStuck;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGRTMIN + 7, &sa, nullptr);
}

// ---------------------------------------------------------------------------
// Input: SP buttons -> Wii remote + Nunchuk (WPAD_BUTTON_* bits)
// ---------------------------------------------------------------------------
enum : uint32_t {
    W_LEFT = 0x1, W_RIGHT = 0x2, W_DOWN = 0x4, W_UP = 0x8, W_PLUS = 0x10, W_2 = 0x100, W_1 = 0x200,
    W_B = 0x400, W_A = 0x800, W_MINUS = 0x1000, W_Z = 0x2000, W_C = 0x4000, W_HOME = 0x8000,
};

// GALAXY_AUTOSCALE=2: how long the GPU works on each picture.  A fence goes in
// after a picture's last draw and a thread of its own waits for it, so the
// render loop never does.  The time runs from the picture's first draw call,
// or from the end of the picture before if the GPU was still busy with that.
struct GpuWatch {
    struct Mark {
        EGLSyncKHR sync;
        int64_t startNs;
    };
    PFNEGLCREATESYNCKHRPROC create = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroy = nullptr;
    PFNEGLCLIENTWAITSYNCKHRPROC wait = nullptr;
    EGLDisplay display = EGL_NO_DISPLAY;
    std::mutex lock;
    std::condition_variable wake;
    std::deque<Mark> marks;
    double sumMs = 0;
    double sumFullMs = 0;  // the same, as if the GPU had run at its top clock
    double fullMs = 0;     // ... averaged by take()
    unsigned pictures = 0;

    static double clockShare() {  // now / highest, 1 if unknown
        static const double top = topClock();
        const double now = readNumber("/sys/class/devfreq/gpu/cur_freq");
        return top > 0 && now > 0 && now < top ? now / top : 1.0;
    }
    // max_freq reads 0 while nothing limits the clock: the highest of the list then.
    static double topClock() {
        double top = readNumber("/sys/class/devfreq/gpu/max_freq");
        if (top <= 0) {
            if (FILE* f = fopen("/sys/class/devfreq/gpu/available_frequencies", "r")) {
                double v;
                while (fscanf(f, "%lf", &v) == 1) top = std::max(top, v);
                fclose(f);
            }
        }
        port_log("autoscale: the GPU's top clock is %.0f MHz", top / 1e6);
        return top;
    }
    static double readNumber(const char* path) {
        double v = 0;
        if (FILE* f = fopen(path, "r")) {
            if (fscanf(f, "%lf", &v) != 1) v = 0;
            fclose(f);
        }
        return v;
    }

    bool start() {
        display = eglGetCurrentDisplay();
        const char* ext = display != EGL_NO_DISPLAY ? eglQueryString(display, EGL_EXTENSIONS) : nullptr;
        if (!ext || !strstr(ext, "EGL_KHR_fence_sync")) return false;
        create = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
        destroy = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
        wait = (PFNEGLCLIENTWAITSYNCKHRPROC)eglGetProcAddress("eglClientWaitSyncKHR");
        if (!create || !destroy || !wait) return false;
        std::thread([this] {
            pthread_setname_np(pthread_self(), "gpu-watch");
            int64_t lastNs = 0;
            for (;;) {
                Mark m;
                {
                    std::unique_lock<std::mutex> l(lock);
                    wake.wait(l, [this] { return !marks.empty(); });
                    m = marks.front();
                    marks.pop_front();
                }
                const EGLint got = wait(display, m.sync, 0, 500000000ull);  // (never for good: half a second at most)
                const int64_t doneNs = port_host_time_ns();
                destroy(display, m.sync);
                if (got == EGL_CONDITION_SATISFIED_KHR) {
                    const double share = clockShare();
                    std::lock_guard<std::mutex> l(lock);
                    const double ms = (doneNs - (lastNs > m.startNs ? lastNs : m.startNs)) / 1e6;
                    sumMs += ms;
                    sumFullMs += ms * share;
                    pictures++;
                }
                lastNs = doneNs;
            }
        }).detach();
        return true;
    }
    void mark(int64_t startNs) {  // (the swap that follows hands the fence to the GPU)
        EGLSyncKHR s = create(display, EGL_SYNC_FENCE_KHR, nullptr);
        if (s == EGL_NO_SYNC_KHR) return;
        std::lock_guard<std::mutex> l(lock);
        marks.push_back({s, startNs});
        wake.notify_one();
    }
    double take() {  // the average since the last call, in ms; 0 = no pictures
        std::lock_guard<std::mutex> l(lock);
        const double ms = pictures ? sumMs / pictures : 0.0;
        fullMs = pictures ? sumFullMs / pictures : 0.0;
        sumMs = sumFullMs = 0;
        pictures = 0;
        return ms;
    }
};

PortInputEvent sScript[1024];
int sScriptCount = 0;
int64_t sBootNs = 0;

struct Input {
    SDL_GameController* pad = nullptr;
    float ptrX = 0.0f, ptrY = 0.0f;
    float padHeld = 0.0f;  // seconds the d-pad has been moving the pointer
    bool padPoints = false;  // the d-pad moves the pointer (save files, galaxy map, level list)
    std::atomic<bool> quit{false};
};

extern "C" void port_input_shake(int steps);       // wpad.cpp
extern "C" uint64_t port_picture_step(uint64_t);   // gx_recorder.cpp
extern "C" int64_t port_scene_idle_ns(void);       // cutscene_skip.cpp
extern "C" int port_in_file_select(void);          // wpad.cpp
extern "C" int port_scene_kind(void);              // cutscene_skip.cpp
extern "C" void port_vi_set_rest(int ms);          // vi.cpp

// GALAXY_CORES=1 (test): the two busiest threads get a core each.  All four
// cores run at one clock, set by the busiest: the game and the renderer on
// one core ask for the highest, hottest clock while others idle.
void spreadThreads() {
    if (const char* v = getenv("GALAXY_CORES"); !v || strcmp(v, "1")) return;
    std::thread([] {
        pthread_setname_np(pthread_self(), "cores");
        std::map<int, int> placed;
        for (int round = 0;; round++) {
            if (DIR* d = opendir("/proc/self/task")) {
                while (dirent* e = readdir(d)) {
                    const int tid = atoi(e->d_name);
                    if (tid <= 0) continue;
                    char path[64], name[32] = "";
                    snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
                    if (FILE* f = fopen(path, "r")) {
                        if (fgets(name, sizeof(name), f)) name[strcspn(name, "\n")] = 0;
                        fclose(f);
                    }
                    const int mask = !strcmp(name, "game") ? 8 : !strcmp(name, "render") ? 4 : 3;
                    auto was = placed.find(tid);
                    if (was != placed.end() && was->second == mask) continue;
                    cpu_set_t set;
                    CPU_ZERO(&set);
                    for (int c = 0; c < 4; c++) {
                        if (mask & (1 << c)) CPU_SET(c, &set);
                    }
                    const int r = sched_setaffinity(tid, sizeof(set), &set);
                    if (mask != 3 || r) port_log("cores: %s on %s%s", name, mask == 8 ? "3" : mask == 4 ? "2" : "0-1", r ? " refused" : "");
                    placed[tid] = mask;
                }
                closedir(d);
            }
            port_host_sleep_ns(round < 20 ? 1000000000ll : 5000000000ll);
        }
    }).detach();
}

bool btn(Input& in, SDL_GameControllerButton b) { return in.pad && SDL_GameControllerGetButton(in.pad, b); }
bool trig(Input& in, SDL_GameControllerAxis a) { return in.pad && SDL_GameControllerGetAxis(in.pad, a) > 16000; }

// Layout by the SP's printed labels (Nintendo: A right, B bottom).  SDL names by position: SDL "B" is the right
// face button (label A), SDL "A" the bottom one (label B), SDL "Y" the top one (label X), SDL "X" the left (label Y).
//   label A = Wii A (jump)            label B = Wii B (shoot star bits)
//   label X = spin (a remote shake)   label Y = C
//   L1 = Z (crouch)   R1 = 1          d-pad = Nunchuk stick (Mario)
//   hold R2: the d-pad moves the pointer and Mario stands; the face buttons stay themselves (B shoots star bits)
//   L2 + d-pad = remote d-pad (camera)
//   on the save files, the galaxy map and the level list the d-pad moves the pointer, nothing held (GALAXY_DPADPOINT=0: off)
//   Start = +   Select = -   Menu + Start = quit
void pollInput(Input& in, float dt) {
    PortPadState s{};
    s.connected = 1;
    bool up = btn(in, SDL_CONTROLLER_BUTTON_DPAD_UP), down = btn(in, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
    bool left = btn(in, SDL_CONTROLLER_BUTTON_DPAD_LEFT), right = btn(in, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
    bool l2 = trig(in, SDL_CONTROLLER_AXIS_TRIGGERLEFT), r2 = trig(in, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
    bool fA = btn(in, SDL_CONTROLLER_BUTTON_B), fB = btn(in, SDL_CONTROLLER_BUTTON_A);  // printed labels
    bool fX = btn(in, SDL_CONTROLLER_BUTTON_Y), fY = btn(in, SDL_CONTROLLER_BUTTON_X);
    float dx = (right ? 1.0f : 0.0f) - (left ? 1.0f : 0.0f), dy = (up ? 1.0f : 0.0f) - (down ? 1.0f : 0.0f);
    // Screens worked by pointing alone, as the game itself reports them
    // (StarPointerModeEnum): 6 the level list, 16 and 17 the galaxy map with
    // its confirm step; the save files report the mode of any menu, so those
    // go by the scene.  A d-pad held while the screen comes or goes keeps
    // what it was doing until it is let go, so walking in doesn't fling the
    // pointer.
    static const bool dpadPoint = !(getenv("GALAXY_DPADPOINT") && strcmp(getenv("GALAXY_DPADPOINT"), "0") == 0);
    int mode = port_pointer_mode_get();
    bool pointScreen = dpadPoint && (mode == 6 || mode == 16 || mode == 17 || port_in_file_select());
    if (pointScreen != in.padPoints && dx == 0.0f && dy == 0.0f) {
        in.padPoints = pointScreen;
        port_log("input: the d-pad %s (pointer mode %d)", pointScreen ? "moves the pointer" : "is the stick", mode);
    }
    const bool pointing = r2 || (in.padPoints && !l2);
    // The d-pad starts slowly, for buttons and small galaxies, and is up to
    // speed after most of a second.
    in.padHeld = pointing && (dx != 0.0f || dy != 0.0f) ? in.padHeld + dt : 0.0f;
    const float padSpeed = 0.5f + 0.9f * fminf(1.0f, in.padHeld / 0.8f);  // screen halves per second
    if (pointing) {
        float k = (dx != 0.0f && dy != 0.0f) ? 0.7071f : 1.0f;
        in.ptrX = fminf(1.0f, fmaxf(-1.0f, in.ptrX + dx * k * padSpeed * dt));
        in.ptrY = fminf(1.0f, fmaxf(-1.0f, in.ptrY - dy * k * padSpeed * dt));  // (down is positive)
    } else if (l2) {
        if (up) s.buttons |= W_UP;
        if (down) s.buttons |= W_DOWN;
        if (left) s.buttons |= W_LEFT;
        if (right) s.buttons |= W_RIGHT;
    } else {
        float k = (dx != 0.0f && dy != 0.0f) ? 0.7071f : 1.0f;
        s.stickX = dx * k;
        s.stickY = dy * k;
    }
    if (fA) s.buttons |= W_A;
    if (fB) s.buttons |= W_B;
    if (fY) s.buttons |= W_C;
    if (btn(in, SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) s.buttons |= W_Z;
    if (btn(in, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) s.buttons |= W_1;
    bool menu = btn(in, SDL_CONTROLLER_BUTTON_GUIDE);
    bool start = btn(in, SDL_CONTROLLER_BUTTON_START);
    if (menu && start) {
        port_log("Menu + Start pressed");
        in.quit = true;
    }
    if (start && !menu) s.buttons |= W_PLUS;
    if (btn(in, SDL_CONTROLLER_BUTTON_BACK)) s.buttons |= W_MINUS;
    // Spin: a short shake of the remote (alternating pushes, as a flick of the wrist).
    static bool spinWas = false;
    bool spin = fX;
    if (spin && !spinWas) port_input_shake(8);  // game steps
    spinWas = spin;
    s.pointerValid = 1;
    s.pointerX = in.ptrX;
    s.pointerY = in.ptrY;
    s.pointerDist = 1.5f;
    if (sScriptCount) portApplyInputScript(sScript, sScriptCount, (int)((port_host_time_ns() - sBootNs) / 1000000), &s);
    port_input_set(0, &s);
}

std::string envOr(const char* name, const std::string& def) {
    const char* v = getenv(name);
    return v && *v ? v : def;
}

}  // namespace

extern "C" void port_vi_set_rate(double hz);  // vi.cpp
void startMemLog();                            // sp_mem.cpp

int main(int argc, char** argv) {
    pthread_setname_np(pthread_self(), "render");
    std::string base = argc > 0 ? argv[0] : ".";
    base = base.substr(0, base.find_last_of('/') == std::string::npos ? 0 : base.find_last_of('/'));
    if (base.empty()) base = ".";
    // Test runs: <game folder>/debug.env, NAME=value lines, only PETARI_* and GALAXY_* names (set, never run).
    std::string debugLines;
    if (FILE* df = fopen((base + "/debug.env").c_str(), "r")) {
        static char line[16384];
        while (fgets(line, sizeof(line), df)) {
            size_t n = strlen(line);
            while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
            char* eq = strchr(line, '=');
            if (line[0] == '#' || !eq) continue;
            *eq = 0;
            if (strncmp(line, "PETARI_", 7) && strncmp(line, "GALAXY_", 7)) {
                debugLines += std::string("debug.env: ignored ") + line + "\n";
                continue;
            }
            setenv(line, eq + 1, 1);
            debugLines += std::string("debug.env: ") + line + "=" + std::string(eq + 1).substr(0, 80) + "\n";
        }
        fclose(df);
    }
    std::string dataRoot = envOr("GALAXY_DATA", base + "/gamedata");
    std::string saveRoot = envOr("GALAXY_SAVE", base + "/save");
    mkdir(saveRoot.c_str(), 0755);
    if (const char* log = getenv("GALAXY_LOG")) port_log_file(log);
    installCrashHandler();
    port_profile_start();
    if (!debugLines.empty()) port_log("%s", debugLines.c_str());

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        port_fatal("SDL_Init: %s", SDL_GetError());
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_DisplayMode dm{};
    int sw = 720, sh = 480;
    if (SDL_GetCurrentDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) {
        sw = dm.w;
        sh = dm.h;
    }
    SDL_Window* win = SDL_CreateWindow("Super Mario Galaxy", 0, 0, sw, sh, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
    if (!win) port_fatal("SDL_CreateWindow: %s", SDL_GetError());
    SDL_GLContext ctx = SDL_GL_CreateContext(win);
    if (!ctx) port_fatal("SDL_GL_CreateContext (GLES 3.2): %s", SDL_GetError());
    SDL_GL_GetDrawableSize(win, &sw, &sh);
    // GALAXY_SWAP_INTERVAL=2: the screen shows every second refresh (30 fps) while the game keeps its own 60 Hz
    // clock (the free-running VI below), so it plays at full speed with half the drawing.
    int swapInterval = atoi(envOr("GALAXY_SWAP_INTERVAL", "1").c_str());
    if (swapInterval < 1 || swapInterval > 4) swapInterval = 1;
    // Mali + KMS on the SP may ignore an interval above 1 (galaxy4 run 1: 49 fps drawn at interval 2), so the
    // loop paces itself: one drawn frame per swapInterval refreshes, sleeping (not spinning) in between.
    // vsync stays at 1 so the two schemes never stack (that could halve it again).
    // GALAXY_VSYNC=0 (test): swaps do not wait for the refresh (tearing), to
    // measure the renderer without the wait; use with GALAXY_FREE_VI=1.
    int swapSet = SDL_GL_SetSwapInterval(envOr("GALAXY_VSYNC", "1") == "0" ? 0 : 1);
    port_log("display: vsync %s, one drawn frame per %d refreshes (own pacing)", swapSet == 0 ? "on" : "refused", swapInterval);
    const int64_t framePeriodNs = (int64_t)(swapInterval * 1000000000.0 / 59.94);
    int64_t nextFrameNs = 0;
    SDL_ShowCursor(SDL_DISABLE);
    port_log("Display: %dx%d, GL %s, %s", sw, sh, (const char*)glGetString(GL_VERSION), (const char*)glGetString(GL_RENDERER));

    // Render size: the screen's own (true 3:2 on the SP); GALAXY_SCALE < 1 renders smaller and stretches.
    // Default 0.9 (648x432) since galaxy34: +15% sustained fps (galaxy33s), no visible loss; GALAXY_SCALE=1 for native.
    float scale = (float)atof(envOr("GALAXY_SCALE", "0.9").c_str());
    if (scale <= 0.1f || scale > 2.0f) scale = 1.0f;
    int rw = (int)(sw * scale) & ~1, rh = (int)(sh * scale) & ~1;

    gpu::setShaderCachePath((saveRoot + "/shaders.bin").c_str());
    gpu::Renderer& r = gpu::renderer();
    if (!r.init()) port_fatal("renderer init failed");
    gpu::EfbTarget target = r.createTarget(rw, rh);
    port_log("render target %dx%d", rw, rh);
    // GALAXY_AUTOSCALE (on; 0 = off): where the GPU cannot keep up, the picture is drawn a
    // little smaller (and stretched to the screen), a step at a time down to
    // GALAXY_AUTOSCALE_MIN (0.65), and back up when there is room again.
    const bool autoScale = envOr("GALAXY_AUTOSCALE", "1") != "0";
    std::vector<gpu::EfbTarget> sizes{target};
    if (autoScale) {
        const float least = (float)atof(envOr("GALAXY_AUTOSCALE_MIN", "0.65").c_str());
        for (float s = scale - 0.08f; s >= least - 0.01f && sizes.size() < 6; s -= 0.08f) sizes.push_back(r.createTarget((int)(sw * s) & ~1, (int)(sh * s) & ~1));
        port_log("autoscale: %zu sizes, smallest %dx%d", sizes.size(), sizes.back().width, sizes.back().height);
    }
    size_t sizeAt = 0;
    int64_t sizeWindowNs = 0, sizeSleep0 = 0, sizeSleep = 0, sizeCpu0 = 0, sizeRoseNs = 0;
    unsigned sizeFresh = 0;
    int sizeLow = 0, sizeHigh = 0;  // (windows of 2 s)
    // A size that was too slow is left alone for 30 s, twice as long after
    // each return that failed (up to 4 min), until a level loads.  The loop
    // cannot see how much room the GPU has: at 30 pictures a second it sleeps
    // while the GPU still works (galaxy96: CannonFleet went back up three
    // times in 70 s and dropped to 26 pictures each time).
    std::vector<int64_t> sizeBlockedNs(sizes.size(), 0);
    std::vector<int> sizeFails(sizes.size(), 0);
    size_t sizeCameFrom = 0;
    int sizeSettle = 0;  // windows until the new size's time counts
    // GALAXY_AUTOSCALE=2 (test): decided by the GPU's own time per picture
    // (GpuWatch).  Down goes straight to the size that should fit.  For the way
    // back, each size remembers how long it took when it was left and how long
    // the size after it took in the same scene; a lighter scene then shows as
    // the same share of both, so larger sizes are not tried only to fail.
    static GpuWatch gpuWatch;
    const bool sizeByGpu = autoScale && envOr("GALAXY_AUTOSCALE", "1") == "2" && gpuWatch.start();
    std::vector<double> sizeLeftMs(sizes.size(), 0), sizeRefMs(sizes.size(), 0);
    if (autoScale) port_log("autoscale: sizes chosen by %s", sizeByGpu ? "the GPU's time per picture" : "the picture rate");
    // GALAXY_AUTOSCALE_HEAT=1 (test): where the heat guard would cap the
    // picture rate, a smaller picture is tried first.
    const bool sizeForHeat = autoScale && envOr("GALAXY_AUTOSCALE_HEAT", "0") == "1";
    // GALAXY_AUTOSCALE_HEAT=2 (test): the picture gets a step smaller while
    // the SP is only warm (GALAXY_SIZE_HEAT, 65 C), long before the heat guard
    // takes pictures away, and larger again 2 C below that.
    const bool sizeCools = autoScale && envOr("GALAXY_AUTOSCALE_HEAT", "0") == "2";
    const double sizeWarm = atof(envOr("GALAXY_SIZE_HEAT", "65").c_str());
    size_t sizeHeatMin = 0;  // the largest size heat allows now
    int64_t sizeHeatNs = 0;
    auto setSize = [&](size_t to) {
        // The new target starts with the picture shown now: a refresh without
        // a new one shows the target again.
        glBindFramebuffer(GL_READ_FRAMEBUFFER, sizes[sizeAt].fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, sizes[to].fbo);
        glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(0, 0, sizes[sizeAt].width, sizes[sizeAt].height, 0, 0, sizes[to].width, sizes[to].height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        sizeAt = to;
        target = sizes[to];
        rw = target.width;
        rh = target.height;
        sizeLow = sizeHigh = 0;
        sizeWindowNs = 0;
        sizeSleep = 0;
        sizeFresh = 0;
        sizeCameFrom = to;
        sizeSettle = 2;
    };
    auto threadCpuNs = [] {
        timespec ts{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
        return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    };

    Input in;
    for (int i = 0; i < SDL_NumJoysticks() && !in.pad; i++) {
        if (SDL_IsGameController(i)) in.pad = SDL_GameControllerOpen(i);
    }
    port_log("controller: %s", in.pad ? SDL_GameControllerName(in.pad) : "none");

    // The game lays its view and HUD out for this screen (true 3:2 on the SP); GALAXY_ASPECT=16:9 for the
    // console's own wide layout.
    float aspect = (float)sw / (float)sh;
    std::string wanted = envOr("GALAXY_ASPECT", "");
    if (wanted == "16:9") aspect = 16.0f / 9.0f;
    port_set_screen_aspect(aspect);
    port_log("aspect %.4f, layout width %d", port_screen_aspect(), (int)(608.0f * aspect * 0.75f + 1.0f) & ~1);

    // PETARI_INPUT: scripted presses timed from boot (port/input_script.h, as the Quest app and headless runner),
    // so SP tests run hands-off; real presses still work alongside.
    if (const char* script = getenv("PETARI_INPUT")) {
        sScriptCount = portParseInputScript(script, sScript, 1024);
        port_log("input script: %d entries", sScriptCount);
    }
    sBootNs = port_host_time_ns();
    port_boot(dataRoot.c_str(), saveRoot.c_str());
    startMemLog();
    if (port_prof_thread) port_prof_thread("render");  // after port_boot: debug.env sets PETARI_PROF

    // The display paces the game's frames (port_vi_retrace after each swap) unless GALAXY_FREE_VI=1: then the
    // emulated VI runs on its own 59.94 Hz clock and the screen shows the newest frame.
    bool paceByDisplay = envOr("GALAXY_FREE_VI", "1") != "1";  // own clock by default since galaxy36 (game +10%, galaxy35c)  // (a free VI with interval 2 flickered blue, galaxy5)
    port_log("display: swap interval %d, game frames paced by %s", swapInterval, paceByDisplay ? "the display" : "its own 59.94 Hz clock");
    uint64_t last = SDL_GetPerformanceCounter();
    double freq = (double)SDL_GetPerformanceFrequency();
    // Where the render loop's time goes (PETARI_PERFLOG, every 10 s).
    int64_t loopSleepNs = 0, loopSwapNs = 0, loopWindowNs = port_host_time_ns();
    unsigned loops = 0, loopsFresh = 0, loopsCapped = 0;
    const bool loopLog = getenv("PETARI_PERFLOG") != nullptr;
    // GALAXY_PACE: how the loop waits for the next picture (own VI clock only).
    //   0: wakes every swapInterval refreshes and shows the last picture again
    //      when no new one is ready.  A picture that just missed the beat
    //      waited two more refreshes, and the repeats cost GPU time (galaxy55
    //      G4: 8 repeats a second, 20% asleep, 20 pictures).
    //   1: draws a picture as soon as it is ready and due (GALAXY_MAXFPS and
    //      the heat guard still cap it); no repeats, the screen keeps its page.
    //   2 (default): 1, and hands the scene to the GPU before waiting for a
    //      free page.  galaxy57: Good Egg 19.9 -> 22.4 pictures a second (1 and
    //      2 alike), Honeyhive and the Observatory about the same.
    const int pace = paceByDisplay ? 0 : atoi(envOr("GALAXY_PACE", "2").c_str());
    // The buttons are read on a thread of their own, every 4 ms: read between
    // two pictures, a press waited for the picture being drawn (33 ms, more
    // in a slow spot) and a short tap could be lost.  GALAXY_INPUTTHREAD=0:
    // as before.
    const bool inputThread = envOr("GALAXY_INPUTTHREAD", "1") != "0";
    static std::atomic<int64_t> inputGapNs{0};  // the longest time between two readings
    static std::mutex padLock;                  // in.pad opened
    spreadThreads();
    if (inputThread) {
        std::thread([&in] {
            pthread_setname_np(pthread_self(), "input");
            int64_t was = port_host_time_ns();
            while (!in.quit) {
                {
                    std::lock_guard<std::mutex> l(padLock);
                    SDL_GameControllerUpdate();
                    int64_t t = port_host_time_ns();
                    pollInput(in, fminf((t - was) / 1e9f, 0.1f));
                    if (t - was > inputGapNs.load()) inputGapNs = t - was;
                    was = t;
                }
                port_host_sleep_ns(4000000);
            }
        }).detach();
    }
    port_log("input: read %s", inputThread ? "every 4 ms on its own thread" : "between pictures");
    // How evenly pictures follow each other (PETARI_PERFLOG): refreshes each
    // one stayed on screen, and game steps from one to the next.
    unsigned shownFor[6] = {0}, stepsOn[6] = {0};
    int64_t evenNs = 0;
    uint64_t evenStep = 0;
    int64_t paceDueNs = 0;  // when the cap allows the next picture
    port_log("display: pace %d", pace);
    while (!in.quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) {
                port_log("asked to quit from outside (window closed, SIGTERM or SIGINT)");
                in.quit = true;
            }
            if (e.type == SDL_CONTROLLERDEVICEADDED && !in.pad) {
                std::lock_guard<std::mutex> l(padLock);
                in.pad = SDL_GameControllerOpen(e.cdevice.which);
            }
        }
        uint64_t now = SDL_GetPerformanceCounter();
        float dt = (float)((now - last) / freq);
        last = now;
        if (!inputThread) {
            static int64_t readNs = 0;
            int64_t t = port_host_time_ns();
            if (readNs && t - readNs > inputGapNs.load()) inputGapNs = t - readNs;
            readNs = t;
            pollInput(in, dt > 0.1f ? 0.1f : dt);
        }

        if (pace && r.hasFrame()) {
            // Not before it is due: taking a picture early lets the game draw
            // another that would replace it unseen.
            int64_t t = port_host_time_ns();
            if (paceDueNs - 4000000 > t) {
                int64_t wait = paceDueNs - 4000000 - t;
                port_host_sleep_ns(wait < 8000000 ? wait : 8000000);
                loopSleepNs += port_host_time_ns() - t;
                continue;
            }
        } else if (swapInterval > 1 && !paceByDisplay) {
            // Wake ~3 ms before the refresh this frame belongs to; the vsync swap then lands on it.
            int64_t t = port_host_time_ns();
            if (nextFrameNs == 0 || t - nextFrameNs > framePeriodNs) nextFrameNs = t;
            if (nextFrameNs - t > 3000000) {
                port_host_sleep_ns(nextFrameNs - t - 3000000);
                loopSleepNs += port_host_time_ns() - t;
            }
            nextFrameNs += framePeriodNs;
        }
        int64_t drawStartNs = 0;  // a new picture was drawn this time
        int64_t updateStart = port_host_time_ns();
        r.update();  // uploads a newly prepared frame (draw data, textures)
        int64_t updateNs = port_host_time_ns() - updateStart;
        // A frame already drawn into the target is not drawn again: the
        // target still holds it, and only the blit to the screen repeats
        // (the menus ran the GPU at 58 fps redrawing 30 fps of frames, and
        // the SP heated up).  GALAXY_REDRAW=1 restores the redraw.
        static const bool redrawSame = envOr("GALAXY_REDRAW", "0") == "1";
        static uint64_t drawnFrame = ~0ull;
        // GALAXY_MAXFPS (default 30): new frames are drawn at most this often;
        // the menus run the game at 60 and drew every frame (hot, galaxy25).
        // Gameplay runs below 30 anyway.  0 = no cap.
        static const int baseMaxFps = atoi(envOr("GALAXY_MAXFPS", "30").c_str());
        // Heat guard (GALAXY_HEATGUARD=0 turns it off), on the hottest
        // thermal zone, smoothed over ~4 s:
        // - at or above GALAXY_HEAT_HI (66.5 C) and not cooling, one level
        //   down every 6 s; at 1 C over it, every 2 s whatever the trend;
        // - at or below 1 C under it, one level up every 6 s.
        // Levels cap the picture rate first, then slow the game's own clock.
        // (galaxy38 stepped down while already cooling and stayed at the
        // bottom at 64-65 C.)  The rule: no overheating, heat beats fps.
        static const bool heatGuard = envOr("GALAXY_HEATGUARD", "1") != "0";
        static const double heatHi = atof(envOr("GALAXY_HEAT_HI", "66.5").c_str());
        static int heatLevel = 0;
        static int64_t heatCheckNs = 0, heatStepNs = 0;
        static double heatSmooth = 0, heatHist[8] = {0};
        static int heatHistAt = 0;
        // The game itself slows down only at the last two, when fewer pictures
        // did not stop the heat: slower play is the worst of it.
        static const int kPicCap[] = {0, 24, 20, 18, 15, 15, 15};
        static const double kGameHz[] = {59.94, 59.94, 59.94, 59.94, 59.94, 48, 36};
        if (heatGuard && port_host_time_ns() - heatCheckNs > 1000000000ll) {
            heatCheckNs = port_host_time_ns();
            double tc = 0;
            for (int z = 0; z < 8; z++) {
                char path[64];
                snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/temp", z);
                FILE* fp = fopen(path, "r");
                if (!fp) continue;
                long mc = 0;
                if (fscanf(fp, "%ld", &mc) == 1 && mc / 1000.0 > tc) tc = mc / 1000.0;
                fclose(fp);
            }
            if (tc > 0) {
                gpu::gDeviceTemp = (float)tc;
                heatSmooth = heatSmooth == 0 ? tc : heatSmooth + (tc - heatSmooth) * 0.25;
                double before = heatHist[(heatHistAt + 4) & 7];  // ~4 s ago
                heatHist[heatHistAt & 7] = heatSmooth;
                heatHistAt++;
                bool cooling = heatHistAt > 4 && heatSmooth < before - 0.05;
                int64_t since = heatCheckNs - heatStepNs;
                int want = heatLevel;
                if (heatLevel < 6 && ((tc >= heatHi + 1.0 && since > 2000000000ll) || (heatSmooth >= heatHi && !cooling && since > 6000000000ll))) {
                    want = heatLevel + 1;
                } else if (heatLevel > 0 && heatSmooth <= heatHi - 1.0 && since > 6000000000ll) {
                    want = heatLevel - 1;
                }
                if (sizeCools && heatHistAt > 4) {
                    const int64_t held = heatCheckNs - sizeHeatNs;
                    if (heatSmooth >= sizeWarm && !cooling && held > 12000000000ll && sizeHeatMin + 1 < sizes.size()) {
                        sizeHeatMin++;
                        sizeHeatNs = heatCheckNs;
                        port_log("autoscale: %.1f C (smoothed %.1f), now at most %dx%d", tc, heatSmooth, sizes[sizeHeatMin].width, sizes[sizeHeatMin].height);
                        if (sizeAt < sizeHeatMin) setSize(sizeHeatMin);
                    } else if (heatSmooth <= sizeWarm - 2.0 && held > 30000000000ll && sizeHeatMin > 0) {
                        sizeHeatMin--;
                        sizeHeatNs = heatCheckNs;
                        port_log("autoscale: %.1f C (smoothed %.1f), up to %dx%d again", tc, heatSmooth, sizes[sizeHeatMin].width, sizes[sizeHeatMin].height);
                    }
                }
                if (sizeForHeat && want > heatLevel && heatLevel == 0 && sizeAt + 1 < sizes.size() && tc < heatHi + 1.5) {
                    port_log("autoscale: %.1f C (smoothed %.1f): %dx%d -> %dx%d instead of fewer pictures", tc, heatSmooth, sizes[sizeAt].width,
                             sizes[sizeAt].height, sizes[sizeAt + 1].width, sizes[sizeAt + 1].height);
                    sizeBlockedNs[sizeAt] = heatCheckNs + 60000000000ll;
                    setSize(sizeAt + 1);
                    heatStepNs = heatCheckNs;
                    want = heatLevel;
                }
                if (want != heatLevel) {
                    heatLevel = want;
                    heatStepNs = heatCheckNs;
                    if (!paceByDisplay) port_vi_set_rate(kGameHz[heatLevel]);
                    port_log("heat: %.1f C (smoothed %.1f%s), guard level %d (picture %d fps max, game %.0f Hz)", tc, heatSmooth,
                             cooling ? ", cooling" : "", heatLevel, kPicCap[heatLevel] ? kPicCap[heatLevel] : baseMaxFps, kGameHz[heatLevel]);
                }
            }
        }
        int capFps = baseMaxFps;
        // GALAXY_COOLLOAD=1 (test): half the pictures while a level loads, the
        // hottest moment of all (galaxy102: 61 to 69 C in 3 s at stock clocks).
        static const bool coolLoad = envOr("GALAXY_COOLLOAD", "0") == "1";
        // Already from the file select on, whose last seconds load the next
        // scene (galaxy111: 60 to 68 C there), and while warm; never in play.
        if (coolLoad) {
            // The flight over a galaxy and Mario's landing count as loading
            // too: everything is seen for the first time (galaxy114's heat
            // stops), and nobody steers yet.
            const int kind = port_scene_kind();
            const bool loading = port_scene_idle_ns() > 150000000ll;
            const bool calm = port_in_file_select() || loading || kind == PORT_SKIP_OPENING || kind == PORT_SKIP_STARTER;
            if (heatSmooth >= 57.0 && calm && (capFps <= 0 || capFps > 15)) capFps = 15;
            static int rest = 0;
            const int want = loading && heatSmooth >= 57.0 ? (heatSmooth >= 62.0 ? 11 : 8) : 0;  // of 16.7 ms
            if (want != rest) port_vi_set_rest(rest = want);
        }
        if (heatLevel > 0 && (capFps <= 0 || kPicCap[heatLevel] < capFps)) capFps = kPicCap[heatLevel];
        // The cap runs on a schedule (next draw due one period after the
        // last one was due), not on the gap since the last draw: a draw that
        // took more than a refresh made each gap one refresh longer, so a
        // 20 fps cap gave 15 (galaxy38).
        const int64_t capPeriodNs = capFps > 0 ? (int64_t)(1000000000ll / capFps) : (int64_t)0;
        static int64_t drawDueNs = 0;
        static int64_t lastDrawNs = 0;
        int64_t nowNs = port_host_time_ns();
        bool fresh = r.hasFrame() && (redrawSame || r.frameNumber() != drawnFrame) &&
                     (drawnFrame == ~0ull || capPeriodNs == 0 || nowNs >= drawDueNs - 4000000);
        if (pace && r.hasFrame() && !fresh) {
            int64_t t = port_host_time_ns();
            port_host_sleep_ns(2000000);
            loopSleepNs += port_host_time_ns() - t;
            continue;
        }
        if (r.hasFrame() && !fresh) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, target.fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            glDisable(GL_SCISSOR_TEST);
            glBlitFramebuffer(0, 0, rw, rh, 0, 0, sw, sh, GL_COLOR_BUFFER_BIT, rw == sw ? GL_NEAREST : GL_LINEAR);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        } else if (fresh) {
            drawnFrame = r.frameNumber();
            lastDrawNs = nowNs;
            // Next one due a period after this one was due; after a long
            // stall, a period from now (no burst to catch up).
            drawDueNs = (drawDueNs == 0 || nowNs - drawDueNs > capPeriodNs) ? nowNs + capPeriodNs : drawDueNs + capPeriodNs;
            paceDueNs = drawDueNs;
            int64_t renderStart = port_host_time_ns();
            r.render(target, nullptr, nullptr, gpu::HudMode::Inline);
            if (pace == 2) glFlush();
            drawStartNs = renderStart;
            int64_t renderNs = port_host_time_ns() - renderStart;
            static const bool gpuTime = getenv("PETARI_GPUTIME") != nullptr;
            if (gpuTime) {
                // PETARI_GPUTIME=1 (profiling only; costs the CPU/GPU overlap): wait for the GPU after the draws, so
                // the perf line's "GPU finished" shows how long the GPU needed beyond the draw calls.
                int64_t t = port_host_time_ns();
                glFinish();
                port_perf_gpu_wait(port_host_time_ns() - t);
            }
            port_perf_render(renderNs, updateNs);  // renderer fps, cpu (draw calls) and upload (update) of PETARI_PERFLOG
            glBindFramebuffer(GL_READ_FRAMEBUFFER, target.fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            glDisable(GL_SCISSOR_TEST);
            glBlitFramebuffer(0, 0, rw, rh, 0, 0, sw, sh, GL_COLOR_BUFFER_BIT, rw == sw ? GL_NEAREST : GL_LINEAR);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        } else {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        if (sizeByGpu && drawStartNs) gpuWatch.mark(drawStartNs);
        int64_t swapStart = port_host_time_ns();
        SDL_GL_SwapWindow(win);
        int64_t swapEnd = port_host_time_ns();
        loopSwapNs += swapEnd - swapStart;
        loops++;
        loopsFresh += fresh;
        if (fresh && loopLog) {
            const uint64_t step = port_picture_step(drawnFrame);
            if (evenNs) {
                shownFor[std::min<int64_t>((int64_t)((swapEnd - evenNs) * 59.94e-9 + 0.5), 5)]++;
                stepsOn[std::min<uint64_t>(step - evenStep, 5)]++;
            }
            evenNs = swapEnd;
            evenStep = step;
        }
        if (autoScale) {
            // (loopSleepNs starts over every 10 s: add up the steps.)
            sizeSleep += loopSleepNs >= sizeSleep0 ? loopSleepNs - sizeSleep0 : loopSleepNs;
            sizeSleep0 = loopSleepNs;
            sizeFresh += fresh;
            static int64_t sizeLastFreshNs = 0;
            if (fresh) {
                if (sizeLastFreshNs && swapEnd - sizeLastFreshNs > 700000000ll) {  // a level loaded
                    std::fill(sizeBlockedNs.begin(), sizeBlockedNs.end(), 0);
                    std::fill(sizeFails.begin(), sizeFails.end(), 0);
                    std::fill(sizeRefMs.begin(), sizeRefMs.end(), 0.0);
                    sizeLow = sizeHigh = 0;
                    sizeWindowNs = 0;
                }
                sizeLastFreshNs = swapEnd;
            }
            if (sizeWindowNs == 0) {
                sizeWindowNs = swapEnd;
                sizeCpu0 = threadCpuNs();
                sizeSleep = 0;
                sizeFresh = 0;
            }
            const double span = (double)(swapEnd - sizeWindowNs);
            const bool justRose = sizeRoseNs && swapEnd - sizeRoseNs < 10000000000ll;
            if (sizeByGpu && span >= 1e9) {
                const double pics = sizeFresh * 1e9 / span;
                double ms = gpuWatch.take();
                // GALAXY_SIZECLOCK=1 (test): left alone, the GPU clocks down
                // until a light picture fills its 33 ms too, and the size
                // never came back up after loading.  Count the time it would
                // take at the top clock, with a quarter to spare.  Real
                // trouble at a low clock still shows: then it takes longer.
                static const bool byClock = envOr("GALAXY_SIZECLOCK", "0") == "1";
                const double watched = ms;
                if (byClock) ms = std::min(ms, gpuWatch.fullMs * 1.25);
                const double budget = 1000.0 / 30.0;
                size_t want = sizeAt;
                double guess = 0;
                if (ms <= 0) {
                    sizeLow = sizeHigh = 0;
                } else if (sizeSettle > 0) {
                    if (--sizeSettle == 0 && sizeCameFrom < sizeAt) sizeRefMs[sizeCameFrom] = ms;
                } else {
                    sizeLow = heatLevel == 0 && pics < 28.5 && watched > budget ? sizeLow + 1 : 0;
                    if (sizeLow >= (ms > budget ? 2 : 6) && sizeAt + 1 < sizes.size()) {
                        ms = watched;
                        // About a third of the time does not depend on the size (galaxy96, galaxy97).
                        const double pixels = (double)sizes[sizeAt].width * sizes[sizeAt].height;
                        for (want = sizeAt + 1; want + 1 < sizes.size(); want++) {
                            guess = ms * (0.35 + 0.65 * sizes[want].width * sizes[want].height / pixels);
                            if (guess <= budget - 1.0) break;
                        }
                        sizeLeftMs[sizeAt] = ms;
                        sizeRefMs[sizeAt] = 0;
                        // (The sizes jumped over were never tried.)
                        for (size_t i = sizeAt + 1; i < want; i++) sizeRefMs[i] = 0;
                        sizeFails[sizeAt] = justRose ? std::min(sizeFails[sizeAt] + 1, 3) : 0;
                        sizeBlockedNs[sizeAt] = swapEnd + (30000000000ll << sizeFails[sizeAt]);
                        sizeRoseNs = 0;
                    } else if (sizeAt > sizeHeatMin && pics >= 29.0) {
                        const size_t up = sizeAt - 1;
                        const double more = (double)(sizes[up].width * sizes[up].height) / (sizes[sizeAt].width * sizes[sizeAt].height);
                        guess = sizeRefMs[up] > 0 ? sizeLeftMs[up] * ms / sizeRefMs[up] : ms * (0.35 + 0.65 * more);
                        // Sure to fit, or close and not tried for a while (the GPU may run slower while it has little to do).
                        const bool fits = guess < budget - 2.5 && (!sizeFails[up] || swapEnd >= sizeBlockedNs[up]);
                        const bool close = guess < budget + 1.5 && swapEnd >= sizeBlockedNs[up];
                        sizeHigh = fits || close ? sizeHigh + 1 : 0;
                        if (sizeHigh >= (fits ? 3 : 8)) {
                            want = up;
                            sizeRoseNs = swapEnd;
                        }
                    } else {
                        sizeHigh = 0;
                    }
                }
                if (want != sizeAt) {
                    port_log("autoscale: %.1f pictures a second, GPU %.1f ms each, expecting %.1f: %dx%d -> %dx%d", pics, ms, guess, sizes[sizeAt].width,
                             sizes[sizeAt].height, sizes[want].width, sizes[want].height);
                    const size_t from = sizeAt;
                    setSize(want);
                    sizeCameFrom = from;
                    sizeSettle = 2;
                } else {
                    static int64_t sizeSaidNs = 0;
                    if (loopLog && ms > 0 && swapEnd - sizeSaidNs > 10000000000ll) {
                        sizeSaidNs = swapEnd;
                        port_log("autoscale: %dx%d, GPU %.1f ms a picture (%.1f at its top clock), %.1f pictures a second", sizes[sizeAt].width, sizes[sizeAt].height, watched,
                                 gpuWatch.fullMs, pics);
                    }
                    sizeWindowNs = swapEnd;
                    sizeFresh = 0;
                }
            } else if (!sizeByGpu && span >= (justRose ? 1e9 : 2e9)) {
                const int64_t cpuNow = threadCpuNs();
                // The driver waits for the GPU in the swap or in any draw call
                // (galaxy90: 71% of the time in the swap in IceVolcano, 0.6% in
                // OceanPhantomCave), so count all time neither spent working
                // nor asleep for pacing.
                const double pics = sizeFresh * 1e9 / span, asleep = sizeSleep / span, waiting = 1.0 - asleep - (cpuNow - sizeCpu0) / span;
                const bool low = heatLevel == 0 && pics < 28.0 && waiting > 0.25 && asleep < 0.10;
                // Perhaps room for the next size up: the loop's part of a
                // period, grown with the number of pixels, still fits.
                bool high = false;
                if (sizeAt > sizeHeatMin && pics >= 29.0 && swapEnd >= sizeBlockedNs[sizeAt - 1] && (!sizeForHeat || heatSmooth == 0 || heatSmooth <= heatHi - 1.5)) {
                    const double more = (double)(sizes[sizeAt - 1].width * sizes[sizeAt - 1].height) / (sizes[sizeAt].width * sizes[sizeAt].height);
                    high = (1.0 - asleep) * more < 0.85;
                }
                sizeLow = low ? sizeLow + 1 : 0;
                sizeHigh = high ? sizeHigh + 1 : 0;
                size_t want = sizeAt;
                if (sizeLow >= (justRose ? 1 : 2) && sizeAt + 1 < sizes.size()) {
                    want = sizeAt + 1;
                    sizeFails[sizeAt] = justRose ? std::min(sizeFails[sizeAt] + 1, 3) : 0;
                    sizeBlockedNs[sizeAt] = swapEnd + (30000000000ll << sizeFails[sizeAt]);
                    sizeRoseNs = 0;
                } else if (sizeHigh >= 5) {
                    want = sizeAt - 1;
                    sizeRoseNs = swapEnd;
                }
                if (want != sizeAt) {
                    port_log("autoscale: %.1f pictures a second, %.0f%% waiting, %.0f%% asleep: %dx%d -> %dx%d", pics, waiting * 100, asleep * 100,
                             sizes[sizeAt].width, sizes[sizeAt].height, sizes[want].width, sizes[want].height);
                    setSize(want);
                } else {
                    sizeWindowNs = swapEnd;
                    sizeCpu0 = cpuNow;
                    sizeSleep = 0;
                    sizeFresh = 0;
                }
            }
        }
        loopsCapped += !fresh && r.hasFrame() && r.frameNumber() != drawnFrame;
        if (swapEnd - loopWindowNs >= 10000000000ll) {
            if (loopLog) {
                double secs = (swapEnd - loopWindowNs) / 1e9;
                port_log("perf: render loop %.1f a second: %.1f with a new picture, %.1f held by the cap, %.1f without one; asleep for pacing %.1f%%, in swap %.1f%%",
                         loops / secs, loopsFresh / secs, loopsCapped / secs, (loops - loopsFresh - loopsCapped) / secs,
                         loopSleepNs / 1e7 / secs, loopSwapNs / 1e7 / secs);
            }
            loopSleepNs = loopSwapNs = 0;
            loops = loopsFresh = loopsCapped = 0;
            if (loopLog) {
                port_log("pacing: pictures on screen for 0/1/2/3/4/5+ refreshes: %u/%u/%u/%u/%u/%u; game steps from one to the next 0/1/2/3/4/5+: %u/%u/%u/%u/%u/%u; buttons read at most %.1f ms apart",
                         shownFor[0], shownFor[1], shownFor[2], shownFor[3], shownFor[4], shownFor[5], stepsOn[0], stepsOn[1], stepsOn[2], stepsOn[3], stepsOn[4],
                         stepsOn[5], inputGapNs.exchange(0) / 1e6);
                for (int k = 0; k < 6; k++) shownFor[k] = stepsOn[k] = 0;
            }
            loopWindowNs = swapEnd;
        }
        if (paceByDisplay) {
            // One retrace per refresh, as the game expects: the swap returns at a refresh; the undrawn ones in
            // between are slept through (no swap, no spin) and still tick the game.
            port_vi_retrace();
            for (int k = 1; k < swapInterval; k++) {
                port_host_sleep_ns(framePeriodNs / swapInterval - 1500000);
                port_vi_retrace();
            }
        }
    }
    port_log("quit");
    port_profile_end();
    fflush(nullptr);
    port_log_flush();
    // The game threads never return; leave without running their destructors.
    _exit(0);
}

// From the sound clock: the thread that holds the game's CPU is asked three
// times where it is, a moment apart, so a loop shows its outline.
extern "C" int port_cpu_owner(pthread_t* out);  // os_thread.cpp
extern "C" void port_report_stuck(const char* why) {
    static std::atomic<int> reports{0};
    if (reports.fetch_add(1) >= 3) return;
    port_log("STUCK: %s", why);
    for (int i = 0; i < 3; i++) {
        pthread_t t;
        if (!port_cpu_owner(&t)) {
            port_log("STUCK: no thread holds the game's CPU");
            return;
        }
        pthread_kill(t, SIGRTMIN + 7);
        usleep(50000);
    }
}
