// SPDX-License-Identifier: GPL-3.0-or-later
// GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
//
// What the converter on the handheld (tools/handheld/convert.py) can't do in
// Python at a bearable speed: reading the game partition of an RVZ or WIA
// disc image, with Starlet's disc reader, and undoing Yaz0 (../../cook/native).
// Loaded through ctypes; no C++ exception leaves it.
#include "starlet/disc/fst.hpp"
#include "starlet/disc/image.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include "../../cook/native/yaz0.c"
}

namespace disc = starlet::disc;

namespace {
struct Vec {
    double x, y, z;
};
Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec cross(Vec a, Vec b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// _prism_box() of tools/cook/collision.py, with the same operations in the
// same order: the results have to be equal to the last bit (-ffp-contract=off).
bool prismBox(const Vec* tri, Vec normal, double depth, Vec center, double half) {
    Vec pts[6];
    for (int i = 0; i < 3; ++i) {
        pts[i] = tri[i] - center;
        pts[i + 3] = {pts[i].x - normal.x * depth, pts[i].y - normal.y * depth, pts[i].z - normal.z * depth};
    }
    const auto apart = [&](Vec axis) {
        const double r = half * std::fabs(axis.x) + half * std::fabs(axis.y) + half * std::fabs(axis.z);
        double low = dot(pts[0], axis), high = low;
        for (int i = 1; i < 6; ++i) {
            const double at = dot(pts[i], axis);
            low = at < low ? at : low;
            high = at > high ? at : high;
        }
        return low > r || high < -r;
    };
    const Vec edges[4] = {tri[1] - tri[0], tri[2] - tri[1], tri[0] - tri[2], normal};
    if (apart({1, 0, 0}) || apart({0, 1, 0}) || apart({0, 0, 1}) || apart(normal)) return false;
    for (int i = 0; i < 3; ++i)
        if (apart(cross(edges[i], normal))) return false;
    for (const Vec& e : edges)
        if (apart({0, -e.z, e.y}) || apart({e.z, 0, -e.x}) || apart({-e.y, e.x, 0})) return false;
    return true;
}

struct Game {
    explicit Game(const char* path) : image(path), volume(image), fst(volume.fst()), dol(volume.main_dol()), table(fst, volume.shift()) {}
    disc::WiaImage image;
    disc::GameVolume volume;
    std::vector<std::uint8_t> fst, dol;
    disc::FileTable table;
};

template <class F> int guarded(char* error, size_t errorSize, F&& f) {
    try {
        f();
        return 0;
    } catch (const std::exception& e) {
        std::snprintf(error, errorSize, "%s", e.what());
    } catch (...) {
        std::snprintf(error, errorSize, "unknown error");
    }
    return -1;
}
}  // namespace

extern "C" {
// Every function that can fail returns 0, or -1 with a sentence in `error`.
EXPORT int gq_open(const char* path, void** game, char* error, size_t errorSize) {
    return guarded(error, errorSize, [&] { *game = new Game(path); });
}
EXPORT void gq_close(void* game) { delete static_cast<Game*>(game); }

// The first 8 bytes of the disc: game ID, disc number, revision.
EXPORT int gq_header(void* game, uint8_t* out, char* error, size_t errorSize) {
    return guarded(error, errorSize, [&] { static_cast<Game*>(game)->image.read(0, out, 8); });
}
EXPORT size_t gq_fst_size(void* game) { return static_cast<Game*>(game)->fst.size(); }
EXPORT void gq_fst(void* game, uint8_t* out) { std::memcpy(out, static_cast<Game*>(game)->fst.data(), static_cast<Game*>(game)->fst.size()); }
EXPORT size_t gq_dol_size(void* game) { return static_cast<Game*>(game)->dol.size(); }
EXPORT void gq_dol(void* game, uint8_t* out) { std::memcpy(out, static_cast<Game*>(game)->dol.data(), static_cast<Game*>(game)->dol.size()); }

// Entries of the file table, 0 being the root. The path starts with '/'.
EXPORT uint32_t gq_entries(void* game) { return static_cast<Game*>(game)->table.size(); }
EXPORT int gq_entry(void* game, uint32_t index, char* path, size_t pathSize, uint64_t* offset, uint64_t* size, int* directory,
                    char* error, size_t errorSize) {
    return guarded(error, errorSize, [&] {
        const auto& table = static_cast<Game*>(game)->table;
        const auto& e = table.entry(index);
        const std::string name = table.host_path(index);
        if (name.size() >= pathSize) throw disc::DiscError("a file name on the disc is too long");
        std::memcpy(path, name.c_str(), name.size() + 1);
        *offset = e.offset;
        *size = e.length;
        *directory = e.directory;
    });
}
// Which of the prisms in[0..count) reach a cube? Each prism is 12 doubles:
// its three corners and its normal. Returns how many were written to `out`.
EXPORT int gq_prisms_in_cube(const double* prisms, double depth, double x, double y, double z, double half, const int32_t* in,
                             int count, int32_t* out) {
    int found = 0;
    for (int i = 0; i < count; ++i) {
        const double* p = prisms + 12 * static_cast<ptrdiff_t>(in[i]);
        const Vec tri[3] = {{p[0], p[1], p[2]}, {p[3], p[4], p[5]}, {p[6], p[7], p[8]}};
        if (prismBox(tri, {p[9], p[10], p[11]}, depth, {x, y, z}, half)) out[found++] = in[i];
    }
    return found;
}
EXPORT int gq_read(void* game, uint64_t offset, void* out, size_t size, char* error, size_t errorSize) {
    return guarded(error, errorSize, [&] { static_cast<Game*>(game)->volume.read(offset, out, size); });
}
}
