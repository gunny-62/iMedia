#pragma once
#include <cstdint>

namespace fm {

using ViseLogFn = void(*)(const char* fmt, ...);

struct ViseTickResult {
    bool active = false;             // true once vise_core.dll is detected in the process
    bool api_ready = false;          // true once vise_core_get_gameui_api returned available==1
    bool imedia_focused = false;     // true while VISE's phone home has focus on iMedia's tile
    bool imedia_launched = false;    // one-shot edge from phone_app_poll for iMedia
    bool ihack_launched = false;     // one-shot edge from phone_app_poll for iHack
    bool on_secondary_page = false;  // true while VISE phone home is on Page 2+ (page_index > 0)
};

// Fast, thread-safe check for whether VISE (vise_core.dll) is loaded in the process.
// Once detected, caches true for the lifetime of the process.
bool vise_bridge_detected();

// Returns the synthetic VISE app IDs assigned via phone_app_add (0 if not yet registered).
uint32_t vise_bridge_imedia_id();
uint32_t vise_bridge_ihack_id();

// Returns true while VISE's phone home is currently displaying Page 2+ (page_index > 0).
bool vise_bridge_on_secondary_page();

// Returns true while VISE's phone home is on Page 2+ AND focus is on the top row (slots 0..3).
bool vise_bridge_on_secondary_top_row();

// Must be called on the game's script thread (from rbf_phone_tick).
// Handles lazy API discovery, RGBA icon upload, phone_app_add registration,
// phone_app_poll launch polling, focus tracking, and phone_overlay_set coordination.
void vise_bridge_tick(bool in_native_app, ViseLogFn log_fn, ViseTickResult* out);

} // namespace fm
