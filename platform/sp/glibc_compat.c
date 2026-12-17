// SPDX-License-Identifier: GPL-3.0-or-later
// GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
/* The SP firmware's glibc is 2.31; GCC 14's C++ runtime and unwinder (linked in statically) were built
 * against a newer one.  What they need that 2.31 lacks, kept hidden inside the executable. */
#if defined(__linux__) && !defined(__ANDROID__)
#include <features.h>
#if defined(__GLIBC__) && !__GLIBC_PREREQ(2, 38)
#include <stdlib.h>
#define SP_HIDDEN __attribute__((visibility("hidden")))
/* glibc 2.38's C23 number parsers (no "0b" binary numbers needed here) */
SP_HIDDEN long __isoc23_strtol(const char* s, char** e, int b) { return strtol(s, e, b); }
SP_HIDDEN long long __isoc23_strtoll(const char* s, char** e, int b) { return strtoll(s, e, b); }
SP_HIDDEN unsigned long __isoc23_strtoul(const char* s, char** e, int b) { return strtoul(s, e, b); }
SP_HIDDEN unsigned long long __isoc23_strtoull(const char* s, char** e, int b) { return strtoull(s, e, b); }
#endif
#if defined(__GLIBC__) && !__GLIBC_PREREQ(2, 35)
#include <link.h>
#include <stdint.h>
/* glibc 2.32: "no second thread yet" lets libstdc++ skip atomics; 0 = always threaded, always correct */
SP_HIDDEN char __libc_single_threaded = 0;

/* glibc 2.35's _dl_find_object (GCC's unwinder prefers it): the loaded object holding pc and its
 * .eh_frame_hdr, through dl_iterate_phdr */
struct dl_find_object {
    unsigned long long dlfo_flags;
    void* dlfo_map_start;
    void* dlfo_map_end;
    struct link_map* dlfo_link_map;
    void* dlfo_eh_frame;
    unsigned long long reserved[7];
};
struct sp_find {
    uintptr_t pc;
    struct dl_find_object* out;
    int found;
};
static int sp_find_cb(struct dl_phdr_info* info, size_t size, void* data) {
    struct sp_find* f = (struct sp_find*)data;
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    void* eh = 0;
    int inside = 0;
    (void)size;
    for (size_t i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        uintptr_t start = info->dlpi_addr + ph->p_vaddr;
        if (ph->p_type == PT_LOAD) {
            if (f->pc >= start && f->pc < start + ph->p_memsz) inside = 1;
            if (start < lo) lo = start;
            if (start + ph->p_memsz > hi) hi = start + ph->p_memsz;
        } else if (ph->p_type == PT_GNU_EH_FRAME) {
            eh = (void*)start;
        }
    }
    if (!inside) return 0;
    f->out->dlfo_flags = 0;
    f->out->dlfo_map_start = (void*)lo;
    f->out->dlfo_map_end = (void*)hi;
    f->out->dlfo_link_map = 0;
    f->out->dlfo_eh_frame = eh;
    f->found = 1;
    return 1;
}
SP_HIDDEN int _dl_find_object(void* pc, struct dl_find_object* out) {
    struct sp_find f = {(uintptr_t)pc, out, 0};
    dl_iterate_phdr(sp_find_cb, &f);
    return f.found ? 0 : -1;
}
#endif
#endif
