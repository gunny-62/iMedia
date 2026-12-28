#pragma once
#include <cstdint>
#include <string>

namespace fm {

using LogFn = void(*)(const char* fmt, ...);

enum class RingtoneKind : uint8_t {
    Ringtone  = 0,
    TextAlert = 1,
};

struct RingtoneUiSnapshot {
    uint8_t mode;                  // 0 = Ringtone, 1 = Text Alert
    int     page;                  // 0-based page index
    int     total_pages;           // >= 1
    int     total_items;           // >= 1 (index 0 = Stock Default)
    int     visible_count;         // 1..16 items on current page
    int     active_slot_on_page;   // 0..15 if active item is on current page, else 99
    char    mode_label[48];        // "<  Ringtone  >" or "<  Text Alert  >"
    char    active_label[96];      // "Stock Default" or active file stem
    char    main_row_val[96];      // "<Active Ringtone>  >" for Main Settings Ringtone row
    char    footer_hint[160];      // "Highlight: Auto-Preview  |  A: Select  |  B: Back" (plus page indicator)
    char    slot_names[16][96];    // Display labels for the 16 visible rows on the current page
};

// Initialize ringtone manager (creates <mods>\ringtone\ if missing, spawns audio & decode workers, installs hooks).
void ringtone_init(LogFn log, const std::wstring& imedia_dir);
void ringtone_shutdown();

// Rescan <mods>\ringtone\ (and <mods>\iMedia\ringtone\) for audio files (.mp3/.wav/.ogg/.flac/.m4a/.aac/.wma).
void ringtone_rescan();

// Load/save selected filenames (UTF-8 basename; empty = Stock Default) for ui_prefs.ini.
void ringtone_set_saved_files(const char* ringtone_utf8, const char* text_tone_utf8);
std::string ringtone_get_saved_ringtone();
std::string ringtone_get_saved_text_tone();

// UI state controls for Settings -> Ringtone page.
void ringtone_ui_on_open();
void ringtone_ui_on_close();
void ringtone_ui_toggle_mode(int delta = 1);
void ringtone_ui_step_page(int delta);
void ringtone_ui_on_slot_focused(int slot_idx);   // triggers debounced auto-preview
bool ringtone_ui_on_slot_selected(int slot_idx);  // applies selection, returns true if prefs changed
RingtoneUiSnapshot ringtone_ui_snapshot();

// Per-frame watchdog (processes preview debounce, pause muting, and incoming-call stop safety).
void ringtone_tick(bool phone_up, bool rt_page_open);

// Stop any active preview playback immediately (e.g. when closing phone or leaving Settings).
void ringtone_preview_stop();

} // namespace fm
