// SPDX-License-Identifier: GPL-3.0-or-later
// GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
// SP audio output: the game's AI/DSP blocks (32 kHz stereo, right sample first) go to an SDL2 audio queue.
// Same contract as platform/src/audio/aaudio_out.cpp (the Quest's), which ai_dsp.cpp paces against through
// port_audio_queued_ns.  The Wii remote speaker is mixed in and a fast-forwarded cutscene is muted, as there.
#include <SDL2/SDL.h>

#include <math.h>
#include <stdint.h>

#include <atomic>
#include <mutex>
#include <vector>

#include "port/compat.h"
#include "port/port.h"

namespace {

std::mutex sLock;
SDL_AudioDeviceID sDev = 0;
bool sOpenFailed = false;
uint32_t sRate = 0;
std::vector<int16_t> sLR;
std::atomic<int> sUnderruns{0};

float sGain = 1.0f;
void applySkipGain(int16_t* lr, uint32_t frames, uint32_t rate) {
    float target = port_skip_fast_forwarding() ? 0.0f : 1.0f;
    if (sGain == target && target == 1.0f) return;
    float step = 1.0f / (rate * 0.03f);
    for (uint32_t i = 0; i < frames; i++) {
        sGain = target > sGain ? fminf(target, sGain + step) : fmaxf(target, sGain - step);
        lr[i * 2] = (int16_t)(lr[i * 2] * sGain);
        lr[i * 2 + 1] = (int16_t)(lr[i * 2 + 1] * sGain);
    }
}

const uint32_t kSpeakerRate = 6000;
std::mutex sSpkLock;
int16_t sSpk[4096];
uint32_t sSpkRead = 0, sSpkWrite = 0;
double sSpkPhase = 0.0;
void mixSpeaker(int16_t* lr, uint32_t frames, uint32_t rate) {
    std::lock_guard<std::mutex> lock(sSpkLock);
    double step = (double)kSpeakerRate / (double)rate;
    for (uint32_t i = 0; i < frames; i++) {
        if (sSpkWrite - sSpkRead < 2) break;
        uint32_t a = sSpkRead & 4095, b = (sSpkRead + 1) & 4095;
        float s = (sSpk[a] + (sSpk[b] - sSpk[a]) * (float)sSpkPhase) * 0.8f;
        for (int c = 0; c < 2; c++) {
            int v = lr[i * 2 + c] + (int)s;
            lr[i * 2 + c] = (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
        }
        sSpkPhase += step;
        while (sSpkPhase >= 1.0) {
            sSpkPhase -= 1.0;
            sSpkRead++;
        }
    }
}

bool openDevice(uint32_t rate) {
    if (!SDL_WasInit(SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        port_log("audio: SDL audio init failed: %s", SDL_GetError());
        return false;
    }
    SDL_AudioSpec want{}, have{};
    want.freq = (int)rate;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 512;  // 16 ms at 32 kHz
    sDev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);  // SDL converts to the device's rate
    if (!sDev) {
        port_log("audio: SDL_OpenAudioDevice failed: %s", SDL_GetError());
        return false;
    }
    sRate = rate;
    SDL_PauseAudioDevice(sDev, 0);
    port_log("audio: SDL %s, %d Hz (source %u Hz), %d frames", SDL_GetCurrentAudioDriver(), have.freq, rate, have.samples);
    return true;
}

}  // namespace

extern "C" void port_audio_submit(const int16_t* rightLeft, uint32_t frames, uint32_t rate) {
    std::lock_guard<std::mutex> lock(sLock);
    if (!sDev && !sOpenFailed) sOpenFailed = !openDevice(rate);
    if (!sDev) return;
    if (rate != sRate) {  // the game switched rates (48 kHz movies): reopen
        SDL_CloseAudioDevice(sDev);
        sDev = 0;
        if (!openDevice(rate)) {
            sOpenFailed = true;
            return;
        }
    }
    sLR.resize(frames * 2);
    for (uint32_t i = 0; i < frames; i++) {
        sLR[i * 2] = rightLeft[i * 2 + 1];
        sLR[i * 2 + 1] = rightLeft[i * 2];
    }
    mixSpeaker(sLR.data(), frames, rate);
    applySkipGain(sLR.data(), frames, rate);
    if (SDL_GetQueuedAudioSize(sDev) == 0 && !port_is_paused()) sUnderruns++;
    SDL_QueueAudio(sDev, sLR.data(), frames * 4);
}

extern "C" void port_speaker_push(const int16_t* samples, int count) {
    std::lock_guard<std::mutex> lock(sSpkLock);
    for (int i = 0; i < count; i++) {
        if (sSpkWrite - sSpkRead >= 4096) sSpkRead++;
        sSpk[sSpkWrite & 4095] = samples[i];
        sSpkWrite++;
    }
}

extern "C" int port_audio_underruns(void) { return sUnderruns.load(); }

extern "C" int64_t port_audio_queued_ns(void) {
    std::lock_guard<std::mutex> lock(sLock);
    if (!sDev || !sRate) return sOpenFailed ? -1 : 0;
    return (int64_t)(SDL_GetQueuedAudioSize(sDev) / 4) * 1000000000ll / sRate;
}
