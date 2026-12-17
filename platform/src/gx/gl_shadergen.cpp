// SPDX-License-Identifier: GPL-2.0-or-later
// From GalaxyQuest (The Unlicense), with GalaxyQuest Handheld's changes. The
// TEV compare-mode expressions below ("comp16", "comp24", the tables in the
// colour and alpha combiners) are derived from Dolphin Emulator's
// Source/Core/VideoCommon/PixelShaderGen.cpp, Copyright 2008 Dolphin Emulator
// Project, GPL-2.0-or-later. This file is therefore under GPL-2.0-or-later and
// is used in this program under GPL-3.0-or-later: see THIRD_PARTY_NOTICES.md.
#include <algorithm>
// GLSL ES 3.2 generation for the GX pipeline.
#include "gl_shadergen.h"

#include <stdarg.h>
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>

#include "gpu.h"
#include "gx_record.h"

namespace gpu {

namespace {

struct Out {
    std::string s;
    void w(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        s += buf;
    }
};

const char* kUniformBlocks = R"(
layout(std430, binding = 0) readonly buffer RowBuf { vec4 rows[]; };
layout(std430, binding = 1) readonly buffer RecBuf { uint recs[]; };
layout(std430, binding = 2) readonly buffer StateBuf { vec4 st[]; };
layout(std140, binding = 2) uniform EyeBlock {
    vec4 vrView[4];
    vec4 vrProj[4];
    ivec4 vrFlags;
    vec4 vrFocus;
    vec4 vrCut;
    vec4 vrEyePos;
    vec4 vrStereo;
    vec4 vrStereo2;
};
)";

}  // namespace

#ifdef PORT_SP
constexpr bool kNoVr = true;
#else
constexpr bool kNoVr = false;
#endif
#ifdef PORT_SP
// Mali-G31 and other GPUs without shader storage buffers in the vertex stage
// (GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS is 0 there): the four read-only data
// arrays live in 2D textures instead, 2048 texels a row (a buffer texture's
// 64K-texel minimum is too small for a busy frame).  The generated code keeps
// its array syntax; every rows[i], recs[i], st[i] and vtxRec[i] becomes a
// texelFetch here (gl_renderer.cpp uploads the textures, kDataTexWidth).
const char* kDataTexDecls = R"(
layout(binding = 12) uniform highp sampler2D t_rows;
layout(binding = 13) uniform highp usampler2D t_recs;
layout(binding = 14) uniform highp sampler2D t_st;
layout(binding = 15) uniform highp usampler2D t_vtxRec;
ivec2 dataTexel(uint i) { return ivec2(int(i & 2047u), int(i >> 11)); }
vec4 fRows(uint i) { return texelFetch(t_rows, dataTexel(i), 0); }
vec4 fRows(int i) { return fRows(uint(i)); }
uint fRecs(uint i) { return texelFetch(t_recs, dataTexel(i >> 2u), 0)[i & 3u]; }
uvec4 fRecQ(uint q) { return texelFetch(t_recs, dataTexel(q), 0); }
uint fRecs(int i) { return fRecs(uint(i)); }
vec4 fSt(uint i) { return texelFetch(t_st, dataTexel(i), 0); }
vec4 fSt(int i) { return fSt(uint(i)); }
uint fVtxRec(uint i) { return texelFetch(t_vtxRec, dataTexel(i), 0).x; }
uint fVtxRec(int i) { return fVtxRec(uint(i)); }
)";

const char* kNanSafe = R"(
float nmax0(float x) { return x > 0.0 ? x : 0.0; }
float nclamp01(float x) { return x > 0.0 ? (x < 1.0 ? x : 1.0) : 0.0; }
vec2 nclamp01(vec2 v) { return vec2(nclamp01(v.x), nclamp01(v.y)); }
vec3 nclamp01(vec3 v) { return vec3(nclamp01(v.x), nclamp01(v.y), nclamp01(v.z)); }
vec4 nclamp01(vec4 v) { return vec4(nclamp01(v.x), nclamp01(v.y), nclamp01(v.z), nclamp01(v.w)); }
)";

// GALAXY_DBGFS=tex|ras|rasa (diagnostics): every fragment shows its first texture as sampled, its
// rasterised colour, that colour's alpha (Galaxy's lighting), or the normal result with the vertex alpha forced
// (draws without a vertex colour show magenta).
void replaceAll(std::string& s, const std::string& from, const std::string& to);
void debugFragment(std::string& s) {
    static const char* mode = getenv("GALAXY_DBGFS");
    const char* fin = "  o_color = clamp(outc, 0.0, 1.0);\n";
    size_t at = s.find(fin);
    if (!mode || at == std::string::npos) return;
    // Bisects that keep the real picture path but drop one cost each:
    // noalpha (no alpha-test discard: Mali keeps early depth and forward
    // pixel kill), notexs (every texture sample a constant), nofog.
    if (!strcmp(mode, "noalpha")) {
        replaceAll(s, ") discard;\n", ") {}\n");
        return;
    }
    if (!strcmp(mode, "notexs")) {
        const char* main = "void main() {\n";
        size_t m = s.find(main);
        if (m != std::string::npos) {
            replaceAll(s, "texture(s_tex", "dbgT(s_tex");
            m = s.find(main);
            s.insert(m, "vec4 dbgT(sampler2D t, vec2 uv) { return vec4(0.6, 0.6, 0.6, 1.0); }\n"
                        "vec4 dbgT(sampler2D t, vec2 uv, float b) { return vec4(0.6, 0.6, 0.6, 1.0); }\n");
        }
        return;
    }
    if (!strcmp(mode, "nofog")) {
        replaceAll(s, "    outc.rgb = mix(outc.rgb, fogColor.rgb, fz);\n", "");
        return;
    }
    std::string out;
    if (!strcmp(mode, "tex")) {
        out = s.find("in vec3 v_tex0;") != std::string::npos ? "  o_color = vec4(texture(s_tex0, projUv(v_tex0)).rgb, 1.0);\n"
                                                             : "  o_color = vec4(1.0, 0.0, 1.0, 1.0);\n";
    } else if (!strcmp(mode, "flat")) {
        out = "  o_color = vec4(0.5, 0.5, 0.5, 1.0);\n";
    } else if (!strcmp(mode, "ras")) {
        out = s.find("in vec4 v_clr0;") != std::string::npos ? "  o_color = vec4(v_clr0.rgb, 1.0);\n" : "  o_color = vec4(1.0, 0.0, 1.0, 1.0);\n";
    } else if (!strcmp(mode, "rasa")) {
        out = s.find("in vec4 v_clr0;") != std::string::npos ? "  o_color = vec4(v_clr0.aaa, 1.0);\n" : "  o_color = vec4(1.0, 0.0, 1.0, 1.0);\n";
    } else if (!strcmp(mode, "tev")) {
        // 40-px stripes, repeating: prev.a after stage 0 | c0.a (-256..255 as 0..1, -128 = 0.25) | the last stage's ras.a.
        out = "  int dbgBand = int(gl_FragCoord.x / 40.0) % 3;\n"
              "  float dbgV = dbgBand == 0 ? float(dbgA0.a) / 255.0 : dbgBand == 1 ? float(c0.a + 256) / 511.0 : float(ras.a) / 255.0;\n"
              "  o_color = vec4(dbgV, dbgV, dbgV, 1.0);\n";
        s.replace(at, strlen(fin), out);
        size_t st1 = s.find("  // stage 1\n");
        if (st1 == std::string::npos) st1 = s.find("  ivec4 outi");
        if (st1 != std::string::npos) s.insert(st1, "  ivec4 dbgA0 = prev;\n");
        return;
    } else if (!strcmp(mode, "tev2")) {
        // 40-px stripes: Galaxy terrain's stage-0 alpha recomputed step by step from its inputs | stage 0's
        // texture alpha | stage 0's alpha as the shader computed it.
        out = "  int dbgBand = int(gl_FragCoord.x / 40.0) % 3;\n"
              "  int dbgL = (dbgTex0.a << 8) + (96 - dbgTex0.a) * (ras.a + (ras.a >> 7));\n"
              "  int dbgR = (c0.a << 1) + ((dbgL << 1) >> 8);\n"
              "  dbgR = clamp(dbgR, 0, 255);\n"
              "  float dbgV = dbgBand == 0 ? float(dbgR) / 255.0 : dbgBand == 1 ? float(dbgTex0.a) / 255.0 : float(dbgA0.a) / 255.0;\n"
              "  o_color = vec4(dbgV, dbgV, dbgV, 1.0);\n";
        s.replace(at, strlen(fin), out);
        size_t st1 = s.find("  // stage 1\n");
        if (st1 == std::string::npos) st1 = s.find("  ivec4 outi");
        if (st1 != std::string::npos) s.insert(st1, "  ivec4 dbgA0 = prev;\n  ivec4 dbgTex0 = tex;\n");
        return;
    } else {
        return;
    }
    s.replace(at, strlen(fin), out);
}

void replaceAll(std::string& s, const std::string& from, const std::string& to) {
    for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) {
        s.replace(at, from.size(), to);
    }
}

void eraseLine(std::string& s, const char* start) {
    size_t at = s.find(start);
    if (at == std::string::npos) return;
    size_t end = s.find('\n', at);
    s.erase(at, end == std::string::npos ? std::string::npos : end + 1 - at);
}

// rows[x] -> fRows(x) and so on, indices included (rows[recs[..]]).
std::string replaceArrays(const std::string& s) {
    static const struct {
        const char* name;
        const char* fn;
    } kArrays[] = {{"rows", "fRows"}, {"recs", "fRecs"}, {"st", "fSt"}, {"vtxRec", "fVtxRec"}};
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    size_t i = 0;
    while (i < s.size()) {
        bool done = false;
        bool boundary = i == 0 || !(isalnum((unsigned char)s[i - 1]) || s[i - 1] == '_' || s[i - 1] == '.');
        if (boundary) {
            for (const auto& a : kArrays) {
                size_t n = strlen(a.name);
                if (s.compare(i, n, a.name) == 0 && i + n < s.size() && s[i + n] == '[') {
                    size_t j = i + n + 1;
                    int depth = 1;
                    for (; j < s.size() && depth; j++) {
                        if (s[j] == '[') depth++;
                        else if (s[j] == ']') depth--;
                    }
                    out += a.fn;
                    out += '(';
                    out += replaceArrays(s.substr(i + n + 1, j - 1 - (i + n + 1)));
                    out += ')';
                    i = j;
                    done = true;
                    break;
                }
            }
        }
        if (!done) out += s[i++];
    }
    return out;
}

// The fragment shader fills its texSize[8], indMtx[6] and konst[4] arrays in
// loops: on the Mali a locally indexed array lives in memory, every pixel
// paying for all 18 state fetches and the spills.  Fetch only the entries the
// shader reads, each by a constant index (texSize[0] = st[v_pix + 12u]).
void fetchUsedState(std::string& s) {
    // GALAXY_LODBIAS=0 (test): sample without the textures' LOD bias.  Every
    // sample carries one, fetched into a varying of its own, whether or not
    // the texture sets one (some do: see fillPix).  Programs whose bias is a
    // uniform are reported to be slow on the Mali-G31 r20 driver (Starlet's
    // renderer notes); ours is a varying.
    static const bool noBias = getenv("GALAXY_LODBIAS") && strcmp(getenv("GALAXY_LODBIAS"), "0") == 0;
    if (noBias) {
        for (int i = 0; i < 8; i++) replaceAll(s, ", texSize[" + std::to_string(i) + "].x)", ")");
    }
    struct Arr {
        const char* loop;
        const char* name;
        unsigned base, count;
        const char* wrapL;
        const char* wrapR;
    };
    static const Arr kArrs[] = {
        {"  for (int i = 0; i < 8; i++) texSize[i] = st[v_pix + 12u + uint(i)];\n", "texSize", 12, 8, "", ""},
        {"  for (int i = 0; i < 6; i++) indMtx[i] = st[v_pix + 20u + uint(i)];\n", "indMtx", 20, 6, "", ""},
        {"  for (int i = 0; i < 4; i++) konst[i] = TI4(RND(st[v_pix + 4u + uint(i)] * 255.0));\n", "konst", 4, 4, "TI4(RND(", " * 255.0))"},
    };
    for (const Arr& a : kArrs) {
        size_t at = s.find(a.loop);
        if (at == std::string::npos) continue;
        std::string rest = s.substr(at + strlen(a.loop));
        std::string repl;
        for (unsigned i = 0; i < a.count; i++) {
            char use[32];
            snprintf(use, sizeof(use), "%s[%u]", a.name, i);
            if (rest.find(use) == std::string::npos) continue;
            char line[160];
            snprintf(line, sizeof(line), "  %s = %sst[v_pix + %uu]%s;\n", use, a.wrapL, a.base + i, a.wrapR);
            repl += line;
        }
        s.replace(at, strlen(a.loop), repl);
    }
}

// GALAXY_STATICGEO: a mesh kept on the GPU has one draw record for all its
// vertices, in u_firstOrdinal with the top bit set (kMeshRecord).
void meshRecord(std::string& s) {
    const char* from = "  uint rb = vtxRec[u_firstOrdinal + uint(gl_VertexID)] * ";
    size_t at = s.find(from);
    if (at == std::string::npos) return;
    s.replace(at, strlen(from),
              "  uint rec = u_firstOrdinal & 0x7FFFFFFFu;\n"
              "  if (rec == u_firstOrdinal) rec = vtxRec[u_firstOrdinal + uint(gl_VertexID)];\n"
              "  uint rb = rec * ");
}

// Vertex shader: a record's fixed fields read four to a fetch (the records
// texture holds uvec4s; a record is a whole number of them), so the compiler
// merges the header reads; and colours pass as 16-bit varyings, the unused
// view depth not at all.
void packRecordReads(std::string& s) {
    const char* rbLine = " * 48u;\n";
    size_t at = s.find("  uint rb = ");
    if (at == std::string::npos) return;
    size_t end = s.find(rbLine, at);
    if (end == std::string::npos) return;
    end += strlen(rbLine);
    s.insert(end, "  uint rq = rb >> 2u;\n");
    const std::string key = "recs[rb + ";
    for (size_t i = s.find(key); i != std::string::npos; i = s.find(key, i)) {
        size_t n0 = i + key.size(), n1 = n0;
        while (n1 < s.size() && isdigit((unsigned char)s[n1])) n1++;
        if (n1 == n0 || s.compare(n1, 2, "u]") != 0) {
            i = n1;
            continue;
        }
        unsigned off = (unsigned)atoi(s.substr(n0, n1 - n0).c_str());
        char rpl[48];
        snprintf(rpl, sizeof(rpl), "fRecQ(rq + %uu).%c", off / 4, "xyzw"[off % 4]);
        s.replace(i, n1 + 2 - i, rpl);
        i += strlen(rpl);
    }
}

void slimVaryings(std::string& s) {
    replaceAll(s, "out vec4 v_clr0;\nout vec4 v_clr1;\n", "out mediump vec4 v_clr0;\nout mediump vec4 v_clr1;\n");
    replaceAll(s, "in vec4 v_clr0;\nin vec4 v_clr1;\n", "in mediump vec4 v_clr0;\nin mediump vec4 v_clr1;\n");
    replaceAll(s, "out float v_viewz;\n", "");
    replaceAll(s, "in float v_viewz;\n", "");
    replaceAll(s, "  v_viewz = pos.z;\n", "");
}

std::string toDataTextures(std::string s) {
    static const bool noVsOpt = getenv("GALAXY_NOVSOPT") != nullptr;
    if (staticGeoKB()) meshRecord(s);
    if (!noVsOpt) {
        packRecordReads(s);
        slimVaryings(s);
    }
    fetchUsedState(s);
    eraseLine(s, "layout(std430, binding = 0) readonly buffer RowBuf");
    eraseLine(s, "layout(std430, binding = 1) readonly buffer RecBuf");
    eraseLine(s, "layout(std430, binding = 2) readonly buffer StateBuf");
    eraseLine(s, "layout(std430, binding = 3) readonly buffer VtxRecBuf");
    s = replaceArrays(s);
    // NaN-safe lighting and colour clamps.  The Quest's Adreno returns 0 from max(0.0, NaN) and clamp(NaN, 0, 1);
    // the Mali passes the NaN on, a NaN colour then converts to 0 in the TEV and Galaxy's terrain (its lighting
    // rides in the vertex alpha, added back in the last stage) came out flat white.  Comparisons are false for
    // NaN, so these give Adreno's answer.
    replaceAll(s, "max(0.0, ", "nmax0(");
    replaceAll(s, "clamp(lit, 0.0, 1.0)", "nclamp01(lit)");
    // GALAXY_RASCLAMP=1 (test): the vertex shader's colours are free of NaN
    // already, so the fragment shader takes the GPU's own clamp.
    static const bool plainClamp = getenv("GALAXY_RASCLAMP") && strcmp(getenv("GALAXY_RASCLAMP"), "1") == 0;
    for (const char* v : {"v_clr0", "v_clr1"}) {
        if (plainClamp) break;
        replaceAll(s, std::string("clamp(") + v + ", 0.0, 1.0)", std::string("nclamp01(") + v + ")");
    }
    debugFragment(s);
    const char* after = "precision highp int;\n";
    size_t at = s.find(after);
    s.insert(at == std::string::npos ? 0 : at + strlen(after), std::string(kDataTexDecls) + kNanSafe);
    return s;
}
#define PORT_SHADER_OUT(s) toDataTextures(s)

// The fragment shader read its draw's pixel state (TEV registers, konst
// colours, alpha reference, fog, texture sizes) from the state texture at
// every pixel: a dozen texture fetches each, and the Mali-G31 has one texture
// unit per core, so they crowded out the real texture samples.  The state is
// the same for the whole draw, so the vertex shader fetches it once per corner
// and hands it over in flat varyings, as many as the varying budget allows.
int unitTevLevel();

// GALAXY_PIXUNI (0 = off, 1, 2 = the default, see pixMixed()): a batch's TEV registers, konst colours and the rest
// of the pixel state reach the fragment shader as uniforms instead of flat
// varyings, which the GPU sets up and loads for every pixel.  Draws with
// different pixel state then no longer share a batch.
bool pixUniforms() {
    static const bool on = [] {
        const char* keep = getenv("GALAXY_PIXFETCH");
        const char* v = getenv("GALAXY_PIXUNI");
        return !(v && strcmp(v, "0") == 0) && !(keep && strcmp(keep, "1") == 0);
    }();
    return on;
}

bool pixMixed() {
    static const bool on = pixUniforms() && !(getenv("GALAXY_PIXUNI") && strcmp(getenv("GALAXY_PIXUNI"), "1") == 0);
    return on;
}

// GALAXY_UNITTEV=2: less work per pixel, same values (after the state moved
// into varyings; `vSets` are the vertex shader's assignments of them).
// - The 8-bit wrap of a TEV register no stage has written yet is the same
//   for the whole draw: done in the vertex shader, when every use before the
//   first write wants it wrapped (293 of 421 programs, galaxy56).
// - A stage reading the texture the stage before read, at the same place,
//   keeps that sample.
// - Register and konst varyings in 16 bits.
void slimTev(std::string& fs, const std::vector<unsigned>& offs, std::string& vSets) {
    static const char* const kReg[4] = {"prev", "c0", "c1", "c2"};
    size_t from = fs.find("  // stage 0\n");
    if (from == std::string::npos) return;
    // Per register, colour and alpha: wrapped / raw uses before the first write.
    bool written[4][2] = {}, wrapped[4][2] = {}, raw[4][2] = {};
    std::vector<std::string> lines;
    for (size_t i = from; i < fs.size();) {
        size_t e = fs.find('\n', i);
        if (e == std::string::npos) e = fs.size() - 1;
        lines.push_back(fs.substr(i, e + 1 - i));
        i = e + 1;
    }
    auto isInput = [](const std::string& l) { return l.compare(0, 8, "  tevin_") == 0 || l.compare(0, 11, "  TI4 outi ") == 0; };
    auto forWrites = [&](const std::string& l, bool (*w)[2]) {
        for (int r = 0; r < 4; r++) {
            std::string at = std::string("  ") + kReg[r];
            if (l.compare(0, at.size() + 7, at + ".rgb = ") == 0) w[r][0] = true;
            if (l.compare(0, at.size() + 5, at + ".a = ") == 0) w[r][1] = true;
        }
    };
    // The wrapped form of a register's colour (0), alpha (1) or spread alpha (2).
    auto wrapText = [&](int r, int k) { return std::string("M255(") + kReg[r] + (k == 0 ? ".rgb)" : k == 1 ? ".a)" : ".aaa)"); };
    for (const std::string& l : lines) {
        if (isInput(l)) {
            std::string rest = l;
            for (int r = 0; r < 4; r++) {
                for (int k = 0; k < 3; k++) {
                    int c = k != 0;
                    if (rest.find(wrapText(r, k)) != std::string::npos) {
                        if (!written[r][c]) wrapped[r][c] = true;
                        replaceAll(rest, wrapText(r, k), "0");
                    }
                }
                if (!written[r][0] && rest.find(std::string(kReg[r]) + ".rgb") != std::string::npos) raw[r][0] = true;
                if (!written[r][1] && rest.find(std::string(kReg[r]) + ".a") != std::string::npos) raw[r][1] = true;
            }
        }
        forWrites(l, written);
    }
    bool now[4][2] = {};
    std::string lastTex, body;
    for (std::string& l : lines) {
        if (isInput(l)) {
            for (int r = 0; r < 4; r++) {
                for (int k = 0; k < 3; k++) {
                    int c = k != 0;
                    bool moved = std::find(offs.begin(), offs.end(), (unsigned)r) != offs.end();
                    if (moved && wrapped[r][c] && !raw[r][c] && !now[r][c]) {
                        std::string w = wrapText(r, k);
                        replaceAll(l, w, w.substr(5, w.size() - 6));
                    }
                }
            }
        }
        forWrites(l, now);
        if (l.compare(0, 8, "  tex = ") == 0) {
            if (l == lastTex) continue;
            lastTex = l;
        }
        body += l;
    }
    fs.replace(from, std::string::npos, body);
    for (int r = 0; r < 4; r++) {
        if (std::find(offs.begin(), offs.end(), (unsigned)r) == offs.end()) continue;
        for (int c = 0; c < 2; c++) {
            if (!wrapped[r][c] || raw[r][c]) continue;
            const char* sw = c ? "a" : "rgb";
            char b[160];
            snprintf(b, sizeof(b), "  v_s%d.%s -= (256.0 / 255.0) * floor(v_s%d.%s * (255.0 / 256.0) + (0.5 / 256.0));\n", r, sw, r, sw);
            vSets += b;
        }
    }
    for (unsigned off : offs) {
        if (off > 7) continue;
        char a[48], b[48];
        snprintf(a, sizeof(a), "flat in highp vec4 v_s%u;\n", off);
        snprintf(b, sizeof(b), "flat in mediump vec4 v_s%u;\n", off);
        replaceAll(fs, a, b);
    }
    replaceAll(fs, "  vec4 tevReg[4] = ", "  mediump vec4 tevReg[4] = ");
    replaceAll(fs, "  TI4 konst[4];\n", "  mediump TI4 konst[4];\n");
}

void moveStateFetchesToVertex(std::string& vs, std::string& fs, bool uniforms) {
    static const bool keep = getenv("GALAXY_PIXFETCH") && strcmp(getenv("GALAXY_PIXFETCH"), "1") == 0;
    if (keep) return;
    const char* vsDecl = "flat out uint v_pix;\n";
    const char* fsDecl = "flat in uint v_pix;\n";
    size_t vsAt = vs.find(vsDecl), fsAt = fs.find(fsDecl);
    size_t assign = vs.find("  v_pix = ");
    if (vsAt == std::string::npos || fsAt == std::string::npos || assign == std::string::npos) return;
    // Varyings already in use: one slot per declaration (conservative).
    int used = 0;
    size_t mainAt = fs.find("void main()");
    for (size_t i = fs.find("in ", 0); i != std::string::npos && i < mainAt; i = fs.find("in ", i + 3)) {
        bool lineStart = i == 0 || fs[i - 1] == '\n';
        bool flatStart = i >= 5 && fs.compare(i - 5, 5, "flat ") == 0 && (i == 5 || fs[i - 6] == '\n');
        if (lineStart || flatStart) used++;
    }
    int budget = uniforms ? 64 : 15 - used;
    // Offsets in first-use order.
    std::vector<unsigned> offs;
    const std::string key = "fSt(v_pix";
    for (size_t i = fs.find(key); i != std::string::npos; i = fs.find(key, i + 1)) {
        size_t j = i + key.size();
        unsigned off = 0;
        if (fs[j] == ')') {
            off = 0;
        } else if (fs.compare(j, 3, " + ") == 0) {
            size_t k = j + 3, k0 = k;
            while (k < fs.size() && isdigit((unsigned char)fs[k])) k++;
            if (k == k0 || fs.compare(k, 2, "u)") != 0) continue;
            off = (unsigned)atoi(fs.substr(k0, k - k0).c_str());
        } else {
            continue;
        }
        if (std::find(offs.begin(), offs.end(), off) == offs.end()) offs.push_back(off);
    }
    if (offs.size() > (size_t)(budget > 0 ? budget : 0)) offs.resize(budget > 0 ? budget : 0);
    if (offs.empty()) return;
    std::string vDecls, fDecls, vSets;
    for (unsigned off : offs) {
        char b[96];
        snprintf(b, sizeof(b), "flat out highp vec4 v_s%u;\n", off);
        vDecls += b;
        if (uniforms) {
            snprintf(b, sizeof(b), "uniform %s vec4 v_s%u;\n", off <= 7 && unitTevLevel() >= 2 ? "mediump" : "highp", off);
        } else {
            snprintf(b, sizeof(b), "flat in highp vec4 v_s%u;\n", off);
        }
        fDecls += b;
        snprintf(b, sizeof(b), "  v_s%u = fSt(v_pix + %uu);\n", off, off);
        vSets += b;
        char from[48], to[16];
        if (off == 0) {
            snprintf(from, sizeof(from), "fSt(v_pix)");
        } else {
            snprintf(from, sizeof(from), "fSt(v_pix + %uu)", off);
        }
        snprintf(to, sizeof(to), "v_s%u", off);
        replaceAll(fs, from, to);
    }
    fs.insert(fsAt + strlen(fsDecl), fDecls);
    if (unitTevLevel() >= 2) slimTev(fs, offs, vSets);
    if (uniforms) {
        // The renderer fills these per batch.  A register slimTev() wants
        // wrapped to 8 bits says so in its name: u_s0c (colour), u_s0a, u_s0ca.
        for (unsigned off : offs) {
            std::string v = "v_s" + std::to_string(off), u = "u_s" + std::to_string(off);
            if (vSets.find("  " + v + ".rgb -= ") != std::string::npos) u += "c";
            if (vSets.find("  " + v + ".a -= ") != std::string::npos) u += "a";
            for (size_t i = fs.find(v); i != std::string::npos; i = fs.find(v, i + 1)) {
                size_t e = i + v.size();
                if (e < fs.size() && isdigit((unsigned char)fs[e])) continue;
                fs.replace(i, v.size(), u);
            }
        }
        return;
    }
    size_t lineEnd = vs.find('\n', assign);
    vs.insert(lineEnd + 1, vSets);
    vs.insert(vsAt + strlen(vsDecl), vDecls);
}
#else
void moveStateFetchesToVertex(std::string&, std::string&, bool) {}
bool pixUniforms() { return false; }
bool pixMixed() { return false; }
#define PORT_SHADER_OUT(s) (s)
#endif

// Follows genFragmentShader(): a register counts until a stage writes it.
void usedPixelState(const ShaderUid& u, uint8_t used[kPixelRows]) {
    memset(used, 0, kPixelRows);
    uint8_t written[4] = {};
    auto reg = [&](uint32_t r, uint8_t comps) { used[r] |= comps & ~written[r]; };
    for (uint32_t s = 0; s < u.numTevStages && s < 16; s++) {
        uint32_t cc = u.tevColor[s], ac = u.tevAlpha[s], ksel = u.ksel[s / 2] >> ((s & 1) * 10);
        uint32_t kcsel = (ksel >> 4) & 31, kasel = (ksel >> 9) & 31;
        for (int shift = 0; shift < 16; shift += 4) {
            uint32_t in = (cc >> shift) & 15;
            if (in < 8) reg(in >> 1, (in & 1) ? 8 : 7);
            if (in == 14 && kcsel >= 12) used[4 + (kcsel & 3)] |= kcsel < 16 ? 7 : 1 << ((kcsel - 16) >> 2);
        }
        for (int shift = 4; shift < 16; shift += 3) {
            uint32_t in = (ac >> shift) & 7;
            if (in < 4) reg(in, 8);
            if (in == 6 && kasel >= 16) used[4 + (kasel & 3)] |= 1 << ((kasel - 16) >> 2);
        }
        written[(cc >> 22) & 3] |= 7;
        written[(ac >> 22) & 3] |= 8;
        uint32_t order = (u.tevOrder[s / 2] >> ((s & 1) * 12)) & 0xFFF;
        if (((order >> 6) & 1) && !(u.hud & (kUidNoBias << (order & 7)))) used[12 + (order & 7)] |= 1;
        if (u.numIndStages && u.indCmd[s]) used[12 + (order & 7)] |= 12;
    }
    uint32_t f0 = u.alphaFunc & 7, f1 = (u.alphaFunc >> 3) & 7;
    if (f0 != 7 && f0 != 0) used[8] |= 1;
    if (f1 != 7 && f1 != 0) used[8] |= 2;
    if (u.zTex) used[8] |= 4;
    if (((u.fogSel >> 1) & 7) >= 2) used[9] = used[10] = used[11] = 15;
    for (uint32_t s = 0; s < u.numIndStages && s < 4; s++) if (!(u.hud & (kUidNoBias << ((u.iref >> (s * 6)) & 7)))) used[12 + ((u.iref >> (s * 6)) & 7)] |= 1;
    if (u.numIndStages) {
        for (int r = 20; r < 26; r++) used[r] = 15;
    }
}

// The texture maps the shader samples, a bit each.
static uint32_t sampledMaps(const ShaderUid& u) {
    uint32_t maps = 0;
    for (uint32_t s = 0; s < u.numTevStages && s < 16; s++) {
        uint32_t order = (u.tevOrder[s / 2] >> ((s & 1) * 12)) & 0xFFF;
        if ((order >> 6) & 1) maps |= 1u << (order & 7);
    }
    for (uint32_t s = 0; s < u.numIndStages && s < 4; s++) maps |= 1u << ((u.iref >> (s * 6)) & 7);
    return maps;
}

// GALAXY_LODBIAS=1: every sample carries a bias, as before.
static bool biasEverywhere() {
    static const bool v = getenv("GALAXY_LODBIAS") && strcmp(getenv("GALAXY_LODBIAS"), "1") == 0;
    return v;
}

bool mapHasLodBias(const uint32_t* bp, uint32_t map) {
    uint32_t mode0 = bp[(map < 4 ? 0x80 : 0xA0) + (map & 3)], mode1 = bp[(map < 4 ? 0x84 : 0xA4) + (map & 3)];
    return ((mode0 >> 9) & 0xFF) != 0 && ((mode0 >> 5) & 3) != 0 && ((mode1 >> 8) & 0xFF) != 0;
}

bool affineKeys() {
#ifdef PORT_SP
    static const bool on = !getenv("GALAXY_AFFINE") || strcmp(getenv("GALAXY_AFFINE"), "0") != 0;  // (galaxy100: CannonFleet 20.2 -> 22.1 pictures a second)
    return on;
#else
    return false;
#endif
}

ShaderUid withoutAffine(ShaderUid uid) {
    for (uint32_t& p : uid.postMtxInfo) p &= ~kPostKeepsOne;
    return uid;
}

ShaderUid withoutLodBias(ShaderUid uid) {
    if (!biasEverywhere()) uid.hud |= sampledMaps(uid) * kUidNoBias;
    return uid;
}

ShaderUid makeShaderUid(const uint32_t* bp, const uint32_t* xf, uint32_t vtxFlags, bool hud) {
    ShaderUid u;
    memset(&u, 0, sizeof(u));
    u.vtxFlags = vtxFlags;
    u.numTexGens = xf[0x3F] & 15;
    u.numChans = xf[0x09] & 3;
    u.dualTex = xf[0x12] & 1;
    for (int i = 0; i < 2; i++) {
        u.colorCtrl[i] = i < (int)u.numChans ? (xf[0x0E + i] & 0x7FFF) : 0;
        u.alphaCtrl[i] = i < (int)u.numChans ? (xf[0x10 + i] & 0x7FFF) : 0;
    }
    for (uint32_t i = 0; i < u.numTexGens && i < 8; i++) {
        u.texMtxInfo[i] = xf[0x40 + i] & 0x3FFFF;
        u.postMtxInfo[i] = u.dualTex ? (xf[0x50 + i] & 0x100) : 0;  // the matrix comes from the draw record
    }
    uint32_t gen = bp[0x00];
    u.numTevStages = ((gen >> 10) & 15) + 1;
    u.numIndStages = (gen >> 16) & 7;
    for (uint32_t s = 0; s < u.numTevStages; s++) {
        u.tevColor[s] = bp[0xC0 + 2 * s] & 0xFFFFFF;
        u.tevAlpha[s] = bp[0xC1 + 2 * s] & 0xFFFFFF;
    }
    for (uint32_t i = 0; i < (u.numTevStages + 1) / 2; i++) {
        u.tevOrder[i] = bp[0x28 + i] & 0xFFFFFF;
    }
    for (int i = 0; i < 8; i++) {
        u.ksel[i] = bp[0xF6 + i] & 0xFFFFFF;
    }
    u.alphaFunc = (bp[0xF3] >> 16) & 0xFF;
    u.fogSel = (bp[0xF1] >> 20) & 0xF;
    if (u.numIndStages) {
        for (uint32_t s = 0; s < u.numTevStages; s++) {
            u.indCmd[s] = bp[0x10 + s] & 0x1FFFFF;
        }
        u.iref = bp[0x27] & 0xFFFFFF;
        u.indScale[0] = bp[0x25] & 0xFF;
        u.indScale[1] = bp[0x26] & 0xFF;
    }
    uint32_t pixFmt = bp[0x43] & 7;
    u.efbHasAlpha = pixFmt == 1;  // RGBA6_Z24
    u.hud = hud;
    u.zTex = ((bp[0xF5] >> 2) & 3) ? (bp[0xF5] & 0xF) : 0;
    if (!biasEverywhere()) {
        uint32_t maps = sampledMaps(u);
        for (uint32_t m = 0; m < 8; m++) {
            if (((maps >> m) & 1) && !mapHasLodBias(bp, m)) u.hud |= kUidNoBias << m;
        }
    }
    return u;
}

bool meshUniforms() {
#ifdef PORT_SP
#ifdef PORT_SP
    // On by default since galaxy90 (galaxy76: Observatory 23.4 -> 27.6 pictures a second), 0 = off.
    static const bool on = !(getenv("GALAXY_MESHUNI") && strcmp(getenv("GALAXY_MESHUNI"), "0") == 0);
#else
    static const bool on = getenv("GALAXY_MESHUNI") && strcmp(getenv("GALAXY_MESHUNI"), "1") == 0;
#endif
    return on;
#else
    return false;
#endif
}

std::vector<MeshSlot> meshSlots(const ShaderUid& u) {
    std::vector<MeshSlot> v;
    for (int k = 0; k < 5; k++) v.push_back({MeshSlot::Proj, (uint8_t)k});
    for (int k = 0; k < 3; k++) v.push_back({MeshSlot::Pos, (uint8_t)k});
    if (u.vtxFlags & (VF_NRM | VF_NBT)) {
        for (int k = 0; k < 3; k++) v.push_back({MeshSlot::Nrm, (uint8_t)k});
    }
    for (int k = 40; k < 44; k++) v.push_back({MeshSlot::Light, (uint8_t)k});
    uint32_t lights = 0;
    for (uint32_t c = 0; c < u.numChans && c < 2; c++) {
        for (uint32_t ctrl : {u.colorCtrl[c], u.alphaCtrl[c]}) {
            if ((ctrl >> 1) & 1) lights |= ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4);
        }
    }
    for (uint32_t i = 0; i < u.numTexGens && i < 8; i++) {
        if (((u.texMtxInfo[i] >> 4) & 7) == 1) lights |= 1u << ((u.texMtxInfo[i] >> 15) & 7);
    }
    for (int l = 0; l < 8; l++) {
        if (!((lights >> l) & 1)) continue;
        for (int k = 0; k < 5; k++) v.push_back({MeshSlot::Light, (uint8_t)(l * 5 + k)});
    }
    for (uint32_t i = 0; i < u.numTexGens && i < 8; i++) {
        uint32_t type = (u.texMtxInfo[i] >> 4) & 7;
        if (type >= 1 && type <= 3) continue;
        for (uint32_t k = 0; k < 3; k++) v.push_back({MeshSlot::Tex, (uint8_t)(i * 3 + k)});
        for (uint32_t k = 0; k < 3 && u.dualTex; k++) v.push_back({MeshSlot::Post, (uint8_t)(i * 3 + k)});
    }
    return v;
}

// ---------------------------------------------------------------------------
// Vertex shader
// ---------------------------------------------------------------------------
std::string genVertexShader(const ShaderUid& u) {
    Out o;
    const bool mesh = (u.hud & kUidMesh) != 0;
    const std::vector<MeshSlot> slots = mesh ? meshSlots(u) : std::vector<MeshSlot>();
    auto slot = [&](MeshSlot::Kind kind, uint32_t index) {
        for (size_t i = 0; i < slots.size(); i++) {
            if (slots[i].kind == kind && slots[i].index == index) return (unsigned)i;
        }
        port_log("gl: mesh shader without a slot for %d/%u", (int)kind, index);
        return 0u;
    };
    o.w("#version 320 es\nprecision highp float;\nprecision highp int;\n");
    o.s += kUniformBlocks;
    uint32_t f = u.vtxFlags;
    o.w("layout(location = 0) in vec3 a_pos;\n");
    if (f & VF_POSMTX) o.w("layout(location = 1) in uint a_posmtx;\n");
    if (f & VF_NRM) o.w("layout(location = 2) in vec3 a_nrm;\n");
    if (f & VF_NBT) o.w("layout(location = 3) in vec3 a_bin;\nlayout(location = 4) in vec3 a_tan;\n");
    if (f & VF_CLR0) o.w("layout(location = 5) in vec4 a_clr0;\n");
    if (f & VF_CLR1) o.w("layout(location = 6) in vec4 a_clr1;\n");
    for (int i = 0; i < 8; i++) {
        if (f & (VF_TEX0 << i)) o.w("layout(location = %d) in vec2 a_tex%d;\n", 7 + i, i);
    }
    if (f & VF_TEXMTX) o.w("layout(location = 15) in uvec2 a_texmtx;\n");
    // Draw record of this vertex: indices are relative to the batch's first
    // vertex, so gl_VertexID + the batch's first ordinal indexes vtxRec[].
    o.w("layout(std430, binding = 3) readonly buffer VtxRecBuf { uint vtxRec[]; };\n");
    o.w("uniform uint u_firstOrdinal;\n");
    if (mesh) o.w("uniform highp vec4 u_m[%u];\n", (unsigned)slots.size());
    o.w("flat out uint v_pix;\n");
    o.w("out vec4 v_clr0;\nout vec4 v_clr1;\n");
    for (uint32_t i = 0; i < u.numTexGens; i++) o.w("out vec3 v_tex%u;\n", i);
    o.w("out float v_viewz;\nout float v_gxz;\n");
    if (u.cutaway) o.w("out vec3 v_eye;\n");

    // Matrix rows: slot bases come from the draw record (3 rows per slot).
    o.w("uint slotRow(uint rb, uint firstSlot, int idx) { return recs[rb + firstSlot + uint(idx / 3)] + uint(idx %% 3); }\n");
    o.w("vec3 mulRows(uint r, vec4 v) { return vec3(dot(rows[r], v), dot(rows[r + 1u], v), dot(rows[r + 2u], v)); }\n");
    if (!mesh) o.w("#define L(i) st[lbase + uint(i)]\n");
    o.w("void main() {\n");
    if (mesh) {
        o.w("  const uint rb = 0u;\n");  // (only named in branches that are never taken)
        o.w("  v_pix = u_firstOrdinal;\n");
        o.w("  vec4 proj[4] = vec4[4](u_m[0], u_m[1], u_m[2], u_m[3]);\n  vec4 depthParams = u_m[4];\n");
        o.w("  vec4 matColor[2] = vec4[2](L(40), L(41));\n  vec4 ambColor[2] = vec4[2](L(42), L(43));\n");
        unsigned p = slot(MeshSlot::Pos, 0);
        o.w("  vec4 p4 = vec4(a_pos, 1.0);\n");
        o.w("  vec3 pos = vec3(dot(u_m[%u], p4), dot(u_m[%u], p4), dot(u_m[%u], p4));\n", p, p + 1, p + 2);
    } else {
    o.w("  uint rb = vtxRec[u_firstOrdinal + uint(gl_VertexID)] * %uu;\n", (unsigned)kRecWords);  // (meshRecord() edits it)
    o.w("  uint lbase = recs[rb + %uu];\n  uint pjbase = recs[rb + %uu];\n", (unsigned)kRecLights, (unsigned)kRecProj);
    o.w("  v_pix = recs[rb + %uu];\n", (unsigned)kRecPixel);
    o.w("  uint mA = recs[rb + %uu];\n  uint mB = recs[rb + %uu];\n", (unsigned)kRecMtxIdxA, (unsigned)kRecMtxIdxB);
    o.w("  vec4 proj[4] = vec4[4](st[pjbase], st[pjbase + 1u], st[pjbase + 2u], st[pjbase + 3u]);\n");
    o.w("  vec4 depthParams = st[pjbase + 4u];\n");
    o.w("  vec4 matColor[2] = vec4[2](L(40), L(41));\n  vec4 ambColor[2] = vec4[2](L(42), L(43));\n");
    if (f & VF_POSMTX) {
        o.w("  int pidx = int(a_posmtx);\n");
    } else {
        o.w("  int pidx = int(mA & 63u);\n");
    }
    o.w("  vec4 p4 = vec4(a_pos, 1.0);\n");
    o.w("  vec3 pos = mulRows(slotRow(rb, %uu, pidx), p4);\n", (unsigned)kRecPosSlots);
    o.w("  int nidx = pidx & 31;\n");
    o.w("  uint nr = slotRow(rb, %uu, nidx);\n", (unsigned)kRecNrmSlots);
    }
    std::string nr[3] = {"rows[nr].xyz", "rows[nr + 1u].xyz", "rows[nr + 2u].xyz"};
    if (mesh && (f & (VF_NRM | VF_NBT))) {
        for (int k = 0; k < 3; k++) nr[k] = "u_m[" + std::to_string(slot(MeshSlot::Nrm, k)) + "].xyz";
    }
    o.w("  vec3 nrm = vec3(0.0, 0.0, 1.0);\n  vec3 bin = vec3(0.0);\n  vec3 tan = vec3(0.0);\n");
    if (f & VF_NRM) {
        o.w("  nrm = vec3(dot(%s, a_nrm), dot(%s, a_nrm), dot(%s, a_nrm));\n", nr[0].c_str(), nr[1].c_str(), nr[2].c_str());
        o.w("  if (dot(nrm, nrm) > 0.0) nrm = normalize(nrm);\n");
    }
    if (f & VF_NBT) {
        o.w("  bin = vec3(dot(%s, a_bin), dot(%s, a_bin), dot(%s, a_bin));\n", nr[0].c_str(), nr[1].c_str(), nr[2].c_str());
        o.w("  tan = vec3(dot(%s, a_tan), dot(%s, a_tan), dot(%s, a_tan));\n", nr[0].c_str(), nr[1].c_str(), nr[2].c_str());
    }

    // Projection (GX clip space: z/w in [-1, 0]) with GX depth mapping, or
    // the VR camera for 3D draws.
    o.w("  vec4 v4 = vec4(pos, 1.0);\n");
    // GX clip position and window depth (also drives fog in VR, where the
    // rasterized depth comes from the eye projection instead).
    o.w("  vec4 c = vec4(dot(proj[0], v4), dot(proj[1], v4), dot(proj[2], v4), dot(proj[3], v4));\n");
    o.w("  float depth = (c.z * depthParams.x + c.w * depthParams.y) * (1.0 / 16777215.0);\n");
    o.w("  v_gxz = c.w != 0.0 ? depth / c.w : depth;\n");
#ifdef PORT_SP
    // No VR on the handheld: constant false, so the compiler drops every VR
    // branch and the per-vertex flag fetch.
    o.w("  const bool vrDraw = false;\n  const bool stereoDraw = false;\n");
#else
    o.w("  bool vrDraw = (recs[rb + %uu] & 1u) != 0u && vrFlags.x == 1;\n", (unsigned)kRecFlags);
    o.w("  bool stereoDraw = (recs[rb + %uu] & 1u) != 0u && vrFlags.x == 2;\n", (unsigned)kRecFlags);
#endif
    if (((u.fogSel >> 1) & 7) >= 2) {
        // Fog goes by the game camera's depth, and the diorama also shows
        // what lies beside and behind that camera, which the console never
        // draws: there the depth passes through infinity at the camera's
        // plane and reads as the far plane behind it, so the ground round
        // the viewer came out in the full fog colour (a black band when
        // looking to the side, up or down).  Outside the 45 degree cone the
        // game camera sees, the fog goes by the distance from that camera.
        o.w("  if (vrDraw) {\n");
        o.w("    vec4 f4 = vec4(pos.xy, -max(abs(pos.z), 0.7071 * length(pos)), 1.0);\n");
        o.w("    float fz = dot(proj[2], f4), fw = dot(proj[3], f4);\n");
        o.w("    float fd = (fz * depthParams.x + fw * depthParams.y) * (1.0 / 16777215.0);\n");
        o.w("    v_gxz = fw != 0.0 ? fd / fw : fd;\n");
        o.w("  }\n");
    }
    o.w("  vec4 clipPos;\n");
    o.w("  if (vrDraw && (recs[rb + %uu] & 2u) != 0u) {\n", (unsigned)kRecFlags);
    // A sky is modelled around the game camera, which is metres away from
    // the eye in the diorama: draw it around the eye, at the far plane.
    o.w("    vec4 e = vec4(dot(vrView[0].xyz, pos), dot(vrView[1].xyz, pos), dot(vrView[2].xyz, pos), 0.0);\n");
    o.w("    clipPos = vec4(dot(vrProj[0], e), dot(vrProj[1], e), 0.0, dot(vrProj[3], e));\n");
    o.w("    clipPos.z = clipPos.w * 0.99999;\n");
    if (u.cutaway) o.w("    v_eye = vec3(0.0, 0.0, 1.0e6);  // never cut\n");
    o.w("  } else if (vrDraw) {\n");
    o.w("    vec4 e = vec4(dot(vrView[0], v4), dot(vrView[1], v4), dot(vrView[2], v4), 1.0);\n");
    o.w("    clipPos = vec4(dot(vrProj[0], e), dot(vrProj[1], e), dot(vrProj[2], e), dot(vrProj[3], e));\n");
    if (u.cutaway) o.w("    v_eye = e.xyz;\n");
    o.w("  } else {\n");
    // One picture of the flat screen's stereo pair: the game's own camera a
    // little to the side, its frustum sheared so what is vrStereo.y away
    // lands where it does without (the screen's own depth).  Nearer things
    // shift the other way, at most vrStereo.z times as far as the farthest
    // ones; a sky belongs with the farthest.
    o.w("    if (stereoDraw) c.x += vrStereo.x * min(((recs[rb + %uu] & 2u) != 0u ? 0.0 : vrStereo.y) - c.w, vrStereo.z * c.w);\n",
        (unsigned)kRecFlags);
    if ((u.hud & 1) && !kNoVr) {
        // The HUD of a stereo pair: shifted as a whole (it floats before
        // the screen, in front of the scene it is drawn over) and widened by
        // as much, so what covers the whole picture (a fade) still does.
        // The pointer's cursor on the scene goes where what it points at is
        // drawn instead (on menus it stays with the HUD).
        o.w("    if (vrFlags.x == 2) {\n");
        o.w("      if ((recs[rb + %uu] & 4u) != 0u && vrStereo2.y == 0.0) c.x += vrStereo2.x * c.w;\n", (unsigned)kRecFlags);
        o.w("      else c.x = c.x * (1.0 + abs(vrStereo.w)) + vrStereo.w * c.w;\n");
        o.w("    }\n");
    }
    o.w("    clipPos = vec4(c.x, c.y, depth * 2.0 * 1.0 - c.w, c.w);\n");
    if (u.cutaway) o.w("    v_eye = vec3(0.0, 0.0, 1.0e6);  // never cut\n");
    o.w("  }\n");
    o.w("  gl_Position = clipPos;\n");
    o.w("  v_viewz = pos.z;\n");

    // Color channels.
    o.w("  vec4 vclr0 = %s;\n", (f & VF_CLR0) ? "a_clr0" : "vec4(1.0)");
    o.w("  vec4 vclr1 = %s;\n", (f & VF_CLR1) ? "a_clr1" : "vec4(1.0)");
    for (int c = 0; c < 2; c++) {
        if ((uint32_t)c >= u.numChans) {
            o.w("  v_clr%d = vclr%d;\n", c, c);
            continue;
        }
        for (int alpha = 0; alpha < 2; alpha++) {
            uint32_t ctrl = alpha ? u.alphaCtrl[c] : u.colorCtrl[c];
            const char* sw = alpha ? "a" : "rgb";
            char mat[64], amb[64];
            snprintf(mat, sizeof(mat), (ctrl & 1) ? "vclr%d.%s" : "matColor[%d].%s", c, sw);
            snprintf(amb, sizeof(amb), ((ctrl >> 6) & 1) ? "vclr%d.%s" : "ambColor[%d].%s", c, sw);
            // GALAXY_DBGVS=nolight|both (bisect): lighting off, the material colour as is.
            static const char* dbgVs = getenv("GALAXY_DBGVS");
            bool noLight = dbgVs && (!strcmp(dbgVs, "nolight") || !strcmp(dbgVs, "both"));
            bool enable = ((ctrl >> 1) & 1) && !noLight;
            uint32_t mask = ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4);
            if (!enable) {
                o.w("  v_clr%d.%s = %s;\n", c, sw, mat);
                continue;
            }
            uint32_t diffuse = (ctrl >> 7) & 3;
            bool atten = (ctrl >> 9) & 1;
            bool spot = (ctrl >> 10) & 1;
            o.w("  {\n    %s lit = %s;\n", alpha ? "float" : "vec3", amb);
            for (int l = 0; l < 8; l++) {
                if (!(mask & (1u << l))) {
                    continue;
                }
                o.w("    {\n");
                o.w("      vec4 lcol = L(%d); vec3 lcos = L(%d).xyz; vec3 ldist = L(%d).xyz;\n", l * 5, l * 5 + 1, l * 5 + 2);
                o.w("      vec3 lpos = L(%d).xyz; vec3 ldirv = L(%d).xyz;\n", l * 5 + 3, l * 5 + 4);
                // A light at the view space origin sits on the camera (the
                // characters' rim light, LightFunction::loadActorLightInfo):
                // in VR it belongs on the eye, or rims land mid-face.
                o.w("      if (vrDraw && lpos == vec3(0.0)) lpos = vrEyePos.xyz;\n");
                if (!atten) {
                    o.w("      vec3 ldir = normalize(lpos - pos); float att = 1.0;\n");
                } else if (spot) {
                    o.w("      vec3 ldir = lpos - pos; float d2 = dot(ldir, ldir); float d = sqrt(d2); ldir = ldir / d;\n");
                    o.w("      float a = max(0.0, dot(ldir, ldirv));\n");
                    o.w("      float att = max(0.0, dot(lcos, vec3(1.0, a, a * a))) / dot(ldist, vec3(1.0, d, d2));\n");
                } else {
                    o.w("      vec3 ldir = normalize(lpos);\n");
                    o.w("      float a = (dot(nrm, ldir) >= 0.0) ? max(0.0, dot(nrm, ldirv)) : 0.0;\n");
                    o.w("      float att = max(0.0, dot(lcos, vec3(1.0, a, a * a))) / dot(ldist, vec3(1.0, a, a * a));\n");
                }
                const char* dif = diffuse == 0 ? "1.0" : diffuse == 1 ? "dot(ldir, nrm)" : "max(0.0, dot(ldir, nrm))";
                o.w("      lit += att * %s * lcol.%s;\n", dif, sw);
                o.w("    }\n");
            }
            o.w("    v_clr%d.%s = %s * clamp(lit, 0.0, 1.0);\n  }\n", c, sw, mat);
        }
    }

    // Texture coordinate generation.
    for (uint32_t i = 0; i < u.numTexGens; i++) {
        uint32_t info = u.texMtxInfo[i];
        bool stq = (info >> 1) & 1;
        bool abc1 = (info >> 2) & 1;
        uint32_t type = (info >> 4) & 7;
        uint32_t src = (info >> 7) & 31;
        o.w("  {\n");
        if (type == 2 || type == 3) {  // color texgen
            o.w("    v_tex%u = vec3(v_clr%u.rg, 1.0);\n  }\n", i, type - 2);
            continue;
        }
        if (type == 1) {  // emboss
            uint32_t esrc = (info >> 12) & 7, elight = (info >> 15) & 7;
            o.w("    vec3 ldir = normalize(L(%u).xyz - pos);\n", elight * 5 + 3);
            if (esrc < i) {
                o.w("    v_tex%u = v_tex%u + vec3(dot(ldir, tan), dot(ldir, bin), 0.0);\n  }\n", i, esrc);
            } else {
                o.w("    v_tex%u = vec3(0.0, 0.0, 1.0);\n  }\n", i);
            }
            continue;
        }
        const char* srcExpr;
        char buf[96];
        switch (src) {
        case 0:
            srcExpr = "vec4(a_pos, 1.0)";
            break;
        case 1:
            srcExpr = (f & VF_NRM) ? "vec4(a_nrm, 1.0)" : "vec4(0.0, 0.0, 1.0, 1.0)";
            break;
        case 3:
            srcExpr = (f & VF_NBT) ? "vec4(a_tan, 1.0)" : "vec4(0.0, 0.0, 1.0, 1.0)";
            break;
        case 4:
            srcExpr = (f & VF_NBT) ? "vec4(a_bin, 1.0)" : "vec4(0.0, 0.0, 1.0, 1.0)";
            break;
        default:
            if (src >= 5 && src <= 12 && (f & (VF_TEX0 << (src - 5)))) {
                snprintf(buf, sizeof(buf), "vec4(a_tex%u, 1.0, 1.0)", src - 5);
                srcExpr = buf;
            } else {
                srcExpr = "vec4(0.0, 0.0, 1.0, 1.0)";
            }
            break;
        }
        o.w("    vec4 src = %s;\n", srcExpr);
        if (!abc1) {
            o.w("    src.z = 1.0;\n");
        }
        if (mesh) {
            unsigned m = slot(MeshSlot::Tex, i * 3);
            if (stq) {
                o.w("    vec3 t = vec3(dot(u_m[%u], src), dot(u_m[%u], src), dot(u_m[%u], src));\n", m, m + 1, m + 2);
            } else {
                o.w("    vec3 t = vec3(dot(u_m[%u], src), dot(u_m[%u], src), 1.0);\n", m, m + 1);
            }
        } else {
        // Matrix index: per-vertex or default.
        if (f & VF_TEXMTX) {
            o.w("    int midx = int((a_texmtx[%u] >> %uu) & 255u);\n", i / 4, (i % 4) * 8);
        } else {
            if (i < 4) {
                o.w("    int midx = int((mA >> %uu) & 63u);\n", 6 * (i + 1));
            } else {
                o.w("    int midx = int((mB >> %uu) & 63u);\n", 6 * (i - 4));
            }
        }
        o.w("    uint tr = slotRow(rb, %uu, midx);\n", (unsigned)kRecPosSlots);
        if (stq) {
            o.w("    vec3 t = mulRows(tr, src);\n");
        } else {
            o.w("    vec3 t = vec3(dot(rows[tr], src), dot(rows[tr + 1u], src), 1.0);\n");
        }
        }
        if (u.dualTex) {
            uint32_t post = u.postMtxInfo[i];
            if ((post >> 8) & 1) {
                o.w("    t = normalize(t);\n");
            }
            o.w("    vec4 t4 = vec4(t, 1.0);\n");
            if (mesh) {
                unsigned m = slot(MeshSlot::Post, i * 3);
                o.w("    t = vec3(dot(u_m[%u], t4), dot(u_m[%u], t4), dot(u_m[%u], t4));\n", m, m + 1, m + 2);
            } else {
                o.w("    t = mulRows(recs[rb + %uu], t4);\n", (unsigned)kRecPost + i);
            }
        }
        if ((u.screenTexGens >> i) & 1) {
            // A capture of the screen sampled where the vertex lands on it.
            // In VR (and in a stereo pair) the capture holds this eye's view:
            // use the eye's screen position (texture rows run top-down).
            o.w("    if (vrDraw || stereoDraw) t = vec3((clipPos.x + clipPos.w) * 0.5, (clipPos.w - clipPos.y) * 0.5, clipPos.w);\n");
        }
        // GALAXY_DBGVS=notex|both (bisect): every texture coordinate a constant (no texgen work).
        static const char* dbgVsT = getenv("GALAXY_DBGVS");
        if (dbgVsT && (!strcmp(dbgVsT, "notex") || !strcmp(dbgVsT, "both"))) {
            o.w("    v_tex%u = vec3(0.5, 0.5, 1.0);\n  }\n", i);
        } else {
            o.w("    v_tex%u = t;\n  }\n", i);
        }
    }
    o.w("}\n");
    if (mesh) {
        // L(n), a light state entry: its place in u_m[].
        for (size_t at = o.s.find("L("); at != std::string::npos; at = o.s.find("L(", at + 1)) {
            size_t e = at + 2;
            while (e < o.s.size() && isdigit((unsigned char)o.s[e])) e++;
            if (e == at + 2 || o.s[e] != ')' || (at && (isalnum((unsigned char)o.s[at - 1]) || o.s[at - 1] == '_'))) continue;
            o.s.replace(at, e + 1 - at, "u_m[" + std::to_string(slot(MeshSlot::Light, (uint32_t)atoi(o.s.c_str() + at + 2))) + "]");
        }
    }
    return PORT_SHADER_OUT(o.s);
}

// ---------------------------------------------------------------------------
// Fragment shader (TEV)
// ---------------------------------------------------------------------------
namespace {

// The TEV works on integers, like Dolphin's shaders: registers hold 11-bit
// signed values, texture / rasterized / konst inputs 8-bit ones.
const char* kColorIn[16] = {"prev.rgb", "prev.aaa", "c0.rgb", "c0.aaa", "c1.rgb", "c1.aaa", "c2.rgb", "c2.aaa",
                            "tex.rgb",  "tex.aaa",  "ras.rgb", "ras.aaa", "TI3(255)", "TI3(128)", "kc", "TI3(0)"};
const char* kAlphaIn[8] = {"prev.a", "c0.a", "c1.a", "c2.a", "tex.a", "ras.a", "ka", "K(0)"};
const char* kDest[4] = {"prev", "c0", "c1", "c2"};
const int kFrac[8] = {255, 223, 191, 159, 128, 96, 64, 32};  // konst 8/8 .. 1/8
const char kComp[4] = {'r', 'g', 'b', 'a'};

std::string konstColor(uint32_t sel) {
    char buf[64];
    if (sel < 8) {
        snprintf(buf, sizeof(buf), "TI3(%d)", kFrac[sel]);
    } else if (sel >= 12 && sel < 16) {
        snprintf(buf, sizeof(buf), "konst[%u].rgb", sel - 12);
    } else if (sel >= 16) {
        snprintf(buf, sizeof(buf), "konst[%u].%c%c%c", (sel - 16) & 3, kComp[(sel - 16) >> 2], kComp[(sel - 16) >> 2], kComp[(sel - 16) >> 2]);
    } else {
        snprintf(buf, sizeof(buf), "TI3(0)");
    }
    return buf;
}

std::string konstAlpha(uint32_t sel) {
    char buf[64];
    if (sel < 8) {
        snprintf(buf, sizeof(buf), "K(%d)", kFrac[sel]);
    } else if (sel >= 16) {
        snprintf(buf, sizeof(buf), "konst[%u].%c", (sel - 16) & 3, kComp[(sel - 16) >> 2]);
    } else {
        snprintf(buf, sizeof(buf), "K(0)");
    }
    return buf;
}

// A regular TEV operation, (d + bias +- lerp(a, b, c)) * scale, with the
// hardware's rounding: c runs 0..256, a scale above 1 is applied inside the
// lerp, and a rounding bias precedes the division by 256 (as in Dolphin).
bool fastTev();
std::string tevRegular(const char* comp, uint32_t bias, uint32_t sub, uint32_t scale, bool alpha) {
    if (fastTev()) {
        // Cheap mode: plain 16-bit float maths, (d + bias +- mix(a, b, c)) * scale, without the
        // hardware's integer rounding (off by at most a step or two of 255).
        static const char* biasF[3] = {"", " + 128.0", " - 128.0"};
        static const char* scaleF[4] = {"", " * 2.0", " * 4.0", " * 0.5"};
        char fb[512];
        snprintf(fb, sizeof(fb), "(((tevin_d.%s%s) %c (tevin_a.%s + (tevin_b.%s - tevin_a.%s) * (tevin_c.%s * (1.0 / 255.0))))%s)", comp, biasF[bias],
                 sub ? '-' : '+', comp, comp, comp, comp, scaleF[scale]);
        return fb;
    }
    static const char* biasStr[3] = {"", " + K(128)", " - K(128)"};
    static const char* scaleLeft[4] = {"", "SHL(", "SHL(", ""};
    static const char* scaleLeftN[4] = {"", ", 1)", ", 2)", ""};
    static const char* scaleRight[4] = {"", "", "", "SHR("};
    static const char* scaleRightN[4] = {"", "", "", ", 1)"};
    const char* lerpBias = ((scale == 3) == alpha) ? (sub ? " + K(127)" : " + K(128)") : "";
    char buf[512];
    snprintf(buf, sizeof(buf),
             "%s(%s(tevin_d.%s%s)%s %c SHR(%s(SHL(tevin_a.%s, 8) + (tevin_b.%s - tevin_a.%s) * (tevin_c.%s + SHR(tevin_c.%s, 7)))%s%s, 8))%s",
             scaleRight[scale], scaleLeft[scale], comp, biasStr[bias], scaleLeftN[scale], sub ? '-' : '+', scaleLeft[scale], comp, comp, comp, comp,
             comp, scaleLeftN[scale], lerpBias, scaleRightN[scale]);
    return buf;
}

// The TEV's integer maths, written once for two back ends: ints (as on the
// hardware and in Dolphin), or exact integer-valued floats (every value stays
// far below 2^24).  The Mali-G31 miscomputes some of the int expressions (Galaxy's
// terrain: a stage-0 alpha of 254 where the formula gives 0, so the ground
// washed out white) and runs float maths faster, so the SP build uses floats.
// GALAXY_FASTTEV=1 (cheap mode, float back end only): mediump TEV maths without exact rounding.
bool fastTev() {
    // On by default since galaxy26 (galaxy24: +22%, no visible difference); GALAXY_FASTTEV=0 for exact rounding.
    static const bool on = !(getenv("GALAXY_FASTTEV") && strcmp(getenv("GALAXY_FASTTEV"), "0") == 0);
    return on;
}

bool floatTev() {
#ifdef PORT_SP
    static const bool on = !getenv("GALAXY_FLOATTEV") || strcmp(getenv("GALAXY_FLOATTEV"), "0") != 0;
#else
    static const bool on = getenv("GALAXY_FLOATTEV") && strcmp(getenv("GALAXY_FLOATTEV"), "1") == 0;
#endif
    return on;
}

template <class Out>
void writeTevTypes(Out& o) {
    if (floatTev() && fastTev()) {
        o.w("#define TI4 vec4\n#define TI3 vec3\n#define TI1 float\n#define TC3 vec3\n#define K(n) float(n)\n#define RND(x) (x)\n");
        o.w("#define SHL(x, n) ((x) * float(1 << (n)))\n#define SHR(x, n) floor((x) * (1.0 / float(1 << (n))))\n");
        o.w("#define M255(x) ((x) - 256.0 * floor((x) * (1.0 / 256.0)))\n");
        o.w("highp float idot(highp vec3 a, highp vec3 b) { return dot(a, b); }\n");
    } else if (floatTev()) {
        o.w("#define TI4 vec4\n#define TI3 vec3\n#define TI1 float\n#define TC3 vec3\n#define K(n) float(n)\n#define RND(x) round(x)\n");
        o.w("#define SHL(x, n) ((x) * float(1 << (n)))\n#define SHR(x, n) floor((x) * (1.0 / float(1 << (n))))\n");
        o.w("#define M255(x) ((x) - 256.0 * floor((x) * (1.0 / 256.0)))\n");
        o.w("float idot(vec3 a, vec3 b) { return dot(a, b); }\n");
    } else {
        o.w("#define TI4 ivec4\n#define TI3 ivec3\n#define TI1 int\n#define TC3 ivec3\n#define K(n) (n)\n#define RND(x) round(x)\n");
        o.w("#define SHL(x, n) ((x) << (n))\n#define SHR(x, n) ((x) >> (n))\n#define M255(x) ((x) & 255)\n");
        o.w("int idot(ivec3 a, ivec3 b) { ivec3 t = a * b; return t.x + t.y + t.z; }\n");
    }
}

std::string swapString(const ShaderUid& u, uint32_t table) {
    uint32_t lo = u.ksel[table * 2], hi = u.ksel[table * 2 + 1];
    std::string s = ".";
    s += kComp[lo & 3];
    s += kComp[(lo >> 2) & 3];
    s += kComp[hi & 3];
    s += kComp[(hi >> 2) & 3];
    return s;
}

const char* alphaTest(uint32_t func, const char* ref) {
    static char buf[4][96];
    static int slot;
    char* b = buf[slot++ & 3];
    switch (func) {
    case 0:
        return "false";
    case 1:
        snprintf(b, 96, "(a < %s)", ref);
        return b;
    case 2:
        snprintf(b, 96, "(a == %s)", ref);
        return b;
    case 3:
        snprintf(b, 96, "(a <= %s)", ref);
        return b;
    case 4:
        snprintf(b, 96, "(a > %s)", ref);
        return b;
    case 5:
        snprintf(b, 96, "(a != %s)", ref);
        return b;
    case 6:
        snprintf(b, 96, "(a >= %s)", ref);
        return b;
    default:
        return "true";
    }
}

#ifdef PORT_SP
// GALAXY_UNITTEV (0 = off, 1 = on, 2 = also slimTev, the default; Good Egg
// uncapped: 22.2 -> 23.8 pictures a second in galaxy56, 24.0 -> 24.5 for
// level 2 in galaxy58, same look; with the cheap 16-bit maths): TEV values as 0..1 instead
// of 0..255.  Saves the multiply on every texture sample, the 1/255 in every
// stage and the final divide, and a clamp to 0..1 is a free output modifier
// on the Mali where a clamp to 0..255 is two instructions.  Works on the
// finished text: every value keeps its meaning, scaled by 1/255.
bool unitTev() {
    static const bool on = floatTev() && fastTev() && !(getenv("GALAXY_UNITTEV") && strcmp(getenv("GALAXY_UNITTEV"), "0") == 0);
    return on;
}

void toUnitTev(std::string& s) {
    replaceAll(s, " * 255.0))", "))");            // inputs: registers, konst, texture, raster
    replaceAll(s, " * (1.0 / 255.0))", ")");      // a stage's lerp factor
    replaceAll(s, " + 128.0) ", " + 0.5019608) ");  // a stage's bias
    replaceAll(s, " - 128.0) ", " - 0.5019608) ");
    for (int v : {255, 223, 191, 159, 128, 96, 64, 32, 1023, -1024}) {  // constants and clamps
        for (const char* t : {"TI3", "K"}) {
            char from[32], to[32];
            snprintf(from, sizeof(from), "%s(%d)", t, v);
            snprintf(to, sizeof(to), "%s(%.7f)", t, v / 255.0);
            replaceAll(s, from, to);
        }
    }
    // The low 8 bits: half a step of margin, as whole values are no longer
    // exact (256/255 must wrap to 0, 255/255 must not).
    replaceAll(s, "#define M255(x) ((x) - 256.0 * floor((x) * (1.0 / 256.0)))\n",
               "#define M255(x) ((x) - (256.0 / 255.0) * floor((x) * (255.0 / 256.0) + (0.5 / 256.0)))\n");
    replaceAll(s, "vec4 outc = vec4(outi) / 255.0;", "vec4 outc = vec4(outi);");
    // The alpha test's references and the depth texture are whole numbers.
    replaceAll(s, "float a = float(outi.a);", "float a = floor(float(outi.a) * 255.0 + 0.5);");
    replaceAll(s, "ivec4 zt = ivec4(ztex);", "ivec4 zt = ivec4(ztex * 255.0 + 0.5);");
}
#endif

}  // namespace

#ifdef PORT_SP
int unitTevLevel() {
    if (!unitTev()) return 0;
    return getenv("GALAXY_UNITTEV") ? atoi(getenv("GALAXY_UNITTEV")) : 2;
}
#endif

static std::string biasArg(const ShaderUid& u, uint32_t map) {
    return (u.hud & (kUidNoBias << map)) ? "" : ", texSize[" + std::to_string(map) + "].x";
}

std::string genFragmentShader(const ShaderUid& u) {
    Out o;
    o.w("#version 320 es\nprecision highp float;\nprecision highp int;\n");
    o.s += kUniformBlocks;
    for (int i = 0; i < 8; i++) {
        o.w("layout(binding = %d) uniform sampler2D s_tex%d;\n", i, i);
    }
    o.w("flat in uint v_pix;\n");
    o.w("in vec4 v_clr0;\nin vec4 v_clr1;\n");
    for (uint32_t i = 0; i < u.numTexGens; i++) o.w("in vec3 v_tex%u;\n", i);
    o.w("in float v_viewz;\nin float v_gxz;\nout vec4 o_color;\n");
    o.w("vec2 projUv(vec3 t) { return (t.z != 0.0) ? t.xy / t.z : t.xy; }\n");
    writeTevTypes(o);
    if (u.cutaway) {
        o.w("in vec3 v_eye;\n");
        o.w("const float kBayer[16] = float[16](0.0, 8.0, 2.0, 10.0, 12.0, 4.0, 14.0, 6.0, 3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);\n");
    }

    o.w("void main() {\n");
    // VR cutaway (see gpu::EyeView): dither out 3D geometry between the eye
    // and the player, and geometry right in front of the eye.  Only in the
    // cutaway variant: a discard costs Adreno its early depth rejection.
    if (u.cutaway) {
    o.w("  if (vrFocus.w > 0.0) {\n");
    o.w("    float len = length(vrFocus.xyz);\n");
    o.w("    float along = clamp(dot(v_eye, vrFocus.xyz) / len, 0.0, len);\n");
    o.w("    float d = length(v_eye - vrFocus.xyz * (along / len));\n");
    o.w("    float radius = mix(vrCut.x, vrCut.y, along / len);\n");
    o.w("    float cut = (1.0 - smoothstep(radius * 0.7, radius, d)) * (1.0 - smoothstep(len - vrCut.z - 0.06, len - vrCut.z, along));\n");
    o.w("    cut = max(cut, 1.0 - smoothstep(vrCut.w * 0.6, vrCut.w, length(v_eye)));\n");
    o.w("    ivec2 q = ivec2(gl_FragCoord.xy) & 3;\n");
    o.w("    if (cut > (kBayer[q.y * 4 + q.x] + 0.5) / 16.0) discard;\n");
    o.w("  }\n");
    }
    o.w("  vec4 tevReg[4] = vec4[4](st[v_pix], st[v_pix + 1u], st[v_pix + 2u], st[v_pix + 3u]);\n");
    o.w("  TI4 konst[4];\n  for (int i = 0; i < 4; i++) konst[i] = TI4(RND(st[v_pix + 4u + uint(i)] * 255.0));\n");
    o.w("  vec4 alphaRef = st[v_pix + 8u];\n  vec4 fogColor = st[v_pix + 9u];\n  vec4 fogParams = st[v_pix + 10u];\n");
    o.w("  vec4 fogRange = st[v_pix + 11u];\n");
    o.w("  vec4 texSize[8];\n  for (int i = 0; i < 8; i++) texSize[i] = st[v_pix + 12u + uint(i)];\n");
    o.w("  vec4 indMtx[6];\n  for (int i = 0; i < 6; i++) indMtx[i] = st[v_pix + 20u + uint(i)];\n");
    if (floatTev() && fastTev()) {
        // Cheap mode: the TEV's own values in 16-bit floats (the Mali's fast path); the compare constants stay 32-bit.
        o.w("  highp vec3 comp16 = vec3(1.0, 256.0, 0.0);\n  highp vec3 comp24 = vec3(1.0, 256.0, 65536.0);\n");
        o.w("  precision mediump float;\n");
    }
    o.w("  TI4 prev = TI4(RND(tevReg[0] * 255.0));\n  TI4 c0 = TI4(RND(tevReg[1] * 255.0));\n");
    o.w("  TI4 c1 = TI4(RND(tevReg[2] * 255.0));\n  TI4 c2 = TI4(RND(tevReg[3] * 255.0));\n");
    o.w("  TI4 tex = TI4(0);\n  TI4 ras = TI4(0);\n  TI3 kc = TI3(0);\n  TI1 ka = K(0);\n");
    o.w("  TI4 tevin_a, tevin_b, tevin_c, tevin_d;\n");
    if (!(floatTev() && fastTev())) {
        o.w("  const TC3 comp16 = TC3(1, 256, 0);\n  const TC3 comp24 = TC3(1, 256, 65536);\n");
    }
    if (u.zTex) {
        o.w("  TI4 ztex = TI4(0);\n");
    }

    // Indirect texture lookups (per indirect stage): 8-bit S/T/U offsets from
    // the texture's A/B/G channels.
    for (uint32_t s = 0; s < u.numIndStages; s++) {
        uint32_t map = (u.iref >> (s * 6)) & 7, coord = (u.iref >> (s * 6 + 3)) & 7;
        uint32_t scale = (u.indScale[s / 2] >> ((s & 1) * 8)) & 0xFF;
        uint32_t scaleS = scale & 15, scaleT = (scale >> 4) & 15;
        if (coord < u.numTexGens) {
            o.w("  vec3 ind%u = floor(texture(s_tex%u, projUv(v_tex%u) / vec2(%.1f, %.1f)%s).abg * 255.0 + 0.5);\n", s, map, coord,
                (double)(1u << (scaleS & 15)), (double)(1u << (scaleT & 15)), biasArg(u, map).c_str());
        } else {
            o.w("  vec3 ind%u = vec3(0.0);\n", s);
        }
    }

    uint32_t lastColorDest = 0, lastAlphaDest = 0;
    // Registers holding 0..255 for certain (last written by a clamped stage).
    // GALAXY_NOLEAN=1 keeps the wrap on every input.
    static const bool lean = !(getenv("GALAXY_NOLEAN") && strcmp(getenv("GALAXY_NOLEAN"), "1") == 0);
    bool cR[4] = {false, false, false, false}, aR[4] = {false, false, false, false};
    // GALAXY_DBG_STAGES=n (bisect): only the first n TEV stages (the picture is wrong).
    static const uint32_t dbgStages = getenv("GALAXY_DBG_STAGES") ? (uint32_t)atoi(getenv("GALAXY_DBG_STAGES")) : 0;
    const uint32_t nStages = dbgStages && dbgStages < u.numTevStages ? dbgStages : u.numTevStages;
    for (uint32_t s = 0; s < nStages; s++) {
        uint32_t order = (u.tevOrder[s / 2] >> ((s & 1) * 12)) & 0xFFF;
        uint32_t map = order & 7, coord = (order >> 3) & 7, en = (order >> 6) & 1, chan = (order >> 7) & 7;
        uint32_t cc = u.tevColor[s], ac = u.tevAlpha[s];
        uint32_t ksel = u.ksel[s / 2] >> ((s & 1) * 10);
        uint32_t kcsel = (ksel >> 4) & 31, kasel = (ksel >> 9) & 31;
        uint32_t rswap = ac & 3, tswap = (ac >> 2) & 3;
        o.w("  // stage %u\n", s);

        // Texture coordinate (with optional indirect offset).
        std::string uv = "vec2(0.0)";
        if (coord < u.numTexGens) {
            char b[64];
            // A texgen whose q is always 1 (colour texgens; 2x4 matrices
            // without a post matrix) skips the per-sample divide.
            uint32_t ti = u.texMtxInfo[coord], ttype = (ti >> 4) & 7;
            static const bool keepProj = getenv("GALAXY_PROJUV") && strcmp(getenv("GALAXY_PROJUV"), "1") == 0;
            bool affine = !keepProj && (ttype == 2 || ttype == 3 || (ttype == 0 && !((ti >> 1) & 1) && (!u.dualTex || (u.postMtxInfo[coord] & kPostKeepsOne)) &&
                                         !((u.screenTexGens >> coord) & 1)));
            snprintf(b, sizeof(b), affine ? "v_tex%u.xy" : "projUv(v_tex%u)", coord);
            uv = b;
        }
        uint32_t ind = u.indCmd[s];
        if (u.numIndStages && ind) {
            uint32_t bt = ind & 3, bias = (ind >> 4) & 7, mtx = (ind >> 9) & 15;
            if (bt < u.numIndStages && (mtx & 3)) {
                uint32_t m = (mtx & 3) - 1;
                const char* bs = (bias & 1) ? "128.0" : "0.0";
                const char* bt2 = (bias & 2) ? "128.0" : "0.0";
                const char* bu = (bias & 4) ? "128.0" : "0.0";
                // GX_ITW_0: the regular coordinate is dropped, the offset
                // alone counts (the depth of field's blur-by-depth lookup).
                const bool zeroS = ((ind >> 13) & 7) >= 6, zeroT = ((ind >> 16) & 7) >= 6;
                if (zeroS && zeroT) {
                    uv = "vec2(0.0)";
                } else if (zeroS || zeroT) {
                    uv = "(" + uv + (zeroS ? " * vec2(0.0, 1.0))" : " * vec2(1.0, 0.0))");
                }
                char b[512];
                snprintf(b, sizeof(b), "(%s + vec2(dot(indMtx[%u].xyz, ind%u - vec3(%s, %s, %s)), dot(indMtx[%u].xyz, ind%u - vec3(%s, %s, %s))) * texSize[%u].zw)",
                         uv.c_str(), m * 2, bt, bs, bt2, bu, m * 2 + 1, bt, bs, bt2, bu, map);
                uv = b;
            }
        }
        if (en) {
            o.w("  tex = TI4(RND(texture(s_tex%u, %s%s)%s * 255.0));\n", map, uv.c_str(), biasArg(u, map).c_str(), swapString(u, tswap).c_str());
            if (u.zTex) {
                o.w("  ztex = tex;\n");
            }
        } else {
            o.w("  tex = TI4(0);\n");
        }
        const char* rasSrc = chan == 0 ? "v_clr0" : chan == 1 ? "v_clr1" : "vec4(0.0)";
        o.w("  ras = TI4(RND(clamp(%s, 0.0, 1.0)%s * 255.0));\n", rasSrc, swapString(u, rswap).c_str());
        o.w("  kc = %s;\n  ka = %s;\n", konstColor(kcsel).c_str(), konstAlpha(kasel).c_str());
        // Inputs A, B and C are the low 8 bits of their source (a register's
        // sign and overflow bits are dropped); D keeps all 11 bits.
        {
            uint32_t ca = (cc >> 12) & 15, cb = (cc >> 8) & 15, cc2 = (cc >> 4) & 15, cd = cc & 15;
            uint32_t aa = (ac >> 13) & 7, ab = (ac >> 10) & 7, ac2 = (ac >> 7) & 7, ad = (ac >> 4) & 7;
            // The low-8-bit wrap is skipped for sources known to be 0..255:
            // texture, rasterised and konst values, and registers last
            // written by a clamped stage (same result, fewer instructions).
            auto inC = [&](uint32_t sel) -> std::string {
                bool ok = sel >= 8 || (lean && ((sel & 1) ? aR[sel >> 1] : cR[sel >> 1]));
                return ok ? std::string(kColorIn[sel]) : std::string("M255(") + kColorIn[sel] + ")";
            };
            auto inA = [&](uint32_t sel) -> std::string {
                bool ok = sel >= 4 || (lean && aR[sel]);
                return ok ? std::string(kAlphaIn[sel]) : std::string("M255(") + kAlphaIn[sel] + ")";
            };
            if (!lean) {
                o.w("  tevin_a = M255(TI4(%s, %s));\n", kColorIn[ca], kAlphaIn[aa]);
                o.w("  tevin_b = M255(TI4(%s, %s));\n", kColorIn[cb], kAlphaIn[ab]);
                o.w("  tevin_c = M255(TI4(%s, %s));\n", kColorIn[cc2], kAlphaIn[ac2]);
            } else {
                o.w("  tevin_a = TI4(%s, %s);\n", inC(ca).c_str(), inA(aa).c_str());
                o.w("  tevin_b = TI4(%s, %s);\n", inC(cb).c_str(), inA(ab).c_str());
                o.w("  tevin_c = TI4(%s, %s);\n", inC(cc2).c_str(), inA(ac2).c_str());
            }
            o.w("  tevin_d = TI4(%s, %s);\n", kColorIn[cd], kAlphaIn[ad]);
        }

        // Color combiner.
        {
            uint32_t bias = (cc >> 16) & 3, sub = (cc >> 18) & 1, clampv = (cc >> 19) & 1, scale = (cc >> 20) & 3, dest = (cc >> 22) & 3;
            std::string expr;
            if (bias != 3) {
                expr = tevRegular("rgb", bias, sub, scale, false);
            } else {
                // Derived from Dolphin (PixelShaderGen.cpp, GPL-2.0-or-later).
                static const char* cmp[8] = {
                    "((tevin_a.r > tevin_b.r) ? tevin_c.rgb : TI3(0))",
                    "((tevin_a.r == tevin_b.r) ? tevin_c.rgb : TI3(0))",
                    "((idot(tevin_a.rgb, comp16) > idot(tevin_b.rgb, comp16)) ? tevin_c.rgb : TI3(0))",
                    "((idot(tevin_a.rgb, comp16) == idot(tevin_b.rgb, comp16)) ? tevin_c.rgb : TI3(0))",
                    "((idot(tevin_a.rgb, comp24) > idot(tevin_b.rgb, comp24)) ? tevin_c.rgb : TI3(0))",
                    "((idot(tevin_a.rgb, comp24) == idot(tevin_b.rgb, comp24)) ? tevin_c.rgb : TI3(0))",
                    "(max(sign(tevin_a.rgb - tevin_b.rgb), TI3(0)) * tevin_c.rgb)",
                    "((TI3(1) - sign(abs(tevin_a.rgb - tevin_b.rgb))) * tevin_c.rgb)",
                };
                expr = std::string("tevin_d.rgb + ") + cmp[(scale << 1) | sub];
            }
            o.w("  %s.rgb = clamp(%s, TI3(%s), TI3(%s));\n", kDest[dest], expr.c_str(), clampv ? "0" : "-1024", clampv ? "255" : "1023");
            cR[dest] = clampv != 0;
            if (s == nStages - 1) {
                lastColorDest = dest;
            }
        }
        // Alpha combiner (its compare modes other than A8 test the color
        // inputs).
        {
            uint32_t bias = (ac >> 16) & 3, sub = (ac >> 18) & 1, clampv = (ac >> 19) & 1, scale = (ac >> 20) & 3, dest = (ac >> 22) & 3;
            std::string expr;
            if (bias != 3) {
                expr = tevRegular("a", bias, sub, scale, true);
            } else {
                // Derived from Dolphin (PixelShaderGen.cpp, GPL-2.0-or-later).
                static const char* cmp[8] = {
                    "((tevin_a.r > tevin_b.r) ? tevin_c.a : K(0))",
                    "((tevin_a.r == tevin_b.r) ? tevin_c.a : K(0))",
                    "((idot(tevin_a.rgb, comp16) > idot(tevin_b.rgb, comp16)) ? tevin_c.a : K(0))",
                    "((idot(tevin_a.rgb, comp16) == idot(tevin_b.rgb, comp16)) ? tevin_c.a : K(0))",
                    "((idot(tevin_a.rgb, comp24) > idot(tevin_b.rgb, comp24)) ? tevin_c.a : K(0))",
                    "((idot(tevin_a.rgb, comp24) == idot(tevin_b.rgb, comp24)) ? tevin_c.a : K(0))",
                    "((tevin_a.a > tevin_b.a) ? tevin_c.a : K(0))",
                    "((tevin_a.a == tevin_b.a) ? tevin_c.a : K(0))",
                };
                expr = std::string("tevin_d.a + ") + cmp[(scale << 1) | sub];
            }
            o.w("  %s.a = clamp(%s, K(%s), K(%s));\n", kDest[dest], expr.c_str(), clampv ? "0" : "-1024", clampv ? "255" : "1023");
            aR[dest] = clampv != 0;
            if (s == nStages - 1) {
                lastAlphaDest = dest;
            }
        }
    }
    // The TEV's output is 8 bits wide: the upper bits are dropped, not
    // clamped (Mario's eyelids rely on it for their alpha test).
    if (lean && cR[lastColorDest] && aR[lastAlphaDest]) {
        o.w("  TI4 outi = TI4(%s.rgb, %s.a);\n", kDest[lastColorDest], kDest[lastAlphaDest]);
    } else {
        o.w("  TI4 outi = M255(TI4(%s.rgb, %s.a));\n", kDest[lastColorDest], kDest[lastAlphaDest]);
    }
    o.w("  vec4 outc = vec4(outi) / 255.0;\n");
    // Alpha test (on the 8-bit value).
    {
        uint32_t f0 = u.alphaFunc & 7, f1 = (u.alphaFunc >> 3) & 7, logic = (u.alphaFunc >> 6) & 3;
        if (!(f0 == 7 && f1 == 7)) {
            o.w("  float a = float(outi.a);\n");
            const char* t0 = alphaTest(f0, "alphaRef.x");
            const char* t1 = alphaTest(f1, "alphaRef.y");
            const char* ops[4] = {"&&", "||", "!=", "=="};
            o.w("  if (!((%s) %s (%s))) discard;\n", t0, ops[logic], t1);
        }
    }
    // Z texture: the last texture sample, read as a 8/16/24-bit depth, plus
    // the bias, replaces or offsets the fragment depth.
    if (u.zTex) {
        uint32_t type = u.zTex & 3, op = (u.zTex >> 2) & 3;
        o.w("  {\n    ivec4 zt = ivec4(ztex);\n");
        if (type == 0) {
            o.w("    int zv = zt.a;\n");
        } else if (type == 1) {
            o.w("    int zv = zt.r + zt.a * 256;\n");
        } else {
            o.w("    int zv = zt.r * 65536 + zt.g * 256 + zt.b;\n");
        }
        o.w("    zv += int(alphaRef.z);\n");
        if (op == 1) {
            o.w("    zv += int(gl_FragCoord.z * 16777215.0 + 0.5);\n");
        }
        o.w("    gl_FragDepth = float(zv & 0xFFFFFF) / 16777215.0;\n  }\n");
    }
    // Fog.
    // GX fog: ze = A / (B - (Z >> shift)) for perspective, A * Z for
    // orthographic (Z = 24-bit window depth), minus C; then the curve.
    uint32_t fogType = (u.fogSel >> 1) & 7, fogOrtho = u.fogSel & 1;
    if (fogType >= 2) {
        o.w("  {\n    float zc = floor(clamp(v_gxz, 0.0, 1.0) * 16777215.0);\n");
        if (fogOrtho) {
            o.w("    float ze = fogParams.x * zc / 16777216.0;\n");
        } else {
            o.w("    float ze = (fogParams.x * 16777216.0) / (fogParams.z - floor(zc / exp2(fogParams.w)));\n");
        }
        o.w("    float fz = clamp(ze - fogParams.y, 0.0, 1.0);\n");
        switch (fogType) {
        case 4:
            o.w("    fz = 1.0 - exp2(-8.0 * fz);\n");
            break;
        case 5:
            o.w("    fz = 1.0 - exp2(-8.0 * fz * fz);\n");
            break;
        case 6:
            o.w("    fz = exp2(-8.0 * (1.0 - fz));\n");
            break;
        case 7:
            o.w("    fz = exp2(-8.0 * (1.0 - fz) * (1.0 - fz));\n");
            break;
        default:
            break;
        }
        o.w("    outc.rgb = mix(outc.rgb, fogColor.rgb, fz);\n  }\n");
    }
    // Without an EFB alpha channel the blend still uses this alpha; the
    // renderer masks alpha writes instead.
    o.w("  o_color = clamp(outc, 0.0, 1.0);\n");
    // Debug views (PETARI_GLVIS=uv|tex): texture coordinates / raw texture 0.
    const char* vis = debugEnv("PETARI_GLVIS");
    if (vis && u.numTexGens > 0) {
        if (!strcmp(vis, "uv")) {
            o.w("  o_color = vec4(fract(projUv(v_tex0)), 0.0, 1.0);\n");
        } else if (!strcmp(vis, "red")) {
            o.w("  o_color = vec4(1.0, 0.0, 0.0, 1.0);\n");
        } else if (!strcmp(vis, "tex")) {
            o.w("  o_color = vec4(texture(s_tex0, projUv(v_tex0)).rgb, 1.0);\n");
        }
    }
    o.w("}\n");
#ifdef PORT_SP
    if (unitTev()) {
        std::string out = PORT_SHADER_OUT(o.s);
        toUnitTev(out);
        return out;
    }
#endif
    return PORT_SHADER_OUT(o.s);
}

}  // namespace gpu
