#if defined(__ARM_FEATURE_CRC32)
#ifdef PORT_SP
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <arm_acle.h>
#endif
// GLES 3.2 replay of recorded GX frames.
#include <pthread.h>
#include "gl_renderer.h"

#include <EGL/egl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <string.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gl_shadergen.h"
#include <algorithm>

#include "gpu.h"
#include "port/heap_routing.h"
#include "port/port.h"
extern "C" void port_prof_thread(const char*) __attribute__((weak));

extern "C" void port_headless_write_png(const char* path, const unsigned char* rgba, int w, int h);

extern "C" int64_t port_scene_idle_ns(void);  // cutscene_skip.cpp
extern "C" int port_in_file_select(void);     // wpad.cpp
#ifdef PORT_SP
extern "C" int port_mem_resident_mb(void);      // sp_mem.cpp
extern std::atomic<unsigned> gProgramsKept;     // sp_mem.cpp
#endif
namespace gpu {
#ifdef PORT_SP
// Building a shader keeps a core at full speed for up to half a second, and the
// governor gives it the top clock: short peaks of 3 to 5 C on a charging SP
// (galaxy139, galaxy145).  So while the SP is warm the building thread naps
// inside a build too: a timer counts its CPU time, and every 5 ms of that its
// signal handler sleeps for gBuildNapNs.  Only while that is set, so never with
// one of our locks held.  GALAXY_BUILDNAP=0: off.
static std::atomic<int64_t> gBuildNapNs{0}, gBuildNapped{0};
static void onBuildTick(int) {
    const int64_t nap = gBuildNapNs.load(std::memory_order_relaxed);
    if (nap <= 0) return;
    const int err = errno;
    struct timespec ts = {0, (long)nap};
    nanosleep(&ts, nullptr);
    gBuildNapped.fetch_add(nap, std::memory_order_relaxed);
    errno = err;
}
static bool startBuildNaps() {
    if (getenv("GALAXY_BUILDNAP") && strcmp(getenv("GALAXY_BUILDNAP"), "0") == 0) return false;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = onBuildTick;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGRTMIN + 8, &sa, nullptr);
    clockid_t clk;
    if (pthread_getcpuclockid(pthread_self(), &clk) != 0) return false;
    struct sigevent sev;
    memset(&sev, 0, sizeof(sev));
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGRTMIN + 8;
    sev._sigev_un._tid = (pid_t)syscall(SYS_gettid);  // sigev_notify_thread_id
    timer_t timer;
    if (timer_create(clk, &sev, &timer) != 0) {
        port_log("gl: no timer for naps while building shaders: %s", strerror(errno));
        return false;
    }
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_interval.tv_nsec = its.it_value.tv_nsec = 5000000;
    return timer_settime(timer, 0, &its, nullptr) == 0;
}
#endif
std::atomic<int64_t> gNeededBuildNs{0};  // when a shader the picture waits for was last being built
std::atomic<bool> gSceneHot{false};  // a scene loads or has just begun on a warm SP (sp_main.cpp)
std::atomic<float> gDeviceTemp{0.0f};  // degrees C, 0 = unknown (sp_main.cpp)

int gDebugStopAfterDraws = debugEnv("PETARI_GLSTOP") ? atoi(debugEnv("PETARI_GLSTOP")) : -1;

// ---------------------------------------------------------------------------
// Deferred GL deletes (texture images die on whichever thread drops them)
// ---------------------------------------------------------------------------
static std::mutex sDeleteLock;
static std::vector<GLuint> sDeleteTextures, sDeleteBuffers;

void queueGlBufferDelete(uint32_t buf) {
    if (buf) {
        std::lock_guard<std::mutex> lock(sDeleteLock);
        sDeleteBuffers.push_back(buf);
    }
}

// GALAXY_MESHARENA=1: the static meshes share a few large buffers, so one
// follows another without binding buffers again (each draw had its own two).
// Space is handed out once per arena; an arena goes when its last mesh does.
struct MeshArena {
    GLuint vbo = 0, ibo = 0;
    u32 vtxUsed = 0, idxUsed = 0;
    u32 live = 0;
};
static std::vector<MeshArena> sArenas;       // render thread; index + 1 = StaticMesh::arena
static std::vector<uint32_t> sArenaReleases;  // under sDeleteLock
static constexpr u32 kArenaVtxBytes = 4u << 20, kArenaIdxBytes = 1u << 20;

void queueArenaRelease(uint32_t arena) {
    std::lock_guard<std::mutex> lock(sDeleteLock);
    sArenaReleases.push_back(arena);
}

static bool meshArena() {
    static const bool on = debugEnv("GALAXY_MESHARENA") && strcmp(debugEnv("GALAXY_MESHARENA"), "1") == 0;
    return on;
}

// Copies a mesh into an arena; false: it keeps buffers of its own.
static bool arenaUpload(const StaticMesh& m, u32 strideBytes) {
    const u32 vtxBytes = (u32)(m.words.size() * 4), idxBytes = ((u32)(m.indices.size() * 2) + 3) & ~3u;
    if (!strideBytes || !vtxBytes || !idxBytes || vtxBytes + strideBytes > kArenaVtxBytes / 2 || idxBytes > kArenaIdxBytes / 2) return false;
    u32 at = 0, slot = ~0u, free = ~0u;
    for (u32 i = 0; i < sArenas.size(); i++) {
        MeshArena& a = sArenas[i];
        if (!a.vbo) {
            free = i;
            continue;
        }
        at = (a.vtxUsed + strideBytes - 1) / strideBytes * strideBytes;
        if (at + vtxBytes <= kArenaVtxBytes && a.idxUsed + idxBytes <= kArenaIdxBytes) {
            slot = i;
            break;
        }
    }
    if (slot == ~0u) {
        slot = free;
        if (slot == ~0u) {
            slot = (u32)sArenas.size();
            sArenas.emplace_back();
        }
        MeshArena& a = sArenas[slot];
        a = MeshArena();
        glGenBuffers(1, &a.vbo);
        glGenBuffers(1, &a.ibo);
        glBindBuffer(GL_ARRAY_BUFFER, a.vbo);
        glBufferData(GL_ARRAY_BUFFER, kArenaVtxBytes, nullptr, GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, a.ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, kArenaIdxBytes, nullptr, GL_STATIC_DRAW);
        at = 0;
        port_log("gl: mesh arena %u made", slot + 1);
    }
    MeshArena& a = sArenas[slot];
    // No draw has used these ranges yet: no need to wait for the GPU.
    const GLbitfield bits = GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT;
    glBindBuffer(GL_ARRAY_BUFFER, a.vbo);
    void* v = glMapBufferRange(GL_ARRAY_BUFFER, at, vtxBytes, bits);
    if (!v) return false;
    memcpy(v, m.words.data(), vtxBytes);
    bool ok = glUnmapBuffer(GL_ARRAY_BUFFER) == GL_TRUE;
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, a.ibo);
    void* x = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, a.idxUsed, idxBytes, bits);
    if (!x) return false;
    memcpy(x, m.indices.data(), m.indices.size() * 2);
    ok = glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER) == GL_TRUE && ok;
    if (!ok) return false;
    m.vbo = a.vbo;
    m.ibo = a.ibo;
    m.arena = slot + 1;
    m.baseVertex = at / strideBytes;
    m.idxByte = a.idxUsed;
    a.vtxUsed = at + vtxBytes;
    a.idxUsed += idxBytes;
    a.live++;
    return true;
}

// GALAXY_STATICGEO=<KB>: display lists of at least this many KB of vertices
// that stopped changing stay on the GPU (StaticMesh).  galaxy51: 51 lists of
// 16 KB and up are 3.5 of Honeyhive's 6 MB of vertices a frame.  Default 4 on
// the SP, 0 turns it off (galaxy52, 8 against 0: upload 8.1 / 18.7 ms in
// Honeyhive, 7.0 / 22.0 in the Observatory, 5.2 / 12.0 in Good Egg; galaxy55,
// 4 against 8: less work in all four levels, 2 no better).
uint32_t staticGeoKB() {
#ifdef PORT_SP
    static const uint32_t kb = debugEnv("GALAXY_STATICGEO") ? (uint32_t)atoi(debugEnv("GALAXY_STATICGEO")) : 4;
    return kb;
#else
    return 0;
#endif
}

// GALAXY_MESHCHUNK=1 (test, SP): a static mesh is drawn in the pieces that are
// in view, instead of whole as soon as any of it is.  2: only count them.
uint32_t meshChunks() {
#ifdef PORT_SP
    static const uint32_t on = debugEnv("GALAXY_MESHCHUNK") ? (uint32_t)atoi(debugEnv("GALAXY_MESHCHUNK")) : 0;
    return on;
#else
    return 0;  // the VR camera sees more than the game's
#endif
}

// GALAXY_ALPHASKIP=1 (test, SP): an alpha test every pixel of a draw is sure
// to pass is left out of its shader.  A shader that may discard costs the GPU
// its early depth write and the hiding of covered pixels (galaxy99,
// CannonFleet: 20.3 pictures a second, 28.0 without any alpha test).
// 2: only count them.
static int alphaSkip() {
#ifdef PORT_SP
    static const int on = debugEnv("GALAXY_ALPHASKIP") ? atoi(debugEnv("GALAXY_ALPHASKIP")) : 0;
    return on;
#else
    return 0;
#endif
}

void queueGlTextureDelete(uint32_t tex) {
    if (tex) {
        std::lock_guard<std::mutex> lock(sDeleteLock);
        sDeleteTextures.push_back(tex);
    }
}

TexImage::~TexImage() {
    queueGlTextureDelete(glTex);
}

static void flushDeletes() {
    std::vector<GLuint> list, buffers;
    std::vector<uint32_t> arenas;
    {
        std::lock_guard<std::mutex> lock(sDeleteLock);
        list.swap(sDeleteTextures);
        buffers.swap(sDeleteBuffers);
        arenas.swap(sArenaReleases);
    }
    for (uint32_t id : arenas) {
        MeshArena& a = sArenas[id - 1];
        if (--a.live) continue;
        glDeleteBuffers(1, &a.vbo);
        glDeleteBuffers(1, &a.ibo);
        a = MeshArena();
    }
    if (!buffers.empty()) {
        glDeleteBuffers((GLsizei)buffers.size(), buffers.data());
    }
    if (!list.empty()) {
        glDeleteTextures((GLsizei)list.size(), list.data());
    }
}

namespace {

inline float bitsToFloat(u32 v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}

void rgba8ToVec(u32 c, float* out) {  // R in the high byte
    out[0] = ((c >> 24) & 255) / 255.0f;
    out[1] = ((c >> 16) & 255) / 255.0f;
    out[2] = ((c >> 8) & 255) / 255.0f;
    out[3] = (c & 255) / 255.0f;
}

inline float s11(u32 v) {
    int x = (int)(v & 0x7FF);
    if (x & 0x400) x -= 0x800;
    return x / 255.0f;
}

GLuint compileShader(GLenum type, const std::string& src) {
    GLuint s = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        port_log("gl: %s shader compile failed: %s", type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        // Dump the source in chunks (logcat lines are limited).
        for (size_t i = 0; i < src.size(); i += 900) {
            port_log("gl: src: %s", src.substr(i, 900).c_str());
        }
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint linkProgram(GLuint vs, GLuint fs) {
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glLinkProgram(p);
    // Attached, they live as long as the program, deleted or not.
    glDetachShader(p, vs);
    glDetachShader(p, fs);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        port_log("gl: program link failed: %s", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

// Uniform/vertex data uploaded once per prepared frame.
struct ByteBuffer {
    std::vector<u8> data;
    size_t push(const void* p, size_t n, size_t align) {
        size_t off = (data.size() + align - 1) & ~(align - 1);
        data.resize(off + n);
        memcpy(data.data() + off, p, n);
        return off;
    }
};

enum ItemType : u8 { IT_DRAW, IT_COPY, IT_MARKER };

// IT_DRAW is a batch: consecutive GX draws with identical GL state, drawn
// with one glDrawElements.  Per-draw transforms and constants are reached
// through each vertex's draw record.
struct Item {
    ItemType type;
    // Batch
    u32 uid;           // index into Prepared::uids
    GLuint program;    // resolved by the render thread
    GLenum prim;       // GL_TRIANGLES, GL_LINES or GL_POINTS
    u8 lineSize;       // GL_LINES: width in 1/6 pixel of the native EFB
    u8 useVr, hud;
    u8 player;         // between the player markers (SpaceWarp stencil tag)
    u8 sky;            // a 3D draw between the sky markers (VR: drawn round the eye, at the far plane)
    u32 flags;
    u32 firstWord;     // first vertex, as a word offset into the frame's vertex data
    u32 endWord;       // end of the last merged draw's vertices
    u32 firstOrdinal;  // first vertex ordinal (record index stream)
    u32 idxOffset, idxCount;
    u32 draws;         // GX draws in the batch
    const StaticMesh* mesh;  // drawn from the GPU's own copy (held by the frame), else null
    u32 run, runs;     // the mesh's pieces to draw, in Prepared::meshRuns (none: all of it)
    u32 texMask;       // texture units the program samples
    // GL state
    u8 blend, colorMask, depthTest, depthWrite, cull, dstAlpha;
    GLenum srcRGB, dstRGB, eq, depthFunc, cullFace;
    float dstAlphaValue;
    float vp[4];  // x, y, w, h in native EFB coordinates (top-left origin)
    int sc[4];    // scissor left, top, right, bottom (native EFB)
    u32 tex[8];   // TexImage index, or 0x80000000 | EFB copy address >> 5; ~0u unused
    u32 texMode0[8], texMode1[8];
    // Copy: BP 0x49..0x52 values plus PE state at that point.
    u32 copy[10];
    u32 copyPixFmt, copyCmode, copyZmode;
    u32 marker;
    u32 pix;      // pixUniforms(): the batch's pixel state, an index into Prepared::states
    bool pixDiffers;  // pixMixed(): its draws have different ones
    u8 fill;      // a quad that only clears (fillQuad()): 1 colour as masked, 2 depth
    float fillColor[4], fillZ;
};

bool sameBatchState(const Item& a, const Item& b) {
    if (a.pix != b.pix && !pixMixed()) return false;
    if (a.uid != b.uid || a.prim != b.prim || a.lineSize != b.lineSize || a.useVr != b.useVr || a.hud != b.hud || a.player != b.player || a.flags != b.flags) return false;
    if (a.blend != b.blend || a.colorMask != b.colorMask || a.depthTest != b.depthTest || a.depthWrite != b.depthWrite || a.cull != b.cull ||
        a.dstAlpha != b.dstAlpha)
        return false;
    if ((a.blend || a.dstAlpha) && (a.srcRGB != b.srcRGB || a.dstRGB != b.dstRGB || a.eq != b.eq)) return false;
    if (a.dstAlpha && a.dstAlphaValue != b.dstAlphaValue) return false;
    if (a.depthTest && a.depthFunc != b.depthFunc) return false;
    if (a.cull && a.cullFace != b.cullFace) return false;
    if (memcmp(a.vp, b.vp, sizeof(a.vp)) != 0 || memcmp(a.sc, b.sc, sizeof(a.sc)) != 0) return false;
    if (a.texMask != b.texMask) return false;
    for (int t = 0; t < 8; t++) {
        if ((a.texMask & (1u << t)) && (a.tex[t] != b.tex[t] || a.texMode0[t] != b.texMode0[t] || a.texMode1[t] != b.texMode1[t])) return false;
    }
    return true;
}

// Texture units read by the TEV stages and indirect stages.
u32 usedTexUnits(const u32* bp) {
    u32 gen = bp[0x00];
    u32 stages = ((gen >> 10) & 15) + 1, ind = (gen >> 16) & 7;
    u32 mask = 0;
    for (u32 st = 0; st < stages; st++) {
        u32 order = (bp[0x28 + st / 2] >> ((st & 1) * 12)) & 0xFFF;
        if ((order >> 6) & 1) mask |= 1u << (order & 7);
    }
    for (u32 st = 0; st < ind; st++) mask |= 1u << ((bp[0x27] >> (st * 6)) & 7);
    return mask;
}

u64 hashWords(const u32* w, size_t n) {
#if defined(__ARM_FEATURE_CRC32)
    // CRC32 instructions on two lanes: the serial multiply chain below was
    // most of addState's ~19% of the gx-prepare thread (galaxy36 profile).
    uint32_t a = 0x9E3779B9u, b = 0x85EBCA6Bu;
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        u64 v0, v1;
        memcpy(&v0, w + i, 8);
        memcpy(&v1, w + i + 2, 8);
        a = __crc32cd(a, v0);
        b = __crc32cd(b, v1);
    }
    for (; i < n; i++) a = __crc32cw(a, w[i]);
    return ((u64)a << 32 | b) ^ ((u64)n * 0x9E3779B97F4A7C15ull);
#else
    u64 h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ w[i]) * 1099511628211ull;
    return h;
#endif
}

struct CopyTex {
    GLuint tex = 0, fbo = 0;
    int w = 0, h = 0;
    u64 frame = 0;  // frame whose replay last wrote it
};

// EFB copies land in textures keyed like texture memory: by destination
// address, one set per render slot (flat view, left eye, right eye), so a
// texture read before this frame's copy to its address still holds the
// previous frame's copy of the same view, as on the console.  The EFB->XFB
// copy (flat view only) has a key of its own.
inline u64 copyKey(u32 slot, u32 addr) { return ((u64)slot << 32) | (addr >> 5); }
const u64 kXfbCopyKey = ~0ull;

// Neighbouring pieces of a static mesh, drawn together.
struct MeshRun {
    u32 first, count, minVertex, maxVertex;
};

}  // namespace

// A frame turned into batches and shader data (gl_shadergen.h).  Built from
// a recording on any thread; uploaded and replayed by the render thread.
struct Prepared {
    std::shared_ptr<const Frame> frame;
    u64 number = 0;
    std::vector<Item> items;
    std::vector<ShaderUid> uids;
    std::vector<GLuint> cutProgs;  // cutaway variants of uids' programs, 0 until resolved
    std::vector<float> rows;    // vec4 matrix rows
    std::vector<u32> recs;      // kRecWords per draw record
    std::vector<float> states;  // vec4 light / projection / pixel states
    std::vector<u32> vtxRec;    // draw record per vertex ordinal
    std::vector<u32> indices;
    std::vector<MeshRun> meshRuns;
    CameraInfo cam;
    u32 clearAR = 0, clearGB = 0, clearZ = 0xFFFFFF;
    u32 nativeW = 640, nativeH = 456;
    // Off-thread upload (SP): the frame-buffer slot and mapping generation
    // the worker copied this frame's arrays into (-1: not copied), and the
    // byte offsets of the data arrays in that slot's unpack buffer.
    int mappedSlot = -1;
    u64 mappedGen = 0;
    size_t pboOff[4] = {};
};

void logItems(const Prepared& p);

// Replays a recording's register writes to build a Prepared.
struct Builder {
    std::vector<Item> items;
    std::vector<ShaderUid> uids;
    std::vector<float> rows, states;
    std::vector<u32> recs, vtxRec, indices;
    std::vector<MeshRun> meshRuns;
    CameraInfo cam;
    u32 clearAR = 0, clearGB = 0, clearZ = 0xFFFFFF;
    u32 nativeW = 640, nativeH = 456;
    BufferTrim trimItems, trimRows, trimRecs, trimStates, trimVtxRec, trimIndices;

    // Shadows of the GPU registers.
    u32 bp[256];
    u32 tevReg[8], tevKonst[8];
    u32 xfRegs[256];
    float xfMem[0x1000];
    u32 boundTex[8];
    bool inHud = false;
    bool inSky = false;     // between sky markers: drawn around the game camera
    bool inPlayer = false;  // between player markers
    bool inPointer = false; // between pointer markers: the pointer's 2D cursor
    // The shader key of the last draw, reused while nothing it depends on
    // changed (hashing a key for each of ~40,000 draws was most of the
    // preparation time).
    bool uidDirty = true;
    // Rows of the post matrices that are (0, 0, 1, 0) or (0, 0, 0, 1): as a
    // matrix's third row they keep a coordinate's q at 1 (affineKeys()).
    u64 postOnes = 0;
    void findPostOnes(u32 lo, u32 hi) {
        for (u32 r = lo; r < hi && r < 64; r++) {
            const float* m = xfMem + 0x500 + r * 4;
            bool one = m[0] == 0.0f && m[1] == 0.0f && ((m[2] == 1.0f && m[3] == 0.0f) || (m[2] == 0.0f && m[3] == 1.0f));
            if (one != ((postOnes >> r) & 1)) {
                postOnes ^= 1ull << r;
                uidDirty = true;
            }
        }
    }
    u32 texGens = 0, texGensPlain = 0, texGensPost = 0;  // of draws worked out in full, since the last log line
    u32 biasMaps = 0;  // bit n: texture map n has a LOD bias that matters
    u32 lastUid = 0, lastUidFlags = ~0u;
    bool lastUidHud = false;
    // Draws in a row with no command in between (the strips of a model's
    // display list) share all state: a draw after one of the same format
    // joins its batch without the state being worked out again.
    bool drawStateDirty = true;
    bool lastDrawReusable = false;  // not with a shader key per draw
    u32 lastDrawFlags = 0, lastDrawRec = 0, lastDrawPix = 0;
    GLenum lastDrawPrim = 0;

    std::unordered_map<u64, std::vector<u32>> stateIndex;  // content hash -> bases
    std::unordered_map<ShaderUid, u32, ShaderUidHash> uidIndex;
    // Snapshot bases in rows[] of each 3-row matrix slot (~0u: changed since).
    u32 posSlot[22], nrmSlot[11], postSlot[64];
    u32 lightBase = ~0u, projBase = ~0u, pixBase = ~0u;

    void build(std::shared_ptr<const Frame> frame, Prepared& out);
    u32 screenTexGens(const Item& it, const u32* vx, const ShaderUid& uid);
    u32 outside(const float* m, const float* p) const;
    // Rows giving clip x, y and w of a position, per matrix slot (offScreen()).
    float clipRows[22][12];
    bool clipValid[22] = {};
    const float* clipFor(u32 slot);
    bool offScreen(const StaticMesh* mesh, const u32* vx, u32 flags, u32 count);
    bool boxesOffScreen(const StaticMesh::Bounds* boxes, size_t n);
    void meshParts(Item& it, const StaticMesh& mesh);
    bool alphaAlwaysPasses(const ShaderUid& uid, const Frame& f, const StaticMesh* mesh, bool* byVertex);
    u32 alphaTests = 0, alphaPass = 0;  // since the last log line: opaque draws with an alpha test, those sure to pass it
    std::unordered_set<u64> alphaTold;
    u32 chunkMeshes = 0, chunkRuns = 0;       // since the last log line: meshes in pieces, draws made of them,
    u64 chunkTris = 0, chunkTrisHidden = 0;   // their triangles, and those out of view
    u32 culledDraws = 0, culledVerts = 0, culledMeshes = 0, reusedMeshes = 0, cullFrames = 0;  // since the last log line
    u32 uidFor(const ShaderUid& uid);
    // pixUniforms(): the pixel state with what the shader doesn't read left
    // out, so draws that differ only there still share a batch.
    u32 pixelStateFor(u32 uid);
    PixelState pix;
    bool pixDirty = true;
    u32 pixSerial = 0;  // counts pixel states
    struct PixUsed;
    struct PixLast {
        u32 serial = ~0u, base = 0;
        const PixUsed* used = nullptr;
    };
    std::vector<PixLast> pixLast;  // by uid, this frame: the serial only grows, so the last one is all that can match
    struct PixUsed {
        u8 comps[kPixelRows];
    };
    std::unordered_map<ShaderUid, PixUsed, ShaderUidHash> pixUsed;  // kept between frames
    u32 sameWrites = 0, fullDraws = 0;  // state writes that changed nothing, draws worked out in full
    u32 mixedBatches = 0, pixSplits = 0;  // batches begun for another pixel state alone
    u32 appendRows(const float* src, int n, int stride);
    u32 addState(const float* data, size_t vec4s);
    void invalidateXf(u32 a0, u32 a1);
    u32 drawRecord(bool useVr, bool sky, bool pointer, bool dualTex, u32 numTexGens, u32 pix);
    void appendIndices(u32 kind, u32 base, u32 count);
    void fillLights(LightState& b);
    void fillProj(ProjState& b);
    void fillPix(PixelState& b);
    void fillQuad(Item& it, const ShaderUid& uid, const Frame& f, u32 kind, const u32* vx, u32 flags, u32 count);
};

static std::string sShaderCachePath;

struct Renderer::Impl {
    bool ready = false;
    // Programs by shader key (0: failed to build), shared with the compile
    // thread; guarded by progLock.
    std::mutex progLock;
    std::unordered_map<ShaderUid, GLuint, ShaderUidHash> programs;
#ifdef PORT_SP
    // Programs of the cache file nothing has drawn with yet: their binary
    // (about 20 KB) instead of a live program (several times that).  Made
    // by the render thread when first asked for.  GALAXY_PROGLAZY=0: all
    // are made at the start.
    struct Dormant {
        const u8* ready = nullptr;  // its place in shaders-ready.bin, or null: bin
        u32 readyLen = 0;
        GLenum format = 0;
        std::vector<u8> bin;
    };
    std::unordered_map<ShaderUid, Dormant, ShaderUidHash> dormant;
    GLuint wake(const ShaderUid& uid);  // progLock held; 0: none
    void loadReadyShaders();
    // Back to a binary: programs no picture used for a minute, once more
    // than GALAXY_PROGKEEP (700, 0: never) are live.  Render thread only.
    std::unordered_map<GLuint, u64> progSeen;  // the upload that last used it
    std::vector<std::pair<ShaderUid, GLuint>> restList;
    u64 uploads = 0;
    void restPrograms();
#endif
    std::unordered_set<ShaderUid, ShaderUidHash> pendingPrograms;
    std::unordered_set<ShaderUid, ShaderUidHash> soonPrograms;    // a first start needs them in its first minutes (written before the first build is queued)
    std::unordered_set<ShaderUid, ShaderUidHash> neededPrograms;  // asked for by a frame: moved to the front once
    std::deque<ShaderUid> compileQueue;
    std::condition_variable compileCv;
    std::thread compiler;
    FILE* cacheOut = nullptr;
    // Cached programs whose code the generator now writes differently: the
    // compile thread rebuilds them as soon as it starts (during the title
    // screen) rather than when a scene first needs them.
    std::vector<ShaderUid> staleUids;
    std::unordered_map<u32, GLuint> vaos;
    std::unordered_map<u64, GLuint> samplers;
    std::unordered_map<u64, CopyTex> copies;  // by copyKey()
    u32 copySlot = 0;                          // of the render in progress
    // Buffers of the current frame (one of frameBufs).
    GLuint vbo = 0, recVbo = 0, ibo = 0, eyeUbo = 0;
    // The per-render camera block rotates through a few buffers, so writing
    // it never waits for the GPU to finish the renders before.
    GLuint eyeUbos[8] = {};
    int eyeUboNext = 0;
    GLuint rowBuf = 0, recBuf = 0, stateBuf = 0;
    // Each frame's data goes into the next of three buffer sets, which the
    // GPU finished drawing from frames ago: refilling buffers still in use
    // made the driver wait for the GPU (up to 15 ms per frame at 120 Hz).
    struct FrameBuffers {
        GLuint buf[6] = {};    // vbo, recVbo, ibo, rowBuf, recBuf, stateBuf
        size_t cap[6] = {};    // bytes allocated
#ifdef PORT_SP
        GLuint tex[4] = {};    // rows, recs, states, vtxRec as 2D textures (gl_shadergen.cpp: kDataTexDecls)
        int texRows[4] = {};   // texel rows allocated
#endif
    };
    FrameBuffers frameBufs[3];
#ifdef PORT_SP
    // Off-thread upload (GALAXY_WORKERUPLOAD=1, off by default): the render thread
    // maps the next slot's vertex, index and unpack buffers; the worker
    // copies a built frame's arrays into them (~11 ms a picture of the
    // render thread's 17, galaxy43); the render thread only unmaps.
    // Guarded by workLock.
    struct MapSlot {
        int slot = -1;  // frameBufs index mapped, -1: none
        u64 gen = 0;
        void* ptr[3] = {};  // vbo, ibo, pbo
        size_t cap[3] = {};
        bool taken = false;  // the worker used it for a frame
        bool copying = false;  // the worker is writing into it
    } mapSlot;
    std::condition_variable mapCv;  // copying ended
    u64 mapGen = 0;
    size_t lastBytes[3] = {};  // sizes of the last frame, to size mappings
    void mapNextSlot();
    void unmapSlot();
#endif
#ifdef PORT_SP
    GLuint dataTex[4] = {};  // of the current frame
    // Without vertex-stage storage buffers (Mali-G31): `count` texels of `texelBytes` each into data texture k,
    // kDataTexWidth texels a row, the last row partly filled.
    static const int kDataTexWidth = 2048;
    void putDataTex(FrameBuffers& fb, int k, GLenum internal, GLenum format, GLenum type, const void* data, size_t count,
                    size_t texelBytes) {
        int rowsNeeded = (int)((count + kDataTexWidth - 1) / kDataTexWidth);
        if (rowsNeeded < 1) rowsNeeded = 1;
        glActiveTexture(GL_TEXTURE12 + k);
        glBindTexture(GL_TEXTURE_2D, fb.tex[k]);
        if (rowsNeeded > fb.texRows[k]) {
            fb.texRows[k] = rowsNeeded + rowsNeeded / 4 + 1;
            glTexImage2D(GL_TEXTURE_2D, 0, internal, kDataTexWidth, fb.texRows[k], 0, format, type, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        }
        if (!count) return;
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        size_t full = count / kDataTexWidth;
        if (full) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, kDataTexWidth, (GLsizei)full, format, type, data);
        }
        size_t rest = count - full * kDataTexWidth;
        if (rest) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)full, (GLsizei)rest, 1, format, type,
                            (const char*)data + full * kDataTexWidth * texelBytes);
        }
    }
#endif
    int frameBufNext = 0;
    GLuint copyProgram = 0, copyVao = 0;
    GLuint fillProgram = 0;  // fastClear() == 2
    GLint fillZLoc = -1, fillColorLoc = -1;
    GLuint silhouetteProgram = 0;  // copyCut() & 1; 0 without framebuffer fetch
    EfbTarget shadowTarget;        // copyCut() & 2: the shadow shape's own corner
    GLint copyRectLoc = -1, copyModeLoc = -1, copyDepthLoc = -1;

    // The frame being replayed.
    std::unique_ptr<Prepared> cur;
    Builder syncBuilder;  // setFrame()

    // Background preparation (update()).
    std::thread worker;
    std::mutex workLock;
    std::condition_variable workCv;
    std::shared_ptr<const Frame> wanted;  // newest frame to build
    std::unique_ptr<Prepared> built;      // finished, not yet uploaded
    std::unique_ptr<Prepared> spare;      // recycled storage
    u64 lastRequested = 0;
    Builder workerBuilder;

    void init();
    // The program for `uid`: built now if `sync`, otherwise queued for the
    // compile thread (returns 0 until it is ready).
    GLuint program(const ShaderUid& uid, bool sync);
    GLuint buildProgram(const ShaderUid& uid);
    static void generateSources(const ShaderUid& uid, std::string* vs, std::string* fs);
    static u64 sourceHash(const ShaderUid& uid);
    void loadShaderCache();
    void storeBinary(const ShaderUid& uid, GLuint prog);
    void startCompiler();
    std::unordered_map<GLuint, GLint> ordinalLocs;
    GLint firstOrdinalLoc(GLuint prog) {
        auto it = ordinalLocs.find(prog);
        if (it != ordinalLocs.end()) return it->second;
        GLint loc = glGetUniformLocation(prog, "u_firstOrdinal");
        ordinalLocs[prog] = loc;
        return loc;
    }
    // meshUniforms(): where a program takes its mesh's matrices and lights,
    // and what each entry is (none: not the mesh variant).
    struct MeshUniforms {
        GLint loc = -1;
        std::vector<MeshSlot> slots;
    };
    std::unordered_map<GLuint, MeshUniforms> meshUniformSets;
    bool setMeshUniforms(GLuint prog, const ShaderUid& uid, u32 rec, u32* pixBase);
    // pixUniforms(): a program's pixel state uniforms, and what each holds.
    static constexpr int kPixRows = 26;
    struct PixUniforms {
        int count = 0;
        struct Row {
            GLint loc;
            u8 row, wrap;  // wrap: 1 colour, 2 alpha, to 8 bits
            bool set;
            float v[4];
        } rows[kPixRows];
    };
    std::unordered_map<GLuint, PixUniforms> pixUniformSets;
    void setPixUniforms(GLuint prog, const ShaderUid& uid, const float* state, size_t vec4s);
    GLuint vao(u32 flags);
    GLuint sampler(u32 mode0, u32 mode1, u32 levels);
    static constexpr u32 kAutoMips = 0xFFFF;
    void upload(Prepared& p, bool syncPrograms);
    void workerMain();
    void requestLatest();
    void execute(EfbTarget& efb, const EyeView* eye, EfbTarget* hud, HudMode hudMode, Renderer& r);
    // A copy whose part of the screen was drawn in a target of its own:
    // taken from there, at that size (or smaller), and clearing nothing.
    struct CopyFrom {
        GLuint color;
        int width, height;
    };
    void doCopy(const Item& it, EfbTarget& src, Renderer& r, bool vr, const CopyFrom* from = nullptr);
    std::vector<EfbTarget> glowTargets;  // copyCut() & 16: the glow's sources, with the depth of the screen they belong to
    std::vector<EfbTarget> bloomTiles;  // copyCut() & 8: the parts of the screen the glow is blurred in
    CopyTex& copyTex(u64 key, int w, int h);
    void evictCopies();
    std::unordered_map<u64, CopyTex>::iterator findCopy(u32 addr, bool kept);
    void copyShadowShape(const Item& it);
    bool snapshotTaken = false;    // the last execute() filled eye->depthSnapshot
    int hudDraws = 0;              // draws the last execute() sent to the HUD target
    bool dumpingCopies = false;    // PETARI_COPYDUMP, this replay
    u64 copyDumpFrame = ~0ull;     // last frame dumped
};

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------
// GALAXY_COPYCUT (SP, bit mask, default 7 = all, 0 = off): screen copies in the middle of a
// frame that can go.  Each one makes a tiled GPU write its tiles out and read
// them back (galaxy69gpu: all copies together 5 ms a picture in the Observatory).
//   1: the silhouette fill reads alpha from the tile, not from a copy;
//   2: the player's shadow shape is drawn in a small target of its own
//      before the frame's main pass;
//   4: the copy for refracting surfaces is left out while nothing reads it;
//   8 (test): the glow's blur steps run in small targets of their own, not in
//      parts of the screen (nine copies a picture where the glow is on);
//   16 (test, with 8): the glow's sources are drawn in a colour target of
//      their own with the screen's depth.  The screen stays where it is, so
//      it needs no copy, no black fill and no drawing back, and the sources
//      are copied at the quarter size their first use has.
static int fastClear();
static int copyCut() {
#ifdef PORT_SP
    static const int bits = debugEnv("GALAXY_COPYCUT") ? atoi(debugEnv("GALAXY_COPYCUT")) : 31;  // (7 -> 31, galaxy101: 23.3 -> 27.4 pictures a second in OceanPhantomCave)
    return bits;
#else
    return 0;
#endif
}

static const char* kFillVs = R"(#version 320 es
precision highp float;
uniform float u_z;
void main() {
    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, u_z, 1.0);
}
)";
static const char* kFillFs = R"(#version 320 es
precision mediump float;
uniform vec4 u_color;
out vec4 o;
void main() { o = u_color; }
)";

static const char* kCopyVs = R"(#version 320 es
precision highp float;
uniform vec4 u_rect;  // src rect in target UV: x0, y0, x1, y1
out vec2 v_uv;
void main() {
    vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
    // Texture rows run top-down like texture memory (row 0 = top of the
    // copied rectangle); the EFB is stored bottom-up.
    v_uv = mix(u_rect.xy, u_rect.zw, vec2(p.x, 1.0 - p.y));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

static const char* kCopyFs = R"(#version 320 es
precision highp float;
layout(binding = 0) uniform sampler2D s_color;
layout(binding = 1) uniform sampler2D s_depth;
uniform int u_mode;
in vec2 v_uv;
out vec4 o;
void main() {
    vec4 c = texture(s_color, v_uv);
    float y = dot(c.rgb, vec3(0.257, 0.504, 0.098)) + 16.0 / 255.0;
    if (u_mode == 0) o = c;                              // RGBA8 / RGB5A3
    else if (u_mode == 1) o = vec4(c.rgb, 1.0);          // RGB565
    else if (u_mode == 2) o = vec4(y);                   // I4/I8
    else if (u_mode == 3) o = vec4(y, y, y, c.a);        // IA4/IA8
    else if (u_mode == 4) o = vec4(c.r);                 // R4/R8
    else if (u_mode == 5) o = vec4(c.r, c.r, c.r, c.a);  // RA4/RA8
    else if (u_mode == 6) o = vec4(c.a);                 // A8
    else if (u_mode == 7) o = vec4(c.g);                 // G8
    else if (u_mode == 8) o = vec4(c.b);                 // B8
    else if (u_mode == 9) o = vec4(c.g, c.g, c.g, c.r);  // RG8
    else if (u_mode == 10) o = vec4(c.b, c.b, c.b, c.g); // GB8
    else {                                               // Z copies
        float z = texture(s_depth, v_uv).r;
        o = vec4(z, fract(z * 256.0), fract(z * 65536.0), z);
    }
}
)";

void Renderer::Impl::init() {
    for (FrameBuffers& fb : frameBufs) {
        glGenBuffers(6, fb.buf);
#ifdef PORT_SP
        glGenTextures(4, fb.tex);
#endif
    }
    glGenBuffers(8, eyeUbos);
    for (GLuint b : eyeUbos) {
        glBindBuffer(GL_UNIFORM_BUFFER, b);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(EyeBlock), nullptr, GL_DYNAMIC_DRAW);
    }

    GLint attribs = 0, vsBlocks = 0, fsBlocks = 0, blockSize = 0;
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &attribs);
    glGetIntegerv(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS, &vsBlocks);
    glGetIntegerv(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS, &fsBlocks);
    glGetIntegerv(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &blockSize);
    port_log("gl: %d vertex attribs, %d/%d storage blocks (vs/fs), %d MB max block", attribs, vsBlocks, fsBlocks, blockSize >> 20);
    GLint numExt = 0, numBinFmt = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &numExt);
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &numBinFmt);
    std::string exts;
    const char* fetchHead = nullptr;
    for (GLint i = 0; i < numExt; i++) {
        const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (strcmp(e, "GL_ARM_shader_framebuffer_fetch") == 0) {
            fetchHead = "#version 320 es\n#extension GL_ARM_shader_framebuffer_fetch : require\n#define OUTQ out\n#define HERE gl_LastFragColorARM\n";
        } else if (strcmp(e, "GL_EXT_shader_framebuffer_fetch") == 0 && !fetchHead) {
            fetchHead = "#version 320 es\n#extension GL_EXT_shader_framebuffer_fetch : require\n#define OUTQ inout\n#define HERE o\n";
        }
        if (strstr(e, "parallel") || strstr(e, "binary") || strstr(e, "multiview") || strstr(e, "buffer_storage") || strstr(e, "QCOM") || strstr(e, "foveat")) {
            exts += e;
            exts += ' ';
        }
    }
    port_log("gl: %d program binary formats; extensions: %s", numBinFmt, exts.c_str());
#ifdef PORT_SP
    port_log("gl: draw data in 2D textures (units 12-15, %d texels a row; no storage blocks needed)", kDataTexWidth);
#else
    if (vsBlocks < 4 || fsBlocks < 1) {
        port_log("gl: this GPU lacks the vertex attributes or storage blocks the renderer needs");
    }
#endif

    GLuint vs = compileShader(GL_VERTEX_SHADER, kCopyVs), fs = compileShader(GL_FRAGMENT_SHADER, kCopyFs);
    copyProgram = linkProgram(vs, fs);
    glDeleteShader(vs);
    glDeleteShader(fs);
    copyRectLoc = glGetUniformLocation(copyProgram, "u_rect");
    copyModeLoc = glGetUniformLocation(copyProgram, "u_mode");
    glGenVertexArrays(1, &copyVao);
    if (fastClear() == 2) {
        GLuint v = compileShader(GL_VERTEX_SHADER, kFillVs), f = compileShader(GL_FRAGMENT_SHADER, kFillFs);
        fillProgram = linkProgram(v, f);
        glDeleteShader(v);
        glDeleteShader(f);
        fillZLoc = glGetUniformLocation(fillProgram, "u_z");
        fillColorLoc = glGetUniformLocation(fillProgram, "u_color");
    }
    if (fastClear()) port_log("fastclear: %s", fastClear() == 2 ? "plain triangles" : "glClear");
    if (copyCut() & 1) {
        if (fetchHead) {
            // fillSilhouetteColor()'s draw: half black where alpha is above 1.
            GLuint v = compileShader(GL_VERTEX_SHADER, kCopyVs);
            GLuint f = compileShader(GL_FRAGMENT_SHADER, std::string(fetchHead) +
                "precision highp float;\nin vec2 v_uv;\nlayout(location = 0) OUTQ vec4 o;\nvoid main() {\n"
                "    if (HERE.a * 255.0 < 1.5) discard;\n    o = vec4(0.0, 0.0, 0.0, 128.0 / 255.0);\n}\n");
            silhouetteProgram = linkProgram(v, f);
            glDeleteShader(v);
            glDeleteShader(f);
            GLint ok = 0;
            glGetProgramiv(silhouetteProgram, GL_LINK_STATUS, &ok);
            if (!ok) silhouetteProgram = 0;
        }
        port_log("copycut: silhouette without a copy: %s", silhouetteProgram ? "yes" : fetchHead ? "no, shader failed" : "no, no framebuffer fetch");
    }
    loadShaderCache();
#ifdef PORT_SP
    loadReadyShaders();
#endif
    ready = true;
}

// ---------------------------------------------------------------------------
// Programs: disk cache of linked binaries + background compilation
// ---------------------------------------------------------------------------
static const u32 kCacheMagic = 0x32434750;  // "PGC2"

void Renderer::Impl::loadShaderCache() {
    if (sShaderCachePath.empty()) {
        return;
    }
#ifdef PORT_SP
    const int mbBefore = port_mem_resident_mb();
#endif
#ifdef PORT_SP
    static const bool lazy = !(debugEnv("GALAXY_PROGLAZY") && strcmp(debugEnv("GALAXY_PROGLAZY"), "0") == 0);
    const int64_t loadStart = port_host_time_ns();
    int64_t hashNs = 0, makeNs = 0;
    bool whole = false;  // read to its end, nothing cut off
    FILE* in = fopen(sShaderCachePath.c_str(), "rb");
    size_t loaded = 0, stale = 0;
    if (in) {
        u32 magic = 0;
        if (fread(&magic, 4, 1, in) == 1 && magic == kCacheMagic) {
            for (;;) {
                u32 hdr[3];  // key size, binary format, binary length
                u64 srcHash = 0;
                const size_t got = fread(hdr, 1, sizeof(hdr), in);
                if (got == 0) whole = feof(in) != 0;
                if (got != sizeof(hdr) || hdr[0] != sizeof(ShaderUid) || hdr[2] > (64u << 20)) break;
                ShaderUid uid;
                Dormant d;
                d.format = hdr[1];
                d.bin.resize(hdr[2]);
                if (fread(&srcHash, 8, 1, in) != 1 || fread(&uid, sizeof(uid), 1, in) != 1 || fread(d.bin.data(), 1, d.bin.size(), in) != d.bin.size()) break;
                const int64_t t0 = port_host_time_ns();
                const bool current = srcHash == sourceHash(uid);
                hashNs += port_host_time_ns() - t0;
                if (!current) {
                    stale++;
                    staleUids.push_back(uid);
                    continue;
                }
                dormant[uid] = std::move(d);
            }
        }
        fclose(in);
    }
    // New programs are added to the file as they are built.  It is written
    // anew only when something in it is out of date.
    cacheOut = fopen(sShaderCachePath.c_str(), whole && !stale ? "ab" : "wb");
    if (cacheOut && !(whole && !stale)) {
        fwrite(&kCacheMagic, 4, 1, cacheOut);
        for (auto& kv : dormant) {
            u32 hdr[3] = {(u32)sizeof(ShaderUid), (u32)kv.second.format, (u32)kv.second.bin.size()};
            u64 srcHash = sourceHash(kv.first);
            fwrite(hdr, 4, 3, cacheOut);
            fwrite(&srcHash, 8, 1, cacheOut);
            fwrite(&kv.first, sizeof(ShaderUid), 1, cacheOut);
            fwrite(kv.second.bin.data(), 1, kv.second.bin.size(), cacheOut);
        }
        fflush(cacheOut);
    }
    loaded = dormant.size();
    // One is made now in any case: after a driver update none of them loads,
    // and then they are built again in the background, not one by one as
    // they come into view.
    if (!dormant.empty()) {
        const int64_t t0 = port_host_time_ns();
        std::vector<ShaderUid> all;
        for (auto& kv : dormant) all.push_back(kv.first);
        std::lock_guard<std::mutex> lock(progLock);
        if (!wake(all[0])) {
            port_log("gl: the cached programs no longer load");
            for (const ShaderUid& uid : all) staleUids.push_back(uid);
            dormant.clear();
            loaded = 0;
        } else if (!lazy) {
            for (size_t i = 1; i < all.size(); i++) {
                if (!wake(all[i])) staleUids.push_back(all[i]);
            }
        }
        makeNs = port_host_time_ns() - t0;
    }
    port_log("gl: cache read in %.1f s (%.1f checking sources, %.1f making programs), %zu wait until they are needed", (port_host_time_ns() - loadStart) / 1e9,
             hashNs / 1e9, makeNs / 1e9, dormant.size());
#else
    FILE* in = fopen(sShaderCachePath.c_str(), "rb");
    size_t loaded = 0, stale = 0;
    if (in) {
        u32 magic = 0;
        if (fread(&magic, 4, 1, in) == 1 && magic == kCacheMagic) {
            for (;;) {
                u32 hdr[3];  // key size, binary format, binary length
                u64 srcHash = 0;
                if (fread(hdr, 4, 3, in) != 3 || hdr[0] != sizeof(ShaderUid) || hdr[2] > (64u << 20)) break;
                ShaderUid uid;
                std::vector<u8> bin(hdr[2]);
                if (fread(&srcHash, 8, 1, in) != 1 || fread(&uid, sizeof(uid), 1, in) != 1 || fread(bin.data(), 1, bin.size(), in) != bin.size()) break;
                if (srcHash != sourceHash(uid)) {
                    stale++;
                    staleUids.push_back(uid);
                    continue;
                }
                GLuint prog = glCreateProgram();
                glProgramBinary(prog, hdr[1], bin.data(), (GLsizei)bin.size());
                GLint ok = 0;
                glGetProgramiv(prog, GL_LINK_STATUS, &ok);
                if (ok) {
                    programs[uid] = prog;
                    loaded++;
                } else {
                    glDeleteProgram(prog);
                    stale++;
                    staleUids.push_back(uid);
                }
            }
        }
        fclose(in);
    }
    // Rewrite the cache with the entries that loaded; new programs are
    // appended as they are built.
    cacheOut = fopen(sShaderCachePath.c_str(), "wb");
    if (cacheOut) {
        fwrite(&kCacheMagic, 4, 1, cacheOut);
        for (auto& kv : programs) {
            storeBinary(kv.first, kv.second);
        }
    }
#endif
    port_log("gl: shader cache %s: %zu programs loaded, %zu stale", sShaderCachePath.c_str(), loaded, stale);
#ifdef PORT_SP
    gProgramsKept = (unsigned)loaded;
    port_log("gl: the cached programs take %d MB", port_mem_resident_mb() - mbBefore);
#endif
}

#ifdef PORT_SP
// Programs finished on the same graphics chip and driver, beside the program
// (shaders-ready.bin: "PGR1", key size, count, then for each program the hash
// of its sources, format, place, length and key, then the programs).  With
// them a first start builds next to nothing: building kept a core busy for a
// quarter of an hour, heated the SP and cost pictures (galaxy145).  Another
// driver refuses them, and they are built as before.
void Renderer::Impl::loadReadyShaders() {
    if (debugEnv("GALAXY_READYSHADERS") && strcmp(debugEnv("GALAXY_READYSHADERS"), "0") == 0) return;
    char exe[512];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return;
    std::string path(exe, (size_t)n);
    path = path.substr(0, path.rfind('/') + 1) + "shaders-ready.bin";
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    const int64_t t0 = port_host_time_ns();
    struct stat st {};
    fstat(fd, &st);
    const size_t size = (size_t)st.st_size;
    const u8* file = size > 12 ? (const u8*)mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0) : (const u8*)MAP_FAILED;
    close(fd);
    if (file == (const u8*)MAP_FAILED) return;
    struct Entry {
        u32 hash[2], format, at, len;
    };
    const size_t step = sizeof(Entry) + sizeof(ShaderUid);
    u32 hdr[3];
    memcpy(hdr, file, sizeof(hdr));
    if (hdr[0] != 0x31524750 || hdr[1] != sizeof(ShaderUid) || hdr[2] == 0 || sizeof(hdr) + (u64)hdr[2] * step > size) {
        port_log("gl: shaders-ready.bin isn't usable");
        munmap((void*)file, size);
        return;
    }
    // Made by this program's own shader writer?  64 spread over the file tell
    // (2 ms each); GALAXY_READYCHECK=1 (test) looks at every one.
    const u32 count = hdr[2];
    const bool checkAll = debugEnv("GALAXY_READYCHECK") && strcmp(debugEnv("GALAXY_READYCHECK"), "1") == 0;
    const u32 every = checkAll ? 1 : std::max(1u, count / 64);
    u32 wrong = 0, added = 0;
    std::vector<ShaderUid> names;
    for (u32 i = 0; i < count; i++) {
        Entry e;
        ShaderUid uid;
        memcpy(&e, file + sizeof(hdr) + i * step, sizeof(e));
        memcpy(&uid, file + sizeof(hdr) + i * step + sizeof(e), sizeof(uid));
        if ((u64)e.at + e.len > size) {
            wrong++;
            break;
        }
        if (i % every == 0) {
            const u64 hash = sourceHash(uid);
            if (memcmp(&hash, e.hash, 8) != 0) wrong++;
        }
        if (dormant.count(uid)) continue;
        Dormant d;
        d.format = e.format;
        d.ready = file + e.at;
        d.readyLen = e.len;
        dormant[uid] = std::move(d);
        names.push_back(uid);
        added++;
    }
    bool good = wrong == 0;
    if (good && !names.empty()) {
        std::lock_guard<std::mutex> lock(progLock);
        good = wake(names[0]) != 0;
    }
    if (!good) {
        for (const ShaderUid& uid : names) dormant.erase(uid);
        munmap((void*)file, size);
    } else {
        // Read once at leisure, so that none has to come from the card in play.
        PortHostAllocScope scope;
        std::thread([file, size] {
            pthread_setname_np(pthread_self(), "ready-shaders");
            volatile u8 sink = 0;
            for (size_t at = 0; at < size; at += 4096) {
                sink = sink + file[at];
                if (at % (1u << 20) == 0) port_host_sleep_ns(50000000);
            }
        }).detach();
    }
    port_log("gl: shaders-ready.bin: %u of %u programs taken in %.2f s%s", good ? added : 0, count, (port_host_time_ns() - t0) / 1e9,
             good ? "" : wrong ? ", made for another version of the game program" : ", this graphics driver doesn't know them");
}

GLuint Renderer::Impl::wake(const ShaderUid& uid) {
    auto it = dormant.find(uid);
    if (it == dormant.end()) return 0;
    GLuint prog = glCreateProgram();
    if (it->second.ready)
        glProgramBinary(prog, it->second.format, it->second.ready, (GLsizei)it->second.readyLen);
    else
        glProgramBinary(prog, it->second.format, it->second.bin.data(), (GLsizei)it->second.bin.size());
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(prog);
        prog = 0;
    } else {
        programs[uid] = prog;
        gProgramsKept = (unsigned)programs.size();
    }
    dormant.erase(it);
    return prog;
}

void Renderer::Impl::restPrograms() {
    static const size_t keep = debugEnv("GALAXY_PROGKEEP") ? (size_t)atoi(debugEnv("GALAXY_PROGKEEP")) : 700;
    static const u64 kUnseen = 1800;
    static int64_t spentNs = 0, worstNs = 0;
    static unsigned rested = 0;
    uploads++;
    if (!keep) return;
    if (uploads % 300 == 0) {
        restList.clear();
        std::lock_guard<std::mutex> lock(progLock);
        if (programs.size() > keep) {
            for (auto& kv : programs) {
                if (!kv.second) continue;
                // (One just built counts as seen now: the compile thread may still be storing it.)
                auto seen = progSeen.emplace(kv.second, uploads).first;
                if (uploads - seen->second > kUnseen) restList.push_back({kv.first, kv.second});
            }
            std::sort(restList.begin(), restList.end(), [this](const auto& a, const auto& b) { return progSeen[a.second] > progSeen[b.second]; });
            const size_t over = programs.size() - keep;
            if (restList.size() > over) restList.erase(restList.begin(), restList.end() - (ptrdiff_t)over);  // the longest unseen are at the back
        }
        if (rested) {
            port_log("gl: %u programs put to rest, %.2f ms each, %.2f at most; %zu live, %zu at rest", rested, spentNs / 1e6 / rested, worstNs / 1e6, programs.size(),
                     dormant.size());
            rested = 0;
            spentNs = worstNs = 0;
        }
    }
    if (uploads % 3 || restList.empty()) return;
    const auto [uid, prog] = restList.back();
    restList.pop_back();
    if (uploads - progSeen[prog] <= kUnseen) return;  // back in use meanwhile
    const int64_t t0 = port_host_time_ns();
    GLint len = 0;
    glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0) return;
    Dormant d;
    d.bin.resize((size_t)len);
    GLsizei got = 0;
    glGetProgramBinary(prog, len, &got, &d.format, d.bin.data());
    if (got <= 0) return;
    d.bin.resize((size_t)got);
    {
        std::lock_guard<std::mutex> lock(progLock);
        programs.erase(uid);
        dormant[uid] = std::move(d);
        gProgramsKept = (unsigned)programs.size();
    }
    // The id is given out again.
    progSeen.erase(prog);
    ordinalLocs.erase(prog);
    meshUniformSets.erase(prog);
    pixUniformSets.erase(prog);
    glDeleteProgram(prog);
    const int64_t ns = port_host_time_ns() - t0;
    spentNs += ns;
    worstNs = std::max(worstNs, ns);
    rested++;
}

// A program straight from the linker keeps far more memory than the same one
// from its binary: swapped for that before anything uses it.
static GLuint slimProgram(GLuint prog) {
    GLint len = 0;
    if (prog) glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0) return prog;
    std::vector<u8> bin((size_t)len);
    GLenum format = 0;
    GLsizei got = 0;
    glGetProgramBinary(prog, len, &got, &format, bin.data());
    GLuint slim = glCreateProgram();
    glProgramParameteri(slim, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);  // storeBinary() reads it back
    glProgramBinary(slim, format, bin.data(), got);
    GLint ok = 0;
    glGetProgramiv(slim, GL_LINK_STATUS, &ok);
    glDeleteProgram(ok ? prog : slim);
    return ok ? slim : prog;
}
#endif

void Renderer::Impl::storeBinary(const ShaderUid& uid, GLuint prog) {
    if (!cacheOut || !prog) {
        return;
    }
    GLint len = 0;
    glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0) {
        return;
    }
    static std::mutex storeLock;  // one entry after the other in the file
    std::lock_guard<std::mutex> lock(storeLock);
    std::vector<u8> bin((size_t)len);
    GLenum format = 0;
    GLsizei got = 0;
    glGetProgramBinary(prog, len, &got, &format, bin.data());
    u32 hdr[3] = {(u32)sizeof(ShaderUid), (u32)format, (u32)got};
    u64 srcHash = sourceHash(uid);
    fwrite(hdr, 4, 3, cacheOut);
    fwrite(&srcHash, 8, 1, cacheOut);
    fwrite(&uid, sizeof(uid), 1, cacheOut);
    fwrite(bin.data(), 1, (size_t)got, cacheOut);
    fflush(cacheOut);
}

void Renderer::Impl::startCompiler() {
    EGLDisplay dpy = eglGetCurrentDisplay();
    EGLContext share = eglGetCurrentContext();
    EGLint cfgId = 0, n = 0;
    eglQueryContext(dpy, share, EGL_CONFIG_ID, &cfgId);
    const EGLint cfgAttr[] = {EGL_CONFIG_ID, cfgId, EGL_NONE};
    EGLConfig cfg = nullptr;
    eglChooseConfig(dpy, cfgAttr, &cfg, 1, &n);
    const EGLint ctxAttr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, cfg, share, ctxAttr);
    const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb);
    if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE) {
        port_log("gl: no shared context for background compiles (0x%x); compiling inline", eglGetError());
        return;
    }
    PortHostAllocScope hostAlloc;
    compiler = std::thread([this, dpy, ctx, surf] {
        PortHostAllocScope scope;
        pthread_setname_np(pthread_self(), "gl-compile");
        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);  // the game first
        eglMakeCurrent(dpy, surf, surf, ctx);
        for (;;) {
            ShaderUid uid;
            {
                std::unique_lock<std::mutex> lock(progLock);
                compileCv.wait(lock, [&] { return !compileQueue.empty(); });
#ifdef PORT_SP
                // While a scene loads or begins on a warm SP only what the
                // picture waits for is built: a first start reached 70 C as
                // the storybook began, with the known shaders still building.
                while (gSceneHot.load() && !neededPrograms.count(compileQueue.front())) compileCv.wait_for(lock, std::chrono::milliseconds(200));
#endif
                uid = compileQueue.front();
                compileQueue.pop_front();
                if (programs.count(uid)) continue;  // queued twice (program()): built already
#ifdef PORT_SP
                if (dormant.count(uid)) continue;
#endif
            }
            const int64_t buildStart = port_host_time_ns();
#ifdef PORT_SP
            bool needed;
            {
                std::lock_guard<std::mutex> lock(progLock);
                needed = neededPrograms.count(uid) != 0;
            }
            // (A build takes up to half a second: counted from its start and its end.)
            if (needed) gNeededBuildNs = buildStart;
#endif
#ifdef PORT_SP
            static const bool naps = startBuildNaps();
            const float hot = gDeviceTemp.load();
            const bool missing = needed && port_pointer_mode_get() == 25;  // in the world: be quicker
            gBuildNapped = 0;
            if (naps) gBuildNapNs = hot >= 64.5f ? (missing ? 8000000 : 15000000) : hot >= 62.0f ? (missing ? 5000000 : 10000000) : hot >= 58.0f ? 5000000 : 0;
#endif
            GLuint prog = buildProgram(uid);
#ifdef PORT_SP
            static const bool slim = !(debugEnv("GALAXY_PROGSLIM") && strcmp(debugEnv("GALAXY_PROGSLIM"), "0") == 0);
            if (slim) prog = slimProgram(prog);
#endif
            glFinish();  // complete before the render context uses it
#ifdef PORT_SP
            gBuildNapNs = 0;
            const int64_t napped = gBuildNapped.load();
            const int64_t built = port_host_time_ns() - buildStart - napped;
            if (needed) gNeededBuildNs = port_host_time_ns();
#endif
            std::unique_lock<std::mutex> lock(progLock);
            programs[uid] = prog;
#ifdef PORT_SP
            gProgramsKept = (unsigned)programs.size();
#endif
            pendingPrograms.erase(uid);
            // Written without the lock: the renderer takes it for every
            // picture, and a slow SD card stopped the picture for seconds
            // (galaxy118 DD3).
            lock.unlock();
            storeBinary(uid, prog);
            lock.lock();
            // A first start builds hundreds in a row, which alone heated the
            // SP to 68 C on the file select screen: rest in between, longer
            // the warmer it is.  A shader something on screen waits for is
            // built at once.  GALAXY_SHADERREST=0: no rests.
            static const bool rests = !(debugEnv("GALAXY_SHADERREST") && strcmp(debugEnv("GALAXY_SHADERREST"), "0") == 0);
            auto wanted = [&] { return !compileQueue.empty() && neededPrograms.count(compileQueue.front()) != 0; };
            const float warm = gDeviceTemp.load();
            // (In play at least five times as long as the build: the game comes first.)
            const bool play = !port_in_file_select() && port_scene_idle_ns() < 300000000ll;
            // (The title, the storybook and the first area come within minutes of
            // a first start: those shaders wait less, or they end up missing.)
            const bool soon = !compileQueue.empty() && soonPrograms.count(compileQueue.front()) != 0;
            const int times = !rests || warm < 50.0f ? 0 : soon ? (warm >= 64.5f ? 6 : warm >= 62.0f ? 2 : 1) : warm >= 63.0f ? 15 : play || warm >= 62.0f ? 5 : warm < 58.0f ? 1 : 2;
#ifdef PORT_SP
            // The ones a picture waits for too, when it gets hot: one core at
            // full speed took a charging SP from 63.6 to 68.1 C in 3 s as the
            // title appeared (galaxy139).  Less so in the world, where ground
            // may be missing until its shader is there; but half the build
            // time was too little there (galaxy143, the castle path on a
            // first start: 64.9 to 68.3 C).
            const bool inWorld = port_pointer_mode_get() == 25;
            const double pause = !rests ? 0.0 : inWorld ? (warm >= 65.5f ? 2.0 : warm >= 63.0f ? 1.0 : 0.0) : warm >= 64.0f ? 2.0 : warm >= 61.0f ? 1.0 : 0.0;
            if (pause > 0.0 && wanted()) {
                lock.unlock();
                port_host_sleep_ns(std::max<int64_t>(0, std::min<int64_t>((int64_t)(built * pause), 800000000ll) - napped));
                lock.lock();
            }
#endif
            // (From 65 C the ones nothing asks for yet can wait: each gave a peak of
            // a degree or two on the castle plaza, galaxy145.)
            if (times && !compileQueue.empty() && !wanted()) compileCv.wait_for(lock, std::chrono::nanoseconds(warm >= 65.0f && !soon ? (warm >= 66.0f ? 12000000000ll : 6000000000ll) : std::min<int64_t>(built * times, 3000000000ll)), wanted);
            if (compileQueue.empty()) port_log("gl: no shaders left to build");
        }
    });
    // Shaders met in earlier play (platform/data/shader-keys.bin: "PGK3", key
    // size, how many at the start a first start needs soon, from where and to
    // where they are wanted without LOD biases, keys), built in the background
    // too: otherwise an object is missing while its shader builds the first
    // time it comes into view.
    size_t known = 0;
#ifdef PORT_SP
    static const unsigned char kKnownKeys[] = {
#embed "../../data/shader-keys.bin"
    };
    u32 hdr[5];
    memcpy(hdr, kKnownKeys, sizeof(hdr));
    if (hdr[0] == 0x334B4750 && hdr[1] == sizeof(ShaderUid)) {
        for (size_t at = sizeof(hdr); at + sizeof(ShaderUid) <= sizeof(kKnownKeys); at += sizeof(ShaderUid)) {
            ShaderUid uid;
            memcpy(&uid, kKnownKeys + at, sizeof(uid));
            staleUids.push_back(known >= hdr[3] && known < hdr[4] ? withoutLodBias(uid) : uid);
            if (known < hdr[2]) soonPrograms.insert(uid);
            known++;
        }
    }
#endif
    if (known) port_log("gl: %zu shaders known from earlier play", known);
    std::lock_guard<std::mutex> lock(progLock);
    size_t queued = 0;
    for (const ShaderUid& uid : staleUids) {
#ifdef PORT_SP
        if (dormant.count(uid)) continue;
#endif
        if (!programs.count(uid) && pendingPrograms.insert(uid).second) {
            compileQueue.push_back(uid);
            queued++;
        }
    }
    if (queued) {
        port_log("gl: rebuilding %zu cached programs in the background", queued);
        compileCv.notify_one();
    }
    staleUids.clear();
}

GLuint Renderer::Impl::program(const ShaderUid& uid, bool sync) {
    {
        std::lock_guard<std::mutex> lock(progLock);
        auto find = [this](const ShaderUid& u) {
            auto found = programs.find(u);
#ifdef PORT_SP
            if (found == programs.end() && wake(u)) found = programs.find(u);
#endif
            return found;
        };
        auto it = find(uid);
        if (it != programs.end() && !it->second && (uid.hud & kUidMesh)) {
            // The mesh variant didn't build (logged then): the one for any draw.
            ShaderUid any = withoutAffine(uid);
            any.hud &= ~kUidMesh;
            auto other = find(any);
            if (other == programs.end()) other = find(withoutLodBias(any));
            return other != programs.end() ? other->second : 0;
        }
        if (it != programs.end()) {
            return it->second;
        }
        // Queued for the compile thread; without one it is built right here.
        if (!sync && compiler.joinable()) {
            // Ahead of any background rebuilds, also when it is one of them:
            // it used to keep its place behind the whole list, and after a
            // shader change the terrain stayed missing for a minute.
            // Meanwhile its variant without LOD biases, if there is one (the
            // known shaders are built that way): a little less sharp, not missing.
            const ShaderUid base = withoutAffine(uid);
            auto plain = find(base);  // (the same picture, with a divide more)
            if (plain == programs.end()) plain = find(withoutLodBias(base));
            if (plain == programs.end() && (uid.hud & kUidMesh)) {
                // Or the variant for any draw, which draws a mesh as well.
                ShaderUid any = base;
                any.hud &= ~kUidMesh;
                plain = find(any);
                if (plain == programs.end()) plain = find(withoutLodBias(any));
            }
            const bool stands = plain != programs.end() && plain->second;
            const bool queued = !pendingPrograms.insert(uid).second;
            if (stands) {
                // Nothing is missing meanwhile, so it takes its turn behind
                // the others: 200 of these built at once on a first visit
                // slowed the whole game to 40-49 steps a second (galaxy110).
                if (!queued) {
                    compileQueue.push_back(uid);
                    compileCv.notify_one();
                }
            } else if (neededPrograms.insert(uid).second || !queued) {
                compileQueue.push_front(uid);
                compileCv.notify_one();
            }
            return stands ? plain->second : 0;
        }
    }
    GLuint prog = buildProgram(uid);
    {
        std::lock_guard<std::mutex> lock(progLock);
        programs[uid] = prog;
        pendingPrograms.erase(uid);
    }
    storeBinary(uid, prog);
    return prog;
}

void Renderer::Impl::generateSources(const ShaderUid& uid, std::string* vs, std::string* fs) {
    static std::mutex genLock;  // the generator keeps scratch buffers
    std::lock_guard<std::mutex> lock(genLock);
    *vs = genVertexShader(uid);
    *fs = genFragmentShader(uid);
    moveStateFetchesToVertex(*vs, *fs, pixUniforms() && !(uid.hud & kUidPixVary));
}

// Identifies the generated code, so cached binaries from an older generator
// are not reused.
u64 Renderer::Impl::sourceHash(const ShaderUid& uid) {
    std::string vs, fs;
    generateSources(uid, &vs, &fs);
    u64 h = 1469598103934665603ull;
    for (char ch : vs) h = (h ^ (u8)ch) * 1099511628211ull;
    for (char ch : fs) h = (h ^ (u8)ch) * 1099511628211ull;
    return h;
}

GLuint Renderer::Impl::buildProgram(const ShaderUid& uid) {
    GLuint prog = 0;
    std::string vsrc, fsrc;
    generateSources(uid, &vsrc, &fsrc);
    if (debugEnv("PETARI_GLSRC")) {
        std::string vbody = vsrc.substr(vsrc.find("layout(location"));
        for (char& ch : vbody) {
            if (ch == 10) ch = 124;
        }
        for (size_t i = 0; i < vbody.size(); i += 900) {
            port_log("glvs: %s", vbody.substr(i, 900).c_str());
        }
        size_t start = fsrc.find("void main()");
        std::string body = fsrc.substr(start == std::string::npos ? 0 : start);
        for (char& ch : body) {
            if (ch == 10) ch = 124;
        }
        for (size_t i = 0; i < body.size(); i += 900) {
            port_log("glsrc: %s", body.substr(i, 900).c_str());
        }
    }
    GLuint vs = compileShader(GL_VERTEX_SHADER, vsrc);
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, fsrc);
    if (vs && fs) {
        prog = linkProgram(vs, fs);
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    static std::atomic<int> built{0};
    if ((++built % 50) == 0) {
        port_log("gl: %d shader programs built", built.load());
    }
    return prog;
}

GLuint Renderer::Impl::vao(u32 flags) {
    auto it = vaos.find(flags);
    if (it != vaos.end()) {
        return it->second;
    }
    GLuint v;
    glGenVertexArrays(1, &v);
    glBindVertexArray(v);
    u32 off = 0;
    auto attr = [&](GLuint loc, GLint size, GLenum type, bool normalized, bool integer, u32 bytes) {
        glEnableVertexAttribArray(loc);
        if (integer) {
            glVertexAttribIFormat(loc, size, type, off);
        } else {
            glVertexAttribFormat(loc, size, type, normalized, off);
        }
        glVertexAttribBinding(loc, 0);
        off += bytes;
    };
    attr(0, 3, GL_FLOAT, false, false, 12);
    if (flags & VF_POSMTX) attr(1, 1, GL_UNSIGNED_INT, false, true, 4);
    if (flags & VF_NRM) attr(2, 3, GL_FLOAT, false, false, 12);
    if (flags & VF_NBT) {
        attr(3, 3, GL_FLOAT, false, false, 12);
        attr(4, 3, GL_FLOAT, false, false, 12);
    }
    if (flags & VF_CLR0) attr(5, 4, GL_UNSIGNED_BYTE, true, false, 4);
    if (flags & VF_CLR1) attr(6, 4, GL_UNSIGNED_BYTE, true, false, 4);
    for (int i = 0; i < 8; i++) {
        if (flags & (VF_TEX0 << i)) attr(7 + i, 2, GL_FLOAT, false, false, 8);
    }
    if (flags & VF_TEXMTX) attr(15, 2, GL_UNSIGNED_INT, false, true, 8);
    glBindVertexArray(0);
    vaos[flags] = v;
    return v;
}

// GALAXY_TEXFMT: textures in the smallest GL format that holds them.  The
// game's textures are mostly 4- and 8-bit (intensity, intensity+alpha,
// compressed colour) but were all uploaded as 32-bit RGBA, four to eight
// times the memory traffic per sample on a GPU with a small texture cache.
// 1 = lossless only: grey textures as R8 (alpha 1 or alpha = intensity) or
// RG8 (intensity + alpha).  2 = also colour without alpha as RGB565 and
// colour with on/off alpha as RGB5_A1 (slightly fewer colour steps).
static int texFmt() {
    static const int v = debugEnv("GALAXY_TEXFMT") ? atoi(debugEnv("GALAXY_TEXFMT")) : 0;
    return v;
}

static void uploadLevels(const u32* px, u32 w, u32 h, u32 levels) {
    enum { RGBA8, R8_OPAQUE, R8_ALPHA, RG8, RGB565, RGB5A1 } kind = RGBA8;
    if (texFmt() >= 1) {
        size_t n = 0;
        for (u32 l = 0, lw = w, lh = h; l < levels; l++) {
            n += (size_t)lw * lh;
            lw = lw > 1 ? lw / 2 : 1;
            lh = lh > 1 ? lh / 2 : 1;
        }
        bool grey = true, opaque = true, aIsI = true, aBinary = true;
        for (size_t i = 0; i < n; i++) {
            u32 c = px[i];
            u32 r = c & 255, g = (c >> 8) & 255, b = (c >> 16) & 255, a = c >> 24;
            if (r != g || r != b) grey = false;
            if (a != 255) opaque = false;
            if (a != r) aIsI = false;
            if (a != 0 && a != 255) aBinary = false;
        }
        if (grey) {
            kind = opaque ? R8_OPAQUE : aIsI ? R8_ALPHA : RG8;
        } else if (texFmt() >= 2) {
            kind = opaque ? RGB565 : aBinary ? RGB5A1 : RGBA8;
        }
    }
    static const GLint swz[6][4] = {
        {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA}, {GL_RED, GL_RED, GL_RED, GL_ONE}, {GL_RED, GL_RED, GL_RED, GL_RED},
        {GL_RED, GL_RED, GL_RED, GL_GREEN},   {GL_RED, GL_GREEN, GL_BLUE, GL_ONE}, {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA},
    };
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, swz[kind][0]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, swz[kind][1]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, swz[kind][2]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, swz[kind][3]);
    std::vector<u8> b8;
    std::vector<u16> b16;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (u32 l = 0; l < levels; l++) {
        size_t cnt = (size_t)w * h;
        switch (kind) {
        case RGBA8:
            glTexImage2D(GL_TEXTURE_2D, (GLint)l, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
            break;
        case R8_OPAQUE:
        case R8_ALPHA:
            b8.resize(cnt);
            for (size_t i = 0; i < cnt; i++) b8[i] = (u8)(px[i] & 255);
            glTexImage2D(GL_TEXTURE_2D, (GLint)l, GL_R8, (GLsizei)w, (GLsizei)h, 0, GL_RED, GL_UNSIGNED_BYTE, b8.data());
            break;
        case RG8:
            b8.resize(cnt * 2);
            for (size_t i = 0; i < cnt; i++) {
                b8[i * 2] = (u8)(px[i] & 255);
                b8[i * 2 + 1] = (u8)(px[i] >> 24);
            }
            glTexImage2D(GL_TEXTURE_2D, (GLint)l, GL_RG8, (GLsizei)w, (GLsizei)h, 0, GL_RG, GL_UNSIGNED_BYTE, b8.data());
            break;
        case RGB565:
            b16.resize(cnt);
            for (size_t i = 0; i < cnt; i++) {
                u32 c = px[i];
                u32 r = c & 255, g = (c >> 8) & 255, bl = (c >> 16) & 255;
                b16[i] = (u16)(((r * 31 + 127) / 255) << 11 | ((g * 63 + 127) / 255) << 5 | ((bl * 31 + 127) / 255));
            }
            glTexImage2D(GL_TEXTURE_2D, (GLint)l, GL_RGB565, (GLsizei)w, (GLsizei)h, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, b16.data());
            break;
        case RGB5A1:
            b16.resize(cnt);
            for (size_t i = 0; i < cnt; i++) {
                u32 c = px[i];
                u32 r = c & 255, g = (c >> 8) & 255, bl = (c >> 16) & 255, a = c >> 24;
                b16[i] = (u16)(((r * 31 + 127) / 255) << 11 | ((g * 31 + 127) / 255) << 6 | ((bl * 31 + 127) / 255) << 1 | (a ? 1 : 0));
            }
            glTexImage2D(GL_TEXTURE_2D, (GLint)l, GL_RGB5_A1, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, b16.data());
            break;
        }
        px += cnt;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

// GALAXY_AUTOMIP: textures the game has at one size only get smaller copies
// for where they are drawn small.  1: those without see-through parts (the
// smaller copies of a leaf or a fence would lose its thin bits), 2: all.
// Small ones are left alone: many are colour ramps.
static bool autoMip(const TexImage& img) {
    static const int on = debugEnv("GALAXY_AUTOMIP") ? atoi(debugEnv("GALAXY_AUTOMIP")) : 0;
    return on && img.levels == 1 && img.width >= 64 && img.height >= 64 && (on >= 2 || img.alphaLo == img.alphaHi);
}

GLuint Renderer::Impl::sampler(u32 mode0, u32 mode1, u32 levels) {
    // levels == kAutoMips: a single-level texture that got mipmaps here
    // (GALAXY_AUTOMIP); it is minified with them whatever the game's filter.
    u64 key = ((u64)(mode0 & 0xFFFFFF) << 32) | ((mode1 & 0xFFFF) << 8) | (levels > 1 ? 1 : 0) | (levels == kAutoMips ? 2 : 0);
    auto it = samplers.find(key);
    if (it != samplers.end()) {
        return it->second;
    }
    GLuint s;
    glGenSamplers(1, &s);
    static const GLenum wrap[4] = {GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_REPEAT};
    glSamplerParameteri(s, GL_TEXTURE_WRAP_S, wrap[mode0 & 3]);
    glSamplerParameteri(s, GL_TEXTURE_WRAP_T, wrap[(mode0 >> 2) & 3]);
    glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, ((mode0 >> 4) & 1) ? GL_LINEAR : GL_NEAREST);
    u32 minf = (mode0 >> 5) & 7;
    GLenum min;
    bool mips = levels > 1;
    // GALAXY_TEXFILT=bilinear: one mip level per sample instead of two
    // (trilinear costs the Mali-G31 twice the texture cycles).
    static const bool bilinear = debugEnv("GALAXY_TEXFILT") && strcmp(debugEnv("GALAXY_TEXFILT"), "bilinear") == 0;
    if (bilinear) {
        if (minf == 2) minf = 1;
        if (minf == 6) minf = 5;
    }
    if (levels == kAutoMips) {
        minf = (minf == 0 || minf == 1 || minf == 2) ? 1 : 5;
    }
    switch (minf) {
    case 0:
        min = GL_NEAREST;
        break;
    case 1:
        min = mips ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST;
        break;
    case 2:
        min = mips ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST;
        break;
    case 5:
        min = mips ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR;
        break;
    case 6:
        min = mips ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR;
        break;
    default:
        min = GL_LINEAR;
        break;
    }
    glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, min);
    glSamplerParameterf(s, GL_TEXTURE_MIN_LOD, (mode1 & 0xFF) / 16.0f);
    // (The game sets the largest level of a one-size texture to 0, which would
    // keep our own levels from ever being used.)
    glSamplerParameterf(s, GL_TEXTURE_MAX_LOD, levels == kAutoMips ? 16.0f : ((mode1 >> 8) & 0xFF) / 16.0f);
    samplers[key] = s;
    return s;
}

CopyTex& Renderer::Impl::copyTex(u64 key, int w, int h) {
    CopyTex& c = copies[key];
    if (c.tex && (c.w != w || c.h != h)) {
        glDeleteTextures(1, &c.tex);
        glDeleteFramebuffers(1, &c.fbo);
        c.tex = c.fbo = 0;
    }
    if (!c.tex) {
        glGenTextures(1, &c.tex);
        glBindTexture(GL_TEXTURE_2D, c.tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
        glGenFramebuffers(1, &c.fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, c.fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c.tex, 0);
        c.w = w;
        c.h = h;
    }
    c.frame = cur->number;
    return c;
}

// The copy texture a draw samples.  A copy the game asks to keep
// (port_gx_keep_efb_copy, the Comet Observatory's map board) is made once,
// as a scene loads, in a frame only the flat view may replay: the eyes take
// that one.
std::unordered_map<u64, CopyTex>::iterator Renderer::Impl::findCopy(u32 addr, bool kept) {
    auto it = copies.find(copyKey(copySlot, addr));
    for (u32 slot = 0; kept && slot < 3 && it == copies.end(); slot++) {
        it = copies.find(copyKey(slot, addr));
    }
    return it;
}

// Copy targets of addresses (or views) no longer copied to: the recorder
// forgets a copy after 8 frames, and a scene's buffers are copied to every
// frame.  Copies the game asks to keep stay until it releases them, as the
// console's memory would hold them: out of view the map board isn't drawn,
// and after two seconds it came back black.
void Renderer::Impl::evictCopies() {
    const u64 kKeepFrames = 120;
    for (auto it = copies.begin(); it != copies.end();) {
        if (it->first != kXfbCopyKey && it->second.frame + kKeepFrames < cur->number &&
            !isKeptEfbCopy((u32)it->first << 5)) {
            glDeleteTextures(1, &it->second.tex);
            glDeleteFramebuffers(1, &it->second.fbo);
            it = copies.erase(it);
        } else {
            ++it;
        }
    }
}

// ---------------------------------------------------------------------------
// Uniform blocks from the register shadows
// ---------------------------------------------------------------------------
void Builder::fillLights(LightState& b) {
    for (int l = 0; l < 8; l++) {
        const float* m = xfMem + 0x600 + l * 16;
        u32 col;
        memcpy(&col, &m[3], 4);
        rgba8ToVec(col, b.lights[l][0]);
        for (int k = 0; k < 3; k++) {
            b.lights[l][1][k] = m[4 + k];
            b.lights[l][2][k] = m[7 + k];
            b.lights[l][3][k] = m[10 + k];
            b.lights[l][4][k] = m[13 + k];
        }
        b.lights[l][1][3] = b.lights[l][2][3] = b.lights[l][3][3] = b.lights[l][4][3] = 0.0f;
    }
    rgba8ToVec(xfRegs[0x0C], b.matColor[0]);
    rgba8ToVec(xfRegs[0x0D], b.matColor[1]);
    rgba8ToVec(xfRegs[0x0A], b.ambColor[0]);
    rgba8ToVec(xfRegs[0x0B], b.ambColor[1]);
}

void Builder::fillProj(ProjState& b) {
    float p[6];
    for (int i = 0; i < 6; i++) p[i] = bitsToFloat(xfRegs[0x20 + i]);
    memset(b.proj, 0, sizeof(b.proj));
    if (xfRegs[0x26] & 1) {  // orthographic
        b.proj[0][0] = p[0];
        b.proj[0][3] = p[1];
        b.proj[1][1] = p[2];
        b.proj[1][3] = p[3];
        b.proj[2][2] = p[4];
        b.proj[2][3] = p[5];
        b.proj[3][3] = 1.0f;
    } else {
        b.proj[0][0] = p[0];
        b.proj[0][2] = p[1];
        b.proj[1][1] = p[2];
        b.proj[1][2] = p[3];
        b.proj[2][2] = p[4];
        b.proj[2][3] = p[5];
        b.proj[3][2] = -1.0f;
    }
    b.depthParams[0] = bitsToFloat(xfRegs[0x1C]);
    b.depthParams[1] = bitsToFloat(xfRegs[0x1F]);
    b.depthParams[2] = b.depthParams[3] = 0.0f;
}

void Builder::fillPix(PixelState& b) {
    for (int i = 0; i < 4; i++) {
        u32 lo = tevReg[i * 2], hi = tevReg[i * 2 + 1];
        b.tevReg[i][0] = s11(lo);
        b.tevReg[i][3] = s11(lo >> 12);
        b.tevReg[i][2] = s11(hi);
        b.tevReg[i][1] = s11(hi >> 12);
        u32 klo = tevKonst[i * 2], khi = tevKonst[i * 2 + 1];
        b.konst[i][0] = (klo & 0xFF) / 255.0f;
        b.konst[i][3] = ((klo >> 12) & 0xFF) / 255.0f;
        b.konst[i][2] = (khi & 0xFF) / 255.0f;
        b.konst[i][1] = ((khi >> 12) & 0xFF) / 255.0f;
    }
    b.alphaRef[0] = (float)(bp[0xF3] & 0xFF);
    b.alphaRef[1] = (float)((bp[0xF3] >> 8) & 0xFF);
    b.alphaRef[2] = (float)(bp[0xF4] & 0xFFFFFF);
    b.alphaRef[3] = 0.0f;
    u32 fc = bp[0xF2];
    b.fogColor[0] = ((fc >> 16) & 255) / 255.0f;
    b.fogColor[1] = ((fc >> 8) & 255) / 255.0f;
    b.fogColor[2] = (fc & 255) / 255.0f;
    b.fogColor[3] = 1.0f;
    // Fog A and C are stored as the top 20 bits of a float; B as a 24-bit
    // magnitude and a shift.
    auto fogFloat = [](u32 reg) {
        u32 bits = (reg & 0xFFFFF) << 12;
        float f;
        memcpy(&f, &bits, 4);
        return f;
    };
    b.fogParams[0] = fogFloat(bp[0xEE]);
    b.fogParams[1] = fogFloat(bp[0xF1]);
    b.fogParams[2] = (float)(bp[0xEF] & 0xFFFFFF);
    b.fogParams[3] = (float)(bp[0xF0] & 0x1F);
    memset(b.fogRange, 0, sizeof(b.fogRange));
    static const u8 base[8] = {0x88, 0x89, 0x8A, 0x8B, 0xA8, 0xA9, 0xAA, 0xAB};
    static const u8 mode0[8] = {0x80, 0x81, 0x82, 0x83, 0xA0, 0xA1, 0xA2, 0xA3};
    for (int i = 0; i < 8; i++) {
        u32 img = bp[base[i]];
        float w = (float)((img & 0x3FF) + 1), h = (float)(((img >> 10) & 0x3FF) + 1);
        // The texture's LOD bias (TX_SETMODE0 bits 9-16, signed, 1/32 steps):
        // GLES samplers have none, so the shader passes it to texture().
        // Many textures sharpen (grass, floor tiles) or soften (water) their
        // mip choice with it.
        int bias = (int)((bp[mode0[i]] >> 9) & 0xFF);
        b.texSize[i][0] = (float)(bias >= 0x80 ? bias - 0x100 : bias) / 32.0f;
        b.texSize[i][1] = h;
        b.texSize[i][2] = 1.0f / w;
        b.texSize[i][3] = 1.0f / h;
    }
    for (int m = 0; m < 3; m++) {
        u32 ra = bp[0x06 + m * 3], rb = bp[0x07 + m * 3], rc = bp[0x08 + m * 3];
        int scale = (int)(((ra >> 22) & 3) | (((rb >> 22) & 3) << 2) | (((rc >> 22) & 1) << 4)) - 17;
        float sc = ldexpf(1.0f, scale) / 1024.0f;
        auto sv = [](u32 v) {
            int x = (int)(v & 0x7FF);
            if (x & 0x400) x -= 0x800;
            return (float)x;
        };
        b.indMtx[m][0][0] = sv(ra) * sc;
        b.indMtx[m][0][1] = sv(rb) * sc;
        b.indMtx[m][0][2] = sv(rc) * sc;
        b.indMtx[m][0][3] = 0.0f;
        b.indMtx[m][1][0] = sv(ra >> 11) * sc;
        b.indMtx[m][1][1] = sv(rb >> 11) * sc;
        b.indMtx[m][1][2] = sv(rc >> 11) * sc;
        b.indMtx[m][1][3] = 0.0f;
    }
    b.efbSize[0] = (float)nativeW;
    b.efbSize[1] = (float)nativeH;
    b.efbSize[2] = b.efbSize[3] = 0.0f;
}

// Appends n rows (stride floats each, padded to vec4) to rows[]; returns the
// index of the first.
u32 Builder::appendRows(const float* src, int n, int stride) {
    u32 base = (u32)(rows.size() / 4);
    for (int r = 0; r < n; r++) {
        for (int k = 0; k < 4; k++) rows.push_back(k < stride ? src[r * stride + k] : 0.0f);
    }
    return base;
}

// Adds a state block (vec4s) to states[] unless an identical one exists;
// returns its vec4 index.
u32 Builder::addState(const float* data, size_t vec4s) {
    const u32* w = (const u32*)data;
    u64 h = hashWords(w, vec4s * 4) ^ vec4s;
    std::vector<u32>& bases = stateIndex[h];
    for (u32 b : bases) {
        if (memcmp(&states[(size_t)b * 4], data, vec4s * 16) == 0) return b;
    }
    u32 base = (u32)(states.size() / 4);
    states.insert(states.end(), data, data + vec4s * 4);
    bases.push_back(base);
    return base;
}

// Marks the snapshots covering XF addresses [a0, a1) stale.
void Builder::invalidateXf(u32 a0, u32 a1) {
    if (a0 < 0x100) {
        u32 r0 = a0 / 4, r1 = ((a1 < 0x100 ? a1 : 0x100) - 1) / 4;
        for (u32 slot = r0 / 3; slot <= r1 / 3 && slot < 22; slot++) posSlot[slot] = ~0u, clipValid[slot] = false;
    }
    if (a1 > 0x400 && a0 < 0x460) {
        u32 r0 = ((a0 > 0x400 ? a0 : 0x400) - 0x400) / 3, r1 = ((a1 < 0x460 ? a1 : 0x460) - 0x400 - 1) / 3;
        for (u32 slot = r0 / 3; slot <= r1 / 3 && slot < 11; slot++) nrmSlot[slot] = ~0u;
    }
    if (a1 > 0x500 && a0 < 0x600) {
        int r0 = (int)((a0 > 0x500 ? a0 : 0x500) - 0x500) / 4, r1 = (int)((a1 < 0x600 ? a1 : 0x600) - 0x500 - 1) / 4;
        for (int start = r0 - 2; start <= r1; start++) {
            if (start >= 0 && start < 64) postSlot[start] = ~0u;
        }
    }
    if (a1 > 0x600 && a0 < 0x680) lightBase = ~0u;
    if (a1 > 0x100A && a0 < 0x100E) lightBase = ~0u;
    if (a1 > 0x101C && a0 < 0x1027) {
        projBase = ~0u;
        memset(clipValid, 0, sizeof(clipValid));
    }
}

// The draw record for the current register state.
// Draws whose vertices all lie beyond one side of the view get no indices, so
// the GPU shades none of their vertices.  GALAXY_CULL=0 turns it off.
// (galaxy63, Observatory: 22.4 -> 23.1 pictures a second, same pictures.)
static bool cullDraws() {
#ifdef PORT_SP
    static const bool on = !(getenv("GALAXY_CULL") && strcmp(getenv("GALAXY_CULL"), "0") == 0);
    return on;
#else
    return false;  // the VR camera sees more than the game's
#endif
}

// The sides of the view (left, right, bottom, top) a point is beyond, by the
// vertex shader's maths.  A margin keeps rounding from deciding.
u32 Builder::outside(const float* m, const float* p) const {
    float x = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
    float y = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
    float w = m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11];
    float margin = 0.001f * (fabsf(w) + fabsf(x) + fabsf(y));
    return (x < -w - margin ? 1u : 0u) | (x > w + margin ? 2u : 0u) | (y < -w - margin ? 4u : 0u) | (y > w + margin ? 8u : 0u);
}

const float* Builder::clipFor(u32 slot) {
    float* o = clipRows[slot];
    if (clipValid[slot]) return o;
    clipValid[slot] = true;
    const float* m = xfMem + slot * 12;
    float q[4];
    for (int i = 0; i < 4; i++) q[i] = bitsToFloat(xfRegs[0x20 + i]);
    bool ortho = xfRegs[0x26] & 1;
    for (int i = 0; i < 4; i++) {
        float one = i == 3 ? 1.0f : 0.0f;
        o[i] = q[0] * m[i] + q[1] * (ortho ? one : m[8 + i]);
        o[4 + i] = q[2] * m[4 + i] + q[3] * (ortho ? one : m[8 + i]);
        o[8 + i] = ortho ? one : -m[8 + i];
    }
    return o;
}

// GALAXY_FASTCLEAR (SP; 0 = off, 1 = glClear, 2 = a plain triangle): the game
// clears with full-screen quads, the depth through a Z texture (a shader that
// writes the depth per pixel) and the alpha with a constant colour.  galaxy93:
// 2-3.5 ms each on the GPU, two or three of them in every picture.
static int fastClear() {
#ifdef PORT_SP
    static const int v = debugEnv("GALAXY_FASTCLEAR") ? atoi(debugEnv("GALAXY_FASTCLEAR")) : 0;
    return v;
#else
    return 0;
#endif
}

// Marks a draw that does nothing but set the whole visible rectangle to one
// depth and/or colour.  Anything in doubt stays a draw.
void Builder::fillQuad(Item& it, const ShaderUid& uid, const Frame& f, u32 kind, const u32* vx, u32 flags, u32 count) {
    if (kind != 0x80 || count != 4 || it.blend || uid.numTevStages != 1 || uid.numIndStages || (flags & VF_POSMTX)) return;
    if ((uid.alphaFunc & 0x3F) != 0x3F || ((uid.alphaFunc >> 6) & 3) > 1) return;  // always (and / or) always
    if (((uid.fogSel >> 1) & 7) >= 2) return;
    u8 fill = 0;
    float z = 1.0f;
    if (it.depthTest) {
        if (it.depthFunc != GL_ALWAYS) return;
        if (it.depthWrite) {
            // A Z texture that replaces the depth, one value all over.
            if (((uid.zTex >> 2) & 3) != 2 || (uid.zTex & 3) != 2) return;
            if ((uid.tevAlpha[0] & 0xC) || (bp[0xF6] & 0xF) != 0x4 || (bp[0xF7] & 0xF) != 0xE) return;  // channels swapped
            u32 order = uid.tevOrder[0] & 0xFFF, map = order & 7;
            if (!((order >> 6) & 1) || it.tex[map] == ~0u || (it.tex[map] & 0x80000000u) || it.tex[map] >= f.textures.size()) return;
            const TexImage& im = *f.textures[it.tex[map]];
            if (im.width * im.height > 64 || im.rgba.size() < im.width * im.height || im.rgba.empty()) return;
            for (u32 px : im.rgba) {
                if (px != im.rgba[0]) return;
            }
            const u8* c = (const u8*)&im.rgba[0];
            u32 zv = ((u32)c[0] << 16 | (u32)c[1] << 8 | c[2]) + (bp[0xF4] & 0xFFFFFF);
            z = (float)((double)(zv & 0xFFFFFF) / 16777215.0);
            fill |= 2;
        }
    } else if (uid.zTex) {
        return;
    }
    float color[4] = {0, 0, 0, 0};
    if (it.colorMask) {
        PixelState px;
        fillPix(px);
        const u32 cc = uid.tevColor[0], ac = uid.tevAlpha[0];
        auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; };
        if (it.colorMask & 7) {
            // zero + (zero, zero, zero) + C0/C1/C2, clamped.
            u32 d = cc & 15;
            if (((cc >> 4) & 0xFFF) != 0xFFF || ((cc >> 16) & 3) || ((cc >> 18) & 1) || !((cc >> 19) & 1) || ((cc >> 20) & 3) || ((cc >> 22) & 3)) return;
            if (d != 2 && d != 4 && d != 6) return;
            for (int k = 0; k < 3; k++) color[k] = clamp01(px.tevReg[d / 2][k]);
        }
        if (it.colorMask & 8) {
            u32 d = (ac >> 4) & 7;
            if (it.dstAlpha) {
                color[3] = it.dstAlphaValue;
            } else {
                if (((ac >> 7) & 0x1FF) != 0x1FF || ((ac >> 16) & 3) || ((ac >> 18) & 1) || !((ac >> 19) & 1) || ((ac >> 20) & 3) || ((ac >> 22) & 3)) return;
                if (d >= 1 && d <= 3) {
                    color[3] = clamp01(px.tevReg[d][3]);
                } else if (d == 7) {
                    color[3] = 0.0f;
                } else if (d == 5) {
                    // The rasterised alpha: channel 0, unlit, from the
                    // material register or from four equal vertices.
                    u32 chan = (uid.tevOrder[0] >> 7) & 7, ctl = uid.alphaCtrl[0];
                    if (chan != 0 || !uid.numChans || ((ctl >> 1) & 1) || (ac & 3) || (bp[0xF6] & 0xF) != 0x4 || (bp[0xF7] & 0xF) != 0xE) return;
                    u32 a;
                    if (ctl & 1) {
                        if (!(flags & VF_CLR0)) return;
                        u32 at = 3 + ((flags & VF_NRM) ? 3 : 0) + ((flags & VF_NBT) ? 6 : 0), nw = vtxWords(flags);
                        a = vx[at] >> 24;  // (bytes r, g, b, a)
                        for (u32 v = 1; v < 4; v++) {
                            if (vx[v * nw + at] >> 24 != a) return;
                        }
                    } else {
                        a = xfRegs[0x0C] & 0xFF;
                    }
                    color[3] = a / 255.0f;
                } else {
                    return;
                }
            }
        }
        fill |= 1;
    }
    if (!fill) return;
    // The quad covers its viewport, and that the visible rectangle.
    if (it.vp[0] > (float)it.sc[0] || it.vp[1] > (float)it.sc[1] || it.vp[0] + it.vp[2] < (float)it.sc[2] || it.vp[1] + it.vp[3] < (float)it.sc[3]) return;
    u32 mtx = xfRegs[0x18] & 63;
    if (!(xfRegs[0x26] & 1) || mtx % 3) return;
    const float* clip = clipFor(mtx / 3);
    u32 corners = 0;
    const u32 nw = vtxWords(flags);
    for (u32 v = 0; v < 4; v++) {
        float q[3];
        memcpy(q, vx + v * nw, sizeof(q));
        float x = clip[0] * q[0] + clip[1] * q[1] + clip[2] * q[2] + clip[3], y = clip[4] * q[0] + clip[5] * q[1] + clip[6] * q[2] + clip[7];
        if (fabsf(x) < 0.998f || fabsf(y) < 0.998f) return;
        corners |= 1u << ((x > 0 ? 1 : 0) | (y > 0 ? 2 : 0));
    }
    if (corners != 15) return;
    it.fill = fill;
    memcpy(it.fillColor, color, sizeof(color));
    it.fillZ = z;
}

// True if one side of the view has all of these boxes beyond it.
bool Builder::boxesOffScreen(const StaticMesh::Bounds* boxes, size_t n) {
    u32 all = 15, def = xfRegs[0x18] & 63;
    for (size_t k = 0; k < n; k++) {
        const StaticMesh::Bounds& b = boxes[k];
        u32 mtx = b.mtx == ~0u ? def : b.mtx;
        if (mtx > 63 || mtx % 3) return false;
        const float* clip = clipFor(mtx / 3);
        for (int c = 0; c < 8 && all; c++) {
            float p[3] = {c & 1 ? b.hi[0] : b.lo[0], c & 2 ? b.hi[1] : b.lo[1], c & 4 ? b.hi[2] : b.lo[2]};
            all &= outside(clip, p);
        }
        if (!all) return false;
    }
    return n != 0;
}

// True if a draw's alpha test passes whatever its pixels are, worked out from
// the range each TEV input can have.  `byVertex`: that needed the vertex
// colours of this mesh, so it says nothing about other draws in this state.
bool Builder::alphaAlwaysPasses(const ShaderUid& u, const Frame& f, const StaticMesh* mesh, bool* byVertex) {
    struct Range {
        float lo, hi;
    };
    const Range any = {0.0f, 255.0f};
    *byVertex = false;
    auto swapsAlpha = [&](u32 table) { return ((u.ksel[table * 2 + 1] >> 2) & 3) != 3; };
    auto raster = [&](u32 chan) -> Range {
        if (chan > 1) return {0.0f, 0.0f};
        const bool has = u.vtxFlags & (VF_CLR0 << chan), lit = chan < u.numChans && ((u.alphaCtrl[chan] >> 1) & 1);
        Range mat = {255.0f, 255.0f};
        if (chan < u.numChans && !(u.alphaCtrl[chan] & 1)) {
            mat.lo = mat.hi = (float)(xfRegs[0x0C + chan] & 0xFF);
        } else if (has) {
            if (!mesh) return any;
            *byVertex = true;
            mat = {(float)mesh->alphaLo[chan], (float)mesh->alphaHi[chan]};
        }
        return lit ? Range{0.0f, mat.hi} : mat;
    };
    Range reg[4];
    for (int i = 0; i < 4; i++) reg[i].lo = reg[i].hi = roundf(s11(tevReg[i * 2] >> 12) * 255.0f);
    static const float frac[8] = {255, 223, 191, 159, 128, 96, 64, 32};
    u32 last = 0;
    for (u32 s = 0; s < u.numTevStages; s++) {
        const u32 order = (u.tevOrder[s / 2] >> ((s & 1) * 12)) & 0xFFF, ac = u.tevAlpha[s];
        const u32 ksel = ((u.ksel[s / 2] >> ((s & 1) * 10)) >> 9) & 31;
        Range tex = {0.0f, 0.0f}, konst = {0.0f, 0.0f};
        if ((order >> 6) & 1) {
            const u32 at = boundTex[order & 7];
            tex = any;
            if (at < f.textures.size() && !swapsAlpha((ac >> 2) & 3)) tex = {(float)f.textures[at]->alphaLo, (float)f.textures[at]->alphaHi};
        }
        if (ksel < 8) {
            konst.lo = konst.hi = frac[ksel];
        } else if (ksel >= 16) {
            const u32 k = (ksel - 16) & 3, comp = (ksel - 16) >> 2, lo = tevKonst[k * 2], hi = tevKonst[k * 2 + 1];
            konst.lo = konst.hi = (float)((comp == 0 ? lo : comp == 1 ? hi >> 12 : comp == 2 ? hi : lo >> 12) & 0xFF);
        }
        auto in = [&](u32 sel) -> Range {
            if (sel < 4) return reg[sel];
            if (sel == 4) return tex;
            if (sel == 5) return swapsAlpha(ac & 3) ? any : raster((order >> 7) & 7);
            return sel == 6 ? konst : Range{0.0f, 0.0f};
        };
        auto low8 = [&](Range r) { return r.lo < 0.0f || r.hi > 255.0f ? any : r; };  // (A, B and C keep 8 bits)
        const Range a = low8(in((ac >> 13) & 7)), b = low8(in((ac >> 10) & 7)), c = low8(in((ac >> 7) & 7)), d = in((ac >> 4) & 7);
        const u32 bias = (ac >> 16) & 3, sub = (ac >> 18) & 1, clampv = (ac >> 19) & 1, scale = (ac >> 20) & 3, dest = (ac >> 22) & 3;
        Range o;
        if (bias == 3) {
            o = {d.lo, d.hi + c.hi};
        } else {
            // a + (b - a) * c is linear in each input: its extremes are at the corners.
            float lo = 1e9f, hi = -1e9f;
            for (int k = 0; k < 8; k++) {
                const float x = k & 1 ? a.hi : a.lo, y = k & 2 ? b.hi : b.lo, z = (k & 4 ? c.hi : c.lo) / 255.0f, v = x + (y - x) * z;
                lo = fminf(lo, v);
                hi = fmaxf(hi, v);
            }
            static const float add[3] = {0.0f, 128.0f, -128.0f}, mul[4] = {1.0f, 2.0f, 4.0f, 0.5f};
            const bool exact = lo == hi && d.lo == d.hi && lo == floorf(lo) && scale == 0;
            o.lo = (d.lo + add[bias] + (sub ? -hi : lo)) * mul[scale];
            o.hi = (d.hi + add[bias] + (sub ? -lo : hi)) * mul[scale];
            if (!exact) o.lo -= 2.0f * fmaxf(mul[scale], 1.0f), o.hi += 2.0f * fmaxf(mul[scale], 1.0f);  // rounding
        }
        const float min = clampv ? 0.0f : -1024.0f, max = clampv ? 255.0f : 1023.0f;
        reg[dest] = {fminf(fmaxf(o.lo, min), max), fminf(fmaxf(o.hi, min), max)};
        last = dest;
    }
    const Range out = reg[last];
    if (out.lo < 0.0f || out.hi > 255.0f) return false;
    auto sure = [&](u32 func, float ref) {  // 1 passes, 0 fails, -1 depends
        switch (func) {
        case 0: return 0;
        case 1: return out.hi < ref ? 1 : out.lo >= ref ? 0 : -1;
        case 3: return out.hi <= ref ? 1 : out.lo > ref ? 0 : -1;
        case 4: return out.lo > ref ? 1 : out.hi <= ref ? 0 : -1;
        case 6: return out.lo >= ref ? 1 : out.hi < ref ? 0 : -1;
        case 7: return 1;
        default: return -1;
        }
    };
    const int t0 = sure(u.alphaFunc & 7, (float)(bp[0xF3] & 0xFF)), t1 = sure((u.alphaFunc >> 3) & 7, (float)((bp[0xF3] >> 8) & 0xFF));
    const u32 logic = (u.alphaFunc >> 6) & 3;
    const bool pass = logic == 0 ? t0 == 1 && t1 == 1 : logic == 1 ? t0 == 1 || t1 == 1 : false;
    if (!pass && alphaTold.size() < 24) {
        const u32 map = u.tevOrder[0] & 7, at = boundTex[map];
        const u64 key = ((u64)at << 32) ^ (u64)(uintptr_t)mesh;
        if (alphaTold.insert(key).second) {
            const TexImage* im = at < f.textures.size() ? f.textures[at].get() : nullptr;
            const Range r = raster((u.tevOrder[0] >> 7) & 7);
            port_log("alphaskip: kept for a mesh of %zu triangles: result %.0f to %.0f, test %02x with %u and %u; first texture %ux%u, alpha %u to %u; vertex alpha %.0f to %.0f",
                     mesh ? mesh->indices.size() / 3 : (size_t)0, out.lo, out.hi, u.alphaFunc, bp[0xF3] & 0xFF, (bp[0xF3] >> 8) & 0xFF, im ? im->width : 0,
                     im ? im->height : 0, im ? im->alphaLo : 0, im ? im->alphaHi : 0, r.lo, r.hi);
        }
    }
    return pass;
}

// GALAXY_MESHCHUNK: the pieces of a mesh in view, neighbours joined.  A single
// hidden piece between two visible ones is drawn along: a draw call costs more.
void Builder::meshParts(Item& it, const StaticMesh& mesh) {
    const u32 at = (u32)meshRuns.size(), total = (u32)mesh.indices.size();
    u32 drawn = 0, hidden = 0;
    bool gap = true;
    const StaticMesh::Chunk* skipped = nullptr;
    for (const StaticMesh::Chunk& c : mesh.chunks) {
        if (boxesOffScreen(mesh.chunkBounds.data() + c.box, c.boxes)) {
            hidden += c.count;
            gap = gap || skipped;
            skipped = gap ? nullptr : &c;
            continue;
        }
        if (gap) {
            meshRuns.push_back({c.first, c.count, c.minVertex, c.maxVertex});
        } else {
            MeshRun& r = meshRuns.back();
            if (skipped) {
                r.minVertex = std::min(r.minVertex, skipped->minVertex);
                r.maxVertex = std::max(r.maxVertex, skipped->maxVertex);
            }
            r.minVertex = std::min(r.minVertex, c.minVertex);
            r.maxVertex = std::max(r.maxVertex, c.maxVertex);
            r.count = c.first + c.count - r.first;
        }
        gap = false;
        skipped = nullptr;
    }
    for (size_t k = at; k < meshRuns.size(); k++) drawn += meshRuns[k].count;
    chunkMeshes++;
    chunkTris += total / 3;
    chunkTrisHidden += hidden / 3;
    if (meshChunks() != 1 || drawn == total) {
        meshRuns.resize(at);
        chunkRuns++;
        return;
    }
    chunkRuns += (u32)meshRuns.size() - at;
    it.run = at;
    it.runs = (u32)meshRuns.size() - at;
    it.idxCount = drawn;  // (0: no piece is in view)
}

// True if one side of the view has all of a draw's vertices beyond it.  Ends
// at the first vertices that show otherwise, so drawn geometry costs little.
bool Builder::offScreen(const StaticMesh* mesh, const u32* vx, u32 flags, u32 count) {
    u32 all = 15, def = xfRegs[0x18] & 63;
    if (mesh) {
        return boxesOffScreen(mesh->bounds.data(), mesh->bounds.size());
    }
    u32 nw = vtxWords(flags);
    // The next draw's vertices follow on.  Waiting for a draw's first vertex
    // was 44% of this function (galaxy91, Observatory).
    for (u32 ahead = 0; ahead < 4; ahead++) __builtin_prefetch(vx + count * nw + ahead * 32);
    for (u32 v = 0; v < count; v++, vx += nw) {
        u32 mtx = (flags & VF_POSMTX) ? vx[3] : def;
        if (mtx > 63 || mtx % 3) return false;
        const float* clip = clipFor(mtx / 3);
        float p[3];
        memcpy(p, vx, sizeof(p));
        all &= outside(clip, p);
        if (!all) return false;
    }
    return true;
}

u32 Builder::drawRecord(bool useVr, bool sky, bool pointer, bool dualTex, u32 numTexGens, u32 pix) {
    u32 rec[kRecWords];
    memset(rec, 0, sizeof(rec));
    for (int i = 0; i < 22; i++) {
        if (posSlot[i] == ~0u) posSlot[i] = appendRows(xfMem + i * 12, 3, 4);
        rec[kRecPosSlots + i] = posSlot[i];
    }
    for (int i = 0; i < 11; i++) {
        if (nrmSlot[i] == ~0u) nrmSlot[i] = appendRows(xfMem + 0x400 + i * 9, 3, 3);
        rec[kRecNrmSlots + i] = nrmSlot[i];
    }
    if (dualTex) {
        for (u32 i = 0; i < numTexGens && i < 8; i++) {
            u32 p = xfRegs[0x50 + i] & 63;
            if (postSlot[p] == ~0u) postSlot[p] = appendRows(xfMem + 0x500 + p * 4, 3, 4);
            rec[kRecPost + i] = postSlot[p];
        }
    }
    if (lightBase == ~0u) {
        LightState ls;
        fillLights(ls);
        lightBase = addState(&ls.lights[0][0][0], sizeof(ls) / 16);
    }
    if (projBase == ~0u) {
        ProjState ps;
        fillProj(ps);
        projBase = addState(&ps.proj[0][0], sizeof(ps) / 16);
    }
    if (pixUniforms()) {
        pixBase = pixMixed() ? pix : 0;  // (with GALAXY_PIXUNI=1 nothing reads it)
    } else if (pixBase == ~0u) {
        PixelState px;
        fillPix(px);
        pixBase = addState(&px.tevReg[0][0], sizeof(px) / 16);
    }
    rec[kRecLights] = lightBase;
    rec[kRecProj] = projBase;
    rec[kRecPixel] = pixBase;
    rec[kRecMtxIdxA] = xfRegs[0x18];
    rec[kRecMtxIdxB] = xfRegs[0x19];
    rec[kRecFlags] = (useVr ? 1u : 0u) | (useVr && sky ? 2u : 0u) | (pointer ? 4u : 0u);
    size_t n = recs.size();
    if (n >= kRecWords && memcmp(&recs[n - kRecWords], rec, sizeof(rec)) == 0) {
        return (u32)(n / kRecWords) - 1;
    }
    recs.insert(recs.end(), rec, rec + kRecWords);
    return (u32)(n / kRecWords);
}

// Texgens of a 3D draw that map each position to the spot where it lands on
// the screen: how water and heat haze sample a capture of the screen.  In VR
// that capture holds the eye's view, so the shader swaps these coordinates
// for the eye's screen position.  Tested with points in front of the camera
// rather than the draw's own vertices, because a planar mirror's texgen
// (which samples a capture made from the mirrored camera) also matches on
// the mirror plane itself.
u32 Builder::screenTexGens(const Item& it, const u32* vx, const ShaderUid& uid) {
    u32 candidates = 0;
    for (u32 i = 0; i < uid.numTexGens && i < 8; i++) {
        u32 info = uid.texMtxInfo[i];
        bool stq = (info >> 1) & 1, regular = ((info >> 4) & 7) == 0, fromPos = ((info >> 7) & 31) == 0;
        if (stq && regular && fromPos) candidates |= 1u << i;
    }
    if (!candidates) return 0;

    // Matrix indices of the draw's first vertex.
    u32 mA = xfRegs[0x18], mB = xfRegs[0x19];
    u32 off = 3, pidx = mA & 63;
    if (it.flags & VF_POSMTX) pidx = vx[off++];
    if (it.flags & VF_NRM) off += 3;
    if (it.flags & VF_NBT) off += 6;
    if (it.flags & VF_CLR0) off++;
    if (it.flags & VF_CLR1) off++;
    for (int t = 0; t < 8; t++) {
        if (it.flags & (VF_TEX0 << t)) off += 2;
    }
    const u32* texmtxIdx = (it.flags & VF_TEXMTX) ? vx + off : nullptr;
    if (pidx > 61) return 0;

    // Model space <- view space: invert the position matrix.
    const float* m = xfMem + pidx * 4;
    float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], g = m[6], h = m[8], k = m[9], l = m[10];
    float det = a * (e * l - g * k) - b * (d * l - g * h) + c * (d * k - e * h);
    if (!(fabsf(det) > 1e-20f)) return 0;
    float inv[9] = {(e * l - g * k) / det, (c * k - b * l) / det, (b * g - c * e) / det, (g * h - d * l) / det, (a * l - c * h) / det,
                    (c * d - a * g) / det, (d * k - e * h) / det, (b * h - a * k) / det, (a * e - b * d) / det};
    ProjState ps;
    fillProj(ps);

    static const float kView[3][3] = {{0.0f, 0.0f, -500.0f}, {120.0f, -80.0f, -1500.0f}, {-900.0f, 500.0f, -6000.0f}};
    u32 mask = candidates;
    for (int p = 0; p < 3 && mask; p++) {
        const float* v = kView[p];
        float rel[3] = {v[0] - m[3], v[1] - m[7], v[2] - m[11]};
        float mp[4] = {inv[0] * rel[0] + inv[1] * rel[1] + inv[2] * rel[2], inv[3] * rel[0] + inv[4] * rel[1] + inv[5] * rel[2],
                       inv[6] * rel[0] + inv[7] * rel[1] + inv[8] * rel[2], 1.0f};
        float clip[4];
        for (int r = 0; r < 4; r++) clip[r] = ps.proj[r][0] * v[0] + ps.proj[r][1] * v[1] + ps.proj[r][2] * v[2] + ps.proj[r][3];
        if (!(clip[3] > 0.0f)) return 0;
        float sx = (it.vp[0] + (clip[0] / clip[3] * 0.5f + 0.5f) * it.vp[2]) / nativeW;
        float sy = (it.vp[1] + (0.5f - clip[1] / clip[3] * 0.5f) * it.vp[3]) / nativeH;
        for (u32 i = 0; i < 8; i++) {
            if (!((mask >> i) & 1)) continue;
            u32 info = uid.texMtxInfo[i];
            u32 midx = texmtxIdx ? (texmtxIdx[i / 4] >> ((i % 4) * 8)) & 255 : i < 4 ? (mA >> (6 * (i + 1))) & 63 : (mB >> (6 * (i - 4))) & 63;
            float src[4] = {mp[0], mp[1], ((info >> 2) & 1) ? mp[2] : 1.0f, 1.0f};
            float tc[3];
            bool ok = midx <= 61;
            for (int r = 0; ok && r < 3; r++) {
                const float* row = xfMem + (midx + r) * 4;
                tc[r] = row[0] * src[0] + row[1] * src[1] + row[2] * src[2] + row[3] * src[3];
            }
            if (ok && uid.dualTex) {
                u32 post = xfRegs[0x50 + i];
                if ((post >> 8) & 1) {
                    float len = sqrtf(tc[0] * tc[0] + tc[1] * tc[1] + tc[2] * tc[2]);
                    if (len > 0.0f) tc[0] /= len, tc[1] /= len, tc[2] /= len;
                }
                const float* pm = xfMem + 0x500 + (post & 63) * 4;
                float t2[3];
                for (int r = 0; r < 3; r++) t2[r] = pm[r * 4] * tc[0] + pm[r * 4 + 1] * tc[1] + pm[r * 4 + 2] * tc[2] + pm[r * 4 + 3];
                memcpy(tc, t2, sizeof(tc));
            }
            ok = ok && fabsf(tc[2]) > 1e-6f && fabsf(tc[0] / tc[2] - sx) < 0.01f && fabsf(tc[1] / tc[2] - sy) < 0.01f;
            if (!ok) mask &= ~(1u << i);
        }
    }
    return mask;
}

// ---------------------------------------------------------------------------
// Prepare: frame recording -> item list + GPU buffers
// ---------------------------------------------------------------------------
static bool isTevColorReg(u32 reg) { return reg >= 0xE0 && reg <= 0xE7; }

u32 Builder::pixelStateFor(u32 uid) {
    static_assert(sizeof(PixelState) == kPixelRows * 16, "usedPixelState()");
    if (pixDirty) {
        fillPix(pix);
        pixDirty = false;
        pixSerial++;
    }
    if (uid >= pixLast.size()) pixLast.resize(uids.size());
    PixLast& last = pixLast[uid];
    if (last.serial == pixSerial) return last.base;
    if (!last.used) {
        auto used = pixUsed.find(uids[uid]);
        if (used == pixUsed.end()) {
            PixUsed u;
            usedPixelState(uids[uid], u.comps);
            used = pixUsed.emplace(uids[uid], u).first;
        }
        last.used = &used->second;  // (map nodes stay where they are)
    }
    float v[kPixelRows][4];
    memcpy(v, &pix, sizeof(v));
    for (u32 r = 0; r < kPixelRows; r++) {
        for (int c = 0; c < 4; c++) {
            if (!(last.used->comps[r] >> c & 1)) v[r][c] = 0.0f;
        }
    }
    u32 base = addState(&v[0][0], kPixelRows);
    last.serial = pixSerial;
    last.base = base;
    return base;
}

u32 Builder::uidFor(const ShaderUid& uid) {
    auto it = uidIndex.find(uid);
    if (it != uidIndex.end()) return it->second;
    u32 i = (u32)uids.size();
    uids.push_back(uid);
    uidIndex.emplace(uid, i);
    return i;
}

// Index list of a GX primitive of `count` vertices from `base`.
void Builder::appendIndices(u32 kind, u32 base, u32 count) {
    u32 n;
    switch (kind) {
    case 0x80:
    case 0x88:  // quads
        n = count / 4 * 6;
        break;
    case 0x90:  // triangles
        n = count / 3 * 3;
        break;
    case 0x98:  // strip
    case 0xA0:  // fan
        n = count >= 3 ? (count - 2) * 3 : 0;
        break;
    case 0xA8:  // lines
        n = count / 2 * 2;
        break;
    case 0xB0:  // line strip
        n = count >= 2 ? (count - 1) * 2 : 0;
        break;
    default:  // points
        n = count;
        break;
    }
    size_t at = indices.size();
    indices.resize(at + n);
    u32* o = indices.data() + at;
    switch (kind) {
    case 0x80:
    case 0x88:
        for (u32 v = base; v + 4 <= base + count; v += 4, o += 6) {
            o[0] = v, o[1] = v + 1, o[2] = v + 2, o[3] = v, o[4] = v + 2, o[5] = v + 3;
        }
        break;
    case 0x98:  // GL winding order: odd triangles swap their first two
        for (u32 i = 0; i + 2 < count; i++, o += 3) {
            o[0] = base + i + (i & 1), o[1] = base + i + 1 - (i & 1), o[2] = base + i + 2;
        }
        break;
    case 0xA0:
        for (u32 i = 1; i + 1 < count; i++, o += 3) {
            o[0] = base, o[1] = base + i, o[2] = base + i + 1;
        }
        break;
    case 0xB0:
        for (u32 i = 0; i + 1 < count; i++, o += 2) {
            o[0] = base + i, o[1] = base + i + 1;
        }
        break;
    default:  // triangles, lines, points: the vertices in order
        for (u32 i = 0; i < n; i++) {
            o[i] = base + i;
        }
        break;
    }
}

void Builder::build(std::shared_ptr<const Frame> frame, Prepared& out) {
    const Frame& f = *frame;
    trimItems.empty(items);
    uids.clear();
    uidIndex.clear();
    trimRows.empty(rows);
    trimRecs.empty(recs);
    trimStates.empty(states);
    trimVtxRec.empty(vtxRec);
    trimIndices.empty(indices);
    meshRuns.clear();
    stateIndex.clear();
    pixLast.clear();
    pixSerial = 0;
    pixDirty = true;
    memcpy(bp, f.startBp, sizeof(bp));
    memcpy(tevReg, f.startTevReg, sizeof(tevReg));
    memcpy(tevKonst, f.startTevKonst, sizeof(tevKonst));
    memcpy(xfRegs, f.startXfRegs, sizeof(xfRegs));
    memcpy(xfMem, f.startXfMem, sizeof(xfMem));
    if (affineKeys()) findPostOnes(0, 64);
    for (u32& v : posSlot) v = ~0u;
    memset(clipValid, 0, sizeof(clipValid));
    for (u32& v : nrmSlot) v = ~0u;
    for (u32& v : postSlot) v = ~0u;
    lightBase = projBase = pixBase = ~0u;
    inHud = false;
    inSky = false;
    inPlayer = false;
    inPointer = false;
    uidDirty = true;
    lastUidFlags = ~0u;
    drawStateDirty = true;
    cam = CameraInfo();
    for (u32& t : boundTex) t = ~0u;
    clearAR = f.startBp[0x4F];
    clearGB = f.startBp[0x50];
    clearZ = f.startBp[0x51] & 0xFFFFFF;
    biasMaps = 0;
    for (u32 m = 0; m < 8; m++) biasMaps |= mapHasLodBias(f.startBp, m) ? 1u << m : 0;
    u32 ordinal = 0;

    // GALAXY_SAMESTATE=0: writes that change nothing count too, as before.
    static const bool skipSame = !(getenv("GALAXY_SAMESTATE") && strcmp(getenv("GALAXY_SAMESTATE"), "0") == 0);
    const u32* c = f.cmds.data();
    const u32* end = c + f.cmds.size();
    while (c < end) {
        u32 op = *c++;
        // Register writes and bindings count only when they change something:
        // the game sends many values again, and each draw after a change has
        // its whole state worked out anew.
        if (op != CMD_DRAW && ((op != CMD_XF && op != CMD_BP && op != CMD_TEX) || !skipSame)) {
            drawStateDirty = true;
        }
        switch (op) {
        case CMD_XF: {
            u32 addr = c[0], count = c[1];
            c += 2;
            if (skipSame) {
                bool same = addr + count <= 0x1100;
                for (u32 i = 0; i < count && same; i++) {
                    u32 a = addr + i, have;
                    if (a < 0x1000) {
                        memcpy(&have, &xfMem[a], 4);
                    } else {
                        have = xfRegs[a - 0x1000];
                    }
                    same = have == c[i];
                }
                if (same) {
                    c += count;
                    sameWrites++;
                    break;
                }
                drawStateDirty = true;
            }
            for (u32 i = 0; i < count; i++) {
                u32 a = addr + i;
                if (a < 0x1000) {
                    xfMem[a] = bitsToFloat(c[i]);
                } else if (a < 0x1100) {
                    xfRegs[a - 0x1000] = c[i];
                }
            }
            invalidateXf(addr, addr + count);
            // Registers in the shader key: channel counts and controls, dual
            // texture, texgen count and texgens.
            auto touches = [&](u32 lo, u32 hi) { return addr < hi && addr + count > lo; };
            if (touches(0x1009, 0x100A) || touches(0x100E, 0x1013) || touches(0x103F, 0x1048) || touches(0x1050, 0x1058)) {
                uidDirty = true;
            }
            if (affineKeys() && touches(0x500, 0x600)) findPostOnes(addr > 0x500 ? (addr - 0x500) / 4 : 0, (std::min(addr + count, 0x600u) - 0x500 + 3) / 4);
            c += count;
            break;
        }
        case CMD_BP: {
            u32 v = *c++;
            u32 reg = v >> 24;
            if (skipSame) {
                // (A TEV colour address holds two registers, register and
                // konst, told apart by the value.)
                u32 have = !isTevColorReg(reg) ? bp[reg] : (v & 0x800000) ? tevKonst[reg - 0xE0] : tevReg[reg - 0xE0];
                bp[reg] = v & 0xFFFFFF;
                if (have == (v & 0xFFFFFF)) {
                    sameWrites++;
                    break;
                }
                drawStateDirty = true;
            }
            bp[reg] = v & 0xFFFFFF;
            if (isTevColorReg(reg)) {
                trackTevColorWrite(tevReg, tevKonst, reg, v & 0xFFFFFF);
            }
            // Registers that feed the pixel state.
            // (0x80-0x83 and 0xA0-0xA3: the textures' LOD bias.)
            if ((reg >= 0x06 && reg <= 0x0E) || (reg >= 0x80 && reg <= 0x83) || (reg >= 0xA0 && reg <= 0xA3) || (reg >= 0x88 && reg <= 0x8B) ||
                (reg >= 0xA8 && reg <= 0xAB) || (reg >= 0xE0 && reg <= 0xE7) ||
                (reg >= 0xEE && reg <= 0xF4)) {
                pixBase = ~0u;
                pixDirty = true;
            }
            // Registers in the shader key (makeShaderUid).
            // (0x80-0x87 and 0xA0-0xA7: only whether a texture has a LOD bias.)
            if ((reg & 0xD8) == 0x80) {
                u32 map = (reg & 3) | ((reg & 0x20) >> 3), bit = mapHasLodBias(bp, map) ? 1u << map : 0;
                if ((biasMaps & (1u << map)) != bit) {
                    biasMaps ^= 1u << map;
                    uidDirty = true;
                }
            }
            if (reg == 0x00 || (reg >= 0x10 && reg <= 0x1F) || (reg >= 0x25 && reg <= 0x2F) || reg == 0x43 || (reg >= 0xC0 && reg <= 0xDF) ||
                reg == 0xF1 || reg == 0xF3 || (reg >= 0xF5 && reg <= 0xFD)) {
                uidDirty = true;
            }
            break;
        }
        case CMD_TEX:
            if (skipSame && boundTex[c[0] & 7] != c[1]) drawStateDirty = true;
            boundTex[c[0] & 7] = c[1];
            c += 2;
            break;
        case CMD_TEX_EFB:
            // The copy's address, and whether it is a kept copy (CMD_TEX_EFB).
            boundTex[c[0] & 7] = 0x80000000u | ((c[0] & 0x100) ? 0x40000000u : 0u) | (c[4] >> 5);
            c += 5;
            break;
        case CMD_MARKER: {
            Item it{};
            it.type = IT_MARKER;
            it.marker = *c++;
            if (it.marker == MARK_HUD_BEGIN) inHud = true;
            if (it.marker == MARK_HUD_END) inHud = false;
            if (it.marker == MARK_SKY_BEGIN) inSky = true;
            if (it.marker == MARK_SKY_END) inSky = false;
            if (it.marker == MARK_PLAYER_BEGIN || it.marker == MARK_PLAYER_END) {
                inPlayer = it.marker == MARK_PLAYER_BEGIN;
                drawStateDirty = true;  // no batch spans the marker
            }
            if (it.marker == MARK_POINTER_BEGIN || it.marker == MARK_POINTER_END) {
                inPointer = it.marker == MARK_POINTER_BEGIN;
                drawStateDirty = true;  // the draw record changes
            }
            items.push_back(it);
            break;
        }
        case CMD_CAMERA: {
            if (!cam.valid) {
                cam.valid = true;
                memcpy(cam.view, c, 12 * 4);
                memcpy(cam.pos, c + 12, 3 * 4);
                memcpy(cam.watch, c + 15, 3 * 4);
                memcpy(cam.up, c + 18, 3 * 4);
                memcpy(cam.watchUp, c + 21, 3 * 4);
                memcpy(&cam.fovy, c + 24, 4);
                cam.flags = c[25];
                memcpy(&cam.aspect, c + 26, 4);
                memcpy(cam.player, c + 27, 3 * 4);
                memcpy(cam.playerUp, c + 30, 3 * 4);
            }
            c += kCameraWords;
            break;
        }
        case CMD_EFB_COPY: {
            Item it{};
            it.type = IT_COPY;
            memcpy(it.copy, c, sizeof(it.copy));
            it.copyPixFmt = bp[0x43];
            it.copyCmode = bp[0x41];
            it.copyZmode = bp[0x40];
            c += 10;
            items.push_back(it);
            // The XFB copy's source rectangle tells us the native EFB size.
            if ((it.copy[9] >> 14) & 1) {
                nativeW = (it.copy[2] & 0x3FF) + 1;
                nativeH = ((it.copy[2] >> 10) & 0x3FF) + 1;
            }
            break;
        }
        case CMD_MESH:
        case CMD_DRAW: {
            // A static mesh goes through the same state work as a draw and
            // is always a batch of its own.
            const StaticMesh* mesh = op == CMD_MESH ? f.meshes[c[0]].get() : nullptr;
            u32 prim = mesh ? 0x90 : c[0], flags = mesh ? mesh->flags : c[1], first = mesh ? 0 : c[2], count = mesh ? 1 : c[3];
            c += mesh ? 1 : 4;
            if (!count) break;
            u32 kind = prim & 0xF8;
            GLenum glPrim = kind <= 0xA0 ? GL_TRIANGLES : kind <= 0xB0 ? GL_LINES : GL_POINTS;
            // Off screen: everything but its indices goes on as usual, so the
            // batches around it stay as they are.
            bool culled = cullDraws() && glPrim == GL_TRIANGLES && offScreen(mesh, mesh ? nullptr : f.verts.data() + first, flags, count);
            if (culled) {
                culledDraws += mesh ? mesh->draws : 1;
                culledVerts += mesh ? (u32)(mesh->words.size() / vtxWords(flags)) : count;
                culledMeshes += mesh != nullptr;
            }
            // (A mesh never joins: taken for a one-vertex draw here, it was
            // left out of the picture.)
            if (mesh && !drawStateDirty && lastDrawReusable && flags == lastDrawFlags && glPrim == lastDrawPrim) reusedMeshes++;
            if (!mesh && !drawStateDirty && lastDrawReusable && flags == lastDrawFlags && glPrim == lastDrawPrim && !items.empty() &&
                items.back().type == IT_DRAW) {
                Item* b = &items.back();
                if (b->endWord != first) {
                    // Same state, vertices elsewhere: a new batch like the last.
                    Item it = *b;
                    it.firstWord = first;
                    it.firstOrdinal = ordinal;
                    it.idxOffset = (u32)indices.size();
                    it.idxCount = 0;
                    it.draws = 0;
                    it.mesh = nullptr;
                    it.runs = 0;
                    it.pix = lastDrawPix;
                    it.pixDiffers = false;
                    items.push_back(it);
                    b = &items.back();
                }
                vtxRec.insert(vtxRec.end(), count, lastDrawRec);
                if (!culled) appendIndices(kind, ordinal - b->firstOrdinal, count);
                ordinal += count;
                b->idxCount = (u32)indices.size() - b->idxOffset;
                b->endWord = first + count * vtxWords(flags);
                b->draws++;
                break;
            }
            Item it{};
            it.type = IT_DRAW;
            it.flags = flags;
            it.hud = inHud;
            it.player = inPlayer;
            it.sky = inSky;
            it.prim = glPrim;
            it.lineSize = glPrim == GL_LINES ? (u8)(bp[0x22] & 0xFF) : 0;
            // Viewport (native EFB coordinates, top-left origin).
            float sx = bitsToFloat(xfRegs[0x1A]), sy = bitsToFloat(xfRegs[0x1B]);
            float ox = bitsToFloat(xfRegs[0x1D]), oy = bitsToFloat(xfRegs[0x1E]);
            float xoff = (float)((bp[0x59] & 0x3FF) * 2), yoff = (float)(((bp[0x59] >> 10) & 0x3FF) * 2);
            it.vp[0] = ox - fabsf(sx) - xoff;
            it.vp[1] = oy - fabsf(sy) - yoff;
            it.vp[2] = 2.0f * fabsf(sx);
            it.vp[3] = 2.0f * fabsf(sy);
            int soffX = (int)xoff, soffY = (int)yoff;
            it.sc[0] = (int)((bp[0x20] >> 12) & 0x7FF) - soffX;
            it.sc[1] = (int)(bp[0x20] & 0x7FF) - soffY;
            it.sc[2] = (int)((bp[0x21] >> 12) & 0x7FF) - soffX + 1;
            it.sc[3] = (int)(bp[0x21] & 0x7FF) - soffY + 1;

            bool perspective = !(xfRegs[0x26] & 1);
            bool fullscreen = it.vp[0] <= 1.0f && it.vp[1] <= 1.0f && it.vp[2] >= (float)nativeW - 2.0f && it.vp[3] >= (float)nativeH - 2.0f;
            // The VR camera applies to the main 3D scene: perspective,
            // full-screen draws after the frame's camera.
            it.useVr = perspective && fullscreen && !inHud && cam.valid;

            const bool meshForm = mesh && meshUniforms() && !(flags & (VF_POSMTX | VF_TEXMTX));
            const u32 uidFlags = flags | (meshForm ? 0x80000000u : 0);
            if (uidDirty || uidFlags != lastUidFlags || inHud != lastUidHud) {
                ShaderUid uid = makeShaderUid(bp, xfRegs, flags, inHud);
                if (meshForm) uid.hud |= kUidMesh;
                if (affineKeys() && uid.dualTex) {
                    for (u32 i = 0; i < uid.numTexGens && i < 8; i++) {
                        u32 info = uid.texMtxInfo[i], p = xfRegs[0x50 + i] & 63;
                        bool two = ((info >> 4) & 7) == 0 && !((info >> 1) & 1), keeps = p < 62 && ((postOnes >> (p + 2)) & 1);
                        if (two && keeps && !(uid.postMtxInfo[i] & 0x100)) uid.postMtxInfo[i] |= kPostKeepsOne;
                        texGens++;
                        texGensPlain += (uid.postMtxInfo[i] & kPostKeepsOne) != 0;
                        texGensPost += p != 61;
                    }
                }
                // Screen texgens depend on each draw's matrices: such keys
                // are never reused.
                bool perDraw = false;
                for (u32 i = 0; i < uid.numTexGens && i < 8; i++) {
                    u32 info = uid.texMtxInfo[i];
                    perDraw |= ((info >> 1) & 1) && ((info >> 4) & 7) == 0 && ((info >> 7) & 31) == 0;
                }
                if (it.useVr && perDraw) {
                    uid.screenTexGens = screenTexGens(it, mesh ? mesh->words.data() : f.verts.data() + first, uid);
                }
                it.uid = uidFor(uid);
                uidDirty = perDraw;
                lastUid = it.uid;
                lastUidFlags = uidFlags;
                lastUidHud = inHud;
            } else {
                it.uid = lastUid;
            }
            bool alphaByVertex = false;
            if (alphaSkip() && (uids[it.uid].alphaFunc & 63) != 63 && ((bp[0x40] >> 4) & 1) && !(bp[0x41] & 1)) {
                alphaTests++;
                if (alphaAlwaysPasses(uids[it.uid], f, mesh, &alphaByVertex)) {
                    alphaPass++;
                    if (alphaSkip() == 1) {
                        ShaderUid plain = uids[it.uid];
                        plain.alphaFunc = 0x7F;
                        it.uid = uidFor(plain);
                    } else {
                        alphaByVertex = false;
                    }
                }
            }
            const ShaderUid& uid = uids[it.uid];

            // GL state.
            u32 cm = bp[0x41];
            it.colorMask = (((cm >> 3) & 1) ? 7 : 0) | (((cm >> 4) & 1) ? 8 : 0);
            if ((bp[0x43] & 7) != 1) {  // no alpha channel in the EFB
                it.colorMask &= 7;
            }
            it.blend = cm & 1;
            static const GLenum srcF[8] = {GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA,
                                           GL_ONE_MINUS_DST_ALPHA};
            static const GLenum dstF[8] = {GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA,
                                           GL_ONE_MINUS_DST_ALPHA};
            if ((cm >> 11) & 1) {  // subtract: dst - src
                it.blend = 1;
                it.srcRGB = GL_ONE;
                it.dstRGB = GL_ONE;
                it.eq = GL_FUNC_REVERSE_SUBTRACT;
            } else {
                it.srcRGB = srcF[(cm >> 8) & 7];
                it.dstRGB = dstF[(cm >> 5) & 7];
                it.eq = GL_FUNC_ADD;
            }
            it.dstAlpha = (bp[0x42] >> 8) & 1;
            it.dstAlphaValue = (bp[0x42] & 0xFF) / 255.0f;
            u32 zm = bp[0x40];
            it.depthTest = zm & 1;
            it.depthWrite = (zm >> 4) & 1;
            static const GLenum zf[8] = {GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS};
            it.depthFunc = zf[(zm >> 1) & 7];
            u32 cull = (bp[0x00] >> 14) & 3;
            it.cull = cull != 0;
            it.cullFace = cull == 1 ? GL_FRONT : cull == 2 ? GL_BACK : GL_FRONT_AND_BACK;

            it.texMask = usedTexUnits(bp);
            static const u8 m0[8] = {0x80, 0x81, 0x82, 0x83, 0xA0, 0xA1, 0xA2, 0xA3};
            for (int t = 0; t < 8; t++) {
                bool used = (it.texMask >> t) & 1;
                it.tex[t] = used ? boundTex[t] : ~0u;
                it.texMode0[t] = used ? bp[m0[t]] : 0;
                it.texMode1[t] = used ? bp[m0[t] + 4] : 0;
            }

            it.pix = pixUniforms() ? pixelStateFor(it.uid) : 0;
            u32 rec = drawRecord(it.useVr, inSky, inPointer, uid.dualTex != 0, uid.numTexGens, it.pix);
            u32 firstOrdinal = ordinal;
            if (!mesh) {
                ordinal += count;
                vtxRec.insert(vtxRec.end(), count, rec);
            }
            drawStateDirty = false;
            fullDraws++;
            lastDrawReusable = !uidDirty && !alphaByVertex;  // uidDirty stays set after a key with screen texgens
            lastDrawFlags = flags;
            lastDrawPrim = it.prim;
            lastDrawRec = rec;
            lastDrawPix = it.pix;

            if (mesh) {
                it.mesh = mesh;
                it.firstOrdinal = kMeshRecord | rec;
                it.idxCount = culled ? 0 : (u32)mesh->indices.size();
                if (!culled && !mesh->chunks.empty() && cullDraws()) meshParts(it, *mesh);
                it.endWord = ~0u;  // nothing follows on
                it.draws = mesh->draws;
                items.push_back(it);
                break;
            }

            if (fastClear() && !culled) {
                fillQuad(it, uid, f, kind, f.verts.data() + first, flags, count);
                if (it.fill) {
                    it.firstWord = first;
                    it.firstOrdinal = firstOrdinal;
                    it.idxOffset = (u32)indices.size();
                    appendIndices(kind, 0, count);
                    it.idxCount = (u32)indices.size() - it.idxOffset;
                    it.endWord = ~0u;  // nothing follows on
                    it.draws = 1;
                    items.push_back(it);
                    lastDrawReusable = false;
                    break;
                }
            }

            // Extend the previous batch when the state matches and the
            // vertices follow on; otherwise start a new one.
            Item* b = (!items.empty() && items.back().type == IT_DRAW) ? &items.back() : nullptr;
            bool joins = b && b->endWord == first && sameBatchState(*b, it);
            if (b && b->endWord == first && !joins && b->pix != it.pix) {
                u32 pix = it.pix;
                it.pix = b->pix;
                pixSplits += sameBatchState(*b, it);
                it.pix = pix;
            }
            if (!joins) {
                it.firstWord = first;
                it.firstOrdinal = firstOrdinal;
                it.idxOffset = (u32)indices.size();
                items.push_back(it);
                b = &items.back();
            } else if (b->pix != it.pix) {
                b->pixDiffers = true;
            }
            if (!culled) appendIndices(kind, firstOrdinal - b->firstOrdinal, count);
            b->idxCount = (u32)indices.size() - b->idxOffset;
            b->endWord = first + count * vtxWords(flags);
            b->draws++;
            break;
        }
        default:
            port_log("gl: bad recording opcode %u", op);
            c = end;
            break;
        }
    }

    // Storage buffers must not be empty.
    if (rows.empty()) rows.resize(4, 0.0f);
    if (recs.empty()) recs.resize(kRecWords, 0);
    if (states.empty()) states.resize(4, 0.0f);
    for (Item& it : items) {
        if (it.type != IT_DRAW || !it.pixDiffers) continue;
        ShaderUid uid = uids[it.uid];
        uid.hud |= kUidPixVary;
        it.uid = uidFor(uid);
        mixedBatches++;
    }
    static const bool perfCull = debugEnv("PETARI_PERFLOG") != nullptr;
    if (perfCull && ++cullFrames == 600) {
        port_log("perf: off screen: %.1f draws a frame (%.1f meshes), %.0f vertices; meshes after a like draw %.1f a frame; batches for pixel state alone %.1f, with several %.1f; %.0f writes changed nothing, %.0f draws with new state", culledDraws / 600.0,
                 culledMeshes / 600.0, culledVerts / 600.0, reusedMeshes / 600.0, pixSplits / 600.0, mixedBatches / 600.0, sameWrites / 600.0, fullDraws / 600.0);
        if (alphaSkip()) port_log("alphaskip %d: of %.1f opaque draws a frame with an alpha test, %.1f are sure to pass it", alphaSkip(), alphaTests / 600.0, alphaPass / 600.0);
        alphaTests = alphaPass = 0;
        if (meshChunks()) {
            port_log("meshchunk %u: %.1f big meshes a frame in view, %.0f triangles, %.0f of them in pieces out of view; %.1f draws", meshChunks(), chunkMeshes / 600.0,
                     (double)chunkTris / 600.0, (double)chunkTrisHidden / 600.0, chunkRuns / 600.0);
        }
        chunkMeshes = chunkRuns = 0;
        chunkTris = chunkTrisHidden = 0;
        if (affineKeys()) {
            port_log("affine: of %.1f texgens a frame in new shader keys, %.1f need no divide; %.1f have a post matrix of their own", texGens / 600.0,
                     texGensPlain / 600.0, texGensPost / 600.0);
        }
        texGens = texGensPlain = texGensPost = 0;
        cullFrames = sameWrites = fullDraws = mixedBatches = pixSplits = culledDraws = culledVerts = culledMeshes = reusedMeshes = 0;
    }
    if (vtxRec.empty()) vtxRec.push_back(0);

    // Hand the results over; out's old storage comes back for the next build.
    out.frame = std::move(frame);
    out.number = f.number;
    std::swap(out.items, items);
    std::swap(out.uids, uids);
    std::swap(out.rows, rows);
    std::swap(out.recs, recs);
    std::swap(out.states, states);
    std::swap(out.vtxRec, vtxRec);
    std::swap(out.indices, indices);
    std::swap(out.meshRuns, meshRuns);
    out.cam = cam;
    out.clearAR = clearAR;
    out.clearGB = clearGB;
    out.clearZ = clearZ;
    out.nativeW = nativeW;
    out.nativeH = nativeH;

    // PETARI_GLITEMS=n: one line per batch / copy / marker, of every nth
    // frame (1: all).
    if (const char* every = debugEnv("PETARI_GLITEMS")) {
        int n = atoi(every) > 0 ? atoi(every) : 1;
        if (out.number % (u64)n == 0) logItems(out);
    }
}

// Render thread: uploads a built frame and resolves its programs.
void Renderer::Impl::upload(Prepared& p, bool syncPrograms) {
    const Frame& f = *p.frame;
    FrameBuffers& fb = frameBufs[frameBufNext];
    frameBufNext = (frameBufNext + 1) % 3;
    glBindVertexArray(0);  // the element buffer binding belongs to the bound VAO
    // Upload timing by part (PETARI_PERFLOG, every 300 uploads).
    static int64_t tBuf = 0, tData = 0, tTex = 0, tProg = 0;
    static int nUp = 0;
    int64_t tu0 = port_host_time_ns();
    // GALAXY_MAPUPLOAD=1 (test): buffers are written through a mapping (the
    // driver hands out fresh storage, no copy of the old contents) instead
    // of glBufferSubData.
    static const bool mapUpload = debugEnv("GALAXY_MAPUPLOAD") && strcmp(debugEnv("GALAXY_MAPUPLOAD"), "1") == 0;
    auto put = [&fb](int i, GLenum target, const void* data, size_t bytes) {
        glBindBuffer(target, fb.buf[i]);
        if (bytes > fb.cap[i]) {
            fb.cap[i] = bytes + bytes / 4 + 4096;
            glBufferData(target, (GLsizeiptr)fb.cap[i], nullptr, GL_DYNAMIC_DRAW);
        }
        if (bytes) {
            void* dst = mapUpload ? glMapBufferRange(target, 0, (GLsizeiptr)bytes, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT) : nullptr;
            if (dst) {
                memcpy(dst, data, bytes);
                glUnmapBuffer(target);
            } else {
                glBufferSubData(target, 0, (GLsizeiptr)bytes, data);
            }
        }
    };
#ifdef PORT_SP
    const int fbIndex = (int)(&fb - frameBufs);
    bool viaWorker = false;
    {
        std::lock_guard<std::mutex> lock(workLock);
        if (mapSlot.slot == fbIndex) {
            viaWorker = p.mappedSlot == fbIndex && p.mappedGen == mapSlot.gen;
        }
    }
    unmapSlot();  // a mapping of this slot ends here, used or not
    lastBytes[0] = f.verts.size() * 4;
    lastBytes[1] = p.indices.size() * 4;
    lastBytes[2] = (p.rows.size() + p.recs.size() + p.states.size() + p.vtxRec.size()) * 4 + 4 * 256;
    if (!viaWorker) {
        put(0, GL_ARRAY_BUFFER, f.verts.data(), f.verts.size() * 4);
        put(2, GL_ELEMENT_ARRAY_BUFFER, p.indices.data(), p.indices.size() * 4);
    }
    int64_t tu1 = port_host_time_ns();
    tBuf += tu1 - tu0;
    if (viaWorker) {
        // The arrays are in this slot's unpack buffer: the GPU copies them.
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, fb.buf[3]);
        putDataTex(fb, 0, GL_RGBA32F, GL_RGBA, GL_FLOAT, (const void*)p.pboOff[0], p.rows.size() / 4, 16);
        putDataTex(fb, 1, GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, (const void*)p.pboOff[1], p.recs.size() / 4, 16);
        putDataTex(fb, 2, GL_RGBA32F, GL_RGBA, GL_FLOAT, (const void*)p.pboOff[2], p.states.size() / 4, 16);
        putDataTex(fb, 3, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, (const void*)p.pboOff[3], p.vtxRec.size(), 4);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    } else {
        putDataTex(fb, 0, GL_RGBA32F, GL_RGBA, GL_FLOAT, p.rows.data(), p.rows.size() / 4, 16);
        putDataTex(fb, 1, GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, p.recs.data(), p.recs.size() / 4, 16);  // uvec4s (fRecQ)
        putDataTex(fb, 2, GL_RGBA32F, GL_RGBA, GL_FLOAT, p.states.data(), p.states.size() / 4, 16);
        putDataTex(fb, 3, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, p.vtxRec.data(), p.vtxRec.size(), 4);
    }
    for (int k = 0; k < 4; k++) dataTex[k] = fb.tex[k];
    tData += port_host_time_ns() - tu1;
    static int64_t viaCount = 0, allCount = 0;
    viaCount += viaWorker;
    allCount++;
#else
    put(0, GL_ARRAY_BUFFER, f.verts.data(), f.verts.size() * 4);
    put(1, GL_SHADER_STORAGE_BUFFER, p.vtxRec.data(), p.vtxRec.size() * 4);
    put(2, GL_ELEMENT_ARRAY_BUFFER, p.indices.data(), p.indices.size() * 4);
    put(3, GL_SHADER_STORAGE_BUFFER, p.rows.data(), p.rows.size() * 4);
    put(4, GL_SHADER_STORAGE_BUFFER, p.recs.data(), p.recs.size() * 4);
    put(5, GL_SHADER_STORAGE_BUFFER, p.states.data(), p.states.size() * 4);
#endif
    vbo = fb.buf[0];
    recVbo = fb.buf[1];
    ibo = fb.buf[2];
    rowBuf = fb.buf[3];
    recBuf = fb.buf[4];
    stateBuf = fb.buf[5];

    // Static meshes new to the GPU.
    for (const std::shared_ptr<const StaticMesh>& m : f.meshes) {
        if (m->vbo) continue;
        if (meshArena() && arenaUpload(*m, vtxWords(m->flags) * 4)) continue;
        glGenBuffers(1, &m->vbo);
        glGenBuffers(1, &m->ibo);
        glBindBuffer(GL_ARRAY_BUFFER, m->vbo);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(m->words.size() * 4), m->words.data(), GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m->ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(m->indices.size() * 2), m->indices.data(), GL_STATIC_DRAW);
    }

    // New textures.
    int64_t tu2 = port_host_time_ns();
    for (auto& img : f.textures) {
        if (img->glTex && img->glVersion == img->version) {
            continue;
        }
        if (!img->glTex) {
            glGenTextures(1, &img->glTex);
        }
        glBindTexture(GL_TEXTURE_2D, img->glTex);
        const u32* px = img->rgba.data();
        u32 w = img->width, h = img->height;
        // GALAXY_TEXSCALE=2 or 4 (cheap mode): textures at half or quarter
        // size.  Mipmapped ones start at a smaller level of their own chain;
        // single-level ones are box-filtered down.  Nothing smaller than 8 px
        // is shrunk (UV maths uses normalised coordinates, so draws are unchanged).
        static const u32 texShift = [] {
            const char* v = debugEnv("GALAXY_TEXSCALE");
            int n = v ? atoi(v) : 1;
            return (u32)(n >= 4 ? 2 : n >= 2 ? 1 : 0);
        }();
        u32 first = 0;
        std::vector<u32> shrunk;
        if (texShift) {
            while (first < texShift && first + 1 < img->levels && w >= 16 && h >= 16) {
                px += (size_t)w * h;
                w /= 2;
                h /= 2;
                first++;
            }
            if (img->levels == 1) {
                u32 f = 1;
                while (f < (1u << texShift) && w / (f * 2) >= 8 && h / (f * 2) >= 8) f *= 2;
                if (f > 1) {
                    u32 nw = w / f, nh = h / f;
                    shrunk.resize((size_t)nw * nh);
                    for (u32 y = 0; y < nh; y++) {
                        for (u32 x = 0; x < nw; x++) {
                            u32 sum[4] = {0, 0, 0, 0};
                            for (u32 dy = 0; dy < f; dy++) {
                                for (u32 dx = 0; dx < f; dx++) {
                                    u32 c = px[(size_t)(y * f + dy) * w + x * f + dx];
                                    for (int k = 0; k < 4; k++) sum[k] += (c >> (k * 8)) & 255;
                                }
                            }
                            u32 o = 0;
                            for (int k = 0; k < 4; k++) o |= (sum[k] / (f * f)) << (k * 8);
                            shrunk[(size_t)y * nw + x] = o;
                        }
                    }
                    px = shrunk.data();
                    w = nw;
                    h = nh;
                }
            }
        }
        uploadLevels(px, w, h, img->levels - first);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)(img->levels - first) - 1);
        // GALAXY_AUTOMIP=1: mip-less textures get a mip chain.  Minified
        // without one, every sample lands on a different cache line and the
        // Mali's texture cache thrashes (Galaxy draws most of its scenery so).
        if (autoMip(*img)) {
            u32 top = img->width > img->height ? img->width : img->height, n = 0;
            while (top > 1) {
                top >>= 1;
                n++;
            }
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, (GLint)n);
            glGenerateMipmap(GL_TEXTURE_2D);
        }
        img->glVersion = img->version;
        // Images never change once recorded, so the pixels are not needed
        // again (except by the PETARI_DUMP texture dump).
        static const bool keepPixels = debugEnv("PETARI_DUMP") != nullptr;
        if (!keepPixels) {
            std::vector<uint32_t>().swap(img->rgba);
        }
    }

    int64_t tu3 = port_host_time_ns();
    tTex += tu3 - tu2;
    std::vector<GLuint> progs(p.uids.size());
    for (size_t i = 0; i < p.uids.size(); i++) {
        progs[i] = program(p.uids[i], syncPrograms);
#ifdef PORT_SP
        if (progs[i]) progSeen[progs[i]] = uploads;
#endif
    }
#ifdef PORT_SP
    restPrograms();
#endif
    for (Item& it : p.items) {
        if (it.type == IT_DRAW) {
            it.program = progs[it.uid];
        }
    }
    p.cutProgs.assign(p.uids.size(), 0);
    tProg += port_host_time_ns() - tu3;
#ifdef PORT_SP
    mapNextSlot();
#endif
    static const bool perfLogUp = debugEnv("PETARI_PERFLOG") != nullptr;
    if (perfLogUp && ++nUp == 300) {
#ifdef PORT_SP
        port_log("perf: upload parts per frame: buffers %.2f ms (%zu KB vertices, %zu KB indices), data textures %.2f ms, textures %.2f ms, programs %.2f ms%s; %lld of %lld copied by the worker",
                 tBuf / 300e6, f.verts.size() * 4 / 1024, p.indices.size() * 4 / 1024, tData / 300e6, tTex / 300e6, tProg / 300e6,
                 mapUpload ? " (mapped)" : "", (long long)viaCount, (long long)allCount);
        viaCount = allCount = 0;
#else
        port_log("perf: upload parts per frame: buffers %.2f ms (%zu KB vertices, %zu KB indices), data textures %.2f ms, textures %.2f ms, programs %.2f ms%s",
                 tBuf / 300e6, f.verts.size() * 4 / 1024, p.indices.size() * 4 / 1024, tData / 300e6, tTex / 300e6, tProg / 300e6,
                 mapUpload ? " (mapped)" : "");
#endif
        tBuf = tData = tTex = tProg = 0;
        nUp = 0;
    }
}

#ifdef PORT_SP
// Render thread: maps the slot the next upload uses, for the worker to fill.
void Renderer::Impl::mapNextSlot() {
    // Off by default since galaxy44: it moved the copy (and its cost) to the
    // prepare thread one for one, the picture rate stayed (GPU-bound) and the
    // busiest galaxy lost game fps.  GALAXY_WORKERUPLOAD=1 turns it on.
    static const bool on = debugEnv("GALAXY_WORKERUPLOAD") && strcmp(debugEnv("GALAXY_WORKERUPLOAD"), "1") == 0;
    if (!on) return;
    {
        std::lock_guard<std::mutex> lock(workLock);
        if (mapSlot.slot >= 0) return;
    }
    FrameBuffers& fb = frameBufs[frameBufNext];
    static const GLenum targets[3] = {GL_ARRAY_BUFFER, GL_ELEMENT_ARRAY_BUFFER, GL_PIXEL_UNPACK_BUFFER};
    static const int bufs[3] = {0, 2, 3};
    void* ptr[3] = {};
    size_t cap[3] = {};
    glBindVertexArray(0);
    for (int i = 0; i < 3; i++) {
        int b = bufs[i];
        size_t want = lastBytes[i] + lastBytes[i] / 2 + 65536;
        glBindBuffer(targets[i], fb.buf[b]);
        if (fb.cap[b] < want) {
            fb.cap[b] = want;
            glBufferData(targets[i], (GLsizeiptr)fb.cap[b], nullptr, GL_DYNAMIC_DRAW);
        }
        cap[i] = fb.cap[b];
        ptr[i] = glMapBufferRange(targets[i], 0, (GLsizeiptr)cap[i], GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
        glBindBuffer(targets[i], 0);
        if (!ptr[i]) {
            for (int j = 0; j < i; j++) {
                glBindBuffer(targets[j], fb.buf[bufs[j]]);
                glUnmapBuffer(targets[j]);
                glBindBuffer(targets[j], 0);
            }
            static bool logged = false;
            if (!logged) {
                logged = true;
                port_log("gl: mapping for the worker upload failed (0x%x); uploads stay on the render thread", glGetError());
            }
            return;
        }
    }
    std::lock_guard<std::mutex> lock(workLock);
    mapSlot.slot = frameBufNext;
    mapSlot.gen = ++mapGen;
    for (int i = 0; i < 3; i++) {
        mapSlot.ptr[i] = ptr[i];
        mapSlot.cap[i] = cap[i];
    }
    mapSlot.taken = false;
}

// Render thread: ends the current mapping (its contents count only if the
// worker filled it for the frame being uploaded).  Waits for a worker that
// is still copying into it.
void Renderer::Impl::unmapSlot() {
    int slot;
    {
        std::unique_lock<std::mutex> lock(workLock);
        slot = mapSlot.slot;
        if (slot < 0) return;
        mapSlot.slot = -1;  // the worker takes no more from it
        mapCv.wait(lock, [&] { return !mapSlot.copying; });
    }
    FrameBuffers& fb = frameBufs[slot];
    static const GLenum targets[3] = {GL_ARRAY_BUFFER, GL_ELEMENT_ARRAY_BUFFER, GL_PIXEL_UNPACK_BUFFER};
    static const int bufs[3] = {0, 2, 3};
    glBindVertexArray(0);
    for (int i = 0; i < 3; i++) {
        glBindBuffer(targets[i], fb.buf[bufs[i]]);
        glUnmapBuffer(targets[i]);
        glBindBuffer(targets[i], 0);
    }
}
#endif

// Worker thread: builds the newest requested frame.
void Renderer::Impl::workerMain() {
    for (;;) {
        std::shared_ptr<const Frame> frame;
        std::unique_ptr<Prepared> out;
        {
            std::unique_lock<std::mutex> lock(workLock);
            // A frame is built only once the renderer has taken the last
            // one: the game makes ~45 frames a second and the screen shows
            // ~21, so building every frame threw half of this thread's work
            // away (and heated the SP).  GALAXY_PREPALL=1 builds every frame.
            static const bool prepAll = debugEnv("GALAXY_PREPALL") && strcmp(debugEnv("GALAXY_PREPALL"), "1") == 0;
            workCv.wait(lock, [&] { return wanted != nullptr && (prepAll || built == nullptr); });
            frame = std::move(wanted);
            wanted.reset();
            out = spare ? std::move(spare) : std::unique_ptr<Prepared>(new Prepared());
        }
        int64_t t0 = port_host_time_ns();
        workerBuilder.build(std::move(frame), *out);
#ifdef PORT_SP
        out->mappedSlot = -1;
        {
            MapSlot ms;
            {
                std::lock_guard<std::mutex> lock(workLock);
                if (mapSlot.slot >= 0 && !mapSlot.taken) {
                    mapSlot.taken = true;
                    mapSlot.copying = true;
                    ms = mapSlot;
                }
            }
            if (ms.slot >= 0) {
                const Frame& f = *out->frame;
                size_t vb = f.verts.size() * 4, ib = out->indices.size() * 4;
                const void* src[4] = {out->rows.data(), out->recs.data(), out->states.data(), out->vtxRec.data()};
                size_t len[4] = {out->rows.size() * 4, out->recs.size() * 4, out->states.size() * 4, out->vtxRec.size() * 4};
                size_t off = 0;
                for (int k = 0; k < 4; k++) {
                    out->pboOff[k] = off;
                    off += (len[k] + 255) & ~(size_t)255;
                }
                if (vb <= ms.cap[0] && ib <= ms.cap[1] && off <= ms.cap[2]) {
                    memcpy(ms.ptr[0], f.verts.data(), vb);
                    memcpy(ms.ptr[1], out->indices.data(), ib);
                    for (int k = 0; k < 4; k++) memcpy((char*)ms.ptr[2] + out->pboOff[k], src[k], len[k]);
                    out->mappedSlot = ms.slot;
                    out->mappedGen = ms.gen;
                }
                std::lock_guard<std::mutex> lock(workLock);
                mapSlot.copying = false;
                mapCv.notify_all();
            }
        }
#endif
        port_perf_prepare(port_host_time_ns() - t0);
        static const bool perfLog = debugEnv("PETARI_PERFLOG") != nullptr;
        if (perfLog && out->number % 600 == 0) {
            size_t batches = 0, copies = 0;
            for (const Item& it : out->items) {
                batches += it.type == IT_DRAW;
                copies += it.type == IT_COPY;
            }
            port_log("perf: prepared frame %llu: %zu batches, %zu EFB copies, %zu shader keys, %zu indices", (unsigned long long)out->number, batches,
                     copies, out->uids.size(), out->indices.size());
        }
        std::lock_guard<std::mutex> lock(workLock);
        if (built) {
            spare = std::move(built);  // superseded before the render thread took it
        }
        built = std::move(out);
    }
}

void logItems(const Prepared& p) {
    const std::vector<Item>& items = p.items;
    const std::vector<float>& rows = p.rows;
    const std::vector<u32>& recs = p.recs;
    const std::vector<float>& states = p.states;
    const std::vector<u32>& indices = p.indices;
    u64 preparedNumber = p.number;
    u32 nativeW = p.nativeW, nativeH = p.nativeH;
    port_log("items: frame %llu, %zu items, native %ux%u, %zu rows, %zu records, %zu state vec4s, %zu indices", (unsigned long long)preparedNumber,
             items.size(), nativeW, nativeH, rows.size() / 4, recs.size() / kRecWords, states.size() / 4, indices.size());
    for (const Item& it : items) {
        if (it.type == IT_MARKER) {
            port_log("items: marker %u", it.marker);
        } else if (it.type == IT_COPY) {
            const u32* cp = it.copy;
            u32 ctrl = cp[9];
            port_log("items: COPY src %u,%u %ux%u dst %06x %s fmt %u clear %u (color %06x %06x z %06x) cmode %06x zmode %06x", cp[1] & 0x3FF,
                     (cp[1] >> 10) & 0x3FF, (cp[2] & 0x3FF) + 1, ((cp[2] >> 10) & 0x3FF) + 1, cp[3], (ctrl >> 14) & 1 ? "XFB" : "TEX",
                     ((ctrl >> 4) & 7) | ((ctrl >> 0) & 8), (ctrl >> 11) & 1, cp[6], cp[7], cp[8], it.copyCmode, it.copyZmode);
        } else {
            port_log("items: batch %u draws prog %u prim %x flags %05x idx %u vr %u hud %u player %u blend %u(%x,%x,%x) cmask %x z %u/%u/%x cull %u vp %.0f,%.0f "
                     "%.0fx%.0f tex0 %08x tex1 %08x screen texgens %x",
                     it.draws, it.program, it.prim, it.flags, it.idxCount, it.useVr, it.hud, it.player, it.blend, it.srcRGB, it.dstRGB, it.eq, it.colorMask,
                     it.depthTest, it.depthWrite, it.depthFunc, it.cull, it.vp[0], it.vp[1], it.vp[2], it.vp[3], it.tex[0], it.tex[1],
                     p.uids[it.uid].screenTexGens);
            if (it.player) {
                // The player's shading (lighting channels, texgens, TEV).
                const ShaderUid& u = p.uids[it.uid];
                port_log("items:   player: chans %u cc %06x %06x ac %06x %06x; texgens %u: %05x %05x %05x %05x post %03x %03x; tev %u ind %u; "
                         "tex %08x %08x %08x %08x",
                         u.numChans, u.colorCtrl[0], u.colorCtrl[1], u.alphaCtrl[0], u.alphaCtrl[1], u.numTexGens, u.texMtxInfo[0],
                         u.texMtxInfo[1], u.texMtxInfo[2], u.texMtxInfo[3], u.postMtxInfo[0], u.postMtxInfo[1], u.numTevStages, u.numIndStages,
                         it.tex[0], it.tex[1], it.tex[2], it.tex[3]);
                port_log("items:   player tev: order %06x %06x; color %06x %06x %06x %06x; alpha %06x %06x %06x %06x; ksel %06x %06x %06x %06x",
                         u.tevOrder[0], u.tevOrder[1], u.tevColor[0], u.tevColor[1], u.tevColor[2], u.tevColor[3], u.tevAlpha[0], u.tevAlpha[1],
                         u.tevAlpha[2], u.tevAlpha[3], u.ksel[0], u.ksel[1], u.ksel[2], u.ksel[3]);
            }
            // PETARI_GLBIG=n: the generated shaders (as the GPU gets them) of each big batch (n indices or more),
            // once per shader key, with its first state vec4s: to see what the SP draws white.
            // PETARI_GLALPHA=1: the same for every alpha-tested draw, whatever its size.
            static const char* bigEnv = debugEnv("PETARI_GLBIG");
            static const bool alphaDump = debugEnv("PETARI_GLALPHA") != nullptr;
            bool alphaTested = alphaDump && !((p.uids[it.uid].alphaFunc & 7) == 7 && ((p.uids[it.uid].alphaFunc >> 3) & 7) == 7);
            if ((bigEnv && it.idxCount >= (u32)atoi(bigEnv)) || alphaTested) {
                static std::unordered_set<u32> seen;
                const ShaderUid& u = p.uids[it.uid];
                u32 h = 2166136261u;
                for (size_t b = 0; b < sizeof(u); b++) h = (h ^ ((const u8*)&u)[b]) * 16777619u;
                if (seen.insert(h).second && seen.size() <= (alphaDump ? 30u : 12u)) {
                    port_log("big: batch %u indices, key %08x, flags %05x, chans %u, texgens %u, tev %u, ind %u, tex %08x %08x %08x %08x", it.idxCount, h,
                             it.flags, u.numChans, u.numTexGens, u.numTevStages, u.numIndStages, it.tex[0], it.tex[1], it.tex[2], it.tex[3]);
                    // The batch's first draw record: its light block (L(10..14), material/ambient L(40..43)) and
                    // pixel state (TEV registers, konst, alpha ref, fog), as the shaders read them.
                    if (it.firstOrdinal < p.vtxRec.size()) {
                        size_t rb = (size_t)p.vtxRec[it.firstOrdinal] * kRecWords;
                        if (rb + 44 < p.recs.size()) {
                            u32 lbase = p.recs[rb + 41], pix = p.recs[rb + 43];
                            auto v4 = [&p](u32 i, char* out) {
                                if ((size_t)i * 4 + 3 < p.states.size()) {
                                    snprintf(out, 64, "(%g %g %g %g)", p.states[i * 4], p.states[i * 4 + 1], p.states[i * 4 + 2], p.states[i * 4 + 3]);
                                } else {
                                    snprintf(out, 64, "(out of range %u)", i);
                                }
                            };
                            static const u32 kLight[] = {10, 11, 12, 13, 14, 40, 41, 42, 43};
                            for (u32 k : kLight) {
                                char b[64];
                                v4(lbase + k, b);
                                port_log("big %08x light L(%u) %s", h, k, b);
                            }
                            for (u32 k = 0; k < 12; k++) {
                                char b[64];
                                v4(pix + k, b);
                                port_log("big %08x pix +%u %s", h, k, b);
                            }
                        }
                    }
                    std::string srcs[2] = {genVertexShader(u), genFragmentShader(u)};  // (already in the SP form)
                    for (int k = 0; k < 2; k++) {
                        std::string s = srcs[k];
                        for (char& ch : s) {
                            if (ch == '\n') ch = '|';
                        }
                        for (size_t i = 0; i < s.size(); i += 900) {
                            port_log("big %08x %s: %s", h, k ? "fs" : "vs", s.substr(i, 900).c_str());
                        }
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Execute
// ---------------------------------------------------------------------------
// GALAXY_PASSCUT (SP, bit mask; default 1, 0 restores the blit): less traffic
// between the tile buffer and memory at the frame's render pass breaks.
//   1: no EFB->XFB blit: the SP shows the EFB target itself, nothing reads
//      the XFB texture.  The blit also ended the pass with the depth buffer
//      still valid, so the tiler wrote it out.  galaxy50: -3.5 ms of render
//      thread time in Good Egg, same picture, same fps (it waits for the GPU).
//   2: at an EFB copy, drop the depth buffer when nothing later in the frame
//      tests or copies it (no write-out before the copy, no read-back after).
//      galaxy50: applies to 1 of 4 copies, no gain over 1 alone.
static int passCut() {
#ifdef PORT_SP
    static const int bits = debugEnv("GALAXY_PASSCUT") ? atoi(debugEnv("GALAXY_PASSCUT")) : 1;
    return bits;
#else
    return 0;
#endif
}

void Renderer::Impl::doCopy(const Item& it, EfbTarget& src, Renderer& r, bool vr, const CopyFrom* from) {
    u32 nativeW = cur->nativeW, nativeH = cur->nativeH;
    const u32* cp = it.copy;
    u32 id = cp[0], tl = cp[1], wh = cp[2], ctrl = cp[9];
    int x = (int)(tl & 0x3FF), y = (int)((tl >> 10) & 0x3FF);
    int w = (int)(wh & 0x3FF) + 1, h = (int)((wh >> 10) & 0x3FF) + 1;
    bool toXfb = (ctrl >> 14) & 1;
    bool clear = (ctrl >> 11) & 1;
    float fx = (float)src.width / (float)nativeW, fy = (float)src.height / (float)nativeH;

    // Source rectangle in target pixels (GL origin bottom-left).
    int sx0 = (int)lroundf(x * fx), sx1 = (int)lroundf((x + w) * fx);
    int sy1 = src.height - (int)lroundf(y * fy), sy0 = src.height - (int)lroundf((y + h) * fy);

    if (toXfb) {
        if (!vr && !(passCut() & 1)) {
            int dw = sx1 - sx0, dh = sy1 - sy0;
            CopyTex& xfb = copyTex(kXfbCopyKey, dw, dh);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, src.fbo);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, xfb.fbo);
            glDisable(GL_SCISSOR_TEST);
            glBlitFramebuffer(sx0, sy0, sx1, sy1, 0, 0, dw, dh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            r.mXfbTex = xfb.tex;
            r.mXfbWidth = dw;
            r.mXfbHeight = dh;
        }
    } else {
        bool half = (ctrl >> 9) & 1;
        int dw = sx1 - sx0, dh = sy1 - sy0;
        if (half) {
            dw = (dw + 1) / 2;
            dh = (dh + 1) / 2;
        }
        if (from) dw = from->width, dh = from->height;
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        CopyTex& dst = copyTex(copyKey(copySlot, (cp[3] & 0xFFFFFF) << 5), dw, dh);
        u32 fmt = ((ctrl >> 4) & 7) | (((ctrl >> 3) & 1) << 3);
        bool intensity = (ctrl >> 15) & 1;
        bool zcopy = (it.copyPixFmt & 7) == 3;
        int mode;
        if (zcopy) {
            mode = 11;
        } else {
            switch (fmt) {
            case 0x0:  // R4 / I4
            case 0x1:  // R8 (I8)
            case 0x8:
                mode = intensity ? 2 : 4;
                break;
            case 0x2:
            case 0x3:
                mode = intensity ? 3 : 5;
                break;
            case 0x4:
                mode = 1;
                break;
            case 0x7:
                mode = 6;
                break;
            case 0x9:
                mode = 7;
                break;
            case 0xA:
                mode = 8;
                break;
            case 0xB:
                mode = 9;
                break;
            case 0xC:
                mode = 10;
                break;
            default:
                mode = 0;
                break;
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
        const GLenum color[1] = {GL_COLOR_ATTACHMENT0};
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, color);  // the copy covers it
        glViewport(0, 0, dw, dh);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(copyProgram);
        if (from) {
            glUniform4f(copyRectLoc, 0.0f, 0.0f, 1.0f, 1.0f);
        } else {
            glUniform4f(copyRectLoc, sx0 / (float)src.width, sy0 / (float)src.height, sx1 / (float)src.width, sy1 / (float)src.height);
        }
        glUniform1i(copyModeLoc, mode);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, from ? from->color : src.color);
        glBindSampler(0, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, src.depth);
        glBindSampler(1, 0);
        glBindVertexArray(copyVao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        if (dumpingCopies) {
            // PETARI_COPYDUMP=<dir>: the copies of each frame's first flat
            // replay as <dir>/copy_<frame>_<id>_fmt<f>_<w>x<h>.png (rows
            // bottom-up, so the image appears upside down).
            std::vector<u8> px((size_t)dw * dh * 4);
            glReadPixels(0, 0, dw, dh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
            char path[512];
            snprintf(path, sizeof(path), "%s/copy_%llu_%x_fmt%x_%dx%d.png", debugEnv("PETARI_COPYDUMP"), (unsigned long long)cur->number, id, fmt, dw, dh);
            port_headless_write_png(path, px.data(), dw, dh);
        }
    }

    if (clear && !from) {
        glBindFramebuffer(GL_FRAMEBUFFER, src.fbo);
        glEnable(GL_SCISSOR_TEST);
        glScissor(sx0, sy0, sx1 - sx0, sy1 - sy0);
        u32 cm = it.copyCmode;
        bool colorUpd = (cm >> 3) & 1, alphaUpd = (cm >> 4) & 1, zUpd = (it.copyZmode >> 4) & 1;
        GLbitfield mask = 0;
        if (colorUpd || alphaUpd) {
            glColorMask(colorUpd, colorUpd, colorUpd, alphaUpd);
            float cc[4];
            u32 ar = cp[6], gb = cp[7];
            cc[0] = (ar & 0xFF) / 255.0f;
            cc[3] = ((ar >> 8) & 0xFF) / 255.0f;
            cc[1] = ((gb >> 8) & 0xFF) / 255.0f;
            cc[2] = (gb & 0xFF) / 255.0f;
            glClearColor(cc[0], cc[1], cc[2], cc[3]);
            mask |= GL_COLOR_BUFFER_BIT;
        }
        if (zUpd) {
            glDepthMask(GL_TRUE);
            glClearDepthf((cp[8] & 0xFFFFFF) / 16777215.0f);
            mask |= GL_DEPTH_BUFFER_BIT;
        }
        // A tiled GPU starts a render pass from a full-target clear without
        // reading the old pixels back in; a scissored or partial clear (depth
        // without the stencil packed with it) makes it reload the whole
        // target first.  So a clear that covers the target drops the scissor
        // and takes the stencil along (on the SP nothing reads the stencil).
        // Off by default: no gain measured (galaxy30); GALAXY_FULLCLEAR=1 turns it on.
        static const bool fullClear = debugEnv("GALAXY_FULLCLEAR") && strcmp(debugEnv("GALAXY_FULLCLEAR"), "1") == 0;
        if (fullClear && mask && sx0 <= 0 && sy0 <= 0 && sx1 >= src.width && sy1 >= src.height) {
            glDisable(GL_SCISSOR_TEST);
#ifdef PORT_SP
            if (mask & GL_DEPTH_BUFFER_BIT) {
                glStencilMask(0xFF);
                glClearStencil(0);
                mask |= GL_STENCIL_BUFFER_BIT;
            }
#endif
        }
        if (mask) {
            glClear(mask);
        }
    }
}

// The shadow shape from its own small target to its copy texture (alpha to
// all channels, rows top-down), as doCopy() does from the screen.
void Renderer::Impl::copyShadowShape(const Item& it) {
    CopyTex& dst = copyTex(copyKey(copySlot, (it.copy[3] & 0xFFFFFF) << 5), shadowTarget.width, shadowTarget.height);
    glBindFramebuffer(GL_FRAMEBUFFER, dst.fbo);
    const GLenum color[1] = {GL_COLOR_ATTACHMENT0};
    glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, color);
    glViewport(0, 0, shadowTarget.width, shadowTarget.height);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(copyProgram);
    glUniform4f(copyRectLoc, 0.0f, 0.0f, 1.0f, 1.0f);
    glUniform1i(copyModeLoc, 6);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, shadowTarget.color);
    glBindSampler(0, 0);
    glBindVertexArray(copyVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// Follows genVertexShader(): the rows and states its normal variant looks up.
// GALAXY_GLTIME=1 (profiling): where the render thread's time in execute()
// goes, by kind of GL call, averaged over 300 pictures.
struct GlTimer {
    enum Part { Begin, State, Uniforms, Textures, Draw, MeshDraw, Copy, Parts };
    bool on = false;  // (read at the first picture: debug.env is not there yet when statics are made)
    int64_t last = 0, sum[Parts] = {}, peak[Parts] = {};
    unsigned count[Parts] = {}, frames = 0;
    // This picture's longest steps, and the item each was at (GALAXY_BATCHTIME=3).
    struct Top { int64_t ns; Part part; int item; } top[3] = {};
    int item = -1;
    void start() {
        static const bool want = (debugEnv("GALAXY_GLTIME") && strcmp(debugEnv("GALAXY_GLTIME"), "1") == 0) ||
                                 (debugEnv("GALAXY_BATCHTIME") && strcmp(debugEnv("GALAXY_BATCHTIME"), "3") == 0);
        on = want;
        for (Top& x : top) x = Top{};
        item = -1;
        if (on) last = port_host_time_ns();
    }
    void part(Part p) {
        if (!on) return;
        int64_t t = port_host_time_ns(), d = t - last;
        last = t;
        sum[p] += d;
        count[p]++;
        if (d > peak[p]) peak[p] = d;
        for (int i = 0; i < 3; i++) {
            if (d <= top[i].ns) continue;
            for (int j = 2; j > i; j--) top[j] = top[j - 1];
            top[i] = {d, p, item};
            break;
        }
    }
    static constexpr const char* names[Parts] = {"begin and clear", "state", "uniforms", "textures", "draws", "mesh draws", "copies"};
    void frame() {
        if (!on || ++frames < 300) return;
        char line[512];
        int at = 0;
        for (int i = 0; i < Parts; i++) {
            at += snprintf(line + at, sizeof(line) - at, "%s %s %.2f ms (%.0f, longest %.1f ms)", i ? "," : "", names[i], sum[i] / 1e6 / frames,
                           (double)count[i] / frames, peak[i] / 1e6);
        }
        port_log("gltime, per picture:%s", line);
        for (int i = 0; i < Parts; i++) sum[i] = peak[i] = 0, count[i] = 0;
        frames = 0;
    }
};
static GlTimer glTimer;

bool Renderer::Impl::setMeshUniforms(GLuint prog, const ShaderUid& uid, u32 rec, u32* pixBase) {
    auto found = meshUniformSets.find(prog);
    if (found == meshUniformSets.end()) {
        MeshUniforms set;
        set.loc = glGetUniformLocation(prog, "u_m");
        if (set.loc < 0) set.loc = glGetUniformLocation(prog, "u_m[0]");
        if (set.loc >= 0) set.slots = meshSlots(uid);
        found = meshUniformSets.emplace(prog, set).first;
    }
    const MeshUniforms& set = found->second;
    if (set.loc < 0) return false;
    float v[128][4];
    size_t n = set.slots.size() < 128 ? set.slots.size() : 128;
    const u32* r = cur->recs.data() + (size_t)rec * kRecWords;
    const u32 mA = r[kRecMtxIdxA], mB = r[kRecMtxIdxB];
    auto slotRow = [&](u32 first, u32 idx) { return r[first + idx / 3] + idx % 3; };
    for (size_t i = 0; i < n; i++) {
        const MeshSlot& s = set.slots[i];
        const float* from;
        switch (s.kind) {
        case MeshSlot::Proj:
            from = cur->states.data() + (size_t)(r[kRecProj] + s.index) * 4;
            break;
        case MeshSlot::Light:
            from = cur->states.data() + (size_t)(r[kRecLights] + s.index) * 4;
            break;
        case MeshSlot::Pos:
            from = cur->rows.data() + (size_t)(slotRow(kRecPosSlots, mA & 63) + s.index) * 4;
            break;
        case MeshSlot::Nrm:
            from = cur->rows.data() + (size_t)(slotRow(kRecNrmSlots, mA & 31) + s.index) * 4;
            break;
        case MeshSlot::Tex: {
            u32 t = s.index / 3, idx = t < 4 ? (mA >> (6 * (t + 1))) & 63 : (mB >> (6 * (t - 4))) & 63;
            from = cur->rows.data() + (size_t)(slotRow(kRecPosSlots, idx) + s.index % 3) * 4;
            break;
        }
        default:
            from = cur->rows.data() + (size_t)(r[kRecPost + s.index / 3] + s.index % 3) * 4;
            break;
        }
        memcpy(v[i], from, sizeof(v[i]));
    }
    glUniform4fv(set.loc, (GLsizei)n, v[0]);
    *pixBase = r[kRecPixel];
    return true;
}

void Renderer::Impl::setPixUniforms(GLuint prog, const ShaderUid& uid, const float* state, size_t vec4s) {
    auto found = pixUniformSets.find(prog);
    if (found == pixUniformSets.end()) {
        PixUniforms set;
        static const char* const kWrap[4] = {"", "c", "a", "ca"};
        for (int row = 0; row < kPixRows; row++) {
            for (int w = 0; w < (row < 4 ? 4 : 1); w++) {
                char name[16];
                snprintf(name, sizeof(name), "u_s%d%s", row, kWrap[w]);
                GLint loc = glGetUniformLocation(prog, name);
                if (loc < 0) continue;
                set.rows[set.count++] = {loc, (u8)row, (u8)w, false, {}};
                break;
            }
        }
        found = pixUniformSets.emplace(prog, set).first;
        // The builder leaves out what usedPixelState() says is unread.
        u8 used[kPixelRows];
        usedPixelState(uid, used);
        for (int i = 0; i < set.count; i++) {
            if (!used[set.rows[i].row]) port_log("gl: program %u reads pixel state row %d, thought unread", prog, set.rows[i].row);
        }
    }
    PixUniforms& set = found->second;
    for (int i = 0; i < set.count; i++) {
        PixUniforms::Row& r = set.rows[i];
        if (r.row >= vec4s) continue;
        float v[4];
        memcpy(v, state + r.row * 4, sizeof(v));
        for (int k = 0; k < 4; k++) {
            if (r.wrap & (k < 3 ? 1 : 2)) v[k] -= (256.0f / 255.0f) * floorf(v[k] * (255.0f / 256.0f) + 0.5f / 256.0f);
        }
        if (r.set && memcmp(r.v, v, sizeof(v)) == 0) continue;
        memcpy(r.v, v, sizeof(v));
        r.set = true;
        glUniform4fv(r.loc, 1, v);
    }
}

void Renderer::Impl::execute(EfbTarget& efb, const EyeView* eye, EfbTarget* hud, HudMode hudMode, Renderer& r) {
    glTimer.start();
    const std::vector<Item>& items = cur->items;
    const std::vector<float>& pixStates = cur->states;
    const std::vector<ShaderUid>& itemUids = cur->uids;
    const std::vector<std::shared_ptr<TexImage>>& textures = cur->frame->textures;
    u32 nativeW = cur->nativeW, nativeH = cur->nativeH;
    u32 clearAR = cur->clearAR, clearGB = cur->clearGB, clearZ = cur->clearZ;
    if (hudMode == HudMode::Target && !hud) {
        hudMode = HudMode::Inline;
    }
    // Per-eye block.
    EyeBlock eb;
    memset(&eb, 0, sizeof(eb));
    // A VR eye, as opposed to a flat replay or one of its stereo pair.
    bool vrEye = eye && !eye->flatStereo;
    if (vrEye) {
        for (int i = 0; i < 16; i++) {
            eb.vrView[i / 4][i % 4] = eye->view[i];
            eb.vrProj[i / 4][i % 4] = eye->proj[i];
        }
        eb.vrFlags[0] = 1;
        memcpy(eb.vrFocus, eye->focus, sizeof(eb.vrFocus));
        memcpy(eb.vrCut, eye->cut, sizeof(eb.vrCut));
        memcpy(eb.vrEyePos, eye->eyePos, sizeof(eb.vrEyePos));
    } else if (eye) {
        eb.vrFlags[0] = 2;
        memcpy(eb.vrStereo, eye->stereo, sizeof(eb.vrStereo));
        eb.vrStereo2[0] = eye->pointer[0];
        eb.vrStereo2[1] = eye->pointer[1];
    }
    eyeUbo = eyeUbos[eyeUboNext];
    eyeUboNext = (eyeUboNext + 1) % 8;
    glBindBuffer(GL_UNIFORM_BUFFER, eyeUbo);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(eb), &eb);
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, eyeUbo);
    // With the cutaway on, 3D draws use their cutaway variants, compiled in
    // the background on first use (a draw keeps its plain program until
    // then).  The variants are only used while needed: their discard costs
    // the GPU its early depth rejection.
    bool cutActive = vrEye && eye->focus[3] > 0.0f;
    std::vector<GLuint>& cutProgs = this->cur->cutProgs;
    copySlot = eye ? 1 + (eye->index & 1) : 0;
    // PETARI_COPYDUMP_EYE=1: the left eye's copies instead of the flat replay's.
    static const bool sDumpEye = debugEnv("PETARI_COPYDUMP_EYE") != nullptr;
    dumpingCopies = (sDumpEye ? (eye && eye->index == 0) : !eye) && debugEnv("PETARI_COPYDUMP") && copyDumpFrame != this->cur->number;
    if (dumpingCopies) {
        copyDumpFrame = this->cur->number;
    }
    if (cutActive) {
        const std::vector<ShaderUid>& frameUids = this->cur->uids;
        for (size_t i = 0; i < frameUids.size() && i < cutProgs.size(); i++) {
            if (!cutProgs[i] && !(frameUids[i].hud & 1)) {
                ShaderUid u = frameUids[i];
                u.cutaway = 1;
                cutProgs[i] = program(u, false);
            }
        }
    }

    // Start of frame: the EFB is cleared (the previous frame's display copy
    // cleared it on the console).
    auto clearTarget = [&](EfbTarget& t, bool transparent) {
        glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDepthMask(GL_TRUE);
        if (transparent) {
            glClearColor(0, 0, 0, 0);
        } else {
            glClearColor((clearAR & 255) / 255.0f, ((clearGB >> 8) & 255) / 255.0f, (clearGB & 255) / 255.0f, ((clearAR >> 8) & 255) / 255.0f);
        }
        glClearDepthf(clearZ / 16777215.0f);
        glStencilMask(0xFF);
        glClearStencil(0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    };
    const int64_t pictureT0 = port_host_time_ns();
    // copyCut(): the copies this frame can do without.
    size_t shadowFirst = 0, shadowCopy = 0;  // the draws to make first, and their copy
    size_t silCopy = ~(size_t)0, unreadCopy = ~(size_t)0;
    // The glow's blur steps (bit 8): each draws in a quarter or eighth of the
    // screen and copies that out, and every copy made the GPU write out and
    // read back the whole screen, depth included.  Here each part is a small
    // target of its own.
    size_t bloomFirst = 0, bloomEnd = 0;
    std::vector<size_t> bloomCopyOf;  // for each item of the section, the copy its part goes to
    // Bit 16: the marker the glow starts at, the copy of its sources, and the
    // draw that adds it to the screen.
    size_t glowBegin = ~(size_t)0, glowSources = ~(size_t)0, glowCopy = 0, glowAdd = 0;
    // A copied part of the screen in target pixels (GL origin bottom-left).
    auto partOf = [&](size_t copy, int& x0, int& y0, int& w, int& h) {
        const u32* cp = items[copy].copy;
        int x = (int)(cp[1] & 0x3FF), y = (int)((cp[1] >> 10) & 0x3FF), nw = (int)(cp[2] & 0x3FF) + 1, nh = (int)((cp[2] >> 10) & 0x3FF) + 1;
        float sfx = (float)efb.width / (float)nativeW, sfy = (float)efb.height / (float)nativeH;
        x0 = (int)lroundf(x * sfx);
        y0 = efb.height - (int)lroundf((y + nh) * sfy);
        w = std::max((int)lroundf((x + nw) * sfx) - x0, 1);
        h = std::max(efb.height - (int)lroundf(y * sfy) - y0, 1);
    };
    auto sameRect = [&](size_t a, size_t b) { return items[a].copy[1] == items[b].copy[1] && items[a].copy[2] == items[b].copy[2]; };
    if (copyCut() && !eye && hudMode == HudMode::Inline) {
        auto copyAddr = [&](size_t i) { return (items[i].copy[3] & 0xFFFFFFu); };
        auto plainCopy = [&](size_t i) {
            return i < items.size() && items[i].type == IT_COPY && !((items[i].copy[9] >> 14) & 1) && !((items[i].copy[9] >> 11) & 1);
        };
        auto reads = [&](const Item& d, u32 addr) {
            if (d.type != IT_DRAW) return false;
            for (int u = 0; u < 8; u++) {
                if ((d.texMask & (1u << u)) && d.tex[u] != ~0u && (d.tex[u] & 0x80000000u) && (d.tex[u] & 0xFFFFFFu) == addr) return true;
            }
            return false;
        };
        for (size_t i = 0; i < items.size(); i++) {
            if (items[i].type != IT_MARKER) continue;
            u32 m = items[i].marker;
            if (m == MARK_SILHOUETTE && (copyCut() & 1) && silhouetteProgram && plainCopy(i + 1) && i + 2 < items.size() && reads(items[i + 2], copyAddr(i + 1))) {
                bool again = false;
                for (size_t k = 0; k < items.size() && !again; k++) again = k != i + 2 && reads(items[k], copyAddr(i + 1));
                if (!again) silCopy = i + 1;
            } else if (m == MARK_SHADOWTEX_BEGIN && (copyCut() & 2) && !shadowCopy) {
                size_t k = i + 1;
                bool ok = true;
                for (; k < items.size() && items[k].type == IT_DRAW; k++) {
                    const Item& d = items[k];
                    ok = ok && d.colorMask == 8 && !d.depthTest && !d.hud;
                    for (int u = 0; u < 8; u++) ok = ok && !((d.texMask & (1u << u)) && d.tex[u] != ~0u && (d.tex[u] & 0x80000000u));
                }
                ok = ok && k > i + 1 && plainCopy(k) && k + 1 < items.size() && items[k + 1].type == IT_MARKER && items[k + 1].marker == MARK_SHADOWTEX_END;
                for (size_t j = 0; j < i && ok; j++) ok = !reads(items[j], copyAddr(k));  // (would want last frame's)
                if (ok) shadowFirst = i + 1, shadowCopy = k;
                static unsigned shadowTold = 0;
                if (!ok && shadowTold < 6 && this->cur->number % 600 == 0) {
                    shadowTold++;
                    const Item& d = items[std::min(i + 1, items.size() - 1)];
                    port_log("copycut: shadow shape stays: %zu items up to type %d (copy %d), first type %d, mask %x, depth test %d, hud %d, used before %d",
                             k - i - 1, k < items.size() ? (int)items[k].type : -1, (int)plainCopy(k), (int)d.type, d.colorMask, (int)d.depthTest, (int)d.hud,
                             k < items.size() && items[k].type == IT_COPY && std::any_of(items.begin(), items.begin() + (long)i, [&](const Item& e) { return reads(e, copyAddr(k)); }));
                }
            } else if (m == MARK_GLOW_BEGIN) {
                glowBegin = i;
            } else if (m == MARK_GLOW_SOURCES) {
                glowSources = i;
            } else if (m == MARK_BLOOM_BEGIN && (copyCut() & 8) && !bloomEnd) {
                size_t k = i + 1;
                while (k < items.size() && items[k].type != IT_MARKER) k++;
                bool ok = k < items.size() && items[k].marker == MARK_BLOOM_END && k > i + 2 && items[k - 1].type == IT_COPY;
                std::vector<size_t> to(ok ? k - i - 1 : 0);
                size_t next = 0;
                for (size_t j = k; ok && j-- > i + 1;) {
                    const Item& d = items[j];
                    if (d.type == IT_COPY) {
                        next = j;
                        ok = !((d.copy[9] >> 14) & 1) && (d.copyPixFmt & 7) != 3;
                    } else {
                        ok = d.type == IT_DRAW && !d.depthTest && !d.hud && !d.useVr;
                    }
                    to[j - i - 1] = next;
                }
                // A copy takes the part drawn last.
                size_t part = 0;
                for (size_t j = i + 1; ok && j < k; j++) {
                    if (items[j].type == IT_DRAW) part = to[j - i - 1];
                    else ok = part && sameRect(part, j);
                }
                if (ok) bloomFirst = i + 1, bloomEnd = k, bloomCopyOf = std::move(to);
            } else if (m == MARK_INDIRECT_COPY && (copyCut() & 4) && plainCopy(i + 1)) {
                bool read = false;
                for (size_t k = 0; k < items.size() && !read; k++) read = reads(items[k], copyAddr(i + 1));
                auto have = copies.find(copyKey(copySlot, copyAddr(i + 1) << 5));
                if (!read && have != copies.end()) {
                    unreadCopy = i + 1;
                    have->second.frame = this->cur->number;  // kept: a first reader finds the last one made
                }
            }
        }
        if ((copyCut() & 16) && bloomEnd && glowBegin < items.size() && glowSources == glowBegin + 3 && glowSources + 2 < bloomFirst && bloomEnd + 2 < items.size()) {
            const size_t keep = glowBegin + 1, from = bloomFirst - 2, back = bloomEnd + 1, add = bloomEnd + 2;
            const Item &c = items[back], &d = items[add];
            bool ok = plainCopy(keep) && items[keep + 1].type == IT_DRAW && items[from].type == IT_COPY && !((items[from].copy[9] >> 14) & 1) &&
                      (items[from].copyPixFmt & 7) != 3 && sameRect(keep, from) && copyAddr(keep) != copyAddr(from);
            ok = ok && c.type == IT_DRAW && !c.depthTest && !c.blend && reads(c, copyAddr(keep));
            ok = ok && d.type == IT_DRAW && !d.depthTest && d.blend && d.srcRGB == GL_ONE && d.dstRGB == GL_ONE && d.eq == GL_FUNC_ADD &&
                 !(d.dstAlpha && (d.colorMask & 8));  // (a fixed alpha counts only where alpha is written: the last Bowser level leaves it set)
            for (size_t j = glowSources + 1; j < from && ok; j++) {
                ok = items[j].type == IT_DRAW ? !items[j].hud : items[j].type == IT_MARKER && items[j].marker != MARK_HUD_BEGIN && items[j].marker != MARK_HUD_END;
            }
            for (size_t j = 0; j < items.size() && ok; j++) {
                ok = !(j != back && reads(items[j], copyAddr(keep))) && !(j != bloomFirst && reads(items[j], copyAddr(from)));
            }
            if (ok) glowCopy = from, glowAdd = add;
        }
        if ((copyCut() & 16) && !glowCopy && this->cur->number % 600 == 0) {
            // Why not, with the order things came in.
            static unsigned glowTold = 0;
            if (glowTold++ < 8) {
                std::string line;
                size_t draws = 0;
                auto flush = [&] {
                    if (draws) line += " " + std::to_string(draws) + "d";
                    draws = 0;
                };
                for (size_t j = 0; j < items.size(); j++) {
                    const Item& d = items[j];
                    std::string from;
                    for (int u = 0; d.type == IT_DRAW && u < 8; u++) {
                        if (!((d.texMask & (1u << u)) && d.tex[u] != ~0u && (d.tex[u] & 0x80000000u))) continue;
                        char b[24];
                        snprintf(b, sizeof(b), "<%x", d.tex[u] & 0xFFFFFF);
                        from += b;
                    }
                    if (d.type == IT_DRAW && from.empty()) {
                        draws++;
                        continue;
                    }
                    flush();
                    char b[64];
                    if (d.type == IT_MARKER) snprintf(b, sizeof(b), " M%u", d.marker);
                    else if (d.type == IT_COPY)
                        snprintf(b, sizeof(b), " C>%x:%ux%u%s", copyAddr(j), (d.copy[2] & 0x3FF) + 1, ((d.copy[2] >> 10) & 0x3FF) + 1, ((d.copy[9] >> 11) & 1) ? "!" : "");
                    else snprintf(b, sizeof(b), " D%s", from.c_str());
                    line += b;
                }
                flush();
                if (bloomEnd && glowBegin < items.size() && glowSources == glowBegin + 3 && bloomEnd + 2 < items.size()) {
                    // The draws the rule looks at, as they came.
                    auto state = [&](const char* what, size_t j) {
                        const Item& d = items[j];
                        port_log("copycut:   %s: type %d, depth test %d, blend %d (%x %x %x, alpha %d), hud %d, mask %x, textures %x %x", what, (int)d.type,
                                 (int)d.depthTest, (int)d.blend, (unsigned)d.srcRGB, (unsigned)d.dstRGB, (unsigned)d.eq, (int)d.dstAlpha, (int)d.hud,
                                 (unsigned)d.colorMask, (unsigned)d.texMask, (unsigned)d.tex[0]);
                    };
                    const size_t from = bloomFirst - 2;
                    state("after the kept copy", glowBegin + 2);
                    state("puts the screen back", bloomEnd + 1);
                    state("adds the glow", bloomEnd + 2);
                    for (size_t j = glowSources + 1; j < from && j < glowSources + 7; j++) state("source", j);
                    port_log("copycut:   kept copy plain %d, sources' copy clears %d, format %d, same part %d", (int)plainCopy(glowBegin + 1),
                             (int)((items[from].copy[9] >> 14) & 1), (int)(items[from].copyPixFmt & 7), (int)sameRect(glowBegin + 1, from));
                }
                port_log("copycut: glow not apart (begin %d, sources %d, blur %d):%s", (int)glowBegin, (int)glowSources, (int)bloomFirst, line.substr(0, 1500).c_str());
            }
        }
        static unsigned cutGlow = 0;
        cutGlow += glowCopy != 0;
        static unsigned cutFrames = 0, cutSil = 0, cutShadow = 0, cutUnread = 0, cutBloom = 0;
        cutBloom += bloomEnd != 0;
        cutSil += silCopy != ~(size_t)0;
        cutShadow += shadowCopy != 0;
        cutUnread += unreadCopy != ~(size_t)0;
        if (++cutFrames == 300) {
            port_log("copycut %d: of 300 pictures, silhouette copy left out in %u, shadow shape drawn first in %u, unread screen copy left out in %u, glow blurred in small targets in %u, its sources drawn apart in %u",
                     copyCut(), cutSil, cutShadow, cutUnread, cutBloom, cutGlow);
            cutGlow = 0;
            cutFrames = cutSil = cutShadow = cutUnread = cutBloom = 0;
        }
    }
    const size_t hoisted = shadowCopy - shadowFirst;
    // The shadow's corner of the screen, in target pixels (GL origin bottom-left).
    int shX = 0, shY = 0;
    if (hoisted) {
        const u32* cp = items[shadowCopy].copy;
        int x = (int)(cp[1] & 0x3FF), y = (int)((cp[1] >> 10) & 0x3FF), w = (int)(cp[2] & 0x3FF) + 1, h = (int)((cp[2] >> 10) & 0x3FF) + 1;
        float sfx = (float)efb.width / (float)nativeW, sfy = (float)efb.height / (float)nativeH;
        shX = (int)lroundf(x * sfx);
        shY = efb.height - (int)lroundf((y + h) * sfy);
        int sw = (int)lroundf((x + w) * sfx) - shX, sh = efb.height - (int)lroundf(y * sfy) - shY;
        if (shadowTarget.width != sw || shadowTarget.height != sh) {
            if (shadowTarget.fbo) {
                glDeleteFramebuffers(1, &shadowTarget.fbo);
                glDeleteTextures(1, &shadowTarget.color);
            }
            glGenTextures(1, &shadowTarget.color);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, shadowTarget.color);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, sw, sh);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glGenFramebuffers(1, &shadowTarget.fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, shadowTarget.fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, shadowTarget.color, 0);
            shadowTarget.width = sw;
            shadowTarget.height = sh;
        }
        clearTarget(shadowTarget, true);
    } else {
        clearTarget(efb, false);
    }
    if (hudMode == HudMode::Target) {
        clearTarget(*hud, true);
    }
    bool inHudSection = false;
    // SpaceWarp: the player's draws tag the stencil buffer (see
    // EyeView::depthSnapshot); the stencil test itself always passes.
    bool tagPlayer = eye && eye->depthSnapshot;
    snapshotTaken = false;
    hudDraws = 0;
    if (tagPlayer) {
        glEnable(GL_STENCIL_TEST);
        glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    }

    EfbTarget* cur = hoisted ? &shadowTarget : &efb;
    glBindFramebuffer(GL_FRAMEBUFFER, cur->fbo);
    GLuint lastProgram = ~0u, lastVao = ~0u, lastElems = ~0u;
    GLuint vbVao = ~0u, lastVb = ~0u;  // the vertex buffer bound to vertex array vbVao (GALAXY_MESHARENA)
    GLintptr lastVbAt = 0;
    GLint ordinalLoc = -1;
    // GL state the batches so far left: only changes go to the driver (a
    // frame has thousands of batches, most with the state of the one
    // before).  All bits set = not known.
    struct {
        int vp[4];
        int scissorOn;
        int sc[4];
        int colorMask;
        int blendOn;
        GLenum blend[6];  // source / destination RGB and alpha, equations
        float blendAlpha;
        int depthOn, depthMask;
        GLenum depthFunc;
        int cullOn;
        GLenum cullFace;
        int stencilMask, stencilRef;
        GLuint tex[8], samp[8];
        int unit;
        void forget() { memset(this, 0xFF, sizeof(*this)); }
    } gs;
    gs.forget();
    auto setViewport = [&gs](int x, int y, int w, int h) {
        if (gs.vp[0] != x || gs.vp[1] != y || gs.vp[2] != w || gs.vp[3] != h) {
            glViewport(x, y, w, h);
            gs.vp[0] = x, gs.vp[1] = y, gs.vp[2] = w, gs.vp[3] = h;
        }
    };
    auto setScissor = [&gs](bool on, int x, int y, int w, int h) {
        if (gs.scissorOn != (int)on) {
            on ? glEnable(GL_SCISSOR_TEST) : glDisable(GL_SCISSOR_TEST);
            gs.scissorOn = on;
        }
        if (on && (gs.sc[0] != x || gs.sc[1] != y || gs.sc[2] != w || gs.sc[3] != h)) {
            glScissor(x, y, w, h);
            gs.sc[0] = x, gs.sc[1] = y, gs.sc[2] = w, gs.sc[3] = h;
        }
    };
    auto setColorMask = [&gs](int m) {
        if (gs.colorMask != m) {
            glColorMask(m & 1, (m >> 1) & 1, (m >> 2) & 1, (m >> 3) & 1);
            gs.colorMask = m;
        }
    };
    auto setBlend = [&gs](bool on, GLenum srcRGB, GLenum dstRGB, GLenum srcA, GLenum dstA, GLenum eqRGB, GLenum eqA, float constAlpha) {
        if (gs.blendOn != (int)on) {
            on ? glEnable(GL_BLEND) : glDisable(GL_BLEND);
            gs.blendOn = on;
        }
        if (!on) {
            return;
        }
        if (gs.blend[0] != srcRGB || gs.blend[1] != dstRGB || gs.blend[2] != srcA || gs.blend[3] != dstA) {
            glBlendFuncSeparate(srcRGB, dstRGB, srcA, dstA);
            gs.blend[0] = srcRGB, gs.blend[1] = dstRGB, gs.blend[2] = srcA, gs.blend[3] = dstA;
        }
        if (gs.blend[4] != eqRGB || gs.blend[5] != eqA) {
            glBlendEquationSeparate(eqRGB, eqA);
            gs.blend[4] = eqRGB, gs.blend[5] = eqA;
        }
        bool usesConst = srcA == GL_CONSTANT_ALPHA || dstA == GL_CONSTANT_ALPHA;
        if (usesConst && !(gs.blendAlpha == constAlpha)) {
            glBlendColor(0, 0, 0, constAlpha);
            gs.blendAlpha = constAlpha;
        }
    };
    auto setDepth = [&gs](bool on, GLenum func, bool write) {
        if (gs.depthOn != (int)on) {
            on ? glEnable(GL_DEPTH_TEST) : glDisable(GL_DEPTH_TEST);
            gs.depthOn = on;
        }
        if (on && gs.depthFunc != func) {
            glDepthFunc(func);
            gs.depthFunc = func;
        }
        if (gs.depthMask != (int)write) {
            glDepthMask(write);
            gs.depthMask = write;
        }
    };
    auto setCull = [&gs](bool on, GLenum face) {
        if (gs.cullOn != (int)on) {
            on ? glEnable(GL_CULL_FACE) : glDisable(GL_CULL_FACE);
            gs.cullOn = on;
        }
        if (on && gs.cullFace != face) {
            glCullFace(face);
            gs.cullFace = face;
        }
    };
    auto bindTexture = [&gs](int u, GLuint tex, GLuint samp) {
        if (gs.tex[u] != tex) {
            if (gs.unit != u) {
                glActiveTexture(GL_TEXTURE0 + u);
                gs.unit = u;
            }
            glBindTexture(GL_TEXTURE_2D, tex);
            gs.tex[u] = tex;
        }
        if (gs.samp[u] != samp) {
            glBindSampler(u, samp);
            gs.samp[u] = samp;
        }
    };
    // Where a draw writes depth, the stencil gets `ref` (1 for the player's
    // draws); elsewhere it keeps what is there.
    auto setStencil = [&gs](bool write, int ref) {
        int mask = write ? 0xFF : 0;
        if (gs.stencilMask != mask) {
            glStencilMask(mask);
            gs.stencilMask = mask;
        }
        if (write && gs.stencilRef != ref) {
            glStencilFunc(GL_ALWAYS, ref, 0xFF);
            gs.stencilRef = ref;
        }
    };
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, eyeUbo);
#ifdef PORT_SP
    for (int k = 0; k < 4; k++) {
        glActiveTexture(GL_TEXTURE12 + k);
        glBindTexture(GL_TEXTURE_2D, dataTex[k]);
        glBindSampler(12 + k, 0);
    }
#else
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, rowBuf);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, recBuf);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, stateBuf);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, recVbo);
#endif

    int stopAfter = gDebugStopAfterDraws;
    // PETARI_GPUSEG=1 (profiling): the GPU time of each stretch of draws between EFB copies, and of each copy,
    // by waiting for the GPU at every boundary; logged as averages every 300 frames.  Slows the frame itself.
    static const bool gpuSeg = debugEnv("PETARI_GPUSEG") != nullptr;
    struct SegStat {
        double drawMs = 0, copyMs = 0;
        u64 draws = 0, batches = 0, pixels = 0;
        u32 copyW = 0, copyH = 0, copyFmt = 0;
    };
    static SegStat segStats[16];
    static u32 segFrames = 0;
    int seg = 0;
    int copiesSeen = 0;  // PETARI_SKIPSEG=n: skip the draws between EFB copies n-1 and n (bisect)
    static const int skipSeg = debugEnv("PETARI_SKIPSEG") ? atoi(debugEnv("PETARI_SKIPSEG")) : -1;
    u64 segT = 0;
    u32 segDraws = 0, segBatches = 0;
    auto segNow = [] {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
    };
    if (gpuSeg && !eye) {
        glFinish();
        segT = segNow();
    }
    // GALAXY_PASSCUT=2: the last copy before which the depth buffer is still
    // needed later on; copies from dropDepthFrom on may drop it.
    size_t dropDepthFrom = items.size();
    const bool cutDepth = (passCut() & 2) && !eye && hudMode == HudMode::Inline;
    if (cutDepth) {
        for (size_t i = items.size(); i-- > 0;) {
            const Item& b = items[i];
            if (b.type == IT_DRAW && b.depthTest && b.program && b.idxCount) break;
            if (b.type == IT_COPY) {
                bool zcopy = !((b.copy[9] >> 14) & 1) && (b.copyPixFmt & 7) == 3;
                if (zcopy) break;
                dropDepthFrom = i;
            }
        }
        static unsigned cutFrames = 0;
        if (cutFrames++ % 600 == 300) {
            size_t copiesAll = 0, copiesCut = 0;
            for (size_t i = 0; i < items.size(); i++) {
                if (items[i].type != IT_COPY) continue;
                copiesAll++;
                copiesCut += i >= dropDepthFrom;
            }
            port_log("passcut: %d, depth dropped at %u of %u copies", passCut(), (unsigned)copiesCut, (unsigned)copiesAll);
        }
    }
    // GALAXY_ZPRE=1 (test): stretches of the frame draw the depth of their
    // opaque batches first, so the pixels of a surface another one covers
    // are never shaded.  The picture stays the same: a stretch ends at each
    // copy and at each batch that uses depth in any other way than "nearer or
    // equal passes".  Costs the batches' vertices twice.
    static const bool zPre = debugEnv("GALAXY_ZPRE") && strcmp(debugEnv("GALAXY_ZPRE"), "1") == 0;
    const bool zPreOn = zPre && !eye && hudMode == HudMode::Inline && stopAfter < 0;
    bool zPhase = false;
    size_t zStart = 0, zEnd = 0;
    auto zOpaque = [&](const Item& b) {
        if (b.type != IT_DRAW || !b.program || !b.idxCount || b.blend || (b.colorMask & 7) != 7 || b.prim != GL_TRIANGLES) return false;
        if (!b.depthTest || !b.depthWrite || b.depthFunc != GL_LEQUAL || !b.useVr) return false;
        const ShaderUid& u = itemUids[b.uid];
        uint32_t f0 = u.alphaFunc & 7, f1 = (u.alphaFunc >> 3) & 7;
        return f0 == 7 && f1 == 7 && !u.zTex;
    };
    auto zEnds = [&](size_t i) {
        const Item& b = items[i];
        if (b.type == IT_COPY) return i != silCopy && i != unreadCopy;
        if (b.type == IT_MARKER) return b.marker == MARK_HUD_BEGIN || b.marker == MARK_HUD_END;
        if (b.colorMask == 8) return true;  // shadow volumes
        return b.depthTest && b.depthFunc != GL_LEQUAL && !(b.depthFunc == GL_ALWAYS && !b.depthWrite);
    };
    static unsigned zFrames = 0, zRuns = 0, zBatches = 0;
    static unsigned meshDraws = 0, meshFrames = 0;
    if (meshUniforms() && !eye && ++meshFrames == 600) {
        port_log("meshuni: %.1f meshes a frame drawn with their state as uniforms", meshDraws / 600.0);
        meshFrames = meshDraws = 0;
    }
    glTimer.part(GlTimer::Begin);
    // GALAXY_BATCHTIME=1 (profiling): one picture in 400 waits for the GPU
    // after every batch, and the ones that took longest are logged with their
    // shaders.  Each wait also makes the tiler write out and read back the
    // target, so the median batch is the floor to subtract.
    // =2: the picture after one that took over 55 ms, at most 16 times, 1.5 s apart.
    // =3: no waits; only says where the pictures over 55 ms spent their time.
    static const int batchTime = debugEnv("GALAXY_BATCHTIME") ? atoi(debugEnv("GALAXY_BATCHTIME")) : 0;
    static unsigned batchFrames = 0, batchSlowTold = 0;
    static int64_t batchSlowNs = 0;
    static bool batchSlow = false;
    const bool batchSlowNow = batchTime == 2 && !eye && batchSlow && batchSlowTold < 16 && pictureT0 - batchSlowNs > 1500000000ll;
    if (batchSlowNow) batchSlowTold++, batchSlowNs = pictureT0;
    const bool batchTimed = (batchTime == 1 && !eye && ++batchFrames % 400 == 0) || batchSlowNow;
    struct BatchCost {
        double ms;
        u32 item;
    };
    std::vector<BatchCost> batchTimes;
    int64_t batchT = 0;
    if (batchTimed) {
        glFinish();
        batchT = port_host_time_ns();
    }
    size_t bloomPart = 0, bloomTile = 0;  // the copy of the part being drawn, its target
    int tileX = 0, tileY = 0;
    // The shadow shape's draws come first, then the frame in its order.
    for (size_t pos = 0; pos < items.size() + hoisted || zPhase; pos++) {
        if (zPhase && pos == zEnd) {
            zPhase = false;
            pos = zStart;
        } else if (zPreOn && !zPhase && pos >= hoisted && pos >= zEnd) {
            zStart = pos;
            zEnd = pos + 1;
            unsigned opaque = 0;
            if (!zEnds(pos - hoisted)) {
                opaque = zOpaque(items[pos - hoisted]);
                for (; zEnd < items.size() + hoisted && !zEnds(zEnd - hoisted); zEnd++) opaque += zOpaque(items[zEnd - hoisted]);
            }
            if (opaque >= 8) {
                zPhase = true;
                zRuns++;
                zBatches += opaque;
            }
        }
        const bool shadowPass = pos < hoisted;
        const size_t itemIndex = shadowPass ? shadowFirst + pos : pos - hoisted;
        if (hoisted && pos == hoisted) {
            copyShadowShape(items[shadowCopy]);
            cur = &efb;
            clearTarget(efb, false);
            lastProgram = ~0u;
            lastVao = ~0u;
            gs.forget();
        }
        if (!shadowPass && hoisted && itemIndex >= shadowFirst && itemIndex <= shadowCopy) continue;
        if (itemIndex == silCopy || itemIndex == unreadCopy) continue;
        const Item& it = items[itemIndex];
        glTimer.item = (int)itemIndex;
        const bool tilePass = !shadowPass && bloomEnd && itemIndex >= bloomFirst && itemIndex < bloomEnd;
        if (glowCopy && itemIndex == glowBegin) {
            size_t g = 0;
            while (g < glowTargets.size() && glowTargets[g].depth != efb.depth) g++;
            if (g == glowTargets.size()) {
                EfbTarget t;
                t.width = efb.width;
                t.height = efb.height;
                t.depth = efb.depth;
                glGenTextures(1, &t.color);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, t.color);
                glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, t.width, t.height);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glGenFramebuffers(1, &t.fbo);
                glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.color, 0);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, t.depth, 0);
                glowTargets.reserve(16);  // (cur points into it)
                glowTargets.push_back(t);
            }
            cur = &glowTargets[g];
            glBindFramebuffer(GL_FRAMEBUFFER, cur->fbo);
            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            lastProgram = ~0u;
            lastVao = ~0u;
            gs.forget();
            continue;
        }
        if (glowCopy && itemIndex > glowBegin && itemIndex <= glowSources) continue;  // the copy and the fill
        if (glowCopy && itemIndex == glowCopy) {
            if (((it.copyZmode >> 4) & 1) && ((it.copy[9] >> 11) & 1)) {  // the copy clears the depth, below
                const GLenum ds[2] = {GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT};
                glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, ds);
            }
            int px, py;
            CopyFrom from{cur->color, 0, 0};
            partOf(bloomCopyOf[0], px, py, from.width, from.height);
            doCopy(it, efb, r, false, &from);
            lastProgram = ~0u;
            lastVao = ~0u;
            gs.forget();
            continue;
        }
        if (glowCopy && itemIndex == bloomEnd + 1) continue;  // the screen drawn back
        if (bloomPart && itemIndex == bloomEnd) {
            cur = &efb;
            glBindFramebuffer(GL_FRAMEBUFFER, cur->fbo);
            if (glowCopy && ((items[glowCopy].copyZmode >> 4) & 1) && ((items[glowCopy].copy[9] >> 11) & 1)) {
                glDisable(GL_SCISSOR_TEST);
                glDepthMask(GL_TRUE);
                glStencilMask(0xFF);
                glClearDepthf((items[glowCopy].copy[8] & 0xFFFFFF) / 16777215.0f);
                glClearStencil(0);
                glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            }
            bloomPart = 0;
            lastProgram = ~0u;
            lastVao = ~0u;
            gs.forget();
        } else if (tilePass && it.type == IT_DRAW && (!bloomPart || !sameRect(bloomPart, bloomCopyOf[itemIndex - bloomFirst]))) {
            bloomTile = bloomPart ? bloomTile + 1 : 0;
            bloomPart = bloomCopyOf[itemIndex - bloomFirst];
            int tw, th;
            partOf(bloomPart, tileX, tileY, tw, th);
            if (bloomTile >= bloomTiles.size()) bloomTiles.resize(bloomTile + 1);
            EfbTarget& tt = bloomTiles[bloomTile];
            if (tt.width != tw || tt.height != th) {
                if (tt.fbo) {
                    glDeleteFramebuffers(1, &tt.fbo);
                    glDeleteTextures(1, &tt.color);
                }
                glGenTextures(1, &tt.color);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, tt.color);
                glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, tw, th);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                glGenFramebuffers(1, &tt.fbo);
                glBindFramebuffer(GL_FRAMEBUFFER, tt.fbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tt.color, 0);
                tt.width = tw;
                tt.height = th;
            }
            cur = &tt;
            glBindFramebuffer(GL_FRAMEBUFFER, tt.fbo);
            // The game cleared the screen to black before this.
            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            lastProgram = ~0u;
            lastVao = ~0u;
            gs.forget();
        }
        if (zPhase && !zOpaque(it)) continue;
        if (stopAfter >= 0 && it.type == IT_DRAW) {
            if (stopAfter < (int)it.draws) {
                break;
            }
            stopAfter -= (int)it.draws;
        }
        if (it.type == IT_MARKER) {
            if (it.marker == MARK_SCENE_DEPTH && tagPlayer && cur == &efb) {
                // The scene's depth and the player tags, at the snapshot's
                // size (nearest sample).
                EfbTarget& snap = *eye->depthSnapshot;
                glBindFramebuffer(GL_READ_FRAMEBUFFER, efb.fbo);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, snap.fbo);
                glDisable(GL_SCISSOR_TEST);
                glBlitFramebuffer(0, 0, efb.width, efb.height, 0, 0, snap.width, snap.height, GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT,
                                  GL_NEAREST);
                glBindFramebuffer(GL_FRAMEBUFFER, cur->fbo);
                gs.forget();
                snapshotTaken = true;
                continue;
            }
            if (it.marker != MARK_HUD_BEGIN && it.marker != MARK_HUD_END) {
                continue;
            }
            inHudSection = it.marker == MARK_HUD_BEGIN;
            if (hudMode == HudMode::Target) {
                cur = inHudSection ? hud : &efb;
                glBindFramebuffer(GL_FRAMEBUFFER, cur->fbo);
            }
            continue;
        }
        if (inHudSection && hudMode == HudMode::Skip) {
            continue;
        }
        bool toHudTarget = inHudSection && hudMode == HudMode::Target;
        if (it.type == IT_COPY) {
            static const bool noCopies = debugEnv("PETARI_NOCOPY") != nullptr;  // perf experiments
            if (noCopies && !((it.copy[9] >> 14) & 1)) continue;
            if (gpuSeg && !eye && seg < 15) {
                glFinish();
                u64 t1 = segNow();
                segStats[seg].drawMs += (t1 - segT) / 1e6;
                segStats[seg].draws += segDraws;
                segStats[seg].batches += segBatches;
                segT = t1;
            }
            if (cutDepth && (size_t)(&it - items.data()) >= dropDepthFrom) {
                const GLenum ds[2] = {GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT};
                glBindFramebuffer(GL_FRAMEBUFFER, cur->fbo);
                glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, ds);
            }
            glTimer.part(GlTimer::State);
            const CopyFrom part{cur->color, cur->width, cur->height};
            if (tilePass) doCopy(it, efb, r, false, &part);
            else doCopy(it, *cur, r, eye != nullptr);
            glTimer.part(GlTimer::Copy);
            if (batchTimed) {
                glFinish();
                batchT = port_host_time_ns();
            }
            copiesSeen++;
            if (gpuSeg && !eye && seg < 15) {
                glFinish();
                u64 t1 = segNow();
                segStats[seg].copyMs += (t1 - segT) / 1e6;
                segStats[seg].copyW = (it.copy[2] & 0x3FF) + 1;
                segStats[seg].copyH = ((it.copy[2] >> 10) & 0x3FF) + 1;
                segStats[seg].copyFmt = ((it.copy[9] >> 14) & 1) ? 0xFF : (((it.copy[9] >> 4) & 7) | (((it.copy[9] >> 3) & 1) << 3));
                segT = t1;
                seg++;
                segDraws = segBatches = 0;
            }
            glBindFramebuffer(GL_FRAMEBUFFER, cur->fbo);
            lastProgram = ~0u;
            lastVao = ~0u;
            gs.forget();
            continue;
        }
        if (!it.program || !it.idxCount) {
            continue;
        }
        if (copiesSeen == skipSeg && !eye) {
            continue;
        }
        // GALAXY_DBG_SKIP (bisect, test only): leave out a kind of batch.
        //   shadowvol: alpha-only draws (the shadow volumes, cmask 8);
        //   shadowapply: the shadow apply draws (dst-alpha blends 304/305);
        //   hud: the HUD.
        //   raster: vertices are shaded, nothing is rasterised (vertex cost);
        //   all: no draws at all (uploads, copies and clears remain).
        static const int dbgSkip = [] {
            const char* v = debugEnv("GALAXY_DBG_SKIP");
            if (!v) return 0;
            return strcmp(v, "shadowvol") == 0 ? 1 : strcmp(v, "shadowapply") == 0 ? 2 : strcmp(v, "shadows") == 0 ? 3 : strcmp(v, "hud") == 0 ? 4
                   : strcmp(v, "raster") == 0 ? 8 : strcmp(v, "all") == 0 ? 16 : 0;
        }();
        if (dbgSkip) {
            bool vol = it.colorMask == 8 && it.useVr;
            bool apply = it.blend && (it.srcRGB == 0x304 || it.dstRGB == 0x305);
            if (((dbgSkip & 1) && vol) || ((dbgSkip & 2) && apply) || (dbgSkip == 4 && it.hud) || dbgSkip == 16) continue;
        }
        segDraws += it.draws;
        segBatches++;
        EfbTarget& t = *cur;
        const bool smallPass = shadowPass || tilePass;  // a part of the screen in a target of its own
        const int partX = shadowPass ? shX : tileX, partY = shadowPass ? shY : tileY;
        float fx = (float)(smallPass ? efb : t).width / (float)nativeW, fy = (float)(smallPass ? efb : t).height / (float)nativeH;
        if (it.useVr && vrEye) {
            setViewport(0, 0, t.width, t.height);
            setScissor(false, 0, 0, 0, 0);
        } else {
            int vx = (int)lroundf(it.vp[0] * fx), vw = (int)lroundf(it.vp[2] * fx);
            int vh = (int)lroundf(it.vp[3] * fy);
            int vy = (smallPass ? efb : t).height - (int)lroundf(it.vp[1] * fy) - vh;
            if (smallPass) vx -= partX, vy -= partY;
            setViewport(vx, vy, vw, vh);
            int sx = (int)lroundf(it.sc[0] * fx), sr = (int)lroundf(it.sc[2] * fx);
            int st = (int)lroundf(it.sc[1] * fy), sb = (int)lroundf(it.sc[3] * fy);
            if (it.hud && eye && eye->flatStereo && eye->stereo[3] != 0.0f) {
                // A stereo pair's HUD is shifted and widened (see the vertex
                // shader): its scissor boxes go with it.
                float shift = eye->stereo[3];
                auto moved = [&](int x) {
                    float n = (x * 2.0f / t.width - 1.0f) * (1.0f + fabsf(shift)) + shift;
                    return (int)lroundf((n + 1.0f) * 0.5f * t.width);
                };
                sx = moved(sx);
                sr = moved(sr);
            }
            if (smallPass) {
                // (from the screen's corner to the small target's)
                int lo = efb.height - sb - partY, hi = efb.height - st - partY;
                sx -= partX, sr -= partX;
                if (sx < 0) sx = 0;
                if (lo < 0) lo = 0;
                sb = t.height - lo;
                st = t.height - hi;
            }
            setScissor(true, sx, t.height - sb, sr - sx > 0 ? sr - sx : 0, sb - st > 0 ? sb - st : 0);
            // GALAXY_DBG_TINY=1 (bisect): every draw clipped to one pixel, so the GPU still runs every vertex but
            // almost no pixels.
            static const bool tiny = debugEnv("GALAXY_DBG_TINY") != nullptr;
            if (tiny) setScissor(true, 0, 0, 1, 1);
        }

        if (zPhase) {
            setColorMask(0);
            setBlend(false, 0, 0, 0, 0, 0, 0, 0.0f);
        } else if (toHudTarget) {
            hudDraws++;
            // The HUD target keeps premultiplied coverage in alpha for the
            // compositor: opaque draws write 1, blended ones accumulate.
            setColorMask((it.colorMask & 1) ? 15 : 0);
            setBlend(true, it.blend ? it.srcRGB : GL_ONE, it.blend ? it.dstRGB : GL_ZERO, it.blend ? GL_ONE : GL_CONSTANT_ALPHA,
                     it.blend ? GL_ONE_MINUS_SRC_ALPHA : GL_ZERO, it.blend ? it.eq : GL_FUNC_ADD, GL_FUNC_ADD, 1.0f);
        } else {
            setColorMask(it.colorMask);
            if (it.blend || it.dstAlpha) {
                GLenum srcA = it.srcRGB, dstA = it.dstRGB;
                if (it.dstAlpha) {
                    srcA = GL_CONSTANT_ALPHA;
                    dstA = GL_ZERO;
                }
                setBlend(true, it.blend ? it.srcRGB : GL_ONE, it.blend ? it.dstRGB : GL_ZERO, srcA, dstA, it.blend ? it.eq : GL_FUNC_ADD,
                         it.dstAlpha ? GL_FUNC_ADD : it.eq, it.dstAlphaValue);
                if (glowCopy && itemIndex == glowAdd && ((items[glowCopy].copy[9] >> 11) & 1) && ((items[glowCopy].copyCmode >> 4) & 1)) {
                    // The alpha the sources' copy would have cleared the screen to.
                    setColorMask(it.colorMask | 8);
                    setBlend(true, it.srcRGB, it.dstRGB, GL_CONSTANT_ALPHA, GL_ZERO, it.eq, GL_FUNC_ADD, ((items[glowCopy].copy[6] >> 8) & 0xFF) / 255.0f);
                }
            } else {
                setBlend(false, 0, 0, 0, 0, 0, 0, 0.0f);
            }
        }
        // A sky in VR writes no depth: its layers all stand at one depth
        // just short of the far plane (the vertex shader), where the division
        // by w rounds by about a step of the 24-bit depth, so a layer over
        // another (Sweet Sweet Galaxy's clouds over its sea) failed the depth
        // test a triangle or a row at a time and the layer below showed.
        // Without depth they keep their draw order, behind the scenery.
        setDepth(it.depthTest, it.depthFunc, it.depthTest && it.depthWrite && !(vrEye && it.sky));
        setCull(it.cull, it.cullFace);
        if (tagPlayer) {
            setStencil(!toHudTarget && it.depthTest && it.depthWrite, it.player ? 1 : 0);
        }

        if (itemIndex == silCopy + 1 && silCopy != ~(size_t)0) {
            // The silhouette fill: its state as set above, its alpha from the tile.
            glUseProgram(silhouetteProgram);
            glBindVertexArray(copyVao);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            lastProgram = ~0u;
            lastVao = ~0u;
            continue;
        }

        if (it.fill && !eye && !zPhase) {
            static int told = 0;
            if (told < 12) {
                told++;
                port_log("fastclear: item %u, %s%s, colour mask %x to %.3f %.3f %.3f %.3f, depth %.6f, rectangle %d,%d-%d,%d", (u32)itemIndex,
                         it.fill & 1 ? "colour " : "", it.fill & 2 ? "depth" : "", it.colorMask, it.fillColor[0], it.fillColor[1], it.fillColor[2],
                         it.fillColor[3], it.fillZ, it.sc[0], it.sc[1], it.sc[2], it.sc[3]);
            }
            if (fastClear() == 1) {
                if (it.fill & 1) glClearColor(it.fillColor[0], it.fillColor[1], it.fillColor[2], it.fillColor[3]);
                if (it.fill & 2) glClearDepthf(it.fillZ);
                glClear((it.fill & 1 ? GL_COLOR_BUFFER_BIT : 0) | (it.fill & 2 ? GL_DEPTH_BUFFER_BIT : 0));
            } else {
                glUseProgram(fillProgram);
                glUniform1f(fillZLoc, it.fillZ * 2.0f - 1.0f);
                glUniform4fv(fillColorLoc, 1, it.fillColor);
                setCull(false, 0);
                setBlend(false, 0, 0, 0, 0, 0, 0, 0.0f);
                glBindVertexArray(copyVao);
                glDrawArrays(GL_TRIANGLES, 0, 3);
                lastProgram = ~0u;
                lastVao = ~0u;
            }
            if (batchTimed) {
                glFinish();
                int64_t t = port_host_time_ns();
                batchTimes.push_back({(double)(t - batchT) / 1e6, (u32)itemIndex});
                batchT = port_host_time_ns();
            }
            continue;
        }

        glTimer.part(GlTimer::State);
        GLuint prog = it.program;
        if (cutActive && it.useVr && it.uid < cutProgs.size() && cutProgs[it.uid]) {
            prog = cutProgs[it.uid];
        }
        if (prog != lastProgram) {
            glUseProgram(prog);
            lastProgram = prog;
            ordinalLoc = firstOrdinalLoc(prog);
        }
        u32 ordinal = it.firstOrdinal;
        if (it.mesh && (itemUids[it.uid].hud & kUidMesh) && setMeshUniforms(prog, itemUids[it.uid], it.firstOrdinal & ~kMeshRecord, &ordinal)) meshDraws++;
        glUniform1ui(ordinalLoc, ordinal);
        if (!zPhase && pixUniforms() && (size_t)it.pix * 4 < pixStates.size()) {
            setPixUniforms(prog, itemUids[it.uid], pixStates.data() + (size_t)it.pix * 4, pixStates.size() / 4 - it.pix);
        }
        glTimer.part(GlTimer::Uniforms);
        for (int u = 0; u < 8 && !zPhase; u++) {
            u32 tr = it.tex[u];
            if (!(it.texMask & (1u << u)) || tr == ~0u) {
                continue;
            }
            if (tr & 0x80000000u) {
                auto cit = findCopy((tr & 0x00FFFFFF) << 5, (tr & 0x40000000u) != 0);
                bindTexture(u, cit != copies.end() ? cit->second.tex : 0, sampler(it.texMode0[u], it.texMode1[u], 1));
            } else if (tr < textures.size()) {
                bindTexture(u, textures[tr]->glTex,
                            sampler(it.texMode0[u], it.texMode1[u], autoMip(*textures[tr]) ? kAutoMips : textures[tr]->levels));
            }
        }

        glTimer.part(GlTimer::Textures);
        GLuint v = vao(it.flags);
        GLuint elems = it.mesh ? it.mesh->ibo : ibo;
        if (v != lastVao || elems != lastElems) {
            if (v != lastVao) glBindVertexArray(v);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, elems);
            lastVao = v;
            lastElems = elems;
        }
        const GLuint vb = it.mesh ? it.mesh->vbo : vbo;
        const GLintptr vbAt = it.mesh ? 0 : (GLintptr)it.firstWord * 4;
        // (The binding belongs to the vertex array; the flags that choose it
        // fix the stride too.)
        if (!meshArena() || v != vbVao || vb != lastVb || vbAt != lastVbAt) {
            glBindVertexBuffer(0, vb, vbAt, (GLsizei)(vtxWords(it.flags) * 4));
            vbVao = v;
            lastVb = vb;
            lastVbAt = vbAt;
        }
        if (it.prim == GL_LINES) {
            // GX lines have a width (the depth of field draws its ramp two
            // pixels high with one).
            float lw = roundf((float)it.lineSize / 6.0f * (float)efb.height / (float)(nativeH ? nativeH : 456));
            glLineWidth(lw < 1.0f ? 1.0f : lw);
        }
        // Only around the draw: the discard would also drop clears and copies.
        if (dbgSkip == 8) glEnable(GL_RASTERIZER_DISCARD);
        // GALAXY_DRAWRANGE: the driver is told which vertices a draw uses
        // instead of reading all its indices to find out.
        // On by default (galaxy85: 1-2 ms of render thread time a picture), 0 = off.
        static const bool drawRange = !(debugEnv("GALAXY_DRAWRANGE") && strcmp(debugEnv("GALAXY_DRAWRANGE"), "0") == 0);
        glTimer.part(GlTimer::State);
        if (it.mesh && it.runs) {
            const uintptr_t base = it.mesh->arena ? it.mesh->idxByte : 0;
            for (u32 k = it.run; k < it.run + it.runs; k++) {
                const MeshRun& run = this->cur->meshRuns[k];
                glDrawRangeElementsBaseVertex(GL_TRIANGLES, run.minVertex, run.maxVertex, (GLsizei)run.count, GL_UNSIGNED_SHORT,
                                              (const void*)(base + (uintptr_t)run.first * 2), it.mesh->arena ? (GLint)it.mesh->baseVertex : 0);
            }
            glTimer.part(GlTimer::MeshDraw);
        } else if (it.mesh && it.mesh->arena) {
            glDrawRangeElementsBaseVertex(GL_TRIANGLES, 0, (GLuint)(it.mesh->words.size() / vtxWords(it.flags)) - 1, (GLsizei)it.idxCount,
                                          GL_UNSIGNED_SHORT, (const void*)(uintptr_t)it.mesh->idxByte, (GLint)it.mesh->baseVertex);
            glTimer.part(GlTimer::MeshDraw);
        } else if (it.mesh) {
            if (drawRange) {
                glDrawRangeElements(GL_TRIANGLES, 0, (GLuint)(it.mesh->words.size() / vtxWords(it.flags)) - 1, (GLsizei)it.idxCount, GL_UNSIGNED_SHORT, nullptr);
            } else {
                glDrawElements(GL_TRIANGLES, (GLsizei)it.idxCount, GL_UNSIGNED_SHORT, nullptr);
            }
            glTimer.part(GlTimer::MeshDraw);
        } else {
            if (drawRange) {
                glDrawRangeElements(it.prim, 0, (GLuint)((it.endWord - it.firstWord) / vtxWords(it.flags)) - 1, (GLsizei)it.idxCount, GL_UNSIGNED_INT,
                                    (const void*)((uintptr_t)it.idxOffset * 4));
            } else {
                glDrawElements(it.prim, (GLsizei)it.idxCount, GL_UNSIGNED_INT, (const void*)((uintptr_t)it.idxOffset * 4));
            }
            glTimer.part(GlTimer::Draw);
        }
        if (dbgSkip == 8) glDisable(GL_RASTERIZER_DISCARD);
        if (batchTimed) {
            glFinish();
            int64_t t = port_host_time_ns();
            batchTimes.push_back({(double)(t - batchT) / 1e6, (u32)itemIndex});
            batchT = port_host_time_ns();
        }
        static const bool glCheck = debugEnv("PETARI_GLCHECK") != nullptr;
        if (glCheck) {
            // PETARI_GLCHECK=1: report GL errors and draws skipped for want of a program (first 40 of each).
            static int errs = 0, noProg = 0;
            GLenum e = glGetError();
            if (e != GL_NO_ERROR && errs < 40) {
                errs++;
                port_log("glcheck: draw err 0x%x prog %u flags 0x%x texmask 0x%x prim 0x%x count %u", e,
                         prog, (unsigned)it.flags, (unsigned)it.texMask, (unsigned)it.prim, (unsigned)it.idxCount);
            }
            if (!prog && noProg < 40) {
                noProg++;
                port_log("glcheck: draw without a program yet (flags 0x%x)", (unsigned)it.flags);
            }
        }
    }
    glTimer.part(GlTimer::State);
    glTimer.frame();
    if (batchTime >= 2 && !eye && !batchTimed) {
        const double ms = (port_host_time_ns() - pictureT0) / 1e6;
        batchSlow = ms > 55.0;
        static unsigned slowTold = 0;
        if (batchSlow && slowTold < 400) {
            slowTold++;
            char where[256] = "";
            for (int i = 0, at = 0; i < 3 && glTimer.on; i++) {
                const GlTimer::Top& x = glTimer.top[i];
                at += snprintf(where + at, sizeof(where) - at, ", %.1f ms in %s at item %d", x.ns / 1e6, GlTimer::names[x.part], x.item);
            }
            long mhz = 0;
            if (FILE* f = fopen("/sys/class/devfreq/gpu/cur_freq", "r")) {
                if (fscanf(f, "%ld", &mhz) != 1) mhz = 0;
                fclose(f);
            }
            port_log("slow picture: %.0f ms, number %u, %zu items, %dx%d, GPU at %ld MHz%s", ms, (unsigned)this->cur->number, items.size(), efb.width,
                     efb.height, mhz / 1000000, where);
        }
    }
    if (batchTimed && !batchTimes.empty()) {
        std::sort(batchTimes.begin(), batchTimes.end(), [](const BatchCost& a, const BatchCost& b) { return a.ms > b.ms; });
        const double floorMs = batchTimes[batchTimes.size() / 2].ms;
        double over = 0;
        for (const BatchCost& c : batchTimes) over += c.ms > floorMs ? c.ms - floorMs : 0;
        port_log("batchtime: %zu batches, median %.2f ms, %.1f ms above it in all", batchTimes.size(), floorMs, over);
        static std::unordered_set<u32> dumped;
        for (size_t k = 0; k < batchTimes.size() && k < 16; k++) {
            const Item& it = items[batchTimes[k].item];
            const ShaderUid& u = itemUids[it.uid];
            u32 h = 2166136261u;
            for (size_t b = 0; b < sizeof(u); b++) h = (h ^ ((const u8*)&u)[b]) * 16777619u;
            port_log("batchtime %2zu: +%.2f ms, item %u, key %08x, mesh %d, idx %u, texgens %u tev %u ind %u tex %02x, alpha %02x, blend %u(%x,%x), z %u/%u, "
                     "cmask %x, cull %u, fog %x, hud %u, vp %.0fx%.0f",
                     k, batchTimes[k].ms - floorMs, batchTimes[k].item, h, it.mesh != nullptr, it.idxCount, u.numTexGens, u.numTevStages, u.numIndStages,
                     it.texMask, u.alphaFunc, it.blend, it.srcRGB, it.dstRGB, it.depthTest, it.depthWrite, it.colorMask, it.cull, u.fogSel, it.hud,
                     it.vp[2], it.vp[3]);
            for (int x = 0; x < 8; x++) {
                if (!(it.texMask & (1u << x)) || it.tex[x] == ~0u) continue;
                if (it.tex[x] & 0x80000000u) {
                    port_log("batchtime     tex %d: screen copy, modes %08x %08x", x, it.texMode0[x], it.texMode1[x]);
                } else if (it.tex[x] < textures.size()) {
                    const TexImage& im = *textures[it.tex[x]];
                    port_log("batchtime     tex %d: %ux%u, %u levels, modes %08x %08x", x, im.width, im.height, im.levels, it.texMode0[x], it.texMode1[x]);
                }
            }
            if (k < 10 && dumped.size() < 24 && dumped.insert(h).second) {
                std::string fs = genFragmentShader(u);
                for (char& ch : fs) {
                    if (ch == '\n') ch = '|';
                }
                for (size_t i = 0; i < fs.size(); i += 900) port_log("big %08x fs: %s", h, fs.substr(i, 900).c_str());
            }
        }
    }
    if (zPreOn && ++zFrames == 600) {
        port_log("zpre: %.1f stretches, %.1f batches a frame drawn for depth first", zRuns / 600.0, zBatches / 600.0);
        zFrames = zRuns = zBatches = 0;
    }
    if (gpuSeg && !eye) {
        glFinish();
        int last = seg < 15 ? seg : 15;
        segStats[last].drawMs += (segNow() - segT) / 1e6;
        segStats[last].draws += segDraws;
        segStats[last].batches += segBatches;
        if (++segFrames == 300) {
            for (int k = 0; k <= 15; k++) {
                SegStat& ss = segStats[k];
                if (ss.drawMs == 0 && ss.copyMs == 0) continue;
                port_log("gpuseg %d: draws %.1f ms (%.0f draws, %.0f batches a frame), then copy %ux%u fmt %x %.1f ms", k, ss.drawMs / segFrames,
                         (double)ss.draws / segFrames, (double)ss.batches / segFrames, ss.copyW, ss.copyH, ss.copyFmt, ss.copyMs / segFrames);
                ss = SegStat();
            }
            segFrames = 0;
        }
    }
    glBindVertexArray(0);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    if (tagPlayer) {
        glDisable(GL_STENCIL_TEST);
    }
    glStencilMask(0xFF);
    // Nothing reads the depth buffers after the frame (the next frame starts
    // by clearing them; SpaceWarp's snapshot was taken on the way): the
    // tiler need not write them back to memory.
    const GLenum depthOnly[2] = {GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT};
    glBindFramebuffer(GL_FRAMEBUFFER, efb.fbo);
    glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, depthOnly);
    if (hudMode == HudMode::Target) {
        glBindFramebuffer(GL_FRAMEBUFFER, hud->fbo);
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, depthOnly);
    }
}

// ---------------------------------------------------------------------------
// Public interface
// ---------------------------------------------------------------------------
static Renderer::Impl* sImpl;
extern std::atomic<uint64_t> gGameStep, gEndFramesAsked, gEndFramesDone;  // gx_recorder.cpp

// GALAXY_FRAMESKIP (game thread, once per update): whether this update's
// scene is drawn.  The game logic steps every update either way; a skipped
// update only leaves out the draw pass (as the cutscene fast-forward does),
// so no GX commands are made, recorded or prepared for a picture that would
// never reach the screen (the game made ~50 a second, the screen shows ~20).
//   0 (default off the SP): every update is drawn.
//   auto: drawn when the pipeline is ready for a new picture (nothing being
//     recorded and none waiting to be prepared or shown); at least every 4th.
//   queue (SP default): like auto, but a finished picture may wait for the renderer while
//     the next one is drawn.  auto decides once per update (16.7 ms), so a
//     picture can only start on that grid after the last one was taken.
//   2, 3: every 2nd / 3rd update is drawn.
extern "C" int port_image_effects_off(void) {
    static const int off = debugEnv("GALAXY_NOFX") && strcmp(debugEnv("GALAXY_NOFX"), "1") == 0;
    return off;
}

extern "C" int port_gx_recording(void);  // gx_fifo.cpp

extern "C" int port_frame_should_draw(void) {
    gGameStep++;
    static const int mode = [] {
        const char* v = debugEnv("GALAXY_FRAMESKIP");
#ifdef PORT_SP
        // queue by default on the SP since galaxy90; auto since galaxy41b (game 45 -> 55-60 updates
        // a second, cooler: galaxy41 S).
        if (!v || !*v) v = "queue";
#endif
        if (!v || !*v || strcmp(v, "0") == 0) return 0;
        if (strcmp(v, "auto") == 0) return -1;
        if (strcmp(v, "queue") == 0) return -2;
        int n = atoi(v);
        return n >= 2 && n <= 4 ? n : 0;
    }();
    static unsigned skipped = 0;
    static bool logged = false;
    if (!logged && mode != 0) {
        logged = true;
        port_log("frameskip: %s", mode == -2 ? "queue (one finished picture may wait)" : mode < 0 ? "auto (draw when the pipeline wants a picture)" : mode == 2 ? "draw 1 in 2" : mode == 3 ? "draw 1 in 3" : "draw 1 in 4");
    }
    bool draw;
    if (mode == 0) {
        draw = true;
    } else if (mode > 0) {
        draw = skipped + 1 >= (unsigned)mode;
    } else {
        // Why updates were skipped (PETARI_PERFLOG, every 600 updates).
        static unsigned nDrawn = 0, nRecording = 0, nWanted = 0, nBuilt = 0, nForced = 0;
        bool recording = gEndFramesAsked.load() != gEndFramesDone.load();
        // GALAXY_SKIPRULE: recording while the recording thread has commands
        // left.  The count above goes up at the screen flip, which is also
        // when this step starts: after a drawn step it nearly always said
        // "still recording", and a game at 60 drew every second step only.
        // On by default (galaxy87: Good Egg 30 -> 40 pictures a second, Honeyhive 29 -> 38), 0 = off.
        static const bool byWork = !(debugEnv("GALAXY_SKIPRULE") && strcmp(debugEnv("GALAXY_SKIPRULE"), "0") == 0);
        if (byWork) recording = port_gx_recording() != 0;
        bool waiting = false, finished = false;
        if (sImpl) {
            std::lock_guard<std::mutex> lock(sImpl->workLock);
            waiting = sImpl->wanted != nullptr;
            finished = sImpl->built != nullptr;
        }
        bool ready = !recording && !waiting && (mode == -2 || !finished);
        draw = ready || skipped >= 3;
        if (ready) nDrawn++;
        else if (draw) nForced++;
        else if (recording) nRecording++;
        else if (waiting) nWanted++;
        else nBuilt++;
        static const bool perfLog = debugEnv("PETARI_PERFLOG") != nullptr;
        if (nDrawn + nForced + nRecording + nWanted + nBuilt >= 600) {
            if (perfLog) {
                port_log("perf: of 600 updates: %u drawn, %u drawn as the 4th; skipped while recording %u, waiting for prepare %u, finished picture not taken %u",
                         nDrawn, nForced, nRecording, nWanted, nBuilt);
            }
            nDrawn = nForced = nRecording = nWanted = nBuilt = 0;
        }
    }
    if (draw) {
        skipped = 0;
    } else {
        skipped++;
    }
    return draw ? 1 : 0;
}

bool Renderer::init() {
    if (!sImpl) {
        sImpl = new Impl();
        sImpl->init();
    }
    return sImpl->ready;
}

EfbTarget Renderer::createTarget(int width, int height) {
    EfbTarget t;
    t.width = width;
    t.height = height;
    glGenTextures(1, &t.color);
    glBindTexture(GL_TEXTURE_2D, t.color);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    // Depth with stencil: the stencil tags the player's pixels for SpaceWarp.
    glGenTextures(1, &t.depth);
    glBindTexture(GL_TEXTURE_2D, t.depth);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH24_STENCIL8, width, height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &t.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.color, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, t.depth, 0);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        port_log("gl: EFB target %dx%d incomplete (0x%x)", width, height, st);
    }
    return t;
}

EfbTarget Renderer::createDepthTarget(int width, int height) {
    EfbTarget t;
    t.width = width;
    t.height = height;
    glGenTextures(1, &t.depth);
    glBindTexture(GL_TEXTURE_2D, t.depth);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH24_STENCIL8, width, height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &t.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, t.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, t.depth, 0);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        port_log("gl: depth target %dx%d incomplete (0x%x)", width, height, st);
    }
    return t;
}

bool Renderer::setFoveation(EfbTarget& t, float focalX, float focalY, float gain, float foveaArea) {
    typedef void (*FoveationParams)(GLuint, GLuint, GLuint, GLfloat, GLfloat, GLfloat, GLfloat, GLfloat);
    static FoveationParams params = (FoveationParams)eglGetProcAddress("glTextureFoveationParametersQCOM");
    if (!params || !t.color) {
        return false;
    }
    const GLenum kFeatureBits = 0x8BFB;   // GL_TEXTURE_FOVEATED_FEATURE_BITS_QCOM
    const GLint kEnableBits = 0x1 | 0x2;  // FOVEATION_ENABLE | FOVEATION_SCALED_BIN_METHOD
    glBindTexture(GL_TEXTURE_2D, t.color);
    glTexParameteri(GL_TEXTURE_2D, kFeatureBits, kEnableBits);
    params(t.color, 0, 0, focalX, focalY, gain, gain, foveaArea);
    return glGetError() == GL_NO_ERROR;
}

void Renderer::destroyTarget(EfbTarget& t) {
    glDeleteFramebuffers(1, &t.fbo);
    glDeleteTextures(1, &t.color);
    glDeleteTextures(1, &t.depth);
    t = EfbTarget();
}

void Renderer::setFrame(std::shared_ptr<const Frame> frame) {
    flushDeletes();
    if (!frame || !sImpl) {
        return;
    }
    Impl& im = *sImpl;
    if (im.cur && im.cur->number == frame->number) {
        return;
    }
    std::unique_ptr<Prepared> p = im.spare ? std::move(im.spare) : std::unique_ptr<Prepared>(new Prepared());
    im.syncBuilder.build(std::move(frame), *p);
    im.upload(*p, true);
    im.spare = std::move(im.cur);
    im.cur = std::move(p);
    im.evictCopies();
}

// Hands the newest recorded frame to the worker if it has not had it yet.
void Renderer::Impl::requestLatest() {
    std::lock_guard<std::mutex> lock(workLock);
    auto latest = frameQueue().latest();
    if (latest && latest->number != lastRequested) {
        lastRequested = latest->number;
        wanted = std::move(latest);
        workCv.notify_one();
    }
}

// Game thread, as each frame is presented: preparation starts right away,
// so the frame is ready by the renderer's next refresh.
static void onFramePublished() {
    if (sImpl) {
        sImpl->requestLatest();
    }
}

bool Renderer::update() {
    flushDeletes();
    if (!sImpl) {
        return false;
    }
    Impl& im = *sImpl;
    if (!im.worker.joinable()) {
        im.startCompiler();
        PortHostAllocScope hostAlloc;
        im.worker = std::thread([&im] {
            PortHostAllocScope scope;
            pthread_setname_np(pthread_self(), "gx-prepare");
            if (port_prof_thread) port_prof_thread("gx-prepare");
            im.workerMain();
        });
        frameQueue().setListener(onFramePublished);
    }
    im.requestLatest();
    std::unique_ptr<Prepared> done;
    {
        std::lock_guard<std::mutex> lock(im.workLock);
        done = std::move(im.built);
        if (done) im.workCv.notify_one();  // the worker may build the next one
    }
    if (!done) {
        return false;
    }
    im.upload(*done, false);
    std::unique_ptr<Prepared> old = std::move(im.cur);
    im.cur = std::move(done);
    im.evictCopies();
    if (old) {
        old->frame.reset();  // let the recording's memory go
        std::lock_guard<std::mutex> lock(im.workLock);
        if (!im.spare) im.spare = std::move(old);
    }
    return true;
}

bool Renderer::hasFrame() const { return sImpl && sImpl->cur; }

uint64_t Renderer::frameNumber() const { return hasFrame() ? sImpl->cur->number : 0; }

const CameraInfo& Renderer::camera() const {
    static const CameraInfo none{};
    return hasFrame() ? sImpl->cur->cam : none;
}

void Renderer::render(EfbTarget& efb, const EyeView* eye, EfbTarget* hud, HudMode hudMode) {
    if (!hasFrame()) {
        if (sImpl) {
            sImpl->snapshotTaken = false;
            sImpl->hudDraws = 0;
        }
        return;
    }
    sImpl->execute(efb, eye, hud, hudMode, *this);
}

bool Renderer::snapshotTaken() const { return sImpl && sImpl->snapshotTaken; }
int Renderer::hudDrawCount() const { return sImpl ? sImpl->hudDraws : 0; }

void setShaderCachePath(const char* path) { sShaderCachePath = path ? path : ""; }

Renderer& renderer() {
    static Renderer r;
    return r;
}

}  // namespace gpu
