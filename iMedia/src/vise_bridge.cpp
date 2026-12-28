#include "vise_bridge.hpp"

#include <windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace fm {

// Provided by custom_logo.cpp
bool custom_logo_get_imedia_icon_rgba(std::vector<uint8_t>& out, uint32_t& out_w, uint32_t& out_h);
bool custom_logo_get_ihack_icon_rgba(std::vector<uint8_t>& out, uint32_t& out_w, uint32_t& out_h);

namespace {

using vise_status_t = int32_t;
constexpr vise_status_t kViseOk = 0;

constexpr uint32_t kVisePhoneHomeMax = 64u;

enum VisePhoneFocusKind : uint32_t {
    kViseFocusNone = 0u,
    kViseFocusViseApp = 1u,
    kViseFocusNativeOverlay = 2u,
    kViseFocusStockApp = 3u,
};

struct VisePhoneAppV1 {
    uint32_t id;
    uint32_t tile_id;
    uint32_t label_hash;
    uint32_t slot;
    uint32_t custom;
    uint32_t locked;
    char display_name[256];
};

struct VisePhoneHomeV1 {
    uint32_t free_slots;
    uint32_t page_index;
    uint32_t page_count;
    uint32_t overflow_mode;
    uint32_t count;
    VisePhoneAppV1 apps[kVisePhoneHomeMax];
};

struct VisePhoneStateV1 {
    uint32_t size;
    uint32_t home_active;
    uint32_t home_fill_active;
    uint32_t native_overlay_busy;
    uint32_t focused_app_id;
    uint32_t focused_app_kind;
    uint32_t focused_tile_id;
    int32_t focused_slot;
    uint64_t home_fill_generation;
    uint64_t home_clear_generation;
    uint64_t home_change_generation;
    uint32_t overlay_token;
    uint32_t reserved;
    char overlay_label[64];
};

// Binary-compatible prefix of VISE's vise_gameui_api_v1 (core/include/vise/game_ui.hpp)
// up through phone_overlay_set. All fields are append-only; check api.size before use.
struct ViseGameUiApiV1 {
    uint32_t size;
    uint32_t version;
    uint32_t available;
    uint32_t reserved;
    void* ctx;

    void* status;
    void* notice_show;
    void* notice_cancel;
    void* hud_show;
    void* hud_poll;
    void* prompt_show;
    void* prompt_pressed;
    void* prompt_hide;
    void* group_show;
    void* group_poll;
    void* group_close;
    void* page_show;
    void* page_close;
    void* page_update;
    void* page_poll;

    vise_status_t (__cdecl* phone_app_add)(
        void* ctx, const char* name, const char* label, uint64_t icon_key, uint32_t* out_id);
    vise_status_t (__cdecl* phone_app_remove)(void* ctx, uint32_t id);
    void* phone_reminder_add;
    void* phone_message_send;
    void* phone_feed_post;
    void* phone_wallpaper_set;
    void* phone_picture_set;

    void* pause_row_add;
    void* pause_row_remove;
    void* settings_section_add;
    void* settings_section_remove;
    void* settings_row_add;
    void* settings_row_remove;
    void* settings_row_add_ex;
    void* settings_row_poll;

    void* radio_station_add;
    void* radio_station_remove;
    void* radio_tile_set;

    void* picture_load;
    void* picture_release;
    void* picture_bind;
    void* game_atlas;
    void* texture_set_request;
    void* texture_set_release;

    vise_status_t (__cdecl* phone_is_open)(void* ctx, int32_t* out_open);
    void* phone_screen_rect;
    void* phone_set_screen_rect;

    void* phone_contact_add;
    void* phone_contact_remove;
    void* phone_contact_poll;

    vise_status_t (__cdecl* phone_app_poll)(void* ctx, uint32_t id, uint32_t* out_opened_id);
    void* mission_flag_get;
    void* phone_app_add_clone;
    void* phone_app_lock;
    void* save_data_get;
    void* save_data_set;
    void* phone_label_watch;
    void* phone_label_show;
    void* phone_label_rows;
    void* page_update_buttons;
    void* text_key;
    void* text_key_release;

    void* phone_call_show;
    void* phone_call_update;
    void* phone_call_end;
    void* phone_call_state;

    void* map_style_add;
    void* map_style_remove;
    void* map_sprite_add;
    void* map_sprite_remove;
    void* map_row_add;
    void* map_row_remove;

    vise_status_t (__cdecl* phone_home_apps)(void* ctx, VisePhoneHomeV1* out);
    void* phone_selected_app;
    void* phone_open_app;
    void* phone_messages;

    vise_status_t (__cdecl* picture_rgba)(
        void* ctx, const char* name, uint32_t width, uint32_t height,
        const uint8_t* pixels, size_t byte_len, uint64_t* out_key);
    void* phone_grid_snapshot;
    void* map_sprite_swap;
    void* text_set;
    void* text_clear;

    vise_status_t (__cdecl* phone_screen_state)(void* ctx, VisePhoneStateV1* out_state);
    vise_status_t (__cdecl* phone_overlay_set)(
        void* ctx, uint32_t token, int32_t active, const char* label);
};

using GetGameUiApiFn = int (__cdecl*)(void* out_api, uint32_t api_size);

template <typename FieldT>
bool has_field(const ViseGameUiApiV1& api, size_t field_off, FieldT ptr) {
    return api.size >= field_off + sizeof(FieldT) && ptr != nullptr;
}

std::atomic<bool> g_vise_detected{false};
std::atomic<uint32_t> g_imedia_id{0};
std::atomic<uint32_t> g_ihack_id{0};
std::atomic<bool> g_on_secondary_page{false};
std::atomic<bool> g_on_secondary_top_row{false};

ViseGameUiApiV1 g_api{};
bool g_api_ready = false;
uint64_t g_imedia_icon_key = 0;
uint64_t g_ihack_icon_key = 0;
bool g_overlay_claimed = false;
bool g_was_in_native_app = false;
ULONGLONG g_last_api_probe_ms = 0;
ULONGLONG g_last_reg_retry_ms = 0;
ULONGLONG g_last_page_poll_ms = 0;
bool g_logged_detected = false;

HMODULE find_vise_module() {
    HMODULE h = GetModuleHandleA("vise_core.dll");
    if (h) {
        g_vise_detected.store(true, std::memory_order_release);
    }
    return h;
}

} // namespace

bool vise_bridge_detected() {
    if (g_vise_detected.load(std::memory_order_acquire)) return true;
    return find_vise_module() != nullptr;
}

uint32_t vise_bridge_imedia_id() {
    return g_imedia_id.load(std::memory_order_acquire);
}

uint32_t vise_bridge_ihack_id() {
    return g_ihack_id.load(std::memory_order_acquire);
}

bool vise_bridge_on_secondary_page() {
    return g_on_secondary_page.load(std::memory_order_acquire);
}

bool vise_bridge_on_secondary_top_row() {
    return g_on_secondary_top_row.load(std::memory_order_acquire);
}

void vise_bridge_tick(bool in_native_app, ViseLogFn log_fn, ViseTickResult* out) {
    ViseTickResult res{};
    HMODULE vise_mod = find_vise_module();
    if (!vise_mod) {
        if (out) *out = res;
        return;
    }
    res.active = true;
    if (!g_logged_detected && log_fn) {
        g_logged_detected = true;
        log_fn("vise_bridge: detected vise_core.dll (%p) - using VISE phone app API (disabling direct APP_LIST expansion)", vise_mod);
    }

    const ULONGLONG now_ms = GetTickCount64();

    // Step 1: Acquire vise_gameui_api_v1 from vise_core.dll once published
    if (!g_api_ready) {
        if (g_last_api_probe_ms != 0 && (now_ms - g_last_api_probe_ms) < 250ULL) {
            if (out) *out = res;
            return;
        }
        g_last_api_probe_ms = now_ms;
        auto get_api = reinterpret_cast<GetGameUiApiFn>(
            GetProcAddress(vise_mod, "vise_core_get_gameui_api"));
        if (!get_api) {
            if (out) *out = res;
            return;
        }
        ViseGameUiApiV1 tmp{};
        if (get_api(&tmp, static_cast<uint32_t>(sizeof(tmp))) == 1 && tmp.available != 0 && tmp.ctx != nullptr) {
            g_api = tmp;
            g_api_ready = true;
            if (log_fn) {
                log_fn("vise_bridge: acquired vise_gameui_api_v1 (size=%u ver=%u)", g_api.size, g_api.version);
            }
        } else {
            if (out) *out = res;
            return;
        }
    }
    res.api_ready = true;

    // Step 2: Upload custom RGBA icons and register iMedia + iHack apps via VISE
    uint32_t im_id = g_imedia_id.load(std::memory_order_acquire);
    uint32_t ih_id = g_ihack_id.load(std::memory_order_acquire);
    if ((im_id == 0 || ih_id == 0) &&
        (g_last_reg_retry_ms == 0 || (now_ms - g_last_reg_retry_ms) >= 500ULL)) {
        g_last_reg_retry_ms = now_ms;

        const bool can_pic = has_field(g_api, offsetof(ViseGameUiApiV1, picture_rgba), g_api.picture_rgba);
        const bool can_add = has_field(g_api, offsetof(ViseGameUiApiV1, phone_app_add), g_api.phone_app_add);

        if (can_pic) {
            if (g_imedia_icon_key == 0) {
                std::vector<uint8_t> rgba;
                uint32_t w = 0, h = 0;
                if (custom_logo_get_imedia_icon_rgba(rgba, w, h) && !rgba.empty()) {
                    uint64_t key = 0;
                    vise_status_t st = g_api.picture_rgba(
                        g_api.ctx, "imedia_phone_icon", w, h, rgba.data(), rgba.size(), &key);
                    if (st == kViseOk && key != 0) {
                        g_imedia_icon_key = key;
                        if (log_fn) log_fn("vise_bridge: uploaded iMedia icon (%ux%u key=0x%llX)", w, h, key);
                    } else if (log_fn) {
                        log_fn("vise_bridge: picture_rgba(imedia) failed st=%d", st);
                    }
                }
            }
            if (g_ihack_icon_key == 0) {
                std::vector<uint8_t> rgba;
                uint32_t w = 0, h = 0;
                if (custom_logo_get_ihack_icon_rgba(rgba, w, h) && !rgba.empty()) {
                    uint64_t key = 0;
                    vise_status_t st = g_api.picture_rgba(
                        g_api.ctx, "ihack_phone_icon", w, h, rgba.data(), rgba.size(), &key);
                    if (st == kViseOk && key != 0) {
                        g_ihack_icon_key = key;
                        if (log_fn) log_fn("vise_bridge: uploaded iHack icon (%ux%u key=0x%llX)", w, h, key);
                    } else if (log_fn) {
                        log_fn("vise_bridge: picture_rgba(ihack) failed st=%d", st);
                    }
                }
            }
        }

        if (can_add) {
            // Note: phone_app_add returns VISE_ERR_UNAVAILABLE when the phone is closed,
            // while still queuing the app and writing the assigned non-zero id to out_id.
            if (im_id == 0 && g_imedia_icon_key != 0) {
                uint32_t out_id = 0;
                vise_status_t st = g_api.phone_app_add(
                    g_api.ctx, "imedia", "iMedia", g_imedia_icon_key, &out_id);
                if (out_id != 0) {
                    im_id = out_id;
                    g_imedia_id.store(im_id, std::memory_order_release);
                    if (log_fn) log_fn("vise_bridge: registered iMedia app (id=0x%X st=%d)", im_id, st);
                } else if (log_fn) {
                    log_fn("vise_bridge: phone_app_add(imedia) failed st=%d", st);
                }
            }
            if (ih_id == 0 && g_ihack_icon_key != 0) {
                uint32_t out_id = 0;
                vise_status_t st = g_api.phone_app_add(
                    g_api.ctx, "ihack", "iHack", g_ihack_icon_key, &out_id);
                if (out_id != 0) {
                    ih_id = out_id;
                    g_ihack_id.store(ih_id, std::memory_order_release);
                    if (log_fn) log_fn("vise_bridge: registered iHack app (id=0x%X st=%d)", ih_id, st);
                } else if (log_fn) {
                    log_fn("vise_bridge: phone_app_add(ihack) failed st=%d", st);
                }
            }
        }
    }

    // Step 3: Read phone screen state (home active, focus, overlay)
    bool home_active = false;
    int32_t focused_slot = -1;
    if (has_field(g_api, offsetof(ViseGameUiApiV1, phone_screen_state), g_api.phone_screen_state)) {
        VisePhoneStateV1 st{};
        st.size = sizeof(st);
        if (g_api.phone_screen_state(g_api.ctx, &st) == kViseOk) {
            home_active = (st.home_active != 0);
            focused_slot = st.focused_slot;
            if (home_active && im_id != 0 &&
                st.focused_app_kind == kViseFocusViseApp &&
                st.focused_app_id == im_id) {
                res.imedia_focused = true;
            }
        }
    }

    // Step 4: Track whether VISE is on Page 2+ so Now Playing widget hides on Page 2+
    // and Up on Page 2's top row doesn't raycast to Reminders instead of turning back to Page 1
    if (!home_active) {
        g_on_secondary_page.store(false, std::memory_order_release);
        g_on_secondary_top_row.store(false, std::memory_order_release);
        g_overlay_claimed = false;
    } else if (has_field(g_api, offsetof(ViseGameUiApiV1, phone_home_apps), g_api.phone_home_apps)) {
        if (g_last_page_poll_ms == 0 || (now_ms - g_last_page_poll_ms) >= 30ULL) {
            g_last_page_poll_ms = now_ms;
            VisePhoneHomeV1 home{};
            if (g_api.phone_home_apps(g_api.ctx, &home) == kViseOk) {
                g_on_secondary_page.store(home.page_index > 0u, std::memory_order_release);
            }
        }
    }
    res.on_secondary_page = g_on_secondary_page.load(std::memory_order_acquire);
    const bool on_top_row = home_active && res.on_secondary_page && (focused_slot < 4);
    g_on_secondary_top_row.store(on_top_row, std::memory_order_release);

    // Step 5: Poll pending launches for iMedia and iHack
    const bool can_poll = has_field(g_api, offsetof(ViseGameUiApiV1, phone_app_poll), g_api.phone_app_poll);
    const bool can_overlay = has_field(g_api, offsetof(ViseGameUiApiV1, phone_overlay_set), g_api.phone_overlay_set);

    if (can_poll && im_id != 0) {
        uint32_t opened_id = 0;
        if (g_api.phone_app_poll(g_api.ctx, im_id, &opened_id) == kViseOk && opened_id == im_id) {
            res.imedia_launched = true;
            if (log_fn) log_fn("vise_bridge: phone_app_poll -> iMedia launch (id=0x%X)", im_id);
            if (can_overlay && !in_native_app) {
                g_api.phone_overlay_set(g_api.ctx, im_id, 0, nullptr);
            }
        }
    }
    if (can_poll && ih_id != 0) {
        uint32_t opened_id = 0;
        if (g_api.phone_app_poll(g_api.ctx, ih_id, &opened_id) == kViseOk && opened_id == ih_id) {
            res.ihack_launched = true;
            if (log_fn) log_fn("vise_bridge: phone_app_poll -> iHack launch (id=0x%X)", ih_id);
            // Release VISE's post-launch page-turn hold immediately since iHack opens WAiNK, not a VISE overlay
            if (can_overlay) {
                g_api.phone_overlay_set(g_api.ctx, ih_id, 0, nullptr);
            }
        }
    }

    // Step 6: Coordinate VISE overlay occupancy while native iMedia screen is open
    if (can_overlay && im_id != 0) {
        if (in_native_app && home_active && !g_overlay_claimed) {
            if (g_api.phone_overlay_set(g_api.ctx, im_id, 1, "iMedia") == kViseOk) {
                g_overlay_claimed = true;
            }
        } else if (!in_native_app && (g_overlay_claimed || g_was_in_native_app)) {
            g_api.phone_overlay_set(g_api.ctx, im_id, 0, nullptr);
            g_overlay_claimed = false;
        }
    }
    g_was_in_native_app = in_native_app;

    if (out) *out = res;
}

} // namespace fm
