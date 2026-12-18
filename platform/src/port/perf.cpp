// Frame-time statistics for the game thread and the renderer, logged every
// 10 s: always with PETARI_PERFLOG=1, otherwise only while the game runs
// below 58 fps or draws below 28.5 (so the headset's log shows slowdowns).
#include <stdlib.h>

#include <atomic>
#include <mutex>

#include "port/port.h"

namespace {

struct Stat {
    double sum = 0.0, max = 0.0;
    unsigned count = 0;
    void add(double v) {
        sum += v;
        max = v > max ? v : max;
        count++;
    }
    double avg() const { return count ? sum / count : 0.0; }
};

std::mutex sLock;
Stat sWork, sRecord, sPrepare, sRenderCpu, sUpload, sGpuWait;
Stat sView;  // model display lists and view matrices, only of use to a drawn picture
int64_t sViewThisFrame = 0;
unsigned sFrames = 0, sRenderFrames = 0;
int64_t sFrameStart = 0, sRecordThisFrame = 0, sWindowStart = 0;
// Read on first use: the VR app sets debug variables after the library loads.
bool alwaysLog() {
    static const bool v = getenv("PETARI_PERFLOG") != nullptr;
    return v;
}

void report(int64_t now) {
    double secs = (now - sWindowStart) / 1e9;
    double fps = sFrames / secs;
    if (alwaysLog() || fps < 58.0 || sRenderFrames / secs < 28.5) {
        port_log("perf: game %.1f fps, work %.1f ms avg %.1f max (GX recording %.1f avg); renderer %.1f fps, cpu %.1f ms avg %.1f max, "
                 "upload %.1f avg, prepare %.1f avg %.1f max",
                 fps, sWork.avg(), sWork.max, sRecord.avg(), sRenderFrames / secs, sRenderCpu.avg(), sRenderCpu.max, sUpload.avg(), sPrepare.avg(),
                 sPrepare.max);
        if (sGpuWait.count) {
            port_log("perf: GPU finished %.1f ms avg %.1f max after the render thread's submission", sGpuWait.avg(), sGpuWait.max);
        }
    }
    if (alwaysLog()) {
        port_log("perf: models made ready to draw %.2f ms avg %.2f max an update", sView.avg(), sView.max);
    }
    sView = Stat();
    sWork = sRecord = sPrepare = sRenderCpu = sUpload = sGpuWait = Stat();
    sFrames = sRenderFrames = 0;
    sWindowStart = now;
}

}  // namespace

extern "C" {

void port_perf_frame_begin(void) {
    std::lock_guard<std::mutex> lock(sLock);
    int64_t now = port_host_time_ns();
    if (!sWindowStart) sWindowStart = now;
    sFrameStart = now;
    sRecordThisFrame = 0;
    sViewThisFrame = 0;
}

void port_perf_frame_work_done(void) {
    std::lock_guard<std::mutex> lock(sLock);
    int64_t now = port_host_time_ns();
    if (sFrameStart) {
        const double ms = (now - sFrameStart) / 1e6;
        sWork.add(ms);
        // (A play log showed one of 1.7 s, and nothing said where.)
        if (ms >= 250.0) port_log("perf: one update of the game took %.0f ms", ms);
        sRecord.add(sRecordThisFrame / 1e6);
        sView.add(sViewThisFrame / 1e6);
        sFrames++;
    }
    if (now - sWindowStart >= 10000000000ll) {
        report(now);
    }
}

void port_perf_record(int64_t ns) {
    std::lock_guard<std::mutex> lock(sLock);
    sRecordThisFrame += ns;
}

// Game thread only (ModelManager.cpp).
int port_perf_view_on(void) { return alwaysLog(); }
void port_perf_view(int64_t ns) { sViewThisFrame += ns; }

void port_perf_prepare(int64_t ns) {
    std::lock_guard<std::mutex> lock(sLock);
    sPrepare.add(ns / 1e6);
}

void port_perf_gpu_wait(int64_t ns) {
    std::lock_guard<std::mutex> lock(sLock);
    sGpuWait.add(ns / 1e6);
}

void port_perf_render(int64_t cpuNs, int64_t uploadNs) {
    std::lock_guard<std::mutex> lock(sLock);
    sRenderCpu.add(cpuNs / 1e6);
    sUpload.add(uploadNs / 1e6);
    sRenderFrames++;
}

}  // extern "C"
