// SPDX-License-Identifier: GPL-3.0-or-later
// GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
// The VR layer's hooks (platform/include/port/compat.h) for a flat screen: the game draws and plays as on the
// console.  Nothing here is ever "in VR", so every query answers no and every report is dropped.
#include "port/compat.h"
#include "port/port.h"

extern "C" {
int port_vr_cull_view(float*, float*, float*) { return 0; }
int port_vr_billboard_rot(const float*, const float*, float*) { return 0; }
void port_vr_main_view(const float*) {}
int port_vr_move_axes(float*, float*, float*) { return 0; }
int port_vr_pointer_in_world(void) { return 0; }
int port_vr_pointer_ray(float*, float*) { return 0; }
void port_vr_pointer_reach(float) {}
void port_vr_pointer_depth(float) {}
void port_vr_pointer_touched(unsigned long long) {}
void port_vr_wipe(int, float, unsigned int) {}
int port_vr_diorama(void) { return 0; }
static const void* sTransitHost = nullptr;
void port_vr_transit_begin(const void* host) { sTransitHost = host; }
void port_vr_transit_end(const void* host) {
    if (sTransitHost == host) sTransitHost = nullptr;
}
const void* port_vr_transit_host(void) { return sTransitHost; }
void port_vr_pause_menu(int) {}
}

// Other things the VR layer and the headless renderer provide on the Quest.
#include <atomic>
#include <stdint.h>
std::atomic<uint64_t> gPresentedFrames{0};  // frames shown (gpu_null.cpp's count when nothing draws)
extern "C" void port_headless_write_png(const char* path, const unsigned char*, int, int) {
    port_log("snapshot %s skipped (no PNG writer in the SP build)", path);
}
