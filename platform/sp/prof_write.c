// SPDX-License-Identifier: GPL-3.0-or-later
// GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
// Writes the counters of a profile-generating build (cmake -DGALAXY_PGO=generate)
// to GALAXY_PROFILE_OUT every 20 seconds and when the game quits, as a raw
// profile for llvm-profdata.
// Our toolchain has no aarch64 profile runtime; with value profiling off the
// counters, their descriptions and the names are all there is to write.  The
// layout is the one the compiler's own InstrProfData.inc names (raw version 11).
#ifdef GALAXY_PGO_GENERATE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

extern const char __start___llvm_prf_data[], __stop___llvm_prf_data[];
extern const char __start___llvm_prf_cnts[], __stop___llvm_prf_cnts[];
extern const char __start___llvm_prf_names[], __stop___llvm_prf_names[];
extern const uint64_t __llvm_profile_raw_version;

enum { DATA_BYTES = 72 };  // one function's description (__llvm_profile_data)

static int put(FILE* f, const char* from, size_t n) {
    static const char zero[8];
    return fwrite(from, 1, n, f) == n && fwrite(zero, 1, -n & 7, f) == (-n & 7);
}

static int writeProfile(const char* path) {
    char tmp[512];
    if (snprintf(tmp, sizeof(tmp), "%s.new", path) >= (int)sizeof(tmp)) return 0;
    const char *data = __start___llvm_prf_data, *cnts = __start___llvm_prf_cnts, *names = __start___llvm_prf_names;
    size_t dataN = __stop___llvm_prf_data - data, cntsN = __stop___llvm_prf_cnts - cnts, namesN = __stop___llvm_prf_names - names;
    const uint64_t header[] = {
        (uint64_t)255 << 56 | (uint64_t)'l' << 48 | (uint64_t)'p' << 40 | (uint64_t)'r' << 32 | (uint64_t)'o' << 24 | (uint64_t)'f' << 16 |
            (uint64_t)'r' << 8 | (uint64_t)129,
        __llvm_profile_raw_version,
        0,                   // binary ids
        dataN / DATA_BYTES,
        0,                   // padding before the counters
        cntsN / 8,
        0,                   // padding after them
        0, 0,                // bitmaps
        0, 0, 0,             // uniform counters
        namesN,
        (uint64_t)((uintptr_t)cnts - (uintptr_t)data),
        0,                   // bitmap delta
        (uint64_t)(uintptr_t)names,
        0, 0,                // vtables and their names
        2,                   // last value kind
    };
    FILE* f = fopen(tmp, "wb");
    if (!f) return 0;
    int ok = put(f, (const char*)header, sizeof(header)) && put(f, data, dataN) && put(f, cnts, cntsN) && put(f, names, namesN);
    ok = fclose(f) == 0 && ok;
    return ok && rename(tmp, path) == 0;
}

static const char* sPath;
static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;

static void* writer(void* path) {
    for (int n = 1;; n++) {
        sleep(20);
        pthread_mutex_lock(&sLock);
        int ok = writeProfile((const char*)path);
        pthread_mutex_unlock(&sLock);
        if (!ok || n == 1) fprintf(stderr, "profile: %s %s\n", ok ? "writing" : "CAN'T WRITE", (const char*)path);
    }
    return 0;
}

// After debug.env is read.
void port_profile_start(void) {
    const char* path = getenv("GALAXY_PROFILE_OUT");
    pthread_t t;
    if (!path || !*path) return;
    sPath = path;
    if (pthread_create(&t, 0, writer, (void*)path) == 0) pthread_detach(t);
}

void port_profile_end(void) {
    if (!sPath) return;
    pthread_mutex_lock(&sLock);  // kept: the process ends here
    int ok = writeProfile(sPath);
    fprintf(stderr, "profile: %s %s at the end\n", ok ? "wrote" : "CAN'T WRITE", sPath);
}
#else
void port_profile_start(void) {}
void port_profile_end(void) {}
#endif
