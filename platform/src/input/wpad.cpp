// Wii remote (WPAD) and KPAD emulation fed by the port input layer.
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "port/heap_routing.h"
#include "port/input.h"
#include "port/port.h"
#include "revolution/kpad.h"
#include "revolution/wpad.h"

static std::mutex sInputMutex;
static PortPadState sPad[4];
static int sRumble[4];
static u32 sPrevHold[4];
static WPADConnectCallback sConnectCb[4];
static WPADExtensionCallback sExtCb[4];
static int sReportedConnected[4];
static int sReportedExtension[4];

extern "C" void port_input_request_pause(void);
// Buttons of controller 0 pressed since the game last read it: a tap shorter
// than a game step still counts as a press.
static uint32_t sPressed;
// Game steps left of a shake of remote 0 (port_input_shake).  The shake is
// made here, step by step: made per reading of the buttons, it lasted from
// one to sixteen steps, as busy as the render loop happened to be.
static std::atomic<int> sShakeSteps{0};
extern "C" void port_input_shake(int steps) { sShakeSteps.store(steps); }
static bool port_play_replaying();
static void setPad(int chan, const PortPadState* state);

extern "C" void port_input_set(int chan, const PortPadState* state) {
    if (chan < 0 || chan >= 4) {
        return;
    }
    if (chan == 0 && port_play_replaying()) return;  // the recording is the controller
    setPad(chan, state);
}

static void setPad(int chan, const PortPadState* state) {
    std::lock_guard<std::mutex> lk(sInputMutex);
    const uint32_t kPlusMinus = 0x0010 | 0x1000;
    if (chan == 0 && state->connected && (state->buttons & kPlusMinus & ~sPad[0].buttons)) {
        port_input_request_pause();
    }
    if (chan == 0) sPressed |= state->buttons & ~sPad[0].buttons;
    sPad[chan] = *state;
}

extern "C" int port_input_rumble(int chan) { return (chan >= 0 && chan < 4) ? sRumble[chan] : 0; }

extern "C" int port_input_real_a(void) {
    std::lock_guard<std::mutex> lk(sInputMutex);
    return sPad[0].connected && (sPad[0].buttons & 0x0800) ? 1 : 0;
}

// A pause request: each press of + or - on controller 0 (the VR
// controllers' Menu and X), see compat.h.
static std::atomic<int64_t> sPauseRequestAt{0};

extern "C" void port_input_request_pause(void) { sPauseRequestAt.store(port_host_time_ns()); }

extern "C" int port_input_take_pause_request(void) {
    int64_t at = sPauseRequestAt.load();
    if (at == 0 || port_host_time_ns() - at > 1500000000ll) return 0;
    return sPauseRequestAt.compare_exchange_strong(at, 0) ? 1 : 0;
}

extern "C" void port_input_discard_pause_request(void) { sPauseRequestAt.store(0); }

// The camera's turns swapped (the invert_camera setting), see compat.h.
static std::atomic<int> sCameraInverted{0};

extern "C" void port_input_set_camera_inverted(int inverted) { sCameraInverted.store(inverted); }

extern "C" int port_input_camera_inverted(void) { return sCameraInverted.load(); }

// Smooth turning of the game camera (the smooth_turn setting where the
// diorama is not shown), see compat.h.
static std::atomic<float> sCameraTurnPush{0.0f};   // the right stick sideways, -1..1, right positive
static std::atomic<float> sCameraTurnSpeed{0.0f};  // rad/s with the stick pushed all the way; 0: off

extern "C" void port_input_set_camera_turn(float push, float radPerSecond) {
    sCameraTurnPush.store(push);
    sCameraTurnSpeed.store(radPerSecond);
}

extern "C" int port_input_camera_turn_on(void) { return sCameraTurnSpeed.load() > 0.0f; }

extern "C" float port_input_camera_turn(void) {
    float turn = sCameraTurnPush.load() * sCameraTurnSpeed.load() / 60.0f;  // a game frame's worth
    return sCameraInverted.load() ? -turn : turn;
}

static std::atomic<int64_t> sTiltUsedAt{0};
static std::atomic<float> sTiltNeutralPitch{0.0f};

extern "C" void port_input_use_tilt(float neutralPitchDeg) {
    sTiltNeutralPitch.store(neutralPitchDeg);
    sTiltUsedAt.store(port_host_time_ns());
}

// Gravity as the remote's accelerometer reads it, in g.  KPAD's axes: x left,
// y out of the button face, z where the remote points; held level, (0, -1, 0)
// (KPADReset).  The game turns these into its own (WPadAcceleration::update:
// x = -acc.x, y = acc.z, z = -acc.y).  While the game steers by tilt the
// remote is the right controller pitched up by the neutral angle, so holding
// the controller level gives the grip the game asks for; otherwise the remote
// is held level, and aiming the laser never moves it.
#ifdef PORT_SP
// The SP has nothing to tilt: while the game steers by tilt, the d-pad (the
// Nunchuk's stick) leans the remote instead.  The lean follows the d-pad over
// a fraction of a second, so short presses steer a little.  GALAXY_PADTILT=0
// leaves the remote level.
static Vec padTilt(const PortPadState& s, bool starBall) {
    static const bool on = !(getenv("GALAXY_PADTILT") && strcmp(getenv("GALAXY_PADTILT"), "0") == 0);
    static float roll = 0.0f, pitch = 0.0f;  // right and forward positive, degrees
    static int64_t last = 0;
    int64_t now = port_host_time_ns();
    float dt = (float)(now - last) / 1e9f;
    if (dt > 0.25f) {  // a ride starts (or the game stood still): begin level
        roll = pitch = 0.0f;
        dt = 1.0f / 60.0f;
        port_log("input: the d-pad steers by tilt (%s)", !on ? "off" : starBall ? "star ball" : "ray");
    }
    last = now;
    // The star ball rolls at full speed from 25 degrees on
    // (SphereAccelSensorController), the ray turns harder up to well past 90
    // (SurfRay::updateRotate) and doesn't read the pitch.
    float most = starBall ? 26.0f : 110.0f;
    float step = most * dt / 0.2f;  // level to full in 0.2 s
    auto follow = [step](float& v, float to) { v = to > v + step ? v + step : to < v - step ? v - step : to; };
    follow(roll, on ? s.stickX * most : 0.0f);
    follow(pitch, on && starBall ? s.stickY * most : 0.0f);
    const float rad = 3.14159265f / 180.0f;
    float cr = __builtin_cosf(roll * rad), cp = __builtin_cosf(pitch * rad);
    return {__builtin_sinf(roll * rad) * cp, -cr * cp, __builtin_sinf(pitch * rad)};
}
#endif

static Vec remoteGravity(const PortPadState& s) {
    Vec g = {0.0f, -1.0f, 0.0f};
    if (port_host_time_ns() - sTiltUsedAt.load() >= 500000000) {  // 0.5 s
        return g;
    }
    // A controller whose orientation is unknown counts as held level.
    Vec down = s.tilted ? Vec{s.downX, s.downY, s.downZ} : Vec{0.0f, -1.0f, 0.0f};
#ifdef PORT_SP
    if (!s.tilted) down = padTilt(s, sTiltNeutralPitch.load() > 45.0f);
#endif
    float p = sTiltNeutralPitch.load() * (3.14159265f / 180.0f);
    float c = __builtin_cosf(p), sn = __builtin_sinf(p);
    g.x = -down.x;
    g.y = down.y * c - down.z * sn;
    g.z = down.z * c + down.y * sn;
    return g;
}

// ---------------------------------------------------------------------------
// Play recordings, for tests that play the same route every time.
//
// GALAXY_RECORD=<file> writes the controller as the game reads it, once per
// game step, GALAXY_REPLAY=<file> plays it back in place of the real one.
// Steps, not seconds: the game's speed doesn't matter.  Loading and cutscenes
// can take a different number of steps, so a replay lines up again at each
// level's start (S) and each time play, cutscene or talk follow each other
// (k, the kinds of port_skip_context).  The player's position, once a second
// (p), shows how far a replay has drifted.  With PETARI_STAGE a replay starts
// at that level's part of the recording.  Lines:
//   S <galaxy> <scenario>
//   k <kind>
//   i <steps> <buttons> <stick x y> <pointer x y valid> <remote x y z> <gravity x y z>
//   p <x> <y> <z>
// All of it runs on the game thread.
// ---------------------------------------------------------------------------
namespace {

struct PlayStep {
    u32 buttons = 0;
    float v[10] = {0};  // stick, pointer, remote, gravity
    int pointerValid = 0;
    bool operator==(const PlayStep& o) const { return buttons == o.buttons && pointerValid == o.pointerValid && !memcmp(v, o.v, sizeof(v)); }
};
struct PlayEvent {
    char type;  // S k i p
    int n;      // scenario, kind or steps
    PlayStep step;
    float pos[3];
    std::string stage;
};

FILE* sRecord = nullptr;
PlayStep sRecStep;
unsigned sRecCount = 0, sRecFlush = 0;
int sRecKind = -1;

std::vector<PlayEvent> sPlay;
std::atomic<bool> sReplaying{false};
size_t sPlayAt = 0;
int sPlayUsed = 0;     // steps used of the current i line
int sPlayKind = -1, sGameKind = -1;
bool sKindNew = false;
int sPlayWait = 0;     // steps spent waiting for the game to reach a k line
PlayStep sPlayStep;
float sPlayerPos[3] = {0};
bool sPlayerKnown = false;
unsigned sDriftSeen = 0, sDriftFar = 0;
float sDriftMost = 0;

void recordFlushStep() {
    if (!sRecord || !sRecCount) return;
    const float* v = sRecStep.v;
    fprintf(sRecord, "i %u %x %.9g %.9g %.9g %.9g %d %.9g %.9g %.9g %.9g %.9g %.9g\n", sRecCount, sRecStep.buttons, v[0], v[1], v[2], v[3], sRecStep.pointerValid,
            v[4], v[5], v[6], v[7], v[8], v[9]);
    sRecCount = 0;
}

void playInit() {
    static bool done = false;
    if (done) return;
    done = true;
    // Not from the game's heap: the level's heap goes with the level, and the
    // recording went with it (galaxy110).
    PortHostAllocScope hostAlloc;
    if (const char* path = getenv("GALAXY_RECORD")) {
        if (*path) {
            sRecord = fopen(path, "wb");
            port_log("play recording: %s %s", sRecord ? "writing" : "can't write", path);
        }
    }
    const char* path = getenv("GALAXY_REPLAY");
    if (!path || !*path) return;
    FILE* f = fopen(path, "rb");
    char line[512];
    unsigned long long steps = 0;
    while (f && fgets(line, sizeof(line), f)) {
        PlayEvent e{};
        e.type = line[0];
        char name[128];
        float* v = e.step.v;
        bool ok = false;
        if (e.type == 'S') {
            ok = sscanf(line + 1, "%127s %d", name, &e.n) == 2;
            if (ok) e.stage = name;
        } else if (e.type == 'k') {
            ok = sscanf(line + 1, "%d", &e.n) == 1;
        } else if (e.type == 'p') {
            ok = sscanf(line + 1, "%f %f %f", &e.pos[0], &e.pos[1], &e.pos[2]) == 3;
        } else if (e.type == 'i') {
            ok = sscanf(line + 1, "%d %x %f %f %f %f %d %f %f %f %f %f %f", &e.n, &e.step.buttons, &v[0], &v[1], &v[2], &v[3], &e.step.pointerValid, &v[4], &v[5],
                        &v[6], &v[7], &v[8], &v[9]) == 13 &&
                 e.n > 0;
            if (ok) steps += e.n;
        }
        if (ok) sPlay.push_back(std::move(e));
    }
    if (f) fclose(f);
    port_log("play replay: %s, %zu lines, %.1f minutes", path, sPlay.size(), steps / 3600.0);
}

void replayEnd(const char* why) {
    sReplaying = false;
    port_log("play replay: finished (%s); position checked %u times, %u over 300 away, farthest %.0f", why, sDriftSeen, sDriftFar, sDriftMost);
}

// The game's next step from the recording.
bool replayNext(PlayStep& out) {
    if (!sReplaying) return false;
    if (sKindNew) {
        sKindNew = false;
        if (sGameKind != sPlayKind) {
            // The game is ahead of the recording: go to where it got there too.
            int ahead = -sPlayUsed;
            for (size_t j = sPlayAt; j < sPlay.size() && sPlay[j].type != 'S' && ahead < 1800; j++) {
                if (sPlay[j].type == 'i') ahead += sPlay[j].n;
                if (sPlay[j].type != 'k' || sPlay[j].n != sGameKind) continue;
                if (ahead > 2) port_log("play replay: %d steps left out, the game reached kind %d sooner", ahead, sGameKind);
                sPlayAt = j + 1;
                sPlayUsed = 0;
                sPlayWait = 0;
                sPlayKind = sGameKind;
                break;
            }
        }
    }
    while (sPlayAt < sPlay.size()) {
        const PlayEvent& e = sPlay[sPlayAt];
        if (e.type == 'S') break;
        if (e.type == 'i') {
            out = sPlayStep = e.step;
            if (++sPlayUsed >= e.n) sPlayAt++, sPlayUsed = 0;
            return true;
        }
        if (e.type == 'p') {
            if (sPlayerKnown) {
                float dx = e.pos[0] - sPlayerPos[0], dy = e.pos[1] - sPlayerPos[1], dz = e.pos[2] - sPlayerPos[2];
                float d = __builtin_sqrtf(dx * dx + dy * dy + dz * dz);
                if (d > sDriftMost) sDriftMost = d;
                sDriftFar += d > 300.0f;
                if (sDriftSeen++ % 10 == 0) port_log("play replay: %.0f away from the recording", d);
            }
            sPlayAt++;
            continue;
        }
        // k: the game has to get there too, for up to 10 s.
        if (e.n != sGameKind && sPlayWait < 600) {
            if (sPlayWait++ == 0) port_log("play replay: waiting for kind %d (now %d)", e.n, sGameKind);
            out = sPlayStep;
            return true;
        }
        sPlayWait = 0;
        sPlayKind = e.n;
        sPlayAt++;
    }
    replayEnd("end of this level's part");
    return false;
}

void recordStep(const PlayStep& s) {
    if (!sRecord) return;
    if (sRecCount && !(s == sRecStep)) recordFlushStep();
    sRecStep = s;
    sRecCount++;
    if (++sRecFlush % 1800 == 0) fflush(sRecord);
}

}  // namespace

// From GameScene::start.
static std::atomic<bool> sFileSelect{false};
extern "C" int port_in_file_select(void) { return sFileSelect.load(); }

// Whether the level now played was also the one before it (a lost life).
static std::atomic<bool> sStageAgain{false};
extern "C" int port_stage_again(void) { return sStageAgain.load(); }

extern "C" void port_play_stage(const char* stage, int scenario) {
    {
        static char last[64] = "";
        sStageAgain = stage && !strcmp(last, stage);
        snprintf(last, sizeof(last), "%s", stage ? stage : "");
        port_log("level: %s scenario %d%s", last, scenario, sStageAgain ? ", again" : "");
    }
    sFileSelect = !strcmp(stage, "FileSelect");
    playInit();
    sPlayerKnown = false;
    if (sRecord) {
        recordFlushStep();
        fprintf(sRecord, "S %s %d\n", stage, scenario);
        fflush(sRecord);
        sRecKind = -1;
    }
    if (sPlay.empty()) return;
    static bool begun = false;
    if (!begun) {
        // The Observatory on the way to the level under test is no part of it.
        const char* want = getenv("PETARI_STAGE");
        size_t n = strlen(stage);
        if (want && *want && (strncmp(want, stage, n) || (want[n] && want[n] != ':'))) return;
    } else if (!sReplaying) {
        return;
    }
    for (size_t j = sPlayAt; j < sPlay.size(); j++) {
        if (sPlay[j].type != 'S' || sPlay[j].n != scenario || sPlay[j].stage != stage) continue;
        sPlayAt = j + 1;
        sPlayUsed = sPlayWait = 0;
        sPlayKind = sGameKind = -1;
        sKindNew = false;
        sPlayStep = PlayStep{};
        begun = true;
        sReplaying = true;
        port_log("play replay: %s scenario %d, from line %zu", stage, scenario, j);
        return;
    }
    port_log("play replay: %s scenario %d is not in the recording", stage, scenario);
    if (begun) replayEnd("another level");
}

// From GameScene::update: what runs (port_skip_context's kind), and where the
// player is (null: not known).
extern "C" void port_play_update(int kind, const float* pos) {
    if (kind != sGameKind) sGameKind = kind, sKindNew = true;
    if ((sPlayerKnown = pos != nullptr)) memcpy(sPlayerPos, pos, sizeof(sPlayerPos));
    if (!sRecord) return;
    if (kind != sRecKind) {
        recordFlushStep();
        fprintf(sRecord, "k %d\n", kind);
        sRecKind = kind;
    }
    static unsigned updates = 0;
    if (pos && kind == 0 && ++updates % 60 == 0) {
        recordFlushStep();
        fprintf(sRecord, "p %.1f %.1f %.1f\n", pos[0], pos[1], pos[2]);
    }
}

static PortPadState snapshot(int chan) {
    std::lock_guard<std::mutex> lk(sInputMutex);
    return sPad[chan];
}

// Reports connection and Nunchuk changes through the registered callbacks,
// as the Bluetooth stack does.  Runs on the game thread from KPADRead.
static void pollConnection(int chan, const PortPadState& s) {
    if (s.connected != sReportedConnected[chan]) {
        sReportedConnected[chan] = s.connected;
        if (!s.connected) {
            sReportedExtension[chan] = 0;
        }
        if (sConnectCb[chan]) {
            sConnectCb[chan](chan, s.connected ? WPAD_ERR_NONE : WPAD_ERR_NO_CONTROLLER);
        }
    }
    if (s.connected && !sReportedExtension[chan] && sExtCb[chan]) {
        sReportedExtension[chan] = 1;
        sExtCb[chan](chan, WPAD_DEV_FREESTYLE);
    }
}

static bool port_play_replaying() { return sReplaying; }

extern "C" {

// ---------------------------------------------------------------------------
// WPAD
// ---------------------------------------------------------------------------
s32 WPADProbe(s32 chan, u32* type) {
    PortPadState s = snapshot(chan);
    if (!s.connected) {
        if (type) *type = WPAD_DEV_NOT_FOUND;
        return WPAD_ERR_NO_CONTROLLER;
    }
    if (type) *type = WPAD_DEV_FREESTYLE;
    return WPAD_ERR_NONE;
}

void WPADControlMotor(s32 chan, u32 command) {
    if (chan >= 0 && chan < 4) {
        sRumble[chan] = command == WPAD_MOTOR_RUMBLE;
    }
}

s32 WPADControlSpeaker(s32 chan, u32, WPADCallback cb) {
    if (cb) cb(chan, WPAD_ERR_NONE);
    return WPAD_ERR_NONE;
}
// The remote speaker is emulated: the game's speaker PCM is captured at the
// encoder (WENCGetEncodeData) and mixed into the main audio output.
BOOL WPADCanSendStreamData(s32 chan) { return chan == 0 && snapshot(0).connected; }
s32 WPADSendStreamData(s32, void*, u16) { return WPAD_ERR_NONE; }
BOOL WPADIsSpeakerEnabled(s32 chan) { return chan == 0 && snapshot(0).connected; }
u8 WPADGetSpeakerVolume(void) { return 0x60; }
void WPADDisconnect(s32) {}

s32 WPADGetInfoAsync(s32 chan, WPADInfo* info, WPADCallback cb) {
    if (info) {
        memset(info, 0, sizeof(*info));
        info->battery = 4;
        info->led = 1u << chan;
        info->nearempty = 0;
    }
    if (cb) cb(chan, snapshot(chan).connected ? WPAD_ERR_NONE : WPAD_ERR_NO_CONTROLLER);
    return WPAD_ERR_NONE;
}

u8 WPADGetSensorBarPosition(void) { return 0; }  // above the screen
u32 WPADGetWorkMemorySize(void) { return 0x10000; }
void WPADRegisterAllocator(WPADAlloc, WPADFree) {}
void WPADSetAutoSleepTime(u8) {}

WPADConnectCallback WPADSetConnectCallback(s32 chan, WPADConnectCallback cb) {
    WPADConnectCallback old = sConnectCb[chan & 3];
    sConnectCb[chan & 3] = cb;
    return old;
}

WPADExtensionCallback WPADSetExtensionCallback(s32 chan, WPADExtensionCallback cb) {
    WPADExtensionCallback old = sExtCb[chan & 3];
    sExtCb[chan & 3] = cb;
    return old;
}

// ---------------------------------------------------------------------------
// KPAD
// ---------------------------------------------------------------------------
void KPADInit(void) {}
void KPADReset(void) { memset(sPrevHold, 0, sizeof(sPrevHold)); }
void KPADSetAccParam(s32, f32, f32) {}
void KPADSetBtnRepeat(s32, f32, f32) {}
void KPADSetDistParam(s32, f32, f32) {}
void KPADSetHoriParam(s32, f32, f32) {}
void KPADSetPosParam(s32, f32, f32) {}
void KPADSetSensorHeight(s32, f32) {}

s32 KPADRead(s32 chan, KPADStatus samples[], u32 length) {
    if (chan < 0 || chan >= 4 || length == 0) {
        return 0;
    }
    PlayStep play;
    const bool replayed = chan == 0 && replayNext(play);
    if (replayed) {
        PortPadState p{};
        p.connected = 1;
        p.buttons = play.buttons;
        p.stickX = play.v[0], p.stickY = play.v[1];
        p.pointerX = play.v[2], p.pointerY = play.v[3];
        p.pointerValid = play.pointerValid;
        p.pointerDist = 1.5f;
        p.accX = play.v[4], p.accY = play.v[5], p.accZ = play.v[6];
        setPad(0, &p);
    }
    PortPadState s = snapshot(chan);
    if (chan == 0) {
        {
            std::lock_guard<std::mutex> lk(sInputMutex);
            if (!replayed) s.buttons |= sPressed;
            sPressed = 0;
        }
        int left = sShakeSteps.load();
        if (!replayed && left > 0) {
            s.accX = s.accY = (left & 1) ? 2.5f : -2.5f;
            sShakeSteps.compare_exchange_strong(left, left - 1);
        }
    }
    pollConnection(chan, s);
    KPADStatus* k = &samples[0];
    memset(k, 0, sizeof(*k));
    if (!s.connected) {
        k->wpad_err = WPAD_ERR_NO_CONTROLLER;
        k->dev_type = WPAD_DEV_NOT_FOUND;
        sPrevHold[chan] = 0;
        return 0;
    }
    u32 hold = s.buttons & 0xFFFF;
    if (chan == 0) {
        // While a cutscene is skipped the port presses A for the game, and
        // after a skip A reads as released until the player lets go
        // (cutscene_skip.cpp).
        int injected = port_skip_inject_a();
        if (injected >= 0) {
            hold = (hold & ~0x0800u) | (injected ? 0x0800u : 0u);
        }
    }
    k->hold = hold;
    k->trig = hold & ~sPrevHold[chan];
    k->release = sPrevHold[chan] & ~hold;
    sPrevHold[chan] = hold;

    Vec g = remoteGravity(s);
    if (replayed) {
        g = {play.v[7], play.v[8], play.v[9]};
    } else if (chan == 0 && sRecord) {
        play.buttons = s.buttons;
        play.pointerValid = s.pointerValid;
        const float v[10] = {s.stickX, s.stickY, s.pointerX, s.pointerY, s.accX, s.accY, s.accZ, g.x, g.y, g.z};
        memcpy(play.v, v, sizeof(v));
        recordStep(play);
    }
    k->acc.x = g.x + s.accX;
    k->acc.y = g.y + s.accY;
    k->acc.z = g.z + s.accZ;
    k->acc_value = __builtin_sqrtf(k->acc.x * k->acc.x + k->acc.y * k->acc.y + k->acc.z * k->acc.z);
    // The remote's pitch, as KPAD works it out (calc_acc_vertical, unsmoothed).
    float side = __builtin_sqrtf(k->acc.x * k->acc.x + k->acc.y * k->acc.y);
    float len = __builtin_sqrtf(side * side + k->acc.z * k->acc.z);
    k->acc_vertical.x = len > 0.0f ? side / len : 1.0f;
    k->acc_vertical.y = len > 0.0f ? -k->acc.z / len : 0.0f;
    k->pos.x = s.pointerX;
    k->pos.y = s.pointerY;
    k->horizon.x = 1.0f;
    k->horizon.y = 0.0f;
    k->dist = s.pointerDist > 0.0f ? s.pointerDist : 2.0f;
    k->dpd_valid_fg = s.pointerValid ? 2 : 0;
    k->dev_type = WPAD_DEV_FREESTYLE;
    k->wpad_err = WPAD_ERR_NONE;
    k->data_format = WPAD_FMT_FREESTYLE_ACC_DPD;
    auto& fs = k->ex_status.fs;
    fs.stick.x = s.stickX;
    fs.stick.y = s.stickY;
    // The Nunchuk is held level (same axes as the remote's).
    fs.acc.x = s.nunAccX;
    fs.acc.y = s.nunAccY - 1.0f;
    fs.acc.z = s.nunAccZ;
    fs.acc_value = __builtin_sqrtf(fs.acc.x * fs.acc.x + fs.acc.y * fs.acc.y + fs.acc.z * fs.acc.z);
    return 1;
}

}  // extern "C"
