#pragma once
#include <cstdint>

namespace fm {
using LogFn = void(*)(const char* fmt, ...);

struct PhoneCardState {
    bool active;
    bool playing;
    bool shuffle;
    bool earbuds_warning;
    bool widget_enabled;
    bool landscape_forced;
    bool virus_mode;
    uint8_t source_kind; // 0: Local Music / Live Link (hidden on widget), 1: Spotify, 2: Apple Music, 3: SoundCloud
    uint32_t theme_idx;  // 0..5 matching larp-phone settings theme colors
    uint32_t detonation_sec; // 5..10s iHack phone detonation timer
    uint32_t phone_blast_type; // 0 = Heavy (default), 1 = Compact
    uint32_t eq_preset;      // Settings > Equalizer preset (EQ_UI_PRESET_NAMES)
    uint32_t eq_reverb;      // Settings > Equalizer reverb (EQ_UI_REVERB_NAMES)
    uint32_t volume;
    uint32_t pos_ms;
    uint32_t dur_ms;
    char title[128];
    char artist[128];
    char source[64];
    char info[128];
    char up_next[192];
    // Apple Music native SCRN_App_Imedia state
    uint8_t am_view_page;      // 0=NowPlaying, 1=Lyrics, 2=Sources, 3=LibraryHub, 4=TrackList
    uint8_t am_active_src_idx; // 0=Local, 1=Spotify, 2=Apple, 3=SoundCloud, 4=LiveLink
    bool has_track_art;
    bool has_lyrics;           // false -> Lyrics dock icon is grayed out and non-openable
    bool lyrics_is_synced;     // true -> live-synced karaoke lyrics, false -> static generic lyrics sheet
    uint8_t amb_r;
    uint8_t amb_g;
    uint8_t amb_b;
    char am_elapsed[24];
    char am_remain[24];
    char am_badge[96];
    char am_dock_source[96];
    char am_lyrics[6][384];
    char am_sheet_hdr[128];
    char am_sheet_sub[128];
    char am_list_rows[6][160];
    uint8_t am_pager_vis;      // 1 when total_pages > 1 on View 4, else 0
    uint8_t am_row_states[6];  // 0=hidden, 1=text-only row, 2=76x76 rounded album-art + indented text row
    uint32_t am_focus_pulse;   // incremented on View 4 page/mode changes so focus lands cleanly on visible Row 0
};

struct PhoneCardActions {
    bool prev_pressed;
    bool playpause_pressed;
    bool next_pressed;
    bool open_pressed;
    bool open_hub_pressed;
    bool open_ihack_pressed;
    bool source_pressed;
    int source_selected;          // -1 = none, 0 = Local, 1 = Spotify, 2 = Apple Music, 3 = SoundCloud, 4 = Live Link
    bool shuffle_pressed;
    bool voldn_pressed;
    bool volup_pressed;
    bool paste_pressed;
    // Apple Music native SCRN_App_Imedia actions
    bool am_back_pressed;
    bool am_toggle_lyrics_pressed;
    bool am_open_sources_pressed;
    bool am_open_queue_pressed;
    bool am_open_more_pressed;
    bool am_open_artist_pressed;
    bool am_vol_mute_pressed;
    bool am_lyr_seek_pressed;
    int am_hub_selected;          // -1 = none, 0 = Queue, 1 = Playlists, 2 = Artist, 3 = History
    int am_list_selected;         // -1 = none, 0..5 = row selected in View 4
    int am_page_step;             // -1, 0, +1
    int am_vol_adj_step;          // -N..+N from uiScreenAdjustableEventBehavior
    int am_scrub_adj_step;        // -N..+N from uiScreenAdjustableEventBehavior
    int am_lyr_adj_step;          // -N..+N from uiScreenAdjustableEventBehavior on View 1 Lyrics
    bool toggle_widget_pressed;
    bool cycle_theme_pressed;
    bool cycle_timer_pressed;
    bool cycle_blast_pressed;
    bool toggle_virus_pressed;
    bool toggle_landscape_pressed;
    int eq_preset_selected;       // -1 = none, else preset picked on the Equalizer screen
    bool eq_reverb_next_pressed;  // A on the Equalizer screen's Reverb row
    bool widget_focused;
    bool in_native_app;
};

// Live 60-120 FPS Scaleform GFx lyric animation snapshot (smooth vertical line-transition glide + continuous per-letter fill & swell)
struct LyricAnimState {
    uint32_t track_hash;
    uint32_t seek_seq;
    int32_t  center_idx;
    bool     in_lyrics_view;
    bool     playing;
    bool     synced;
    bool     generic_unsynced;
    bool     manual_scroll;
    bool     intermission;
    uint32_t inter_start_ms;
    uint32_t inter_end_ms;
    double   anchor_pos_ms;
    int64_t  anchor_qpc;
    uint8_t  dim_r;
    uint8_t  dim_g;
    uint8_t  dim_b;
    uint8_t  fade_r;
    uint8_t  fade_g;
    uint8_t  fade_b;
    uint16_t glyph_count;
    char     plain_text[160];
    char     slot_texts[6][160];
    uint16_t glyph_off[116];
    uint8_t  glyph_len[116];
    uint32_t glyph_beg_ms[116];
    uint32_t glyph_end_ms[116];
};

// Native RBF phone UI integration for iMedia.
bool rbf_phone_install(LogFn log);
void rbf_phone_set_lyric_anim(const LyricAnimState& st);
bool rbf_phone_lyric_html_ready();
void rbf_phone_tick(const PhoneCardState* card = nullptr, PhoneCardActions* actions_out = nullptr);
void rbf_phone_play_click_sound();
void rbf_phone_play_sound(uint32_t sound_hash, const char* sound_set = "Phone_SoundSet_Default");
int rbf_phone_focused_custom_app();
void rbf_phone_trigger_open(int app_kind);
void rbf_phone_on_overlay_closed();
void rbf_phone_on_phone_closed();
void rbf_phone_on_ihack_closed();
bool rbf_phone_exit_cellphone();
bool rbf_phone_force_close_cellphone();
bool rbf_phone_launch_waink();
bool rbf_phone_app_list_active();
bool rbf_phone_camera_open();
bool rbf_phone_is_ui_open();
bool rbf_phone_is_in_imedia_app();
bool rbf_phone_theme_row_focused();
bool rbf_phone_timer_row_focused();
bool rbf_phone_blast_row_focused();
bool rbf_phone_virus_row_focused();
bool rbf_phone_eq_row_focused();      // main Settings "Equalizer" row
bool rbf_phone_eq_reverb_focused();   // Equalizer screen "Reverb" row
bool rbf_phone_eq_screen_open();
void rbf_phone_close_eq_screen();
bool rbf_phone_wp_page_open();
void rbf_phone_close_wp_page();
bool rbf_phone_rt_screen_open();
void rbf_phone_close_rt_screen();
bool rbf_phone_rt_mode_focused();
bool rbf_phone_rt_list_focused();
bool rbf_phone_consume_rt_prefs_dirty();
void rbf_phone_wp_page_handle_pad(uint16_t pad_btns, bool game_fg, int16_t pad_ly = 0, int16_t pad_lx = 0);
bool rbf_phone_imedia_vol_focused();
bool rbf_phone_imedia_scrub_focused();
bool rbf_phone_imedia_lyr_focused();
bool rbf_phone_imedia_list_focused();
bool rbf_phone_in_wp_screen();
void rbf_phone_clear_wp_screen();
void rbf_phone_set_wp_visible_count(uint32_t count);
void rbf_phone_set_radio_quick_prompts_centered(bool active);
bool rbf_phone_radio_quick_prompts_centered();
void rbf_phone_set_custom_station_label(const char* utf8);
bool rbf_phone_radio_carousel_custom_highlighted();
bool rbf_phone_radio_carousel_other_highlighted();
void rbf_phone_clear_radio_carousel_highlight();
void rbf_phone_uninstall();
} // namespace fm
