// GX FIFO objects and the CPU->GPU command path.
//
// When the CPU FIFO is linked to the GP FIFO, GX writes land in a large host
// staging buffer that the command processor drains at sync points (GXFlush,
// draw-done, EFB peeks, overflow).  When unlinked (GXBeginDisplayList), writes
// go straight into the game's display-list buffer, with the SDK's overflow
// ("wrap") semantics.
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "gpu.h"
#include "port/gx_fifo.h"
#include "port/heap_routing.h"
#include "port/port.h"
#include "revolution/gx.h"
#include "revolution/gx/GXFifo.h"
#include "revolution/gx/GXPerf.h"
#include "revolution/os/OSInterrupt.h"
extern "C" void port_prof_thread(const char*) __attribute__((weak));

extern "C" {
uint8_t* __PortGXFifoPtr;
uint8_t* __PortGXFifoLimit;
}

static __GXFifoObj sCPUFifo;
static __GXFifoObj sGPFifo;
static bool sCPUReady, sGPReady, sLinked;

static constexpr size_t kStagingSize = 16u << 20;
static constexpr size_t kSlack = 64;
static uint8_t* sStaging;
static uint8_t sOverflowSink[256];
static bool sInFlush;

static bool asyncOnFwd();
static void bindWritePointer() {
    if (sLinked) {
        if (!sStaging) {
            sStaging = (uint8_t*)port_host_alloc(kStagingSize, 64);
            __PortGXFifoPtr = sStaging;
        }
        if (__PortGXFifoPtr < sStaging || __PortGXFifoPtr >= sStaging + kStagingSize) {
            __PortGXFifoPtr = sStaging;
        }
        __PortGXFifoLimit = asyncOnFwd() ? sStaging + (256u << 10) : sStaging + kStagingSize - kSlack;
    } else if (sCPUReady) {
        __PortGXFifoPtr = (uint8_t*)sCPUFifo.wrPtr;
        __PortGXFifoLimit = sCPUFifo.top;
    } else {
        __PortGXFifoPtr = sOverflowSink;
        __PortGXFifoLimit = sOverflowSink + sizeof(sOverflowSink) - 16;
    }
}

// ---------------------------------------------------------------------------
// GALAXY_ASYNCGX=1: the command processor runs on its own thread ("gx-record")
// instead of the game thread, like the real GPU (and Dolphin's dual core):
// a flush hands the staged bytes over and the game goes on.  Game-side calls
// that need the GPU state (EFB peeks, status) wait for it to catch up; draw
// done and tokens arrive as interrupts, as on the hardware.
// ---------------------------------------------------------------------------
namespace {
void chunkDone();
struct AsyncGx {
    std::mutex lock;
    std::condition_variable cv, idleCv;
    struct Job {
        std::vector<uint8_t> bytes;
        std::function<void()> fn;
    };
    std::deque<Job> jobs;
    std::vector<std::vector<uint8_t>> pool;
    bool busy = false;
    bool sleeping = false;  // the worker waits on cv: only then is a wake needed

    void run() {
        pthread_setname_np(pthread_self(), "gx-record");
        if (port_prof_thread) port_prof_thread("gx-record");
        PortHostAllocScope hostAlloc;
        std::vector<uint8_t> carry;
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lk(lock);
                while (jobs.empty()) {
                    sleeping = true;
                    cv.wait(lk);
                    sleeping = false;
                }
                job = std::move(jobs.front());
                jobs.pop_front();
                busy = true;
            }
            if (job.fn) {
                job.fn();
            } else if (!job.bytes.empty()) {
                int64_t t0 = port_host_time_ns();
                const uint8_t* data;
                size_t len;
                if (carry.empty()) {
                    data = job.bytes.data();
                    len = job.bytes.size();
                } else {
                    carry.insert(carry.end(), job.bytes.begin(), job.bytes.end());
                    data = carry.data();
                    len = carry.size();
                }
                size_t used = gpu::process(data, len, false);
                if (used < len) {
                    std::vector<uint8_t> rest(data + used, data + len);
                    carry.swap(rest);
                } else {
                    carry.clear();
                }
                port_perf_record(port_host_time_ns() - t0);
            }
            if (job.bytes.size()) chunkDone();
            std::lock_guard<std::mutex> lk(lock);
            if (job.bytes.capacity() && pool.size() < 8) {
                job.bytes.clear();
                pool.push_back(std::move(job.bytes));
            }
            busy = false;
            if (jobs.empty() && draining) idleCv.notify_all();
        }
    }
    void push(Job&& j) {
        std::lock_guard<std::mutex> lk(lock);
        jobs.push_back(std::move(j));
        // Waking the worker cost the game thread ~10% (galaxy37 profile):
        // only when it sleeps, not on every hand-over.
        if (sleeping) cv.notify_one();
    }
    std::vector<uint8_t> buffer() {
        std::lock_guard<std::mutex> lk(lock);
        if (pool.empty()) return std::vector<uint8_t>();
        std::vector<uint8_t> b = std::move(pool.back());
        pool.pop_back();
        return b;
    }
    int draining = 0;  // game-side waiters in drain()
    void drain() {
        std::unique_lock<std::mutex> lk(lock);
        draining++;
        idleCv.wait(lk, [&] { return jobs.empty() && !busy; });
        draining--;
    }
};
AsyncGx* sAsync;
// Command chunks handed to the thread / finished by it (port_gx_recording()).
std::atomic<uint32_t> sChunksAsked{0}, sChunksDone{0};
constexpr size_t kAsyncChunk = 256u << 10;  // hand over at least this often
void chunkDone() { sChunksDone++; }

bool asyncOn() {
    static const bool on = [] {
        // On by default on the SP since galaxy36 (game logic +19%, galaxy35b); GALAXY_ASYNCGX=0 turns it off.
        const char* v = getenv("GALAXY_ASYNCGX");
#ifdef PORT_SP
        bool en = !(v && strcmp(v, "0") == 0);
#else
        bool en = v && strcmp(v, "1") == 0;
#endif
        if (en) {
            PortHostAllocScope hostAlloc;
            sAsync = new AsyncGx();
            std::thread([] { sAsync->run(); }).detach();
            port_log("gx: command processor on its own thread (gx-record)");
        }
        return en;
    }();
    return on;
}
}  // namespace

// Runs fn in command order: on the command processor's thread when it has
// one (after the bytes already handed over), else right away.
void port_gx_in_order(std::function<void()> fn) {
    // Queue memory comes from the host heap: this runs on game threads (and
    // in interrupt context), whose plain allocations would use the game's heap.
    PortHostAllocScope hostAlloc;
    if (asyncOn()) {
        AsyncGx::Job j;
        j.fn = std::move(fn);
        sAsync->push(std::move(j));
    } else {
        fn();
    }
}

// Whether the command processor still has drawing to work through.
extern "C" int port_gx_recording(void) { return sChunksAsked.load() != sChunksDone.load(); }

// Waits until the command processor has done everything handed over.
extern "C" void port_gx_sync(void) {
    if (asyncOn()) sAsync->drain();
}

// Drains the staging buffer through the command processor.
extern "C" void __PortGXFifoFlush(void) {
    if (!sLinked || !sStaging || sInFlush) {
        return;
    }
    if (asyncOn()) {
        PortHostAllocScope hostAlloc;
        size_t n = (size_t)(__PortGXFifoPtr - sStaging);
        if (n) {
            AsyncGx::Job j;
            j.bytes = sAsync->buffer();
            j.bytes.assign(sStaging, sStaging + n);
            sChunksAsked++;
            sAsync->push(std::move(j));
        }
        __PortGXFifoPtr = sStaging;
        __PortGXFifoLimit = sStaging + kAsyncChunk;
        return;
    }
    sInFlush = true;
    size_t len = (size_t)(__PortGXFifoPtr - sStaging);
    PortHostAllocScope hostAlloc;  // the GPU emulation allocates from the host heap
    int64_t t0 = port_host_time_ns();
    size_t used = gpu::process(sStaging, len, false);
    port_perf_record(port_host_time_ns() - t0);
    size_t left = len - used;
    if (left) {
        memmove(sStaging, sStaging + used, left);
    }
    __PortGXFifoPtr = sStaging + left;
    sInFlush = false;
}

static bool asyncOnFwd() { return asyncOn(); }

extern "C" void __PortGXFifoOverflow(void) {
    if (sLinked) {
        size_t before = (size_t)(__PortGXFifoPtr - sStaging);
        __PortGXFifoFlush();
        if ((size_t)(__PortGXFifoPtr - sStaging) >= before) {
            // A single command larger than the staging buffer; nothing we can do.
            port_fatal("gx: command larger than the %zu MiB staging FIFO", kStagingSize >> 20);
        }
        return;
    }
    // Display list overflow: remember it and discard further writes.
    if (__PortGXFifoPtr >= sOverflowSink && __PortGXFifoPtr < sOverflowSink + sizeof(sOverflowSink)) {
        __PortGXFifoPtr = sOverflowSink;
        return;
    }
    sCPUFifo.wrap = GX_TRUE;
    sCPUFifo.wrPtr = sCPUFifo.top;
    __PortGXFifoPtr = sOverflowSink;
    __PortGXFifoLimit = sOverflowSink + sizeof(sOverflowSink) - 16;
}

static void syncCPUWritePointer() {
    if (!sLinked && sCPUReady && !(__PortGXFifoPtr >= sOverflowSink && __PortGXFifoPtr < sOverflowSink + sizeof(sOverflowSink))) {
        sCPUFifo.wrPtr = __PortGXFifoPtr;
        sCPUFifo.count = (s32)((u8*)sCPUFifo.wrPtr - sCPUFifo.base);
    }
}

static bool linkCheck() {
    return sCPUReady && sGPReady && sCPUFifo.base == sGPFifo.base && sCPUFifo.top == sGPFifo.top;
}

extern "C" {

void GXInitFifoBase(GXFifoObj* fifo, void* base, u32 size) {
    __GXFifoObj* f = (__GXFifoObj*)fifo;
    f->base = (u8*)base;
    f->top = (u8*)base + size - 4;
    f->size = size;
    f->count = 0;
    f->hiWatermark = size - 0x4000;
    f->loWatermark = (size >> 1) & ~31u;
    f->rdPtr = base;
    f->wrPtr = base;
    f->wrap = GX_FALSE;
    f->bind_cpu = GX_FALSE;
    f->bind_gp = GX_FALSE;
}

void GXSetCPUFifo(const GXFifoObj* fifo) {
    syncCPUWritePointer();
    if (fifo == NULL) {
        sCPUReady = false;
        sLinked = false;
        bindWritePointer();
        return;
    }
    bool wasLinked = sLinked;
    sCPUFifo = *(const __GXFifoObj*)fifo;
    sCPUReady = true;
    sCPUFifo.bind_cpu = GX_TRUE;
    sLinked = linkCheck();
    sCPUFifo.bind_gp = sLinked ? GX_TRUE : GX_FALSE;
    if (wasLinked && !sLinked) {
        __PortGXFifoFlush();
    }
    bindWritePointer();
}

void GXSetGPFifo(const GXFifoObj* fifo) {
    if (fifo == NULL) {
        sGPReady = false;
        sLinked = false;
        bindWritePointer();
        return;
    }
    sGPFifo = *(const __GXFifoObj*)fifo;
    sGPReady = true;
    sGPFifo.bind_gp = GX_TRUE;
    sLinked = linkCheck();
    bindWritePointer();
}

GXBool GXGetCPUFifo(GXFifoObj* fifo) {
    syncCPUWritePointer();
    if (!sCPUReady) {
        return GX_FALSE;
    }
    *(__GXFifoObj*)fifo = sCPUFifo;
    return GX_TRUE;
}

GXBool GXGetGPFifo(GXFifoObj* fifo) {
    if (!sGPReady) {
        return GX_FALSE;
    }
    *(__GXFifoObj*)fifo = sGPFifo;
    return GX_TRUE;
}

void GXGetFifoPtrs(const GXFifoObj* fifo, void** readPtr, void** writePtr) {
    const __GXFifoObj* f = (const __GXFifoObj*)fifo;
    *readPtr = f->rdPtr;
    *writePtr = f->wrPtr;
}

u32 GXGetFifoCount(const GXFifoObj* fifo) { return (u32)((const __GXFifoObj*)fifo)->count; }

GXBool GXGetFifoWrap(const GXFifoObj* fifo) { return ((const __GXFifoObj*)fifo)->wrap; }

void GXGetGPStatus(GXBool* overhi, GXBool* underlow, GXBool* readIdle, GXBool* cmdIdle, GXBool* brkpt) {
    __PortGXFifoFlush();
    port_gx_sync();
    *overhi = GX_FALSE;
    *underlow = GX_TRUE;
    *readIdle = GX_TRUE;
    *cmdIdle = GX_TRUE;
    *brkpt = GX_FALSE;
}

GXBool __GXIsGPFifoReady(void) { return sGPReady ? GX_TRUE : GX_FALSE; }
void __GXFifoInit(void) {}
void __GXCleanGPFifo(void) {
    if (sStaging) {
        __PortGXFifoPtr = sStaging;
    }
}

void GXEnableBreakPt(void* pBreakPoint) { (void)pBreakPoint; }
void GXDisableBreakPt(void) {}
GXBreakPtCallback GXSetBreakPtCallback(GXBreakPtCallback cb) {
    (void)cb;
    return nullptr;
}

void GXSetGPMetric(GXPerf0 perf0, GXPerf1 perf1) {
    (void)perf0;
    (void)perf1;
}
void GXClearGPMetric(void) {}
void GXReadXfRasMetric(u32* xfWaitIn, u32* xfWaitOut, u32* rasBusy, u32* clocks) {
    *xfWaitIn = *xfWaitOut = *rasBusy = *clocks = 0;
}

u32 __PortGXPeekARGB(u16 x, u16 y) {
    __PortGXFifoFlush();
    port_gx_sync();
    gpu::Backend* b = gpu::backend();
    return b ? b->peekColor(x, y) : 0;
}

u32 __PortGXPeekZ(u16 x, u16 y) {
    __PortGXFifoFlush();
    port_gx_sync();
    gpu::Backend* b = gpu::backend();
    return b ? b->peekZ(x, y) : 0x00FFFFFF;
}

}  // extern "C"

// PE interrupts are forwarded to the handlers the GX library registered.
extern "C" void port_call_sdk_interrupt(int interrupt);

static void peTokenIrq() { port_call_sdk_interrupt(__OS_INTERRUPT_PI_PE_TOKEN); }
static void peFinishIrq() { port_call_sdk_interrupt(__OS_INTERRUPT_PI_PE_FINISH); }

extern "C" void port_gx_init(void) {
    __PortGXFifoPtr = sOverflowSink;
    __PortGXFifoLimit = sOverflowSink + sizeof(sOverflowSink) - 16;
    port_irq_set_handler(PORT_IRQ_PE_TOKEN, peTokenIrq);
    port_irq_set_handler(PORT_IRQ_PE_FINISH, peFinishIrq);
}
