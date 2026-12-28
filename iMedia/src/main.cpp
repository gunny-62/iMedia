// iMedia.asi -- legacyI Custom Radio, Native Phone Apps, & iHack Scanner
// Runs natively on ViceHook.dll, injects the "iMedia" station onto the in-game
// radio wheel via wheel_inject, replaces vehicle/world speaker audio via
// game_audio, and drives native RBF phone apps via game_adapter.

#include <windows.h>
#include <winhttp.h>

#include "main.h"
#include "natives.h"
#include "kerosene_addon.h"

#ifdef near
#undef near
#endif
#ifdef far
#undef far
#endif

#include "radio_engine.hpp"
#include "youtube.hpp"
#include "spotify.hpp"
#include "spotify_capture.hpp"
#include "level.hpp"
#include "tags.hpp"
#include "wheel_probe.hpp"
#include "wheel_inject.hpp"
#include "world_mix.hpp"
#include "meta_hook.hpp"
#include "text_hook.hpp"
#include "song_hook.hpp"
#include "radio_objects.hpp"
#include "game_audio.hpp"
#include "game_adapter.hpp"
#include "rbf_phone.hpp"
#include "ihack.hpp"
#include "ringtone.hpp"
#include "audio_fx.hpp"
#define EQ_UI_NO_BLOBS
#include "eq_ui_gen.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fm {
bool custom_logo_start_early(LogFn log);
void wheel_select_custom();
bool custom_logo_update_image_bytes(const uint8_t* data, size_t len, bool reject_monochrome_placeholder = false);
void custom_logo_update_thumb_rgba64(const uint8_t* rgba64);
bool custom_logo_update_list_row_thumb(int row_idx, const uint8_t* rgba_src, int side_px);
void custom_logo_clear_list_row_thumbs();
void custom_logo_reset_default();
void custom_logo_reset_default_for_source(int src_kind);
void custom_logo_get_ambient_rgb(uint8_t& r, uint8_t& g, uint8_t& b);
void custom_logo_get_ambient_multitone(uint8_t top[3], uint8_t mid[3], uint8_t bot[3], bool& has_track_art);
void custom_logo_stop_early();
bool game_audio_install_early_connect(LogFn log);
void game_audio_preload_indexes(const std::wstring& index_path);
void game_audio_bump_transition();
bool game_audio_custom_stream_recent(unsigned ms);
unsigned long long game_audio_written_frames();
void text_hook_set_media_focus(bool focused);
void text_hook_set_media_focus_ptr(volatile uint32_t* p);
bool custom_logo_set_gallery_wallpaper(const char* ga_basename);
bool custom_logo_delete_wallpaper(const char* key);
void custom_logo_wp_page_step(int delta);
bool custom_logo_poll_wp_notify(char* out, size_t cap);
bool custom_logo_decode_rgba_mem(const uint8_t* data, size_t len, int w, int h, std::vector<uint8_t>& out_rgba);
bool game_audio_dj_cutin_detected();
bool game_audio_ihack_venue_hijacked();
uint32_t game_audio_ring_lag_ms();
} // namespace fm

namespace {

constexpr uint32_t BRIDGE_MAGIC = 0x46425043u; // "FBPC"
constexpr uint32_t kTemplateLabel = 0xFD094486u;

enum RadioCmd : uint32_t {
    CMD_NONE = 0,
    CMD_PLAY_PAUSE = 1,
    CMD_NEXT = 2,
    CMD_PREV = 3,
    CMD_TOGGLE_SHUFFLE = 4,
    CMD_VOL_UP = 5,
    CMD_VOL_DOWN = 6,
    CMD_NEXT_SOURCE = 7,
    CMD_ADD_PLAY_URL = 8,
    CMD_SELECT_SOURCE = 9,
    CMD_SEEK_BY = 10,
    CMD_SET_GALLERY_WP = 11,
    CMD_WP_PAGE_STEP = 12,
    CMD_WP_SCREEN_CLOSE = 13,
    CMD_FETCH_ARTIST = 14,
    CMD_FETCH_ALBUM_TRACKS = 15,
    CMD_ARTIST_PLAY = 16,
    CMD_ARTIST_QUEUE = 17,
    CMD_LOAD_PLAYLISTS = 18,
    CMD_IMPORT_PLAYLIST = 19,
    CMD_OPEN_PLAYLIST = 20,
    CMD_PLAY_PLAYLIST_TRACK = 21,
    CMD_QUEUE_CLEAR = 22,
    CMD_QUEUE_REMOVE = 23,
    CMD_QUEUE_MOVE = 24,
    CMD_FETCH_LYRICS = 25,
    CMD_PLAY_PLAYLIST_ALL = 26,
    CMD_DELETE_WALLPAPER = 27,
    CMD_PL_ART_WINDOW = 28,
    CMD_SEEK_TO = 29,
};

constexpr uint32_t ARTIST_MAGIC = 0x46424154u; // "FBAT"
constexpr size_t ART_THUMB_BYTES = 64u * 64u * 4u;
constexpr size_t HERO_ART_BYTES = 128u * 128u * 4u;

#pragma pack(push, 1)
struct ArtistTrackItem {
    char title[96];
    char artist[96];
    char album[96];
    uint32_t dur_ms;
    uint32_t track_num;
};

struct ArtistAlbumItem {
    uint64_t collection_id;
    char title[96];
    char year[8];
    uint32_t track_count;
    uint32_t _pad;
    char artwork_url[256];
};

struct LyricsLineRaw {
    uint32_t time_ms;
    char text[108];
};

struct LyricWordRaw {
    uint16_t line_idx;
    uint16_t char_end;
    uint32_t begin_ms;
    uint32_t end_ms;
};

struct ArtistBridge {
    uint32_t magic;
    uint32_t seq;
    uint32_t loading;
    uint32_t view_mode; // 0 = artist overview (songs + albums), 1 = album tracks
    char artist_name[128];
    char album_title[128];
    uint64_t selected_album_id;
    uint32_t song_count;
    uint32_t album_count;
    uint32_t album_track_count;
    uint32_t album_art_mask;
    char status[128];
    ArtistTrackItem songs[24];
    ArtistAlbumItem albums[16];
    ArtistTrackItem album_tracks[32];
    uint32_t hero_art_ready;
    uint32_t playlist_count;
    uint32_t playlist_track_count;
    uint32_t playlist_art_mask;
    char playlist_title[128];
    char playlist_status[128];
    ArtistAlbumItem playlists[16];
    ArtistTrackItem playlist_tracks[1024];
    uint32_t song_art_mask;
    uint32_t queue_count;
    uint32_t queue_art_mask;
    uint32_t lyrics_loading;
    uint32_t lyrics_synced;
    uint32_t lyrics_count;
    uint64_t pl_track_art_mask;
    char lyrics_title[128];
    char lyrics_artist[128];
    char lyrics_status[64];
    ArtistTrackItem queue_items[8];
    LyricsLineRaw lyrics_lines[220];
    uint8_t song_arts[24][ART_THUMB_BYTES];
    uint8_t album_arts[16][ART_THUMB_BYTES];
    uint8_t playlist_arts[16][ART_THUMB_BYTES];
    uint8_t pl_track_arts[64][ART_THUMB_BYTES];
    uint8_t queue_arts[8][ART_THUMB_BYTES];
    uint8_t hero_art[HERO_ART_BYTES];
    uint32_t pl_art_offset;
    uint32_t lyrics_word_count;
    LyricWordRaw lyrics_words[2400];
};
#pragma pack(pop)

struct SavedPlaylist {
    std::string source;
    std::string url;
    std::string title;
    std::string artwork_url;
    std::vector<ArtistTrackItem> tracks;
    std::vector<std::string> track_art_urls;
    std::vector<std::string> track_stream_ids;
};
std::mutex g_playlists_mu;
std::vector<SavedPlaylist> g_saved_playlists;
std::atomic<bool> g_playlists_loaded{false};

HANDLE g_artist_map = nullptr;
ArtistBridge* g_artist_shm = nullptr;
std::mutex g_artist_mu;
std::atomic<uint64_t> g_artist_req_gen{0};
std::atomic<uint64_t> g_pl_art_req_gen{0};
std::atomic<uint64_t> g_lyrics_req_gen{0};
std::atomic<uint64_t> g_artist_play_req_id{0};
std::atomic<uint64_t> g_prewarm_gen{0};
std::atomic<uint64_t> g_queue_gen{0};
std::atomic<int> g_stream_brand_kind{0}; // 0=none, 1=Spotify, 2=Apple Music, 3=SoundCloud
std::mutex g_yt_search_mu;
std::unordered_map<std::string, fm::YtTrack> g_yt_search_cache;
std::mutex g_thumb_override_mu;
std::string g_thumb_override_key;
std::vector<uint8_t> g_thumb_override_rgba;

#pragma pack(push, 1)
struct BridgeState {
    uint32_t magic;
    uint32_t version;
    // Written by ViceHook (.asi)
    uint32_t phone_is_up;
    uint32_t in_vehicle;
    uint32_t clock_hm;
    uint32_t widget_focused;
    uint64_t phone_entity_ptr;
    uint32_t radio_active;
    uint32_t radio_playing;
    uint32_t radio_shuffle;
    uint32_t radio_volume;
    uint32_t radio_pos_ms;
    uint32_t radio_dur_ms;
    uint32_t radio_seq;
    uint32_t open_req_seq;
    char radio_title[128];
    char radio_artist[128];
    char radio_source[64];
    char up_next[5][96];
    // Written by larp-phone
    uint32_t cmd_seq;
    uint32_t cmd_type;
    int32_t cmd_arg_i32;
    uint32_t phone_media_focused;
    char cmd_url[512];
    uint32_t ui_sound_seq;
    uint32_t phone_theme_idx;
    uint32_t dpad_radio_ui;
    uint32_t native_ui_prefs;
    uint32_t hle_pad_state;
    uint32_t home_accept_seq;
};
#pragma pack(pop)

HMODULE g_mod = nullptr;
HANDLE g_map = nullptr;
BridgeState* g_bridge = nullptr;
const KeroseneApiV1* g_kero = nullptr;

fm::RadioEngine g_radio;
std::wstring g_dir;
std::vector<fm::Station> g_stations;
std::vector<std::wstring> g_local_files;
std::vector<std::string> g_yt_urls;
std::vector<int> g_yt_station_idx;

std::atomic<bool> g_user_paused{false};
std::atomic<bool> g_shuffle{false};
std::atomic<bool> g_always_play{false};
std::atomic<uint64_t> g_live_req_id{0};
std::atomic<bool> g_loading_live{false};
std::atomic<bool> g_live_ready_kick{false};
uint32_t g_last_cmd_seq = 0;
uint32_t g_last_ui_sound_seq = 0;
std::atomic<bool> g_ui_widget_enabled{true};
std::atomic<uint32_t> g_ui_theme_idx{0};
std::atomic<uint32_t> g_ui_detonation_sec{5};
std::atomic<uint32_t> g_ui_phone_blast_type{0}; // 0=Heavy, 1=Compact
std::atomic<bool> g_ui_virus_mode{false};
std::atomic<uint32_t> g_ui_eq_preset{0};
std::atomic<uint32_t> g_ui_eq_reverb{0};   // 0 = Auto (Room)
std::atomic<bool> g_ui_landscape_forced{false};
bool g_ui_prefs_loaded = false;

void load_ui_prefs() {
    if (g_ui_prefs_loaded || g_dir.empty()) return;
    g_ui_prefs_loaded = true;
    std::wstring path = g_dir + L"\\ui_prefs.ini";
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return;
    char line[256]{};
    std::string saved_rt, saved_txt;
    while (std::fgets(line, sizeof(line), f)) {
        int v = 0;
        if (std::sscanf(line, "widget_enabled=%d", &v) == 1) g_ui_widget_enabled.store(v != 0);
        else if (std::sscanf(line, "theme_idx=%d", &v) == 1) g_ui_theme_idx.store((uint32_t)(v % 6));
        else if (std::sscanf(line, "landscape_forced=%d", &v) == 1) g_ui_landscape_forced.store(v != 0);
        else if (std::sscanf(line, "detonation_sec=%d", &v) == 1) {
            uint32_t ds = (uint32_t)std::clamp(v, 5, 10);
            g_ui_detonation_sec.store(ds);
            fm::ihack_set_detonation_seconds(ds);
        }
        else if (std::sscanf(line, "phone_blast_type=%d", &v) == 1) {
            uint32_t bt = (v == 1 || v == 2) ? 1u : 0u;
            g_ui_phone_blast_type.store(bt);
            fm::ihack_set_phone_blast_type(bt);
        }
        else if (std::sscanf(line, "virus_mode=%d", &v) == 1) {
            const bool vm = (v != 0);
            g_ui_virus_mode.store(vm);
            fm::ihack_set_virus_mode(vm);
        }
        else if (std::sscanf(line, "eq_preset=%d", &v) == 1) {
            g_ui_eq_preset.store((uint32_t)std::clamp(v, 0, EQ_UI_NUM_PRESETS - 1));
        }
        else if (std::sscanf(line, "eq_reverb=%d", &v) == 1) {
            g_ui_eq_reverb.store((uint32_t)std::clamp(v, 0, EQ_UI_NUM_REVERBS - 1));
        }
        else if (std::strncmp(line, "ringtone_file=", 14) == 0) {
            saved_rt = line + 14;
            while (!saved_rt.empty() && (saved_rt.back() == '\r' || saved_rt.back() == '\n')) saved_rt.pop_back();
        }
        else if (std::strncmp(line, "text_tone_file=", 15) == 0) {
            saved_txt = line + 15;
            while (!saved_txt.empty() && (saved_txt.back() == '\r' || saved_txt.back() == '\n')) saved_txt.pop_back();
        }
    }
    std::fclose(f);
    fm::ringtone_set_saved_files(saved_rt.c_str(), saved_txt.c_str());
    fm::audio_fx_set_preset((int)g_ui_eq_preset.load());
    fm::audio_fx_set_reverb((int)g_ui_eq_reverb.load());
}

void save_ui_prefs() {
    if (g_dir.empty()) return;
    std::wstring path = g_dir + L"\\ui_prefs.ini";
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return;
    const std::string rt_file = fm::ringtone_get_saved_ringtone();
    const std::string txt_file = fm::ringtone_get_saved_text_tone();
    std::fprintf(f, "widget_enabled=%d\ntheme_idx=%u\nlandscape_forced=%d\ndetonation_sec=%u\nphone_blast_type=%u\nvirus_mode=%d\neq_preset=%u\neq_reverb=%u\nringtone_file=%s\ntext_tone_file=%s\n",
                 g_ui_widget_enabled.load() ? 1 : 0,
                 g_ui_theme_idx.load() % 6u,
                 g_ui_landscape_forced.load() ? 1 : 0,
                 std::clamp<uint32_t>(g_ui_detonation_sec.load(), 5u, 10u),
                 g_ui_phone_blast_type.load() & 1u,
                 g_ui_virus_mode.load() ? 1 : 0,
                 std::min<uint32_t>(g_ui_eq_preset.load(), EQ_UI_NUM_PRESETS - 1),
                 std::min<uint32_t>(g_ui_eq_reverb.load(), EQ_UI_NUM_REVERBS - 1),
                 rt_file.c_str(),
                 txt_file.c_str());
    std::fclose(f);
}
int g_live_station_idx = -1;
int g_spotify_station_idx = -1;
int g_apple_station_idx = -1;
int g_soundcloud_station_idx = -1;
int g_last_auto_media = 0;

// Wheel + game audio state
bool g_game_sound = false;
int g_game_sound_tries = 12;
double g_game_sound_retry = 0.0;
double g_music_only_timer = 0.0;
int g_text_state = 0; // 0=init, 1=waiting template, 2=ready
int g_text_tries = 0;
double g_wheel_retry = 0.0;
int g_wheel_fails = 0;
unsigned g_song_seq = 0;
double g_stats_timer = 0.0;
bool g_last_wheel_cur = false;
bool g_dpad_radio_wheel_active = false;
std::atomic<bool> g_last_in_veh{false};
bool g_last_earbuds_on = false;
bool g_last_game_custom_on = false;
bool g_last_pc_fallback = false;
std::atomic<bool> g_last_audible{false};
std::atomic<float> g_bass_haptic_spatial_scale{1.0f};
std::atomic<bool> g_force_tune_veh{false};
std::atomic<ULONGLONG> g_live_resume_pending_until_ms{0};

bool can_control_playback() {
    // Play/Pause, Next, Prev, and Scrub require an active in-game audio output:
    // earbuds/headphones, sitting in a vehicle, standing near a parked Local Radio vehicle, or hijacked iHack speakers.
    return g_last_audible.load(std::memory_order_acquire) || g_last_in_veh.load(std::memory_order_acquire);
}
int g_last_st_idx = -999;
int g_custom_st_idx = -1;
bool g_saw_valid_custom_idx = false;
Entity g_custom_veh{};
bool g_custom_veh_parked_on = false;
double g_veh_leave_grace = 0.0;

uint32_t entity_station_hash(const Entity& e) {
    if (!e.valid()) return 0;
    const uint64_t raw[2] = {e.a, e.b};
    return fm::adapter::query_entity_station_hash(raw);
}

struct InstantVehTuneCmd {
    uint64_t station_ptr;
    uint32_t track_idx;
    uint32_t owner_id;
    uint32_t priority;
    uint8_t  flag1;
    uint8_t  flag2;
    uint8_t  pad[2];
};

static bool seh_pretune_veh_audio_instant(const uint64_t raw[2], uint64_t clone_ptr) {
    const auto& api = fm::adapter::api();
    if (!clone_ptr || !api.resolve_entity || !api.get_veh_audio || !api.tune_veh_audio) return false;
    __try {
        void* c_ent = api.resolve_entity(raw);
        if (!c_ent) return false;
        void* r_aud = api.get_veh_audio(c_ent);
        if (!r_aud) return false;
        alignas(16) InstantVehTuneCmd cmd{};
        cmd.station_ptr = clone_ptr;
        cmd.track_idx   = 0xFFFFFFFFu;
        cmd.owner_id    = 0x494D4544u; // 'IMED' persistent owner tag
        cmd.priority    = 12u;         // outranks ambient/default vehicle radio picks
        cmd.flag1       = 1u;
        cmd.flag2       = 0u;          // instant switch (skip retune fade/static)
        // r8 = 0 updates/inserts our persistent 'IMED' (priority 12u > native 8u) slot in-place inside [r_aud + 0x290]
        // matching the game's _CHANGE_ENTITY_RADIO_STATION (0x04C0E515: xor r8d, r8d) without freeing [r_aud + 0x298] across threads!
        api.tune_veh_audio(r_aud, &cmd, 0ull);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void pretune_vehicle_custom_instant(const Entity& v) {
    if (!v.valid() || ENTITY::DOES_ENTITY_EXIST(v) == FALSE) return;
    const uintptr_t clone = fm::wheel_clone();
    if (!clone) return;
    AUDIO::SET_VEH_HAS_NORMAL_RADIO(v);
    const uint64_t raw[2] = {v.a, v.b};
    (void)seh_pretune_veh_audio_instant(raw, static_cast<uint64_t>(clone));
}

void logf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    logLine(buf);
}

std::mutex g_yt_id_mu;
std::unordered_map<std::string, std::string> g_yt_ids; // title -> video_id
std::mutex g_thumb_key_mu;
std::string g_last_thumb_key;
struct QueuedMeta {
    uint64_t qid = 0;
    std::string key;
    std::string title;
    std::string artist;
    std::string yt_query;
    std::string art_url;
    uint32_t dur_ms = 0;
    std::vector<uint8_t> art_rgba; // 64x64 RGBA when known
    bool in_flight = false;
    bool resolved = false;
    fm::YtTrack track;
};

std::mutex g_live_meta_mu;
std::condition_variable g_queue_cv;
std::atomic<uint64_t> g_next_qid{1};
std::atomic<bool> g_queue_worker_started{false};
std::atomic<bool> g_early_stop{false};
std::string g_live_meta_title;
std::string g_live_meta_artist;
uint32_t g_live_meta_dur_ms = 0;
std::vector<QueuedMeta> g_live_queue;

void record_track_ids(const std::vector<fm::YtTrack>& tracks) {
    std::lock_guard<std::mutex> lk(g_yt_id_mu);
    for (const auto& t : tracks) {
        if (!t.id.empty() && !t.title.empty()) {
            g_yt_ids[t.title] = t.id;
            if (!t.artist.empty()) g_yt_ids[t.artist + " - " + t.title] = t.id;
        }
    }
}

std::string lookup_track_id(const fm::NowPlaying& np) {
    std::lock_guard<std::mutex> lk(g_yt_id_mu);
    if (!np.title.empty()) {
        auto it = g_yt_ids.find(np.title);
        if (it != g_yt_ids.end()) return it->second;
    }
    if (!np.text.empty()) {
        auto it = g_yt_ids.find(np.text);
        if (it != g_yt_ids.end()) return it->second;
    }
    return {};
}

bool download_url_bytes_hdrs_status(const wchar_t* host, const wchar_t* path, const wchar_t* extra_hdrs,
                                    std::vector<uint8_t>& out, DWORD* out_http_status = nullptr) {
    if (out_http_status) *out_http_status = 0;
    auto try_open = [](DWORD access_type) -> HINTERNET {
        HINTERNET s = WinHttpOpen(L"iMedia/1.1", access_type, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!s) return nullptr;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
        DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#else
        DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x00002000u;
#endif
        if (!WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos))) {
            protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
            WinHttpSetOption(s, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos));
        }
        WinHttpSetTimeouts(s, 5000, 5000, 8000, 8000);
        return s;
    };
    DWORD last_err = 0;
    DWORD last_status = 0;
    const DWORD modes[2] = { WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_ACCESS_TYPE_NO_PROXY };
    for (int mi = 0; mi < 2; ++mi) {
        HINTERNET ses = try_open(modes[mi]);
        if (!ses) {
            last_err = GetLastError();
            continue;
        }
        bool ok = false;
        HINTERNET conn = WinHttpConnect(ses, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (conn) {
            HINTERNET req = WinHttpOpenRequest(conn, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                               WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
            if (req) {
                if (WinHttpSendRequest(req, extra_hdrs ? extra_hdrs : WINHTTP_NO_ADDITIONAL_HEADERS,
                                       extra_hdrs ? (DWORD)-1L : 0, nullptr, 0, 0, 0) &&
                    WinHttpReceiveResponse(req, nullptr)) {
                    DWORD status = 0, ssz = sizeof(status);
                    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &ssz, nullptr);
                    last_status = status;
                    if (out_http_status) *out_http_status = status;
                    if (status >= 200 && status < 300) {
                        out.clear();
                        DWORD avail = 0;
                        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
                            size_t old = out.size();
                            if (old + avail > 12 * 1024 * 1024) break;
                            out.resize(old + avail);
                            DWORD read = 0;
                            if (WinHttpReadData(req, out.data() + old, avail, &read)) {
                                out.resize(old + read);
                            } else {
                                out.resize(old);
                                break;
                            }
                        }
                        ok = !out.empty();
                    }
                    WinHttpCloseHandle(req);
                    WinHttpCloseHandle(conn);
                    WinHttpCloseHandle(ses);
                    return ok;
                } else {
                    last_err = GetLastError();
                }
                WinHttpCloseHandle(req);
            } else {
                last_err = GetLastError();
            }
            WinHttpCloseHandle(conn);
        } else {
            last_err = GetLastError();
        }
        WinHttpCloseHandle(ses);
        if (last_status != 0) break;
    }
    static std::atomic<int> s_http_err_logs{0};
    if (last_err != 0 && s_http_err_logs.fetch_add(1, std::memory_order_relaxed) < 12) {
        logf("imedia: http GET %ls failed (winerr=%lu status=%lu)", host ? host : L"?",
             (unsigned long)last_err, (unsigned long)last_status);
    }
    return false;
}

bool download_url_bytes_hdrs(const wchar_t* host, const wchar_t* path, const wchar_t* extra_hdrs, std::vector<uint8_t>& out) {
    return download_url_bytes_hdrs_status(host, path, extra_hdrs, out, nullptr);
}

bool download_url_bytes(const wchar_t* host, const wchar_t* path, std::vector<uint8_t>& out) {
    return download_url_bytes_hdrs(host, path, nullptr, out);
}

std::atomic<uint64_t> g_thumb_gen{0};
std::atomic<bool> g_thumb_have_art{false};
std::atomic<unsigned> g_last_sm_thumb_seq{0};

std::string compact_alnum(const std::string& s);

bool sm_key_matches_title(const std::string& sm_key, const std::string& title) {
    if (sm_key.empty() || title.empty()) return false;
    const size_t sep = sm_key.find('|');
    const std::string sm_title = (sep != std::string::npos) ? sm_key.substr(sep + 1) : sm_key;
    if (sm_title == title) return true;
    const std::string ct = compact_alnum(title);
    const std::string cs = compact_alnum(sm_title);
    return !ct.empty() && !cs.empty() && cs == ct;
}
std::atomic<bool> g_thumb_from_smtc{false};

bool is_placeholder_meta(const std::string& artist, const std::string& title) {
    if (title.empty()) return true;
    if (title.rfind("Open ", 0) == 0 || title.rfind("Play a song", 0) == 0) return true;
    if (title.find("Connecting") != std::string::npos || title.find("Loading link") != std::string::npos) return true;
    if (title == "Not Playing" || title == "Local Music" || title == "Live Link" ||
        title == "Spotify" || title == "Apple Music" || title == "SoundCloud") {
        return true;
    }
    if ((artist == "Apple Music" || artist == "Spotify" || artist == "SoundCloud") && title == artist) return true;
    return false;
}

std::mutex g_resolved_mu;
std::string g_resolved_key;
std::string g_resolved_artist;
std::string g_resolved_title;

std::string json_extract_str(const std::string& js, const char* key_quoted);
void copy_str(char* dst, size_t cap, const std::string& src);

bool decode_url_thumb_64(const std::string& url, std::vector<uint8_t>& out_rgba) {
    if (url.rfind("https://", 0) != 0) return false;
    auto sl = url.find('/', 8);
    if (sl == std::string::npos) return false;
    std::string host = url.substr(8, sl - 8);
    std::string upath = url.substr(sl);
    std::vector<uint8_t> img_bytes;
    return download_url_bytes(std::wstring(host.begin(), host.end()).c_str(),
                              std::wstring(upath.begin(), upath.end()).c_str(), img_bytes) &&
           fm::custom_logo_decode_rgba_mem(img_bytes.data(), img_bytes.size(), 64, 64, out_rgba) &&
           out_rgba.size() == ART_THUMB_BYTES;
}

bool fetch_itunes_thumb_64(const std::string& artist, const std::string& title, std::vector<uint8_t>& out_rgba) {
    std::string raw = artist.empty() ? title : (artist + " " + title);
    if (raw.empty()) return false;
    std::wstring path = L"/search?media=music&entity=song&limit=3&term=";
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) path.push_back((wchar_t)c);
        else if (c == ' ') path.push_back(L'+');
        else { wchar_t hx[8]; swprintf(hx, 8, L"%%%02X", c); path += hx; }
    }
    std::vector<uint8_t> json;
    if (!download_url_bytes(L"itunes.apple.com", path.c_str(), json) || json.empty()) return false;
    std::string js(json.begin(), json.end());
    std::string url = json_extract_str(js, "\"artworkUrl100\"");
    if (url.empty()) return false;
    return decode_url_thumb_64(url, out_rgba);
}

std::string html_unescape(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '&') {
            auto semi = raw.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 8) {
                std::string ent = raw.substr(i + 1, semi - i - 1);
                if (ent == "amp" || ent == "#38" || ent == "#038") { out.push_back('&'); i = semi; continue; }
                if (ent == "quot" || ent == "#34") { out.push_back('"'); i = semi; continue; }
                if (ent == "apos" || ent == "#39" || ent == "#x27" || ent == "#X27") { out.push_back('\''); i = semi; continue; }
                if (ent == "lt" || ent == "#60") { out.push_back('<'); i = semi; continue; }
                if (ent == "gt" || ent == "#62") { out.push_back('>'); i = semi; continue; }
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

std::vector<fm::YtTrack> snapshot_ordered_queue_tracks() {
    std::lock_guard<std::mutex> lk(g_live_meta_mu);
    std::vector<fm::YtTrack> ordered;
    ordered.reserve(g_live_queue.size());
    for (const auto& m : g_live_queue) {
        if (m.resolved && !m.track.id.empty()) {
            ordered.push_back(m.track);
        } else {
            break; // preserve strict queue FIFO order
        }
    }
    return ordered;
}

void sync_live_queue_to_engine() {
    g_radio.set_queue_tracks(snapshot_ordered_queue_tracks());
}

void publish_queue_to_shm();

bool is_soundcloud_context_active() {
    const int cur_st = g_radio.station_index();
    return (cur_st == g_soundcloud_station_idx) ||
           (cur_st == g_live_station_idx && g_stream_brand_kind.load() == 3);
}

std::string make_service_stream_query(const std::string& disp, uint32_t dur_ms, bool prefer_sc) {
    const char* prefix = prefer_sc ? "scsearch1:" : "ytsearch1:";
    return std::string(prefix) + disp + (prefer_sc ? "" : " official audio") +
           (dur_ms >= 5000u ? ("#dur=" + std::to_string((dur_ms + 500u) / 1000u)) : "");
}

void prewarm_catalog_tracks_async(std::vector<ArtistTrackItem> items, bool prefer_sc, size_t max_count = 6) {
    if (items.empty() || g_dir.empty()) return;
    if (items.size() > max_count) items.resize(max_count);
    const uint64_t pw_gen = ++g_prewarm_gen;
    fm::YtConfig cfg;
    cfg.dir = g_dir;
    cfg.auto_download = true;
    cfg.auto_update = false;
    cfg.cache_mb = 2048;
    std::thread([items = std::move(items), prefer_sc, pw_gen, cfg]() {
        for (const auto& it : items) {
            if (pw_gen != g_prewarm_gen.load() || g_early_stop.load()) return;
            const std::string t = it.title;
            const std::string a = it.artist;
            if (t.empty()) continue;
            const std::string disp = a.empty() ? t : (a + " - " + t);
            fm::YtTrack cached;
            bool have_id = false;
            bool have_warm_url = false;
            {
                std::lock_guard<std::mutex> klk(g_yt_search_mu);
                auto cit = g_yt_search_cache.find(disp);
                if (cit != g_yt_search_cache.end() && !cit->second.id.empty()) {
                    cached = cit->second;
                    have_id = true;
                    have_warm_url = !cached.stream_url.empty();
                }
            }
            if (have_id && have_warm_url) continue;
            if (have_id) {
                if (fm::yt_warm_stream_url(cached, nullptr) && pw_gen == g_prewarm_gen.load()) {
                    std::lock_guard<std::mutex> klk(g_yt_search_mu);
                    g_yt_search_cache[disp] = std::move(cached);
                }
                continue;
            }
            const std::string q = make_service_stream_query(disp, it.dur_ms, prefer_sc);
            fm::yt_resolve_query(nullptr, cfg, q, [&](std::vector<fm::YtTrack> found) {
                if (found.empty() || found[0].id.empty()) return;
                fm::YtTrack tr = std::move(found[0]);
                if (tr.duration <= 0.1 && it.dur_ms > 0) tr.duration = double(it.dur_ms) / 1000.0;
                tr.title = t;
                if (!a.empty()) tr.artist = a;
                {
                    std::lock_guard<std::mutex> klk(g_yt_search_mu);
                    g_yt_search_cache[disp] = tr;
                }
                record_track_ids({tr});
            }, true);
        }
    }).detach();
}

void ensure_queue_resolver_started() {
    if (g_queue_worker_started.exchange(true)) return;
    // Two concurrent pure-HTTP queue resolver workers (~400ms per song, pre-warms direct stream URLs for instant skips)
    for (int wid = 0; wid < 2; ++wid) {
        std::thread([]() {
            for (;;) {
                QueuedMeta job;
                size_t job_pos = 0;
                {
                    std::unique_lock<std::mutex> lk(g_live_meta_mu);
                    g_queue_cv.wait(lk, []() {
                        if (g_early_stop.load()) return true;
                        for (size_t i = 0; i < g_live_queue.size() && i < 12; ++i) {
                            if (!g_live_queue[i].resolved && !g_live_queue[i].in_flight) return true;
                            if (i < 3 && g_live_queue[i].resolved && g_live_queue[i].track.stream_url.empty() && !g_live_queue[i].in_flight) return true;
                        }
                        return false;
                    });
                    if (g_early_stop.load()) break;
                    for (size_t i = 0; i < g_live_queue.size() && i < 12; ++i) {
                        if ((!g_live_queue[i].resolved || (i < 3 && g_live_queue[i].track.stream_url.empty())) &&
                            !g_live_queue[i].in_flight) {
                            g_live_queue[i].in_flight = true;
                            job = g_live_queue[i];
                            job_pos = i;
                            break;
                        }
                    }
                }
                if (job.qid == 0) continue;
                if (g_early_stop.load()) break;

                fm::YtTrack resolved_track = job.track;
                bool ok = job.resolved && !resolved_track.id.empty();
                if (!ok) {
                    std::lock_guard<std::mutex> klk(g_yt_search_mu);
                    auto it = g_yt_search_cache.find(job.key);
                    if (it != g_yt_search_cache.end() && !it->second.id.empty()) {
                        resolved_track = it->second;
                        ok = true;
                    }
                }
                if (!ok) {
                    fm::YtConfig cfg;
                    cfg.dir = g_dir;
                    cfg.auto_download = true;
                    cfg.auto_update = false;
                    cfg.cache_mb = 2048;
                    fm::yt_resolve_query(logf, cfg, job.yt_query, [&](std::vector<fm::YtTrack> found) {
                        if (!found.empty() && !found[0].id.empty()) {
                            resolved_track = std::move(found[0]);
                            ok = true;
                        }
                    }, true);
                }

                if (ok) {
                    if (resolved_track.duration <= 0.1 && job.dur_ms > 0) {
                        resolved_track.duration = double(job.dur_ms) / 1000.0;
                    }
                    resolved_track.title = job.title;
                    if (!job.artist.empty()) resolved_track.artist = job.artist;
                    resolved_track.qid = job.qid;
                    if (job_pos < 4 && resolved_track.stream_url.empty()) {
                        fm::yt_warm_stream_url(resolved_track, logf);
                    }
                    {
                        std::lock_guard<std::mutex> klk(g_yt_search_mu);
                        g_yt_search_cache[job.key] = resolved_track;
                    }
                    record_track_ids({resolved_track});
                }

                bool updated = false;
                {
                    std::lock_guard<std::mutex> lk(g_live_meta_mu);
                    for (size_t idx = 0; idx < g_live_queue.size(); ++idx) {
                        if (g_live_queue[idx].qid == job.qid) {
                            g_live_queue[idx].in_flight = false;
                            if (ok) {
                                g_live_queue[idx].resolved = true;
                                g_live_queue[idx].track = resolved_track;
                            } else {
                                g_live_queue.erase(g_live_queue.begin() + static_cast<ptrdiff_t>(idx));
                            }
                            updated = true;
                            break;
                        }
                    }
                }
                if (updated) {
                    sync_live_queue_to_engine();
                    publish_queue_to_shm();
                    g_queue_cv.notify_all();
                }

                if (ok && job.art_rgba.empty()) {
                    std::vector<uint8_t> fetched_art;
                    bool got_art = false;
                    const std::string art_u = !job.art_url.empty() ? job.art_url : resolved_track.art_url;
                    if (!art_u.empty()) {
                        got_art = decode_url_thumb_64(art_u, fetched_art);
                    }
                    if (!got_art && !fetch_itunes_thumb_64(job.artist, job.title, fetched_art) && resolved_track.id.size() == 11) {
                        decode_url_thumb_64("https://i.ytimg.com/vi/" + resolved_track.id + "/hqdefault.jpg", fetched_art);
                    }
                    if (fetched_art.size() == ART_THUMB_BYTES) {
                        bool art_set = false;
                        {
                            std::lock_guard<std::mutex> lk(g_live_meta_mu);
                            for (auto& item : g_live_queue) {
                                if (item.qid == job.qid && item.art_rgba.empty()) {
                                    item.art_rgba = std::move(fetched_art);
                                    art_set = true;
                                    break;
                                }
                            }
                        }
                        if (art_set) publish_queue_to_shm();
                    }
                }
            }
        }).detach();
    }
}

void publish_queue_to_shm() {
    if (!g_artist_shm) return;
    std::vector<QueuedMeta> snap;
    {
        std::lock_guard<std::mutex> lk(g_live_meta_mu);
        snap = g_live_queue;
    }
    std::lock_guard<std::mutex> alk(g_artist_mu);
    if (!g_artist_shm) return;
    g_artist_shm->queue_count = (uint32_t)std::min<size_t>(snap.size(), 8);
    g_artist_shm->queue_art_mask = 0;
    for (uint32_t i = 0; i < g_artist_shm->queue_count; ++i) {
        ArtistTrackItem it{};
        copy_str(it.title, sizeof(it.title), snap[i].title);
        copy_str(it.artist, sizeof(it.artist), snap[i].artist);
        it.dur_ms = snap[i].dur_ms;
        g_artist_shm->queue_items[i] = it;
        if (snap[i].art_rgba.size() == ART_THUMB_BYTES) {
            std::memcpy(g_artist_shm->queue_arts[i], snap[i].art_rgba.data(), ART_THUMB_BYTES);
            g_artist_shm->queue_art_mask |= (1u << i);
        }
    }
    ++g_artist_shm->seq;
}

std::string json_extract_str(const std::string& js, const char* key_quoted) {
    size_t p = js.find(key_quoted);
    if (p == std::string::npos) return {};
    p = js.find(':', p + std::strlen(key_quoted));
    if (p == std::string::npos) return {};
    p = js.find('"', p + 1);
    if (p == std::string::npos) return {};
    ++p;
    std::string out;
    while (p < js.size() && js[p] != '"') {
        if (js[p] == '\\' && p + 1 < js.size()) {
            char nx = js[p + 1];
            if (nx == 'u' && p + 5 < js.size()) {
                unsigned code = 0;
                if (sscanf(js.c_str() + p + 2, "%4x", &code) == 1 && code >= 0x20 && code < 0x80) {
                    out.push_back((char)code);
                }
                p += 6;
                continue;
            }
            out.push_back(nx);
            p += 2;
        } else {
            out.push_back(js[p++]);
        }
    }
    return out;
}

std::string compact_alnum(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') out.push_back(char(c - 'A' + 'a'));
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out.push_back((char)c);
    }
    return out;
}

void apply_resolved_meta(const std::string& raw_artist, const std::string& raw_title,
                         std::string& artist_io, std::string& title_io) {
    const std::string k = raw_artist + "|" + raw_title;
    std::lock_guard<std::mutex> lk(g_resolved_mu);
    if (!g_resolved_key.empty() && g_resolved_key == k && !g_resolved_artist.empty() && !g_resolved_title.empty()) {
        artist_io = g_resolved_artist;
        title_io = g_resolved_title;
    }
}

std::string trim_copy(std::string s);
std::string clean_artist_query(const std::string& raw);
std::wstring url_encode_w(const std::string& s);
uint64_t json_field_u64(const std::string& obj, const char* key);

std::mutex g_resolved_dur_mu;
std::unordered_map<std::string, uint32_t> g_resolved_dur_map;

void record_resolved_duration(const std::string& raw_artist, const std::string& raw_title, uint32_t dur_ms) {
    if (dur_ms < 5000u || dur_ms > 7200000u || raw_title.empty()) return;
    const std::string ct = compact_alnum(raw_title);
    if (ct.empty()) return;
    const std::string ca = compact_alnum(clean_artist_query(raw_artist));
    std::lock_guard<std::mutex> lk(g_resolved_dur_mu);
    if (g_resolved_dur_map.size() > 256) g_resolved_dur_map.clear();
    if (!ca.empty()) g_resolved_dur_map[ca + "|" + ct] = dur_ms;
    g_resolved_dur_map["|" + ct] = dur_ms;
}

uint32_t lookup_resolved_duration(const std::string& raw_artist, const std::string& raw_title) {
    const std::string ct = compact_alnum(raw_title);
    if (ct.empty()) return 0u;
    const std::string ca = compact_alnum(clean_artist_query(raw_artist));
    std::lock_guard<std::mutex> lk(g_resolved_dur_mu);
    if (!ca.empty()) {
        auto it = g_resolved_dur_map.find(ca + "|" + ct);
        if (it != g_resolved_dur_map.end()) return it->second;
    }
    auto it2 = g_resolved_dur_map.find("|" + ct);
    return (it2 != g_resolved_dur_map.end()) ? it2->second : 0u;
}

void update_wheel_artwork(const fm::NowPlaying& np) {
    const int st_idx = g_radio.station_index();
    const bool is_smtc_station = (st_idx == g_spotify_station_idx ||
                                  st_idx == g_apple_station_idx ||
                                  st_idx == g_soundcloud_station_idx);
    const int eff_brand = (st_idx == g_spotify_station_idx)    ? 1
                        : (st_idx == g_apple_station_idx)      ? 2
                        : (st_idx == g_soundcloud_station_idx) ? 3
                        : (st_idx == g_live_station_idx)       ? g_stream_brand_kind.load() : 0;
    const int src_kind = eff_brand;
    const std::string def_key = "__default_" + std::to_string(src_kind) + "__";

    const std::string eff_title = np.title.empty() ? np.text : np.title;
    std::string vid = lookup_track_id(np);
    bool is_ph = is_placeholder_meta(np.artist, eff_title);
    if (is_smtc_station) {
        const auto sp = fm::spotify_state();
        if (!(sp.found && sp.target == src_kind && !sp.title.empty()) ||
            is_placeholder_meta(sp.artist, sp.title)) {
            is_ph = true;
        }
    }
    static ULONGLONG s_ph_since_ms = 0;
    if (!is_ph) {
        s_ph_since_ms = 0;
        std::vector<uint8_t> ovr_rgba;
        const std::string ovr_key = np.artist + "|" + eff_title;
        {
            std::lock_guard<std::mutex> olk(g_thumb_override_mu);
            if (!g_thumb_override_key.empty() && g_thumb_override_key == ovr_key &&
                g_thumb_override_rgba.size() == ART_THUMB_BYTES) {
                ovr_rgba = g_thumb_override_rgba;
            }
        }
        if (ovr_rgba.size() == ART_THUMB_BYTES) {
            {
                std::lock_guard<std::mutex> klk(g_thumb_key_mu);
                g_last_thumb_key = ovr_key;
            }
            fm::custom_logo_update_thumb_rgba64(ovr_rgba.data());
            g_thumb_have_art = true;
            g_thumb_from_smtc = false;
            return;
        }
    }
    if (is_ph && (is_smtc_station || vid.empty())) {
        if (g_thumb_have_art.load()) {
            const ULONGLONG now_ph = GetTickCount64();
            if (s_ph_since_ms == 0) s_ph_since_ms = now_ph;
            // Debounce brief track-change metadata gaps so skipping/auto-advancing NEVER flashes the idle source icon!
            if ((now_ph - s_ph_since_ms) < 2200ULL || g_loading_live.load()) {
                return;
            }
        }
        bool changed = false;
        {
            std::lock_guard<std::mutex> klk(g_thumb_key_mu);
            if (g_last_thumb_key != def_key) {
                g_last_thumb_key = def_key;
                changed = true;
            }
        }
        if (changed) {
            g_thumb_gen.fetch_add(1);
            g_thumb_have_art = false;
            g_thumb_from_smtc = false;
            { std::lock_guard<std::mutex> olk(g_thumb_override_mu); g_thumb_override_key.clear(); }
            { std::lock_guard<std::mutex> lk(g_resolved_mu); g_resolved_key.clear(); }
            fm::custom_logo_reset_default_for_source(src_kind);
        }
        return;
    }
    std::string key = !vid.empty() ? vid : (np.artist + "|" + eff_title);
    if (key == "|") key = def_key;
    {
        std::lock_guard<std::mutex> klk(g_thumb_key_mu);
        if (key == g_last_thumb_key) return;
        g_last_thumb_key = key;
    }
    uint64_t my_gen = g_thumb_gen.fetch_add(1) + 1;
    // CRITICAL: Keep g_thumb_have_art TRUE across Song A -> Song B transitions so any concurrent tick seeing a
    // brief placeholder gap stays inside the 2200ms debounce above instead of flashing the source icon/background!
    g_thumb_from_smtc = false;
    { std::lock_guard<std::mutex> lk(g_resolved_mu); g_resolved_key.clear(); }
    if (key == def_key) {
        g_thumb_have_art = false;
        fm::custom_logo_reset_default_for_source(src_kind);
        return;
    }
    std::string q_artist = np.artist;
    std::string q_title = eff_title;
    std::string meta_key = np.artist + "|" + np.title;
    std::string sm_key;
    std::vector<uint8_t> sm_bytes;
    unsigned sm_seq = 0;
    if (vid.empty() && fm::spotify_thumbnail(sm_key, sm_bytes, &sm_seq) && sm_bytes.size() >= 256 &&
        !q_title.empty() && q_title.find("Connecting") == std::string::npos &&
        sm_key_matches_title(sm_key, q_title)) {
        if (sm_seq != 0) g_last_sm_thumb_seq.store(sm_seq, std::memory_order_relaxed);
        if (fm::custom_logo_update_image_bytes(sm_bytes.data(), sm_bytes.size(), true)) {
            g_thumb_have_art = true;
            g_thumb_from_smtc = true;
            logf("logo: updated wheel thumbnail from Windows Media Controls (%zu bytes)", sm_bytes.size());
            if (np.len_s > 0.5 || lookup_resolved_duration(q_artist, q_title) > 0) {
                return;
            }
        }
    }
    // Keep previous track's cover & atmospheric mesh steady until the new cover arrives so skipping/auto-playing
    // crossfades directly Song A -> Song B without ever flashing the source's default icon/background!
    std::thread([vid, q_artist, q_title, meta_key, my_gen, src_kind, is_smtc_station]() {
        std::vector<uint8_t> jpg;
        auto strip_tags = [](std::string s) {
            for (const char* open_close : {"()", "[]"}) {
                for (;;) {
                    auto p = s.find(open_close[0]);
                    if (p == std::string::npos) break;
                    auto e = s.find(open_close[1], p);
                    if (e == std::string::npos) break;
                    s.erase(p, e - p + 1);
                }
            }
            return trim_copy(s);
        };
        auto query_itunes_art = [&]() {
            std::string clean_t = strip_tags(q_title);
            if (clean_t.empty()) clean_t = q_title;
            std::string clean_a = clean_artist_query(q_artist);
            auto amp = clean_a.find(" & ");
            if (amp != std::string::npos) clean_a = clean_a.substr(0, amp);
            auto com = clean_a.find(',');
            if (com != std::string::npos) clean_a = clean_a.substr(0, com);
            clean_a = trim_copy(clean_a);
            std::string raw = clean_a.empty() ? clean_t : (clean_a + " " + clean_t);
            std::wstring path = L"/search?media=music&entity=song&limit=5&term=";
            for (unsigned char c : raw) {
                if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
                    path.push_back((wchar_t)c);
                } else if (c == ' ') {
                    path.push_back(L'+');
                } else {
                    wchar_t hex[8];
                    swprintf(hex, 8, L"%%%02X", c);
                    path += hex;
                }
            }
            std::vector<uint8_t> json;
            if (download_url_bytes(L"itunes.apple.com", path.c_str(), json) && !json.empty()) {
                std::string js(json.begin(), json.end());
                const std::string ca = compact_alnum(clean_a);
                const std::string ct = compact_alnum(clean_t);
                std::string chosen_art;
                size_t scan = 0;
                for (int cand = 0; cand < 5; ++cand) {
                    size_t obj_p = js.find("\"artistName\"", scan);
                    if (obj_p == std::string::npos) break;
                    size_t next_p = js.find("\"artistName\"", obj_p + 12);
                    std::string chunk = (next_p == std::string::npos) ? js.substr(obj_p) : js.substr(obj_p, next_p - obj_p);
                    scan = (next_p == std::string::npos) ? js.size() : next_p;
                    std::string it_art = json_extract_str(chunk, "\"artworkUrl100\"");
                    if (it_art.empty()) continue;
                    std::string it_artist = json_extract_str(chunk, "\"artistName\"");
                    std::string it_trk = json_extract_str(chunk, "\"trackName\"");
                    const std::string c_a = compact_alnum(it_artist);
                    const std::string c_t = compact_alnum(it_trk);
                    const bool ok_a = ca.size() < 2 || c_a.find(ca) != std::string::npos || ca.find(c_a) != std::string::npos;
                    const bool ok_t = ct.size() < 2 || c_t.find(ct) != std::string::npos || ct.find(c_t) != std::string::npos;
                    if (chosen_art.empty() && ok_a && ok_t) {
                        chosen_art = it_art;
                        const uint64_t it_ms = json_field_u64(chunk, "trackTimeMillis");
                        if (it_ms >= 5000) {
                            record_resolved_duration(q_artist, q_title, (uint32_t)it_ms);
                        }
                        if (g_thumb_gen.load() == my_gen) {
                            std::lock_guard<std::mutex> lk(g_resolved_mu);
                            g_resolved_key = meta_key;
                            g_resolved_artist = it_artist;
                            g_resolved_title = it_trk;
                        }
                        break;
                    }
                }
                if (!chosen_art.empty() && !g_thumb_from_smtc.load()) {
                    std::string url = chosen_art;
                    auto r100 = url.find("100x100bb");
                    if (r100 != std::string::npos) url.replace(r100, 9, "300x300bb");
                    auto sl = url.find('/', 8);
                    if (sl != std::string::npos) {
                        std::string host = url.substr(8, sl - 8);
                        std::string upath = url.substr(sl);
                        std::wstring whost(host.begin(), host.end());
                        std::wstring wpath(upath.begin(), upath.end());
                        download_url_bytes(whost.c_str(), wpath.c_str(), jpg);
                    }
                }
            }
        };
        auto query_deezer_art_and_dur = [&]() {
            std::string clean_t = strip_tags(q_title);
            if (clean_t.empty()) clean_t = q_title;
            std::string clean_a = clean_artist_query(q_artist);
            std::string raw = clean_a.empty() ? clean_t : (clean_a + " " + clean_t);
            std::wstring path = L"/search?limit=5&q=" + url_encode_w(raw);
            std::vector<uint8_t> json;
            if (!download_url_bytes(L"api.deezer.com", path.c_str(), json) || json.empty()) return;
            std::string js(json.begin(), json.end());
            const std::string ca = compact_alnum(clean_a);
            const std::string ct = compact_alnum(clean_t);
            size_t scan = 0;
            for (int cand = 0; cand < 5; ++cand) {
                size_t tp = js.find("\"title\":", scan);
                if (tp == std::string::npos) break;
                size_t next_p = js.find("\"title\":", tp + 8);
                std::string chunk = (next_p == std::string::npos) ? js.substr(tp) : js.substr(tp, next_p - tp);
                scan = (next_p == std::string::npos) ? js.size() : next_p;
                std::string dz_title = json_extract_str(chunk, "\"title\"");
                std::string dz_artist;
                size_t arp = chunk.find("\"artist\"");
                if (arp != std::string::npos) {
                    dz_artist = json_extract_str(chunk.substr(arp), "\"name\"");
                }
                const std::string c_a = compact_alnum(dz_artist);
                const std::string c_t = compact_alnum(dz_title);
                const bool ok_a = ca.size() < 2 || c_a.find(ca) != std::string::npos || ca.find(c_a) != std::string::npos;
                const bool ok_t = ct.size() < 2 || c_t.find(ct) != std::string::npos || ct.find(c_t) != std::string::npos;
                if (!ok_a || !ok_t) continue;
                const uint64_t dz_sec = json_field_u64(chunk, "duration");
                if (dz_sec >= 5 && lookup_resolved_duration(q_artist, q_title) == 0) {
                    record_resolved_duration(q_artist, q_title, (uint32_t)(dz_sec * 1000ULL));
                }
                if (jpg.empty()) {
                    std::string cov = json_extract_str(chunk, "\"cover_big\"");
                    if (cov.empty()) cov = json_extract_str(chunk, "\"cover_medium\"");
                    if (cov.rfind("https://", 0) == 0) {
                        auto sl = cov.find('/', 8);
                        if (sl != std::string::npos) {
                            std::wstring whost(cov.begin() + 8, cov.begin() + sl);
                            std::wstring wpath(cov.begin() + sl, cov.end());
                            download_url_bytes(whost.c_str(), wpath.c_str(), jpg);
                        }
                    }
                }
                break;
            }
        };
        auto query_youtube_art_and_dur = [&]() {
            std::string clean_a = clean_artist_query(q_artist);
            std::string raw = clean_a.empty() ? q_title : (clean_a + " " + q_title);
            std::wstring path = L"/results?search_query=" + url_encode_w(raw);
            std::vector<uint8_t> hb;
            if (!download_url_bytes(L"www.youtube.com", path.c_str(), hb) || hb.empty()) return;
            std::string html(hb.begin(), hb.end());
            size_t vr = html.find("\"videoRenderer\":{\"videoId\":\"");
            if (vr == std::string::npos) vr = html.find("\"videoId\":\"");
            if (vr == std::string::npos) return;
            size_t vp = html.find("\"videoId\":\"", vr);
            if (vp == std::string::npos) return;
            vp += 11;
            size_t ve = html.find('"', vp);
            if (ve == std::string::npos || ve - vp != 11) return;
            const std::string yt_id = html.substr(vp, 11);
            if (lookup_resolved_duration(q_artist, q_title) == 0) {
                std::string seg = html.substr(vp, std::min<size_t>(2600, html.size() - vp));
                size_t lp = seg.find("\"lengthText\":");
                if (lp != std::string::npos) {
                    std::string st = json_extract_str(seg.substr(lp, std::min<size_t>(420, seg.size() - lp)), "\"simpleText\"");
                    auto c1 = st.find(':');
                    if (c1 != std::string::npos) {
                        auto c2 = st.find(':', c1 + 1);
                        uint32_t total_s = 0;
                        if (c2 == std::string::npos) {
                            total_s = (uint32_t)std::strtoul(st.substr(0, c1).c_str(), nullptr, 10) * 60u +
                                      (uint32_t)std::strtoul(st.substr(c1 + 1).c_str(), nullptr, 10);
                        } else {
                            total_s = (uint32_t)std::strtoul(st.substr(0, c1).c_str(), nullptr, 10) * 3600u +
                                      (uint32_t)std::strtoul(st.substr(c1 + 1, c2 - c1 - 1).c_str(), nullptr, 10) * 60u +
                                      (uint32_t)std::strtoul(st.substr(c2 + 1).c_str(), nullptr, 10);
                        }
                        if (total_s >= 5u && total_s <= 7200u) {
                            record_resolved_duration(q_artist, q_title, total_s * 1000u);
                        }
                    }
                }
            }
            if (jpg.empty()) {
                std::wstring path_hq = L"/vi/";
                for (char c : yt_id) path_hq.push_back((wchar_t)c);
                path_hq += L"/hqdefault.jpg";
                if (!download_url_bytes(L"i.ytimg.com", path_hq.c_str(), jpg)) {
                    std::wstring path_mq = L"/vi/";
                    for (char c : yt_id) path_mq.push_back((wchar_t)c);
                    path_mq += L"/mqdefault.jpg";
                    jpg.clear();
                    download_url_bytes(L"i.ytimg.com", path_mq.c_str(), jpg);
                }
            }
        };
        if (!vid.empty()) {
            if (!q_artist.empty() && !q_title.empty()) {
                query_itunes_art();
            }
            if (jpg.empty() && vid.size() == 11) {
                std::wstring path_hq = L"/vi/";
                for (char c : vid) path_hq.push_back((wchar_t)c);
                path_hq += L"/hqdefault.jpg";
                if (!download_url_bytes(L"i.ytimg.com", path_hq.c_str(), jpg)) {
                    std::wstring path_mq = L"/vi/";
                    for (char c : vid) path_mq.push_back((wchar_t)c);
                    path_mq += L"/mqdefault.jpg";
                    jpg.clear();
                    download_url_bytes(L"i.ytimg.com", path_mq.c_str(), jpg);
                }
            }
        } else {
            if (is_smtc_station) {
                for (int w = 0; w < 3 && g_thumb_gen.load() == my_gen && !g_thumb_from_smtc.load(); ++w) {
                    Sleep(140);
                }
                if (g_thumb_gen.load() != my_gen) return;
            }
            if (!g_thumb_from_smtc.load() || lookup_resolved_duration(q_artist, q_title) == 0) {
                query_itunes_art();
            }
            if ((jpg.empty() && !g_thumb_from_smtc.load()) || lookup_resolved_duration(q_artist, q_title) == 0) {
                query_deezer_art_and_dur();
            }
            if ((jpg.empty() && !g_thumb_from_smtc.load()) || lookup_resolved_duration(q_artist, q_title) == 0) {
                query_youtube_art_and_dur();
            }
        }
        if (g_thumb_gen.load() == my_gen && !g_thumb_from_smtc.load()) {
            const int cur_st = g_radio.station_index();
            const int cur_src = (cur_st == g_spotify_station_idx)    ? 1
                              : (cur_st == g_apple_station_idx)      ? 2
                              : (cur_st == g_soundcloud_station_idx) ? 3
                              : (cur_st == g_live_station_idx)       ? g_stream_brand_kind.load() : 0;
            if (cur_src == src_kind) {
                if (!jpg.empty() && fm::custom_logo_update_image_bytes(jpg.data(), jpg.size(), false)) {
                    g_thumb_have_art = true;
                    logf("logo: updated wheel thumbnail (%zu bytes)", jpg.size());
                } else if (jpg.empty()) {
                    // Only fall back to the source's default icon when a track genuinely has no cover art anywhere
                    g_thumb_have_art = false;
                    fm::custom_logo_reset_default_for_source(src_kind);
                }
            }
        }
    }).detach();
}

std::wstring module_dir(HMODULE mod) {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(mod, path, MAX_PATH);
    std::wstring s(path);
    auto pos = s.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : s.substr(0, pos);
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::string trim_copy(std::string s) {
    auto is_ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && is_ws((unsigned char)s.front())) s.erase(s.begin());
    while (!s.empty() && is_ws((unsigned char)s.back())) s.pop_back();
    return s;
}

// YouTube watch URLs copied from a Radio Mix look like:
//   https://www.youtube.com/watch?v=48rRv5ISfrg&list=RD48rRv5ISfrg&start_radio=1
// Strip Auto-Mix parameters (`list=RD...` / `start_radio=1`) down to the exact video URL
// so yt-dlp resolves immediately and plays the exact linked song instead of a 50-track mix.
std::string sanitize_youtube_url(const std::string& raw) {
    std::string s = trim_copy(raw);
    if (s.empty()) return s;

    std::string low = s;
    for (char& c : low) c = (char)std::tolower((unsigned char)c);

    const bool is_mix = low.find("list=rd") != std::string::npos ||
                        low.find("start_radio=1") != std::string::npos;
    if (!is_mix) return s;

    // Extract v=<id> from watch?v=...
    size_t vpos = low.find("?v=");
    if (vpos == std::string::npos) vpos = low.find("&v=");
    if (vpos != std::string::npos) {
        size_t id_start = vpos + 3;
        size_t id_end = s.find_first_of("&#? \t\r\n", id_start);
        std::string vid = s.substr(id_start, id_end == std::string::npos ? std::string::npos : id_end - id_start);
        if (!vid.empty()) return "https://www.youtube.com/watch?v=" + vid;
    }

    // Extract from youtu.be/<id>?list=RD...
    size_t be = low.find("youtu.be/");
    if (be != std::string::npos) {
        size_t id_start = be + 9;
        size_t id_end = s.find_first_of("&#? \t\r\n", id_start);
        std::string vid = s.substr(id_start, id_end == std::string::npos ? std::string::npos : id_end - id_start);
        if (!vid.empty()) return "https://www.youtube.com/watch?v=" + vid;
    }
    return s;
}

void scan_music_dir(const std::wstring& dir, std::vector<std::wstring>& out) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring full = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            scan_music_dir(full, out);
        } else {
            auto dot = full.find_last_of(L'.');
            if (dot != std::wstring::npos) {
                std::wstring ext = full.substr(dot);
                for (auto& c : ext) c = (wchar_t)towlower(c);
                if (ext == L".mp3" || ext == L".flac" || ext == L".wav" ||
                    ext == L".ogg" || ext == L".mp4" || ext == L".m4a" || ext == L".aac") {
                    out.push_back(full);
                }
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void load_youtube_txt() {
    std::wstring path = g_dir + L"\\youtube.txt";
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) {
        f = _wfopen(path.c_str(), L"wb");
        if (f) {
            const char* hdr = "# iMedia YouTube / YT Music links (one per line, or Name=URL)\r\n";
            std::fwrite(hdr, 1, std::strlen(hdr), f);
            std::fclose(f);
        }
        return;
    }
    char line[1024];
    while (std::fgets(line, sizeof(line), f)) {
        std::string s = trim_copy(line);
        if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) {
            s = trim_copy(s.substr(3));
        }
        if (s.empty() || s[0] == '#' || s[0] == ';') continue;
        std::wstring name = L"YouTube";
        std::string url = s;
        auto eq = s.find('=');
        if (eq != std::string::npos && s.find("://") > eq) {
            std::string n = s.substr(0, eq);
            url = s.substr(eq + 1);
            int wlen = MultiByteToWideChar(CP_UTF8, 0, n.c_str(), (int)n.size(), nullptr, 0);
            name.resize(wlen);
            MultiByteToWideChar(CP_UTF8, 0, n.c_str(), (int)n.size(), name.data(), wlen);
        }
        url = sanitize_youtube_url(url);
        if (url.find("://") == std::string::npos) continue;
        int idx = (int)g_stations.size();
        fm::Station st;
        st.name = name;
        st.url = url;
        st.youtube = true;
        g_stations.push_back(st);
        g_yt_urls.push_back(url);
        g_yt_station_idx.push_back(idx);
    }
    std::fclose(f);
}

void add_live_youtube_url(const std::string& raw_url) {
    std::string url = sanitize_youtube_url(raw_url);
    if (url.empty() || g_live_station_idx < 0) return;

    logf("imedia: live link requested -> %s", url.c_str());

    g_user_paused = false;
    g_loading_live = true;
    int st_idx = g_live_station_idx;
    g_radio.set_tracks(st_idx, {});
    while (g_radio.station_index() != st_idx && g_radio.station_count() > 1) {
        g_radio.next_station();
    }
    fm::wheel_select_custom();

    uint64_t req = ++g_live_req_id;
    const bool is_spotify_link = url.find("open.spotify.com/") != std::string::npos;
    const bool is_soundcloud_link = url.find("soundcloud.com/") != std::string::npos ||
                                    url.find("on.soundcloud.com/") != std::string::npos;
    g_stream_brand_kind.store(is_spotify_link ? 1 : (is_soundcloud_link ? 3 : 0));
    {
        std::lock_guard<std::mutex> lk(g_live_meta_mu);
        g_live_meta_title = "Loading link...";
        g_live_meta_artist = is_spotify_link ? "Spotify" : (is_soundcloud_link ? "SoundCloud" : "YouTube");
        g_live_meta_dur_ms = 0;
    }

    fm::yt_stop();
    fm::YtConfig cfg;
    cfg.dir = g_dir;
    cfg.auto_download = true;
    cfg.auto_update = false;
    cfg.cache_mb = 2048;

    if (is_spotify_link) {
        std::thread([st_idx, req, url, cfg]() {
            std::string title;
            // 1. Fetch open.spotify.com HTML <title> which has "Song Name - song and lyrics by Artist | Spotify"
            auto sl = url.find('/', 8);
            if (sl != std::string::npos) {
                std::string sp_path = url.substr(sl);
                auto qm = sp_path.find('?');
                if (qm != std::string::npos) sp_path.resize(qm);
                std::wstring wsp(sp_path.begin(), sp_path.end());
                std::vector<uint8_t> html_bytes;
                if (download_url_bytes(L"open.spotify.com", wsp.c_str(), html_bytes) && !html_bytes.empty()) {
                    std::string html(html_bytes.begin(), html_bytes.end());
                    auto t1 = html.find("<title>");
                    auto t2 = (t1 != std::string::npos) ? html.find("</title>", t1 + 7) : std::string::npos;
                    if (t1 != std::string::npos && t2 != std::string::npos && t2 > t1 + 7) {
                        std::string raw_t = html.substr(t1 + 7, t2 - (t1 + 7));
                        auto bar = raw_t.rfind(" | Spotify");
                        if (bar != std::string::npos) raw_t.resize(bar);
                        auto dash = raw_t.find(" - ");
                        if (dash != std::string::npos) {
                            std::string song = raw_t.substr(0, dash);
                            std::string rest = raw_t.substr(dash + 3);
                            std::string low_rest = rest;
                            for (char& ch : low_rest) ch = (char)std::tolower((unsigned char)ch);
                            auto byp = low_rest.rfind(" by ");
                            if (byp != std::string::npos) {
                                std::string artist = rest.substr(byp + 4);
                                title = artist + " - " + song;
                            } else {
                                title = song;
                            }
                        } else if (raw_t.find("Spotify") == std::string::npos && raw_t.size() > 2) {
                            title = raw_t;
                        }
                    }
                }
            }
            // 2. Fallback to oEmbed if HTML <title> didn't match
            if (title.empty()) {
                std::wstring opath = L"/oembed?url=";
                for (unsigned char c : url) {
                    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
                        opath.push_back((wchar_t)c);
                    } else {
                        wchar_t hex[8];
                        swprintf(hex, 8, L"%%%02X", c);
                        opath += hex;
                    }
                }
                std::vector<uint8_t> js_bytes;
                if (download_url_bytes(L"open.spotify.com", opath.c_str(), js_bytes) && !js_bytes.empty()) {
                    std::string js(js_bytes.begin(), js_bytes.end());
                    auto tp = js.find("\"title\":\"");
                    if (tp != std::string::npos) {
                        tp += 9;
                        auto te = js.find('"', tp);
                        if (te != std::string::npos && te > tp) {
                            title = js.substr(tp, te - tp);
                        }
                    }
                }
            }
            if (req != g_live_req_id.load()) return;
            if (title.empty()) {
                g_loading_live = false;
                logf("imedia: Spotify oEmbed lookup failed for %s", url.c_str());
                return;
            }
            {
                std::lock_guard<std::mutex> lk(g_live_meta_mu);
                g_live_meta_title = title;
                g_live_meta_artist = "Spotify";
            }
            logf("imedia: Spotify link -> searching \"%s\"", title.c_str());
            std::string q = "ytsearch1:" + title + " official audio";
            fm::yt_resolve_query(logf, cfg, q, [st_idx, req](std::vector<fm::YtTrack> tracks) {
                if (req != g_live_req_id.load()) return;
                g_loading_live = false;
                if (!tracks.empty()) {
                    record_track_ids(tracks);
                    {
                        std::lock_guard<std::mutex> lk(g_live_meta_mu);
                        g_live_meta_title = tracks[0].title;
                        g_live_meta_artist = tracks[0].artist;
                    }
                    fm::NowPlaying np_thumb;
                    np_thumb.title = tracks[0].title;
                    np_thumb.artist = tracks[0].artist;
                    update_wheel_artwork(np_thumb);
                    if (g_shuffle.load()) {
                        g_radio.set_shuffle(false);
                        g_shuffle = false;
                    }
                    if (g_game_sound) fm::game_feed_flush();
                    g_radio.play_track_now(st_idx, std::move(tracks[0]));
                    g_user_paused = false;
                    g_radio.set_playing(g_last_audible.load(std::memory_order_acquire));
                    g_live_ready_kick = true;
                }
            }, true);
        }).detach();
        return;
    }

    const bool is_single_sc_or_yt = (url.find("list=") == std::string::npos && url.find("/sets/") == std::string::npos &&
                                     url.find("/playlist") == std::string::npos && url.find("/album") == std::string::npos);
    std::thread([st_idx, req, url, cfg, is_single_sc_or_yt]() {
        fm::yt_resolve_query(logf, cfg, url, [st_idx, req, url, cfg](std::vector<fm::YtTrack> tracks) {
            if (req != g_live_req_id.load()) return;
            if (tracks.empty() && url.find("youtu") != std::string::npos) {
                // YouTube direct link failed: look up title via oEmbed and retry with fast YTM search fallback
                std::wstring opath = L"/oembed?format=json&url=";
                for (unsigned char c : url) {
                    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
                        opath.push_back((wchar_t)c);
                    } else {
                        wchar_t hex[8];
                        swprintf(hex, 8, L"%%%02X", c);
                        opath += hex;
                    }
                }
                std::vector<uint8_t> js_bytes;
                if (download_url_bytes(L"www.youtube.com", opath.c_str(), js_bytes) && !js_bytes.empty()) {
                    std::string js(js_bytes.begin(), js_bytes.end());
                    auto tp = js.find("\"title\":\"");
                    if (tp != std::string::npos) {
                        tp += 9;
                        auto te = js.find('"', tp);
                        if (te != std::string::npos && te > tp) {
                            std::string title = js.substr(tp, te - tp);
                            logf("imedia: YouTube direct failed, retrying search fallback -> %s", title.c_str());
                            std::string q = "ytsearch1:" + title;
                            fm::yt_resolve_query(logf, cfg, q, [&](std::vector<fm::YtTrack> t2) {
                                tracks = std::move(t2);
                            }, true);
                        }
                    }
                }
            }
            if (req != g_live_req_id.load()) return;
            g_loading_live = false;
            if (!tracks.empty()) {
                record_track_ids(tracks);
                logf("imedia: resolved live link (%zu track(s), first: %s)",
                     tracks.size(), tracks[0].title.c_str());
                fm::YtTrack first_track = tracks[0];
                std::vector<fm::YtTrack> q_tracks;
                {
                    std::lock_guard<std::mutex> lk(g_live_meta_mu);
                    g_live_meta_title = first_track.title;
                    g_live_meta_artist = first_track.artist;
                    g_live_meta_dur_ms = (uint32_t)(first_track.duration * 1000.0);
                    g_live_queue.clear();
                    for (size_t qi = 1; qi < tracks.size(); ++qi) {
                        fm::YtTrack t = tracks[qi];
                        QueuedMeta qm;
                        qm.qid = g_next_qid.fetch_add(1);
                        t.qid = qm.qid;
                        qm.key = t.artist.empty() ? t.title : (t.artist + " - " + t.title);
                        qm.title = t.title;
                        qm.artist = t.artist;
                        qm.art_url = t.art_url;
                        qm.dur_ms = (uint32_t)(t.duration * 1000.0);
                        qm.resolved = !t.id.empty();
                        qm.track = t;
                        if (qm.resolved) q_tracks.push_back(std::move(t));
                        g_live_queue.push_back(std::move(qm));
                    }
                }
                publish_queue_to_shm();
                g_radio.set_queue_tracks(std::move(q_tracks));
                ensure_queue_resolver_started();
                g_queue_cv.notify_all();
                fm::NowPlaying np_thumb;
                np_thumb.title = first_track.title;
                np_thumb.artist = first_track.artist;
                np_thumb.text = first_track.artist.empty() ? first_track.title : (first_track.artist + " - " + first_track.title);
                update_wheel_artwork(np_thumb);
                if (g_shuffle.load()) {
                    g_radio.set_shuffle(false);
                    g_shuffle = false;
                }
                if (g_game_sound) fm::game_feed_flush();
                g_radio.play_track_now(st_idx, std::move(first_track));
                g_user_paused = false;
                g_radio.set_playing(g_last_audible.load(std::memory_order_acquire));
                fm::wheel_select_custom();
            }
        }, is_single_sc_or_yt);
    }).detach();
}

void onPlayPause(void*);
void onNext(void*);
void onPrev(void*);
void onNextSource(void*);
void select_source_station_by_kind(int src_code);
void onShuffle(void*, int32_t);
void onAddClipboardUrl(void*);
void copy_str(char* dst, size_t cap, const std::string& src);

std::wstring url_encode_w(const std::string& s) {
    std::wstring out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
            out.push_back((wchar_t)c);
        } else if (c == ' ') {
            out.push_back(L'+');
        } else {
            wchar_t hex[8];
            swprintf(hex, 8, L"%%%02X", c);
            out += hex;
        }
    }
    return out;
}

std::string clean_artist_query(const std::string& raw) {
    // Strip decorative UTF-8 dingbats/stars (e.g. "☆LiL PEEP☆") so search APIs match cleanly
    std::string s;
    s.reserve(raw.size());
    for (size_t i = 0; i < raw.size();) {
        const unsigned char b0 = static_cast<unsigned char>(raw[i]);
        if (b0 == 0xE2 && i + 2 < raw.size()) {
            const unsigned char b1 = static_cast<unsigned char>(raw[i + 1]);
            // U+2600..U+27BF Miscellaneous Symbols & Dingbats (☆, ★, ♡, ✦, etc.)
            if (b1 >= 0x98 && b1 <= 0x9E) {
                i += 3;
                continue;
            }
        } else if (b0 == 0xEF && i + 2 < raw.size()) {
            const unsigned char b1 = static_cast<unsigned char>(raw[i + 1]);
            if (b1 == 0xB8) { // UTF-8 variation selectors (FE0E/FE0F)
                i += 3;
                continue;
            }
        }
        if (b0 == '*' || b0 == '~' || b0 == '|') {
            ++i;
            continue;
        }
        s.push_back(raw[i++]);
    }
    auto trim = [](std::string& x) {
        while (!x.empty() && (x.front() == ' ' || x.front() == '\t')) x.erase(x.begin());
        while (!x.empty() && (x.back() == ' ' || x.back() == '\t')) x.pop_back();
    };
    trim(s);
    // Apple Music GSMTC often formats artist as "Artist — Album"
    const size_t em = s.find("\xE2\x80\x94");
    if (em != std::string::npos) s.resize(em);
    const size_t nd = s.find(" - ");
    if (nd != std::string::npos) s.resize(nd);
    auto strip_tail = [&](const char* pat) {
        std::string low = s;
        for (char& c : low) c = (char)std::tolower((unsigned char)c);
        size_t p = low.find(pat);
        if (p != std::string::npos && p > 0) s.resize(p);
    };
    strip_tail(" - topic");
    strip_tail(" (feat.");
    strip_tail(" feat.");
    strip_tail(" ft.");
    size_t amp = s.find(" & ");
    if (amp != std::string::npos && amp > 2) s.resize(amp);
    size_t comma = s.find(", ");
    if (comma != std::string::npos && comma > 2) s.resize(comma);
    trim(s);
    return s;
}

std::string json_unescape(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            char n = raw[++i];
            if (n == '"' || n == '\\' || n == '/') out.push_back(n);
            else if (n == 'n' || n == 'r' || n == 't') out.push_back(' ');
            else if (n == 'u' && i + 4 < raw.size()) {
                unsigned cp = 0;
                for (int k = 1; k <= 4; ++k) {
                    char h = raw[i + k];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                }
                i += 4;
                if (cp < 0x80) out.push_back((char)cp);
                else if (cp < 0x800) {
                    out.push_back((char)(0xC0 | (cp >> 6)));
                    out.push_back((char)(0x80 | (cp & 0x3F)));
                } else {
                    out.push_back((char)(0xE0 | (cp >> 12)));
                    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back((char)(0x80 | (cp & 0x3F)));
                }
            }
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

std::string json_field_str(const std::string& obj, const char* key) {
    std::string pat = std::string("\"") + key + "\":\"";
    size_t p = obj.find(pat);
    if (p == std::string::npos) return {};
    p += pat.size();
    std::string raw;
    for (; p < obj.size(); ++p) {
        if (obj[p] == '\\' && p + 1 < obj.size()) {
            raw.push_back(obj[p]);
            raw.push_back(obj[++p]);
        } else if (obj[p] == '"') {
            break;
        } else {
            raw.push_back(obj[p]);
        }
    }
    return json_unescape(raw);
}

uint64_t json_field_u64(const std::string& obj, const char* key) {
    std::string pat = std::string("\"") + key + "\":";
    size_t p = obj.find(pat);
    if (p == std::string::npos) return 0;
    p += pat.size();
    while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t')) ++p;
    uint64_t v = 0;
    while (p < obj.size() && obj[p] >= '0' && obj[p] <= '9') {
        v = v * 10 + (uint64_t)(obj[p] - '0');
        ++p;
    }
    return v;
}

std::vector<std::string> split_itunes_results(const std::string& js) {
    std::vector<std::string> objs;
    size_t p = js.find("\"results\"");
    if (p == std::string::npos) return objs;
    p = js.find('[', p);
    if (p == std::string::npos) return objs;
    int depth = 0;
    bool in_str = false;
    size_t obj_start = std::string::npos;
    for (; p < js.size(); ++p) {
        char c = js[p];
        if (in_str) {
            if (c == '\\' && p + 1 < js.size()) ++p;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == '{') {
            if (depth == 0) obj_start = p;
            ++depth;
        } else if (c == '}') {
            if (depth > 0) --depth;
            if (depth == 0 && obj_start != std::string::npos) {
                objs.push_back(js.substr(obj_start, p - obj_start + 1));
                obj_start = std::string::npos;
            }
        } else if (c == ']' && depth == 0) {
            break;
        }
    }
    return objs;
}

static constexpr uint64_t kScAlbumIdFlag = (1ULL << 62);

void fetch_artist_catalog(const std::string& raw_artist) {
    std::string artist = clean_artist_query(raw_artist);
    if (artist.empty() && g_bridge) {
        artist = clean_artist_query(g_bridge->radio_artist);
    }
    const bool prefer_sc = is_soundcloud_context_active();
    const uint64_t req = ++g_artist_req_gen;
    if (!g_artist_shm || artist.empty()) {
        if (g_artist_shm) {
            std::lock_guard<std::mutex> lk(g_artist_mu);
            g_artist_shm->loading = 0;
            g_artist_shm->view_mode = 0;
            copy_str(g_artist_shm->status, sizeof(g_artist_shm->status), "No active artist");
            ++g_artist_shm->seq;
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_artist_mu);
        g_artist_shm->loading = 1;
        g_artist_shm->view_mode = 0;
        copy_str(g_artist_shm->artist_name, sizeof(g_artist_shm->artist_name), artist);
        g_artist_shm->album_title[0] = '\0';
        g_artist_shm->selected_album_id = 0;
        g_artist_shm->song_count = 0;
        g_artist_shm->album_count = 0;
        g_artist_shm->album_track_count = 0;
        copy_str(g_artist_shm->status, sizeof(g_artist_shm->status), "Loading artist catalog...");
        ++g_artist_shm->seq;
    }

    std::thread([req, artist, prefer_sc]() {
        std::string canonical_artist = artist;
        std::vector<ArtistTrackItem> songs;
        std::vector<std::string> song_art_urls;
        std::vector<ArtistAlbumItem> albums;
        std::vector<std::string> seen_songs;
        std::vector<std::string> seen_albums;

        // 0. When connected to SoundCloud, fetch the artist's native SoundCloud Popular Tracks & Albums first
        //    (preserving exact SoundCloud stream transcodings so clicking any song plays directly from SoundCloud in <0.6s!)
        if (prefer_sc) {
            std::string sc_canon;
            std::vector<fm::YtTrack> sc_songs;
            std::vector<fm::ScAlbumInfo> sc_albs;
            if (fm::sc_fetch_artist_catalog(logf, artist, sc_canon, sc_songs, sc_albs)) {
                if (!sc_canon.empty()) canonical_artist = sc_canon;
                for (const auto& sct : sc_songs) {
                    if (songs.size() >= 24) break;
                    const std::string ct = compact_alnum(sct.title);
                    if (!ct.empty() && std::find(seen_songs.begin(), seen_songs.end(), ct) != seen_songs.end()) continue;
                    if (!ct.empty()) seen_songs.push_back(ct);
                    ArtistTrackItem it{};
                    copy_str(it.title, sizeof(it.title), sct.title);
                    copy_str(it.artist, sizeof(it.artist), sct.artist.empty() ? canonical_artist : sct.artist);
                    it.dur_ms = (uint32_t)(sct.duration * 1000.0 + 0.5);
                    songs.push_back(it);
                    song_art_urls.push_back(sct.art_url);

                    const std::string disp = (it.artist[0] != '\0') ? (std::string(it.artist) + " - " + it.title) : std::string(it.title);
                    {
                        std::lock_guard<std::mutex> klk(g_yt_search_mu);
                        g_yt_search_cache[disp] = sct;
                    }
                    record_track_ids({sct});
                }
                for (const auto& sca : sc_albs) {
                    if (albums.size() >= 16) break;
                    const std::string cal = compact_alnum(sca.title);
                    if (!cal.empty() && std::find(seen_albums.begin(), seen_albums.end(), cal) != seen_albums.end()) continue;
                    if (!cal.empty()) seen_albums.push_back(cal);
                    ArtistAlbumItem alb{};
                    alb.collection_id = kScAlbumIdFlag | sca.sc_playlist_id;
                    copy_str(alb.title, sizeof(alb.title), sca.title);
                    copy_str(alb.year, sizeof(alb.year), sca.year);
                    alb.track_count = sca.track_count;
                    copy_str(alb.artwork_url, sizeof(alb.artwork_url), sca.artwork_url);
                    albums.push_back(alb);
                }
            }
        }
        if (req != g_artist_req_gen.load()) return;

        // 1. Fetch / supplement studio discography from iTunes (primary for Apple Music / Spotify, supplement if SoundCloud artist is Go+-restricted)
        if (!prefer_sc || songs.size() < 6 || albums.size() < 2) {
            const std::wstring wterm = url_encode_w(artist);
            uint64_t artist_id = 0;
            {
                std::vector<uint8_t> js_b;
                std::wstring path = L"/search?term=" + wterm + L"&entity=musicArtist&limit=5";
                if (download_url_bytes(L"itunes.apple.com", path.c_str(), js_b) && !js_b.empty()) {
                    std::string js(js_b.begin(), js_b.end());
                    const std::string ca = compact_alnum(artist);
                    uint64_t best_id = 0;
                    std::string best_name;
                    for (const auto& obj : split_itunes_results(js)) {
                        uint64_t aid = json_field_u64(obj, "artistId");
                        std::string aname = json_field_str(obj, "artistName");
                        if (!aid || aname.empty()) continue;
                        if (!best_id) {
                            best_id = aid;
                            best_name = aname;
                        }
                        if (compact_alnum(aname) == ca) {
                            best_id = aid;
                            best_name = aname;
                            break;
                        }
                    }
                    if (best_id) {
                        artist_id = best_id;
                        if (!prefer_sc || songs.empty()) canonical_artist = best_name;
                    }
                }
            }
            if (req != g_artist_req_gen.load()) return;

            const std::string ca_target = compact_alnum(canonical_artist);
            auto pull_songs = [&](const std::wstring& spath) {
                std::vector<uint8_t> js_b;
                if (!download_url_bytes(L"itunes.apple.com", spath.c_str(), js_b) || js_b.empty()) return;
                std::string js(js_b.begin(), js_b.end());
                for (const auto& obj : split_itunes_results(js)) {
                    if (songs.size() >= 24) break;
                    if (json_field_str(obj, "kind") != "song") continue;
                    std::string tr = json_field_str(obj, "trackName");
                    std::string ar = json_field_str(obj, "artistName");
                    std::string al = json_field_str(obj, "collectionName");
                    if (tr.empty() || ar.empty()) continue;
                    if (!artist_id && compact_alnum(ar).find(ca_target) == std::string::npos &&
                        ca_target.find(compact_alnum(ar)) == std::string::npos) {
                        continue;
                    }
                    const std::string ct = compact_alnum(tr);
                    if (std::find(seen_songs.begin(), seen_songs.end(), ct) != seen_songs.end()) continue;
                    seen_songs.push_back(ct);
                    ArtistTrackItem it{};
                    copy_str(it.title, sizeof(it.title), tr);
                    copy_str(it.artist, sizeof(it.artist), ar);
                    copy_str(it.album, sizeof(it.album), al);
                    it.dur_ms = (uint32_t)json_field_u64(obj, "trackTimeMillis");
                    it.track_num = (uint32_t)json_field_u64(obj, "trackNumber");
                    songs.push_back(it);
                    song_art_urls.push_back(json_field_str(obj, "artworkUrl100"));
                }
            };

            auto pull_albums = [&](const std::wstring& apath) {
                std::vector<uint8_t> js_b;
                if (!download_url_bytes(L"itunes.apple.com", apath.c_str(), js_b) || js_b.empty()) return;
                std::string js(js_b.begin(), js_b.end());
                for (const auto& obj : split_itunes_results(js)) {
                    if (albums.size() >= 16) break;
                    if (json_field_str(obj, "wrapperType") != "collection") continue;
                    std::string al = json_field_str(obj, "collectionName");
                    std::string ar = json_field_str(obj, "artistName");
                    uint64_t cid = json_field_u64(obj, "collectionId");
                    if (!cid || al.empty()) continue;
                    if (!artist_id && !ar.empty() && compact_alnum(ar).find(ca_target) == std::string::npos) continue;
                    const std::string cal = compact_alnum(al);
                    if (std::find(seen_albums.begin(), seen_albums.end(), cal) != seen_albums.end()) continue;
                    seen_albums.push_back(cal);
                    ArtistAlbumItem alb{};
                    alb.collection_id = cid;
                    copy_str(alb.title, sizeof(alb.title), al);
                    std::string rd = json_field_str(obj, "releaseDate");
                    if (rd.size() >= 4) rd.resize(4);
                    copy_str(alb.year, sizeof(alb.year), rd);
                    alb.track_count = (uint32_t)json_field_u64(obj, "trackCount");
                    copy_str(alb.artwork_url, sizeof(alb.artwork_url), json_field_str(obj, "artworkUrl100"));
                    albums.push_back(alb);
                }
            };

            const size_t songs_before_it = songs.size();
            const size_t albums_before_it = albums.size();
            if (artist_id) {
                if (songs.size() < 24) pull_songs(L"/lookup?id=" + std::to_wstring(artist_id) + L"&entity=song&limit=25");
                if (albums.size() < 16) pull_albums(L"/lookup?id=" + std::to_wstring(artist_id) + L"&entity=album&limit=17");
            }
            if (songs.size() == songs_before_it && songs.size() < 24) {
                pull_songs(L"/search?term=" + wterm + L"&entity=song&attribute=artistTerm&limit=25");
            }
            if (albums.size() == albums_before_it && albums.size() < 16) {
                pull_albums(L"/search?term=" + wterm + L"&entity=album&attribute=artistTerm&limit=16");
            }
        }
        if (req != g_artist_req_gen.load()) return;

        // Pre-warm direct stream URLs for top visible Popular Songs while the user browses the Artist page!
        prewarm_catalog_tracks_async(songs, prefer_sc, 8);

        std::lock_guard<std::mutex> lk(g_artist_mu);
        if (!g_artist_shm) return;
        g_artist_shm->loading = 0;
        g_artist_shm->view_mode = 0;
        copy_str(g_artist_shm->artist_name, sizeof(g_artist_shm->artist_name), canonical_artist);
        g_artist_shm->song_count = (uint32_t)std::min<size_t>(songs.size(), 24);
        g_artist_shm->song_art_mask = 0;
        for (uint32_t i = 0; i < g_artist_shm->song_count; ++i) g_artist_shm->songs[i] = songs[i];
        g_artist_shm->album_count = (uint32_t)std::min<size_t>(albums.size(), 16);
        g_artist_shm->album_art_mask = 0;
        for (uint32_t i = 0; i < g_artist_shm->album_count; ++i) g_artist_shm->albums[i] = albums[i];
        copy_str(g_artist_shm->status, sizeof(g_artist_shm->status),
                 (songs.empty() && albums.empty()) ? "No results found" : "");
        ++g_artist_shm->seq;
        logf("imedia: artist '%s' (sc=%d) -> %u songs, %u albums",
             canonical_artist.c_str(), prefer_sc ? 1 : 0, g_artist_shm->song_count, g_artist_shm->album_count);

        // Fetch 64x64 album & song cover thumbnails asynchronously (deduped by URL)
        std::vector<std::string> art_urls;
        art_urls.reserve(g_artist_shm->album_count);
        for (uint32_t i = 0; i < g_artist_shm->album_count; ++i) {
            art_urls.emplace_back(g_artist_shm->albums[i].artwork_url);
        }
        std::thread([req, art_urls = std::move(art_urls), song_art_urls = std::move(song_art_urls)]() mutable {
            std::unordered_map<std::string, std::vector<uint8_t>> url_cache;
            auto fetch_cached = [&](const std::string& url, std::vector<uint8_t>& out) -> bool {
                if (url.empty()) return false;
                auto it = url_cache.find(url);
                if (it != url_cache.end()) {
                    out = it->second;
                    return out.size() == ART_THUMB_BYTES;
                }
                if (decode_url_thumb_64(url, out)) {
                    url_cache[url] = out;
                    return true;
                }
                url_cache[url] = {};
                return false;
            };
            for (size_t i = 0; i < song_art_urls.size() && i < 24; ++i) {
                if (req != g_artist_req_gen.load()) return;
                std::vector<uint8_t> rgba;
                if (fetch_cached(song_art_urls[i], rgba)) {
                    if (req != g_artist_req_gen.load()) return;
                    std::lock_guard<std::mutex> alk(g_artist_mu);
                    if (g_artist_shm) {
                        std::memcpy(g_artist_shm->song_arts[i], rgba.data(), ART_THUMB_BYTES);
                        g_artist_shm->song_art_mask |= (1u << i);
                        ++g_artist_shm->seq;
                    }
                }
            }
            for (size_t i = 0; i < art_urls.size() && i < 16; ++i) {
                if (req != g_artist_req_gen.load()) return;
                std::vector<uint8_t> rgba;
                if (fetch_cached(art_urls[i], rgba)) {
                    if (req != g_artist_req_gen.load()) return;
                    std::lock_guard<std::mutex> alk(g_artist_mu);
                    if (g_artist_shm) {
                        std::memcpy(g_artist_shm->album_arts[i], rgba.data(), ART_THUMB_BYTES);
                        g_artist_shm->album_art_mask |= (1u << i);
                        ++g_artist_shm->seq;
                    }
                }
            }
        }).detach();
    }).detach();
}

void fetch_album_tracks(uint64_t collection_id, const std::string& album_title) {
    if (!g_artist_shm || !collection_id) return;
    const uint64_t req = ++g_artist_req_gen;
    const bool is_sc_album = (collection_id & kScAlbumIdFlag) != 0;
    const bool prefer_sc = is_sc_album || is_soundcloud_context_active();
    std::string known_art_url;
    std::string fallback_artist;
    {
        std::lock_guard<std::mutex> lk(g_artist_mu);
        g_artist_shm->loading = 1;
        g_artist_shm->view_mode = 1;
        g_artist_shm->selected_album_id = collection_id;
        fallback_artist = g_artist_shm->artist_name;
        copy_str(g_artist_shm->album_title, sizeof(g_artist_shm->album_title), album_title);
        g_artist_shm->album_track_count = 0;
        g_artist_shm->hero_art_ready = 0;
        for (uint32_t i = 0; i < g_artist_shm->album_count && i < 16; ++i) {
            if (g_artist_shm->albums[i].collection_id == collection_id) {
                known_art_url = g_artist_shm->albums[i].artwork_url;
                break;
            }
        }
        copy_str(g_artist_shm->status, sizeof(g_artist_shm->status), "Loading album tracks...");
        ++g_artist_shm->seq;
    }
    std::thread([req, collection_id, is_sc_album, prefer_sc, album_title, known_art_url, fallback_artist]() {
        std::vector<ArtistTrackItem> trs;
        std::string resolved_album = album_title;
        std::string art_url = known_art_url;
        if (is_sc_album) {
            std::vector<fm::YtTrack> sc_trs;
            if (fm::sc_fetch_album_tracks(logf, collection_id & ~kScAlbumIdFlag, resolved_album, art_url, sc_trs)) {
                for (size_t i = 0; i < sc_trs.size() && trs.size() < 32; ++i) {
                    const auto& sct = sc_trs[i];
                    ArtistTrackItem it{};
                    copy_str(it.title, sizeof(it.title), sct.title);
                    copy_str(it.artist, sizeof(it.artist), sct.artist.empty() ? fallback_artist : sct.artist);
                    copy_str(it.album, sizeof(it.album), resolved_album);
                    it.dur_ms = (uint32_t)(sct.duration * 1000.0 + 0.5);
                    it.track_num = (uint32_t)(i + 1);
                    if (it.title[0] != '\0') {
                        trs.push_back(it);
                        const std::string disp = (it.artist[0] != '\0') ? (std::string(it.artist) + " - " + it.title) : std::string(it.title);
                        {
                            std::lock_guard<std::mutex> klk(g_yt_search_mu);
                            g_yt_search_cache[disp] = sct;
                        }
                        record_track_ids({sct});
                    }
                }
            }
        } else {
            std::vector<uint8_t> js_b;
            std::wstring path = L"/lookup?id=" + std::to_wstring(collection_id) + L"&entity=song&limit=33";
            if (download_url_bytes(L"itunes.apple.com", path.c_str(), js_b) && !js_b.empty()) {
                std::string js(js_b.begin(), js_b.end());
                for (const auto& obj : split_itunes_results(js)) {
                    if (trs.size() >= 32) break;
                    if (json_field_str(obj, "wrapperType") == "collection") {
                        std::string cn = json_field_str(obj, "collectionName");
                        if (!cn.empty()) resolved_album = cn;
                        std::string au = json_field_str(obj, "artworkUrl100");
                        if (!au.empty()) art_url = au;
                        continue;
                    }
                    if (json_field_str(obj, "kind") != "song") continue;
                    ArtistTrackItem it{};
                    copy_str(it.title, sizeof(it.title), json_field_str(obj, "trackName"));
                    copy_str(it.artist, sizeof(it.artist), json_field_str(obj, "artistName"));
                    copy_str(it.album, sizeof(it.album), resolved_album);
                    it.dur_ms = (uint32_t)json_field_u64(obj, "trackTimeMillis");
                    it.track_num = (uint32_t)json_field_u64(obj, "trackNumber");
                    if (it.title[0] != '\0') trs.push_back(it);
                }
            }
        }
        if (req != g_artist_req_gen.load()) return;
        prewarm_catalog_tracks_async(trs, prefer_sc, 6);
        std::vector<uint8_t> hero_rgba;
        if (!art_url.empty() && art_url.rfind("https://", 0) == 0) {
            auto r100 = art_url.find("100x100bb");
            if (r100 != std::string::npos) art_url.replace(r100, 9, "300x300bb");
            auto sl = art_url.find('/', 8);
            if (sl != std::string::npos) {
                std::string host = art_url.substr(8, sl - 8);
                std::string upath = art_url.substr(sl);
                std::vector<uint8_t> img_bytes;
                if (download_url_bytes(std::wstring(host.begin(), host.end()).c_str(),
                                       std::wstring(upath.begin(), upath.end()).c_str(), img_bytes)) {
                    fm::custom_logo_decode_rgba_mem(img_bytes.data(), img_bytes.size(), 128, 128, hero_rgba);
                }
            }
        }
        if (req != g_artist_req_gen.load()) return;
        std::lock_guard<std::mutex> lk(g_artist_mu);
        if (!g_artist_shm) return;
        g_artist_shm->loading = 0;
        g_artist_shm->view_mode = 1;
        copy_str(g_artist_shm->album_title, sizeof(g_artist_shm->album_title), resolved_album);
        g_artist_shm->album_track_count = (uint32_t)std::min<size_t>(trs.size(), 32);
        for (uint32_t i = 0; i < g_artist_shm->album_track_count; ++i) g_artist_shm->album_tracks[i] = trs[i];
        if (hero_rgba.size() == HERO_ART_BYTES) {
            std::memcpy(g_artist_shm->hero_art, hero_rgba.data(), HERO_ART_BYTES);
            g_artist_shm->hero_art_ready = 1;
        }
        copy_str(g_artist_shm->status, sizeof(g_artist_shm->status), trs.empty() ? "No tracks found" : "");
        ++g_artist_shm->seq;
    }).detach();
}

void publish_playlists_to_shm() {
    if (!g_artist_shm) return;
    std::vector<SavedPlaylist> snap;
    {
        std::lock_guard<std::mutex> lk(g_playlists_mu);
        snap = g_saved_playlists;
    }
    {
        std::lock_guard<std::mutex> alk(g_artist_mu);
        g_artist_shm->playlist_count = (uint32_t)std::min<size_t>(snap.size(), 16);
        g_artist_shm->playlist_art_mask = 0;
        for (uint32_t i = 0; i < g_artist_shm->playlist_count; ++i) {
            ArtistAlbumItem it{};
            it.collection_id = i + 1;
            copy_str(it.title, sizeof(it.title), snap[i].title);
            copy_str(it.year, sizeof(it.year), snap[i].source);
            it.track_count = (uint32_t)snap[i].tracks.size();
            copy_str(it.artwork_url, sizeof(it.artwork_url), snap[i].artwork_url);
            g_artist_shm->playlists[i] = it;
        }
        ++g_artist_shm->seq;
    }
    std::thread([snap]() {
        for (size_t i = 0; i < snap.size() && i < 16; ++i) {
            const std::string& url = snap[i].artwork_url;
            if (url.rfind("https://", 0) != 0) continue;
            auto sl = url.find('/', 8);
            if (sl == std::string::npos) continue;
            std::string host = url.substr(8, sl - 8);
            std::string upath = url.substr(sl);
            std::vector<uint8_t> img_bytes, rgba;
            if (download_url_bytes(std::wstring(host.begin(), host.end()).c_str(),
                                   std::wstring(upath.begin(), upath.end()).c_str(), img_bytes) &&
                fm::custom_logo_decode_rgba_mem(img_bytes.data(), img_bytes.size(), 64, 64, rgba) &&
                rgba.size() == ART_THUMB_BYTES) {
                std::lock_guard<std::mutex> alk(g_artist_mu);
                if (g_artist_shm) {
                    std::memcpy(g_artist_shm->playlist_arts[i], rgba.data(), ART_THUMB_BYTES);
                    g_artist_shm->playlist_art_mask |= (1u << i);
                    ++g_artist_shm->seq;
                }
            }
        }
    }).detach();
}

void save_playlists_disk() {
    if (g_dir.empty()) return;
    std::wstring path = g_dir + L"\\playlists.txt";
    std::lock_guard<std::mutex> lk(g_playlists_mu);
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return;
    for (const auto& pl : g_saved_playlists) {
        std::fprintf(f, "[PL]\t%s\t%s\t%s\t%s\n",
                     pl.source.c_str(), pl.title.c_str(), pl.url.c_str(), pl.artwork_url.c_str());
        for (size_t ti = 0; ti < pl.tracks.size(); ++ti) {
            const auto& tr = pl.tracks[ti];
            const std::string& au = (ti < pl.track_art_urls.size()) ? pl.track_art_urls[ti] : std::string();
            const std::string& sid = (ti < pl.track_stream_ids.size()) ? pl.track_stream_ids[ti] : std::string();
            if (!sid.empty()) {
                std::fprintf(f, "[TR]\t%s\t%s\t%s\t%u\t%s\t%s\n", tr.artist, tr.title, tr.album, tr.dur_ms, au.c_str(), sid.c_str());
            } else {
                std::fprintf(f, "[TR]\t%s\t%s\t%s\t%u\t%s\n", tr.artist, tr.title, tr.album, tr.dur_ms, au.c_str());
            }
        }
    }
    std::fclose(f);
}

bool parse_local_playlist_file(const std::wstring& wpath, SavedPlaylist& pl) {
    FILE* f = _wfopen(wpath.c_str(), L"rb");
    if (!f) return false;
    std::string data;
    char buf[8192];
    size_t nr = 0;
    while ((nr = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        data.append(buf, nr);
        if (data.size() > 8 * 1024 * 1024) break;
    }
    std::fclose(f);
    if (data.empty()) return false;

    std::string fname = narrow(wpath);
    auto sl = fname.find_last_of("\\/");
    std::string stem = (sl == std::string::npos) ? fname : fname.substr(sl + 1);
    auto dot = stem.find_last_of('.');
    std::string ext = (dot == std::string::npos) ? "" : stem.substr(dot);
    for (char& c : ext) c = (char)std::tolower((unsigned char)c);
    if (dot != std::string::npos) stem.resize(dot);

    pl.url = "file://" + fname;
    pl.source = "File";
    pl.title = stem.empty() ? "Imported Playlist" : stem;

    auto split_lines = [&](const std::string& s) {
        std::vector<std::string> lines;
        size_t p = 0;
        while (p < s.size()) {
            size_t e = s.find('\n', p);
            std::string l = (e == std::string::npos) ? s.substr(p) : s.substr(p, e - p);
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lines.push_back(std::move(l));
            if (e == std::string::npos) break;
            p = e + 1;
        }
        return lines;
    };

    if (ext == ".xml") {
        pl.source = "Apple XML";
        auto read_xml_tag = [&](const std::string& chunk, const char* key) -> std::string {
            std::string k = std::string("<key>") + key + "</key>";
            size_t p = chunk.find(k);
            if (p == std::string::npos) return {};
            p += k.size();
            size_t s1 = chunk.find("<string>", p);
            size_t d1 = chunk.find("</dict>", p);
            if (s1 == std::string::npos || (d1 != std::string::npos && s1 > d1)) return {};
            s1 += 8;
            size_t s2 = chunk.find("</string>", s1);
            if (s2 == std::string::npos) return {};
            return html_unescape(chunk.substr(s1, s2 - s1));
        };
        auto read_xml_int = [&](const std::string& chunk, const char* key) -> uint32_t {
            std::string k = std::string("<key>") + key + "</key>";
            size_t p = chunk.find(k);
            if (p == std::string::npos) return 0;
            size_t i1 = chunk.find("<integer>", p);
            size_t d1 = chunk.find("</dict>", p);
            if (i1 == std::string::npos || (d1 != std::string::npos && i1 > d1)) return 0;
            return (uint32_t)std::strtoul(chunk.c_str() + i1 + 9, nullptr, 10);
        };
        size_t tracks_sec = data.find("<key>Tracks</key>");
        size_t pls_sec = data.find("<key>Playlists</key>");
        if (pls_sec != std::string::npos) {
            std::string pchunk = data.substr(pls_sec, std::min<size_t>(4096, data.size() - pls_sec));
            std::string pn = read_xml_tag(pchunk, "Name");
            if (!pn.empty()) pl.title = pn;
        }
        size_t scan = (tracks_sec == std::string::npos) ? 0 : tracks_sec;
        size_t limit = (pls_sec != std::string::npos && pls_sec > scan) ? pls_sec : data.size();
        while (pl.tracks.size() < 1024) {
            size_t dp = data.find("<key>Track ID</key>", scan);
            if (dp == std::string::npos || dp >= limit) break;
            size_t de = data.find("</dict>", dp);
            if (de == std::string::npos || de > limit) break;
            std::string chunk = data.substr(dp, de - dp + 7);
            scan = de + 7;
            std::string nm = read_xml_tag(chunk, "Name");
            if (nm.empty()) continue;
            ArtistTrackItem tr{};
            copy_str(tr.title, sizeof(tr.title), nm);
            copy_str(tr.artist, sizeof(tr.artist), read_xml_tag(chunk, "Artist"));
            copy_str(tr.album, sizeof(tr.album), read_xml_tag(chunk, "Album"));
            tr.dur_ms = read_xml_int(chunk, "Total Time");
            pl.tracks.push_back(tr);
            pl.track_art_urls.emplace_back();
        }
        return !pl.tracks.empty();
    }

    const auto lines = split_lines(data);
    if (ext == ".csv") {
        pl.source = "CSV";
        auto parse_csv = [](const std::string& row) {
            std::vector<std::string> cols;
            std::string cur;
            bool q = false;
            for (size_t i = 0; i < row.size(); ++i) {
                char c = row[i];
                if (q) {
                    if (c == '"' && i + 1 < row.size() && row[i + 1] == '"') { cur.push_back('"'); ++i; }
                    else if (c == '"') q = false;
                    else cur.push_back(c);
                } else if (c == '"') q = true;
                else if (c == ',') { cols.push_back(cur); cur.clear(); }
                else cur.push_back(c);
            }
            cols.push_back(cur);
            return cols;
        };
        if (lines.size() > 1) {
            auto hdr = parse_csv(lines[0]);
            int ic_t = -1, ic_a = -1, ic_al = -1, ic_d = -1;
            for (int c = 0; c < (int)hdr.size(); ++c) {
                std::string low = hdr[c];
                for (char& ch : low) ch = (char)std::tolower((unsigned char)ch);
                if (ic_t < 0 && (low.find("track name") != std::string::npos || low == "name" || low == "title")) ic_t = c;
                else if (ic_a < 0 && low.find("artist") != std::string::npos) ic_a = c;
                else if (ic_al < 0 && low.find("album") != std::string::npos) ic_al = c;
                else if (ic_d < 0 && low.find("duration") != std::string::npos) ic_d = c;
            }
            if (ic_t >= 0) {
                for (size_t r = 1; r < lines.size() && pl.tracks.size() < 1024; ++r) {
                    auto cols = parse_csv(lines[r]);
                    if (ic_t >= (int)cols.size() || cols[ic_t].empty()) continue;
                    ArtistTrackItem tr{};
                    copy_str(tr.title, sizeof(tr.title), cols[ic_t]);
                    if (ic_a >= 0 && ic_a < (int)cols.size()) copy_str(tr.artist, sizeof(tr.artist), cols[ic_a]);
                    if (ic_al >= 0 && ic_al < (int)cols.size()) copy_str(tr.album, sizeof(tr.album), cols[ic_al]);
                    if (ic_d >= 0 && ic_d < (int)cols.size()) tr.dur_ms = (uint32_t)std::strtoul(cols[ic_d].c_str(), nullptr, 10);
                    pl.tracks.push_back(tr);
                    pl.track_art_urls.emplace_back();
                }
            }
        }
        return !pl.tracks.empty();
    }

    if (ext == ".txt") {
        pl.source = "Apple TXT";
        auto split_tab = [](const std::string& row) {
            std::vector<std::string> cols;
            size_t p = 0;
            while (p <= row.size()) {
                size_t t = row.find('\t', p);
                cols.push_back(t == std::string::npos ? row.substr(p) : row.substr(p, t - p));
                if (t == std::string::npos) break;
                p = t + 1;
            }
            return cols;
        };
        if (lines.size() > 1) {
            auto hdr = split_tab(lines[0]);
            int ic_t = -1, ic_a = -1, ic_al = -1, ic_tm = -1;
            for (int c = 0; c < (int)hdr.size(); ++c) {
                std::string low = hdr[c];
                for (char& ch : low) ch = (char)std::tolower((unsigned char)ch);
                if (ic_t < 0 && low == "name") ic_t = c;
                else if (ic_a < 0 && low == "artist") ic_a = c;
                else if (ic_al < 0 && low == "album") ic_al = c;
                else if (ic_tm < 0 && low == "time") ic_tm = c;
            }
            if (ic_t >= 0) {
                for (size_t r = 1; r < lines.size() && pl.tracks.size() < 1024; ++r) {
                    auto cols = split_tab(lines[r]);
                    if (ic_t >= (int)cols.size() || cols[ic_t].empty()) continue;
                    ArtistTrackItem tr{};
                    copy_str(tr.title, sizeof(tr.title), cols[ic_t]);
                    if (ic_a >= 0 && ic_a < (int)cols.size()) copy_str(tr.artist, sizeof(tr.artist), cols[ic_a]);
                    if (ic_al >= 0 && ic_al < (int)cols.size()) copy_str(tr.album, sizeof(tr.album), cols[ic_al]);
                    if (ic_tm >= 0 && ic_tm < (int)cols.size()) tr.dur_ms = (uint32_t)std::strtoul(cols[ic_tm].c_str(), nullptr, 10) * 1000u;
                    pl.tracks.push_back(tr);
                    pl.track_art_urls.emplace_back();
                }
            }
        }
        return !pl.tracks.empty();
    }

    // M3U / M3U8 fallback
    pl.source = "M3U";
    for (const auto& l : lines) {
        if (pl.tracks.size() >= 1024) break;
        if (l.rfind("#PLAYLIST:", 0) == 0) {
            std::string nm = trim_copy(l.substr(10));
            if (!nm.empty()) pl.title = nm;
            continue;
        }
        if (l.rfind("#EXTINF:", 0) == 0) {
            auto comma = l.find(',');
            if (comma != std::string::npos) {
                std::string info = trim_copy(l.substr(comma + 1));
                std::string ar, ti = info;
                auto dash = info.find(" - ");
                if (dash != std::string::npos) {
                    ar = trim_copy(info.substr(0, dash));
                    ti = trim_copy(info.substr(dash + 3));
                }
                if (!ti.empty()) {
                    ArtistTrackItem tr{};
                    copy_str(tr.title, sizeof(tr.title), ti);
                    copy_str(tr.artist, sizeof(tr.artist), ar);
                    pl.tracks.push_back(tr);
                    pl.track_art_urls.emplace_back();
                }
            }
        }
    }
    return !pl.tracks.empty();
}

void load_playlists_disk() {
    if (g_playlists_loaded.exchange(true) || g_dir.empty()) {
        publish_playlists_to_shm();
        return;
    }
    std::wstring pl_dir = g_dir + L"\\playlists";
    CreateDirectoryW(pl_dir.c_str(), nullptr);
    std::wstring path = g_dir + L"\\playlists.txt";
    std::vector<SavedPlaylist> list;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (f) {
        char buf[1024];
        while (std::fgets(buf, sizeof(buf), f)) {
            std::string line(buf);
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.rfind("[PL]\t", 0) == 0) {
                SavedPlaylist pl;
                size_t p1 = 5, p2 = line.find('\t', p1);
                if (p2 == std::string::npos) continue;
                pl.source = line.substr(p1, p2 - p1);
                size_t p3 = line.find('\t', p2 + 1);
                if (p3 == std::string::npos) continue;
                pl.title = line.substr(p2 + 1, p3 - (p2 + 1));
                size_t p4 = line.find('\t', p3 + 1);
                if (p4 == std::string::npos) {
                    pl.url = line.substr(p3 + 1);
                } else {
                    pl.url = line.substr(p3 + 1, p4 - (p3 + 1));
                    pl.artwork_url = line.substr(p4 + 1);
                }
                auto clean_art = [](std::string& u) {
                    while (!u.empty() && (u.back() == '}' || u.back() == ' ')) u.pop_back();
                };
                clean_art(pl.artwork_url);
                list.push_back(std::move(pl));
            } else if (line.rfind("[TR]\t", 0) == 0 && !list.empty()) {
                size_t p1 = 5, p2 = line.find('\t', p1);
                if (p2 == std::string::npos) continue;
                size_t p3 = line.find('\t', p2 + 1);
                if (p3 == std::string::npos) continue;
                size_t p4 = line.find('\t', p3 + 1);
                ArtistTrackItem tr{};
                std::string au, sid;
                copy_str(tr.artist, sizeof(tr.artist), line.substr(p1, p2 - p1));
                copy_str(tr.title, sizeof(tr.title), line.substr(p2 + 1, p3 - (p2 + 1)));
                if (p4 != std::string::npos) {
                    size_t p5 = line.find('\t', p4 + 1);
                    copy_str(tr.album, sizeof(tr.album), line.substr(p3 + 1, p4 - (p3 + 1)));
                    if (p5 == std::string::npos) {
                        tr.dur_ms = (uint32_t)std::strtoul(line.substr(p4 + 1).c_str(), nullptr, 10);
                    } else {
                        tr.dur_ms = (uint32_t)std::strtoul(line.substr(p4 + 1, p5 - (p4 + 1)).c_str(), nullptr, 10);
                        size_t p6 = line.find('\t', p5 + 1);
                        if (p6 == std::string::npos) {
                            au = line.substr(p5 + 1);
                        } else {
                            au = line.substr(p5 + 1, p6 - (p5 + 1));
                            sid = line.substr(p6 + 1);
                            while (!sid.empty() && (sid.back() == ' ' || sid.back() == '\r' || sid.back() == '\n')) sid.pop_back();
                        }
                        while (!au.empty() && (au.back() == '}' || au.back() == ' ')) au.pop_back();
                    }
                }
                if (!sid.empty() && tr.title[0] != '\0') {
                    const std::string disp = (tr.artist[0] != '\0') ? (std::string(tr.artist) + " - " + tr.title) : std::string(tr.title);
                    fm::YtTrack seeded;
                    seeded.id = sid;
                    seeded.title = tr.title;
                    seeded.artist = tr.artist;
                    seeded.duration = (tr.dur_ms > 0) ? (double(tr.dur_ms) / 1000.0) : 0.0;
                    seeded.art_url = au;
                    {
                        std::lock_guard<std::mutex> klk(g_yt_search_mu);
                        if (g_yt_search_cache.find(disp) == g_yt_search_cache.end()) {
                            g_yt_search_cache[disp] = seeded;
                        }
                    }
                    record_track_ids({seeded});
                }
                list.back().tracks.push_back(tr);
                list.back().track_art_urls.push_back(au);
                list.back().track_stream_ids.push_back(sid);
            }
        }
        std::fclose(f);
    }

    // Auto-import any exported .m3u/.m3u8/.xml/.txt/.csv playlists inside mods/iMedia/playlists
    WIN32_FIND_DATAW fd{};
    HANDLE hf = FindFirstFileW((pl_dir + L"\\*").c_str(), &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring wp = pl_dir + L"\\" + fd.cFileName;
            SavedPlaylist fpl;
            if (parse_local_playlist_file(wp, fpl)) {
                auto exists = std::find_if(list.begin(), list.end(), [&](const SavedPlaylist& s) { return s.url == fpl.url; });
                if (exists == list.end() && list.size() < 16) list.push_back(std::move(fpl));
            }
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
    }
    {
        std::lock_guard<std::mutex> lk(g_playlists_mu);
        g_saved_playlists = std::move(list);
    }
    publish_playlists_to_shm();
}

std::mutex g_pl_url_thumb_mu;
std::unordered_map<std::string, std::vector<uint8_t>> g_pl_url_thumb_cache;

void start_pl_art_window_thread(SavedPlaylist pl, uint32_t offset, uint64_t pl_req, bool load_hero) {
    std::thread([pl = std::move(pl), offset, pl_req, load_hero]() {
        try {
            if (load_hero && pl.artwork_url.rfind("https://", 0) == 0) {
                auto sl = pl.artwork_url.find('/', 8);
                if (sl != std::string::npos) {
                    std::vector<uint8_t> img_bytes, hero_rgba;
                    if (download_url_bytes(std::wstring(pl.artwork_url.begin() + 8, pl.artwork_url.begin() + sl).c_str(),
                                           std::wstring(pl.artwork_url.begin() + sl, pl.artwork_url.end()).c_str(), img_bytes) &&
                        fm::custom_logo_decode_rgba_mem(img_bytes.data(), img_bytes.size(), 128, 128, hero_rgba) &&
                        hero_rgba.size() == HERO_ART_BYTES) {
                        if (pl_req != g_pl_art_req_gen.load()) return;
                        std::lock_guard<std::mutex> alk(g_artist_mu);
                        if (g_artist_shm) {
                            std::memcpy(g_artist_shm->hero_art, hero_rgba.data(), HERO_ART_BYTES);
                            g_artist_shm->hero_art_ready = 1;
                            ++g_artist_shm->seq;
                        }
                    }
                }
            }
            const size_t ntr = std::min<size_t>(pl.tracks.size(), 1024);
            const size_t base = std::min<size_t>(offset, ntr);
            for (size_t rel = 0; rel < 64 && (base + rel) < ntr; ++rel) {
                if (pl_req != g_pl_art_req_gen.load()) return;
                const size_t i = base + rel;
                std::string au = (i < pl.track_art_urls.size()) ? pl.track_art_urls[i] : std::string();
                while (!au.empty() && (au.back() == '}' || au.back() == ' ')) au.pop_back();
                const std::string ckey = !au.empty() ? au
                    : (std::string("it|") + pl.tracks[i].artist + "|" + pl.tracks[i].title);
                std::vector<uint8_t> rgba;
                bool ok = false;
                bool missed_earlier = false;
                {
                    std::lock_guard<std::mutex> clk(g_pl_url_thumb_mu);
                    auto it = g_pl_url_thumb_cache.find(ckey);
                    if (it != g_pl_url_thumb_cache.end()) {
                        rgba = it->second;
                        ok = (rgba.size() == ART_THUMB_BYTES);
                        missed_earlier = !ok;
                    }
                }
                if (!ok && !missed_earlier) {
                    if (!au.empty()) {
                        ok = decode_url_thumb_64(au, rgba);
                    } else {
                        ok = fetch_itunes_thumb_64(pl.tracks[i].artist, pl.tracks[i].title, rgba);
                    }
                    std::lock_guard<std::mutex> clk(g_pl_url_thumb_mu);
                    if (g_pl_url_thumb_cache.size() > 1500) g_pl_url_thumb_cache.clear();
                    g_pl_url_thumb_cache[ckey] = ok ? rgba : std::vector<uint8_t>{};
                }
                if (ok && rgba.size() == ART_THUMB_BYTES) {
                    if (pl_req != g_pl_art_req_gen.load()) return;
                    std::lock_guard<std::mutex> alk(g_artist_mu);
                    if (g_artist_shm && g_artist_shm->pl_art_offset == (uint32_t)base) {
                        std::memcpy(g_artist_shm->pl_track_arts[rel], rgba.data(), ART_THUMB_BYTES);
                        g_artist_shm->pl_track_art_mask |= (1ull << rel);
                        ++g_artist_shm->seq;
                    }
                }
            }
        } catch (...) {
        }
    }).detach();
}

void open_saved_playlist(size_t idx) {
    SavedPlaylist pl;
    {
        std::lock_guard<std::mutex> lk(g_playlists_mu);
        if (idx >= g_saved_playlists.size()) return;
        pl = g_saved_playlists[idx];
    }
    if (!g_artist_shm) return;
    const uint64_t pl_req = ++g_pl_art_req_gen;
    {
        std::lock_guard<std::mutex> alk(g_artist_mu);
        copy_str(g_artist_shm->playlist_title, sizeof(g_artist_shm->playlist_title), pl.title);
        g_artist_shm->playlist_track_count = (uint32_t)std::min<size_t>(pl.tracks.size(), 1024);
        g_artist_shm->pl_art_offset = 0;
        g_artist_shm->pl_track_art_mask = 0;
        for (uint32_t i = 0; i < g_artist_shm->playlist_track_count; ++i) {
            g_artist_shm->playlist_tracks[i] = pl.tracks[i];
        }
        g_artist_shm->hero_art_ready = 0;
        copy_str(g_artist_shm->playlist_status, sizeof(g_artist_shm->playlist_status),
                 pl.tracks.empty() ? "No tracks found" : "");
        ++g_artist_shm->seq;
    }
    const bool pl_sc = (pl.source == "SoundCloud") || is_soundcloud_context_active();
    prewarm_catalog_tracks_async(pl.tracks, pl_sc, 6);
    start_pl_art_window_thread(std::move(pl), 0, pl_req, true);
}

void fetch_playlist_art_window(size_t idx, uint32_t offset) {
    SavedPlaylist pl;
    {
        std::lock_guard<std::mutex> lk(g_playlists_mu);
        if (idx >= g_saved_playlists.size()) return;
        pl = g_saved_playlists[idx];
    }
    if (!g_artist_shm) return;
    const uint32_t ntr = (uint32_t)std::min<size_t>(pl.tracks.size(), 1024);
    const uint32_t base = std::min<uint32_t>(offset, ntr);
    const uint64_t pl_req = ++g_pl_art_req_gen;
    {
        std::lock_guard<std::mutex> alk(g_artist_mu);
        g_artist_shm->pl_art_offset = base;
        g_artist_shm->pl_track_art_mask = 0;
        ++g_artist_shm->seq;
    }
    if (base < pl.tracks.size()) {
        std::vector<ArtistTrackItem> slice(pl.tracks.begin() + base,
                                           pl.tracks.begin() + std::min<size_t>(pl.tracks.size(), base + 6));
        const bool pl_sc = (pl.source == "SoundCloud") || is_soundcloud_context_active();
        prewarm_catalog_tracks_async(std::move(slice), pl_sc, 6);
    }
    start_pl_art_window_thread(std::move(pl), base, pl_req, false);
}

void import_playlist_from_url(const std::string& raw_url) {
    load_playlists_disk();
    std::string url = trim_copy(raw_url);
    if (url.size() >= 2 && url.front() == '"' && url.back() == '"') {
        url = url.substr(1, url.size() - 2);
    }
    if (url.empty() || !g_artist_shm) return;
    {
        std::lock_guard<std::mutex> alk(g_artist_mu);
        g_artist_shm->loading = 1;
        copy_str(g_artist_shm->playlist_status, sizeof(g_artist_shm->playlist_status), "Importing playlist...");
        ++g_artist_shm->seq;
    }
    std::thread([url]() {
        try {
        SavedPlaylist pl;
        pl.url = url;
        std::wstring wlocal(url.begin(), url.end());
        const bool is_local_file = (url.find("://") == std::string::npos) &&
                                   (GetFileAttributesW(wlocal.c_str()) != INVALID_FILE_ATTRIBUTES);
        const bool is_spotify = !is_local_file && (url.find("spotify.com/") != std::string::npos);
        const bool is_apple = !is_local_file && (url.find("music.apple.com/") != std::string::npos);
        const bool is_soundcloud = !is_local_file && (url.find("soundcloud.com/") != std::string::npos ||
                                                       url.find("on.soundcloud.com/") != std::string::npos);
        if (is_local_file) {
            parse_local_playlist_file(wlocal, pl);
        } else if (is_spotify) {
            pl.source = "Spotify";
            std::string id;
            std::string kind = "playlist";
            auto pos = url.find("playlist/");
            if (pos != std::string::npos) id = url.substr(pos + 9);
            else if ((pos = url.find("album/")) != std::string::npos) { kind = "album"; id = url.substr(pos + 6); }
            auto qm = id.find_first_of("?#/");
            if (qm != std::string::npos) id.resize(qm);
            if (!id.empty()) {
                std::wstring ep = L"/embed/" + std::wstring(kind.begin(), kind.end()) + L"/" + std::wstring(id.begin(), id.end());
                std::vector<uint8_t> hb;
                if (download_url_bytes(L"open.spotify.com", ep.c_str(), hb) && !hb.empty()) {
                    std::string html(hb.begin(), hb.end());
                    std::string nm = json_field_str(html, "name");
                    if (nm.empty()) nm = json_field_str(html, "title");
                    pl.title = nm.empty() ? "Spotify Playlist" : nm;
                    auto tl = html.find("\"trackList\"");
                    if (tl != std::string::npos) {
                        auto arr = html.find('[', tl);
                        if (arr != std::string::npos) {
                            int dep = 0; bool ins = false; size_t os = std::string::npos;
                            for (size_t p = arr; p < html.size() && pl.tracks.size() < 1024; ++p) {
                                char c = html[p];
                                if (ins) { if (c == '\\' && p + 1 < html.size()) ++p; else if (c == '"') ins = false; continue; }
                                if (c == '"') ins = true;
                                else if (c == '{') { if (dep == 0) os = p; ++dep; }
                                else if (c == '}') { if (dep > 0) --dep; if (dep == 0 && os != std::string::npos) {
                                    std::string o = html.substr(os, p - os + 1);
                                    ArtistTrackItem tr{};
                                    copy_str(tr.title, sizeof(tr.title), json_field_str(o, "title"));
                                    copy_str(tr.artist, sizeof(tr.artist), json_field_str(o, "subtitle"));
                                    tr.dur_ms = (uint32_t)json_field_u64(o, "duration");
                                    if (tr.title[0] != '\0') {
                                        pl.tracks.push_back(tr);
                                        pl.track_art_urls.emplace_back();
                                    }
                                    os = std::string::npos;
                                }} else if (c == ']' && dep == 0) break;
                            }
                        }
                    }
                    auto ip = html.find("https://i.scdn.co/image/");
                    if (ip != std::string::npos) {
                        auto ie = html.find('"', ip);
                        if (ie != std::string::npos) pl.artwork_url = html.substr(ip, ie - ip);
                    }
                }
            }
        } else if (is_apple) {
            pl.source = "Apple";
            auto sl = url.find('/', 8);
            if (sl != std::string::npos) {
                std::string host = url.substr(8, sl - 8);
                std::string p = url.substr(sl);
                std::vector<uint8_t> hb;
                if (download_url_bytes(std::wstring(host.begin(), host.end()).c_str(),
                                       std::wstring(p.begin(), p.end()).c_str(), hb) && !hb.empty()) {
                    std::string html(hb.begin(), hb.end());
                    auto og = html.find("og:title\" content=\"");
                    if (og != std::string::npos) {
                        og += 19; auto e = html.find('"', og);
                        if (e != std::string::npos) pl.title = html_unescape(json_unescape(html.substr(og, e - og)));
                    }
                    auto trim_suffix = [&](const std::string& suf) {
                        if (pl.title.size() > suf.size() &&
                            pl.title.compare(pl.title.size() - suf.size(), suf.size(), suf) == 0) {
                            pl.title.resize(pl.title.size() - suf.size());
                        }
                    };
                    trim_suffix(" on Apple Music");
                    trim_suffix(" - Apple Music");
                    if (pl.title.empty()) pl.title = "Apple Music Playlist";
                    auto oi = html.find("og:image\" content=\"");
                    if (oi != std::string::npos) {
                        oi += 19; auto e = html.find('"', oi);
                        if (e != std::string::npos) pl.artwork_url = html.substr(oi, e - oi);
                    }

                    // Primary Apple Music SSR format: serialized-server-data "track-lockup - "
                    size_t scan = 0;
                    const char* tl_pat = "\"id\":\"track-lockup - ";
                    while (pl.tracks.size() < 1024) {
                        size_t tp = html.find(tl_pat, scan);
                        if (tp == std::string::npos) break;
                        size_t nxt = html.find(tl_pat, tp + 20);
                        size_t seg_len = std::min<size_t>((nxt == std::string::npos ? html.size() : nxt) - (tp + 20), 8192);
                        std::string seg = html.substr(tp + 20, seg_len);
                        scan = tp + 20;

                        ArtistTrackItem tr{};
                        copy_str(tr.title, sizeof(tr.title), json_field_str(seg, "title"));
                        if (tr.title[0] == '\0') continue;
                        tr.dur_ms = (uint32_t)json_field_u64(seg, "duration");
                        size_t sub_p = seg.find("\"subtitleLinks\"");
                        if (sub_p != std::string::npos) {
                            copy_str(tr.artist, sizeof(tr.artist), json_field_str(seg.substr(sub_p), "title"));
                        }
                        size_t ter_p = seg.find("\"tertiaryLinks\"");
                        if (ter_p != std::string::npos) {
                            copy_str(tr.album, sizeof(tr.album), json_field_str(seg.substr(ter_p), "title"));
                        }
                        std::string au;
                        size_t art_p = seg.find("\"artwork\"");
                        if (art_p != std::string::npos) {
                            au = json_field_str(seg.substr(art_p, std::min<size_t>(600, seg.size() - art_p)), "url");
                            auto rw = au.find("{w}x{h}bb.{f}");
                            if (rw != std::string::npos) {
                                au.replace(rw, 13, "120x120bb.jpg");
                            } else {
                                size_t pw = au.find("{w}"); if (pw != std::string::npos) au.replace(pw, 3, "120");
                                size_t ph = au.find("{h}"); if (ph != std::string::npos) au.replace(ph, 3, "120");
                                size_t pf = au.find("{f}"); if (pf != std::string::npos) au.replace(pf, 3, "jpg");
                            }
                        }
                        pl.tracks.push_back(tr);
                        pl.track_art_urls.push_back(au);
                        if (pl.artwork_url.empty() && !au.empty()) pl.artwork_url = au;
                    }

                    // Paginate beyond Apple Music's 300-track HTML SSR cap via amp-api + MusicKit JWT
                    if (pl.tracks.size() >= 250 && pl.tracks.size() < 1024) {
                        std::string storefront = "us";
                        std::string pl_id;
                        if (p.size() > 4 && p[0] == '/' && p[3] == '/') storefront = p.substr(1, 2);
                        size_t plp = p.find("/pl.");
                        if (plp != std::string::npos) {
                            pl_id = p.substr(plp + 1);
                            auto qm = pl_id.find_first_of("?#/");
                            if (qm != std::string::npos) pl_id.resize(qm);
                        }
                        std::string js_rel;
                        size_t aj = html.find("/assets/index~");
                        if (aj != std::string::npos) {
                            size_t je = html.find(".js", aj);
                            if (je != std::string::npos && je - aj < 128) js_rel = html.substr(aj, je + 3 - aj);
                        }
                        std::string jwt;
                        if (!pl_id.empty() && !js_rel.empty()) {
                            std::vector<uint8_t> js_b;
                            if (download_url_bytes(std::wstring(host.begin(), host.end()).c_str(),
                                                   std::wstring(js_rel.begin(), js_rel.end()).c_str(), js_b) && !js_b.empty()) {
                                std::string jss(js_b.begin(), js_b.end());
                                size_t scan_j = 0;
                                while (true) {
                                    size_t jp = jss.find("eyJ", scan_j);
                                    if (jp == std::string::npos) break;
                                    size_t je = jp;
                                    int dots = 0;
                                    while (je < jss.size() && je - jp < 600) {
                                        char c = jss[je];
                                        if (c == '.') { ++dots; ++je; }
                                        else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') ++je;
                                        else break;
                                    }
                                    if (dots == 2 && je - jp > 80) {
                                        jwt = jss.substr(jp, je - jp);
                                        break;
                                    }
                                    scan_j = jp + 3;
                                }
                            }
                        }
                        if (!jwt.empty()) {
                            std::string hdrs_s = "Authorization: Bearer " + jwt + "\r\nOrigin: https://music.apple.com\r\n";
                            std::wstring hdrs(hdrs_s.begin(), hdrs_s.end());
                            std::string api_path = "/v1/catalog/" + storefront + "/playlists/" + pl_id +
                                "/tracks?offset=" + std::to_string(pl.tracks.size()) + "&limit=100";
                            while (!api_path.empty() && pl.tracks.size() < 1024) {
                                std::vector<uint8_t> jb;
                                if (!download_url_bytes_hdrs(L"amp-api.music.apple.com",
                                        std::wstring(api_path.begin(), api_path.end()).c_str(), hdrs.c_str(), jb) || jb.empty()) {
                                    break;
                                }
                                std::string js(jb.begin(), jb.end());
                                size_t ap_scan = 0;
                                size_t added_page = 0;
                                while (pl.tracks.size() < 1024) {
                                    size_t ap = js.find("\"attributes\":{", ap_scan);
                                    if (ap == std::string::npos) break;
                                    size_t brace = ap + 13;
                                    int dep = 0; bool ins = false;
                                    size_t ae = js.size();
                                    for (size_t k = brace; k < js.size(); ++k) {
                                        char c = js[k];
                                        if (ins) { if (c == '\\' && k + 1 < js.size()) ++k; else if (c == '"') ins = false; continue; }
                                        if (c == '"') ins = true;
                                        else if (c == '{') ++dep;
                                        else if (c == '}' && --dep == 0) { ae = k + 1; break; }
                                    }
                                    if (ae <= brace) break;
                                    ap_scan = ae;
                                    std::string attr = js.substr(brace, ae - brace);
                                    ArtistTrackItem tr{};
                                    copy_str(tr.title, sizeof(tr.title), json_field_str(attr, "name"));
                                    if (tr.title[0] == '\0') continue;
                                    copy_str(tr.artist, sizeof(tr.artist), json_field_str(attr, "artistName"));
                                    copy_str(tr.album, sizeof(tr.album), json_field_str(attr, "albumName"));
                                    tr.dur_ms = (uint32_t)json_field_u64(attr, "durationInMillis");
                                    std::string au;
                                    size_t artp = attr.find("\"artwork\":{");
                                    if (artp != std::string::npos) {
                                        au = json_field_str(attr.substr(artp, std::min<size_t>(600, attr.size() - artp)), "url");
                                        size_t pw = au.find("{w}"); if (pw != std::string::npos) au.replace(pw, 3, "120");
                                        size_t ph = au.find("{h}"); if (ph != std::string::npos) au.replace(ph, 3, "120");
                                        size_t pf = au.find("{f}"); if (pf != std::string::npos) au.replace(pf, 3, "jpg");
                                    }
                                    pl.tracks.push_back(tr);
                                    pl.track_art_urls.push_back(au);
                                    ++added_page;
                                }
                                if (added_page == 0) break;
                                std::string next_p = json_field_str(js, "next");
                                if (next_p.rfind("/v1/", 0) == 0 && next_p.find("limit=") == std::string::npos) {
                                    next_p += (next_p.find('?') == std::string::npos) ? "?limit=100" : "&limit=100";
                                }
                                api_path = (next_p.rfind("/v1/", 0) == 0) ? next_p : std::string();
                            }
                            logf("imedia: apple playlist '%s' paginated -> %zu total tracks", pl.title.c_str(), pl.tracks.size());
                        }
                    }

                    // Legacy HTML fallback
                    scan = 0;
                    while (pl.tracks.empty() && pl.tracks.size() < 1024) {
                        size_t tp = html.find("\"songName\":\"", scan);
                        bool use_title = false;
                        if (tp == std::string::npos) {
                            tp = html.find("\"@type\":\"MusicRecording\"", scan);
                            if (tp == std::string::npos) break;
                            use_title = true;
                        }
                        std::string seg = html.substr(tp, std::min<size_t>(600, html.size() - tp));
                        scan = tp + 16;
                        ArtistTrackItem tr{};
                        if (use_title) {
                            copy_str(tr.title, sizeof(tr.title), json_field_str(seg, "name"));
                            size_t ba = seg.find("\"byArtist\"");
                            if (ba != std::string::npos) {
                                copy_str(tr.artist, sizeof(tr.artist), json_field_str(seg.substr(ba), "name"));
                            }
                        } else {
                            copy_str(tr.title, sizeof(tr.title), json_field_str(seg, "songName"));
                            copy_str(tr.artist, sizeof(tr.artist), json_field_str(seg, "artistName"));
                        }
                        if (tr.title[0] != '\0') {
                            pl.tracks.push_back(tr);
                            pl.track_art_urls.emplace_back();
                        }
                    }
                }
            }
        } else if (is_soundcloud) {
            pl.source = "SoundCloud";
            std::vector<fm::YtTrack> sc_found;
            if (fm::sc_resolve_playlist_url(logf, url, pl.title, pl.artwork_url, sc_found) && !sc_found.empty()) {
                for (const auto& t : sc_found) {
                    if (pl.tracks.size() >= 1024) break;
                    ArtistTrackItem tr{};
                    copy_str(tr.title, sizeof(tr.title), t.title);
                    copy_str(tr.artist, sizeof(tr.artist), t.artist);
                    tr.dur_ms = (uint32_t)(t.duration * 1000.0 + 0.5);
                    if (tr.title[0] == '\0') continue;
                    pl.tracks.push_back(tr);
                    pl.track_art_urls.push_back(t.art_url);
                    pl.track_stream_ids.push_back(t.id);
                    const std::string disp = (tr.artist[0] != '\0') ? (std::string(tr.artist) + " - " + tr.title) : std::string(tr.title);
                    {
                        std::lock_guard<std::mutex> klk(g_yt_search_mu);
                        g_yt_search_cache[disp] = t;
                    }
                    record_track_ids({t});
                }
            }
            if (pl.tracks.empty()) {
                fm::YtConfig cfg;
                cfg.dir = g_dir;
                cfg.auto_download = true;
                cfg.auto_update = false;
                cfg.cache_mb = 2048;
                fm::yt_resolve_query(logf, cfg, url, [&](std::vector<fm::YtTrack> found) {
                    for (const auto& t : found) {
                        if (pl.tracks.size() >= 1024) break;
                        ArtistTrackItem tr{};
                        copy_str(tr.title, sizeof(tr.title), t.title);
                        copy_str(tr.artist, sizeof(tr.artist), t.artist);
                        tr.dur_ms = (uint32_t)(t.duration * 1000.0);
                        pl.tracks.push_back(tr);
                        pl.track_art_urls.push_back(t.art_url);
                        pl.track_stream_ids.push_back(t.id);
                    }
                });
            }
            if (pl.title.empty()) {
                pl.title = pl.tracks.empty() ? "SoundCloud Playlist"
                    : (pl.tracks[0].artist[0] == '\0' ? std::string(pl.tracks[0].title)
                                                      : (std::string(pl.tracks[0].artist) + " Mix"));
            }
            if (pl.artwork_url.empty() && !pl.track_art_urls.empty()) pl.artwork_url = pl.track_art_urls[0];
        } else {
            pl.source = "YouTube";
            fm::YtConfig cfg;
            cfg.dir = g_dir;
            cfg.auto_download = true;
            cfg.auto_update = false;
            cfg.cache_mb = 2048;
            fm::yt_resolve_query(logf, cfg, url, [&](std::vector<fm::YtTrack> found) {
                for (const auto& t : found) {
                    if (pl.tracks.size() >= 1024) break;
                    ArtistTrackItem tr{};
                    copy_str(tr.title, sizeof(tr.title), t.title);
                    copy_str(tr.artist, sizeof(tr.artist), t.artist);
                    tr.dur_ms = (uint32_t)(t.duration * 1000.0);
                    pl.tracks.push_back(tr);
                    const std::string au = t.id.size() == 11 ? ("https://i.ytimg.com/vi/" + t.id + "/mqdefault.jpg") : std::string();
                    pl.track_art_urls.push_back(au);
                    pl.track_stream_ids.push_back(t.id);
                    if (!t.id.empty() && tr.title[0] != '\0') {
                        const std::string disp = (tr.artist[0] != '\0') ? (std::string(tr.artist) + " - " + tr.title) : std::string(tr.title);
                        {
                            std::lock_guard<std::mutex> klk(g_yt_search_mu);
                            g_yt_search_cache[disp] = t;
                        }
                        record_track_ids({t});
                    }
                }
            });
            pl.title = pl.tracks.empty() ? std::string("YouTube Playlist")
                : (pl.tracks[0].artist[0] == '\0' ? std::string(pl.tracks[0].title)
                                                  : (std::string(pl.tracks[0].artist) + " Mix"));
            if (pl.artwork_url.empty() && !pl.track_art_urls.empty()) pl.artwork_url = pl.track_art_urls[0];
        }

        if (pl.title.empty() || pl.tracks.empty()) {
            std::lock_guard<std::mutex> alk(g_artist_mu);
            if (g_artist_shm) {
                g_artist_shm->loading = 0;
                copy_str(g_artist_shm->playlist_status, sizeof(g_artist_shm->playlist_status),
                         "Need public URL or .xml/.m3u8 file in mods/iMedia/playlists");
                ++g_artist_shm->seq;
            }
            return;
        }
        {
            auto canonical_pl = [](const std::string& u) -> std::string {
                auto q = u.find_first_of("?#");
                std::string s = (q == std::string::npos) ? u : u.substr(0, q);
                while (!s.empty() && s.back() == '/') s.pop_back();
                return s;
            };
            const std::string want_canon = canonical_pl(pl.url);
            std::lock_guard<std::mutex> lk(g_playlists_mu);
            g_saved_playlists.erase(std::remove_if(g_saved_playlists.begin(), g_saved_playlists.end(),
                                                   [&](const SavedPlaylist& s) {
                                                       return s.url == pl.url || canonical_pl(s.url) == want_canon;
                                                   }),
                                    g_saved_playlists.end());
            g_saved_playlists.insert(g_saved_playlists.begin(), pl);
            if (g_saved_playlists.size() > 16) g_saved_playlists.resize(16);
        }
        save_playlists_disk();
        {
            std::lock_guard<std::mutex> alk(g_artist_mu);
            if (g_artist_shm) {
                g_artist_shm->loading = 0;
                copy_str(g_artist_shm->playlist_status, sizeof(g_artist_shm->playlist_status), "");
            }
        }
        publish_playlists_to_shm();
        } catch (...) {
            std::lock_guard<std::mutex> alk(g_artist_mu);
            if (g_artist_shm) {
                g_artist_shm->loading = 0;
                copy_str(g_artist_shm->playlist_status, sizeof(g_artist_shm->playlist_status), "Import failed");
                ++g_artist_shm->seq;
            }
        }
    }).detach();
}

std::string json_field_multiline(const std::string& obj, const char* key) {
    std::string pat = std::string("\"") + key + "\":\"";
    size_t p = obj.find(pat);
    if (p == std::string::npos) return {};
    p += pat.size();
    std::string out;
    for (; p < obj.size(); ++p) {
        if (obj[p] == '\\' && p + 1 < obj.size()) {
            char n = obj[++p];
            if (n == 'n') out.push_back('\n');
            else if (n == 'r') {}
            else if (n == 't') out.push_back(' ');
            else if (n == '"' || n == '\\' || n == '/') out.push_back(n);
            else if (n == 'u' && p + 4 < obj.size()) {
                unsigned cp = 0;
                for (int k = 1; k <= 4; ++k) {
                    char h = obj[p + k];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                }
                p += 4;
                if (cp < 0x80) out.push_back((char)cp);
                else if (cp < 0x800) {
                    out.push_back((char)(0xC0 | (cp >> 6)));
                    out.push_back((char)(0x80 | (cp & 0x3F)));
                } else {
                    out.push_back((char)(0xE0 | (cp >> 12)));
                    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back((char)(0x80 | (cp & 0x3F)));
                }
            }
        } else if (obj[p] == '"') {
            break;
        } else {
            out.push_back(obj[p]);
        }
    }
    return out;
}

std::string sanitize_lyric_text(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    bool prev_sp = false;
    for (size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        // Normalize UTF-8 NBSP (C2 A0) -> ASCII space, and full-width CJK parens （ ） (EF BC 88/89) -> '(' / ')'
        if (c == 0xC2 && i + 1 < raw.size() && static_cast<unsigned char>(raw[i + 1]) == 0xA0) {
            ++i;
            if (!prev_sp && !out.empty()) {
                out.push_back(' ');
                prev_sp = true;
            }
            continue;
        }
        if (c == 0xEF && i + 2 < raw.size() && static_cast<unsigned char>(raw[i + 1]) == 0xBC) {
            const unsigned char b2 = static_cast<unsigned char>(raw[i + 2]);
            if (b2 == 0x88 || b2 == 0x89) {
                i += 2;
                out.push_back(b2 == 0x88 ? '(' : ')');
                prev_sp = false;
                continue;
            }
        }
        if (c == '~') {
            out.push_back('-');
            prev_sp = false;
        } else if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!prev_sp && !out.empty()) {
                out.push_back(' ');
                prev_sp = true;
            }
        } else if (c >= 0x20) {
            out.push_back((char)c);
            prev_sp = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// Exact 2-line visual width wrapper using the game's phone font metrics (~0.30 em narrow, ~0.68 em caps/digits/M/W, ~0.56 em lower)
// so a lyric phrase NEVER wraps onto a 3rd visual line or triggers height-overflow "..." truncation!
size_t lyric_wrap_split_pos(const std::string& txt, size_t s0) {
    auto char_em = [](unsigned char ch) -> double {
        if (ch == ' ' || ch == '.' || ch == ',' || ch == ':' || ch == ';' || ch == '!' ||
            ch == '|' || ch == 'i' || ch == 'l' || ch == '\'') return 0.31;
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
            ch == '@' || ch == '_' || ch == 'm' || ch == 'w') return 0.69;
        return 0.57;
    };
    // At PointSize 47 inside width 764 px, one visual line holds ~16.4 em (~28 avg chars) with swell headroom.
    // Simulate greedy 2-line word-wrap at line_cap_em = 15.6 em and max 54 chars so full sentences stay together
    // as one clean 2-line Apple Music lyric instead of chopping off awkward 1-word orphan lines!
    constexpr double kLineCapEm = 15.6;
    constexpr size_t kHardMaxChars = 54;
    const size_t n = txt.size();
    if (s0 >= n) return n;

    int line_no = 1;
    double cur_line_em = 0.0;
    size_t p = s0;
    size_t last_good_end = s0;
    while (p < n) {
        while (p < n && txt[p] == ' ') ++p;
        if (p >= n) {
            last_good_end = n;
            break;
        }
        size_t w0 = p;
        double w_em = 0.0;
        while (p < n && txt[p] != ' ') {
            w_em += char_em((unsigned char)txt[p]);
            ++p;
        }
        // Single extra-long unbroken token
        if (p - s0 > kHardMaxChars && last_good_end == s0) {
            return std::min(n, s0 + 34);
        }
        const double sp_em = (cur_line_em > 0.0) ? 0.31 : 0.0;
        if (cur_line_em + sp_em + w_em <= kLineCapEm) {
            cur_line_em += sp_em + w_em;
        } else if (line_no == 1 && w_em <= kLineCapEm * 1.15) {
            line_no = 2;
            cur_line_em = w_em;
        } else {
            return (last_good_end > s0) ? last_good_end : std::min(n, w0 > s0 ? w0 : (s0 + 34));
        }
        if (p - s0 > kHardMaxChars && last_good_end > s0) {
            return last_good_end;
        }
        last_good_end = p;
    }
    return (last_good_end > s0) ? last_good_end : n;
}

void wrap_and_append_lyric(std::vector<LyricsLineRaw>& out, uint32_t tms, const std::string& raw_line) {
    std::string line = sanitize_lyric_text(trim_copy(raw_line));
    if (line.empty()) return;
    size_t s0 = 0;
    while (s0 < line.size() && out.size() < 220) {
        while (s0 < line.size() && line[s0] == ' ') ++s0;
        if (s0 >= line.size()) break;
        size_t s1 = lyric_wrap_split_pos(line, s0);
        while (s1 > s0 && line[s1 - 1] == ' ') --s1;
        if (s1 <= s0) break;
        LyricsLineRaw item{};
        item.time_ms = tms;
        copy_str(item.text, sizeof(item.text), line.substr(s0, s1 - s0));
        out.push_back(item);
        s0 = s1;
    }
}

void synthesize_words_for_lrc_lines(std::vector<LyricsLineRaw>& lines, std::vector<LyricWordRaw>& out_words) {
    out_words.clear();
    const size_t n = lines.size();
    auto count_syllables = [](const std::string& w, bool& has_clause_pause) -> uint32_t {
        has_clause_pause = false;
        uint32_t syl = 0;
        bool prev_v = false;
        size_t alpha_n = 0;
        char last_alpha = 0;
        for (unsigned char uc : w) {
            if (uc == ',' || uc == ';' || uc == ':' || uc == '?' || uc == '!') has_clause_pause = true;
            char c = (char)std::tolower(uc);
            if (c >= 'a' && c <= 'z') {
                ++alpha_n;
                last_alpha = c;
                const bool v = (c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'y');
                if (v && !prev_v) ++syl;
                prev_v = v;
            } else if (c >= '0' && c <= '9') {
                ++syl;
                prev_v = false;
            } else if (c != '\'') {
                prev_v = false;
            }
        }
        if (alpha_n >= 4 && last_alpha == 'e' && syl > 1) --syl;
        return std::max<uint32_t>(1u, syl);
    };
    for (size_t i = 0; i < n && out_words.size() < 2400;) {
        // Group consecutive wrapped sub-lines that share the exact same LRC timestamp
        size_t j = i + 1;
        while (j < n && lines[j].time_ms == lines[i].time_ms) ++j;
        const uint32_t t0 = lines[i].time_ms;
        const uint32_t next_t = (j < n && lines[j].time_ms > t0) ? lines[j].time_ms : (t0 + 3000u);
        const uint32_t gap = (next_t > t0) ? (next_t - t0) : 400u;

        struct SpanWord {
            size_t line_idx;
            uint16_t char_end;
            uint32_t nat_ms;
            uint32_t pause_after_ms;
        };
        std::vector<SpanWord> group_words;
        uint32_t sum_nat = 0;
        for (size_t li = i; li < j; ++li) {
            const std::string txt = lines[li].text;
            if (txt.empty() || txt == "...") continue;
            size_t p = 0;
            while (p < txt.size()) {
                while (p < txt.size() && txt[p] == ' ') ++p;
                if (p >= txt.size()) break;
                size_t w0 = p;
                while (p < txt.size() && txt[p] != ' ') ++p;
                std::string w_tok = txt.substr(w0, p - w0);
                while (p < txt.size() && txt[p] == ' ') ++p;
                bool clause_p = false;
                const uint32_t syl = count_syllables(w_tok, clause_p);
                const uint32_t nat = std::clamp<uint32_t>(52u + syl * 175u, 135u, 650u);
                const uint32_t p_after = (clause_p && p < txt.size()) ? 185u : 0u;
                group_words.push_back({li, (uint16_t)std::min<size_t>(p, 107), nat, p_after});
                sum_nat += nat + p_after;
            }
        }
        if (!group_words.empty() && sum_nat > 0) {
            // Reserve natural end-of-bar vocal breath (~16% of gap, 180..420 ms) so LRC lines finish cleanly before the next line!
            const uint32_t breath_ms = (gap >= 1100u) ? std::clamp<uint32_t>(gap * 16u / 100u, 180u, 420u) : 75u;
            const uint32_t max_sing = (gap > breath_ms + 110u) ? (gap - breath_ms) : std::max<uint32_t>(110u, gap > 45u ? (gap - 45u) : gap);
            uint32_t sing_dur = std::min<uint32_t>(max_sing, sum_nat);
            if (max_sing > sum_nat) {
                // Stretch melodic sung line-LRC bars smoothly across the vocal phrase while capping multi-second instrumental breaks!
                const uint32_t slow_cap = sum_nat + static_cast<uint32_t>(group_words.size()) * 250u + 300u;
                const uint32_t target_slow = std::min<uint32_t>(max_sing, slow_cap);
                if (target_slow > sum_nat) {
                    sing_dur = sum_nat + ((target_slow - sum_nat) * 72u) / 100u;
                }
            }
            uint32_t acc = 0;
            size_t prev_li = i;
            for (size_t wi = 0; wi < group_words.size() && out_words.size() < 2400; ++wi) {
                const auto& gw = group_words[wi];
                const uint32_t b_off = (uint32_t)((uint64_t)acc * sing_dur / sum_nat);
                const uint32_t w_end_acc = acc + gw.nat_ms;
                acc += gw.nat_ms + gw.pause_after_ms;
                const uint32_t e_off = (wi + 1 == group_words.size())
                    ? sing_dur
                    : (uint32_t)((uint64_t)w_end_acc * sing_dur / sum_nat);
                const uint32_t b_ms = t0 + b_off;
                const uint32_t e_ms = std::max<uint32_t>(b_ms + 30u, t0 + e_off);
                if (gw.line_idx > i && gw.line_idx != prev_li) {
                    lines[gw.line_idx].time_ms = b_ms;
                    prev_li = gw.line_idx;
                }
                out_words.push_back({(uint16_t)gw.line_idx, gw.char_end, b_ms, e_ms});
            }
        }
        i = j;
    }
}

namespace {
std::mutex g_mxm_tok_mu;
std::string g_mxm_token;
std::string g_mxm_guid;
uint64_t g_mxm_last_refresh_ms = 0;

std::string make_mxm_guid() {
    uint64_t a = GetTickCount64() ^ ((uint64_t)GetCurrentProcessId() << 32) ^ 0xA53C9E471B2D860FULL;
    uint64_t b = (uint64_t)(uintptr_t)&g_mxm_tok_mu ^ 0x6D2B79F5E1C34A89ULL;
    auto mix = [](uint64_t& x) {
        x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ULL;
        x ^= x >> 27; x *= 0x94D049BB133111EBULL;
        x ^= x >> 31;
    };
    mix(a); mix(b);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%08x-%04x-4%03x-%04x-%012llx",
                  (unsigned)(a >> 32), (unsigned)((a >> 16) & 0xFFFF),
                  (unsigned)(a & 0x0FFF),
                  (unsigned)(0x8000 | ((b >> 48) & 0x3FFF)),
                  (unsigned long long)(b & 0xFFFFFFFFFFFFULL));
    return buf;
}

std::wstring mxm_token_cache_path() {
    if (!g_dir.empty()) {
        CreateDirectoryW(g_dir.c_str(), nullptr);
        return g_dir + L"\\musixmatch_token.txt";
    }
    return L"musixmatch_token.txt";
}

std::string get_mxm_token(bool force_refresh) {
    static constexpr const char* kSeedToken = "261221e5be3f86bfdab2b6e1295d09f253679c31c970f84af1bdb0";
    std::lock_guard<std::mutex> lk(g_mxm_tok_mu);
    if (g_mxm_guid.empty()) g_mxm_guid = make_mxm_guid();

    const std::wstring cpath = mxm_token_cache_path();
    if (!force_refresh && g_mxm_token.empty()) {
        FILE* f = _wfopen(cpath.c_str(), L"rb");
        if (f) {
            char line[256]{};
            if (std::fgets(line, sizeof(line), f)) {
                std::string t = trim_copy(line);
                if (t.size() >= 40 && t.find("0000000") == std::string::npos) {
                    g_mxm_token = t;
                }
            }
            if (std::fgets(line, sizeof(line), f)) {
                std::string g = trim_copy(line);
                if (g.size() >= 20) g_mxm_guid = g;
            }
            std::fclose(f);
        }
        if (g_mxm_token.empty()) {
            g_mxm_token = kSeedToken;
            if (FILE* fw = _wfopen(cpath.c_str(), L"wb")) {
                std::fprintf(fw, "%s\n%s\n", g_mxm_token.c_str(), g_mxm_guid.c_str());
                std::fclose(fw);
            }
        }
    }
    if (!force_refresh && !g_mxm_token.empty()) return g_mxm_token;

    const uint64_t now = GetTickCount64();
    if (g_mxm_last_refresh_ms != 0 && (now - g_mxm_last_refresh_ms) < 8000ULL && !g_mxm_token.empty()) {
        return g_mxm_token;
    }
    g_mxm_last_refresh_ms = now;
    g_mxm_guid = make_mxm_guid();
    std::wstring hdrs = L"User-Agent: Dalvik/2.1.0 (Linux; U; Android 13; Pixel 7)\r\nCookie: AWSELB=0; x-mxm-token-guid=" +
                        std::wstring(g_mxm_guid.begin(), g_mxm_guid.end()) + L"\r\n";
    std::vector<uint8_t> resp;
    if (download_url_bytes_hdrs(L"apic.musixmatch.com",
                                L"/ws/1.1/token.get?app_id=android-player-v1.0&user_language=en&format=json",
                                hdrs.c_str(), resp) && !resp.empty()) {
        std::string js(resp.begin(), resp.end());
        std::string tok = json_field_str(js, "user_token");
        if (tok.size() >= 40 && tok.find("0000000") == std::string::npos) {
            g_mxm_token = tok;
            if (FILE* fw = _wfopen(cpath.c_str(), L"wb")) {
                std::fprintf(fw, "%s\n%s\n", g_mxm_token.c_str(), g_mxm_guid.c_str());
                std::fclose(fw);
            }
            logf("imedia: refreshed Musixmatch token (%zu chars)", g_mxm_token.size());
        }
    }
    if (g_mxm_token.empty()) g_mxm_token = kSeedToken;
    return g_mxm_token;
}

struct LrcAnchorLine {
    uint32_t tms;
    std::string text;
    std::string norm;
};

std::string norm_lyric_alnum(const std::string& s) {
    std::string r;
    r.reserve(s.size());
    for (unsigned char uc : s) {
        char c = (char)std::tolower(uc);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) r.push_back(c);
    }
    return r;
}

std::vector<LrcAnchorLine> parse_lrc_anchor_lines(const std::string& lrc) {
    std::vector<LrcAnchorLine> out;
    size_t lp = 0;
    while (lp < lrc.size()) {
        size_t nl = lrc.find('\n', lp);
        std::string ln = (nl == std::string::npos) ? lrc.substr(lp) : lrc.substr(lp, nl - lp);
        lp = (nl == std::string::npos) ? lrc.size() : (nl + 1);
        size_t lb = ln.find('['), rb = (lb != std::string::npos) ? ln.find(']', lb) : std::string::npos;
        if (lb == std::string::npos || rb == std::string::npos || rb <= lb + 3) continue;
        std::string ts = trim_copy(ln.substr(lb + 1, rb - lb - 1));
        auto col = ts.find(':');
        if (col == std::string::npos || col == 0 || col + 1 >= ts.size()) continue;
        char* endp = nullptr;
        unsigned mm = (unsigned)std::strtoul(ts.substr(0, col).c_str(), &endp, 10);
        if (!endp || *endp != '\0') continue;
        double ss = std::strtod(ts.substr(col + 1).c_str(), nullptr);
        uint32_t tms = (uint32_t)(mm * 60000u + (unsigned)(ss * 1000.0 + 0.5));
        std::string body = (rb + 1 < ln.size()) ? sanitize_lyric_text(trim_copy(ln.substr(rb + 1))) : std::string();
        std::string nm = norm_lyric_alnum(body);
        if (!body.empty() && !nm.empty()) {
            out.push_back({tms, std::move(body), std::move(nm)});
        }
    }
    if (out.empty() && !lrc.empty()) {
        // Plain-text uncensored fallback (tms == UINT32_MAX -> strict anchor-word matching in uncensor_phrase_stream_from_lrc)
        lp = 0;
        while (lp < lrc.size()) {
            size_t nl = lrc.find('\n', lp);
            std::string ln = (nl == std::string::npos) ? lrc.substr(lp) : lrc.substr(lp, nl - lp);
            lp = (nl == std::string::npos) ? lrc.size() : (nl + 1);
            std::string body = sanitize_lyric_text(trim_copy(ln));
            std::string nm = norm_lyric_alnum(body);
            if (!body.empty() && !nm.empty()) {
                out.push_back({UINT32_MAX, std::move(body), std::move(nm)});
            }
        }
    }
    return out;
}

bool is_censored_lyric_word(const std::string& tok) {
    if (tok.empty()) return false;
    if (tok.find('*') != std::string::npos) return true;
    // Strip outer punctuation EXCEPT '-' so "Hard-,", "my-,", "h-", "-," are caught while real hyphenated
    // words like "E-way" or "twenty-four" (letters on BOTH sides of '-') are untouched!
    size_t a = 0, b = tok.size();
    while (a < b && !std::isalnum((unsigned char)tok[a]) && tok[a] != '-') ++a;
    while (b > a && !std::isalnum((unsigned char)tok[b - 1]) && tok[b - 1] != '-') --b;
    if (b <= a) return false;
    const std::string core = tok.substr(a, b - a);
    if (core == "-" || core == "--" || core == "---") return true;
    if (core.front() == '-' || core.back() == '-') return true;
    return false;
}

bool has_any_censored_lyric_text(const std::string& txt) {
    size_t p = 0;
    while (p < txt.size()) {
        while (p < txt.size() && (unsigned char)txt[p] <= ' ') ++p;
        if (p >= txt.size()) break;
        size_t w0 = p;
        while (p < txt.size() && (unsigned char)txt[p] > ' ') ++p;
        if (is_censored_lyric_word(txt.substr(w0, p - w0))) return true;
    }
    return false;
}

// Restores censored words (e.g. "Hard-,", "my-,", "h-", "-", "sh-", "f***") in a single phrase character stream
// using anchor-aligned uncensored LRCLIB lines while preserving exact per-word millisecond timings!
void uncensor_phrase_stream_from_lrc(uint32_t ts_ms,
                                     std::string& full_txt,
                                     std::vector<uint32_t>& ch_beg,
                                     std::vector<uint32_t>& ch_end,
                                     const std::vector<LrcAnchorLine>& unc_lines) {
    if (unc_lines.empty() || !has_any_censored_lyric_text(full_txt)) return;

    struct TokSpan {
        size_t a, b;
        std::string raw;
        std::string norm;
        bool censored;
    };
    auto split_spans = [](const std::string& s) {
        std::vector<TokSpan> v;
        size_t p = 0;
        while (p < s.size()) {
            while (p < s.size() && s[p] == ' ') ++p;
            if (p >= s.size()) break;
            size_t w0 = p;
            while (p < s.size() && s[p] != ' ') ++p;
            std::string sub = s.substr(w0, p - w0);
            const bool cens = is_censored_lyric_word(sub);
            v.push_back({w0, p, sub, cens ? std::string() : norm_lyric_alnum(sub), cens});
        }
        return v;
    };

    std::vector<TokSpan> cur = split_spans(full_txt);
    if (cur.empty()) return;

    // Score candidate uncensored LRC lines by timestamp proximity + matching non-censored anchor words.
    // Supports both synced LRC lines (tms != UINT32_MAX, within ±6.5s) and plain-text anchor lines (tms == UINT32_MAX).
    int best_li = -1;
    int best_score = -1;
    for (size_t li = 0; li < unc_lines.size(); ++li) {
        const bool is_plain_anchor = (unc_lines[li].tms == UINT32_MAX);
        uint32_t dt = 0;
        if (!is_plain_anchor) {
            dt = (unc_lines[li].tms > ts_ms) ? (unc_lines[li].tms - ts_ms) : (ts_ms - unc_lines[li].tms);
            if (dt > 6500u) continue;
        }
        auto cand = split_spans(unc_lines[li].text);
        int matches = 0, non_cens = 0, unc_words_avail = 0;
        for (const auto& ct : cand) {
            if (!ct.censored) ++unc_words_avail;
        }
        if (unc_words_avail == 0) continue;
        size_t cj = 0;
        for (const auto& t : cur) {
            if (t.censored || t.norm.empty()) continue;
            ++non_cens;
            for (size_t k = cj; k < cand.size(); ++k) {
                if (cand[k].norm == t.norm) {
                    ++matches;
                    cj = k + 1;
                    break;
                }
            }
        }
        if (is_plain_anchor) {
            if (non_cens < 2 || matches < non_cens || std::abs((int)cand.size() - (int)cur.size()) > 2) continue;
        } else {
            if (non_cens > 0 && matches * 2 < non_cens) continue;
        }
        const int all_clean_bonus = has_any_censored_lyric_text(unc_lines[li].text) ? 0 : 12;
        const int sc = matches * 10 + all_clean_bonus - (is_plain_anchor ? 10 : int(dt / 250u));
        if (sc > best_score) {
            best_score = sc;
            best_li = (int)li;
        }
    }
    if (best_li < 0) return;

    auto cand = split_spans(unc_lines[best_li].text);
    if (cand.empty()) return;

    // Map each non-censored anchor word monotonically to cand indices
    std::vector<int> map_idx(cur.size(), -1);
    size_t cj = 0;
    for (size_t i = 0; i < cur.size(); ++i) {
        if (cur[i].censored || cur[i].norm.empty()) continue;
        for (size_t k = cj; k < cand.size(); ++k) {
            if (cand[k].norm == cur[i].norm) {
                map_idx[i] = (int)k;
                cj = k + 1;
                break;
            }
        }
    }

    // Walk contiguous censored spans in reverse so character offsets before `i` stay valid
    for (int i = (int)cur.size() - 1; i >= 0;) {
        if (!cur[i].censored) { --i; continue; }
        int j = i;
        while (j > 0 && cur[j - 1].censored) --j;
        // Censored span is cur[j .. i]
        int prev_c = -1;
        if (j > 0) {
            if (map_idx[j - 1] >= 0) prev_c = map_idx[j - 1];
            else { i = j - 1; continue; }
        }
        int next_c = (int)cand.size();
        if (i + 1 < (int)cur.size()) {
            if (map_idx[i + 1] >= 0) next_c = map_idx[i + 1];
            else { i = j - 1; continue; }
        }
        const int rep_a = prev_c + 1;
        const int rep_b = next_c;
        bool rep_clean = (rep_b > rep_a && rep_b - rep_a <= 4);
        for (int r = rep_a; rep_clean && r < rep_b; ++r) {
            if (cand[r].censored) rep_clean = false;
        }
        if (rep_clean) {
            std::string rep_str;
            for (int r = rep_a; r < rep_b; ++r) {
                if (!rep_str.empty()) rep_str.push_back(' ');
                rep_str += cand[r].raw;
            }
            const size_t ch_a = cur[j].a;
            const size_t ch_b = cur[i].b;
            if (!rep_str.empty() && ch_b > ch_a && ch_b <= ch_end.size()) {
                const uint32_t t0 = ch_beg[ch_a];
                const uint32_t t1 = std::max<uint32_t>(t0 + 40u, ch_end[ch_b - 1]);
                const uint32_t dur = t1 - t0;
                full_txt.replace(ch_a, ch_b - ch_a, rep_str);
                ch_beg.erase(ch_beg.begin() + ch_a, ch_beg.begin() + ch_b);
                ch_end.erase(ch_end.begin() + ch_a, ch_end.begin() + ch_b);
                std::vector<uint32_t> nb(rep_str.size()), ne(rep_str.size());
                // Distribute timing across restored words (e.g. "Hard-," -> "Hard" + "liquor,")
                size_t wp = 0;
                while (wp < rep_str.size()) {
                    size_t w0 = wp;
                    while (wp < rep_str.size() && rep_str[wp] != ' ') ++wp;
                    size_t w1 = wp;
                    while (wp < rep_str.size() && rep_str[wp] == ' ') ++wp;
                    const uint32_t wb = t0 + (uint32_t)((uint64_t)w0 * dur / rep_str.size());
                    const uint32_t we = std::max<uint32_t>(wb + 25u, t0 + (uint32_t)((uint64_t)wp * dur / rep_str.size()));
                    for (size_t c = w0; c < w1; ++c) { nb[c] = wb; ne[c] = we; }
                    for (size_t c = w1; c < wp; ++c) { nb[c] = wb; ne[c] = we; }
                }
                ch_beg.insert(ch_beg.begin() + ch_a, nb.begin(), nb.end());
                ch_end.insert(ch_end.begin() + ch_a, ne.begin(), ne.end());
            }
        }
        i = j - 1;
    }
}

// Deterministic fallback uncensoring for masked explicit words ("n-,", "sh-", "f-", "b***h", "f*ck", "n***a", etc.)
// when every online lyric database masked a word, preserving capitalization, punctuation, and per-char timing!
void restore_masked_profanity_stream(std::string& full_txt,
                                     std::vector<uint32_t>& ch_beg,
                                     std::vector<uint32_t>& ch_end) {
    if (!has_any_censored_lyric_text(full_txt)) return;

    struct WTok { size_t a, b; std::string raw; };
    std::vector<WTok> toks;
    size_t p = 0;
    while (p < full_txt.size()) {
        while (p < full_txt.size() && full_txt[p] == ' ') ++p;
        if (p >= full_txt.size()) break;
        size_t w0 = p;
        while (p < full_txt.size() && full_txt[p] != ' ') ++p;
        toks.push_back({w0, p, full_txt.substr(w0, p - w0)});
    }

    static const char* const kKnownExplicit[] = {
        "fuck", "fuckin'", "fucking", "fucked", "fucker", "fuckers",
        "motherfucker", "motherfuckers", "motherfuckin'", "motherfucking",
        "shit", "shits", "shittin'", "shitting", "bullshit",
        "bitch", "bitches", "bitchin'",
        "nigga", "niggas",
        "hoe", "hoes", "ass", "asses", "asshole",
        "pussy", "pussies", "dick", "dicks", "cock",
        "damn", "goddamn", "cunt", "whore", "whores", "slut", "sluts"
    };

    auto match_star_mask = [](const std::string& mask_lc, const char* cand) -> bool {
        const size_t n = std::strlen(cand);
        if (mask_lc.size() != n) return false;
        size_t revealed_alpha = 0;
        for (size_t i = 0; i < n; ++i) {
            if (mask_lc[i] == '*') continue;
            if (mask_lc[i] != cand[i]) return false;
            if (mask_lc[i] >= 'a' && mask_lc[i] <= 'z') ++revealed_alpha;
        }
        // Require at least 2 revealed letters so all-star ("****", "*****") or 1-letter ("s***", "c***")
        // masks are NEVER blindly guessed into the wrong word!
        return revealed_alpha >= 2;
    };

    for (int ti = (int)toks.size() - 1; ti >= 0; --ti) {
        const std::string& tok = toks[ti].raw;
        if (!is_censored_lyric_word(tok)) continue;

        size_t ca = 0, cb = tok.size();
        while (ca < cb && !std::isalnum((unsigned char)tok[ca]) && tok[ca] != '*' && tok[ca] != '-') ++ca;
        while (cb > ca && !std::isalnum((unsigned char)tok[cb - 1]) && tok[cb - 1] != '*' && tok[cb - 1] != '-' && tok[cb - 1] != '\'') --cb;
        if (cb <= ca) continue;

        const std::string core = tok.substr(ca, cb - ca);
        std::string lc;
        lc.reserve(core.size());
        for (unsigned char uc : core) lc.push_back((char)std::tolower(uc));

        std::string rep_lc;

        if (lc.find('*') != std::string::npos) {
            // Only replace when the revealed letters UNIQUELY match exactly one known word (zero ambiguity).
            const char* matched = nullptr;
            int match_cnt = 0;
            for (const char* kw : kKnownExplicit) {
                if (match_star_mask(lc, kw)) {
                    matched = kw;
                    ++match_cnt;
                }
            }
            if (match_cnt == 1 && matched) {
                rep_lc = matched;
            }
        } else if (lc.back() == '-' || lc.find('-') != std::string::npos) {
            // NEVER guess from ambiguous single-letter dashes ("a-", "b-", "c-", "d-", "f-", "h-", "n-", "p-"):
            // those can be vocal stutters ("d-d-don't") or different words ("drugs" vs "dick" vs "damn").
            // Only restore unambiguous multi-letter masked forms when no uncensored database line was available.
            if (lc == "f-in'" || lc == "f-in") rep_lc = "fuckin'";
            else if (lc == "f-ing") rep_lc = "fucking";
            else if (lc == "f-ed") rep_lc = "fucked";
            else if (lc == "mf-" || lc == "m-f-") rep_lc = "motherfucker";
            else if (lc == "b-es") rep_lc = "bitches";
            else if (lc == "sh-t") rep_lc = "shit";
            else if (lc == "f-ck") rep_lc = "fuck";
            else if (lc == "b-tch") rep_lc = "bitch";
        }

        if (rep_lc.empty()) continue;

        // Preserve original capitalization (ALL CAPS vs Title Case vs lowercase)
        bool first_upper = std::isupper((unsigned char)core[0]) != 0;
        bool all_upper = first_upper && core.size() >= 2;
        int alpha_cnt = 0;
        for (unsigned char uc : core) {
            if (std::isalpha(uc)) {
                ++alpha_cnt;
                if (!std::isupper(uc)) all_upper = false;
            }
        }
        if (alpha_cnt < 2) all_upper = false;
        std::string rep = rep_lc;
        if (all_upper) {
            for (char& c : rep) c = (char)std::toupper((unsigned char)c);
        } else if (first_upper && !rep.empty()) {
            rep[0] = (char)std::toupper((unsigned char)rep[0]);
        }

        const size_t abs_a = toks[ti].a + ca;
        const size_t abs_b = toks[ti].a + cb;
        if (abs_b <= abs_a || abs_b > ch_end.size()) continue;
        const uint32_t t0 = ch_beg[abs_a];
        const uint32_t t1 = std::max<uint32_t>(t0 + 35u, ch_end[abs_b - 1]);
        full_txt.replace(abs_a, abs_b - abs_a, rep);
        ch_beg.erase(ch_beg.begin() + abs_a, ch_beg.begin() + abs_b);
        ch_end.erase(ch_end.begin() + abs_a, ch_end.begin() + abs_b);
        ch_beg.insert(ch_beg.begin() + abs_a, rep.size(), t0);
        ch_end.insert(ch_end.begin() + abs_a, rep.size(), t1);
    }
}

std::string restore_masked_profanity_lrc(const std::string& lrc) {
    if (!has_any_censored_lyric_text(lrc)) return lrc;
    std::string out;
    out.reserve(lrc.size() + 64);
    size_t pos = 0;
    while (pos < lrc.size()) {
        size_t nl = lrc.find('\n', pos);
        std::string ln = (nl == std::string::npos) ? lrc.substr(pos) : lrc.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? lrc.size() : (nl + 1);
        size_t rb = ln.find(']');
        if (rb != std::string::npos && rb + 1 < ln.size()) {
            std::string body = ln.substr(rb + 1);
            std::vector<uint32_t> cb(body.size(), 0), ce(body.size(), 100);
            restore_masked_profanity_stream(body, cb, ce);
            out += ln.substr(0, rb + 1) + body;
        } else {
            std::vector<uint32_t> cb(ln.size(), 0), ce(ln.size(), 100);
            restore_masked_profanity_stream(ln, cb, ce);
            out += ln;
        }
        if (nl != std::string::npos) out.push_back('\n');
    }
    return out;
}

bool parse_mxm_richsync_json(const std::string& rs_body,
                             const std::string& ref_lrc_for_timing,
                             const std::string& uncensored_lrc,
                             const std::string& uncensored_lrc_2,
                             std::vector<LyricsLineRaw>& out_lines,
                             std::vector<LyricWordRaw>& out_words) {
    out_lines.clear();
    out_words.clear();
    if (rs_body.size() < 8) return false;

    const std::vector<LrcAnchorLine> timing_lrc = parse_lrc_anchor_lines(ref_lrc_for_timing);
    const std::vector<LrcAnchorLine> unc_lrc = parse_lrc_anchor_lines(uncensored_lrc);
    const std::vector<LrcAnchorLine> unc_lrc2 = parse_lrc_anchor_lines(uncensored_lrc_2);
    size_t timing_cursor = 0;

    auto skip_ws = [&](size_t& p) {
        while (p < rs_body.size() && (rs_body[p] == ' ' || rs_body[p] == '\t' || rs_body[p] == '\r' || rs_body[p] == '\n')) ++p;
    };
    auto extract_balanced = [&](size_t start, char open_c, char close_c, size_t& after) -> std::string {
        int dep = 0;
        bool ins = false;
        for (size_t p = start; p < rs_body.size(); ++p) {
            char c = rs_body[p];
            if (ins) {
                if (c == '\\' && p + 1 < rs_body.size()) ++p;
                else if (c == '"') ins = false;
                continue;
            }
            if (c == '"') ins = true;
            else if (c == open_c) ++dep;
            else if (c == close_c && --dep == 0) {
                after = p + 1;
                return rs_body.substr(start, after - start);
            }
        }
        after = rs_body.size();
        return {};
    };
    auto parse_num = [](const std::string& obj, const char* key_q) -> double {
        size_t p = obj.find(key_q);
        if (p == std::string::npos) return -1.0;
        p = obj.find(':', p + std::strlen(key_q));
        if (p == std::string::npos) return -1.0;
        ++p;
        while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t')) ++p;
        return std::strtod(obj.c_str() + p, nullptr);
    };

    size_t pos = rs_body.find('[');
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < rs_body.size() && out_lines.size() < 220) {
        skip_ws(pos);
        if (pos >= rs_body.size() || rs_body[pos] == ']') break;
        if (rs_body[pos] == ',') { ++pos; continue; }
        if (rs_body[pos] != '{') { ++pos; continue; }
        size_t next_pos = pos;
        std::string phrase_obj = extract_balanced(pos, '{', '}', next_pos);
        pos = next_pos;
        if (phrase_obj.empty()) break;

        double ts = parse_num(phrase_obj, "\"ts\"");
        double te = parse_num(phrase_obj, "\"te\"");
        if (ts < 0.0) continue;
        uint32_t ts_ms = (uint32_t)(ts * 1000.0 + 0.5);
        uint32_t te_ms = (te > ts) ? (uint32_t)(te * 1000.0 + 0.5) : (ts_ms + 1800u);
        if (te_ms <= ts_ms) te_ms = ts_ms + 250u;
        const uint32_t orig_phrase_dur = std::max<uint32_t>(1u, te_ms - ts_ms);

        // Cross-check RichSync phrase start against Musixmatch's own LRC subtitle_body to repair badly-anchored
        // crowd-sourced RichSync phrases (e.g. Polo G - Pop Out Again line 3: RichSync ts=6.82s vs real LRC 9.55s!)
        if (!timing_lrc.empty()) {
            const std::string px_norm = norm_lyric_alnum(json_field_multiline(phrase_obj, "x"));
            if (!px_norm.empty()) {
                for (size_t li = timing_cursor; li < timing_lrc.size() && li < timing_cursor + 5; ++li) {
                    const int64_t diff_ms = int64_t(timing_lrc[li].tms) - int64_t(ts_ms);
                    if (std::llabs(diff_ms) <= 4500 && timing_lrc[li].norm == px_norm) {
                        timing_cursor = li + 1;
                        if (std::llabs(diff_ms) >= 750) {
                            ts_ms = timing_lrc[li].tms;
                            uint32_t max_te = ts_ms + orig_phrase_dur;
                            if (li + 1 < timing_lrc.size() && timing_lrc[li + 1].tms > ts_ms + 300u) {
                                max_te = std::min<uint32_t>(max_te, timing_lrc[li + 1].tms - 60u);
                            }
                            te_ms = std::max<uint32_t>(ts_ms + 250u, max_te);
                        }
                        break;
                    }
                }
            }
        }
        const uint32_t adj_phrase_dur = std::max<uint32_t>(1u, te_ms - ts_ms);

        struct RawTok {
            std::string text;
            uint32_t rel_ms;
        };
        std::vector<RawTok> toks;
        size_t lp = phrase_obj.find("\"l\"");
        if (lp != std::string::npos) {
            lp = phrase_obj.find('[', lp);
            if (lp != std::string::npos) {
                size_t cur = lp + 1;
                while (cur < phrase_obj.size()) {
                    while (cur < phrase_obj.size() && (phrase_obj[cur] == ' ' || phrase_obj[cur] == ',' || phrase_obj[cur] == '\n' || phrase_obj[cur] == '\r')) ++cur;
                    if (cur >= phrase_obj.size() || phrase_obj[cur] == ']') break;
                    if (phrase_obj[cur] != '{') { ++cur; continue; }
                    int dep = 0; bool ins = false; size_t te_p = phrase_obj.size();
                    for (size_t q = cur; q < phrase_obj.size(); ++q) {
                        char c = phrase_obj[q];
                        if (ins) { if (c == '\\' && q + 1 < phrase_obj.size()) ++q; else if (c == '"') ins = false; continue; }
                        if (c == '"') ins = true;
                        else if (c == '{') ++dep;
                        else if (c == '}' && --dep == 0) { te_p = q + 1; break; }
                    }
                    if (te_p <= cur) break;
                    std::string tobj = phrase_obj.substr(cur, te_p - cur);
                    cur = te_p;
                    std::string c_str = json_field_multiline(tobj, "c");
                    double o_sec = parse_num(tobj, "\"o\"");
                    if (o_sec < 0.0) o_sec = 0.0;
                    if (!c_str.empty()) {
                        toks.push_back({std::move(c_str), (uint32_t)(o_sec * 1000.0 + 0.5)});
                    }
                }
            }
        }

        // Build sanitized character stream with per-char [begin_ms, end_ms]
        std::string full_txt;
        std::vector<uint32_t> ch_beg, ch_end;
        if (!toks.empty()) {
            bool prev_sp = true;
            auto scale_rel = [&](uint32_t r) -> uint32_t {
                if (adj_phrase_dur == orig_phrase_dur) return r;
                return static_cast<uint32_t>((static_cast<uint64_t>(r) * adj_phrase_dur + orig_phrase_dur / 2u) / orig_phrase_dur);
            };
            for (size_t ti = 0; ti < toks.size(); ++ti) {
                uint32_t b_ms = ts_ms + scale_rel(toks[ti].rel_ms);
                uint32_t e_ms = (ti + 1 < toks.size()) ? (ts_ms + scale_rel(toks[ti + 1].rel_ms)) : te_ms;
                if (b_ms > te_ms) b_ms = te_ms;
                if (e_ms <= b_ms) e_ms = b_ms + 35u;
                for (unsigned char ch : toks[ti].text) {
                    if (ch == '~') ch = '-';
                    if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
                        if (!prev_sp) {
                            full_txt.push_back(' ');
                            ch_beg.push_back(b_ms);
                            ch_end.push_back(e_ms);
                            prev_sp = true;
                        }
                    } else if (ch >= 0x20) {
                        full_txt.push_back((char)ch);
                        ch_beg.push_back(b_ms);
                        ch_end.push_back(e_ms);
                        prev_sp = false;
                    }
                }
            }
            while (!full_txt.empty() && full_txt.back() == ' ') {
                full_txt.pop_back();
                ch_beg.pop_back();
                ch_end.pop_back();
            }
        } else {
            std::string x_str = sanitize_lyric_text(json_field_multiline(phrase_obj, "x"));
            if (!x_str.empty()) {
                full_txt = x_str;
                const uint32_t dur = std::max<uint32_t>(200u, te_ms - ts_ms);
                for (size_t ci = 0; ci < full_txt.size(); ++ci) {
                    uint32_t b = ts_ms + (uint32_t)((uint64_t)ci * dur / full_txt.size());
                    uint32_t e = ts_ms + (uint32_t)((uint64_t)(ci + 1) * dur / full_txt.size());
                    ch_beg.push_back(b);
                    ch_end.push_back(std::max<uint32_t>(b + 25u, e));
                }
            }
        }
        if (full_txt.empty()) continue;
        if (!unc_lrc.empty()) {
            uncensor_phrase_stream_from_lrc(ts_ms, full_txt, ch_beg, ch_end, unc_lrc);
        }
        if (!unc_lrc2.empty() && has_any_censored_lyric_text(full_txt)) {
            uncensor_phrase_stream_from_lrc(ts_ms, full_txt, ch_beg, ch_end, unc_lrc2);
        }
        if (has_any_censored_lyric_text(full_txt)) {
            restore_masked_profanity_stream(full_txt, ch_beg, ch_end);
        }

        // Wrap phrase cleanly using the game font metrics (<= 2 visual lines, zero "..." truncation) while keeping exact per-token timing
        size_t s0 = 0;
        while (s0 < full_txt.size() && out_lines.size() < 220) {
            while (s0 < full_txt.size() && full_txt[s0] == ' ') ++s0;
            if (s0 >= full_txt.size()) break;
            size_t s1 = lyric_wrap_split_pos(full_txt, s0);
            while (s1 > s0 && full_txt[s1 - 1] == ' ') --s1;
            if (s1 <= s0) break;
            if (s1 - s0 > 107) s1 = s0 + 107;

            const uint16_t line_idx = (uint16_t)out_lines.size();
            LyricsLineRaw litem{};
            litem.time_ms = ch_beg[s0];
            copy_str(litem.text, sizeof(litem.text), full_txt.substr(s0, s1 - s0));
            out_lines.push_back(litem);

            // Emit compact LyricWordRaw runs for contiguous chars sharing (begin_ms, end_ms)
            size_t k = s0;
            while (k < s1 && out_words.size() < 2400) {
                uint32_t wb = ch_beg[k];
                uint32_t we = ch_end[k];
                size_t k_end = k + 1;
                while (k_end < s1 && ch_beg[k_end] == wb && ch_end[k_end] == we) ++k_end;
                // Attach trailing spaces that belong to the immediate pause after a word
                while (k_end < s1 && full_txt[k_end] == ' ') {
                    we = std::max<uint32_t>(we, ch_end[k_end]);
                    ++k_end;
                }
                out_words.push_back({line_idx, (uint16_t)(k_end - s0), wb, we});
                k = k_end;
            }
            s0 = s1;
        }
    }
    return !out_lines.empty();
}

bool query_musixmatch_lyrics(const std::string& artist, const std::string& title, unsigned hint_sec,
                             std::vector<LyricsLineRaw>& out_lines,
                             std::vector<LyricWordRaw>& out_words,
                             std::string& out_rs_raw,
                             std::string& out_lrc,
                             std::string& out_plain,
                             unsigned* out_matched_dur_sec = nullptr) {
    out_rs_raw.clear();
    if (out_matched_dur_sec) *out_matched_dur_sec = 0;
    auto parse_mxm_status = [](const std::string& js) -> int {
        size_t p = js.find("\"status_code\"");
        if (p == std::string::npos) return 0;
        p = js.find(':', p + 13);
        if (p == std::string::npos) return 0;
        return (int)std::strtol(js.c_str() + p + 1, nullptr, 10);
    };
    auto strip_feat = [](std::string s) {
        for (const char* tag : {" (feat.", " (ft.", " [feat.", " [ft.", " - Single", " - Remastered"}) {
            std::string low = s;
            for (char& c : low) c = (char)std::tolower((unsigned char)c);
            std::string tlow = tag;
            for (char& c : tlow) c = (char)std::tolower((unsigned char)c);
            auto p = low.find(tlow);
            if (p != std::string::npos && p >= 2) {
                s = trim_copy(s.substr(0, p));
            }
        }
        return s;
    };

    static std::atomic<ULONGLONG> s_mxm_403_until_ms{0};
    if (GetTickCount64() < s_mxm_403_until_ms.load(std::memory_order_relaxed)) {
        return false;
    }

    auto run_once = [&](const std::string& q_art, const std::string& q_trk, unsigned dur_s, unsigned max_dev_s, bool allow_refresh) -> bool {
        if (GetTickCount64() < s_mxm_403_until_ms.load(std::memory_order_relaxed)) return false;
        std::string tok = get_mxm_token(false);
        for (int attempt = 0; attempt < 2; ++attempt) {
            std::string guid;
            {
                std::lock_guard<std::mutex> lk(g_mxm_tok_mu);
                if (g_mxm_guid.empty()) g_mxm_guid = make_mxm_guid();
                guid = g_mxm_guid;
            }
            std::wstring path = L"/ws/1.1/macro.subtitles.get?format=json&namespace=lyrics_richsynched"
                                L"&subtitle_format=lrc&app_id=android-player-v1.0&optional_calls=track.richsync"
                                L"&q_artist=" + url_encode_w(q_art) +
                                L"&q_track=" + url_encode_w(q_trk) +
                                L"&usertoken=" + std::wstring(tok.begin(), tok.end());
            if (dur_s > 0) {
                path += L"&f_subtitle_length=" + std::to_wstring(dur_s) +
                        L"&f_subtitle_length_max_deviation=" + std::to_wstring(max_dev_s > 0 ? max_dev_s : 16u);
            }
            std::wstring hdrs = L"User-Agent: Dalvik/2.1.0 (Linux; U; Android 13; Pixel 7)\r\nCookie: AWSELB=0; x-mxm-token-guid=" +
                                std::wstring(guid.begin(), guid.end()) + L"\r\n";
            std::vector<uint8_t> resp;
            DWORD http_st = 0;
            if (!download_url_bytes_hdrs_status(L"apic.musixmatch.com", path.c_str(), hdrs.c_str(), resp, &http_st) || resp.empty()) {
                if (http_st == 403) {
                    s_mxm_403_until_ms.store(GetTickCount64() + 90000ULL, std::memory_order_relaxed);
                    logf("imedia: Musixmatch HTTP 403 rate-limit backoff (90s)");
                }
                return false;
            }
            std::string js(resp.begin(), resp.end());
            int top_st = parse_mxm_status(js);
            if ((top_st == 401 || top_st == 402 || http_st == 401) && attempt == 0 && allow_refresh) {
                tok = get_mxm_token(true);
                continue;
            }
            const uint64_t mxm_len_s = json_field_u64(js, "track_length");
            const bool dur_mismatch = (dur_s > 0 && mxm_len_s >= 5 && mxm_len_s <= 7200 &&
                                       std::abs(static_cast<int>(mxm_len_s) - static_cast<int>(dur_s)) > static_cast<int>((max_dev_s > 0 ? max_dev_s : 7u) + 1u));
            if (mxm_len_s >= 5 && mxm_len_s <= 7200 && !dur_mismatch) {
                record_resolved_duration(q_art, q_trk, (uint32_t)(mxm_len_s * 1000ULL));
            }
            if (!dur_mismatch) {
                std::string sub_body = json_field_multiline(js, "subtitle_body");
                if (!sub_body.empty() && out_lrc.empty()) {
                    out_lrc = sub_body;
                    if (out_matched_dur_sec && mxm_len_s >= 5 && mxm_len_s <= 7200) {
                        *out_matched_dur_sec = static_cast<unsigned>(mxm_len_s);
                    }
                }
                std::string rs_body = json_field_multiline(js, "richsync_body");
                if (!rs_body.empty() && parse_mxm_richsync_json(rs_body, sub_body, std::string(), std::string(), out_lines, out_words)) {
                    out_rs_raw = std::move(rs_body);
                    if (out_matched_dur_sec && mxm_len_s >= 5 && mxm_len_s <= 7200) {
                        *out_matched_dur_sec = static_cast<unsigned>(mxm_len_s);
                    }
                    return true;
                }
            }
            std::string lyr_body = json_field_multiline(js, "lyrics_body");
            if (!lyr_body.empty() && out_plain.empty()) {
                auto warn_p = lyr_body.find("*******");
                if (warn_p != std::string::npos) lyr_body = trim_copy(lyr_body.substr(0, warn_p));
                if (!lyr_body.empty()) out_plain = std::move(lyr_body);
            }
            return !out_lrc.empty();
        }
        return false;
    };

    // First try tight +-3s then +-7s duration match so Album Version vs Radio Edit / Music Video Intro never collide!
    if (hint_sec > 0) {
        if (run_once(artist, title, hint_sec, 3u, true)) {
            if (!out_lines.empty()) return true;
        }
        if (out_lines.empty() && run_once(artist, title, hint_sec, 7u, true)) {
            if (!out_lines.empty()) return true;
        }
    } else {
        if (run_once(artist, title, 0, 0, true)) {
            if (!out_lines.empty()) return true;
        }
    }
    // Retry with stripped (feat.) title within +-7s before falling back to unfiltered plain/LRC
    const std::string stripped_t = strip_feat(title);
    if (out_lines.empty() && stripped_t != title && !stripped_t.empty()) {
        if (run_once(artist, stripped_t, hint_sec, 6u, true) && !out_lines.empty()) return true;
    }
    if (out_lines.empty() && out_lrc.empty() && hint_sec > 0) {
        if (run_once(artist, title, 0, 0, true) && !out_lines.empty()) return true;
    }
    return !out_lines.empty() || !out_lrc.empty() || !out_plain.empty();
}

// Fetch uncensored synced LRC from NetEase (music.163.com) when both Musixmatch and LRCLIB censored a track (e.g. Future - LIKE ME)
std::string query_netease_uncensored_lrc(const std::string& artist, const std::string& title, unsigned hint_sec) {
    if (title.empty()) return {};
    auto strip_feat = [](std::string s) {
        for (const char* tag : {" (feat.", " (ft.", " [feat.", " [ft.", " - Single", " - Remastered"}) {
            std::string low = s;
            for (char& c : low) c = (char)std::tolower((unsigned char)c);
            std::string tlow = tag;
            for (char& c : tlow) c = (char)std::tolower((unsigned char)c);
            auto p = low.find(tlow);
            if (p != std::string::npos && p >= 2) s = trim_copy(s.substr(0, p));
        }
        return s;
    };
    const std::string want_t = norm_lyric_alnum(strip_feat(title));
    const std::string want_a = norm_lyric_alnum(artist);
    if (want_t.empty()) return {};

    const std::string q_str = artist.empty() ? strip_feat(title) : (artist + " " + strip_feat(title));
    std::wstring spath = L"/api/search/get?s=" + url_encode_w(q_str) + L"&type=1&limit=6";
    const wchar_t* hdrs = L"User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)\r\nReferer: https://music.163.com/\r\n";
    std::vector<uint8_t> sresp;
    if (!download_url_bytes_hdrs(L"music.163.com", spath.c_str(), hdrs, sresp) || sresp.empty()) return {};
    const std::string sjs(sresp.begin(), sresp.end());
    size_t sp = sjs.find("\"songs\"");
    if (sp == std::string::npos) return {};
    sp = sjs.find('[', sp);
    if (sp == std::string::npos) return {};

    uint64_t best_id = 0;
    unsigned best_dur_sec = 0;
    double best_score = -1.0;
    size_t cur = sp + 1;
    int seen = 0;
    while (cur < sjs.size() && seen < 8) {
        size_t os = sjs.find('{', cur);
        if (os == std::string::npos) break;
        int dep = 0; bool ins = false; size_t oe = sjs.size();
        for (size_t p = os; p < sjs.size(); ++p) {
            char c = sjs[p];
            if (ins) { if (c == '\\' && p + 1 < sjs.size()) ++p; else if (c == '"') ins = false; continue; }
            if (c == '"') ins = true;
            else if (c == '{') ++dep;
            else if (c == '}' && --dep == 0) { oe = p + 1; break; }
        }
        if (oe <= os) break;
        cur = oe;
        ++seen;
        std::string sobj = sjs.substr(os, oe - os);
        uint64_t sid = json_field_u64(sobj, "id");
        std::string sname = json_field_str(sobj, "name");
        uint64_t sdur_ms = json_field_u64(sobj, "duration");
        if (sid == 0 || sname.empty()) continue;
        std::string nt = norm_lyric_alnum(strip_feat(sname));
        if (nt != want_t && nt.find(want_t) == std::string::npos && want_t.find(nt) == std::string::npos) continue;
        if (!want_a.empty() && norm_lyric_alnum(sobj).find(want_a) == std::string::npos) continue;
        double dur_diff = (hint_sec > 0 && sdur_ms >= 5000) ? std::fabs(double(sdur_ms) / 1000.0 - double(hint_sec)) : 1.0;
        if (hint_sec > 0 && sdur_ms >= 5000 && dur_diff > 8.5) continue;
        double sc = (nt == want_t ? 20.0 : 10.0) - dur_diff;
        if (sc > best_score) { best_score = sc; best_id = sid; }
    }
    if (best_id == 0) return {};

    std::wstring lpath = L"/api/song/lyric?id=" + std::to_wstring(best_id) + L"&lv=1";
    std::vector<uint8_t> lresp;
    if (!download_url_bytes_hdrs(L"music.163.com", lpath.c_str(), hdrs, lresp) || lresp.empty()) return {};
    const std::string ljs(lresp.begin(), lresp.end());
    size_t lp = ljs.find("\"lrc\"");
    if (lp == std::string::npos) return {};
    size_t los = ljs.find('{', lp);
    if (los == std::string::npos) return {};
    int dep = 0; bool ins = false; size_t loe = ljs.size();
    for (size_t p = los; p < ljs.size(); ++p) {
        char c = ljs[p];
        if (ins) { if (c == '\\' && p + 1 < ljs.size()) ++p; else if (c == '"') ins = false; continue; }
        if (c == '"') ins = true;
        else if (c == '{') ++dep;
        else if (c == '}' && --dep == 0) { loe = p + 1; break; }
    }
    if (loe <= los) return {};
    return json_field_multiline(ljs.substr(los, loe - los), "lyric");
}

// Studio syllable/word-level YRC fallback (used when Musixmatch has LRC/plain but has_richsync == 0, e.g. Polo G - Deep Wounds),
// automatically uncensoring any '*' masked words using the uncensored Musixmatch/LRCLIB LRC text while preserving exact millisecond syllable timings!
bool query_netease_yrc_lyrics(const std::string& artist, const std::string& title, unsigned hint_sec,
                              const std::string& uncensored_lrc,
                              std::vector<LyricsLineRaw>& out_lines,
                              std::vector<LyricWordRaw>& out_words,
                              unsigned* out_matched_dur_sec = nullptr) {
    out_lines.clear();
    out_words.clear();
    if (out_matched_dur_sec) *out_matched_dur_sec = 0;
    if (title.empty()) return false;

    auto norm_alnum = [](const std::string& s) {
        std::string r;
        for (unsigned char uc : s) {
            char c = (char)std::tolower(uc);
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) r.push_back(c);
        }
        return r;
    };
    auto strip_feat = [](std::string s) {
        for (const char* tag : {" (feat.", " (ft.", " [feat.", " [ft.", " - Single", " - Remastered"}) {
            std::string low = s;
            for (char& c : low) c = (char)std::tolower((unsigned char)c);
            std::string tlow = tag;
            for (char& c : tlow) c = (char)std::tolower((unsigned char)c);
            auto p = low.find(tlow);
            if (p != std::string::npos && p >= 2) s = trim_copy(s.substr(0, p));
        }
        return s;
    };

    const std::string want_t = norm_alnum(strip_feat(title));
    const std::string want_a = norm_alnum(artist);
    if (want_t.empty()) return false;

    const std::string q_str = artist.empty() ? strip_feat(title) : (artist + " " + strip_feat(title));
    std::wstring spath = L"/api/search/get?s=" + url_encode_w(q_str) + L"&type=1&limit=6";
    const wchar_t* hdrs = L"User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)\r\nReferer: https://music.163.com/\r\nCookie: os=pc; appver=2.9.7\r\n";
    std::vector<uint8_t> sresp;
    if (!download_url_bytes_hdrs(L"music.163.com", spath.c_str(), hdrs, sresp) || sresp.empty()) return false;
    const std::string sjs(sresp.begin(), sresp.end());
    size_t sp = sjs.find("\"songs\"");
    if (sp == std::string::npos) return false;
    sp = sjs.find('[', sp);
    if (sp == std::string::npos) return false;

    struct NeCand { uint64_t id; unsigned dur_sec; double score; };
    std::vector<NeCand> cands;
    size_t cur = sp + 1;
    int seen = 0;
    while (cur < sjs.size() && seen < 8) {
        size_t os = sjs.find('{', cur);
        if (os == std::string::npos) break;
        int dep = 0; bool ins = false; size_t oe = sjs.size();
        for (size_t p = os; p < sjs.size(); ++p) {
            char c = sjs[p];
            if (ins) { if (c == '\\' && p + 1 < sjs.size()) ++p; else if (c == '"') ins = false; continue; }
            if (c == '"') ins = true;
            else if (c == '{') ++dep;
            else if (c == '}' && --dep == 0) { oe = p + 1; break; }
        }
        if (oe <= os) break;
        cur = oe;
        ++seen;
        std::string sobj = sjs.substr(os, oe - os);
        uint64_t sid = json_field_u64(sobj, "id");
        std::string sname = json_field_str(sobj, "name");
        uint64_t sdur_ms = json_field_u64(sobj, "duration");
        if (sid == 0 || sname.empty()) continue;
        std::string nt = norm_alnum(strip_feat(sname));
        if (nt != want_t && nt.find(want_t) == std::string::npos && want_t.find(nt) == std::string::npos) continue;
        bool art_ok = want_a.empty();
        if (!art_ok) {
            std::string low_obj = norm_alnum(sobj);
            if (low_obj.find(want_a) != std::string::npos) art_ok = true;
        }
        if (!art_ok) continue;
        double dur_diff = (hint_sec > 0 && sdur_ms >= 5000) ? std::fabs(double(sdur_ms) / 1000.0 - double(hint_sec)) : 1.0;
        if (hint_sec > 0 && sdur_ms >= 5000 && dur_diff > 7.5) continue;
        double sc = (nt == want_t ? 20.0 : 10.0) - dur_diff;
        unsigned dsec = (sdur_ms >= 5000) ? static_cast<unsigned>((sdur_ms + 500ULL) / 1000ULL) : 0u;
        cands.push_back({sid, dsec, sc});
    }
    if (cands.empty()) return false;
    std::stable_sort(cands.begin(), cands.end(), [](const NeCand& a, const NeCand& b) {
        return a.score > b.score;
    });

    std::string yrc_raw;
    unsigned best_dur_sec = 0;
    const size_t max_try = std::min<size_t>(cands.size(), 2u);
    for (size_t ci = 0; ci < max_try; ++ci) {
        std::wstring lpath = L"/api/song/lyric?id=" + std::to_wstring(cands[ci].id) + L"&lv=1&yv=1";
        std::vector<uint8_t> lresp;
        if (!download_url_bytes_hdrs(L"music.163.com", lpath.c_str(), hdrs, lresp) || lresp.empty()) continue;
        const std::string ljs(lresp.begin(), lresp.end());
        size_t yp = ljs.find("\"yrc\"");
        if (yp == std::string::npos) continue;
        size_t yos = ljs.find('{', yp);
        if (yos == std::string::npos) continue;
        int dep = 0; bool ins = false; size_t yoe = ljs.size();
        for (size_t p = yos; p < ljs.size(); ++p) {
            char c = ljs[p];
            if (ins) { if (c == '\\' && p + 1 < ljs.size()) ++p; else if (c == '"') ins = false; continue; }
            if (c == '"') ins = true;
            else if (c == '{') ++dep;
            else if (c == '}' && --dep == 0) { yoe = p + 1; break; }
        }
        if (yoe <= yos) continue;
        std::string cand_yrc = json_field_multiline(ljs.substr(yos, yoe - yos), "lyric");
        if (cand_yrc.size() >= 16) {
            yrc_raw = std::move(cand_yrc);
            best_dur_sec = cands[ci].dur_sec;
            break;
        }
    }
    if (yrc_raw.size() < 16) return false;
    if (out_matched_dur_sec) *out_matched_dur_sec = best_dur_sec;

    // Build uncensored word table from Musixmatch LRC (if available) to restore explicit words masked with '*'
    struct UncWord {
        uint32_t tms;
        std::string core;
        std::string norm;
    };
    std::vector<UncWord> uw;
    if (!uncensored_lrc.empty()) {
        size_t lp = 0;
        while (lp < uncensored_lrc.size()) {
            size_t nl = uncensored_lrc.find('\n', lp);
            std::string ln = (nl == std::string::npos) ? uncensored_lrc.substr(lp) : uncensored_lrc.substr(lp, nl - lp);
            lp = (nl == std::string::npos) ? uncensored_lrc.size() : (nl + 1);
            size_t lb = ln.find('['), rb = (lb != std::string::npos) ? ln.find(']', lb) : std::string::npos;
            if (lb == std::string::npos || rb == std::string::npos || rb <= lb + 3) continue;
            std::string ts = trim_copy(ln.substr(lb + 1, rb - lb - 1));
            auto col = ts.find(':');
            if (col == std::string::npos || col == 0 || col + 1 >= ts.size()) continue;
            char* endp = nullptr;
            unsigned mm = (unsigned)std::strtoul(ts.substr(0, col).c_str(), &endp, 10);
            if (!endp || *endp != '\0') continue;
            double ss = std::strtod(ts.substr(col + 1).c_str(), nullptr);
            uint32_t tms = (uint32_t)(mm * 60000u + (unsigned)(ss * 1000.0 + 0.5));
            std::string body = (rb + 1 < ln.size()) ? trim_copy(ln.substr(rb + 1)) : std::string();
            size_t wp = 0;
            while (wp < body.size()) {
                while (wp < body.size() && (unsigned char)body[wp] <= ' ') ++wp;
                if (wp >= body.size()) break;
                size_t w0 = wp;
                while (wp < body.size() && (unsigned char)body[wp] > ' ') ++wp;
                std::string tok = body.substr(w0, wp - w0);
                size_t a = 0, b = tok.size();
                while (a < b && !std::isalnum((unsigned char)tok[a]) && tok[a] != '\'') ++a;
                while (b > a && !std::isalnum((unsigned char)tok[b - 1]) && tok[b - 1] != '\'') --b;
                std::string core = tok.substr(a, b - a);
                std::string nm = norm_alnum(core);
                if (!nm.empty() && core.find('*') == std::string::npos) {
                    uw.push_back({tms, std::move(core), std::move(nm)});
                }
            }
        }
    }

    auto match_masked_pattern = [](const std::string& masked_core, const std::string& cand_core) -> bool {
        if (masked_core.size() != cand_core.size()) return false;
        for (size_t i = 0; i < masked_core.size(); ++i) {
            if (masked_core[i] == '*') continue;
            if (std::tolower((unsigned char)masked_core[i]) != std::tolower((unsigned char)cand_core[i])) return false;
        }
        return true;
    };

    size_t pos = 0;
    while (pos < yrc_raw.size() && out_lines.size() < 220) {
        size_t nl = yrc_raw.find('\n', pos);
        std::string ln = (nl == std::string::npos) ? yrc_raw.substr(pos) : yrc_raw.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? yrc_raw.size() : (nl + 1);
        ln = trim_copy(ln);
        if (ln.size() < 6 || ln[0] != '[') continue;
        size_t rb = ln.find(']');
        if (rb == std::string::npos) continue;
        std::string hdr = ln.substr(1, rb - 1);
        size_t cm = hdr.find(',');
        if (cm == std::string::npos) continue;
        const uint32_t line_beg_ms = (uint32_t)std::strtoul(hdr.substr(0, cm).c_str(), nullptr, 10);
        const uint32_t line_dur_ms = (uint32_t)std::strtoul(hdr.substr(cm + 1).c_str(), nullptr, 10);
        const uint32_t line_end_ms = line_beg_ms + std::max<uint32_t>(200u, line_dur_ms);

        // Skip NetEase composer / lyricist / producer credit lines (e.g. "作词 :", "作曲 :", "编曲 :")
        if (ln.find("\xE4\xBD\x9C\xE8\xAF\x8D") != std::string::npos || // 作词
            ln.find("\xE4\xBD\x9C\xE6\x9B\xB2") != std::string::npos || // 作曲
            ln.find("\xE7\xBC\x96\xE6\x9B\xB2") != std::string::npos || // 编曲
            ln.find("\xE5\x88\xB6\xE4\xBD\x9C") != std::string::npos || // 制作
            ln.find("\xE6\xB7\xB7\xE9\x9F\xB3") != std::string::npos || // 混音
            ln.find("\xE6\xAF\x8D\xE5\xB8\xA6") != std::string::npos) { // 母带
            continue;
        }

        std::string full_txt;
        std::vector<uint32_t> ch_beg, ch_end;
        bool prev_sp = true;
        size_t cur_p = rb + 1;
        while (cur_p < ln.size()) {
            size_t lp = ln.find('(', cur_p);
            if (lp == std::string::npos) break;
            size_t rp = ln.find(')', lp + 1);
            if (rp == std::string::npos) break;
            std::string tmeta = ln.substr(lp + 1, rp - lp - 1);
            size_t c1 = tmeta.find(',');
            size_t c2 = (c1 != std::string::npos) ? tmeta.find(',', c1 + 1) : std::string::npos;
            if (c1 == std::string::npos) { cur_p = rp + 1; continue; }
            uint32_t wb = (uint32_t)std::strtoul(tmeta.substr(0, c1).c_str(), nullptr, 10);
            uint32_t wd = (uint32_t)std::strtoul(tmeta.substr(c1 + 1, (c2 == std::string::npos ? tmeta.size() : c2) - c1 - 1).c_str(), nullptr, 10);
            uint32_t we = wb + std::max<uint32_t>(25u, wd);
            size_t next_lp = ln.find('(', rp + 1);
            std::string ttxt = (next_lp == std::string::npos) ? ln.substr(rp + 1) : ln.substr(rp + 1, next_lp - rp - 1);
            cur_p = (next_lp == std::string::npos) ? ln.size() : next_lp;

            // Normalize curly apostrophes, Unicode thin/en spaces (\u2000..\u200A, NBSP), and full-width parens
            for (size_t qi = 0; qi < ttxt.size(); ++qi) {
                const unsigned char b0 = (unsigned char)ttxt[qi];
                if (b0 == 0xC2 && qi + 1 < ttxt.size() && (unsigned char)ttxt[qi + 1] == 0xA0) {
                    ttxt.replace(qi, 2, " ");
                } else if (b0 == 0xE2 && qi + 2 < ttxt.size() && (unsigned char)ttxt[qi + 1] == 0x80) {
                    const unsigned char b2 = (unsigned char)ttxt[qi + 2];
                    if (b2 == 0x99 || b2 == 0x98) ttxt.replace(qi, 3, "'");
                    else if (b2 >= 0x80 && b2 <= 0x8A) ttxt.replace(qi, 3, " ");
                } else if (b0 == 0xEF && qi + 2 < ttxt.size() && (unsigned char)ttxt[qi + 1] == 0xBC) {
                    const unsigned char b2 = (unsigned char)ttxt[qi + 2];
                    if (b2 == 0x88) ttxt.replace(qi, 3, "(");
                    else if (b2 == 0x89) ttxt.replace(qi, 3, ")");
                }
            }
            for (unsigned char ch : ttxt) {
                if (ch == '~') ch = '-';
                if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
                    if (!prev_sp) {
                        full_txt.push_back(' ');
                        ch_beg.push_back(wb);
                        ch_end.push_back(we);
                        prev_sp = true;
                    }
                } else if (ch >= 0x20) {
                    full_txt.push_back((char)ch);
                    ch_beg.push_back(wb);
                    ch_end.push_back(we);
                    prev_sp = false;
                }
            }
        }
        while (!full_txt.empty() && full_txt.back() == ' ') {
            full_txt.pop_back();
            ch_beg.pop_back();
            ch_end.pop_back();
        }
        if (full_txt.empty()) continue;

        // Uncensor any '*' masked words using neighbor-anchored + timestamp-scored Musixmatch LRC words
        if (!uw.empty() && full_txt.find('*') != std::string::npos) {
            struct WSpan { size_t a, b; std::string norm; bool has_star; };
            std::vector<WSpan> spans;
            size_t wp = 0;
            while (wp < full_txt.size()) {
                while (wp < full_txt.size() && full_txt[wp] == ' ') ++wp;
                if (wp >= full_txt.size()) break;
                size_t w0 = wp;
                while (wp < full_txt.size() && full_txt[wp] != ' ') ++wp;
                std::string wsub = full_txt.substr(w0, wp - w0);
                spans.push_back({w0, wp, norm_alnum(wsub), wsub.find('*') != std::string::npos});
            }
            for (int si = (int)spans.size() - 1; si >= 0; --si) {
                if (!spans[si].has_star) continue;
                std::string wsub = full_txt.substr(spans[si].a, spans[si].b - spans[si].a);
                size_t ca = 0, cb = wsub.size();
                while (ca < cb && !std::isalnum((unsigned char)wsub[ca]) && wsub[ca] != '*' && wsub[ca] != '\'') ++ca;
                while (cb > ca && !std::isalnum((unsigned char)wsub[cb - 1]) && wsub[cb - 1] != '*' && wsub[cb - 1] != '\'') --cb;
                if (cb <= ca) continue;
                std::string masked_core = wsub.substr(ca, cb - ca);
                const std::string pw = (si > 0) ? spans[si - 1].norm : std::string();
                const std::string nw = (si + 1 < (int)spans.size()) ? spans[si + 1].norm : std::string();
                int best_sc = 0;
                std::string best_rep;
                for (size_t k = 0; k < uw.size(); ++k) {
                    const bool pm = (!pw.empty() && k > 0 && uw[k - 1].norm == pw);
                    const bool nm = (!nw.empty() && k + 1 < uw.size() && uw[k + 1].norm == nw);
                    const uint32_t dt = (uw[k].tms > line_beg_ms) ? (uw[k].tms - line_beg_ms) : (line_beg_ms - uw[k].tms);
                    const bool near_t = (dt <= 2600u);
                    const bool pat_ok = match_masked_pattern(masked_core, uw[k].core);
                    const int sc = (pm ? 4 : 0) + (nm ? 4 : 0) + (near_t ? 3 : 0) + (pat_ok ? 3 : 0);
                    if (sc > best_sc && (pm || nm || (near_t && pat_ok))) {
                        best_sc = sc;
                        best_rep = uw[k].core;
                    }
                }
                if (!best_rep.empty()) {
                    const size_t abs_a = spans[si].a + ca;
                    const size_t abs_b = spans[si].a + cb;
                    const uint32_t rep_beg = ch_beg[abs_a];
                    const uint32_t rep_end = std::max<uint32_t>(rep_beg + 30u, ch_end[abs_b - 1]);
                    full_txt.replace(abs_a, abs_b - abs_a, best_rep);
                    ch_beg.erase(ch_beg.begin() + abs_a, ch_beg.begin() + abs_b);
                    ch_end.erase(ch_end.begin() + abs_a, ch_end.begin() + abs_b);
                    ch_beg.insert(ch_beg.begin() + abs_a, best_rep.size(), rep_beg);
                    ch_end.insert(ch_end.begin() + abs_a, best_rep.size(), rep_end);
                }
            }
        }
        if (has_any_censored_lyric_text(full_txt)) {
            restore_masked_profanity_stream(full_txt, ch_beg, ch_end);
        }

        // Wrap using the game font metrics (<= 2 visual lines) while keeping exact per-syllable [ch_beg, ch_end]
        size_t s0 = 0;
        while (s0 < full_txt.size() && out_lines.size() < 220) {
            while (s0 < full_txt.size() && full_txt[s0] == ' ') ++s0;
            if (s0 >= full_txt.size()) break;
            size_t s1 = lyric_wrap_split_pos(full_txt, s0);
            while (s1 > s0 && full_txt[s1 - 1] == ' ') --s1;
            if (s1 <= s0) break;
            if (s1 - s0 > 107) s1 = s0 + 107;

            const uint16_t line_idx = (uint16_t)out_lines.size();
            LyricsLineRaw litem{};
            litem.time_ms = ch_beg[s0];
            copy_str(litem.text, sizeof(litem.text), full_txt.substr(s0, s1 - s0));
            out_lines.push_back(litem);

            size_t k = s0;
            while (k < s1 && out_words.size() < 2400) {
                uint32_t wb = ch_beg[k];
                uint32_t we = std::min<uint32_t>(line_end_ms + 250u, ch_end[k]);
                size_t k_end = k + 1;
                while (k_end < s1 && ch_beg[k_end] == wb && ch_end[k_end] == ch_end[k]) ++k_end;
                while (k_end < s1 && full_txt[k_end] == ' ') {
                    we = std::max<uint32_t>(we, ch_end[k_end]);
                    ++k_end;
                }
                if (we <= wb) we = wb + 30u;
                out_words.push_back({line_idx, (uint16_t)(k_end - s0), wb, we});
                k = k_end;
            }
            s0 = s1;
        }
    }
    return !out_lines.empty();
}
// Primary Tier-2 word/syllable-synced lyrics provider: official Apple Music TTML / LyricsPlus syllable timing
// (zero API key, zero Musixmatch 403 WAF rate-limit blocks, true syllable-level prefill, 100% uncensored!).
bool query_apple_lyricsplus(const std::string& artist, const std::string& title, unsigned hint_sec,
                            std::vector<LyricsLineRaw>& out_lines,
                            std::vector<LyricWordRaw>& out_words,
                            std::string& out_lrc,
                            std::string* out_src_tag = nullptr) {
    out_lines.clear();
    out_words.clear();
    if (out_src_tag) out_src_tag->clear();
    if (title.empty()) return false;

    auto clean_q = [](std::string s) {
        // Normalize curly apostrophes/quotes to ASCII so queries match reliably
        for (size_t i = 0; i + 2 < s.size(); ++i) {
            if ((unsigned char)s[i] == 0xE2 && (unsigned char)s[i + 1] == 0x80 &&
                ((unsigned char)s[i + 2] == 0x99 || (unsigned char)s[i + 2] == 0x98)) {
                s.replace(i, 3, "'");
            }
        }
        return trim_copy(s);
    };
    auto strip_feat = [](std::string s) {
        for (const char* tag : {" (feat.", " (ft.", " [feat.", " [ft.", " (with ", " - Single", " - Remastered"}) {
            std::string low = s;
            for (char& c : low) c = (char)std::tolower((unsigned char)c);
            std::string tlow = tag;
            for (char& c : tlow) c = (char)std::tolower((unsigned char)c);
            auto p = low.find(tlow);
            if (p != std::string::npos && p >= 2) s = trim_copy(s.substr(0, p));
        }
        return s;
    };
    auto lp_str = [](const std::string& obj, const char* key) -> std::string {
        std::string kpat = std::string("\"") + key + "\"";
        size_t p = obj.find(kpat);
        if (p == std::string::npos) return {};
        p += kpat.size();
        while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t' || obj[p] == ':')) ++p;
        if (p >= obj.size() || obj[p] != '"') return {};
        ++p;
        std::string raw;
        for (; p < obj.size(); ++p) {
            if (obj[p] == '\\' && p + 1 < obj.size()) {
                raw.push_back(obj[p]);
                raw.push_back(obj[++p]);
            } else if (obj[p] == '"') {
                break;
            } else {
                raw.push_back(obj[p]);
            }
        }
        return json_unescape(raw);
    };
    auto lp_u64 = [](const std::string& obj, const char* key, bool& found) -> uint64_t {
        found = false;
        std::string kpat = std::string("\"") + key + "\"";
        size_t p = obj.find(kpat);
        if (p == std::string::npos) return 0;
        p += kpat.size();
        while (p < obj.size() && (obj[p] == ' ' || obj[p] == '\t' || obj[p] == ':')) ++p;
        if (p >= obj.size() || obj[p] < '0' || obj[p] > '9') return 0;
        found = true;
        uint64_t v = 0;
        while (p < obj.size() && obj[p] >= '0' && obj[p] <= '9') {
            v = v * 10 + (uint64_t)(obj[p] - '0');
            ++p;
        }
        return v;
    };
    auto find_matching = [](const std::string& s, size_t open_pos, char open_ch, char close_ch) -> size_t {
        int dep = 0;
        bool ins = false;
        for (size_t p = open_pos; p < s.size(); ++p) {
            char c = s[p];
            if (ins) {
                if (c == '\\' && p + 1 < s.size()) ++p;
                else if (c == '"') ins = false;
                continue;
            }
            if (c == '"') ins = true;
            else if (c == open_ch) ++dep;
            else if (c == close_ch && --dep == 0) return p + 1;
        }
        return std::string::npos;
    };
    auto is_credit_header_line = [](const std::string& txt, uint32_t beg_ms) -> bool {
        if (beg_ms >= 8000u) return false;
        // Filter QQ Music intro metadata/credit lines (e.g. "Title - Artist1/Artist2", "Writer1/Writer2/Writer3", "词：", "曲：")
        if (txt.find("\xE8\xAF\x8D\xEF\xBC\x9A") != std::string::npos || // 词：
            txt.find("\xE6\x9B\xB2\xEF\xBC\x9A") != std::string::npos || // 曲：
            txt.find("\xE7\xBC\x96\xE6\x9B\xB2") != std::string::npos || // 编曲
            txt.find("\xE4\xBD\x9C\xE8\xAF\x8D") != std::string::npos || // 作词
            txt.find("\xE4\xBD\x9C\xE6\x9B\xB2") != std::string::npos) { // 作曲
            return true;
        }
        size_t slashes = 0;
        for (char c : txt) { if (c == '/') ++slashes; }
        if (slashes >= 2) return true;
        if (beg_ms == 0u && txt.find(" - ") != std::string::npos) return true;
        return false;
    };

    const std::string qa = clean_q(artist);
    const std::string qt = clean_q(strip_feat(title));
    if (qt.empty()) return false;

    const wchar_t* hdrs = L"User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36\r\nAccept: application/json\r\n";

    // Two-pass query against LyricsPlus:
    //  Pass 0: "&source=apple" — gets official Apple Music Studio TTML first (cleanest syllable timing,
    //          zero QQ credit lines, works even when duration=0!).
    //  Pass 1: default (no &source= restriction) — searches Apple + Lyrics+ (Apple fused w/ QQ) + Deezer +
    //          QQ + Musixmatch-word! Unlocks word-by-word syllables on tracks where Apple alone only had type=Line or 404!
    for (int pass = 0; pass < 2; ++pass) {
        std::wstring path = L"/v2/lyrics/get?title=" + url_encode_w(qt);
        if (!qa.empty()) path += L"&artist=" + url_encode_w(qa);
        if (hint_sec > 0) path += L"&duration=" + std::to_wstring(hint_sec);
        if (pass == 0) path += L"&source=apple";

        std::vector<uint8_t> resp;
        DWORD http_st = 0;
        if (!download_url_bytes_hdrs_status(L"lyricsplus.binimum.org", path.c_str(), hdrs, resp, &http_st) || resp.empty()) {
            continue;
        }
        const std::string js(resp.begin(), resp.end());
        const std::string ltype = lp_str(js, "type");
        // Skip unsynced plain responses (type="None", e.g. Fuel - Shimmer) so we never emit fake [00:00.00] LRC!
        if (ltype != "Word" && ltype != "Syllable" && ltype != "Line") continue;

        size_t lp = js.find("\"lyrics\"");
        if (lp == std::string::npos) continue;
        size_t arr_s = js.find('[', lp);
        if (arr_s == std::string::npos) continue;
        size_t arr_e = find_matching(js, arr_s, '[', ']');
        if (arr_e == std::string::npos || arr_e <= arr_s + 2) continue;

        const bool want_word = (ltype == "Word" || ltype == "Syllable");
        const std::string meta_src = lp_str(js, "source");
        out_lines.clear();
        out_words.clear();
        std::string lrc_acc;
        size_t cur = arr_s + 1;
        while (cur < arr_e && out_lines.size() < 220) {
            size_t os = js.find('{', cur);
            if (os == std::string::npos || os >= arr_e) break;
            size_t oe = find_matching(js, os, '{', '}');
            if (oe == std::string::npos || oe > arr_e) break;
            cur = oe;

            std::string lobj = js.substr(os, oe - os);
            // Check line-level isBackground ONLY outside "syllabus":[...] (inside "element" or top-level),
            // never matching a single background ad-lib syllable inside a main vocal line!
            size_t sy_k = lobj.find("\"syllabus\"");
            size_t sy_s = (sy_k != std::string::npos) ? lobj.find('[', sy_k) : std::string::npos;
            size_t sy_e = (sy_s != std::string::npos) ? find_matching(lobj, sy_s, '[', ']') : std::string::npos;
            auto has_bg_true = [](const std::string& s, size_t from, size_t to) -> bool {
                if (from >= to || to > s.size()) return false;
                size_t p1 = s.find("\"isBackground\":true", from);
                if (p1 != std::string::npos && p1 < to) return true;
                size_t p2 = s.find("\"isBackground\": true", from);
                return (p2 != std::string::npos && p2 < to);
            };
            const bool line_is_bg = (sy_s != std::string::npos && sy_e != std::string::npos)
                ? (has_bg_true(lobj, 0, sy_s) || has_bg_true(lobj, sy_e, lobj.size()))
                : has_bg_true(lobj, 0, lobj.size());
            if (line_is_bg) continue;

            bool has_lt = false, has_ld = false;
            const uint32_t line_beg_ms = (uint32_t)lp_u64(lobj, "time", has_lt);
            const uint32_t line_dur_ms = (uint32_t)lp_u64(lobj, "duration", has_ld);
            if (!has_lt) continue;
            const uint32_t line_end_ms = line_beg_ms + std::max<uint32_t>(180u, line_dur_ms);

            bool parsed_syl = false;
            if (want_word && sy_s != std::string::npos && sy_e != std::string::npos && sy_e > sy_s + 2) {
                std::string full_txt;
                std::vector<uint32_t> ch_beg, ch_end;
                bool prev_sp = true;
                size_t sc = sy_s + 1;
                while (sc < sy_e) {
                    size_t sos = lobj.find('{', sc);
                    if (sos == std::string::npos || sos >= sy_e) break;
                    size_t soe = find_matching(lobj, sos, '{', '}');
                    if (soe == std::string::npos || soe > sy_e) break;
                    sc = soe;
                    std::string sobj = lobj.substr(sos, soe - sos);
                    if (sobj.find("\"isBackground\":true") != std::string::npos ||
                        sobj.find("\"isBackground\": true") != std::string::npos) {
                        continue;
                    }
                    bool has_wt = false, has_wd = false;
                    uint32_t wb = (uint32_t)lp_u64(sobj, "time", has_wt);
                    uint32_t wd = (uint32_t)lp_u64(sobj, "duration", has_wd);
                    if (!has_wt) wb = line_beg_ms;
                    uint32_t we = wb + std::max<uint32_t>(25u, wd);
                    std::string ttxt = lp_str(sobj, "text");
                    for (size_t qi = 0; qi + 2 < ttxt.size(); ++qi) {
                        if ((unsigned char)ttxt[qi] == 0xE2 && (unsigned char)ttxt[qi + 1] == 0x80 &&
                            ((unsigned char)ttxt[qi + 2] == 0x99 || (unsigned char)ttxt[qi + 2] == 0x98)) {
                            ttxt.replace(qi, 3, "'");
                        }
                    }
                    for (unsigned char ch : ttxt) {
                        if (ch == '~') ch = '-';
                        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
                            if (!prev_sp) {
                                full_txt.push_back(' ');
                                ch_beg.push_back(wb);
                                ch_end.push_back(we);
                                prev_sp = true;
                            }
                        } else if (ch >= 0x20) {
                            full_txt.push_back((char)ch);
                            ch_beg.push_back(wb);
                            ch_end.push_back(we);
                            prev_sp = false;
                        }
                    }
                }
                while (!full_txt.empty() && full_txt.back() == ' ') {
                    full_txt.pop_back();
                    ch_beg.pop_back();
                    ch_end.pop_back();
                }
                if (!full_txt.empty() && !is_credit_header_line(full_txt, line_beg_ms)) {
                    if (has_any_censored_lyric_text(full_txt)) {
                        restore_masked_profanity_stream(full_txt, ch_beg, ch_end);
                    }
                    size_t s0 = 0;
                    while (s0 < full_txt.size() && out_lines.size() < 220) {
                        while (s0 < full_txt.size() && full_txt[s0] == ' ') ++s0;
                        if (s0 >= full_txt.size()) break;
                        size_t s1 = lyric_wrap_split_pos(full_txt, s0);
                        while (s1 > s0 && full_txt[s1 - 1] == ' ') --s1;
                        if (s1 <= s0) break;
                        if (s1 - s0 > 107) s1 = s0 + 107;

                        const uint16_t line_idx = (uint16_t)out_lines.size();
                        LyricsLineRaw litem{};
                        litem.time_ms = ch_beg[s0];
                        copy_str(litem.text, sizeof(litem.text), full_txt.substr(s0, s1 - s0));
                        out_lines.push_back(litem);

                        size_t k = s0;
                        while (k < s1 && out_words.size() < 2400) {
                            uint32_t wb = ch_beg[k];
                            uint32_t we = std::min<uint32_t>(line_end_ms + 250u, ch_end[k]);
                            size_t k_end = k + 1;
                            while (k_end < s1 && ch_beg[k_end] == wb && ch_end[k_end] == ch_end[k]) ++k_end;
                            while (k_end < s1 && full_txt[k_end] == ' ') {
                                we = std::max<uint32_t>(we, ch_end[k_end]);
                                ++k_end;
                            }
                            if (we <= wb) we = wb + 30u;
                            out_words.push_back({line_idx, (uint16_t)(k_end - s0), wb, we});
                            k = k_end;
                        }
                        s0 = s1;
                    }
                    parsed_syl = true;
                }
            }
            if (!parsed_syl && !want_word) {
                std::string ltxt = lp_str(lobj, "text");
                for (size_t qi = 0; qi + 2 < ltxt.size(); ++qi) {
                    if ((unsigned char)ltxt[qi] == 0xE2 && (unsigned char)ltxt[qi + 1] == 0x80 &&
                        ((unsigned char)ltxt[qi + 2] == 0x99 || (unsigned char)ltxt[qi + 2] == 0x98)) {
                        ltxt.replace(qi, 3, "'");
                    }
                }
                ltxt = trim_copy(ltxt);
                if (!ltxt.empty() && !is_credit_header_line(ltxt, line_beg_ms)) {
                    char tbuf[32];
                    const unsigned mm = line_beg_ms / 60000u;
                    const unsigned ss = (line_beg_ms % 60000u) / 1000u;
                    const unsigned cs = (line_beg_ms % 1000u) / 10u;
                    std::snprintf(tbuf, sizeof(tbuf), "[%02u:%02u.%02u]", mm, ss, cs);
                    lrc_acc += tbuf;
                    lrc_acc += ltxt;
                    lrc_acc.push_back('\n');
                }
            }
        }
        if (!out_lines.empty() && !out_words.empty()) {
            if (out_src_tag) {
                if (meta_src.find("Deezer") != std::string::npos) *out_src_tag = "deezer-syllable";
                else if (meta_src.find("QQ") != std::string::npos && meta_src.find("Apple") != std::string::npos) *out_src_tag = "lyricsplus-syllable";
                else if (meta_src.find("QQ") != std::string::npos) *out_src_tag = "qq-syllable";
                else if (meta_src.find("Musixmatch") != std::string::npos) *out_src_tag = "lp-musixmatch-word";
                else *out_src_tag = "apple-syllable";
            }
            return true;
        }
        out_lines.clear();
        out_words.clear();
        if (!lrc_acc.empty() && out_lrc.empty()) {
            out_lrc = std::move(lrc_acc);
        }
    }
    return false;
}
} // namespace

void fetch_lyrics_for(const std::string& raw_artist, const std::string& raw_title, uint32_t hint_dur_ms = 0) {
    if (!g_artist_shm || raw_title.empty() || is_placeholder_meta(raw_artist, raw_title)) return;
    const std::string artist = clean_artist_query(raw_artist);
    const std::string title = trim_copy(raw_title);
    const unsigned hint_sec = (hint_dur_ms >= 5000u) ? ((hint_dur_ms + 500u) / 1000u) : 0u;
    static unsigned s_last_resolved_lyric_sec = 0;
    unsigned prev_resolved_sec = 0;
    {
        std::lock_guard<std::mutex> alk(g_artist_mu);
        static unsigned s_last_lyrics_hint_sec = 0;
        const bool same_track = g_artist_shm && title == g_artist_shm->lyrics_title &&
                                artist == g_artist_shm->lyrics_artist;
        const bool dur_upgrade = same_track && hint_sec > 0 &&
            (s_last_lyrics_hint_sec == 0 ||
             std::abs(static_cast<int>(hint_sec) - static_cast<int>(s_last_lyrics_hint_sec)) >= 4);
        // Only skip a late duration upgrade if we ALREADY have Tier-2 word-synced lyrics matching the real song duration within +-3s!
        // If we only had Tier-1 line-synced LRC (e.g. initial length 0 s prevented duration-matched LyricsPlus/Deezer syllable lookup),
        // let dur_upgrade re-fetch so we upgrade cleanly to Tier-2 word-synced prefill!
        if (same_track && dur_upgrade && g_artist_shm && g_artist_shm->lyrics_synced >= 2u &&
            g_artist_shm->lyrics_count > 0 && s_last_resolved_lyric_sec > 0 &&
            std::abs(static_cast<int>(s_last_resolved_lyric_sec) - static_cast<int>(hint_sec)) <= 3) {
            s_last_lyrics_hint_sec = hint_sec;
            return;
        }
        if (same_track && !dur_upgrade &&
            (g_artist_shm->lyrics_loading != 0 || g_artist_shm->lyrics_count > 0 ||
             std::strcmp(g_artist_shm->lyrics_status, "No lyrics found") == 0)) {
            return;
        }
        s_last_lyrics_hint_sec = hint_sec;
        if (!same_track) s_last_resolved_lyric_sec = 0;
        prev_resolved_sec = s_last_resolved_lyric_sec;
        if (g_artist_shm && (!same_track || g_artist_shm->lyrics_count == 0)) {
            g_artist_shm->lyrics_loading = 1;
            g_artist_shm->lyrics_synced = 0;
            g_artist_shm->lyrics_count = 0;
            g_artist_shm->lyrics_word_count = 0;
            copy_str(g_artist_shm->lyrics_title, sizeof(g_artist_shm->lyrics_title), title);
            copy_str(g_artist_shm->lyrics_artist, sizeof(g_artist_shm->lyrics_artist), artist);
            copy_str(g_artist_shm->lyrics_status, sizeof(g_artist_shm->lyrics_status), "Loading lyrics...");
            ++g_artist_shm->seq;
        }
    }
    const uint64_t lreq = ++g_lyrics_req_gen;
    std::string full_collab_artist = trim_copy(raw_artist);
    if (const size_t em_p = full_collab_artist.find("\xE2\x80\x94"); em_p != std::string::npos) {
        full_collab_artist = trim_copy(full_collab_artist.substr(0, em_p));
    }
    std::thread([lreq, artist, full_collab_artist, title, hint_sec, prev_resolved_sec]() {
        try {
        // Debounce rapid NEXT/PREV track skipping (550ms) so flipping through 10+ tracks never fires a burst
        // of simultaneous Musixmatch/LRCLIB requests that trip API rate limits (HTTP 403)!
        for (int dw = 0; dw < 11; ++dw) {
            Sleep(50);
            if (lreq != g_lyrics_req_gen.load()) return;
        }
        std::vector<LyricsLineRaw> parsed;
        std::vector<LyricWordRaw> parsed_words;
        bool is_synced = false;
        bool is_word_synced = false;
        unsigned matched_dur_sec = 0;
        const char* src_tag = "none";

        std::string synced, plain, mxm_rs_raw, mxm_sub_lrc;
        // Spotify lists multi-artist tracks as "Artist1, Artist2, Artist3", which can miss exact artist_name lookups;
        // prepare the primary artist name so Musixmatch / LRCLIB fall back cleanly if the full comma string misses.
        std::string primary_artist = artist;
        if (const size_t comma_p = primary_artist.find(','); comma_p != std::string::npos && comma_p > 0) {
            primary_artist = trim_copy(primary_artist.substr(0, comma_p));
        }
        // 1. Primary Tier-2 source: Apple Music / Lyrics+ / Deezer / QQ Studio Syllable timing (via LyricsPlus —
        //    true syllable prefill, zero API keys, zero Musixmatch 403 WAF blocks, 100% uncensored!)
        std::string apple_lrc;
        std::string lp_src_tag;
        if (!title.empty()) {
            if (query_apple_lyricsplus(artist, title, hint_sec, parsed, parsed_words, apple_lrc, &lp_src_tag) && !parsed.empty()) {
                is_synced = true;
                is_word_synced = true;
                matched_dur_sec = hint_sec;
                src_tag = lp_src_tag.empty() ? "apple-syllable" : lp_src_tag.c_str();
            } else if (!primary_artist.empty() && primary_artist != artist &&
                       query_apple_lyricsplus(primary_artist, title, hint_sec, parsed, parsed_words, apple_lrc, &lp_src_tag) && !parsed.empty()) {
                is_synced = true;
                is_word_synced = true;
                matched_dur_sec = hint_sec;
                src_tag = lp_src_tag.empty() ? "apple-syllable" : lp_src_tag.c_str();
            } else if (!full_collab_artist.empty() && full_collab_artist != artist && full_collab_artist != primary_artist &&
                       query_apple_lyricsplus(full_collab_artist, title, hint_sec, parsed, parsed_words, apple_lrc, &lp_src_tag) && !parsed.empty()) {
                is_synced = true;
                is_word_synced = true;
                matched_dur_sec = hint_sec;
                src_tag = lp_src_tag.empty() ? "apple-syllable" : lp_src_tag.c_str();
            }
        }
        if (lreq != g_lyrics_req_gen.load()) return;

        // 2. Secondary Tier-2 source: Musixmatch RichSync (only called when Apple Music syllable sync wasn't available,
        //    reducing Musixmatch calls by ~80% so it avoids AWS WAF 403 rate limits!)
        if (parsed.empty() && !title.empty()) {
            query_musixmatch_lyrics(artist, title, hint_sec, parsed, parsed_words, mxm_rs_raw, synced, plain, &matched_dur_sec);
            if (parsed.empty() && !full_collab_artist.empty() && full_collab_artist != artist) {
                query_musixmatch_lyrics(full_collab_artist, title, hint_sec, parsed, parsed_words, mxm_rs_raw, synced, plain, &matched_dur_sec);
            }
            if (parsed.empty() && synced.empty() && !primary_artist.empty() && primary_artist != artist) {
                query_musixmatch_lyrics(primary_artist, title, hint_sec, parsed, parsed_words, mxm_rs_raw, synced, plain, &matched_dur_sec);
            }
            mxm_sub_lrc = synced;
            if (!parsed.empty()) {
                is_synced = true;
                is_word_synced = true;
                src_tag = "musixmatch-richsync";
            } else if (!synced.empty()) {
                src_tag = "musixmatch-lrc";
            } else if (!apple_lrc.empty()) {
                synced = apple_lrc;
                src_tag = "apple-lrc";
            } else if (!plain.empty()) {
                src_tag = "musixmatch-plain";
            }
        }
        if (lreq != g_lyrics_req_gen.load()) return;

        bool richsync_needs_uncensor = false;
        for (const auto& ln : parsed) {
            if (has_any_censored_lyric_text(ln.text)) {
                richsync_needs_uncensor = true;
                break;
            }
        }
        const bool synced_needs_uncensor = !synced.empty() && has_any_censored_lyric_text(synced);

        // 2. Fallback source: lrclib.net synced LRC / plain lyrics if Musixmatch had no synced match
        auto parse_num_field = [](const std::string& js, const char* key_quoted) -> double {
            size_t p = js.find(key_quoted);
            if (p == std::string::npos) return -1.0;
            p = js.find(':', p + std::strlen(key_quoted));
            if (p == std::string::npos) return -1.0;
            ++p;
            while (p < js.size() && (js[p] == ' ' || js[p] == '\t')) ++p;
            return std::strtod(js.c_str() + p, nullptr);
        };
        std::string lrclib_unc_lrc;
        std::string lrclib_unc_plain;
        auto try_parse = [&](const std::string& js, bool require_synced) -> bool {
            const double lrc_d = parse_num_field(js, "\"duration\"");
            if (lrc_d >= 5.0 && lrc_d <= 7200.0) {
                record_resolved_duration(artist, title, (uint32_t)(lrc_d * 1000.0 + 0.5));
            }
            std::string sy = json_field_multiline(js, "syncedLyrics");
            std::string pl = json_field_multiline(js, "plainLyrics");
            if (require_synced && sy.empty()) return false;
            if (sy.empty() && pl.empty()) return false;
            if (!sy.empty()) {
                const bool sy_clean = !has_any_censored_lyric_text(sy);
                const bool cur_clean = !lrclib_unc_lrc.empty() && !has_any_censored_lyric_text(lrclib_unc_lrc);
                if (lrclib_unc_lrc.empty() || (sy_clean && !cur_clean)) {
                    lrclib_unc_lrc = sy;
                }
                if (parsed.empty() && (synced.empty() || (synced_needs_uncensor && sy_clean))) {
                    synced = std::move(sy);
                    src_tag = "lrclib-lrc";
                    if (lrc_d >= 5.0 && lrc_d <= 7200.0) matched_dur_sec = static_cast<unsigned>(lrc_d + 0.5);
                }
            }
            if (!pl.empty()) {
                if (lrclib_unc_plain.empty() && !has_any_censored_lyric_text(pl)) {
                    lrclib_unc_plain = pl;
                }
                if (plain.empty() || pl.size() > plain.size() + 32) {
                    plain = std::move(pl);
                    if (synced.empty() && parsed.empty()) src_tag = "lrclib-plain";
                }
            }
            return true;
        };
        const bool need_lrclib = (parsed.empty() && (synced.empty() || synced_needs_uncensor)) || richsync_needs_uncensor;
        if (need_lrclib && !artist.empty()) {
            std::vector<uint8_t> js_b;
            std::wstring path = L"/api/get?artist_name=" + url_encode_w(artist) + L"&track_name=" + url_encode_w(title);
            if (hint_sec > 0) path += L"&duration=" + std::to_wstring(hint_sec);
            bool got_lrc = download_url_bytes(L"lrclib.net", path.c_str(), js_b) && !js_b.empty() &&
                           try_parse(std::string(js_b.begin(), js_b.end()), false);
            if (!got_lrc && !primary_artist.empty() && primary_artist != artist) {
                js_b.clear();
                std::wstring path_p = L"/api/get?artist_name=" + url_encode_w(primary_artist) + L"&track_name=" + url_encode_w(title);
                if (hint_sec > 0) path_p += L"&duration=" + std::to_wstring(hint_sec);
                if (download_url_bytes(L"lrclib.net", path_p.c_str(), js_b) && !js_b.empty()) {
                    try_parse(std::string(js_b.begin(), js_b.end()), false);
                }
            }
        }
        // CRITICAL: Even if /api/get returned a match, if it was a censored Musixmatch mirror (e.g. "b-", "d-", "S-"),
        // we MUST still query /api/search so we pick up the uncensored LRCLIB version (e.g. "Juice WRLD, Lil Uzi Vert")!
        auto have_clean_unc_lrc = [&]() {
            return !lrclib_unc_lrc.empty() && !has_any_censored_lyric_text(lrclib_unc_lrc);
        };
        auto run_lrclib_search = [&](const std::string& q_str) {
            if (q_str.empty()) return;
            std::vector<uint8_t> js_b;
            std::wstring path = L"/api/search?q=" + url_encode_w(q_str);
            if (!download_url_bytes(L"lrclib.net", path.c_str(), js_b) || js_b.empty()) return;
            std::string js(js_b.begin(), js_b.end());
            std::string best_sy, best_pl;
            unsigned best_lrc_sec = 0;
            double best_score = 1e9;
            size_t cur = 0;
            int seen_objs = 0;
            while (cur < js.size() && seen_objs < 16) {
                size_t os = js.find('{', cur);
                if (os == std::string::npos) break;
                int dep = 0; bool ins = false;
                size_t end_p = js.size();
                for (size_t p = os; p < js.size(); ++p) {
                    char c = js[p];
                    if (ins) { if (c == '\\' && p + 1 < js.size()) ++p; else if (c == '"') ins = false; continue; }
                    if (c == '"') ins = true;
                    else if (c == '{') ++dep;
                    else if (c == '}' && --dep == 0) { end_p = p + 1; break; }
                }
                if (end_p <= os) break;
                ++seen_objs;
                std::string obj = js.substr(os, end_p - os);
                std::string sy = json_field_multiline(obj, "syncedLyrics");
                std::string pl = json_field_multiline(obj, "plainLyrics");
                if (!pl.empty() && lrclib_unc_plain.empty() && !has_any_censored_lyric_text(pl)) {
                    lrclib_unc_plain = pl;
                }
                if (!sy.empty() || (!pl.empty() && plain.empty() && best_sy.empty())) {
                    double d = parse_num_field(obj, "\"duration\"");
                    double diff = (hint_sec > 0 && d > 0.0) ? std::fabs(d - double(hint_sec)) : 5.0;
                    const double cens_pen = (!sy.empty() && has_any_censored_lyric_text(sy)) ? 250.0 : 0.0;
                    double score = diff + cens_pen + (sy.empty() ? 1000.0 : 0.0);
                    if (score < best_score) {
                        best_score = score;
                        if (d >= 5.0 && d <= 7200.0) {
                            record_resolved_duration(artist, title, (uint32_t)(d * 1000.0 + 0.5));
                            best_lrc_sec = static_cast<unsigned>(d + 0.5);
                        }
                        if (!sy.empty()) best_sy = std::move(sy);
                        if (!pl.empty()) best_pl = std::move(pl);
                    }
                }
                cur = end_p;
            }
            if (!best_sy.empty()) {
                const bool b_clean = !has_any_censored_lyric_text(best_sy);
                if (lrclib_unc_lrc.empty() || (b_clean && !have_clean_unc_lrc())) {
                    lrclib_unc_lrc = best_sy;
                }
                if (parsed.empty() && (synced.empty() || (synced_needs_uncensor && b_clean))) {
                    synced = std::move(best_sy);
                    src_tag = "lrclib-lrc";
                    if (best_lrc_sec > 0) matched_dur_sec = best_lrc_sec;
                }
            }
            if (!best_pl.empty() && (plain.empty() || best_pl.size() > plain.size() + 32)) {
                plain = std::move(best_pl);
                if (synced.empty() && parsed.empty()) src_tag = "lrclib-plain";
            }
        };
        if ((parsed.empty() && (synced.empty() || (synced_needs_uncensor && !have_clean_unc_lrc()))) ||
            (richsync_needs_uncensor && !have_clean_unc_lrc())) {
            run_lrclib_search(artist.empty() ? title : (artist + " " + title));
            if (!have_clean_unc_lrc()) {
                // Retry with stripped "(feat. ...)" / "[...]" base title + primary artist if needed
                std::string base_title = title;
                for (const char* tag : {" (feat.", " (ft.", " [feat.", " [ft.", " (with "}) {
                    const size_t tp = base_title.find(tag);
                    if (tp != std::string::npos && tp > 0) {
                        base_title = trim_copy(base_title.substr(0, tp));
                    }
                }
                const std::string alt_q = primary_artist.empty() ? base_title : (primary_artist + " " + base_title);
                if (!alt_q.empty() && alt_q != (artist.empty() ? title : (artist + " " + title))) {
                    run_lrclib_search(alt_q);
                }
            }
        }
        if (richsync_needs_uncensor && !mxm_rs_raw.empty()) {
            std::string netease_unc_lrc;
            if (!have_clean_unc_lrc()) {
                netease_unc_lrc = query_netease_uncensored_lrc(artist, title, hint_sec);
            }
            // If synced LRCLIB & Netease were both unavailable/censored, pass clean plainLyrics as a timestamp-free anchor reference
            std::string plain_as_lrc;
            if (netease_unc_lrc.empty() && !have_clean_unc_lrc() && !lrclib_unc_plain.empty()) {
                plain_as_lrc = lrclib_unc_plain;
            }
            std::vector<LyricsLineRaw> unc_lines;
            std::vector<LyricWordRaw> unc_words;
            if (parse_mxm_richsync_json(mxm_rs_raw, mxm_sub_lrc, lrclib_unc_lrc,
                                        !netease_unc_lrc.empty() ? netease_unc_lrc : plain_as_lrc,
                                        unc_lines, unc_words) &&
                !unc_lines.empty()) {
                parsed = std::move(unc_lines);
                parsed_words = std::move(unc_words);
                src_tag = "musixmatch-richsync-uncensored";
            }
        }
        if (parsed.empty() && !synced.empty() && has_any_censored_lyric_text(synced)) {
            if (have_clean_unc_lrc()) {
                synced = lrclib_unc_lrc;
                src_tag = "lrclib-lrc";
            } else {
                std::string ne_lrc = query_netease_uncensored_lrc(artist, title, hint_sec);
                if (!ne_lrc.empty() && !has_any_censored_lyric_text(ne_lrc)) {
                    synced = std::move(ne_lrc);
                }
                synced = restore_masked_profanity_lrc(synced);
            }
        }
        if (parsed.empty() && synced.empty() && plain.empty() && !artist.empty() && hint_sec > 0) {
            std::vector<uint8_t> js_b;
            std::wstring path2 = L"/api/get?artist_name=" + url_encode_w(artist) + L"&track_name=" + url_encode_w(title);
            if (download_url_bytes(L"lrclib.net", path2.c_str(), js_b) && !js_b.empty()) {
                try_parse(std::string(js_b.begin(), js_b.end()), false);
            }
        }
        if (lreq != g_lyrics_req_gen.load()) return;

        // 1a. If initial media player reported length=0s (so LyricsPlus default multi-source pass lacked duration),
        //     and LRCLIB just resolved the real song duration, retry LyricsPlus WITH matched_dur_sec right now!
        //     This unlocks Deezer / Lyrics+ (Apple+QQ) syllable sync on the very first load!
        if (parsed.empty() && hint_sec == 0 && matched_dur_sec >= 5u && !title.empty()) {
            std::string dummy_lrc;
            if (query_apple_lyricsplus(artist, title, matched_dur_sec, parsed, parsed_words, dummy_lrc, &lp_src_tag) && !parsed.empty()) {
                is_synced = true;
                is_word_synced = true;
                src_tag = lp_src_tag.empty() ? "apple-syllable" : lp_src_tag.c_str();
            } else if (!primary_artist.empty() && primary_artist != artist &&
                       query_apple_lyricsplus(primary_artist, title, matched_dur_sec, parsed, parsed_words, dummy_lrc, &lp_src_tag) && !parsed.empty()) {
                is_synced = true;
                is_word_synced = true;
                src_tag = lp_src_tag.empty() ? "apple-syllable" : lp_src_tag.c_str();
            }
        }
        if (lreq != g_lyrics_req_gen.load()) return;

        // 1b. If Musixmatch had no RichSync word timings (only LRC or nothing), try studio syllable-synced YRC
        //     and automatically uncensor any '*' words using Musixmatch's uncensored LRC text!
        if (parsed.empty() && !title.empty()) {
            unsigned yrc_dur_sec = 0;
            if (query_netease_yrc_lyrics(artist, title, hint_sec, synced, parsed, parsed_words, &yrc_dur_sec) && !parsed.empty()) {
                is_synced = true;
                is_word_synced = true;
                if (yrc_dur_sec > 0) matched_dur_sec = yrc_dur_sec;
                src_tag = "studio-yrc";
            }
        }
        if (lreq != g_lyrics_req_gen.load()) return;

        if (parsed.empty() && !synced.empty()) {
            is_synced = true;
            struct RawLrc {
                uint32_t tms;
                size_t order;
                bool is_dot;
                std::string text;
            };
            std::vector<RawLrc> entries;
            int32_t lrc_offset_ms = 0;
            size_t pos = 0;
            size_t ord = 0;
            while (pos < synced.size()) {
                size_t nl = synced.find('\n', pos);
                std::string ln = (nl == std::string::npos) ? synced.substr(pos) : synced.substr(pos, nl - pos);
                pos = (nl == std::string::npos) ? synced.size() : (nl + 1);
                size_t lb = ln.find('[');
                if (lb != std::string::npos && ln.size() >= lb + 5) {
                    auto rb = ln.find(']', lb);
                    if (rb != std::string::npos && rb >= lb + 4 && rb < ln.size()) {
                        std::string ts = trim_copy(ln.substr(lb + 1, rb - lb - 1));
                        if (ts.size() > 7 &&
                            (ts.compare(0, 7, "offset:") == 0 || ts.compare(0, 7, "OFFSET:") == 0)) {
                            lrc_offset_ms = static_cast<int32_t>(std::clamp<long>(
                                std::strtol(ts.c_str() + 7, nullptr, 10), -30000L, 30000L));
                            continue;
                        }
                        auto col = ts.find(':');
                        if (col != std::string::npos && col > 0 && col + 1 < ts.size()) {
                            char* endp = nullptr;
                            unsigned mm = (unsigned)std::strtoul(ts.substr(0, col).c_str(), &endp, 10);
                            if (endp && *endp == '\0') {
                                double ss = std::strtod(ts.substr(col + 1).c_str(), nullptr);
                                int64_t raw_tms = static_cast<int64_t>(mm) * 60000LL +
                                                  static_cast<int64_t>(ss * 1000.0 + 0.5) -
                                                  static_cast<int64_t>(lrc_offset_ms);
                                uint32_t tms = static_cast<uint32_t>(std::max<int64_t>(0LL, raw_tms));
                                std::string body = (rb + 1 < ln.size()) ? trim_copy(ln.substr(rb + 1)) : std::string();
                                bool dot = body.empty();
                                if (dot) body = "...";
                                entries.push_back({tms, ord++, dot, std::move(body)});
                            }
                        }
                    }
                }
            }
            while (!entries.empty() && entries.back().is_dot) {
                entries.pop_back();
            }
            std::stable_sort(entries.begin(), entries.end(), [](const RawLrc& a, const RawLrc& b) {
                if (a.tms != b.tms) return a.tms < b.tms;
                return a.order < b.order;
            });
            for (const auto& e : entries) {
                if (parsed.size() >= 220) break;
                if (e.is_dot && !parsed.empty() && std::strcmp(parsed.back().text, "...") == 0) continue;
                wrap_and_append_lyric(parsed, e.tms, e.text);
            }
            if (!parsed.empty()) {
                synthesize_words_for_lrc_lines(parsed, parsed_words);
            }
        }
        if (parsed.empty() && !plain.empty()) {
            is_synced = false;
            if (has_any_censored_lyric_text(plain)) {
                plain = restore_masked_profanity_lrc(plain);
            }
            size_t pos = 0;
            while (pos < plain.size() && parsed.size() < 220) {
                size_t nl = plain.find('\n', pos);
                std::string ln = (nl == std::string::npos) ? plain.substr(pos) : plain.substr(pos, nl - pos);
                pos = (nl == std::string::npos) ? plain.size() : (nl + 1);
                const std::string tr = trim_copy(ln);
                if (tr.find("NOT for Commercial use") != std::string::npos) break;
                if (tr.size() >= 8 && tr.front() == '(' && tr.back() == ')' &&
                    std::all_of(tr.begin() + 1, tr.end() - 1, [](unsigned char c) { return std::isdigit(c) != 0; })) {
                    continue;
                }
                wrap_and_append_lyric(parsed, 0, tr);
            }
        }

        std::lock_guard<std::mutex> alk(g_artist_mu);
        if (!g_artist_shm || lreq != g_lyrics_req_gen.load()) return;
        const uint32_t new_sync_tier = is_word_synced ? 2u : (is_synced ? 1u : 0u);
        const bool same_loaded_track = (title == g_artist_shm->lyrics_title && artist == g_artist_shm->lyrics_artist);
        const bool prev_dur_bad = (hint_sec > 0 && prev_resolved_sec > 0 &&
                                   std::abs(static_cast<int>(prev_resolved_sec) - static_cast<int>(hint_sec)) > 4);
        const bool new_dur_exact = (hint_sec > 0 && matched_dur_sec > 0 &&
                                    std::abs(static_cast<int>(matched_dur_sec) - static_cast<int>(hint_sec)) <= 3);
        const bool allow_exact_dur_replace = prev_dur_bad && new_dur_exact && (new_sync_tier >= 1u);
        if (same_loaded_track && g_artist_shm->lyrics_count > 0 &&
            (parsed.empty() || (new_sync_tier < g_artist_shm->lyrics_synced && !allow_exact_dur_replace))) {
            // Never downgrade already-loaded higher-tier lyrics unless replacing a wrong-length edit with an exact-duration synced match!
            g_artist_shm->lyrics_loading = 0;
            return;
        }
        s_last_resolved_lyric_sec = matched_dur_sec;
        g_artist_shm->lyrics_loading = 0;
        g_artist_shm->lyrics_synced = new_sync_tier;
        copy_str(g_artist_shm->lyrics_title, sizeof(g_artist_shm->lyrics_title), title);
        copy_str(g_artist_shm->lyrics_artist, sizeof(g_artist_shm->lyrics_artist), artist);
        g_artist_shm->lyrics_count = (uint32_t)std::min<size_t>(parsed.size(), 220);
        for (uint32_t i = 0; i < g_artist_shm->lyrics_count; ++i) {
            g_artist_shm->lyrics_lines[i] = parsed[i];
        }
        g_artist_shm->lyrics_word_count = (uint32_t)std::min<size_t>(parsed_words.size(), 2400);
        for (uint32_t i = 0; i < g_artist_shm->lyrics_word_count; ++i) {
            g_artist_shm->lyrics_words[i] = parsed_words[i];
        }
        copy_str(g_artist_shm->lyrics_status, sizeof(g_artist_shm->lyrics_status),
                 parsed.empty() ? "No lyrics found" : "");
        ++g_artist_shm->seq;
        logf("imedia: lyrics '%s - %s' -> %u lines, %u words (%s)",
             artist.c_str(), title.c_str(), g_artist_shm->lyrics_count, g_artist_shm->lyrics_word_count, src_tag);
        } catch (...) {
            std::lock_guard<std::mutex> alk(g_artist_mu);
            if (g_artist_shm && lreq == g_lyrics_req_gen.load()) {
                g_artist_shm->lyrics_loading = 0;
                ++g_artist_shm->seq;
            }
        }
    }).detach();
}

extern ULONGLONG g_seek_latch_until_ms;
void play_all_playlist(size_t idx, bool enqueue_only, bool shuffle) {
    if (g_live_station_idx < 0) return;
    SavedPlaylist pl;
    {
        std::lock_guard<std::mutex> lk(g_playlists_mu);
        if (idx >= g_saved_playlists.size()) return;
        pl = g_saved_playlists[idx];
    }
    if (pl.tracks.empty()) return;

    std::vector<size_t> order(pl.tracks.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    if (shuffle && order.size() > 1) {
        uint32_t seed = (uint32_t)GetTickCount64() ^ 0x9E3779B9u;
        for (size_t i = order.size() - 1; i > 0; --i) {
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            size_t j = (size_t)(seed % (i + 1));
            std::swap(order[i], order[j]);
        }
    }

    const int cur_st = g_radio.station_index();
    if (cur_st == g_spotify_station_idx) g_stream_brand_kind.store(1);
    else if (cur_st == g_apple_station_idx) g_stream_brand_kind.store(2);
    else if (cur_st == g_soundcloud_station_idx) g_stream_brand_kind.store(3);
    else if (pl.source == "Spotify") g_stream_brand_kind.store(1);
    else if (pl.source == "Apple") g_stream_brand_kind.store(2);
    else if (pl.source == "SoundCloud") g_stream_brand_kind.store(3);

    // Grab any already-decoded thumbnails from SHM for tracks [0..63]
    std::vector<std::vector<uint8_t>> cached_thumbs(pl.tracks.size());
    if (g_artist_shm) {
        std::lock_guard<std::mutex> alk(g_artist_mu);
        if (g_artist_shm && std::string(g_artist_shm->playlist_title) == pl.title) {
            for (size_t i = 0; i < pl.tracks.size() && i < 64 && i < g_artist_shm->playlist_track_count; ++i) {
                if ((g_artist_shm->pl_track_art_mask & (1ull << i)) != 0 &&
                    std::strcmp(pl.tracks[i].title, g_artist_shm->playlist_tracks[i].title) == 0) {
                    cached_thumbs[i].assign(g_artist_shm->pl_track_arts[i],
                                            g_artist_shm->pl_track_arts[i] + ART_THUMB_BYTES);
                }
            }
        }
    }

    const bool prefer_sc_pl = (pl.source == "SoundCloud") || is_soundcloud_context_active();

    auto build_qm = [&](size_t ti) -> QueuedMeta {
        const auto& tr = pl.tracks[ti];
        const std::string t = tr.title;
        const std::string a = tr.artist;
        const std::string disp = a.empty() ? t : (a + " - " + t);
        QueuedMeta qm;
        qm.qid = g_next_qid.fetch_add(1);
        qm.key = disp;
        qm.title = t;
        qm.artist = a;
        qm.yt_query = make_service_stream_query(disp, tr.dur_ms, prefer_sc_pl);
        qm.art_url = (ti < pl.track_art_urls.size()) ? pl.track_art_urls[ti] : std::string();
        qm.dur_ms = tr.dur_ms;
        qm.art_rgba = cached_thumbs[ti];
        {
            std::lock_guard<std::mutex> klk(g_yt_search_mu);
            auto it = g_yt_search_cache.find(disp);
            if (it != g_yt_search_cache.end() && !it->second.id.empty()) {
                qm.track = it->second;
                if (qm.track.duration <= 0.1 && tr.dur_ms > 0) qm.track.duration = double(tr.dur_ms) / 1000.0;
                qm.track.title = t;
                if (!a.empty()) qm.track.artist = a;
                qm.track.qid = qm.qid;
                qm.resolved = true;
            } else if (ti < pl.track_stream_ids.size() && !pl.track_stream_ids[ti].empty()) {
                qm.track.id = pl.track_stream_ids[ti];
                qm.track.title = t;
                qm.track.artist = a;
                qm.track.duration = (tr.dur_ms > 0) ? (double(tr.dur_ms) / 1000.0) : 0.0;
                qm.track.art_url = qm.art_url;
                qm.track.qid = qm.qid;
                qm.resolved = true;
                g_yt_search_cache[disp] = qm.track;
            }
        }
        return qm;
    };

    if (enqueue_only) {
        size_t added = 0;
        {
            std::lock_guard<std::mutex> lk(g_live_meta_mu);
            for (size_t oi : order) {
                const auto& tr = pl.tracks[oi];
                if (tr.title[0] == '\0') continue;
                const std::string disp = tr.artist[0] ? (std::string(tr.artist) + " - " + tr.title) : std::string(tr.title);
                if (std::find_if(g_live_queue.begin(), g_live_queue.end(),
                                 [&](const QueuedMeta& m) { return m.key == disp; }) != g_live_queue.end()) {
                    continue;
                }
                g_live_queue.push_back(build_qm(oi));
                ++added;
            }
        }
        if (added > 0) {
            if (g_shuffle.load()) { g_radio.set_shuffle(false); g_shuffle = false; }
            sync_live_queue_to_engine();
            publish_queue_to_shm();
            ensure_queue_resolver_started();
            g_queue_cv.notify_all();
        }
        logf("imedia: playlist queue all '%s' -> added %zu tracks", pl.title.c_str(), added);
        return;
    }

    // Play All: launch first track immediately & queue all remaining tracks in order
    fm::spotify_set_playing(false);
    {
        auto sp_now = fm::spotify_state();
        g_last_auto_media = (sp_now.found && sp_now.playing && sp_now.target >= 1 && sp_now.target <= 3) ? sp_now.target : 0;
    }
    const size_t first_idx = order[0];
    const auto& first = pl.tracks[first_idx];
    const std::string f_title = first.title;
    const std::string f_artist = first.artist;
    const std::string f_disp = f_artist.empty() ? f_title : (f_artist + " - " + f_title);
    const std::string f_art_url = (first_idx < pl.track_art_urls.size()) ? pl.track_art_urls[first_idx] : std::string();
    const uint32_t f_dur_ms = first.dur_ms;

    logf("imedia: playlist play all '%s' (%zu tracks, shuffle=%d, first=%s)",
         pl.title.c_str(), order.size(), shuffle ? 1 : 0, f_disp.c_str());

    const uint64_t play_req = ++g_artist_play_req_id;
    ++g_live_req_id;
    g_user_paused = false;
    g_seek_latch_until_ms = 0;
    g_loading_live = true;
    {
        std::lock_guard<std::mutex> lk(g_live_meta_mu);
        g_live_meta_title = f_title;
        g_live_meta_artist = f_artist;
        g_live_meta_dur_ms = f_dur_ms;
        g_live_queue.clear();
        for (size_t k = 1; k < order.size(); ++k) {
            size_t oi = order[k];
            if (pl.tracks[oi].title[0] != '\0') {
                g_live_queue.push_back(build_qm(oi));
            }
        }
    }
    if (g_shuffle.load()) { g_radio.set_shuffle(false); g_shuffle = false; }
    if (!cached_thumbs[first_idx].empty()) {
        {
            std::lock_guard<std::mutex> olk(g_thumb_override_mu);
            g_thumb_override_key = f_artist + "|" + f_title;
            g_thumb_override_rgba = cached_thumbs[first_idx];
        }
        fm::custom_logo_update_thumb_rgba64(cached_thumbs[first_idx].data());
        g_thumb_have_art = true;
    } else {
        {
            std::lock_guard<std::mutex> olk(g_thumb_override_mu);
            g_thumb_override_key.clear();
            g_thumb_override_rgba.clear();
        }
        if (!f_art_url.empty()) {
            std::thread([f_art_url, f_artist, f_title, play_req]() {
                std::vector<uint8_t> rgba;
                if (decode_url_thumb_64(f_art_url, rgba) && play_req == g_artist_play_req_id.load()) {
                    {
                        std::lock_guard<std::mutex> olk(g_thumb_override_mu);
                        g_thumb_override_key = f_artist + "|" + f_title;
                        g_thumb_override_rgba = rgba;
                    }
                    fm::custom_logo_update_thumb_rgba64(rgba.data());
                    g_thumb_have_art = true;
                }
            }).detach();
        }
    }
    const int st_idx = g_live_station_idx;
    g_radio.set_hold_queue(true);
    g_radio.set_tracks(st_idx, {});
    while (g_radio.station_index() != st_idx && g_radio.station_count() > 1) {
        g_radio.next_station();
    }
    fm::NowPlaying np_art;
    np_art.title = f_title;
    np_art.artist = f_artist;
    np_art.text = f_disp;
    update_wheel_artwork(np_art);
    fetch_lyrics_for(f_artist, f_title, f_dur_ms);
    g_radio.clear_playback();
    if (g_game_sound) fm::game_feed_flush();
    fm::wheel_select_custom();

    sync_live_queue_to_engine();
    publish_queue_to_shm();
    ensure_queue_resolver_started();
    g_queue_cv.notify_all();

    fm::YtConfig cfg;
    cfg.dir = g_dir;
    cfg.auto_download = true;
    cfg.auto_update = false;
    cfg.cache_mb = 2048;
    const std::string q = make_service_stream_query(f_disp, f_dur_ms, prefer_sc_pl);
    const std::string f_known_sid = (first_idx < pl.track_stream_ids.size()) ? pl.track_stream_ids[first_idx] : std::string();
    std::thread([cfg, q, f_disp, f_title, f_artist, f_dur_ms, f_known_sid, st_idx, play_req]() {
        fm::YtTrack resolved;
        bool ok = false;
        {
            std::lock_guard<std::mutex> klk(g_yt_search_mu);
            auto it = g_yt_search_cache.find(f_disp);
            if (it != g_yt_search_cache.end() && !it->second.id.empty()) {
                resolved = it->second;
                ok = true;
            }
        }
        if (!ok && !f_known_sid.empty()) {
            resolved.id = f_known_sid;
            resolved.title = f_title;
            resolved.artist = f_artist;
            resolved.duration = (f_dur_ms > 0) ? (double(f_dur_ms) / 1000.0) : 0.0;
            ok = true;
        }
        if (!ok) {
            fm::yt_resolve_query(logf, cfg, q, [&](std::vector<fm::YtTrack> found) {
                if (!found.empty() && !found[0].id.empty()) {
                    resolved = std::move(found[0]);
                    ok = true;
                }
            }, true);
        } else if (resolved.stream_url.empty()) {
            fm::yt_warm_stream_url(resolved, logf);
        }
        if (play_req != g_artist_play_req_id.load()) return;
        if (!ok) {
            g_radio.set_hold_queue(false);
            g_loading_live = false;
            return;
        }
        if (resolved.duration <= 0.1 && f_dur_ms > 0) resolved.duration = double(f_dur_ms) / 1000.0;
        resolved.title = f_title;
        if (!f_artist.empty()) resolved.artist = f_artist;
        {
            std::lock_guard<std::mutex> klk(g_yt_search_mu);
            g_yt_search_cache[f_disp] = resolved;
        }
        {
            std::lock_guard<std::mutex> lk(g_live_meta_mu);
            if (resolved.duration > 0.1) g_live_meta_dur_ms = (uint32_t)(resolved.duration * 1000.0);
        }
        record_track_ids({resolved});
        g_loading_live = false;
        g_radio.play_track_now(st_idx, std::move(resolved));
        g_user_paused = false;
        g_radio.set_playing(g_last_audible.load(std::memory_order_acquire));
        if (can_control_playback()) fm::wheel_select_custom();
    }).detach();
}

void artist_play_or_queue_song(const std::string& raw, bool enqueue_only) {
    if (g_live_station_idx < 0 || raw.empty()) return;
    std::string artist, title;
    uint32_t hint_dur_ms = 0;
    const size_t sep = raw.find('\t');
    if (sep != std::string::npos) {
        artist = raw.substr(0, sep);
        const size_t sep2 = raw.find('\t', sep + 1);
        if (sep2 != std::string::npos) {
            title = raw.substr(sep + 1, sep2 - (sep + 1));
            hint_dur_ms = (uint32_t)std::strtoul(raw.substr(sep2 + 1).c_str(), nullptr, 10);
        } else {
            title = raw.substr(sep + 1);
        }
    } else {
        const size_t d = raw.find(" - ");
        if (d != std::string::npos) {
            artist = raw.substr(0, d);
            title = raw.substr(d + 3);
        } else {
            title = raw;
        }
    }
    if (title.empty()) return;
    const std::string disp_line = artist.empty() ? title : (artist + " - " + title);
    const int prev_st = g_radio.station_index();
    if (prev_st == g_spotify_station_idx) g_stream_brand_kind.store(1);
    else if (prev_st == g_apple_station_idx) g_stream_brand_kind.store(2);
    else if (prev_st == g_soundcloud_station_idx) g_stream_brand_kind.store(3);

    const bool prefer_sc = (prev_st == g_soundcloud_station_idx) || (g_stream_brand_kind.load() == 3);
    const std::string q = make_service_stream_query(disp_line, hint_dur_ms, prefer_sc);
    const int st_idx = g_live_station_idx;

    if (!enqueue_only) {
        fm::spotify_set_playing(false);
        auto sp_now = fm::spotify_state();
        g_last_auto_media = (sp_now.found && sp_now.playing && sp_now.target >= 1 && sp_now.target <= 3) ? sp_now.target : 0;
    }

    auto find_cached_thumb_rgba = [&]() -> std::vector<uint8_t> {
        std::vector<uint8_t> out;
        if (!g_artist_shm) return out;
        std::lock_guard<std::mutex> alk(g_artist_mu);
        if (!g_artist_shm) return out;
        for (uint32_t i = 0; i < g_artist_shm->song_count && i < 24 && out.empty(); ++i) {
            if ((g_artist_shm->song_art_mask & (1u << i)) != 0 &&
                title == g_artist_shm->songs[i].title &&
                (artist.empty() || artist == g_artist_shm->songs[i].artist)) {
                out.assign(g_artist_shm->song_arts[i], g_artist_shm->song_arts[i] + ART_THUMB_BYTES);
            }
        }
        for (uint32_t i = 0; i < g_artist_shm->playlist_track_count && i < 1024 && out.empty(); ++i) {
            if (title == g_artist_shm->playlist_tracks[i].title &&
                i < 64 && (g_artist_shm->pl_track_art_mask & (1ull << i)) != 0) {
                out.assign(g_artist_shm->pl_track_arts[i], g_artist_shm->pl_track_arts[i] + ART_THUMB_BYTES);
            }
        }
        for (uint32_t i = 0; i < g_artist_shm->queue_count && i < 8 && out.empty(); ++i) {
            if ((g_artist_shm->queue_art_mask & (1u << i)) != 0 &&
                title == g_artist_shm->queue_items[i].title) {
                out.assign(g_artist_shm->queue_arts[i], g_artist_shm->queue_arts[i] + ART_THUMB_BYTES);
            }
        }
        if (out.empty()) {
            for (uint32_t i = 0; i < g_artist_shm->album_track_count && i < 32; ++i) {
                if (title == g_artist_shm->album_tracks[i].title) {
                    if (g_artist_shm->hero_art_ready != 0) {
                        out.resize(ART_THUMB_BYTES);
                        for (uint32_t py = 0; py < 64; ++py) {
                            for (uint32_t px = 0; px < 64; ++px) {
                                const uint32_t sx = px * 2, sy = py * 2;
                                uint32_t r = 0, g = 0, b = 0;
                                for (uint32_t dy = 0; dy < 2; ++dy) {
                                    for (uint32_t dx = 0; dx < 2; ++dx) {
                                        const size_t o = ((sy + dy) * 128u + (sx + dx)) * 4u;
                                        r += g_artist_shm->hero_art[o + 0];
                                        g += g_artist_shm->hero_art[o + 1];
                                        b += g_artist_shm->hero_art[o + 2];
                                    }
                                }
                                const size_t d = (py * 64u + px) * 4u;
                                out[d + 0] = (uint8_t)(r / 4u);
                                out[d + 1] = (uint8_t)(g / 4u);
                                out[d + 2] = (uint8_t)(b / 4u);
                                out[d + 3] = 255;
                            }
                        }
                    } else {
                        for (uint32_t j = 0; j < g_artist_shm->album_count && j < 16; ++j) {
                            if (g_artist_shm->albums[j].collection_id == g_artist_shm->selected_album_id &&
                                (g_artist_shm->album_art_mask & (1u << j)) != 0) {
                                out.assign(g_artist_shm->album_arts[j], g_artist_shm->album_arts[j] + ART_THUMB_BYTES);
                                break;
                            }
                        }
                    }
                    break;
                }
            }
        }
        return out;
    };

    fm::YtConfig cfg;
    cfg.dir = g_dir;
    cfg.auto_download = true;
    cfg.auto_update = false;
    cfg.cache_mb = 2048;

    if (!enqueue_only) {
        logf("imedia: artist play -> %s", disp_line.c_str());
        const uint64_t play_req = ++g_artist_play_req_id;
        ++g_live_req_id;
        g_user_paused = false;
        g_seek_latch_until_ms = 0;
        g_loading_live = true;
        {
            std::lock_guard<std::mutex> lk(g_live_meta_mu);
            g_live_meta_title = title;
            g_live_meta_artist = artist;
            g_live_meta_dur_ms = hint_dur_ms;
            g_live_queue.erase(std::remove_if(g_live_queue.begin(), g_live_queue.end(),
                                              [&](const QueuedMeta& m) { return m.key == disp_line; }),
                               g_live_queue.end());
        }
        publish_queue_to_shm();
        std::vector<uint8_t> cached_art = find_cached_thumb_rgba();
        if (cached_art.size() == ART_THUMB_BYTES) {
            {
                std::lock_guard<std::mutex> olk(g_thumb_override_mu);
                g_thumb_override_key = artist + "|" + title;
                g_thumb_override_rgba = cached_art;
            }
            fm::custom_logo_update_thumb_rgba64(cached_art.data());
            g_thumb_have_art = true;
        } else {
            std::lock_guard<std::mutex> olk(g_thumb_override_mu);
            g_thumb_override_key.clear();
            g_thumb_override_rgba.clear();
        }
        // Hold Up Next queue while resolving so RadioEngine::worker() never prematurely pops queued songs,
        // and switch to Live Link FIRST so update_wheel_artwork never sees Apple/Spotify SMTC station!
        g_radio.set_hold_queue(true);
        g_radio.set_tracks(st_idx, {});
        while (g_radio.station_index() != st_idx && g_radio.station_count() > 1) {
            g_radio.next_station();
        }
        fm::NowPlaying np_art;
        np_art.title = title;
        np_art.artist = artist;
        np_art.text = disp_line;
        update_wheel_artwork(np_art);
        fetch_lyrics_for(artist, title, hint_dur_ms);
        g_radio.clear_playback();
        sync_live_queue_to_engine();
        if (g_game_sound) fm::game_feed_flush();
        fm::wheel_select_custom();

        auto start_resolved = [st_idx, play_req, hint_dur_ms, disp_line, title, artist](fm::YtTrack t) {
            if (play_req != g_artist_play_req_id.load()) return;
            if (t.duration <= 0.1 && hint_dur_ms > 0) t.duration = double(hint_dur_ms) / 1000.0;
            t.title = title;
            if (!artist.empty()) t.artist = artist;
            {
                std::lock_guard<std::mutex> klk(g_yt_search_mu);
                g_yt_search_cache[disp_line] = t;
            }
            {
                std::lock_guard<std::mutex> lk(g_live_meta_mu);
                if (t.duration > 0.1) g_live_meta_dur_ms = (uint32_t)(t.duration * 1000.0);
            }
            record_track_ids({t});
            if (g_shuffle.load()) {
                g_radio.set_shuffle(false);
                g_shuffle = false;
            }
            g_loading_live = false;
            g_radio.play_track_now(st_idx, std::move(t));
            g_user_paused = false;
            g_radio.set_playing(g_last_audible.load(std::memory_order_acquire));
            if (can_control_playback()) fm::wheel_select_custom();
        };

        // Fast-path: if pre-warmed direct stream URL is already in memory, launch immediately on this tick (0 ms wait)!
        fm::YtTrack prewarmed;
        bool instant_ready = false;
        {
            std::lock_guard<std::mutex> klk(g_yt_search_mu);
            auto it = g_yt_search_cache.find(disp_line);
            if (it != g_yt_search_cache.end() && !it->second.id.empty() && !it->second.stream_url.empty()) {
                prewarmed = it->second;
                instant_ready = true;
            }
        }
        if (instant_ready) {
            start_resolved(std::move(prewarmed));
            return;
        }

        std::thread([cfg, q, disp_line, play_req, start_resolved]() {
            try {
                fm::YtTrack cached;
                bool hit = false;
                {
                    std::lock_guard<std::mutex> klk(g_yt_search_mu);
                    auto it = g_yt_search_cache.find(disp_line);
                    if (it != g_yt_search_cache.end() && !it->second.id.empty()) {
                        cached = it->second;
                        hit = true;
                    }
                }
                if (hit) {
                    fm::yt_warm_stream_url(cached, logf);
                    start_resolved(std::move(cached));
                    return;
                }
                fm::yt_resolve_query(logf, cfg, q, [&](std::vector<fm::YtTrack> found) {
                    if (found.empty()) {
                        if (play_req == g_artist_play_req_id.load()) {
                            g_radio.set_hold_queue(false);
                            g_loading_live = false;
                        }
                        return;
                    }
                    start_resolved(std::move(found[0]));
                }, true);
            } catch (...) {
                if (play_req == g_artist_play_req_id.load()) {
                    g_radio.set_hold_queue(false);
                    g_loading_live = false;
                }
            }
        }).detach();
    } else {
        logf("imedia: artist queue -> %s", disp_line.c_str());
        std::vector<uint8_t> cached_art = find_cached_thumb_rgba();
        bool added = false;
        {
            std::lock_guard<std::mutex> lk(g_live_meta_mu);
            if (std::find_if(g_live_queue.begin(), g_live_queue.end(),
                             [&](const QueuedMeta& m) { return m.key == disp_line; }) == g_live_queue.end()) {
                QueuedMeta qm;
                qm.qid = g_next_qid.fetch_add(1);
                qm.key = disp_line;
                qm.title = title;
                qm.artist = artist;
                qm.yt_query = q;
                qm.dur_ms = hint_dur_ms;
                qm.art_rgba = std::move(cached_art);
                {
                    std::lock_guard<std::mutex> klk(g_yt_search_mu);
                    auto it = g_yt_search_cache.find(disp_line);
                    if (it != g_yt_search_cache.end() && !it->second.id.empty()) {
                        qm.track = it->second;
                        if (qm.track.duration <= 0.1 && hint_dur_ms > 0) qm.track.duration = double(hint_dur_ms) / 1000.0;
                        qm.track.title = title;
                        if (!artist.empty()) qm.track.artist = artist;
                        qm.track.qid = qm.qid;
                        qm.resolved = true;
                    }
                }
                g_live_queue.push_back(std::move(qm));
                added = true;
            }
        }
        if (added) {
            if (g_shuffle.load()) {
                g_radio.set_shuffle(false);
                g_shuffle = false;
            }
            sync_live_queue_to_engine();
            publish_queue_to_shm();
            ensure_queue_resolver_started();
            g_queue_cv.notify_all();
        }
    }
}

extern int g_am_lyr_manual_idx;
void advance_next_track() {
    if (!can_control_playback()) {
        logf("imedia: Next ignored (no earbuds, vehicle, or hijacked speaker active)");
        return;
    }
    g_user_paused = false;
    g_am_lyr_manual_idx = -1;
    g_seek_latch_until_ms = 0;
    QueuedMeta front{};
    bool has_q = false;
    {
        std::lock_guard<std::mutex> lk(g_live_meta_mu);
        if (!g_live_queue.empty()) {
            has_q = true;
            front = g_live_queue.front();
        }
    }
    if (has_q && g_live_station_idx >= 0) {
        const int cur_st = g_radio.station_index();
        if (cur_st == g_spotify_station_idx) g_stream_brand_kind.store(1);
        else if (cur_st == g_apple_station_idx) g_stream_brand_kind.store(2);
        else if (cur_st == g_soundcloud_station_idx) g_stream_brand_kind.store(3);
        if (cur_st == g_spotify_station_idx || cur_st == g_apple_station_idx || cur_st == g_soundcloud_station_idx) {
            fm::spotify_set_playing(false);
            auto sp_now = fm::spotify_state();
            g_last_auto_media = (sp_now.found && sp_now.playing && sp_now.target >= 1 && sp_now.target <= 3) ? sp_now.target : 0;
        }
        if (front.resolved && !front.track.id.empty()) {
            {
                std::lock_guard<std::mutex> lk(g_live_meta_mu);
                g_live_meta_title = front.title;
                g_live_meta_artist = front.artist;
                g_live_meta_dur_ms = front.dur_ms;
                if (!g_live_queue.empty() && g_live_queue.front().qid == front.qid) {
                    g_live_queue.erase(g_live_queue.begin());
                }
            }
            if (front.art_rgba.size() == ART_THUMB_BYTES) {
                {
                    std::lock_guard<std::mutex> olk(g_thumb_override_mu);
                    g_thumb_override_key = front.artist + "|" + front.title;
                    g_thumb_override_rgba = front.art_rgba;
                }
                fm::custom_logo_update_thumb_rgba64(front.art_rgba.data());
                g_thumb_have_art = true;
            } else {
                std::lock_guard<std::mutex> olk(g_thumb_override_mu);
                g_thumb_override_key.clear();
                g_thumb_override_rgba.clear();
            }
            sync_live_queue_to_engine();
            publish_queue_to_shm();
            if (g_game_sound) fm::game_feed_flush();
            g_radio.play_track_now(g_live_station_idx, front.track);
            g_radio.set_playing(g_last_audible.load(std::memory_order_acquire));
            fm::NowPlaying np_art;
            np_art.title = front.title;
            np_art.artist = front.artist;
            np_art.text = front.key;
            update_wheel_artwork(np_art);
            fetch_lyrics_for(front.artist, front.title, front.dur_ms);
            fm::wheel_select_custom();
            g_queue_cv.notify_all();
            logf("imedia: skip -> queued track %s (qid=%llu)", front.key.c_str(), (unsigned long long)front.qid);
            return;
        }
        // Front not resolved yet: pop from queue and start direct fast play so Next responds immediately
        {
            std::lock_guard<std::mutex> lk(g_live_meta_mu);
            if (!g_live_queue.empty() && g_live_queue.front().qid == front.qid) {
                g_live_queue.erase(g_live_queue.begin());
            }
        }
        publish_queue_to_shm();
        g_queue_cv.notify_all();
        std::string payload = front.artist + "\t" + front.title + "\t" + std::to_string(front.dur_ms);
        artist_play_or_queue_song(payload, false);
        return;
    }
    if (g_game_sound) fm::game_feed_flush();
    g_radio.next_track();
}

void init_bridge() {
    g_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                               sizeof(BridgeState), fm::adapter::ipc::shm_name(fm::adapter::ipc::ShmChannel::Bridge));
    if (g_map) {
        g_bridge = static_cast<BridgeState*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(BridgeState)));
        if (g_bridge && g_bridge->magic != BRIDGE_MAGIC) {
            std::memset(g_bridge, 0, sizeof(BridgeState));
            g_bridge->magic = BRIDGE_MAGIC;
            g_bridge->version = 1;
            g_bridge->phone_theme_idx = 0xFFFFFFFFu;
        }
        if (g_bridge) fm::text_hook_set_media_focus_ptr(&g_bridge->phone_media_focused);
    }
    g_artist_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                      sizeof(ArtistBridge), fm::adapter::ipc::shm_name(fm::adapter::ipc::ShmChannel::Artist));
    if (g_artist_map) {
        g_artist_shm = static_cast<ArtistBridge*>(MapViewOfFile(g_artist_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ArtistBridge)));
        if (g_artist_shm && g_artist_shm->magic != ARTIST_MAGIC) {
            std::memset(g_artist_shm, 0, sizeof(ArtistBridge));
            g_artist_shm->magic = ARTIST_MAGIC;
        }
    }
}

void clear_cache_dir() {
    if (g_dir.empty()) return;
    std::wstring dir = g_dir + L"\\cache";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void init_radio() {
    g_dir = module_dir(g_mod) + L"\\iMedia";
    CreateDirectoryW(g_dir.c_str(), nullptr);
    CreateDirectoryW((g_dir + L"\\music").c_str(), nullptr);
    fm::game_audio_preload_indexes(g_dir + L"\\custom-index.lsix");
    clear_cache_dir();

    scan_music_dir(g_dir + L"\\music", g_local_files);

    fm::Station local_st;
    local_st.name = L"Local Music";
    g_stations.push_back(local_st);

    g_spotify_station_idx = (int)g_stations.size();
    fm::Station sp_st;
    sp_st.name = L"Spotify";
    sp_st.media = 1;
    g_stations.push_back(sp_st);

    g_apple_station_idx = (int)g_stations.size();
    fm::Station am_st;
    am_st.name = L"Apple Music";
    am_st.media = 2;
    g_stations.push_back(am_st);

    g_soundcloud_station_idx = (int)g_stations.size();
    fm::Station sc_st;
    sc_st.name = L"SoundCloud";
    sc_st.media = 3;
    g_stations.push_back(sc_st);

    load_youtube_txt();

    g_live_station_idx = (int)g_stations.size();
    fm::Station live_st;
    live_st.name = L"Live Link";
    live_st.youtube = true;
    g_stations.push_back(live_st);

    fm::SpotifyConfig sp_cfg;
    sp_cfg.player = "auto";
    sp_cfg.apple_player = "auto";
    sp_cfg.soundcloud_player = "auto";
    sp_cfg.launch = false;
    sp_cfg.apple_launch = false;
    sp_cfg.soundcloud_launch = false;
    fm::spotify_start(logf, sp_cfg);
    fm::spotcap_set_boost_db(0.0f);
    fm::spotcap_start(logf);
    static bool s_atexit_registered = false;
    if (!s_atexit_registered) {
        s_atexit_registered = true;
        std::atexit([]() {
            // Runs during normal ExitProcess BEFORE DllMain(DLL_PROCESS_DETACH), while COM/WASAPI are still alive!
            fm::spotcap_set(false, 1.0f);
            fm::spotify_set_active(0);
            fm::spotcap_restore_volumes();
            fm::spotify_restore_volumes();
        });
    }
    fm::yt_init_fast_clients(logf, g_dir);

    int start_station = 0;
    if (g_local_files.empty() && !g_yt_station_idx.empty()) {
        start_station = g_yt_station_idx[0];
    }
    g_radio.start(logf, g_stations, g_local_files, g_shuffle.load(), 85, start_station);
    g_radio.set_playing(false);

    if (!g_yt_urls.empty()) {
        fm::YtConfig cfg;
        cfg.dir = g_dir;
        cfg.auto_download = true;
        cfg.auto_update = true;
        cfg.cache_mb = 2048;
        fm::yt_start(logf, cfg, g_yt_urls, [](int i, std::vector<fm::YtTrack> tracks) {
            record_track_ids(tracks);
            if (i >= 0 && i < (int)g_yt_station_idx.size()) {
                g_radio.set_tracks(g_yt_station_idx[i], std::move(tracks));
            }
        });
    }
}

ULONGLONG g_last_bridge_seek_ms = 0;

struct RawGamepadState {
    uint16_t buttons;
    uint8_t left_trigger;
    uint8_t right_trigger;
    int16_t thumb_lx;
    int16_t thumb_ly;
    int16_t thumb_rx;
    int16_t thumb_ry;
};

struct RawXInputState {
    DWORD packet_number;
    RawGamepadState gamepad;
};

void read_pad_state(uint16_t& out_buttons, uint8_t& out_lt, uint8_t& out_rt, int16_t* out_ly = nullptr, int16_t* out_lx = nullptr) {
    using GetPadStateFn = BOOL(WINAPI*)(RawGamepadState*);
    using XInputGetStateFn = DWORD(WINAPI*)(DWORD, RawXInputState*);
    using SdlGetGamepadsFn = uint32_t*(__cdecl*)(int*);
    using SdlGetGamepadFromIdFn = void*(__cdecl*)(uint32_t);
    using SdlGetGamepadAxisFn = int16_t(__cdecl*)(void*, int);
    using SdlGetGamepadButtonFn = bool(__cdecl*)(void*, int);
    using SdlFreeFn = void(__cdecl*)(void*);

    static GetPadStateFn s_vh_pad = nullptr;
    static XInputGetStateFn s_xi_pad = nullptr;
    static SdlGetGamepadsFn s_sdl_get_pads = nullptr;
    static SdlGetGamepadFromIdFn s_sdl_from_id = nullptr;
    static SdlGetGamepadAxisFn s_sdl_axis = nullptr;
    static SdlGetGamepadButtonFn s_sdl_btn = nullptr;
    static SdlFreeFn s_sdl_free = nullptr;
    static bool s_resolved = false;
    static bool s_resolved_sdl = false;
    if (!s_resolved) {
        s_resolved = true;
        if (HMODULE vh = GetModuleHandleW(L"ViceHook.dll")) {
            s_vh_pad = reinterpret_cast<GetPadStateFn>(GetProcAddress(vh, "getPadState"));
        }
        HMODULE xi = GetModuleHandleW(L"xinput1_4.dll");
        if (!xi) xi = LoadLibraryW(L"xinput1_4.dll");
        if (xi) s_xi_pad = reinterpret_cast<XInputGetStateFn>(GetProcAddress(xi, "XInputGetState"));
    }
    if (!s_resolved_sdl && !s_vh_pad && !s_xi_pad) {
        if (HMODULE sdl = GetModuleHandleW(L"SDL3.dll")) {
            s_sdl_get_pads = reinterpret_cast<SdlGetGamepadsFn>(GetProcAddress(sdl, "SDL_GetGamepads"));
            s_sdl_from_id  = reinterpret_cast<SdlGetGamepadFromIdFn>(GetProcAddress(sdl, "SDL_GetGamepadFromID"));
            s_sdl_axis     = reinterpret_cast<SdlGetGamepadAxisFn>(GetProcAddress(sdl, "SDL_GetGamepadAxis"));
            s_sdl_btn      = reinterpret_cast<SdlGetGamepadButtonFn>(GetProcAddress(sdl, "SDL_GetGamepadButton"));
            s_sdl_free     = reinterpret_cast<SdlFreeFn>(GetProcAddress(sdl, "SDL_free"));
            s_resolved_sdl = true;
        }
    }
    out_buttons = 0;
    out_lt = 0;
    out_rt = 0;
    int best_ly = 0;
    int best_lx = 0;
    bool got_vh = false;
    bool got_xi = false;
    if (s_vh_pad) {
        RawGamepadState p{};
        if (s_vh_pad(&p)) {
            out_buttons = p.buttons;
            out_lt = p.left_trigger;
            out_rt = p.right_trigger;
            best_ly = p.thumb_ly;
            best_lx = p.thumb_lx;
            got_vh = true;
        }
    }
    if (!got_vh && s_xi_pad) {
        for (DWORD i = 0; i < 4; ++i) {
            RawXInputState xs{};
            if (s_xi_pad(i, &xs) == ERROR_SUCCESS) {
                got_xi = true;
                out_buttons |= xs.gamepad.buttons;
                if (xs.gamepad.left_trigger > out_lt) out_lt = xs.gamepad.left_trigger;
                if (xs.gamepad.right_trigger > out_rt) out_rt = xs.gamepad.right_trigger;
                if (std::abs(int(xs.gamepad.thumb_ly)) > std::abs(best_ly)) best_ly = xs.gamepad.thumb_ly;
                if (std::abs(int(xs.gamepad.thumb_lx)) > std::abs(best_lx)) best_lx = xs.gamepad.thumb_lx;
            }
        }
    }
    // Never poll SDL3.dll from the game's script thread when ViceHook or XInput already supplied pad state,
    // avoiding cross-thread contention with Vodka's dedicated SDL3 poll/rumble thread!
    if (!got_vh && !got_xi && s_sdl_get_pads && s_sdl_from_id && s_sdl_axis && s_sdl_btn) {
        int count = 0;
        uint32_t* ids = s_sdl_get_pads(&count);
        if (ids) {
            for (int i = 0; i < count; ++i) {
                if (void* gp = s_sdl_from_id(ids[i])) {
                    // Map SDL3 buttons to XInput bitmask (never touches Right Stick axes!)
                    if (s_sdl_btn(gp, 11)) out_buttons |= 0x0001u; // DPAD_UP
                    if (s_sdl_btn(gp, 12)) out_buttons |= 0x0002u; // DPAD_DOWN
                    if (s_sdl_btn(gp, 13)) out_buttons |= 0x0004u; // DPAD_LEFT
                    if (s_sdl_btn(gp, 14)) out_buttons |= 0x0008u; // DPAD_RIGHT
                    if (s_sdl_btn(gp, 6))  out_buttons |= 0x0010u; // START
                    if (s_sdl_btn(gp, 4))  out_buttons |= 0x0020u; // BACK
                    if (s_sdl_btn(gp, 7))  out_buttons |= 0x0040u; // L3
                    if (s_sdl_btn(gp, 8))  out_buttons |= 0x0080u; // R3
                    if (s_sdl_btn(gp, 9))  out_buttons |= 0x0100u; // LB
                    if (s_sdl_btn(gp, 10)) out_buttons |= 0x0200u; // RB
                    if (s_sdl_btn(gp, 0))  out_buttons |= 0x1000u; // SOUTH (Cross / A)
                    if (s_sdl_btn(gp, 1))  out_buttons |= 0x2000u; // EAST  (Circle / B)
                    if (s_sdl_btn(gp, 2))  out_buttons |= 0x4000u; // WEST  (Square / X)
                    if (s_sdl_btn(gp, 3))  out_buttons |= 0x8000u; // NORTH (Triangle / Y)
                    const int sdl_lx = std::clamp(static_cast<int>(s_sdl_axis(gp, 0)), -32767, 32767);
                    const int sdl_ly = std::clamp(-static_cast<int>(s_sdl_axis(gp, 1)), -32767, 32767);
                    if (std::abs(sdl_lx) > std::abs(best_lx)) best_lx = sdl_lx;
                    if (std::abs(sdl_ly) > std::abs(best_ly)) best_ly = sdl_ly;
                    const int lt_raw = (std::max)(0, static_cast<int>(s_sdl_axis(gp, 4)));
                    const int rt_raw = (std::max)(0, static_cast<int>(s_sdl_axis(gp, 5)));
                    const uint8_t lt_u8 = static_cast<uint8_t>((std::min)(255, (lt_raw * 255) / 32767));
                    const uint8_t rt_u8 = static_cast<uint8_t>((std::min)(255, (rt_raw * 255) / 32767));
                    if (lt_u8 > out_lt) out_lt = lt_u8;
                    if (rt_u8 > out_rt) out_rt = rt_u8;
                }
            }
            if (s_sdl_free) s_sdl_free(ids);
        }
    }
    if (out_ly) *out_ly = static_cast<int16_t>(std::clamp(best_ly, -32767, 32767));
    if (out_lx) *out_lx = static_cast<int16_t>(std::clamp(best_lx, -32767, 32767));
    if (g_bridge && g_bridge->magic == BRIDGE_MAGIC) {
        const uint32_t hle = g_bridge->hle_pad_state;
        out_buttons |= static_cast<uint16_t>(hle & 0xFFFFu);
        const uint8_t hlt = static_cast<uint8_t>((hle >> 16) & 0xFFu);
        const uint8_t hrt = static_cast<uint8_t>((hle >> 24) & 0xFFu);
        if (hlt > out_lt) out_lt = hlt;
        if (hrt > out_rt) out_rt = hrt;
    }
}

void tick_phone_trigger_seek(double dt, bool allow_seek) {
    static double s_scrub_timer = 0.0;
    if (!allow_seek) {
        s_scrub_timer = 0.0;
        return;
    }
    uint16_t btns = 0;
    uint8_t lt = 0, rt = 0;
    read_pad_state(btns, lt, rt);
    (void)btns;
    int dir = 0;
    int step_ms = 0;
    double interval = 0.0;
    if (rt > 30 && rt >= lt) {
        dir = 1;
        step_ms = (rt > 200) ? 2000 : 1000;
        interval = (rt > 200) ? 0.25 : 0.28;
    } else if (lt > 30) {
        dir = -1;
        step_ms = (lt > 200) ? 2000 : 1000;
        interval = (lt > 200) ? 0.25 : 0.28;
    }
    if (dir != 0) {
        s_scrub_timer -= dt;
        if (s_scrub_timer <= 0.0) {
            if (GetTickCount64() - g_last_bridge_seek_ms > 450) {
                g_user_paused = false;
                g_radio.seek_by(dir * step_ms);
            }
            s_scrub_timer = interval;
        }
    } else {
        s_scrub_timer = 0.0;
    }
}

void copy_str(char* dst, size_t cap, const std::string& src) {
    if (cap == 0) return;
    size_t n = std::min(cap - 1, src.size());
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

void process_bridge_commands() {
    if (!g_bridge || g_bridge->magic != BRIDGE_MAGIC) return;
    fm::text_hook_set_media_focus(g_bridge->phone_media_focused != 0);
    uint32_t sseq = g_bridge->ui_sound_seq;
    if (sseq != g_last_ui_sound_seq) {
        g_last_ui_sound_seq = sseq;
        if (sseq != 0) fm::rbf_phone_play_click_sound();
    }
    uint32_t seq = g_bridge->cmd_seq;
    if (seq == g_last_cmd_seq) return;
    g_last_cmd_seq = seq;
    uint32_t cmd = g_bridge->cmd_type;
    switch (cmd) {
        case CMD_PLAY_PAUSE:
            onPlayPause(nullptr);
            break;
        case CMD_NEXT:
            advance_next_track();
            break;
        case CMD_PREV:
            g_user_paused = false;
            g_radio.prev_track();
            break;
        case CMD_TOGGLE_SHUFFLE: {
            bool s = !g_shuffle.load();
            g_shuffle = s;
            g_radio.set_shuffle(s);
            break;
        }
        case CMD_VOL_UP: {
            const int step = (g_bridge->cmd_arg_i32 > 0) ? g_bridge->cmd_arg_i32 : 5;
            g_radio.change_volume(step);
            break;
        }
        case CMD_VOL_DOWN: {
            const int step = (g_bridge->cmd_arg_i32 > 0) ? g_bridge->cmd_arg_i32 : 5;
            g_radio.change_volume(-step);
            break;
        }
        case CMD_NEXT_SOURCE:
            g_user_paused = false;
            g_radio.next_station();
            break;
        case CMD_SELECT_SOURCE: {
            const int arg = g_bridge->cmd_arg_i32;
            // Bridge args: 0=Local, 1=Spotify, 2=Apple Music, 3=Live Link, 4=SoundCloud
            const int src_code = (arg == 1) ? 1
                               : (arg == 2) ? 2
                               : (arg == 4) ? 3
                               : (arg == 3) ? 4 : 0;
            select_source_station_by_kind(src_code);
            break;
        }
        case CMD_ADD_PLAY_URL: {
            char url[512]{};
            std::memcpy(url, g_bridge->cmd_url, 511);
            add_live_youtube_url(url);
            break;
        }
        case CMD_SEEK_BY:
            g_last_bridge_seek_ms = GetTickCount64();
            g_radio.seek_by(g_bridge->cmd_arg_i32);
            break;
        case CMD_SEEK_TO:
            g_last_bridge_seek_ms = GetTickCount64();
            g_user_paused = false;
            g_radio.seek_to(g_bridge->cmd_arg_i32);
            break;
        case CMD_SET_GALLERY_WP: {
            char ga[512]{};
            std::memcpy(ga, g_bridge->cmd_url, 511);
            fm::custom_logo_set_gallery_wallpaper(ga);
            break;
        }
        case CMD_WP_PAGE_STEP: {
            const int delta = g_bridge->cmd_arg_i32;
            if (delta != 0) {
                fm::custom_logo_wp_page_step(delta);
                fm::rbf_phone_play_click_sound();
            }
            break;
        }
        case CMD_WP_SCREEN_CLOSE:
            fm::rbf_phone_clear_wp_screen();
            break;
        case CMD_FETCH_ARTIST: {
            char art[512]{};
            std::memcpy(art, g_bridge->cmd_url, 511);
            fetch_artist_catalog(art);
            break;
        }
        case CMD_FETCH_ALBUM_TRACKS: {
            char buf[512]{};
            std::memcpy(buf, g_bridge->cmd_url, 511);
            std::string s(buf);
            const size_t sep = s.find('\t');
            uint64_t cid = 0;
            std::string al_name;
            if (sep != std::string::npos) {
                cid = std::strtoull(s.substr(0, sep).c_str(), nullptr, 10);
                al_name = s.substr(sep + 1);
            } else {
                cid = std::strtoull(s.c_str(), nullptr, 10);
            }
            fetch_album_tracks(cid, al_name);
            break;
        }
        case CMD_ARTIST_PLAY: {
            char song[512]{};
            std::memcpy(song, g_bridge->cmd_url, 511);
            artist_play_or_queue_song(song, false);
            break;
        }
        case CMD_ARTIST_QUEUE: {
            char song[512]{};
            std::memcpy(song, g_bridge->cmd_url, 511);
            artist_play_or_queue_song(song, true);
            break;
        }
        case CMD_LOAD_PLAYLISTS:
            load_playlists_disk();
            break;
        case CMD_IMPORT_PLAYLIST: {
            char purl[512]{};
            std::memcpy(purl, g_bridge->cmd_url, 511);
            import_playlist_from_url(purl);
            break;
        }
        case CMD_OPEN_PLAYLIST: {
            const int idx = g_bridge->cmd_arg_i32;
            if (idx >= 0) open_saved_playlist((size_t)idx);
            break;
        }
        case CMD_PLAY_PLAYLIST_TRACK: {
            char song[512]{};
            std::memcpy(song, g_bridge->cmd_url, 511);
            artist_play_or_queue_song(song, false);
            break;
        }
        case CMD_QUEUE_CLEAR: {
            g_queue_gen.fetch_add(1);
            g_radio.clear_queue_tracks();
            {
                std::lock_guard<std::mutex> lk(g_live_meta_mu);
                g_live_queue.clear();
            }
            publish_queue_to_shm();
            logf("imedia: queue cleared");
            break;
        }
        case CMD_QUEUE_REMOVE: {
            const int idx = g_bridge->cmd_arg_i32;
            if (idx >= 0) {
                {
                    std::lock_guard<std::mutex> lk(g_live_meta_mu);
                    if ((size_t)idx < g_live_queue.size()) {
                        g_live_queue.erase(g_live_queue.begin() + idx);
                    }
                }
                sync_live_queue_to_engine();
                publish_queue_to_shm();
                logf("imedia: queue removed #%d", idx);
            }
            break;
        }
        case CMD_QUEUE_MOVE: {
            const int32_t packed = g_bridge->cmd_arg_i32;
            const size_t idx = (size_t)(packed & 0xFF);
            const int delta = ((packed & 0x100) != 0) ? -1 : 1;
            {
                std::lock_guard<std::mutex> lk(g_live_meta_mu);
                if (idx < g_live_queue.size()) {
                    if (delta < 0 && idx > 0) std::swap(g_live_queue[idx], g_live_queue[idx - 1]);
                    else if (delta > 0 && idx + 1 < g_live_queue.size()) std::swap(g_live_queue[idx], g_live_queue[idx + 1]);
                }
            }
            sync_live_queue_to_engine();
            publish_queue_to_shm();
            break;
        }
        case CMD_FETCH_LYRICS: {
            std::string req_a, req_t;
            char buf[512]{};
            std::memcpy(buf, g_bridge->cmd_url, 511);
            std::string s(buf);
            const size_t sep = s.find('\t');
            if (sep != std::string::npos) {
                req_a = s.substr(0, sep);
                req_t = s.substr(sep + 1);
            } else {
                req_a = g_bridge->radio_artist;
                req_t = g_bridge->radio_title;
            }
            fetch_lyrics_for(req_a, req_t, g_bridge->radio_dur_ms);
            break;
        }
        case CMD_PLAY_PLAYLIST_ALL: {
            const int idx = g_bridge->cmd_arg_i32;
            char mode[64]{};
            std::memcpy(mode, g_bridge->cmd_url, 63);
            const bool enq = (std::strcmp(mode, "queue") == 0);
            const bool shuf = (std::strcmp(mode, "shuffle") == 0);
            if (idx >= 0) play_all_playlist((size_t)idx, enq, shuf);
            break;
        }
        case CMD_DELETE_WALLPAPER: {
            char key[128]{};
            std::memcpy(key, g_bridge->cmd_url, 127);
            if (key[0] != '\0') {
                fm::custom_logo_delete_wallpaper(key);
                fm::rbf_phone_play_click_sound();
            }
            break;
        }
        case CMD_PL_ART_WINDOW: {
            const int off = g_bridge->cmd_arg_i32;
            char pl_s[32]{};
            std::memcpy(pl_s, g_bridge->cmd_url, 31);
            const int pl_idx = std::atoi(pl_s);
            if (pl_idx >= 0 && off >= 0) fetch_playlist_art_window((size_t)pl_idx, (uint32_t)off);
            break;
        }
        default:
            break;
    }
}

struct PlayHistoryItem {
    std::string artist;
    std::string title;
    uint32_t dur_ms = 0;
};
std::mutex g_history_mu;
std::deque<PlayHistoryItem> g_play_history;

void record_play_history(const std::string& artist, const std::string& title, uint32_t dur_ms) {
    if (title.empty() || is_placeholder_meta(artist, title)) return;
    std::lock_guard<std::mutex> lk(g_history_mu);
    if (!g_play_history.empty() &&
        g_play_history.front().title == title &&
        g_play_history.front().artist == artist) {
        if (dur_ms >= 5000u && g_play_history.front().dur_ms < 5000u) {
            g_play_history.front().dur_ms = dur_ms;
        }
        return;
    }
    for (auto it = g_play_history.begin(); it != g_play_history.end(); ++it) {
        if (it->title == title && it->artist == artist) {
            if (dur_ms == 0) dur_ms = it->dur_ms;
            g_play_history.erase(it);
            break;
        }
    }
    g_play_history.push_front({artist, title, dur_ms});
    while (g_play_history.size() > 36) g_play_history.pop_back();
}

// Native Apple Music SCRN_App_Imedia interactive state
uint8_t g_am_view_page = 0;        // 0=NowPlaying, 1=Lyrics, 2=Sources, 3=LibraryHub, 4=TrackBrowser
uint8_t g_am_prev_player_view = 0; // 0 or 1
bool g_am_list_from_hub = false;   // true if View 4 was opened from View 3 (•••), false if opened directly from Queue (≡) or Title
bool g_am_sub_from_queue = false;  // true if Playlists/History was entered from Up Next Queue (≡)
int g_am_browser_mode = 0;         // 0=Queue, 1=Playlists, 2=PlaylistTracks, 3=ArtistSongs, 4=History, 5=ArtistAlbums, 6=AlbumTracks
size_t g_am_open_pl_idx = 0;
int g_am_browser_page = 0;
uint32_t g_am_focus_pulse = 0;
int g_am_muted_restore_vol = 80;
int g_am_lyr_manual_idx = -1;
ULONGLONG g_am_lyr_manual_until_ms = 0;
int g_am_lyr_last_live_idx = 0;
bool g_am_lyr_in_mid_intermission = false;
std::atomic<uint32_t> g_lyr_seek_seq{1};
double g_seek_latch_base_ms = -1.0;
LONGLONG g_seek_latch_qpc = 0;
ULONGLONG g_seek_latch_until_ms = 0;
uint32_t g_last_published_pos_ms = 0;

std::string resolve_effective_artist_name(const std::string& raw_artist, const std::string& raw_title) {
    std::string a = clean_artist_query(raw_artist);
    if (!a.empty() && !is_placeholder_meta(raw_artist, raw_title)) return a;
    const size_t d = raw_title.find(" - ");
    if (d != std::string::npos && d > 0) {
        std::string cand = clean_artist_query(raw_title.substr(0, d));
        if (!cand.empty() && !is_placeholder_meta(cand, raw_title.substr(d + 3))) return cand;
    }
    return {};
}

std::string read_clipboard_string() {
    std::string out;
    if (!OpenClipboard(nullptr)) return out;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* w = static_cast<const wchar_t*>(GlobalLock(h))) {
            out = trim_copy(narrow(w));
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return out;
}

static void arm_optimistic_seek_latch(uint32_t target_ms, ULONGLONG hold_ms = 1050ULL) {
    LARGE_INTEGER q{};
    QueryPerformanceCounter(&q);
    g_seek_latch_base_ms = static_cast<double>(target_ms);
    g_seek_latch_qpc = q.QuadPart;
    g_seek_latch_until_ms = GetTickCount64() + hold_ms;
    g_last_published_pos_ms = target_ms;
    g_lyr_seek_seq.fetch_add(1, std::memory_order_acq_rel);
}

void seek_active_media_by_ms(int32_t delta_ms) {
    if (!can_control_playback()) return;
    const int cur_st = g_radio.station_index();
    const bool is_ext = (cur_st == g_spotify_station_idx || cur_st == g_apple_station_idx || cur_st == g_soundcloud_station_idx);
    if (is_ext) {
        const auto sp = fm::spotify_state();
        if (!sp.found || !sp.can_seek) return;
    }
    g_user_paused = false;
    g_last_bridge_seek_ms = GetTickCount64();
    const int64_t next_pos = std::max<int64_t>(0, static_cast<int64_t>(g_last_published_pos_ms) + static_cast<int64_t>(delta_ms));
    arm_optimistic_seek_latch(static_cast<uint32_t>(next_pos), 900ULL);
    if (g_game_sound) fm::game_feed_flush();
    g_radio.seek_by(delta_ms);
}

void seek_active_media_to_ms(uint32_t target_ms) {
    if (!can_control_playback()) return;
    const int cur_st = g_radio.station_index();
    const bool is_ext = (cur_st == g_spotify_station_idx || cur_st == g_apple_station_idx || cur_st == g_soundcloud_station_idx);
    if (is_ext) {
        const auto sp = fm::spotify_state();
        if (!sp.found || !sp.can_seek) return;
    }
    const bool was_local_paused = (!is_ext && g_user_paused);
    g_user_paused = false;
    g_last_bridge_seek_ms = GetTickCount64();
    arm_optimistic_seek_latch(target_ms, 1150ULL);
    if (g_game_sound) fm::game_feed_flush();
    g_radio.seek_to(static_cast<int32_t>(target_ms));
    if (was_local_paused) g_radio.set_playing(true);
}

void populate_apple_music_card(fm::PhoneCardState& card, bool audible, int cur_st_idx) {
    uint8_t top_rgb[3]{164, 34, 84}, mid_rgb[3]{140, 40, 58}, bot_rgb[3]{74, 22, 28};
    bool has_art = false;
    fm::custom_logo_get_ambient_multitone(top_rgb, mid_rgb, bot_rgb, has_art);
    card.has_track_art = has_art && !is_placeholder_meta(card.artist, card.title);
    card.amb_r = top_rgb[0];
    card.amb_g = top_rgb[1];
    card.amb_b = top_rgb[2];
    card.am_view_page = g_am_view_page;

    const int brand = g_stream_brand_kind.load();
    uint8_t act_src = 0;
    const char* clean_src = "Local Music";
    if (cur_st_idx == g_apple_station_idx || (cur_st_idx == g_live_station_idx && brand == 2)) {
        act_src = 2; clean_src = "Apple Music";
    } else if (cur_st_idx == g_spotify_station_idx || (cur_st_idx == g_live_station_idx && brand == 1)) {
        act_src = 1; clean_src = "Spotify";
    } else if (cur_st_idx == g_soundcloud_station_idx || (cur_st_idx == g_live_station_idx && brand == 3)) {
        act_src = 3; clean_src = "SoundCloud";
    } else if (cur_st_idx == g_live_station_idx ||
               std::find(g_yt_station_idx.begin(), g_yt_station_idx.end(), cur_st_idx) != g_yt_station_idx.end()) {
        act_src = 4; clean_src = "YouTube";
    }
    card.am_active_src_idx = act_src;

    const uint32_t ps = card.pos_ms / 1000u;
    const uint32_t ds = card.dur_ms / 1000u;
    const uint32_t rem_s = (ds > ps) ? (ds - ps) : 0u;
    std::snprintf(card.am_elapsed, sizeof(card.am_elapsed), "%u:%02u", ps / 60u, ps % 60u);
    std::snprintf(card.am_remain, sizeof(card.am_remain), "-%u:%02u", rem_s / 60u, rem_s % 60u);

    if (!audible) {
        copy_str(card.am_badge, sizeof(card.am_badge), "Put on Earbuds or Tune Car Radio");
    } else {
        copy_str(card.am_badge, sizeof(card.am_badge), clean_src);
    }
    copy_str(card.am_dock_source, sizeof(card.am_dock_source), clean_src);

    // Build 6 large Apple Music lyric lines + gray out lyrics button when unavailable + generic static sheet for unsynced lyrics
    const bool track_has_meta = (card.title[0] != '\0') && !is_placeholder_meta(card.artist, card.title);
    card.has_lyrics = false;
    card.lyrics_is_synced = false;
    for (int i = 0; i < 6; ++i) copy_str(card.am_lyrics[i], sizeof(card.am_lyrics[i]), " ");
    if (!track_has_meta) {
        if (g_am_view_page == 1) {
            g_am_view_page = 0;
            g_am_prev_player_view = 0;
            g_am_lyr_manual_idx = -1;
            ++g_am_focus_pulse;
            card.am_view_page = 0;
        }
    } else if (g_artist_shm) {
        std::lock_guard<std::mutex> alk(g_artist_mu);
        const uint32_t lcnt = std::min<uint32_t>(g_artist_shm->lyrics_count, 220u);
        const uint32_t wcnt = std::min<uint32_t>(g_artist_shm->lyrics_word_count, 2400u);
        if (g_artist_shm->lyrics_loading != 0) {
            // Keep button grayed out on View 0 until lyrics are confirmed available; if already on View 1 during a track skip, hold briefly while loading
            card.has_lyrics = false;
            card.lyrics_is_synced = false;
            fm::LyricAnimState las{};
            las.track_hash = 1u;
            las.center_idx = 0;
            las.in_lyrics_view = (g_am_view_page == 1);
            las.synced = false;
            las.generic_unsynced = true;
            for (int si = 0; si < 6; ++si) copy_str(las.slot_texts[si], sizeof(las.slot_texts[si]), " ");
            copy_str(las.slot_texts[1], sizeof(las.slot_texts[1]), "Loading lyrics...");
            copy_str(las.plain_text, sizeof(las.plain_text), "Loading lyrics...");
            las.glyph_count = 1;
            las.glyph_off[0] = 0;
            las.glyph_len[0] = static_cast<uint8_t>(std::strlen(las.plain_text));
            fm::rbf_phone_set_lyric_anim(las);
            copy_str(card.am_lyrics[1], sizeof(card.am_lyrics[1]),
                     fm::rbf_phone_lyric_html_ready() ? "Loading lyrics..." : "~COLOR_PURE_WHITE~Loading lyrics...");
        } else if (lcnt == 0) {
            // No lyrics available for this song: gray out the lyrics dock button and exit Lyrics View 1 back to Now Playing!
            card.has_lyrics = false;
            card.lyrics_is_synced = false;
            if (g_am_view_page == 1) {
                g_am_view_page = 0;
                g_am_prev_player_view = 0;
                g_am_lyr_manual_idx = -1;
                ++g_am_focus_pulse;
                card.am_view_page = 0;
            }
            fm::LyricAnimState las{};
            las.track_hash = 2u;
            las.in_lyrics_view = false;
            fm::rbf_phone_set_lyric_anim(las);
        } else {
            const bool synced = (g_artist_shm->lyrics_synced != 0);
            const bool is_word_synced = (g_artist_shm->lyrics_synced >= 2u);
            card.has_lyrics = true;
            card.lyrics_is_synced = synced;
            // Audible-to-display alignment (+55 ms covers ~1.5 Scaleform frames at 36 fps + glyph onset perception;
            // game_audio_audible_lag_ms already accounts for the real ~65 ms downstream mixer/WASAPI buffer)
            const uint32_t lyr_pos_ms = card.pos_ms + 55u;
            // Unified per-line last-word stretched-tail cap & true glyph completion calculator:
            // Ensures the last word before a long instrumental pause ALWAYS finishes filling to 100% pure white
            // BEFORE animated "•  •  •" intermission dots appear, and prevents lazy stretched RichSync te_ms tails
            // from leaving the last word stuck half-lit!
            auto compute_line_last_word_cap = [&](int lidx, uint32_t& out_raw_end_ms, uint32_t& out_capped_end_ms,
                                                  uint32_t& out_vocal_done_ms, bool& out_found_w) {
                out_found_w = false;
                const uint32_t line_t = g_artist_shm->lyrics_lines[lidx].time_ms;
                const uint32_t next_t = (lidx + 1 < static_cast<int>(lcnt))
                    ? g_artist_shm->lyrics_lines[lidx + 1].time_ms
                    : (line_t + 3000u);
                out_raw_end_ms = next_t;
                out_capped_end_ms = next_t;
                out_vocal_done_ms = line_t;
                if (wcnt == 0) return;

                const char* ltxt = g_artist_shm->lyrics_lines[lidx].text;
                const size_t ltxt_len = std::strlen(ltxt);
                uint32_t last_wb = line_t;
                uint32_t last_we = next_t;
                size_t last_non_sp = 0;
                size_t prev_ce = 0;
                for (uint32_t wi = 0; wi < wcnt; ++wi) {
                    const auto& w = g_artist_shm->lyrics_words[wi];
                    if (w.line_idx < static_cast<uint16_t>(lidx)) continue;
                    if (w.line_idx > static_cast<uint16_t>(lidx)) break;
                    out_found_w = true;
                    last_wb = w.begin_ms;
                    last_we = w.end_ms;
                    const size_t ce = std::min<size_t>(w.char_end, ltxt_len);
                    size_t nsp = 0;
                    for (size_t bi = prev_ce; bi < ce; ++bi) {
                        if (ltxt[bi] != ' ') ++nsp;
                    }
                    last_non_sp = std::max<size_t>(1u, nsp);
                    prev_ce = ce;
                }
                if (!out_found_w) return;

                out_raw_end_ms = last_we;
                uint32_t eff_we = std::max<uint32_t>(last_wb + 95u, last_we);
                // Expand ultra-compressed crowd-sourced final word tokens consistently with glyph timing
                const uint32_t min_word_span = std::clamp<uint32_t>(65u + static_cast<uint32_t>(last_non_sp) * 26u, 105u, 255u);
                if (eff_we < last_wb + min_word_span) {
                    uint32_t cap_we = last_wb + min_word_span;
                    if (lidx + 1 < static_cast<int>(lcnt) && next_t > last_wb + 95u) {
                        cap_we = std::min<uint32_t>(cap_we, next_t);
                    }
                    eff_we = std::max<uint32_t>(eff_we, cap_we);
                }
                // Cap ONLY genuinely over-stretched RichSync te_ms tails that drag across a multi-second instrumental pause
                // (never truncate a legitimate 1.5-2.6s held vocal note whose te_ms already ends well before next_t!)
                if (lidx + 1 < static_cast<int>(lcnt) && next_t > last_wb + 4500u) {
                    const uint32_t w_span = (eff_we > last_wb) ? (eff_we - last_wb) : 0u;
                    const bool stretched_tail = (w_span > 2600u) || (w_span > 1650u && next_t <= eff_we + 2000u);
                    if (stretched_tail) {
                        const uint32_t max_voc = last_wb + std::clamp<uint32_t>(420u + static_cast<uint32_t>(last_non_sp) * 95u, 600u, 1950u);
                        if (eff_we > max_voc) eff_we = max_voc;
                    }
                }
                out_capped_end_ms = eff_we;
                // Account for the final glyph's 115 ms minimum fill duration in rbf_phone.cpp so intermission NEVER fires mid-fill!
                const double dur_l = static_cast<double>(std::max<uint32_t>(80u, eff_we - last_wb));
                const double step_l = dur_l / static_cast<double>(std::max<size_t>(1u, last_non_sp));
                const double last_gb = static_cast<double>(last_wb) + static_cast<double>(last_non_sp - 1u) * step_l;
                const double last_ge = std::max(last_gb + 115.0, std::min(static_cast<double>(eff_we) + 40.0, last_gb + std::max(120.0, step_l * 1.45)));
                out_vocal_done_ms = std::max<uint32_t>(eff_we, static_cast<uint32_t>(last_ge + 0.5));
            };

            int live_idx = 0;
            bool pre_intro = false;
            bool intermission = false;
            uint32_t inter_start_ms = 0;
            uint32_t inter_end_ms = 0;
            if (synced) {
                if (lyr_pos_ms < g_artist_shm->lyrics_lines[0].time_ms) {
                    if (g_artist_shm->lyrics_lines[0].time_ms > lyr_pos_ms + 200u) {
                        live_idx = 0;
                        pre_intro = true;
                        if (g_artist_shm->lyrics_lines[0].time_ms >= 3000u) {
                            intermission = true;
                            inter_start_ms = 0u;
                            inter_end_ms = g_artist_shm->lyrics_lines[0].time_ms - 200u;
                        }
                    } else {
                        live_idx = 0;
                    }
                } else {
                    for (uint32_t i = 0; i < lcnt; ++i) {
                        if (g_artist_shm->lyrics_lines[i].time_ms <= lyr_pos_ms) live_idx = static_cast<int>(i);
                        else break;
                    }
                    // Apple Music post-phrase next-line anticipation + long-pause breathing "•  •  •" intermission dots:
                    if (live_idx + 1 < static_cast<int>(lcnt)) {
                        const uint32_t next_start_ms = g_artist_shm->lyrics_lines[live_idx + 1].time_ms;
                        const bool is_explicit_dot = (std::strcmp(g_artist_shm->lyrics_lines[live_idx].text, "...") == 0);
                        if (is_explicit_dot) {
                            if (lyr_pos_ms + 180u >= next_start_ms) {
                                ++live_idx;
                            } else {
                                intermission = true;
                                inter_start_ms = g_artist_shm->lyrics_lines[live_idx].time_ms;
                                inter_end_ms = (next_start_ms > inter_start_ms + 180u) ? (next_start_ms - 180u) : next_start_ms;
                            }
                        } else {
                            uint32_t cur_raw_end = next_start_ms;
                            uint32_t cur_cap_end = next_start_ms;
                            uint32_t cur_vocal_done = g_artist_shm->lyrics_lines[live_idx].time_ms;
                            bool found_cur_w = false;
                            compute_line_last_word_cap(live_idx, cur_raw_end, cur_cap_end, cur_vocal_done, found_cur_w);
                            if (found_cur_w) {
                                const bool wrapped_continuation = (next_start_ms <= cur_raw_end + 75u);
                                // Keep lookahead crisp (50/45 ms) so line glides match the audible beat cleanly
                                const uint32_t lookahead_ms = is_word_synced ? 50u : 45u;
                                if ((wrapped_continuation && lyr_pos_ms >= cur_raw_end) ||
                                    (lyr_pos_ms >= std::min<uint32_t>(next_start_ms, cur_vocal_done) &&
                                     next_start_ms <= lyr_pos_ms + lookahead_ms)) {
                                    ++live_idx;
                                } else if (next_start_ms > cur_vocal_done + 2800u &&
                                           lyr_pos_ms >= cur_vocal_done + 360u) {
                                    // Transition cleanly into animated "•  •  •" dots ONLY after the last word has hit
                                    // 100% pure white (+360 ms settle), and exit DIRECTLY into line[live_idx + 1] at
                                    // next_start_ms - 180 ms so the old pre-pause lyric NEVER flashes back into slot 1!
                                    if (lyr_pos_ms + 180u < next_start_ms) {
                                        intermission = true;
                                        inter_start_ms = cur_vocal_done + 360u;
                                        inter_end_ms = next_start_ms - 180u;
                                    } else {
                                        ++live_idx;
                                    }
                                }
                            } else if (next_start_ms > g_artist_shm->lyrics_lines[live_idx].time_ms + 4500u &&
                                       lyr_pos_ms >= g_artist_shm->lyrics_lines[live_idx].time_ms + 2200u) {
                                if (lyr_pos_ms + 180u < next_start_ms) {
                                    intermission = true;
                                    inter_start_ms = g_artist_shm->lyrics_lines[live_idx].time_ms + 2200u;
                                    inter_end_ms = next_start_ms - 180u;
                                } else {
                                    ++live_idx;
                                }
                            }
                        }
                    }
                    // Also animate explicit LRC "..." intermission lines (including if lookahead just stepped onto one)
                    if (!intermission && std::strcmp(g_artist_shm->lyrics_lines[live_idx].text, "...") == 0) {
                        intermission = true;
                        inter_start_ms = g_artist_shm->lyrics_lines[live_idx].time_ms;
                        const uint32_t nxt = (live_idx + 1 < static_cast<int>(lcnt))
                            ? g_artist_shm->lyrics_lines[live_idx + 1].time_ms
                            : (inter_start_ms + 4000u);
                        inter_end_ms = (nxt > inter_start_ms + 180u) ? (nxt - 180u) : nxt;
                    }
                }
            }
            // Basic unsynced lyrics NEVER fake-auto-scroll by duration; they remain a clean static generic lyrics sheet!
            g_am_lyr_last_live_idx = live_idx;
            g_am_lyr_in_mid_intermission = (synced && intermission && !pre_intro);

            const ULONGLONG now_ms = GetTickCount64();
            if (synced && g_am_lyr_manual_idx >= 0 && now_ms >= g_am_lyr_manual_until_ms) {
                g_am_lyr_manual_idx = -1;
            }
            const bool active_intermission = synced && intermission && (g_am_lyr_manual_idx < 0);
            const int max_generic_top = std::max<int>(0, int(lcnt) - 1);
            const int center_idx = !synced
                ? std::clamp<int>(g_am_lyr_manual_idx >= 0 ? g_am_lyr_manual_idx : 0, 0, max_generic_top)
                : ((g_am_lyr_manual_idx >= 0)
                    ? std::clamp<int>(g_am_lyr_manual_idx, 0, int(lcnt) - 1)
                    : live_idx);

            auto line_at = [&](int idx) -> std::string {
                if (idx < 0 || idx >= int(lcnt)) return " ";
                std::string s = sanitize_lyric_text(g_artist_shm->lyrics_lines[idx].text);
                return s.empty() ? " " : s;
            };

            std::string slot_lines[6];
            if (!synced) {
                // Generic static lyrics: start Line 1 right at the top row (slot 0..5 = center_idx + 0..5)
                for (int k = 0; k < 6; ++k) {
                    slot_lines[k] = line_at(center_idx + k);
                    copy_str(card.am_lyrics[k], sizeof(card.am_lyrics[k]), slot_lines[k]);
                }
            } else if (active_intermission) {
                const bool explicit_dot_line = (!pre_intro && std::strcmp(g_artist_shm->lyrics_lines[center_idx].text, "...") == 0);
                if (pre_intro) {
                    slot_lines[0] = " ";
                    slot_lines[1] = "\xE2\x80\xA2  \xE2\x80\xA2  \xE2\x80\xA2";
                    for (int k = 2; k < 6; ++k) slot_lines[k] = line_at(k - 2);
                } else if (explicit_dot_line) {
                    slot_lines[0] = line_at(center_idx - 1);
                    slot_lines[1] = "\xE2\x80\xA2  \xE2\x80\xA2  \xE2\x80\xA2";
                    for (int k = 2; k < 6; ++k) slot_lines[k] = line_at(center_idx + (k - 1));
                } else {
                    // Mid-song instrumental break after center_idx: finished lyric rests above in slot 0,
                    // animated dots breathe in slot 1, and upcoming lyrics wait cleanly below in slots 2..5!
                    slot_lines[0] = line_at(center_idx);
                    slot_lines[1] = "\xE2\x80\xA2  \xE2\x80\xA2  \xE2\x80\xA2";
                    for (int k = 2; k < 6; ++k) slot_lines[k] = line_at(center_idx + (k - 1));
                }
                copy_str(card.am_lyrics[0], sizeof(card.am_lyrics[0]), slot_lines[0]);
                for (int k = 2; k < 6; ++k) {
                    copy_str(card.am_lyrics[k], sizeof(card.am_lyrics[k]), slot_lines[k]);
                }
            } else {
                slot_lines[0] = line_at(center_idx - 1);
                slot_lines[1] = line_at(center_idx);
                copy_str(card.am_lyrics[0], sizeof(card.am_lyrics[0]), slot_lines[0]);
                for (int k = 2; k < 6; ++k) {
                    slot_lines[k] = line_at(center_idx + (k - 1));
                    copy_str(card.am_lyrics[k], sizeof(card.am_lyrics[k]), slot_lines[k]);
                }
            }

            const std::string act_txt = slot_lines[1];

            // Publish 60-120 FPS Scaleform GFx lyric animation snapshot (smooth vertical line-scroll + continuous per-letter fill & swell)
            {
                fm::LyricAnimState las{};
                uint32_t th = 2166136261u;
                for (const char* p = card.artist; *p; ++p) { th ^= static_cast<uint8_t>(*p); th *= 16777619u; }
                th ^= 0x7Cu; th *= 16777619u;
                for (const char* p = card.title; *p; ++p)  { th ^= static_cast<uint8_t>(*p); th *= 16777619u; }
                las.track_hash = th ? th : 1u;
                las.seek_seq = g_lyr_seek_seq.load(std::memory_order_acquire);
                las.center_idx = center_idx;
                las.in_lyrics_view = (g_am_view_page == 1);
                las.playing = card.playing;
                las.synced = synced;
                las.generic_unsynced = !synced;
                las.manual_scroll = synced && (g_am_lyr_manual_idx >= 0);
                las.intermission = active_intermission;
                las.inter_start_ms = inter_start_ms;
                las.inter_end_ms = inter_end_ms;
                las.anchor_pos_ms = static_cast<double>(lyr_pos_ms);
                LARGE_INTEGER qpc_now{};
                QueryPerformanceCounter(&qpc_now);
                las.anchor_qpc = qpc_now.QuadPart;
                las.dim_r = static_cast<uint8_t>(std::min<int>(215, 134 + int(card.amb_r) / 4));
                las.dim_g = static_cast<uint8_t>(std::min<int>(215, 132 + int(card.amb_g) / 4));
                las.dim_b = static_cast<uint8_t>(std::min<int>(218, 136 + int(card.amb_b) / 4));
                las.fade_r = static_cast<uint8_t>(std::min<int>(185, 92 + int(card.amb_r) / 5));
                las.fade_g = static_cast<uint8_t>(std::min<int>(185, 90 + int(card.amb_g) / 5));
                las.fade_b = static_cast<uint8_t>(std::min<int>(190, 94 + int(card.amb_b) / 5));
                for (int k = 0; k < 6; ++k) {
                    copy_str(las.slot_texts[k], sizeof(las.slot_texts[k]), slot_lines[k]);
                }
                copy_str(las.plain_text, sizeof(las.plain_text), act_txt);

                const size_t plen = std::strlen(las.plain_text);
                // Split plain_text into UTF-8 glyphs
                uint16_t gc = 0;
                for (size_t bi = 0; bi < plen && gc < 116u;) {
                    const uint8_t c0 = static_cast<uint8_t>(las.plain_text[bi]);
                    uint8_t clen = 1;
                    if ((c0 & 0xE0u) == 0xC0u && bi + 1 < plen) clen = 2;
                    else if ((c0 & 0xF0u) == 0xE0u && bi + 2 < plen) clen = 3;
                    else if ((c0 & 0xF8u) == 0xF0u && bi + 3 < plen) clen = 4;
                    las.glyph_off[gc] = static_cast<uint16_t>(bi);
                    las.glyph_len[gc] = clen;
                    las.glyph_beg_ms[gc] = g_artist_shm->lyrics_lines[center_idx].time_ms;
                    las.glyph_end_ms[gc] = las.glyph_beg_ms[gc] + 180u;
                    ++gc;
                    bi += clen;
                }
                las.glyph_count = gc;

                if (gc > 0 && synced && !active_intermission) {
                    if (pre_intro) {
                        const uint32_t fut = g_artist_shm->lyrics_lines[0].time_ms + 5000u;
                        for (uint16_t gi = 0; gi < gc; ++gi) {
                            las.glyph_beg_ms[gi] = fut;
                            las.glyph_end_ms[gi] = fut + 200u;
                        }
                    } else if (!is_word_synced) {
                        // Line-synced LRC (no real word/syllable timestamps available in public DBs):
                        // Match real Apple Music line-synced behavior — smoothly light the entire active line
                        // to pure white on its exact LRC timestamp instead of faking a sped-up guessed word sweep!
                        const uint32_t lt = g_artist_shm->lyrics_lines[center_idx].time_ms;
                        for (uint16_t gi = 0; gi < gc; ++gi) {
                            las.glyph_beg_ms[gi] = lt;
                            las.glyph_end_ms[gi] = lt + 160u;
                        }
                    } else if (wcnt > 0) {
                        uint32_t line_raw_end = 0, line_cap_end = 0, line_voc_done = 0;
                        bool line_has_w = false;
                        compute_line_last_word_cap(center_idx, line_raw_end, line_cap_end, line_voc_done, line_has_w);

                        bool saw_w = false;
                        size_t prev_b_end = 0;
                        uint16_t g_cursor = 0;
                        uint32_t last_glyph_wb = g_artist_shm->lyrics_lines[center_idx].time_ms;
                        uint32_t last_glyph_we = last_glyph_wb + 180u;
                        for (uint32_t wi = 0; wi < wcnt && g_cursor < gc; ++wi) {
                            const auto& w = g_artist_shm->lyrics_words[wi];
                            if (w.line_idx < uint16_t(center_idx)) continue;
                            if (w.line_idx > uint16_t(center_idx)) break;
                            saw_w = true;
                            const bool is_last_word_of_line =
                                (wi + 1 >= wcnt || g_artist_shm->lyrics_words[wi + 1].line_idx != uint16_t(center_idx));
                            const size_t c_end = std::min<size_t>(w.char_end, plen);
                            uint16_t g0 = g_cursor;
                            while (g_cursor < gc && las.glyph_off[g_cursor] < c_end) ++g_cursor;
                            uint16_t g1 = g_cursor;
                            if (g1 <= g0) {
                                prev_b_end = c_end;
                                continue;
                            }
                            // Count non-space visible letters in this word span so sustained holds distribute evenly letter-by-letter
                            uint16_t non_sp = 0;
                            for (uint16_t gi = g0; gi < g1; ++gi) {
                                if (!(las.glyph_len[gi] == 1 && las.plain_text[las.glyph_off[gi]] == ' ')) ++non_sp;
                            }
                            const uint32_t wb = w.begin_ms;
                            uint32_t we = std::max<uint32_t>(wb + 95u, w.end_ms);
                            // Apply the EXACT same stretched-tail cap used by intermission detection to the final word
                            // so the last word before a long pause ALWAYS finishes filling completely to pure white!
                            if (is_last_word_of_line && line_has_w && we > line_cap_end) {
                                we = std::max<uint32_t>(wb + 95u, line_cap_end);
                            }
                            // Smooth out ultra-compressed crowd-sourced word tokens when slack exists before the next word
                            const uint32_t min_word_span = std::clamp<uint32_t>(65u + static_cast<uint32_t>(non_sp) * 26u, 105u, 255u);
                            if (we < wb + min_word_span) {
                                uint32_t cap_we = wb + min_word_span;
                                if (!is_last_word_of_line) {
                                    const uint32_t nwb = g_artist_shm->lyrics_words[wi + 1].begin_ms;
                                    if (nwb > wb + 95u) cap_we = std::min<uint32_t>(cap_we, nwb + 18u);
                                    else cap_we = we;
                                } else if (center_idx + 1 < int(lcnt)) {
                                    const uint32_t nlb = g_artist_shm->lyrics_lines[center_idx + 1].time_ms;
                                    if (nlb > wb + 95u) cap_we = std::min<uint32_t>(cap_we, nlb);
                                }
                                we = std::max<uint32_t>(we, cap_we);
                            }
                            // If this word span ends with trailing space and spans a long breath (>950ms), finish the last letter cleanly before the breath
                            const bool ends_with_sp = (las.glyph_len[g1 - 1] == 1 && las.plain_text[las.glyph_off[g1 - 1]] == ' ');
                            uint32_t letters_we = we;
                            if (ends_with_sp && (we - wb) > 950u) {
                                const uint32_t breath = std::min<uint32_t>(220u, (we - wb) / 6u);
                                letters_we = we - breath;
                            }
                            const double dur_letters = static_cast<double>(std::max<uint32_t>(80u, letters_we - wb));
                            const double step = dur_letters / static_cast<double>(std::max<uint16_t>(1u, non_sp));
                            const double win  = std::max(120.0, step * 1.45);
                            uint16_t li_idx = 0;
                            for (uint16_t gi = g0; gi < g1; ++gi) {
                                const bool sp = (las.glyph_len[gi] == 1 && las.plain_text[las.glyph_off[gi]] == ' ');
                                if (!sp) {
                                    const double gb = static_cast<double>(wb) + static_cast<double>(li_idx) * step;
                                    const double ge = std::min(static_cast<double>(letters_we) + 40.0, gb + win);
                                    las.glyph_beg_ms[gi] = static_cast<uint32_t>(gb + 0.5);
                                    las.glyph_end_ms[gi] = static_cast<uint32_t>(std::max(gb + 95.0, ge) + 0.5);
                                    last_glyph_wb = las.glyph_beg_ms[gi];
                                    last_glyph_we = las.glyph_end_ms[gi];
                                    ++li_idx;
                                } else {
                                    las.glyph_beg_ms[gi] = letters_we;
                                    las.glyph_end_ms[gi] = std::max<uint32_t>(letters_we + 60u, we);
                                }
                            }
                            prev_b_end = c_end;
                            (void)prev_b_end;
                        }
                        if (saw_w && g_cursor < gc) {
                            // Attach any remaining trailing glyphs (punctuation, uncensor length delta, or 2400-word cap tail)
                            // to the final word's fill window so they never flash white early at line start!
                            for (uint16_t gi = g_cursor; gi < gc; ++gi) {
                                las.glyph_beg_ms[gi] = last_glyph_wb;
                                las.glyph_end_ms[gi] = last_glyph_we;
                            }
                        }
                        if (!saw_w) {
                            for (uint16_t gi = 0; gi < gc; ++gi) {
                                las.glyph_beg_ms[gi] = 0;
                                las.glyph_end_ms[gi] = 1;
                            }
                        }
                    }
                }
                fm::rbf_phone_set_lyric_anim(las);
            }

            if (!synced || g_am_lyr_manual_idx >= 0 || active_intermission) {
                std::string disp = fm::rbf_phone_lyric_html_ready() ? act_txt : ("~COLOR_PURE_WHITE~" + act_txt);
                copy_str(card.am_lyrics[1], sizeof(card.am_lyrics[1]), disp);
                if (active_intermission && g_am_view_page == 1 && card.playing) {
                    static ULONGLONG s_next_inter_diag_ms = 0;
                    if (now_ms >= s_next_inter_diag_ms) {
                        s_next_inter_diag_ms = now_ms + 3000ULL;
                        logf("imedia: lyr-sync '%s' pos=%ums intermission [%ums..%ums] after line[%d/%u]",
                             card.title, lyr_pos_ms, inter_start_ms, inter_end_ms, center_idx, lcnt);
                    }
                }
            } else {
                size_t lit_chars = 0;
                if (pre_intro) {
                    lit_chars = 0;
                } else if (!is_word_synced) {
                    lit_chars = (lyr_pos_ms >= g_artist_shm->lyrics_lines[center_idx].time_ms) ? act_txt.size() : 0;
                } else if (wcnt > 0) {
                    uint32_t fb_raw_end = 0, fb_cap_end = 0, fb_voc_done = 0;
                    bool fb_has_w = false;
                    compute_line_last_word_cap(center_idx, fb_raw_end, fb_cap_end, fb_voc_done, fb_has_w);
                    bool saw_word = false;
                    size_t prev_end = 0;
                    for (uint32_t wi = 0; wi < wcnt; ++wi) {
                        const auto& w = g_artist_shm->lyrics_words[wi];
                        if (w.line_idx < uint16_t(center_idx)) continue;
                        if (w.line_idx > uint16_t(center_idx)) break;
                        saw_word = true;
                        const bool is_last_w = (wi + 1 >= wcnt || g_artist_shm->lyrics_words[wi + 1].line_idx != uint16_t(center_idx));
                        uint32_t we = w.end_ms;
                        if (is_last_w && fb_has_w && we > fb_cap_end) {
                            we = std::max<uint32_t>(w.begin_ms + 95u, fb_cap_end);
                        }
                        const size_t c_end = std::min<size_t>(w.char_end, act_txt.size());
                        if (lyr_pos_ms >= we) {
                            lit_chars = is_last_w ? act_txt.size() : c_end;
                            prev_end = c_end;
                        } else if (lyr_pos_ms >= w.begin_ms) {
                            const double frac = double(lyr_pos_ms - w.begin_ms) /
                                                double(std::max<uint32_t>(1u, we - w.begin_ms));
                            const size_t span = (c_end > prev_end) ? (c_end - prev_end) : 0;
                            lit_chars = prev_end + static_cast<size_t>(frac * double(span) + 0.5);
                            break;
                        } else {
                            break;
                        }
                    }
                    if (!saw_word) lit_chars = act_txt.size();
                } else {
                    lit_chars = act_txt.size();
                }
                if (lit_chars > act_txt.size()) lit_chars = act_txt.size();
                while (lit_chars < act_txt.size() && (static_cast<unsigned char>(act_txt[lit_chars]) & 0xC0u) == 0x80u) {
                    ++lit_chars;
                }
                std::string rich_line;
                if (fm::rbf_phone_lyric_html_ready()) {
                    // Scaleform GFx htmlText renders continuous 60-120 FPS per-letter fill & enlargement directly on TXT_LyrLine1;
                    // keep data-bound string static per line so RAGE never overwrites htmlText mid-phrase!
                    rich_line = act_txt;
                } else if (lit_chars == 0) {
                    rich_line = act_txt;
                } else if (lit_chars >= act_txt.size()) {
                    rich_line = "~COLOR_PURE_WHITE~" + act_txt;
                } else {
                    // RAGE IsRichText resets back to the label's own COLOR_IMEDIA_LYRIC_DIM via ~s~ (custom color names inside ~...~ are ignored)
                    rich_line = "~COLOR_PURE_WHITE~" + act_txt.substr(0, lit_chars) +
                                "~s~" + act_txt.substr(lit_chars);
                }
                copy_str(card.am_lyrics[1], sizeof(card.am_lyrics[1]), rich_line);
                if (g_am_view_page == 1 && card.playing) {
                    static ULONGLONG s_next_lyr_diag_ms = 0;
                    if (now_ms >= s_next_lyr_diag_ms) {
                        s_next_lyr_diag_ms = now_ms + 3000ULL;
                        logf("imedia: lyr-sync '%s' pos=%ums line[%d/%u]=%ums lit=%zu/%zu '%s'",
                             card.title, lyr_pos_ms, center_idx, lcnt,
                             g_artist_shm->lyrics_lines[center_idx].time_ms,
                             lit_chars, act_txt.size(), act_txt.c_str());
                    }
                }
            }
        }
    }

    // Populate View 3 (3-Row More ••• Hub) or View 4 (Paginated Queue / Playlists / Artist Songs & Albums / History Browser)
    for (int r = 0; r < 6; ++r) {
        copy_str(card.am_list_rows[r], sizeof(card.am_list_rows[r]), " ");
        card.am_row_states[r] = 0;
    }
    card.am_pager_vis = 0;
    card.am_focus_pulse = g_am_focus_pulse;

    if (g_am_view_page == 3) {
        size_t pl_cnt = 0, hist_cnt = 0;
        if (!g_playlists_loaded.load()) load_playlists_disk();
        { std::lock_guard<std::mutex> lk(g_playlists_mu); pl_cnt = g_saved_playlists.size(); }
        { std::lock_guard<std::mutex> hlk(g_history_mu); hist_cnt = g_play_history.size(); }

        copy_str(card.am_sheet_hdr, sizeof(card.am_sheet_hdr), "Library & Options");
        char sub[128];
        std::snprintf(sub, sizeof(sub), "%s  \xE2\x80\xA2  Vol %u%%  \xE2\x80\xA2  B: Back",
                      clean_src, card.volume);
        copy_str(card.am_sheet_sub, sizeof(card.am_sheet_sub), sub);

        std::snprintf(card.am_list_rows[0], sizeof(card.am_list_rows[0]), "Playlists (%zu)", pl_cnt);
        std::snprintf(card.am_list_rows[1], sizeof(card.am_list_rows[1]), "Browse Listening History (%zu)", hist_cnt);
        copy_str(card.am_list_rows[2], sizeof(card.am_list_rows[2]), "Paste & Play Clipboard URL");
    } else if (g_am_view_page == 4) {
        struct BrowserEntry {
            std::string label;
            const uint8_t* thumb_ptr = nullptr;
            int thumb_side = 0;
            std::vector<uint8_t> owned_thumb;
        };
        std::vector<BrowserEntry> items;
        auto push_txt = [&](std::string s) {
            BrowserEntry e;
            e.label = std::move(s);
            items.push_back(std::move(e));
        };
        auto push_art = [&](std::string s, const uint8_t* ptr, int side) {
            BrowserEntry e;
            e.label = std::move(s);
            e.thumb_ptr = ptr;
            e.thumb_side = side;
            items.push_back(std::move(e));
        };

        std::string hdr = "Tracks";
        std::string extra_sub;
        if (g_am_browser_mode == 0) {
            hdr = "Up Next Queue";
            std::lock_guard<std::mutex> lk(g_live_meta_mu);
            if (!g_live_queue.empty()) {
                push_txt("[Clear Queue]");
                for (size_t i = 0; i < g_live_queue.size(); ++i) {
                    BrowserEntry e;
                    e.label = std::to_string(i + 1) + ". " + sanitize_lyric_text(g_live_queue[i].key);
                    if (g_live_queue[i].art_rgba.size() == ART_THUMB_BYTES) {
                        e.owned_thumb = g_live_queue[i].art_rgba;
                        e.thumb_side = 64;
                    } else if (g_artist_shm && i < 8) {
                        std::lock_guard<std::mutex> alk(g_artist_mu);
                        if (g_artist_shm && (g_artist_shm->queue_art_mask & (1u << i)) != 0) {
                            e.thumb_ptr = g_artist_shm->queue_arts[i];
                            e.thumb_side = 64;
                        }
                    }
                    items.push_back(std::move(e));
                }
            } else {
                push_txt("Queue is empty");
            }
        } else if (g_am_browser_mode == 1) {
            hdr = "Playlists";
            push_txt("+ Import Playlist URL from Clipboard");
            struct PlRowMeta { std::string title; size_t track_cnt; };
            std::vector<PlRowMeta> pl_rows;
            {
                std::lock_guard<std::mutex> lk(g_playlists_mu);
                pl_rows.reserve(g_saved_playlists.size());
                for (const auto& pl : g_saved_playlists) {
                    pl_rows.push_back({pl.title, pl.tracks.size()});
                }
            }
            {
                std::lock_guard<std::mutex> alk(g_artist_mu);
                for (size_t i = 0; i < pl_rows.size(); ++i) {
                    BrowserEntry e;
                    e.label = sanitize_lyric_text(pl_rows[i].title) + " (" + std::to_string(pl_rows[i].track_cnt) + ")";
                    if (g_artist_shm && i < 16 && (g_artist_shm->playlist_art_mask & (1u << i)) != 0) {
                        e.owned_thumb.assign(g_artist_shm->playlist_arts[i], g_artist_shm->playlist_arts[i] + ART_THUMB_BYTES);
                        e.thumb_side = 64;
                    }
                    items.push_back(std::move(e));
                }
                if (g_artist_shm && g_artist_shm->playlist_status[0]) extra_sub = g_artist_shm->playlist_status;
            }
        } else if (g_am_browser_mode == 2) {
            size_t pl_track_cnt = 0;
            std::string pl_title;
            std::vector<ArtistTrackItem> pl_tracks;
            bool pl_ok = false;
            {
                std::lock_guard<std::mutex> lk(g_playlists_mu);
                if (g_am_open_pl_idx < g_saved_playlists.size()) {
                    const auto& pl = g_saved_playlists[g_am_open_pl_idx];
                    pl_ok = true;
                    pl_title = pl.title;
                    pl_tracks = pl.tracks;
                }
            }
            if (pl_ok) {
                pl_track_cnt = pl_tracks.size();
                hdr = sanitize_lyric_text(pl_title);
                push_txt("Play All (" + std::to_string(pl_track_cnt) + " tracks)");
                push_txt("Queue All (" + std::to_string(pl_track_cnt) + " tracks)");
                const size_t vis_lo = static_cast<size_t>(std::max(0, g_am_browser_page)) * 6u;
                const size_t vis_hi = vis_lo + 6u;
                std::lock_guard<std::mutex> alk(g_artist_mu);
                const uint32_t art_off = g_artist_shm ? g_artist_shm->pl_art_offset : 0u;
                const uint64_t art_msk = g_artist_shm ? g_artist_shm->pl_track_art_mask : 0ULL;
                for (size_t i = 0; i < pl_tracks.size(); ++i) {
                    std::string tr = pl_tracks[i].title;
                    std::string ar = pl_tracks[i].artist;
                    BrowserEntry e;
                    e.label = std::to_string(i + 1) + ". " + sanitize_lyric_text(ar.empty() ? tr : (tr + " - " + ar));
                    const size_t row_pos = i + 2u;
                    if (row_pos >= vis_lo && row_pos < vis_hi &&
                        g_artist_shm && i >= art_off && (i - art_off) < 64 &&
                        (art_msk & (1ULL << (i - art_off))) != 0) {
                        e.owned_thumb.assign(g_artist_shm->pl_track_arts[i - art_off],
                                             g_artist_shm->pl_track_arts[i - art_off] + ART_THUMB_BYTES);
                        e.thumb_side = 64;
                    }
                    items.push_back(std::move(e));
                }
            } else {
                hdr = "Playlist";
                push_txt("Playlist not found");
            }
            if (pl_track_cnt > 0 && g_artist_shm) {
                const uint32_t page_trk_off = (g_am_browser_page > 0)
                    ? static_cast<uint32_t>(std::max(0, g_am_browser_page * 6 - 2))
                    : 0u;
                static size_t s_req_pl = SIZE_MAX;
                static uint32_t s_req_off = UINT32_MAX;
                if (s_req_pl != g_am_open_pl_idx || page_trk_off < s_req_off || page_trk_off >= s_req_off + 48u) {
                    s_req_pl = g_am_open_pl_idx;
                    s_req_off = (page_trk_off / 32u) * 32u;
                    fetch_playlist_art_window(g_am_open_pl_idx, s_req_off);
                }
            }
        } else if (g_am_browser_mode == 3) {
            hdr = "Artist";
            if (g_artist_shm) {
                std::lock_guard<std::mutex> alk(g_artist_mu);
                if (g_artist_shm->artist_name[0]) {
                    hdr = sanitize_lyric_text(g_artist_shm->artist_name);
                }
                if (g_artist_shm->loading != 0) {
                    push_txt("Loading artist catalog...");
                } else {
                    const uint32_t ac = std::min<uint32_t>(g_artist_shm->album_count, 16u);
                    const uint32_t sc = std::min<uint32_t>(g_artist_shm->song_count, 24u);
                    if (ac > 0) {
                        const uint8_t* first_alb_art = ((g_artist_shm->album_art_mask & 1u) != 0)
                            ? g_artist_shm->album_arts[0]
                            : nullptr;
                        push_art("Albums (" + std::to_string(ac) + ")  \xE2\x80\xA2  Browse Discography >",
                                 first_alb_art, first_alb_art ? 64 : 0);
                    }
                    for (uint32_t i = 0; i < sc; ++i) {
                        const auto& sg = g_artist_shm->songs[i];
                        const uint8_t* s_art = ((g_artist_shm->song_art_mask & (1u << i)) != 0)
                            ? g_artist_shm->song_arts[i]
                            : nullptr;
                        std::string lbl = sanitize_lyric_text(sg.title);
                        if (sg.album[0] != '\0') {
                            lbl += "  \xE2\x80\xA2  " + sanitize_lyric_text(sg.album);
                        }
                        push_art(std::move(lbl), s_art, s_art ? 64 : 0);
                    }
                    if (items.empty()) {
                        push_txt(g_artist_shm->status[0] ? sanitize_lyric_text(g_artist_shm->status) : "No songs found");
                    }
                }
            }
        } else if (g_am_browser_mode == 4) {
            hdr = "Listening History";
            std::lock_guard<std::mutex> lk(g_history_mu);
            std::lock_guard<std::mutex> alk(g_artist_mu);
            for (size_t i = 0; i < g_play_history.size(); ++i) {
                const auto& h = g_play_history[i];
                std::string lbl = h.artist.empty() ? h.title : (h.title + "  \xE2\x80\xA2  " + h.artist);
                const uint8_t* h_art = nullptr;
                if (g_artist_shm) {
                    for (uint32_t si = 0; si < g_artist_shm->song_count && si < 24; ++si) {
                        if ((g_artist_shm->song_art_mask & (1u << si)) != 0 &&
                            h.title == g_artist_shm->songs[si].title) {
                            h_art = g_artist_shm->song_arts[si];
                            break;
                        }
                    }
                }
                push_art(sanitize_lyric_text(lbl), h_art, h_art ? 64 : 0);
            }
            if (items.empty()) push_txt("No recent songs yet");
        } else if (g_am_browser_mode == 5) {
            hdr = "Albums";
            if (g_artist_shm) {
                std::lock_guard<std::mutex> alk(g_artist_mu);
                if (g_artist_shm->artist_name[0]) {
                    hdr = std::string("Albums  \xE2\x80\xA2  ") + sanitize_lyric_text(g_artist_shm->artist_name);
                }
                const uint32_t ac = std::min<uint32_t>(g_artist_shm->album_count, 16u);
                for (uint32_t i = 0; i < ac; ++i) {
                    const auto& al = g_artist_shm->albums[i];
                    const uint8_t* a_art = ((g_artist_shm->album_art_mask & (1u << i)) != 0)
                        ? g_artist_shm->album_arts[i]
                        : nullptr;
                    std::string lbl = sanitize_lyric_text(al.title);
                    if (al.year[0] != '\0') lbl += std::string(" (") + al.year + ")";
                    if (al.track_count > 0) lbl += "  \xE2\x80\xA2  " + std::to_string(al.track_count) + " songs";
                    push_art(std::move(lbl), a_art, a_art ? 64 : 0);
                }
                if (items.empty()) push_txt("No albums found");
            }
        } else if (g_am_browser_mode == 6) {
            hdr = "Album";
            if (g_artist_shm) {
                std::lock_guard<std::mutex> alk(g_artist_mu);
                if (g_artist_shm->album_title[0]) {
                    hdr = sanitize_lyric_text(g_artist_shm->album_title);
                }
                if (g_artist_shm->loading != 0) {
                    push_txt("Loading album tracks...");
                } else {
                    const uint8_t* alb_ptr = nullptr;
                    int alb_side = 0;
                    if (g_artist_shm->hero_art_ready != 0) {
                        alb_ptr = g_artist_shm->hero_art;
                        alb_side = 128;
                    } else {
                        for (uint32_t j = 0; j < g_artist_shm->album_count && j < 16; ++j) {
                            if (g_artist_shm->albums[j].collection_id == g_artist_shm->selected_album_id &&
                                (g_artist_shm->album_art_mask & (1u << j)) != 0) {
                                alb_ptr = g_artist_shm->album_arts[j];
                                alb_side = 64;
                                break;
                            }
                        }
                    }
                    const uint32_t tc = std::min<uint32_t>(g_artist_shm->album_track_count, 32u);
                    if (tc > 1) {
                        push_art("Play Full Album (" + std::to_string(tc) + " songs)", alb_ptr, alb_side);
                    }
                    for (uint32_t i = 0; i < tc; ++i) {
                        const auto& tr = g_artist_shm->album_tracks[i];
                        const uint32_t tno = tr.track_num ? tr.track_num : (i + 1u);
                        push_art(std::to_string(tno) + ". " + sanitize_lyric_text(tr.title), alb_ptr, alb_side);
                    }
                    if (items.empty()) {
                        push_txt(g_artist_shm->status[0] ? sanitize_lyric_text(g_artist_shm->status) : "No tracks found");
                    }
                }
            }
        }

        const int total_pages = std::max<int>(1, (static_cast<int>(items.size()) + 5) / 6);
        if (g_am_browser_page < 0) g_am_browser_page = total_pages - 1;
        if (g_am_browser_page >= total_pages) g_am_browser_page = 0;
        card.am_pager_vis = (total_pages > 1) ? 1u : 0u;
        const size_t base = static_cast<size_t>(g_am_browser_page) * 6u;
        for (int r = 0; r < 6; ++r) {
            if (base + size_t(r) < items.size()) {
                const auto& ent = items[base + size_t(r)];
                copy_str(card.am_list_rows[r], sizeof(card.am_list_rows[r]), ent.label);
                const uint8_t* raw_thumb = !ent.owned_thumb.empty() ? ent.owned_thumb.data() : ent.thumb_ptr;
                if (raw_thumb && ent.thumb_side > 0 &&
                    fm::custom_logo_update_list_row_thumb(r, raw_thumb, ent.thumb_side)) {
                    card.am_row_states[r] = 2u;
                } else {
                    card.am_row_states[r] = 1u;
                }
            } else {
                copy_str(card.am_list_rows[r], sizeof(card.am_list_rows[r]), " ");
                card.am_row_states[r] = 0u;
            }
        }
        copy_str(card.am_sheet_hdr, sizeof(card.am_sheet_hdr), hdr);
        char sub[128];
        if (!extra_sub.empty()) {
            if (total_pages > 1) {
                std::snprintf(sub, sizeof(sub), "%s  \xE2\x80\xA2  Page %d/%d", extra_sub.c_str(), g_am_browser_page + 1, total_pages);
            } else {
                std::snprintf(sub, sizeof(sub), "%s  \xE2\x80\xA2  B: Back", extra_sub.c_str());
            }
        } else if (total_pages > 1) {
            std::snprintf(sub, sizeof(sub), "Page %d/%d  \xE2\x80\xA2  Left/Right: Page  \xE2\x80\xA2  B: Back", g_am_browser_page + 1, total_pages);
        } else {
            copy_str(sub, sizeof(sub), "Press A to select  \xE2\x80\xA2  B: Back");
        }
        copy_str(card.am_sheet_sub, sizeof(card.am_sheet_sub), sub);
    }
}

void handle_apple_music_list_pick(int row_idx) {
    if (row_idx < 0 || row_idx >= 6) return;
    const size_t idx = static_cast<size_t>(std::max(0, g_am_browser_page)) * 6u + static_cast<size_t>(row_idx);
    if (g_am_browser_mode == 0) {
        // Dedicated Up Next Queue (≡): Row 0 = [Clear Queue] (or "Queue is empty"), Rows 1..N = queued tracks
        std::string payload;
        bool cleared = false;
        {
            std::lock_guard<std::mutex> lk(g_live_meta_mu);
            if (!g_live_queue.empty()) {
                if (idx == 0) {
                    g_live_queue.clear();
                    cleared = true;
                } else if ((idx - 1u) < g_live_queue.size()) {
                    const auto picked = g_live_queue[idx - 1u];
                    g_live_queue.erase(g_live_queue.begin() + static_cast<ptrdiff_t>(idx - 1u));
                    payload = picked.artist + "\t" + picked.title + "\t" + std::to_string(picked.dur_ms);
                }
            }
        }
        if (cleared) {
            g_queue_gen.fetch_add(1);
            g_radio.clear_queue_tracks();
            publish_queue_to_shm();
            ++g_am_focus_pulse;
        } else if (!payload.empty()) {
            sync_live_queue_to_engine();
            publish_queue_to_shm();
            artist_play_or_queue_song(payload, false);
            g_am_view_page = g_am_prev_player_view;
            ++g_am_focus_pulse;
        }
    } else if (g_am_browser_mode == 1) {
        // Playlists overview: idx 0 = Import from clipboard, idx 1..N = open playlist
        if (idx == 0) {
            std::string url = read_clipboard_string();
            if (!url.empty()) import_playlist_from_url(url);
        } else {
            size_t pl_i = idx - 1;
            size_t pl_cnt = 0;
            { std::lock_guard<std::mutex> lk(g_playlists_mu); pl_cnt = g_saved_playlists.size(); }
            if (pl_i < pl_cnt) {
                open_saved_playlist(pl_i);
                g_am_open_pl_idx = pl_i;
                g_am_browser_mode = 2;
                g_am_browser_page = 0;
                ++g_am_focus_pulse;
            }
        }
    } else if (g_am_browser_mode == 2) {
        // Inside Saved Playlist: idx 0 = Play All, idx 1 = Queue All, idx >= 2 = single track
        if (idx == 0) {
            play_all_playlist(g_am_open_pl_idx, false, false);
            g_am_view_page = g_am_prev_player_view;
            ++g_am_focus_pulse;
        } else if (idx == 1) {
            play_all_playlist(g_am_open_pl_idx, true, false);
            g_am_view_page = g_am_prev_player_view;
            ++g_am_focus_pulse;
        } else {
            std::string payload;
            {
                std::lock_guard<std::mutex> lk(g_playlists_mu);
                if (g_am_open_pl_idx < g_saved_playlists.size()) {
                    const auto& trs = g_saved_playlists[g_am_open_pl_idx].tracks;
                    if (idx - 2 < trs.size()) {
                        const auto& t = trs[idx - 2];
                        payload = std::string(t.artist) + "\t" + std::string(t.title) + "\t" + std::to_string(t.dur_ms);
                    }
                }
            }
            if (!payload.empty()) {
                artist_play_or_queue_song(payload, false);
                g_am_view_page = g_am_prev_player_view;
                ++g_am_focus_pulse;
            }
        }
    } else if (g_am_browser_mode == 3) {
        // Artist Top Songs (+ Row 0 = Browse Albums when album_count > 0)
        std::string payload;
        bool open_albums = false;
        if (g_artist_shm) {
            std::lock_guard<std::mutex> alk(g_artist_mu);
            if (g_artist_shm->loading == 0) {
                const uint32_t ac = std::min<uint32_t>(g_artist_shm->album_count, 16u);
                const uint32_t sc = std::min<uint32_t>(g_artist_shm->song_count, 24u);
                const size_t song_off = (ac > 0) ? 1u : 0u;
                if (ac > 0 && idx == 0) {
                    open_albums = true;
                } else if (idx >= song_off && (idx - song_off) < sc) {
                    const auto& t = g_artist_shm->songs[idx - song_off];
                    payload = std::string(t.artist) + "\t" + std::string(t.title) + "\t" + std::to_string(t.dur_ms);
                }
            }
        }
        if (open_albums) {
            g_am_browser_mode = 5;
            g_am_browser_page = 0;
            ++g_am_focus_pulse;
        } else if (!payload.empty()) {
            artist_play_or_queue_song(payload, false);
            g_am_view_page = g_am_prev_player_view;
            ++g_am_focus_pulse;
        }
    } else if (g_am_browser_mode == 4) {
        // Listening History
        std::string payload;
        {
            std::lock_guard<std::mutex> lk(g_history_mu);
            if (idx < g_play_history.size()) {
                const auto& h = g_play_history[idx];
                payload = h.artist + "\t" + h.title + "\t" + std::to_string(h.dur_ms);
            }
        }
        if (!payload.empty()) {
            artist_play_or_queue_song(payload, false);
            g_am_view_page = g_am_prev_player_view;
            ++g_am_focus_pulse;
        }
    } else if (g_am_browser_mode == 5) {
        // Artist Albums -> open selected album's track list!
        uint64_t cid = 0;
        std::string al_title;
        if (g_artist_shm) {
            std::lock_guard<std::mutex> alk(g_artist_mu);
            const uint32_t ac = std::min<uint32_t>(g_artist_shm->album_count, 16u);
            if (idx < ac) {
                cid = g_artist_shm->albums[idx].collection_id;
                al_title = g_artist_shm->albums[idx].title;
            }
        }
        if (cid != 0) {
            fetch_album_tracks(cid, al_title);
            g_am_browser_mode = 6;
            g_am_browser_page = 0;
            ++g_am_focus_pulse;
        }
    } else if (g_am_browser_mode == 6) {
        // Album Tracks (Row 0 = Play Full Album when track_count > 1, else single track)
        std::vector<std::string> payloads;
        if (g_artist_shm) {
            std::lock_guard<std::mutex> alk(g_artist_mu);
            if (g_artist_shm->loading == 0) {
                const uint32_t tc = std::min<uint32_t>(g_artist_shm->album_track_count, 32u);
                const size_t trk_off = (tc > 1) ? 1u : 0u;
                if (tc > 1 && idx == 0) {
                    for (uint32_t i = 0; i < tc; ++i) {
                        const auto& t = g_artist_shm->album_tracks[i];
                        payloads.push_back(std::string(t.artist) + "\t" + std::string(t.title) + "\t" + std::to_string(t.dur_ms));
                    }
                } else if (idx >= trk_off && (idx - trk_off) < tc) {
                    const auto& t = g_artist_shm->album_tracks[idx - trk_off];
                    payloads.push_back(std::string(t.artist) + "\t" + std::string(t.title) + "\t" + std::to_string(t.dur_ms));
                }
            }
        }
        if (!payloads.empty()) {
            artist_play_or_queue_song(payloads[0], false);
            for (size_t i = 1; i < payloads.size(); ++i) {
                artist_play_or_queue_song(payloads[i], true);
            }
            g_am_view_page = g_am_prev_player_view;
            ++g_am_focus_pulse;
        }
    }
}

void handle_phone_actions(const fm::PhoneCardActions& card_act) {
    static bool s_was_in_native_am = false;
    const bool in_native_am_now = card_act.in_native_app;
    if (card_act.open_pressed || card_act.open_hub_pressed ||
        (in_native_am_now && !s_was_in_native_am) ||
        (!in_native_am_now && s_was_in_native_am)) {
        g_am_view_page = 0;
        g_am_prev_player_view = 0;
        g_am_lyr_manual_idx = -1;
        g_am_lyr_manual_until_ms = 0;
    }
    s_was_in_native_am = in_native_am_now;
    if (card_act.prev_pressed) onPrev(nullptr);
    if (card_act.playpause_pressed) onPlayPause(nullptr);
    if (card_act.next_pressed) onNext(nullptr);
    if (card_act.source_pressed) onNextSource(nullptr);
    if (card_act.source_selected >= 0 && card_act.source_selected <= 4) {
        select_source_station_by_kind(card_act.source_selected);
        if (g_am_view_page == 2) g_am_view_page = g_am_prev_player_view;
    }
    if (card_act.shuffle_pressed) {
        if (g_shuffle.load()) onShuffle(nullptr, 0);
    }
    if (card_act.voldn_pressed) g_radio.change_volume(-5);
    if (card_act.volup_pressed) g_radio.change_volume(5);
    if (card_act.paste_pressed) {
        onAddClipboardUrl(nullptr);
        if (g_am_view_page >= 3) {
            g_am_view_page = g_am_prev_player_view;
            ++g_am_focus_pulse;
        }
    }
    if (card_act.am_back_pressed) {
        if (g_am_view_page == 4) {
            if (g_am_browser_mode == 6) {
                g_am_browser_mode = 5;
                g_am_browser_page = 0;
                ++g_am_focus_pulse;
            } else if (g_am_browser_mode == 5) {
                g_am_browser_mode = 3;
                g_am_browser_page = 0;
                ++g_am_focus_pulse;
            } else if (g_am_browser_mode == 2) {
                g_am_browser_mode = 1;
                g_am_browser_page = 0;
                ++g_am_focus_pulse;
            } else if ((g_am_browser_mode == 4 || g_am_browser_mode == 1) && g_am_sub_from_queue) {
                g_am_sub_from_queue = false;
                g_am_browser_mode = 0;
                g_am_browser_page = 0;
                ++g_am_focus_pulse;
            } else if (g_am_list_from_hub) {
                g_am_view_page = 3;
                ++g_am_focus_pulse;
            } else {
                g_am_view_page = g_am_prev_player_view;
                ++g_am_focus_pulse;
            }
        } else if (g_am_view_page == 2 || g_am_view_page == 3) {
            g_am_lyr_manual_idx = -1;
            g_am_lyr_manual_until_ms = 0;
            g_am_view_page = g_am_prev_player_view;
            ++g_am_focus_pulse;
        } else if (g_am_view_page == 0) {
            g_am_lyr_manual_idx = -1;
            g_am_lyr_manual_until_ms = 0;
            g_am_prev_player_view = 0;
            fm::rbf_phone_exit_cellphone();
        } else {
            g_am_lyr_manual_idx = -1;
            g_am_lyr_manual_until_ms = 0;
            g_am_view_page = 0;
            g_am_prev_player_view = 0;
            ++g_am_focus_pulse;
        }
    }
    if (card_act.am_toggle_lyrics_pressed) {
        if (g_am_view_page == 1) {
            g_am_lyr_manual_idx = -1;
            g_am_lyr_manual_until_ms = 0;
            g_am_view_page = 0;
            g_am_prev_player_view = 0;
            ++g_am_focus_pulse;
        } else {
            bool can_open_lyrics = false;
            if (g_bridge && g_bridge->radio_title[0] != '\0' &&
                !is_placeholder_meta(g_bridge->radio_artist, g_bridge->radio_title) && g_artist_shm) {
                std::lock_guard<std::mutex> alk(g_artist_mu);
                can_open_lyrics = (g_artist_shm->lyrics_loading == 0 && g_artist_shm->lyrics_count > 0);
            }
            if (can_open_lyrics) {
                g_am_lyr_manual_idx = -1;
                g_am_lyr_manual_until_ms = 0;
                g_am_view_page = 1;
                g_am_prev_player_view = 1;
                ++g_am_focus_pulse;
            }
        }
    }
    if (card_act.am_open_sources_pressed) {
        if (g_am_view_page <= 1) g_am_prev_player_view = g_am_view_page;
        g_am_lyr_manual_idx = -1;
        g_am_lyr_manual_until_ms = 0;
        g_am_view_page = 2;
        ++g_am_focus_pulse;
    }
    if (card_act.am_open_queue_pressed) {
        if (g_am_view_page <= 1) g_am_prev_player_view = g_am_view_page;
        g_am_lyr_manual_idx = -1;
        g_am_lyr_manual_until_ms = 0;
        if (!g_playlists_loaded.load()) load_playlists_disk();
        g_am_list_from_hub = false;
        g_am_sub_from_queue = false;
        g_am_browser_mode = 0;
        g_am_browser_page = 0;
        g_am_view_page = 4;
        ++g_am_focus_pulse;
    }
    if (card_act.am_open_more_pressed) {
        if (g_am_view_page <= 1) g_am_prev_player_view = g_am_view_page;
        g_am_lyr_manual_idx = -1;
        g_am_lyr_manual_until_ms = 0;
        if (!g_playlists_loaded.load()) load_playlists_disk();
        g_am_view_page = 3;
        ++g_am_focus_pulse;
    }
    if (card_act.am_open_artist_pressed) {
        const std::string cur_art = g_bridge ? resolve_effective_artist_name(g_bridge->radio_artist, g_bridge->radio_title) : std::string();
        if (!cur_art.empty()) {
            if (g_am_view_page <= 1) g_am_prev_player_view = g_am_view_page;
            g_am_lyr_manual_idx = -1;
            g_am_lyr_manual_until_ms = 0;
            fetch_artist_catalog(cur_art);
            g_am_list_from_hub = false;
            g_am_sub_from_queue = false;
            g_am_browser_mode = 3;
            g_am_browser_page = 0;
            g_am_view_page = 4;
            ++g_am_focus_pulse;
        }
    }
    if (card_act.am_vol_mute_pressed) {
        int cur_v = g_radio.volume();
        if (cur_v > 0) {
            g_am_muted_restore_vol = cur_v;
            g_radio.change_volume(-cur_v);
        } else {
            g_radio.change_volume(std::clamp(g_am_muted_restore_vol, 15, 100));
        }
    }
    if (card_act.am_lyr_seek_pressed) {
        bool is_synced_lyr = false;
        uint32_t target_ms = 0;
        bool can_seek = false;
        if (g_artist_shm) {
            std::lock_guard<std::mutex> alk(g_artist_mu);
            const uint32_t lcnt = std::min<uint32_t>(g_artist_shm->lyrics_count, 220u);
            is_synced_lyr = (g_artist_shm->lyrics_synced != 0 && lcnt > 0);
            if (is_synced_lyr && g_am_lyr_manual_idx >= 0) {
                int idx = std::clamp<int>(g_am_lyr_manual_idx, 0, int(lcnt) - 1);
                target_ms = g_artist_shm->lyrics_lines[idx].time_ms;
                can_seek = true;
            } else if (is_synced_lyr && g_am_lyr_manual_idx < 0 &&
                       g_artist_shm->lyrics_lines[0].time_ms > g_last_published_pos_ms + 750u) {
                // During a song's instrumental intro, clicking A jumps straight to the first lyric!
                target_ms = g_artist_shm->lyrics_lines[0].time_ms;
                can_seek = true;
            } else if (is_synced_lyr && g_am_lyr_manual_idx < 0 && g_am_lyr_in_mid_intermission &&
                       g_am_lyr_last_live_idx + 1 < static_cast<int>(lcnt)) {
                // During a long mid-song instrumental intermission ("•  •  •"), clicking A skips straight to the next vocal line!
                target_ms = g_artist_shm->lyrics_lines[g_am_lyr_last_live_idx + 1].time_ms;
                can_seek = true;
            }
        }
        if (!is_synced_lyr || !can_seek) {
            // Generic static lyrics (or tapping A on an already-live lyric without manual line selection) toggles Play/Pause seamlessly
            onPlayPause(nullptr);
        } else {
            g_am_lyr_manual_idx = -1;
            g_am_lyr_manual_until_ms = 0;
            seek_active_media_to_ms(target_ms);
        }
    }
    if (card_act.am_hub_selected >= 0 && card_act.am_hub_selected <= 3) {
        g_am_list_from_hub = true;
        g_am_sub_from_queue = false;
        g_am_browser_page = 0;
        if (card_act.am_hub_selected == 0) {
            g_am_browser_mode = 0;
            g_am_view_page = 4;
            ++g_am_focus_pulse;
        } else if (card_act.am_hub_selected == 1) {
            if (!g_playlists_loaded.load()) load_playlists_disk();
            g_am_browser_mode = 1;
            g_am_view_page = 4;
            ++g_am_focus_pulse;
        } else if (card_act.am_hub_selected == 3) {
            g_am_browser_mode = 4;
            g_am_view_page = 4;
            ++g_am_focus_pulse;
        }
    }
    if (card_act.am_page_step != 0) {
        g_am_browser_page += card_act.am_page_step;
        ++g_am_focus_pulse;
    }
    if (card_act.am_list_selected >= 0 && card_act.am_list_selected < 6) {
        handle_apple_music_list_pick(card_act.am_list_selected);
    }

    // Smooth D-Pad / Keyboard slider, full-screen Lyrics Up/Down/Left/Right scrolling & browser paging for SCRN_App_Imedia
    {
        static bool s_am_prev_l = false, s_am_prev_r = false, s_am_prev_u = false, s_am_prev_d = false;
        static ULONGLONG s_am_hold_start_ms = 0, s_am_last_rep_ms = 0, s_last_fwui_adj_ms = 0;
        const ULONGLONG now_ms = GetTickCount64();
        auto step_manual_lyric = [&](int delta) {
            if (!g_artist_shm || delta == 0) return;
            std::lock_guard<std::mutex> alk(g_artist_mu);
            const int lcnt = static_cast<int>(std::min<uint32_t>(g_artist_shm->lyrics_count, 220u));
            if (lcnt > 0) {
                if (g_am_lyr_manual_idx < 0) {
                    if (g_am_lyr_in_mid_intermission) {
                        // Visual layout during mid-song intermission: slot 0 = last_live_idx, slot 1 = •••, slot 2 = last_live_idx + 1
                        g_am_lyr_manual_idx = std::clamp<int>(
                            (delta > 0) ? (g_am_lyr_last_live_idx + 1) : g_am_lyr_last_live_idx,
                            0, lcnt - 1);
                    } else {
                        g_am_lyr_manual_idx = std::clamp<int>(g_am_lyr_last_live_idx + delta, 0, lcnt - 1);
                    }
                } else {
                    g_am_lyr_manual_idx = std::clamp<int>(g_am_lyr_manual_idx + delta, 0, lcnt - 1);
                }
                g_am_lyr_manual_until_ms = now_ms + 10000ULL;
            }
        };
        if (card_act.am_vol_adj_step != 0) {
            g_radio.change_volume(card_act.am_vol_adj_step * 5);
            fm::rbf_phone_play_click_sound();
            s_last_fwui_adj_ms = now_ms;
        }
        if (card_act.am_scrub_adj_step != 0) {
            seek_active_media_by_ms(card_act.am_scrub_adj_step * 5000);
            fm::rbf_phone_play_click_sound();
            s_last_fwui_adj_ms = now_ms;
        }
        if (card_act.am_lyr_adj_step != 0) {
            step_manual_lyric(card_act.am_lyr_adj_step);
            fm::rbf_phone_play_click_sound();
            s_last_fwui_adj_ms = now_ms;
        }
        const bool vol_foc   = (g_am_view_page == 0) && card_act.in_native_app && fm::rbf_phone_imedia_vol_focused();
        const bool scrub_foc = (g_am_view_page == 0) && card_act.in_native_app && fm::rbf_phone_imedia_scrub_focused();
        const bool lyr_foc   = (g_am_view_page == 1) && fm::rbf_phone_imedia_lyr_focused();
        const bool list_foc  = (g_am_view_page == 4) && card_act.in_native_app && fm::rbf_phone_imedia_list_focused();
        const bool in_lyr_view = (g_am_view_page == 1) && (lyr_foc || card_act.in_native_app);
        if (vol_foc || scrub_foc || in_lyr_view || list_foc) {
            uint16_t pad_b = 0;
            uint8_t lt_b = 0, rt_b = 0;
            read_pad_state(pad_b, lt_b, rt_b);
            DWORD fg_pid = 0;
            if (HWND fg_w = GetForegroundWindow()) GetWindowThreadProcessId(fg_w, &fg_pid);
            const bool game_fg = (fg_pid == GetCurrentProcessId());
            const bool l_down = ((pad_b & 0x0004u) != 0) || (game_fg && ((GetAsyncKeyState(VK_LEFT) & 0x8000) != 0));
            const bool r_down = ((pad_b & 0x0008u) != 0) || (game_fg && ((GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0));
            const bool u_down = in_lyr_view && (((pad_b & 0x0001u) != 0) || (game_fg && ((GetAsyncKeyState(VK_UP) & 0x8000) != 0)));
            const bool d_down = in_lyr_view && (((pad_b & 0x0002u) != 0) || (game_fg && ((GetAsyncKeyState(VK_DOWN) & 0x8000) != 0)));
            const bool neg_down = l_down || u_down;
            const bool pos_down = r_down || d_down;
            const bool prev_neg = s_am_prev_l || s_am_prev_u;
            const bool prev_pos = s_am_prev_r || s_am_prev_d;
            int dir = 0;
            if (neg_down && !pos_down) {
                if (!prev_neg) {
                    if (u_down || (now_ms - s_last_fwui_adj_ms) > 150ULL) dir = -1;
                    s_am_hold_start_ms = now_ms;
                    s_am_last_rep_ms = now_ms;
                } else if ((vol_foc || scrub_foc || in_lyr_view) &&
                           (now_ms - s_am_hold_start_ms) >= 250ULL &&
                           (now_ms - s_am_last_rep_ms) >= 80ULL) {
                    dir = -1;
                    s_am_last_rep_ms = now_ms;
                }
            } else if (pos_down && !neg_down) {
                if (!prev_pos) {
                    if (d_down || (now_ms - s_last_fwui_adj_ms) > 150ULL) dir = 1;
                    s_am_hold_start_ms = now_ms;
                    s_am_last_rep_ms = now_ms;
                } else if ((vol_foc || scrub_foc || in_lyr_view) &&
                           (now_ms - s_am_hold_start_ms) >= 250ULL &&
                           (now_ms - s_am_last_rep_ms) >= 80ULL) {
                    dir = 1;
                    s_am_last_rep_ms = now_ms;
                }
            } else {
                s_am_hold_start_ms = 0;
            }
            if (dir != 0) {
                if (in_lyr_view) {
                    step_manual_lyric(dir);
                } else if (vol_foc) {
                    g_radio.change_volume(dir * 5);
                } else if (scrub_foc) {
                    seek_active_media_by_ms(dir * 5000);
                } else if (list_foc) {
                    g_am_browser_page += dir;
                    ++g_am_focus_pulse;
                }
                fm::rbf_phone_play_click_sound();
            }
            s_am_prev_l = l_down;
            s_am_prev_r = r_down;
            s_am_prev_u = u_down;
            s_am_prev_d = d_down;
        } else {
            s_am_prev_l = false;
            s_am_prev_r = false;
            s_am_prev_u = false;
            s_am_prev_d = false;
            s_am_hold_start_ms = 0;
        }
    }
    if (card_act.open_ihack_pressed) {
        fm::ihack_activate(true);
    }
    if ((card_act.open_hub_pressed || card_act.open_pressed) && g_bridge) {
        static uint32_t s_open_seq = 0;
        static uint32_t s_last_open_code = 0;
        static ULONGLONG s_last_open_ms = 0;
        const ULONGLONG now_open_ms = GetTickCount64();
        const uint32_t code = card_act.open_pressed ? 2u : 1u;
        const bool overlay_already_open = g_bridge->phone_theme_idx != 0xFFFFFFFFu && (g_bridge->phone_theme_idx & 0x100u) != 0;
        const bool same_family = (code == s_last_open_code) || (code <= 2u && s_last_open_code <= 2u);
        if (!(same_family && (overlay_already_open || (s_last_open_ms != 0 && (now_open_ms - s_last_open_ms) < 450ULL)))) {
            ++s_open_seq;
            s_last_open_code = code;
            s_last_open_ms = now_open_ms;
            g_bridge->open_req_seq = (s_open_seq << 2) | code;
        }
    }
    if (card_act.toggle_widget_pressed) {
        bool next = !g_ui_widget_enabled.load();
        g_ui_widget_enabled.store(next);
        save_ui_prefs();
    }
    if (card_act.cycle_theme_pressed) {
        uint32_t next = (g_ui_theme_idx.load() + 1u) % 6u;
        g_ui_theme_idx.store(next);
        save_ui_prefs();
    }
    if (card_act.cycle_timer_pressed) {
        uint32_t cur = std::clamp<uint32_t>(g_ui_detonation_sec.load(), 5u, 10u);
        uint32_t next = (cur >= 10u) ? 5u : (cur + 1u);
        g_ui_detonation_sec.store(next);
        fm::ihack_set_detonation_seconds(next);
        save_ui_prefs();
    }
    if (card_act.cycle_blast_pressed) {
        const uint32_t next = (g_ui_phone_blast_type.load() & 1u) ^ 1u;
        g_ui_phone_blast_type.store(next);
        fm::ihack_set_phone_blast_type(next);
        save_ui_prefs();
        logf("ihack: cellphone blast -> %s", next ? "Compact" : "Heavy");
    }
    if (card_act.toggle_virus_pressed) {
        const bool next = !g_ui_virus_mode.load();
        g_ui_virus_mode.store(next);
        fm::ihack_set_virus_mode(next);
        save_ui_prefs();
        logf("ihack: virus mode -> %s", next ? "ON" : "OFF");
    }
    auto set_eq_preset = [](int p) {
        p = (p % EQ_UI_NUM_PRESETS + EQ_UI_NUM_PRESETS) % EQ_UI_NUM_PRESETS;
        g_ui_eq_preset.store((uint32_t)p);
        fm::audio_fx_set_preset(p);
        save_ui_prefs();
        logf("imedia: equalizer preset -> %s", EQ_UI_PRESET_NAMES[p]);
    };
    auto set_eq_reverb = [](int r) {
        r = (r % EQ_UI_NUM_REVERBS + EQ_UI_NUM_REVERBS) % EQ_UI_NUM_REVERBS;
        g_ui_eq_reverb.store((uint32_t)r);
        fm::audio_fx_set_reverb(r);
        save_ui_prefs();
        logf("imedia: reverb -> %s", EQ_UI_REVERB_NAMES[r]);
    };
    if (card_act.eq_preset_selected >= 0) set_eq_preset(card_act.eq_preset_selected);
    if (card_act.eq_reverb_next_pressed) set_eq_reverb((int)g_ui_eq_reverb.load() + 1);
    if (fm::rbf_phone_consume_rt_prefs_dirty()) save_ui_prefs();
    static bool s_prev_tl = false, s_prev_tr = false;
    const bool theme_foc = fm::rbf_phone_theme_row_focused();
    const bool timer_foc = fm::rbf_phone_timer_row_focused();
    const bool blast_foc = fm::rbf_phone_blast_row_focused();
    const bool virus_foc = fm::rbf_phone_virus_row_focused();
    const bool eq_foc = fm::rbf_phone_eq_row_focused();
    const bool rev_foc = fm::rbf_phone_eq_reverb_focused();
    const bool rt_mode_foc = fm::rbf_phone_rt_mode_focused();
    const bool rt_list_foc = fm::rbf_phone_rt_list_focused();
    if (theme_foc || timer_foc || blast_foc || virus_foc || eq_foc || rev_foc || rt_mode_foc || rt_list_foc) {
        uint16_t pad_b = 0;
        uint8_t lt_b = 0, rt_b = 0;
        read_pad_state(pad_b, lt_b, rt_b);
        const bool left_down = ((pad_b & 0x0004u) != 0) || ((GetAsyncKeyState(VK_LEFT) & 0x8000) != 0);
        const bool right_down = ((pad_b & 0x0008u) != 0) || ((GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0);
        const int dir = (left_down && !s_prev_tl) ? -1 : (right_down && !s_prev_tr) ? 1 : 0;
        if (dir != 0 && rt_mode_foc) {
            fm::ringtone_ui_toggle_mode(dir);
            fm::rbf_phone_play_click_sound();
        } else if (dir != 0 && rt_list_foc) {
            fm::ringtone_ui_step_page(dir);
            fm::rbf_phone_play_click_sound();
        } else if (dir != 0 && blast_foc) {
            const uint32_t next = (g_ui_phone_blast_type.load() & 1u) ^ 1u;
            g_ui_phone_blast_type.store(next);
            fm::ihack_set_phone_blast_type(next);
            save_ui_prefs();
            fm::rbf_phone_play_click_sound();
            logf("ihack: cellphone blast -> %s", next ? "Compact" : "Heavy");
        } else if (dir != 0 && virus_foc) {
            const bool next = !g_ui_virus_mode.load();
            g_ui_virus_mode.store(next);
            fm::ihack_set_virus_mode(next);
            save_ui_prefs();
            fm::rbf_phone_play_click_sound();
            logf("ihack: virus mode -> %s", next ? "ON" : "OFF");
        } else if (dir != 0 && (eq_foc || rev_foc)) {
            if (rev_foc) set_eq_reverb((int)g_ui_eq_reverb.load() + dir);
            else set_eq_preset((int)g_ui_eq_preset.load() + dir);
            fm::rbf_phone_play_click_sound();
        } else if (left_down && !s_prev_tl) {
            if (timer_foc) {
                uint32_t cur = std::clamp<uint32_t>(g_ui_detonation_sec.load(), 5u, 10u);
                uint32_t next = (cur <= 5u) ? 10u : (cur - 1u);
                g_ui_detonation_sec.store(next);
                fm::ihack_set_detonation_seconds(next);
            } else {
                uint32_t next = (g_ui_theme_idx.load() + 5u) % 6u;
                g_ui_theme_idx.store(next);
            }
            save_ui_prefs();
            fm::rbf_phone_play_click_sound();
        } else if (right_down && !s_prev_tr) {
            if (timer_foc) {
                uint32_t cur = std::clamp<uint32_t>(g_ui_detonation_sec.load(), 5u, 10u);
                uint32_t next = (cur >= 10u) ? 5u : (cur + 1u);
                g_ui_detonation_sec.store(next);
                fm::ihack_set_detonation_seconds(next);
            } else {
                uint32_t next = (g_ui_theme_idx.load() + 1u) % 6u;
                g_ui_theme_idx.store(next);
            }
            save_ui_prefs();
            fm::rbf_phone_play_click_sound();
        }
        s_prev_tl = left_down;
        s_prev_tr = right_down;
    } else {
        s_prev_tl = false;
        s_prev_tr = false;
    }
    g_ui_landscape_forced.store(false);
}

static consteval uint32_t rq_joaat(const char* s) {
    uint32_t h = 0;
    for (size_t i = 0; s[i] != '\0'; ++i) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        h += static_cast<uint8_t>(c);
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    h += (h << 15);
    return h;
}

uint32_t tick_dpad_radio_ui(bool phone_up, bool in_veh, bool wheel_cur_now, bool audible,
                            const std::string& cur_title, const std::string& cur_artist, int cur_st_idx) {
    uint16_t btns = 0;
    uint8_t lt = 0, rt = 0;
    read_pad_state(btns, lt, rt);
    const ULONGLONG now_ms        = GetTickCount64();
    const ULONGLONG wheel_call    = fm::song_hook_last_call_ms();
    const ULONGLONG radio_ans     = fm::song_hook_last_radio_answer_ms();
    const ULONGLONG custom_ans    = fm::song_hook_last_answer_ms();
    const ULONGLONG custom_lbl_ms = fm::text_hook_custom_label_ms();
    const ULONGLONG wheel_sig_ms  = (std::max)((std::max)(wheel_call, custom_lbl_ms), (std::max)(radio_ans, custom_ans));
    const bool      ihack_on      = fm::ihack_is_active();
    const bool      native_wheel_ui_open = !phone_up && !ihack_on && fm::adapter::is_radio_wheel_ui_open();
    const bool raw_dpad_left = !phone_up && !ihack_on && ((btns & 0x0004u) != 0);

    static uint16_t  s_prev_btns = 0;
    static ULONGLONG s_dpad_press_ms = 0;
    static ULONGLONG s_dpad_init_sig_ms = 0;
    static ULONGLONG s_dpad_last_down_ms = 0;
    static bool      s_native_was_open_pre_press = false;
    static bool      s_wheel_latched = false;
    static bool      s_speaker_custom_latched = false;
    static ULONGLONG s_flash_prev_ms = 0;
    static ULONGLONG s_flash_skip_ms = 0;
    static ULONGLONG s_flash_vol_ms  = 0;
    static ULONGLONG s_block_tail_until_ms = 0;
    static int       s_vol_hold_dir = 0;
    static ULONGLONG s_vol_hold_start_ms = 0;
    static ULONGLONG s_vol_last_step_ms  = 0;
    static bool      s_latch_lt_on_open = false;
    static bool      s_latch_rt_on_open = false;
    static bool      s_prev_kb_prev = false;
    static bool      s_prev_kb_next = false;

    if (raw_dpad_left) {
        s_dpad_last_down_ms = now_ms;
    }
    const bool dpad_left = !phone_up && !ihack_on && (raw_dpad_left || (s_dpad_last_down_ms != 0 && (now_ms - s_dpad_last_down_ms <= 25ULL)));

    // CRITICAL: The Radio Wheel / Carousel in the game is strictly a HOLD-TO-VIEW menu.
    // NEVER keep s_wheel_latched or wheel_open alive when Left D-Pad (or Q/Tab) is NOT actively held,
    // so normal gameplay and iHack controls (B/X/LT/RT + DETONATE prompt) can NEVER be hijacked!
    if (dpad_left) {
        if (s_dpad_press_ms == 0) {
            s_dpad_press_ms = now_ms;
            s_dpad_init_sig_ms = wheel_sig_ms;
            s_native_was_open_pre_press = native_wheel_ui_open;
            s_wheel_latched = false;
            s_speaker_custom_latched = false;
            // If the player was already holding RT (gas) or LT (brake) before opening the Radio Wheel,
            // wait until they ease off that trigger once (< 26) so opening the wheel while driving doesn't auto-spike volume!
            s_latch_lt_on_open = (lt >= 38);
            s_latch_rt_on_open = (rt >= 38);
        } else {
            if (lt < 26) s_latch_lt_on_open = false;
            if (rt < 26) s_latch_rt_on_open = false;
            if (!native_wheel_ui_open) s_native_was_open_pre_press = false;
        }
        const bool fresh_native_open = native_wheel_ui_open && !s_native_was_open_pre_press;
        if (!s_wheel_latched) {
            if (fresh_native_open ||
                (wheel_sig_ms > s_dpad_init_sig_ms && (now_ms - s_dpad_press_ms >= 420ULL))) {
                s_wheel_latched = true;
            }
        } else if (!fresh_native_open && (now_ms > wheel_sig_ms + 500ULL) && !in_veh) {
            s_wheel_latched = false;
        }
        if (!in_veh && (fresh_native_open ||
                        (custom_ans > s_dpad_init_sig_ms && custom_ans >= s_dpad_press_ms) ||
                        (radio_ans  > s_dpad_init_sig_ms && radio_ans  >= s_dpad_press_ms))) {
            s_speaker_custom_latched = true;
        }
    } else {
        s_dpad_press_ms = 0;
        s_dpad_init_sig_ms = 0;
        s_dpad_last_down_ms = 0;
        s_native_was_open_pre_press = false;
        s_wheel_latched = false;
        s_speaker_custom_latched = false;
        s_latch_lt_on_open = false;
        s_latch_rt_on_open = false;
    }

    DWORD fg_pid = 0;
    if (HWND fg = GetForegroundWindow()) GetWindowThreadProcessId(fg, &fg_pid);
    const bool game_fg = (fg_pid == GetCurrentProcessId());

    const bool kb_wheel_key = game_fg && !phone_up && !ihack_on && !dpad_left &&
        (((GetAsyncKeyState('Q') & 0x8000) != 0) || ((GetAsyncKeyState(VK_TAB) & 0x8000) != 0));
    static bool      s_kb_wheel_latched = false;
    static bool      s_kb_native_pre = false;
    static ULONGLONG s_kb_press_ms = 0;
    static ULONGLONG s_kb_init_sig_ms = 0;
    if (kb_wheel_key) {
        if (s_kb_press_ms == 0) {
            s_kb_press_ms = now_ms;
            s_kb_init_sig_ms = wheel_sig_ms;
            s_kb_native_pre = native_wheel_ui_open;
            s_kb_wheel_latched = false;
        } else if (!native_wheel_ui_open) {
            s_kb_native_pre = false;
        }
        const bool fresh_kb_native = native_wheel_ui_open && !s_kb_native_pre;
        if (!s_kb_wheel_latched) {
            if (fresh_kb_native ||
                (wheel_sig_ms > s_kb_init_sig_ms && (now_ms - s_kb_press_ms >= 420ULL))) {
                s_kb_wheel_latched = true;
            }
        }
    } else {
        s_kb_press_ms = 0;
        s_kb_init_sig_ms = 0;
        s_kb_native_pre = false;
        s_kb_wheel_latched = false;
    }

    const bool wheel_open = !phone_up && !ihack_on && !fm::adapter::is_audio_engine_paused() &&
        ((dpad_left && s_wheel_latched) || (kb_wheel_key && s_kb_wheel_latched));
    if (!wheel_open) {
        fm::rbf_phone_clear_radio_carousel_highlight();
    }
    const bool carousel_custom_hi = wheel_open && (fm::rbf_phone_radio_carousel_custom_highlighted() ||
        (custom_lbl_ms != 0 && s_dpad_press_ms != 0 && custom_lbl_ms >= s_dpad_press_ms));
    const bool carousel_other_hi = wheel_open && fm::rbf_phone_radio_carousel_other_highlighted();
    // Show controls whenever our station is active OR highlighted in the RADIO carousel (even when marked OFF / "(A) TURN ON"!),
    // and hide immediately if the player scrolls the carousel highlight onto a different radio station.
    const bool local_active = !carousel_other_hi &&
        (in_veh ? (wheel_cur_now || carousel_custom_hi)
                : (wheel_cur_now || audible || s_speaker_custom_latched || carousel_custom_hi));
    const bool show = !phone_up && local_active && wheel_open;
    g_dpad_radio_wheel_active = show || dpad_left || kb_wheel_key;

    const bool lt_vol_down = !s_latch_lt_on_open && (lt >= 38);
    const bool rt_vol_up   = !s_latch_rt_on_open && (rt >= 38);

    // Block X / B (Prev / Skip) and LT / RT weapon aim/fire (plus brake/gas when actively adjusting volume via LT/RT)
    // every frame while Quick Actions are active (+ 220 ms tail on X/B).
    if (show) {
        s_block_tail_until_ms = now_ms + 220ULL;
    }
    if (show || now_ms < s_block_tail_until_ms) {
        static constexpr uint32_t kSwallowWheelControls[] = {
            0x620A6C5Eu, // INPUT_CINEMATIC_CAM (B / Circle)
            0xE72B43F4u, // INPUT_FOCUS_CAM (B / Circle)
            0xE3B41DAEu, // INPUT_VEH_RELOAD (B / Circle)
            0x889A626Fu, // INPUT_VEH_SELECT_NEXT_WEAPON (X / Square)
            0x0C97BAC7u, // INPUT_VEH_SELECT_PREV_WEAPON
            0xF7FA2DDCu, // INPUT_VEH_NEXT_RADIO_TRACK
            0x0A94C4FFu, // INPUT_VEH_PREV_RADIO_TRACK
            0x156F7119u, // INPUT_FRONTEND_CANCEL
            0x6DB8C62Fu, // INPUT_FRONTEND_X
            0xE3BF959Bu, // INPUT_CONTEXT_X
            0x3B24C470u, // INPUT_CONTEXT_B
            0xE30CD707u, // INPUT_RELOAD
            0xF4330038u, // INPUT_VEH_ATTACK (LT/RT drive-by fire)
            0x27AD4433u, // INPUT_VEH_PASSENGER_ATTACK
            rq_joaat("INPUT_VEH_AIM"),
            0x07CE1E61u, // INPUT_ATTACK (RT)
            0xF84FA74Fu, // INPUT_AIM (LT)
        };
        for (uint32_t ch : kSwallowWheelControls) {
            PAD::DISABLE_CONTROL_ACTION(0, ch, TRUE);
            PAD::DISABLE_CONTROL_ACTION(2, ch, TRUE);
        }
        if (show && (lt_vol_down || rt_vol_up)) {
            PAD::DISABLE_CONTROL_ACTION(0, rq_joaat("INPUT_VEH_BRAKE"), TRUE);
            PAD::DISABLE_CONTROL_ACTION(0, rq_joaat("INPUT_VEH_ACCELERATE"), TRUE);
        }
    }

    const bool x_edge = ((btns & 0x4000u) != 0) && ((s_prev_btns & 0x4000u) == 0);
    const bool b_edge = ((btns & 0x2000u) != 0) && ((s_prev_btns & 0x2000u) == 0);

    const bool kb_prev_now = game_fg && (((GetAsyncKeyState(VK_OEM_COMMA) & 0x8000) != 0) || ((GetAsyncKeyState(VK_HOME) & 0x8000) != 0));
    const bool kb_next_now = game_fg && (((GetAsyncKeyState(VK_OEM_PERIOD) & 0x8000) != 0) || ((GetAsyncKeyState(VK_END) & 0x8000) != 0));
    const bool kb_voldn_now = game_fg && (((GetAsyncKeyState(VK_OEM_4) & 0x8000) != 0) || ((GetAsyncKeyState(VK_OEM_MINUS) & 0x8000) != 0));
    const bool kb_volup_now = game_fg && (((GetAsyncKeyState(VK_OEM_6) & 0x8000) != 0) || ((GetAsyncKeyState(VK_OEM_PLUS) & 0x8000) != 0));

    if (show) {
        if (b_edge || (kb_next_now && !s_prev_kb_next)) {
            onNext(nullptr);
            fm::rbf_phone_play_click_sound();
            s_flash_skip_ms = now_ms;
            logf("imedia: Radio UI skip [B] -> next track");
        } else if (x_edge || (kb_prev_now && !s_prev_kb_prev)) {
            onPrev(nullptr);
            fm::rbf_phone_play_click_sound();
            s_flash_prev_ms = now_ms;
            logf("imedia: Radio UI skip [X] -> prev track");
        }

        const bool want_dn = lt_vol_down || kb_voldn_now;
        const bool want_up = rt_vol_up   || kb_volup_now;
        const int vol_dir = (want_up == want_dn) ? 0 : (want_up ? 1 : -1);
        const uint8_t active_trig = (vol_dir > 0) ? rt : ((vol_dir < 0) ? lt : 0);
        const ULONGLONG repeat_ms = (active_trig >= 175) ? 75ULL : 120ULL;
        bool step_vol = false;
        if (vol_dir != s_vol_hold_dir) {
            s_vol_hold_dir = vol_dir;
            if (vol_dir != 0) {
                step_vol = true;
                s_vol_hold_start_ms = now_ms;
                s_vol_last_step_ms = now_ms;
            }
        } else if (vol_dir != 0 && (now_ms - s_vol_hold_start_ms >= 240ULL) && (now_ms - s_vol_last_step_ms >= repeat_ms)) {
            step_vol = true;
            s_vol_last_step_ms = now_ms;
        }
        if (step_vol && vol_dir != 0) {
            g_radio.change_volume(vol_dir * 5);
            if (g_game_sound) fm::game_audio_set_volume(float(g_radio.volume()) / 100.0f);
            fm::rbf_phone_play_click_sound();
            s_flash_vol_ms = now_ms;
            logf("imedia: Radio UI volume [%s] -> %d%%", vol_dir > 0 ? "RT/R2 Vol+" : "LT/L2 Vol-", g_radio.volume());
        }
    } else {
        s_vol_hold_dir = 0;
    }
    s_prev_btns = btns;
    s_prev_kb_prev = kb_prev_now;
    s_prev_kb_next = kb_next_now;
    (void)cur_title;
    (void)cur_artist;
    (void)cur_st_idx;

    // ---- Native In-Engine D3D12 HUD::_UI_PROMPT_* Quick-Action Prompts (Centered at Bottom) ----
    // Renders directly inside the game's own Scaleform/fwui HUD pass (zero external Win32 UpdateLayeredWindow,
    // so 4K fullscreen Independent Flip / VRR / DLSS Frame Generation NEVER flickers or pops in and out!),
    // while rbf_phone centers the native prompt row horizontally at the bottom of the screen.
    static int       s_rq_pids[4] = {0, 0, 0, 0}; // 0=SKIP (B), 1=PREV (X), 2=VOL+ (RT/R2), 3=(XX%) VOL- (LT/L2)
    static int       s_rq_last_vol_pct = -1;
    static bool      s_rq_was_shown = false;
    static ULONGLONG s_rq_shown_since_ms = 0;
    static bool      s_rq_post_slide_synced = false;

    for (int i = 0; i < 4; ++i) {
        if (s_rq_pids[i] != 0 && HUD::_UI_PROMPT_IS_VALID(s_rq_pids[i]) == FALSE) {
            s_rq_pids[i] = 0;
            if (i == 3) s_rq_last_vol_pct = -1;
        }
    }

    if (!show) {
        fm::rbf_phone_set_radio_quick_prompts_centered(false);
        if (s_rq_was_shown) {
            for (int i = 0; i < 4; ++i) {
                if (s_rq_pids[i] != 0) {
                    HUD::_UI_PROMPT_SET_VISIBLE(s_rq_pids[i], FALSE);
                    HUD::_UI_PROMPT_SET_ENABLED(s_rq_pids[i], FALSE);
                }
            }
            s_rq_was_shown = false;
            s_rq_shown_since_ms = 0;
            s_rq_post_slide_synced = false;
        }
        return 0u;
    }

    fm::rbf_phone_set_radio_quick_prompts_centered(true);

    const int vol_pct = std::clamp(g_radio.volume(), 0, 100);
    char vol_dn_lbl[32];
    // Place "(XX%)" at the far-left tip of the right-aligned prompt row ("(85%) VOL - [LT]  VOL + [RT]  PREV (X)  SKIP (B)")
    // so SKIP, PREV, VOL +, VOL -, and all 4 button glyphs ([LT], [RT], (X), (B)) stay at 100% constant X coordinates
    // with ZERO left/right shift while sweeping volume up and down!
    std::snprintf(vol_dn_lbl, sizeof(vol_dn_lbl), "(%d%%) VOL -", vol_pct);

    static constexpr Hash kPromptCandidates[4][3] = {
        { 0x3B24C470u /*INPUT_CONTEXT_B*/,   0x156F7119u /*INPUT_FRONTEND_CANCEL*/, 0xF7FA2DDCu /*INPUT_VEH_NEXT_RADIO_TRACK*/ },
        { 0xE3BF959Bu /*INPUT_CONTEXT_X*/,   0x26A18F47u /*INPUT_INTERACT_LOCKON_NEG*/, 0x6DB8C62Fu /*INPUT_FRONTEND_X*/ },
        { 0x6FED71BCu /*INPUT_FRONTEND_RT*/, 0x5B9FD4E2u /*INPUT_VEH_ACCELERATE*/,  0x07CE1E61u /*INPUT_ATTACK*/ },
        { 0x51104035u /*INPUT_FRONTEND_LT*/, 0x6E1F639Bu /*INPUT_VEH_BRAKE*/,       0xF84FA74Fu /*INPUT_AIM*/ },
    };
    const char* want_lbls[4] = { "SKIP", "PREV", "VOL +", vol_dn_lbl };

    for (int i = 0; i < 4; ++i) {
        if (s_rq_pids[i] == 0) {
            const int pid = HUD::_UI_PROMPT_REGISTER_BEGIN();
            if (pid != 0) {
                Hash chosen = kPromptCandidates[i][0];
                int slot = 4;
                for (int c = 0; c < 3; ++c) {
                    chosen = kPromptCandidates[i][c];
                    slot = HUD::_UI_PROMPT_SET_CONTROL_ACTION(pid, chosen);
                    if (slot != 4) break;
                }
                HUD::_UI_PROMPT_SET_STANDARD_MODE(pid, 0);
                HUD::_UI_PROMPT_SET_PRIORITY(pid, 3);
                HUD::_UI_PROMPT_SET_ATTRIBUTE(pid, 18, TRUE);
                HUD::_UI_PROMPT_SET_ATTRIBUTE(pid, 61, TRUE);
                fm::adapter::set_prompt_raw_text_safe(pid, want_lbls[i], false);
                HUD::_UI_PROMPT_REGISTER_END(pid);
                fm::adapter::set_prompt_raw_text_safe(pid, want_lbls[i], false);
                s_rq_pids[i] = pid;
                if (i == 3) s_rq_last_vol_pct = vol_pct;
                logf("imedia: registered native Radio Wheel prompt[%d] id=0x%X act=0x%08X slot=%d lbl=\"%s\"",
                     i, pid, chosen, slot, want_lbls[i]);
            }
        }
    }

    if (!s_rq_was_shown) {
        s_rq_shown_since_ms = now_ms;
        s_rq_post_slide_synced = false;
    }
    const bool need_post_slide_sync =
        (!s_rq_post_slide_synced && s_rq_shown_since_ms != 0 && (now_ms - s_rq_shown_since_ms >= 220ULL));
    if (s_rq_pids[3] != 0 && (!s_rq_was_shown || s_rq_last_vol_pct != vol_pct || need_post_slide_sync)) {
        fm::adapter::set_prompt_raw_text_safe(s_rq_pids[3], vol_dn_lbl, false);
        s_rq_last_vol_pct = vol_pct;
        if (need_post_slide_sync) s_rq_post_slide_synced = true;
    }

    for (int i = 0; i < 4; ++i) {
        if (s_rq_pids[i] != 0) {
            HUD::_UI_PROMPT_SET_ENABLED(s_rq_pids[i], TRUE);
            HUD::_UI_PROMPT_SET_VISIBLE(s_rq_pids[i], TRUE);
        }
    }
    s_rq_was_shown = true;

    uint32_t flags = 1u;
    if ((s_flash_skip_ms && (now_ms - s_flash_skip_ms < 250)) ||
        (s_flash_prev_ms && (now_ms - s_flash_prev_ms < 250))) {
        flags |= 2u;
    }
    return flags;
}

void tick_wheel_and_game_audio(double dt, bool in_veh, Entity ped, Entity veh) {
    // Install text/meta/song/radio_objects hooks once game image is mapped
    if (g_text_state == 0) {
        if (!fm::adapter::diag_has("no_radio_hooks")) {
            fm::meta_hook_install(&logf);
            fm::radio_objects_install(&logf);
        }
        g_text_state = (!fm::adapter::diag_has("no_text") && fm::text_hook_install(&logf, kTemplateLabel)) ? 1 : 2;
        if (g_text_state == 1 && !fm::adapter::diag_has("no_radio_hooks")) fm::song_hook_install(&logf);
        fm::wheel_set_label(kTemplateLabel);
    }
    static bool g_text_built = false;
    if (g_text_state == 1 || !g_text_built) {
        if (fm::text_hook_have_template()) {
            if (fm::text_hook_build(&logf, "Local Radio")) {
                fm::wheel_set_label(fm::kCustomLabel);
                g_text_built = true;
                g_song_seq = 0;
            }
            g_text_state = 2;
        } else if (g_text_state == 1 && ++g_text_tries > 100) {
            logf("imedia: text template fallback active; proceeding with wheel inject (will retry label)");
            g_text_state = 2;
        }
    }

    // Update wheel station name (active source), song title / artist lines, and album artwork
    if (g_text_state == 2) {
        const int cur_st_lbl = g_radio.station_index();
        const int brand_lbl = g_stream_brand_kind.load();
        const char* src_label = "Local Radio";
        if (cur_st_lbl == g_soundcloud_station_idx || (cur_st_lbl == g_live_station_idx && brand_lbl == 3))
            src_label = "SoundCloud";
        else if (cur_st_lbl == g_apple_station_idx || (cur_st_lbl == g_live_station_idx && brand_lbl == 2))
            src_label = "Apple Music";
        else if (cur_st_lbl == g_spotify_station_idx || (cur_st_lbl == g_live_station_idx && brand_lbl == 1))
            src_label = "Spotify";
        else if (cur_st_lbl == g_live_station_idx)
            src_label = "YouTube";
        fm::rbf_phone_set_custom_station_label(src_label);

        static std::string s_last_wheel_src_label;
        static unsigned s_wheel_song_seq = 0;
        const unsigned seq = g_radio.now_playing_seq();
        if (seq != s_wheel_song_seq) {
            s_wheel_song_seq = seq;
            fm::NowPlaying np = g_radio.now_playing();
            const int sm_st = (cur_st_lbl == g_spotify_station_idx)    ? 1
                            : (cur_st_lbl == g_apple_station_idx)      ? 2
                            : (cur_st_lbl == g_soundcloud_station_idx) ? 3 : 0;
            if (sm_st != 0) {
                const auto sp_w = fm::spotify_state();
                if (sp_w.found && sp_w.target == sm_st && !sp_w.title.empty()) {
                    np.title = sp_w.title;
                    np.artist = sp_w.artist;
                    np.text = sp_w.artist.empty() ? sp_w.title : (sp_w.artist + " - " + sp_w.title);
                    if (sp_w.len_s > 0.5) np.len_s = sp_w.len_s;
                }
            }
            if (fm::text_hook_ready()) {
                s_last_wheel_src_label = src_label;
                fm::text_hook_set(s_last_wheel_src_label);
                fm::text_hook_set_song(np.title.empty() ? np.text : np.title, np.artist);
            }
            update_wheel_artwork(np);
        } else if (fm::text_hook_ready() && s_last_wheel_src_label != src_label) {
            s_last_wheel_src_label = src_label;
            fm::text_hook_set(s_last_wheel_src_label);
        }
        const int cur_st = g_radio.station_index();
        const int sm_tgt = (cur_st == g_spotify_station_idx)    ? 1
                         : (cur_st == g_apple_station_idx)      ? 2
                         : (cur_st == g_soundcloud_station_idx) ? 3 : 0;
        if (sm_tgt != 0) {
            const auto sp = fm::spotify_state();
            if (sp.found && sp.target == sm_tgt && !sp.title.empty() && !is_placeholder_meta(sp.artist, sp.title)) {
                std::string sm_key;
                std::vector<uint8_t> sm_bytes;
                unsigned sm_seq = 0;
                if (fm::spotify_thumbnail(sm_key, sm_bytes, &sm_seq) && sm_seq != 0 &&
                    sm_seq != g_last_sm_thumb_seq.load(std::memory_order_relaxed) &&
                    sm_bytes.size() >= 256 && sm_key_matches_title(sm_key, sp.title)) {
                    g_last_sm_thumb_seq.store(sm_seq, std::memory_order_relaxed);
                    if (fm::custom_logo_update_image_bytes(sm_bytes.data(), sm_bytes.size(), true)) {
                        g_thumb_have_art = true;
                        g_thumb_from_smtc = true;
                        logf("logo: synced delayed GSMTC artwork (%zu bytes)", sm_bytes.size());
                    }
                }
            }
        }
    }
    fm::song_hook_report(&logf);

    // Install game_audio XApu IAT hook (so car/world speakers carry our audio)
    if (!g_game_sound && g_game_sound_tries > 0 && (g_game_sound_retry -= dt) <= 0.0) {
        g_game_sound_retry = 1.0;
        --g_game_sound_tries;
        g_game_sound = fm::game_audio_install(&logf, g_dir + L"\\custom-index.lsix");
        if (g_game_sound) {
            g_game_sound_tries = 0;
            g_radio.set_game_feed(true);
            fm::wheel_set_silence(false);
            fm::wheel_set_world_genre("none");
            fm::world_mix_set_policy(&logf, "none", 0, true);
            // Fixed static +6.2 dB loudness match for the game's car/earbuds radio mix (paired with 0.88-knee soft clipper for full max-vol punch!)
            fm::game_feed_set_boost_db(6.2f);
            logf("imedia: game-sound hooked (car/world speaker injection active)");
        } else if (g_game_sound_tries == 0) {
            fm::wheel_set_silence(true);
            fm::wheel_set_world_genre("none");
            fm::world_mix_set_policy(&logf, "none", 0, true);
            logf("imedia: game-sound unavailable, using direct PC audio fallback");
        }
    }

    // Inject "iMedia" station onto the car radio wheel once game_audio probe settles
    if (g_text_state == 2 && g_wheel_fails < 8 && (g_game_sound || g_game_sound_tries == 0)) {
        g_wheel_retry -= dt;
        if (g_wheel_retry <= 0.0) {
            g_wheel_retry = 2.0;
            fm::wheel_set_icon_slot(-1);
            fm::wheel_keep_genre(&logf);
            if (!fm::wheel_custom_on_wheel()) {
                if (fm::wheel_inject(&logf)) {
                    g_wheel_fails = 0;
                    fm::meta_hook_set_custom_settings(fm::wheel_custom_settings());
                } else if (in_veh) {
                    ++g_wheel_fails;
                }
            }
        }
    }

    // Sync station track durations (throttled to 2 Hz instead of 30-60 Hz) & music-only mode so DJs never cut out Custom
    if (g_game_sound) {
        static double s_len_sync_timer = 0.0;
        if ((s_len_sync_timer -= dt) <= 0.0) {
            s_len_sync_timer = 0.5;
            float lens[32] = {};
            const size_t n = std::min<size_t>(fm::game_audio_station_count(), 32);
            for (size_t i = 0; i < n; ++i) {
                lens[i] = fm::adapter::natives::get_radio_track_list_duration(fm::game_audio_station_hash(i));
            }
            fm::game_audio_set_lengths(fm::adapter::natives::get_radio_track_list_duration(fm::kCustomHash), lens, n);
        }
        if ((g_music_only_timer -= dt) <= 0.0) {
            g_music_only_timer = 5.0;
            fm::adapter::natives::set_radio_station_unlocked(fm::kCustomHash, TRUE);
            static bool s_logged_mo = false;
            if (!s_logged_mo) {
                s_logged_mo = true;
                logf("game-sound: Custom set to music-only (no DJ talk segments)");
            }
        }
    }

    // Track current vehicle & world speakers
    if (in_veh && veh.valid()) {
        fm::song_hook_set_player_vehicle(veh.a, veh.b);
        if (fm::wheel_custom_is_current()) fm::song_hook_set_vehicle(veh.a, veh.b);
        else fm::song_hook_set_vehicle(0, 0);
    } else {
        fm::song_hook_set_player_vehicle(0, 0);
        fm::song_hook_set_vehicle(0, 0);
    }
    (void)ped;
}

void script_main() {
    init_bridge();
    init_radio();
    fm::ihack_init(&logf, g_dir);
    fm::ringtone_init(&logf, g_dir);

    ULONGLONG last_ms = GetTickCount64();
    ULONGLONG last_heavy_ms = 0;
    bool ihack_near = false;
    bool prev_ihack_near = false;
    uint64_t ihack_ent_lo = 0, ihack_ent_hi = 0;
    ULONGLONG last_ihack_active_ms = 0;
    bool prev_phone_up_tick = false;
    while (true) {
        const bool ih_now = fm::ihack_is_active();
        const bool ih_hold = fm::ihack_wants_hold_up();
        const bool in_imedia_ui = prev_phone_up_tick && (fm::rbf_phone_is_in_imedia_app() || fm::rbf_phone_wp_page_open());
        if (ih_now || ih_hold) last_ihack_active_ms = GetTickCount64();
        (void)in_imedia_ui;
        (void)last_ihack_active_ms;
        // Always yield 1 game frame (WAIT(0)) so rapid controller button edges (Double D-Pad Right iHack launch,
        // D-Pad Left radio wheel, phone navigation) are sampled on every frame; heavy work is already throttled below.
        WAIT(0);
        ULONGLONG now_ms = GetTickCount64();
        double dt = (now_ms - last_ms) / 1000.0;
        if (dt <= 0.0 || dt > 0.5) dt = 0.05;
        last_ms = now_ms;

        Entity ped = PLAYER::PLAYER_PED_ID();
        if (!ped.valid() || ENTITY::DOES_ENTITY_EXIST(ped) == FALSE) {
            // ViceHook's 20-second GET_GAME_TIMER fallback tick can fire during boot_flow / Story Mode loading screens
            // before any player ped exists: hard-silence custom audio & yield cleanly without calling ped natives on {0, 0}!
            fm::game_audio_set_game_paused(true);
            fm::game_audio_set_custom_playing(false);
            fm::world_mix_set_custom_radio_active(false);
            fm::game_audio_set_wanted_score_suppress(false);
            fm::adapter::rumble_bridge_set_paused(true);
            g_radio.set_playing(false);
            if (g_game_sound) g_radio.set_game_feed(true);
            g_last_audible.store(false, std::memory_order_release);
            prev_phone_up_tick = false;
            continue;
        }
        bool phone_up = PED::IS_PED_RUNNING_MOBILE_PHONE_TASK(ped, FALSE) != FALSE;
        prev_phone_up_tick = phone_up;
        fm::ringtone_tick(phone_up, fm::rbf_phone_rt_screen_open());
        if (phone_up && fm::rbf_phone_is_in_imedia_app()) {
            // Block Right Stick from driving any frontend/phone UI controls in iMedia every frame
            // while keeping INPUT_LOOK_LR / INPUT_LOOK_UD untouched for player camera rotation!
            static constexpr uint32_t kRightStickUiControls[] = {
                0x3D23549Au, // INPUT_FRONTEND_RIGHT_AXIS_X
                0xEB4130DFu, // INPUT_FRONTEND_RIGHT_AXIS_Y
                0x3224BC55u, // INPUT_FRONTEND_SCROLL_AXIS_X
                0x21651AD6u, // INPUT_FRONTEND_SCROLL_AXIS_Y
                0xA6B769E9u, // INPUT_SCRIPT_RIGHT_AXIS_X
                0x27A5EBC0u, // INPUT_SCRIPT_RIGHT_AXIS_Y
                0x7DA48D2Au, // INPUT_FRONTEND_RS
            };
            for (uint32_t ch : kRightStickUiControls) {
                PAD::DISABLE_CONTROL_ACTION(0, ch, TRUE);
                PAD::DISABLE_CONTROL_ACTION(2, ch, TRUE);
            }
        }
        Entity veh{};
        if (ped.valid()) veh = PED::GET_VEHICLE_PED_IS_USING(ped, FALSE);
        bool in_veh = veh.valid() || (PED::IS_PED_IN_ANY_VEHICLE(ped, FALSE, FALSE, FALSE) != FALSE);
        Entity entering_veh = (!in_veh && ped.valid()) ? PED::GET_VEHICLE_PED_IS_USING(ped, TRUE) : Entity{};

        uint16_t ihack_btns = 0;
        uint8_t ihack_lt = 0, ihack_rt = 0;
        read_pad_state(ihack_btns, ihack_lt, ihack_rt);
        if (!phone_up && ((ihack_btns & 0x0004u) != 0)) {
            g_dpad_radio_wheel_active = true;
        }
        // Reclaim OS foreground focus for vodka.exe's sgaWindowClass when the player actively uses the controller while
        // a background launcher / media helper (vodka-launcher, AppleMusic, SoundCloud, Spotify, rundll32) holds foreground:
        // Windows 11 WGI (IGamepad::put_Vibration in SDL3.dll) silently drops 100% of native & custom controller rumble when unfocused!
        {
            static uint16_t s_prev_fg_btns = 0;
            static ULONGLONG s_last_fg_check_ms = 0;
            const bool pad_active = ((ihack_btns & ~s_prev_fg_btns) != 0) || ihack_lt > 64 || ihack_rt > 64;
            s_prev_fg_btns = ihack_btns;
            if (pad_active && (now_ms - s_last_fg_check_ms) >= 450ULL) {
                s_last_fg_check_ms = now_ms;
                const DWORD our_pid = GetCurrentProcessId();
                const HWND fg = GetForegroundWindow();
                DWORD fg_pid = 0;
                const DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, &fg_pid) : 0;
                if (fg_pid != our_pid) {
                    bool reclaim_ok = (fg == nullptr);
                    if (!reclaim_ok && fg_pid != 0) {
                        wchar_t fg_path[MAX_PATH] = {};
                        if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, fg_pid)) {
                            DWORD plen = MAX_PATH;
                            QueryFullProcessImageNameW(hp, 0, fg_path, &plen);
                            CloseHandle(hp);
                        }
                        const wchar_t* base_exe = wcsrchr(fg_path, L'\\');
                        base_exe = base_exe ? (base_exe + 1) : fg_path;
                        if (!_wcsicmp(base_exe, L"vodka-launcher.exe") ||
                            !_wcsicmp(base_exe, L"AppleMusic.exe") ||
                            !_wcsicmp(base_exe, L"AMPLibraryAgent.exe") ||
                            !_wcsicmp(base_exe, L"iTunes.exe") ||
                            !_wcsicmp(base_exe, L"soundcouch.exe") ||
                            !_wcsicmp(base_exe, L"SoundCloud.exe") ||
                            !_wcsicmp(base_exe, L"Spotify.exe") ||
                            !_wcsicmp(base_exe, L"SpotifyLauncher.exe") ||
                            !_wcsicmp(base_exe, L"SpotifyXboxGamebarWebView.exe") ||
                            !_wcsicmp(base_exe, L"rundll32.exe")) {
                            reclaim_ok = true;
                        }
                    }
                    if (reclaim_ok) {
                        struct FindGameHwndCtx { DWORD pid; HWND hwnd; } fctx{our_pid, nullptr};
                        EnumWindows([](HWND h, LPARAM lp) -> BOOL {
                            if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
                            auto* c = reinterpret_cast<FindGameHwndCtx*>(lp);
                            DWORD wp = 0;
                            GetWindowThreadProcessId(h, &wp);
                            if (wp != c->pid) return TRUE;
                            wchar_t cls[64] = {};
                            GetClassNameW(h, cls, 63);
                            if (_wcsicmp(cls, L"sgaWindowClass") == 0) {
                                c->hwnd = h;
                                return FALSE;
                            }
                            RECT rc{};
                            if (!c->hwnd && GetWindowRect(h, &rc) && (rc.right - rc.left) >= 640 && (rc.bottom - rc.top) >= 480) {
                                c->hwnd = h;
                            }
                            return TRUE;
                        }, reinterpret_cast<LPARAM>(&fctx));
                        if (fctx.hwnd) {
                            const DWORD cur_tid = GetCurrentThreadId();
                            bool attached = false;
                            if (fg_tid != 0 && fg_tid != cur_tid) {
                                attached = (AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE);
                            }
                            SetForegroundWindow(fctx.hwnd);
                            if (attached) {
                                AttachThreadInput(cur_tid, fg_tid, FALSE);
                            }
                            logf("imedia: reclaimed foreground focus onto game window for WGI controller vibration");
                        }
                    }
                }
            }
        }
        const bool block_ihack_quick = fm::rbf_phone_is_ui_open() ||
            (g_bridge && g_bridge->phone_theme_idx != 0xFFFFFFFFu && (g_bridge->phone_theme_idx & 0x100u) != 0);
        static const bool s_no_ihack_tick = fm::adapter::diag_has("no_ihack_tick");
        ihack_near = s_no_ihack_tick ? false : fm::ihack_tick(fm::adapter::game_base_addr(),
                                    ped, in_veh, phone_up, block_ihack_quick,
                                    ihack_btns, dt, &ihack_ent_lo, &ihack_ent_hi);
        const bool game_ui_paused = fm::ihack_is_game_paused();
        // Mute music cleanly during death/respawn, arrests, loading screens, screen fades, character switches,
        // and scripted non-gameplay cutscenes (while allowing phone/camera and cinematic driving/idle cameras).
        const int player_idx_now = PLAYER::GET_PLAYER_INDEX();
        const bool player_dead_or_arrested =
            (ENTITY::IS_ENTITY_DEAD(ped) != FALSE) ||
            (PED::IS_PED_DEAD_OR_DYING(ped, TRUE) != FALSE) ||
            (PED::IS_PED_FATALLY_INJURED(ped) != FALSE) ||
            (PLAYER::IS_PLAYER_DEAD(player_idx_now) != FALSE) ||
            (PLAYER::IS_PLAYER_BEING_ARRESTED(ped, TRUE) != FALSE) ||
            (PLAYER::IS_PLAYER_BEING_ARRESTED_C7F3() != FALSE);
        const bool screen_load_or_fade =
            (DLC::GET_IS_LOADING_SCREEN_ACTIVE() != FALSE) ||
            (CAM::IS_SCREEN_FADED_OUT() != FALSE) ||
            (CAM::IS_SCREEN_FADING_OUT() != FALSE) ||
            (CAM::IS_SCREEN_FADING_IN() != FALSE) ||
            (STREAMING::IS_PLAYER_SWITCH_IN_PROGRESS() != FALSE);
        const bool non_gameplay_cam_raw =
            !phone_up &&
            (CAM::IS_GAMEPLAY_CAM_RENDERING() == FALSE) &&
            (CAM::IS_CINEMATIC_CAM_RENDERING() == FALSE) &&
            (CAM::IS_CINEMATIC_FIRST_PERSON_VEHICLE_INTERIOR_CAM_RENDERING() == FALSE) &&
            (CAM::IS_CINEMATIC_IDLE_CAM_RENDERING() == FALSE);
        static ULONGLONG s_script_cam_since_ms = 0;
        if (non_gameplay_cam_raw) {
            if (s_script_cam_since_ms == 0) s_script_cam_since_ms = now_ms;
        } else {
            s_script_cam_since_ms = 0;
        }
        const bool scripted_scene_cam = non_gameplay_cam_raw && (now_ms - s_script_cam_since_ms) >= 120ULL;
        static ULONGLONG s_scene_mute_hold_until_ms = 0;
        if (player_dead_or_arrested || screen_load_or_fade) {
            s_scene_mute_hold_until_ms = now_ms + 350ULL;
            if (player_dead_or_arrested) {
                g_custom_veh_parked_on = false;
            }
        }
        const bool scene_muted = player_dead_or_arrested || screen_load_or_fade || scripted_scene_cam ||
                                 (now_ms < s_scene_mute_hold_until_ms);
        const bool audio_suspended = game_ui_paused || scene_muted;
        fm::game_audio_set_game_paused(audio_suspended);
        fm::adapter::rumble_bridge_set_paused(audio_suspended);
        if (!game_ui_paused) {
            g_radio.heartbeat();
        }
        if (!audio_suspended) {
            fm::game_audio_heartbeat();
            // Drive native game dual-motor controller bass/kick vibration (0x02234860) from live iMedia custom music,
            // attenuated naturally by 3D distance when standing/walking outside a parked car or hijacked world speaker!
            static ULONGLONG s_last_bass_haptic_ms = 0;
            if (g_last_audible.load(std::memory_order_relaxed) && !g_user_paused.load(std::memory_order_relaxed) &&
                (now_ms - s_last_bass_haptic_ms) >= 28ULL) {
                const float spatial_scale = std::clamp(g_bass_haptic_spatial_scale.load(std::memory_order_relaxed), 0.0f, 1.0f);
                const float bass_strength = fm::game_audio_poll_bass_rumble() * spatial_scale;
                if (bass_strength >= 0.045f) {
                    s_last_bass_haptic_ms = now_ms;
                    fm::adapter::shake_pad_from_audio_safe(30, bass_strength);
                }
            }
        }
        if (g_bridge) {
            if (fm::ihack_wants_hold_up()) {
                g_bridge->native_ui_prefs |= 0x4000u;
            } else {
                g_bridge->native_ui_prefs &= ~0x4000u;
            }
        }
        // Drive INPUT_PHONE via keyboard Up arrow (SendInput) while iHack quick launch needs the
        // 3rd-person handheld WAiNK raised: a scripted INPUT_PHONE only taps, whereas handheld WAiNK needs a real HOLD.
        {
            static bool s_kb_up_held = false;
            bool want_up = fm::ihack_wants_hold_up();
            if (want_up && !s_kb_up_held) {
                DWORD fg_pid = 0;
                GetWindowThreadProcessId(GetForegroundWindow(), &fg_pid);
                if (fg_pid != GetCurrentProcessId()) {
                    logf("ihack: virtual keyboard Up - foreground pid %lu != game pid %lu (sending anyway)",
                         static_cast<unsigned long>(fg_pid), static_cast<unsigned long>(GetCurrentProcessId()));
                }
            }
            if (want_up != s_kb_up_held) {
                INPUT in{};
                in.type = INPUT_KEYBOARD;
                in.ki.wVk = VK_UP;
                in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(VK_UP, MAPVK_VK_TO_VSC));
                in.ki.dwFlags = KEYEVENTF_EXTENDEDKEY | (want_up ? 0u : KEYEVENTF_KEYUP);
                const UINT sent = SendInput(1, &in, sizeof(in));
                s_kb_up_held = want_up;
                logf("ihack: virtual keyboard Up %s (sent=%u)", want_up ? "DOWN" : "UP", sent);
            }
        }

        const ULONGLONG heavy_interval_ms = (phone_up || g_last_audible.load(std::memory_order_relaxed)) ? 16ULL : 33ULL;
        if (last_heavy_ms != 0 && (now_ms - last_heavy_ms) < heavy_interval_ms) {
            continue;
        }
        const double heavy_dt = last_heavy_ms ? std::clamp((now_ms - last_heavy_ms) / 1000.0, 0.01, 0.5) : dt;
        last_heavy_ms = now_ms;
        dt = heavy_dt;

        int hr = CLOCK::GET_CLOCK_HOURS();
        int mn = CLOCK::GET_CLOCK_MINUTES();

        process_bridge_commands();
        {
            char wp_msg[256]{};
            (void)fm::custom_logo_poll_wp_notify(wp_msg, sizeof(wp_msg));
        }
        if (g_live_ready_kick.exchange(false)) {
            g_user_paused = false;
            g_radio.set_playing(!audio_suspended && g_last_audible.load(std::memory_order_acquire));
            if (can_control_playback()) fm::wheel_select_custom();
            if (g_game_sound) {
                fm::game_feed_flush();
                fm::game_audio_bump_transition();
            }
        }
        if (g_force_tune_veh.exchange(false)) {
            if (in_veh && veh.valid()) pretune_vehicle_custom_instant(veh);
            if (in_veh) fm::wheel_select_custom();
        }
        if (!game_ui_paused) {
            g_radio.heartbeat();
        }
        if (!audio_suspended) {
            fm::game_audio_heartbeat();
        }

        tick_wheel_and_game_audio(dt, in_veh, ped, veh);

        const bool wheel_cur = fm::wheel_custom_is_current();
        const int st_idx = AUDIO::GET_PLAYER_RADIO_STATION_INDEX();
        if (wheel_cur && st_idx >= 0 && st_idx < 250) {
            g_saw_valid_custom_idx = true;
        }
        const bool prev_wheel_cur = g_last_wheel_cur;
        const bool prev_in_veh = g_last_in_veh.load(std::memory_order_relaxed);
        const int prev_st_idx = g_last_st_idx;
        if (wheel_cur != g_last_wheel_cur || st_idx != g_last_st_idx || in_veh != prev_in_veh) {
            g_last_wheel_cur = wheel_cur;
            g_last_st_idx = st_idx;
            g_last_in_veh.store(in_veh, std::memory_order_release);
            if (g_game_sound && ((wheel_cur != prev_wheel_cur) || (in_veh != prev_in_veh))) {
                fm::game_audio_bump_transition();
            }
            if ((wheel_cur && !prev_wheel_cur && st_idx >= 0 && st_idx < 250) ||
                (in_veh && !prev_in_veh && wheel_cur && st_idx < 250) ||
                (in_veh && wheel_cur && prev_st_idx >= 250 && st_idx >= 0 && st_idx < 250)) {
                g_user_paused = false;
            }
            logf("imedia: in_veh=%d wheel_cur=%d st_idx=%d paused=%d",
                 in_veh ? 1 : 0, wheel_cur ? 1 : 0, st_idx, g_user_paused.load() ? 1 : 0);
        }

        const bool earbuds_on = g_always_play.load();
        const bool prev_earbuds_on = g_last_earbuds_on;
        g_last_earbuds_on = earbuds_on;
        static Entity s_prev_ped{0, 0};
        const bool ped_changed = (ped.a != s_prev_ped.a || ped.b != s_prev_ped.b);
        s_prev_ped = ped;
        // Keep Custom station in music-only mode so Back Country DJ / "This is Back Country Radio" IDs NEVER play!
        static bool s_music_only_set = false;
        if (!s_music_only_set && fm::wheel_custom_on_wheel()) {
            s_music_only_set = true;
            fm::adapter::natives::set_radio_station_unlocked(fm::kCustomHash, TRUE);
            logf("custom-radio: enabled MUSIC_ONLY on Local Radio (silences Back Country DJ/IDs)");
        }
        static ULONGLONG s_last_in_veh_ms = 0;
        if (in_veh) s_last_in_veh_ms = now_ms;
        const bool just_left_veh = (s_last_in_veh_ms != 0 && (now_ms - s_last_in_veh_ms) < 1200ULL);
        const bool earbuds_in_game = !in_veh && !prev_in_veh && !just_left_veh && (st_idx >= 0 && st_idx < 250);
        const bool prev_earbuds_in_game = !prev_in_veh && (prev_st_idx >= 0 && prev_st_idx < 250);
        static int g_earbuds_tune_attempts = 0;
        static ULONGLONG g_earbuds_tune_next_ms = 0;
        if (!in_veh && fm::wheel_custom_on_wheel() &&
            ((earbuds_in_game && (!prev_earbuds_in_game || ped_changed)) || (earbuds_on && !prev_earbuds_on))) {
            fm::wheel_select_custom();
            g_user_paused = false;
            g_earbuds_tune_attempts = 28;
            g_earbuds_tune_next_ms = now_ms + 90;
            if (g_game_sound) fm::game_audio_bump_transition();
            logf("imedia: headphones/earbuds put on -> auto-tuning to Local Radio");
        }
        if (g_earbuds_tune_attempts > 0) {
            if (in_veh || !fm::wheel_custom_on_wheel() || st_idx >= 250) {
                g_earbuds_tune_attempts = 0;
            } else if (fm::wheel_custom_is_current()) {
                g_earbuds_tune_attempts = 0;
                if (g_game_sound) fm::game_audio_bump_transition();
                logf("imedia: headphones/earbuds tuned to Local Radio (st_idx=%d)", st_idx);
            } else if (earbuds_in_game || earbuds_on) {
                fm::wheel_select_custom();
                if (now_ms >= g_earbuds_tune_next_ms) {
                    if (g_earbuds_tune_attempts <= 26) {
                        fm::adapter::natives::skip_radio_forward();
                    }
                    g_earbuds_tune_next_ms = now_ms + 80;
                    --g_earbuds_tune_attempts;
                }
            }
        }
        // Seamless car-entry handoff: pre-tune the vehicle's audio entity to Local Radio the instant the player
        // grabs the door handle (GET_VEHICLE_PED_IS_USING(ped, TRUE)) and keep custom playback latched across the
        // 1.5s car-radio boot window (st_idx 255 -> native station -> Local Radio) so ZERO native radio cuts in!
        static ULONGLONG s_car_entry_guard_until_ms = 0;
        static Entity s_last_entering_veh{};
        const bool reentering_custom_veh = g_custom_veh.valid() &&
            ((entering_veh.valid() && entering_veh.a == g_custom_veh.a && entering_veh.b == g_custom_veh.b) ||
             (in_veh && veh.valid() && veh.a == g_custom_veh.a && veh.b == g_custom_veh.b));
        const bool want_seamless_car_radio =
            !g_user_paused.load() && fm::wheel_custom_on_wheel() &&
            (reentering_custom_veh || g_last_audible || earbuds_on || g_saw_valid_custom_idx || g_radio.is_playing());
        if (want_seamless_car_radio) {
            if (entering_veh.valid()) {
                const bool new_enter = (entering_veh.a != s_last_entering_veh.a || entering_veh.b != s_last_entering_veh.b);
                s_last_entering_veh = entering_veh;
                s_car_entry_guard_until_ms = now_ms + 1800ULL;
                if (new_enter || entity_station_hash(entering_veh) != fm::kCustomHash) {
                    pretune_vehicle_custom_instant(entering_veh);
                    if (g_game_sound && new_enter) fm::game_audio_bump_transition();
                }
            } else if (in_veh && !prev_in_veh) {
                s_car_entry_guard_until_ms = now_ms + 1800ULL;
                if (veh.valid()) pretune_vehicle_custom_instant(veh);
                fm::wheel_select_custom();
                if (g_game_sound) fm::game_audio_bump_transition();
            }
        }
        if (!entering_veh.valid() && !in_veh) {
            s_last_entering_veh = {};
        }
        if (in_veh && now_ms < s_car_entry_guard_until_ms && !g_user_paused.load() && fm::wheel_custom_on_wheel()) {
            if (!fm::wheel_custom_is_current()) {
                if (veh.valid()) pretune_vehicle_custom_instant(veh);
                fm::wheel_select_custom();
            }
        }

        const bool wheel_cur_now = fm::wheel_custom_is_current();
        const bool car_entry_latch = (in_veh || entering_veh.valid()) &&
            (now_ms < s_car_entry_guard_until_ms) && !g_user_paused.load() && fm::wheel_custom_on_wheel();
        const bool player_radio_off = !car_entry_latch && ((st_idx >= 250) || (in_veh && g_saw_valid_custom_idx && st_idx < 0));
        const bool player_wheel_custom = wheel_cur_now && !player_radio_off;
        const bool exiting_custom_car = in_veh && g_custom_veh.valid() && veh.valid() &&
            veh.a == g_custom_veh.a && veh.b == g_custom_veh.b &&
            g_custom_st_idx >= 0 && st_idx == g_custom_st_idx && !player_radio_off;
        const bool in_car_custom = (in_veh && (player_wheel_custom || exiting_custom_car)) || car_entry_latch;
        const bool in_earbuds_game = !in_veh && wheel_cur_now &&
            ((st_idx >= 0 && st_idx < 250) || earbuds_on || fm::game_audio_custom_stream_recent(2000));

        static ULONGLONG s_last_in_car_pretune_ms = 0;
        if (in_car_custom && veh.valid()) {
            const bool veh_changed = (!g_custom_veh.valid() || veh.a != g_custom_veh.a || veh.b != g_custom_veh.b);
            g_custom_veh = veh;
            g_custom_veh_parked_on = true;
            g_veh_leave_grace = 0.65;
            if (st_idx >= 0 && st_idx < 250) g_custom_st_idx = st_idx;
            // Authoritatively bind Local Radio into [audVehicleAudioEntity + 0x290] whenever the player selects
            // Local Radio on the wheel or enters/spawns a car so walking far away NEVER reverts to a native station!
            if (veh_changed || ((now_ms - s_last_in_car_pretune_ms) >= 1200ULL && entity_station_hash(veh) != fm::kCustomHash)) {
                s_last_in_car_pretune_ms = now_ms;
                pretune_vehicle_custom_instant(veh);
            }
        } else if (in_veh && veh.valid() && now_ms >= s_car_entry_guard_until_ms &&
                   (veh.a != g_custom_veh.a || veh.b != g_custom_veh.b ||
                    player_radio_off ||
                    (!wheel_cur && st_idx >= 0 && st_idx < 250 && st_idx != g_custom_st_idx))) {
            g_custom_veh = {};
            g_custom_veh_parked_on = false;
            g_veh_leave_grace = 0.0;
        }

        bool out_car_custom = false;
        float out_car_dist = 9999.0f;
        static float s_prev_out_car_dist = 9999.0f;
        static ULONGLONG s_last_parked_retune_ms = 0;
        if (!in_veh && g_custom_veh.valid()) {
            const bool exists = ENTITY::DOES_ENTITY_EXIST(g_custom_veh) != FALSE;
            if (!exists) {
                g_custom_veh = {};
                g_custom_veh_parked_on = false;
                g_veh_leave_grace = 0.0;
                s_prev_out_car_dist = 9999.0f;
            } else {
                if (ped.valid()) {
                    Vector3 ppos = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
                    Vector3 cpos = ENTITY::GET_ENTITY_COORDS(g_custom_veh, TRUE);
                    const float dx = ppos.x - cpos.x, dy = ppos.y - cpos.y, dz = ppos.z - cpos.z;
                    out_car_dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                }
                const uint32_t veh_st = entity_station_hash(g_custom_veh);
                // When a hijacked world speaker / NPC car is playing (ihack_near), never mistake its XApu audio for
                // the player's own parked car (which may have its radio turned off), otherwise song_hook / reverb / haptics misroute!
                const bool car_still_heard = !ihack_near && g_game_sound && fm::game_audio_custom_heard(260);
                // the game's audVehicleAudioEntity carries 3D exterior car stereo out to ~68 m and culls [r_aud + 0x1C0]
                // (making veh_st == 0) beyond ~35-55 m. Never forget g_custom_veh on distance!
                if (veh_st == fm::kCustomHash || (car_still_heard && out_car_dist <= 75.0f)) {
                    g_custom_veh_parked_on = true;
                    g_veh_leave_grace = 0.65;
                } else if (veh_st == 0 && out_car_dist <= 16.0f && !car_still_heard) {
                    // Right next to the car and its radio voice went silent: engine/radio was shut off on exit
                    if (g_veh_leave_grace > 0.0) {
                        g_veh_leave_grace -= dt;
                    } else {
                        g_custom_veh_parked_on = false;
                    }
                } else if (g_custom_veh_parked_on && out_car_dist <= 75.0f) {
                    // If audVehicleAudioEntity re-streamed [r_aud + 0x1C0] onto a native game station as we walked
                    // away or walked back into range, snap it immediately back onto Local Radio!
                    const bool reentered_range = (s_prev_out_car_dist > 60.0f && out_car_dist <= 60.0f);
                    const bool drifted_station = (veh_st != 0 && veh_st != fm::kCustomHash);
                    if ((drifted_station || reentered_range) && (now_ms - s_last_parked_retune_ms) >= 400ULL) {
                        s_last_parked_retune_ms = now_ms;
                        pretune_vehicle_custom_instant(g_custom_veh);
                        if (drifted_station) {
                            logf("imedia: re-locked parked vehicle radio (0x%08X -> Local Radio, dist=%.1fm)",
                                 veh_st, double(out_car_dist));
                        }
                    }
                }
                s_prev_out_car_dist = out_car_dist;
                if (!in_earbuds_game && g_custom_veh_parked_on && (out_car_dist <= 72.0f || car_still_heard)) {
                    out_car_custom = true;
                }
            }
        } else {
            s_prev_out_car_dist = in_veh ? 0.0f : 9999.0f;
        }
        const bool paused = g_user_paused.load();

        // Game-sound injection covers: sitting in car on Local Radio, standing near parked running car
        // on Local Radio (double-tap Y), OR wearing in-game Earbuds/Headphones tuned to Local Radio.
        // Kerosene's force-earbuds toggle (`earbuds_on`) uses PC audio ONLY when none of those game streams are active.
        const bool game_custom_on = in_car_custom || out_car_custom || in_earbuds_game || ihack_near;
        if (g_game_sound) {
            if (game_custom_on && !g_last_game_custom_on) {
                fm::game_audio_bump_transition();
            }
            if (ihack_near && !prev_ihack_near && !audio_suspended) {
                const bool already_playing = g_radio.is_playing();
                g_user_paused = false;
                g_radio.set_playing(true);
                const int cur_st = g_radio.station_index();
                if (cur_st == g_spotify_station_idx ||
                    cur_st == g_apple_station_idx ||
                    cur_st == g_soundcloud_station_idx) {
                    fm::spotify_resume_explicit();
                }
                if (!already_playing) {
                    fm::game_feed_flush();
                }
                fm::game_audio_bump_transition();
            }
            fm::game_audio_set_volume(float(g_radio.volume()) / 100.0f);
            fm::game_audio_set_ihack_near(ihack_near);
            const bool custom_audio_active = game_custom_on && !audio_suspended;
            fm::game_audio_set_custom_playing(custom_audio_active);
            const bool custom_music_persist = custom_audio_active && !paused;
            fm::world_mix_set_custom_radio_active(custom_music_persist);
            const bool wanted_or_score =
                (ped.valid() && PLAYER::GET_PLAYER_WANTED_LEVEL(ped) > 0) ||
                (AUDIO::AUDIO_IS_MUSIC_PLAYING() != FALSE);
            fm::game_audio_set_wanted_score_suppress(custom_music_persist && wanted_or_score);
            {
                // Auto speaker & reverb profile follows the actual speaker system playing:
                // dry in your car / earbuds, large PA + subwoofers for 4+ speaker clubs/bars, medium ceiling speakers
                // for 1..3 speaker stores/diners, car woofer profile for parked/hijacked cars, small cone for radio props.
                fm::AudioRoom room = fm::kRoomDry;
                if (in_car_custom || in_earbuds_game) {
                    room = fm::kRoomDry;
                } else if (ihack_near) {
                    const int spk_prof = fm::ihack_active_speaker_profile();
                    if (spk_prof == 4) room = fm::kRoomLarge;
                    else if (spk_prof == 3) room = fm::kRoomMedium;
                    else if (spk_prof == 2) room = fm::kRoomCarOut;
                    else room = fm::kRoomSmall;
                } else if (out_car_custom) {
                    room = fm::kRoomCarOut;
                }
                fm::audio_fx_set_room(room);
            }
            // Do NOT call AUDIO::SKIP_RADIO_FORWARD on DJ cut-ins: skipping forces the game to fade
            // out the music stream and play a fresh "This is Back Country Radio" station ident.
            (void)fm::game_audio_dj_cutin_detected();
        }
        g_last_game_custom_on = game_custom_on;
        prev_ihack_near = ihack_near;
        if (out_car_custom) {
            fm::song_hook_set_vehicle(g_custom_veh.a, g_custom_veh.b);
        } else if (ihack_near && (ihack_ent_lo || ihack_ent_hi)) {
            fm::song_hook_set_vehicle(ihack_ent_lo, ihack_ent_hi);
        }
        if (!in_veh && !wheel_cur_now && !g_user_paused.load() && earbuds_on && fm::wheel_custom_on_wheel()) {
            fm::wheel_select_custom();
        }
        if (in_veh && !prev_in_veh && !g_user_paused.load() && !wheel_cur_now && !player_radio_off && fm::wheel_custom_on_wheel()) {
            fm::wheel_select_custom();
        }
        const bool allow_pc_fallback = !audio_suspended && earbuds_on && !game_custom_on;
        g_last_pc_fallback = allow_pc_fallback;
        const bool audible = !audio_suspended && (game_custom_on || allow_pc_fallback);
        g_last_audible.store(audible, std::memory_order_release);
        {
            // Compute physically smooth 3D distance attenuation for controller bass/kick vibration:
            // 100% inside vehicle cabin or wearing earbuds; smooth inverse-distance rolloff outside parked cars & speakers.
            float haptic_scale = 0.0f;
            if (in_car_custom || in_earbuds_game || allow_pc_fallback) {
                haptic_scale = 1.0f;
            } else {
                if (out_car_custom && out_car_dist < 28.0f) {
                    if (out_car_dist <= 2.2f) {
                        haptic_scale = 1.0f;
                    } else {
                        const float ex = out_car_dist - 2.2f;
                        const float inv = 1.0f / (1.0f + 0.24f * ex + 0.042f * ex * ex);
                        const float fade = std::clamp((28.0f - out_car_dist) / 6.0f, 0.0f, 1.0f);
                        haptic_scale = (std::max)(haptic_scale, inv * fade);
                    }
                }
                if (ihack_near) {
                    const int spk_prof = fm::ihack_active_speaker_profile();
                    const float spk_dist = fm::ihack_active_speaker_distance();
                    float full_r = 2.2f, max_r = 26.0f, cap = 1.0f, k1 = 0.24f, k2 = 0.040f;
                    if (spk_prof == 4) {        // Large club/bar PA subwoofers
                        full_r = 5.0f; max_r = 36.0f; cap = 1.0f; k1 = 0.14f; k2 = 0.018f;
                    } else if (spk_prof <= 1) { // Small tabletop boombox / radio prop
                        full_r = 1.4f; max_r = 12.5f; cap = 0.58f; k1 = 0.36f; k2 = 0.085f;
                    }
                    if (spk_dist < max_r) {
                        float s_gain = cap;
                        if (spk_dist > full_r) {
                            const float ex = spk_dist - full_r;
                            const float inv = 1.0f / (1.0f + k1 * ex + k2 * ex * ex);
                            const float fade = std::clamp((max_r - spk_dist) / (std::max)(3.0f, max_r * 0.22f), 0.0f, 1.0f);
                            s_gain = cap * inv * fade;
                        }
                        haptic_scale = (std::max)(haptic_scale, s_gain);
                    }
                }
            }
            g_bass_haptic_spatial_scale.store(std::clamp(haptic_scale, 0.0f, 1.0f), std::memory_order_relaxed);
        }

        // When game_sound is hooked, keep g_radio running (into silent XApu ring if not audible)
        // so pasted/queued tracks immediately display title, art, and live progress even before
        // connecting earbuds or entering a car on Local Radio.
        const int cur_st_idx = g_radio.station_index();
        const bool is_live_media = (cur_st_idx == g_spotify_station_idx ||
                                    cur_st_idx == g_apple_station_idx ||
                                    cur_st_idx == g_soundcloud_station_idx);
        const int cur_live_media_tgt = (cur_st_idx == g_spotify_station_idx)    ? 1
                                     : (cur_st_idx == g_apple_station_idx)      ? 2
                                     : (cur_st_idx == g_soundcloud_station_idx) ? 3 : 0;
        // Keep external desktop players pre-clamped whenever the game game_sound is active (!allow_pc_fallback)
        // so track skips while out of car / no earbuds never burst out of desktop speakers before auto-pausing.
        g_radio.set_game_feed(g_game_sound && !allow_pc_fallback);

        // Debounce brief inaudible glitches (e.g. 69 ms car-reentry radio boot where st_idx==255)
        // so we don't fire a spurious async GSMTC Pause right before Play.
        static ULONGLONG s_inaudible_since_ms = 0;
        static ULONGLONG s_car_enter_until_ms = 0;
        static ULONGLONG s_last_car_resume_ms = 0;
        static bool s_prev_debounced_audible = false;
        if (in_veh && !prev_in_veh) s_car_enter_until_ms = now_ms + 1200ULL;
        const bool raw_audible = game_custom_on || (earbuds_on && !game_custom_on);
        bool debounced_audible = raw_audible;
        if (raw_audible) {
            s_inaudible_since_ms = 0;
        } else if (in_veh && is_live_media && !paused) {
            // Only debounce brief 69 ms radio-wheel boot glitches while sitting IN a vehicle;
            // stepping out of a car (!in_veh) pauses external players immediately!
            if (s_inaudible_since_ms == 0) s_inaudible_since_ms = now_ms;
            if ((now_ms - s_inaudible_since_ms) < 450ULL) debounced_audible = true;
        } else {
            s_inaudible_since_ms = 0;
        }
        if (!audio_suspended && s_prev_debounced_audible && !debounced_audible && is_live_media) {
            // Turning off the car radio / leaving range pauses the external player once cleanly, without fighting later manual Play!
            fm::spotify_pause_explicit();
        }
        if (!audio_suspended) {
            s_prev_debounced_audible = debounced_audible;
        }

        fm::SpotifyState sp_live{};
        bool have_sp_live = false;
        if (is_live_media) {
            sp_live = fm::spotify_state();
            have_sp_live = sp_live.found && (sp_live.target == cur_live_media_tgt);
        }
        static bool s_prev_audio_suspended = false;
        static bool s_ext_playing_before_suspend = false;
        if (!s_prev_audio_suspended && audio_suspended) {
            if (g_game_sound) fm::game_feed_flush();
            if (is_live_media) {
                s_ext_playing_before_suspend = !paused && debounced_audible && (!have_sp_live || sp_live.playing);
                if (s_ext_playing_before_suspend) fm::spotify_pause_explicit();
            } else {
                s_ext_playing_before_suspend = false;
            }
        } else if (s_prev_audio_suspended && !audio_suspended) {
            if (g_game_sound) fm::game_feed_flush();
            if (is_live_media && s_ext_playing_before_suspend && !paused && debounced_audible) {
                fm::spotify_resume_explicit();
            }
            s_ext_playing_before_suspend = false;
            s_prev_debounced_audible = debounced_audible;
        }
        s_prev_audio_suspended = audio_suspended;

        static bool s_prev_audible_resume = false;
        const bool should_play = !audio_suspended && !paused && debounced_audible;
        g_radio.set_playing(should_play);
        bool disp_playing = should_play;
        if (is_live_media) {
            if (have_sp_live && debounced_audible && !audio_suspended) {
                const bool resume_pend = now_ms < g_live_resume_pending_until_ms.load(std::memory_order_acquire);
                if (sp_live.playing && resume_pend) {
                    g_live_resume_pending_until_ms.store(0, std::memory_order_release);
                }
                disp_playing = (sp_live.playing || resume_pend) && !paused;
                if (audible && !paused && !sp_live.playing &&
                    (now_ms <= s_car_enter_until_ms || !s_prev_audible_resume) &&
                    (now_ms - s_last_car_resume_ms) >= 500ULL) {
                    s_last_car_resume_ms = now_ms;
                    fm::spotify_resume_explicit();
                }
            } else {
                disp_playing = false;
            }
        }
        if (!audio_suspended) s_prev_audible_resume = audible;

        if (g_game_sound && (g_stats_timer -= dt) <= 0.0) {
            g_stats_timer = 10.0;
            if (game_custom_on) {
                long long rep = 0, mis = 0;
                fm::game_audio_stats(&rep, &mis);
                logf("imedia: game-sound stats replaced=%lld missed=%lld written=%llu",
                     rep, mis, fm::game_audio_written_frames());
            }
        }

        if (!g_loading_live.load()) {
            auto sp = fm::spotify_state();
            static unsigned s_last_sp_song_id = 0;
            static bool s_last_sp_playing = false;
            static unsigned s_last_passive_seq = 0;
            static bool s_passive_primed = false;

            if (is_live_media) {
                static ULONGLONG s_paused_since_ms = 0;
                static int s_prev_sp_tgt = 0;
                static double s_prev_sp_pos_s = 0.0;
                static double s_prev_sp_len_s = 0.0;
                const bool resumed_after_pause = sp.found && sp.playing && !s_last_sp_playing &&
                                                 s_paused_since_ms != 0 && (now_ms - s_paused_since_ms) >= 350ULL;
                if (sp.found && !sp.playing) {
                    if (s_paused_since_ms == 0) s_paused_since_ms = now_ms;
                } else {
                    s_paused_since_ms = 0;
                }
                if (g_game_sound && resumed_after_pause) {
                    // Flush stale pre-pause frames from g_ring on resume (explicit Next/Prev/Seek already flush at t=0
                    // so we never throw away the first 200ms of a newly-started track when GSMTC updates its title!)
                    fm::game_feed_flush();
                }
                // If the player queued songs into iMedia's Up Next Queue while listening to Spotify, Apple Music, or SoundCloud,
                // hand off automatically into their Up Next Queue the moment the external app's current track finishes naturally!
                bool have_queued_next = false;
                {
                    std::lock_guard<std::mutex> qlk(g_live_meta_mu);
                    have_queued_next = !g_live_queue.empty();
                }
                if (have_queued_next && audible && !g_user_paused.load() &&
                    sp.found && sp.target == s_prev_sp_tgt && s_last_sp_song_id != 0 &&
                    sp.song_id != s_last_sp_song_id && s_prev_sp_len_s > 15.0 &&
                    s_prev_sp_pos_s >= s_prev_sp_len_s - 4.5) {
                    s_last_sp_song_id = sp.song_id;
                    s_prev_sp_pos_s = 0.0;
                    logf("imedia: external track finished -> auto-advancing into Up Next Queue");
                    advance_next_track();
                }
                const bool fresh_track = sp.found && sp.playing && (sp.song_id != s_last_sp_song_id || !s_last_sp_playing);
                s_last_sp_song_id = sp.found ? sp.song_id : 0;
                s_last_sp_playing = sp.found && sp.playing;
                s_prev_sp_tgt = sp.found ? sp.target : 0;
                s_prev_sp_pos_s = sp.found ? sp.pos_s : 0.0;
                s_prev_sp_len_s = sp.found ? sp.len_s : 0.0;
                if (fresh_track && g_user_paused.load() && audible) {
                    g_user_paused = false;
                    g_radio.set_playing(true);
                    if (g_game_sound) fm::game_audio_bump_transition();
                    logf("imedia: resumed in-game routing on %s track pick (%s)",
                         cur_st_idx == g_soundcloud_station_idx ? "SoundCloud"
                             : (cur_st_idx == g_apple_station_idx ? "Apple Music" : "Spotify"),
                         sp.title.c_str());
                }
            } else {
                s_last_sp_song_id = 0;
                s_last_sp_playing = false;
            }

            if (!s_passive_primed) {
                s_passive_primed = true;
                s_last_passive_seq = sp.passive_seq;
            }
            const bool passive_triggered = (sp.passive_target != 0 && sp.passive_seq != s_last_passive_seq);
            s_last_passive_seq = sp.passive_seq;

            int want_media = (sp.found && sp.playing && sp.target >= 1 && sp.target <= 3) ? sp.target : 0;
            if (passive_triggered) want_media = sp.passive_target;

            bool q_nonempty = false;
            {
                std::lock_guard<std::mutex> lk(g_live_meta_mu);
                q_nonempty = !g_live_queue.empty();
            }
            bool live_busy = (cur_st_idx == g_live_station_idx) && (disp_playing || q_nonempty);
            if (want_media != 0 && (passive_triggered || (want_media != g_last_auto_media && !live_busy))) {
                int target_st = (want_media == 3) ? g_soundcloud_station_idx
                              : (want_media == 2) ? g_apple_station_idx
                              : g_spotify_station_idx;
                if (target_st >= 0 && g_radio.station_index() != target_st) {
                    g_stream_brand_kind.store(want_media);
                    while (g_radio.station_index() != target_st && g_radio.station_count() > 1) {
                        g_radio.next_station();
                    }
                    g_user_paused = false;
                    g_radio.set_playing(audible);
                    if (g_game_sound) {
                        fm::game_feed_flush();
                        fm::game_audio_bump_transition();
                    }
                    logf("imedia: auto-switched to %s",
                         want_media == 3 ? "SoundCloud" : (want_media == 2 ? "Apple Music" : "Spotify"));
                }
            }
            g_last_auto_media = want_media;
        }

        if (g_bridge && g_bridge->magic == BRIDGE_MAGIC) {
            g_bridge->phone_is_up = phone_up ? 1u : 0u;
            g_bridge->in_vehicle = in_veh ? 1u : 0u;
            g_bridge->clock_hm = ((uint32_t)(hr & 0xFF) << 8) | (uint32_t)(mn & 0xFF);
            g_bridge->radio_active = (audible ? 1u : 2u) | (g_loading_live.load() ? 0x10u : 0u);
            g_bridge->radio_playing = disp_playing ? 1u : 0u;
            g_bridge->radio_shuffle = g_shuffle.load() ? 1u : 0u;
            g_bridge->radio_volume = (uint32_t)g_radio.volume();

            auto np = g_radio.now_playing();
            if (have_sp_live && !sp_live.title.empty()) {
                np.title = sp_live.title;
                np.artist = sp_live.artist;
                np.text = sp_live.artist.empty() ? sp_live.title : (sp_live.artist + " - " + sp_live.title);
                np.pos_s = sp_live.pos_s;
                if (sp_live.len_s > 0.5) np.len_s = sp_live.len_s;
            }
            std::string title = np.title.empty() ? np.text : np.title;
            std::string artist = np.artist;
            if (!g_loading_live.load() && !is_placeholder_meta(artist, title) && lookup_track_id(np).empty()) {
                const int cst = g_radio.station_index();
                if (cst != g_spotify_station_idx && cst != g_apple_station_idx && cst != g_soundcloud_station_idx) {
                    const std::string prev_a = artist, prev_t = title;
                    apply_resolved_meta(np.artist, np.title, artist, title);
                    if ((artist != prev_a || title != prev_t) && fm::text_hook_ready()) {
                        fm::text_hook_set_song(title, artist);
                    }
                }
            }
            uint32_t pos_ms = (uint32_t)(np.pos_s * 1000.0);
            uint32_t dur_ms = (uint32_t)(np.len_s * 1000.0);
            if (dur_ms == 0 && !title.empty() && !is_placeholder_meta(artist, title)) {
                dur_ms = lookup_resolved_duration(artist, title);
            }
            const bool xapu_carrier_active = g_game_sound && !allow_pc_fallback && fm::game_audio_custom_heard(450);
            if (g_game_sound && !allow_pc_fallback && np.pos_s > 0.0) {
                if (is_live_media) {
                    if (xapu_carrier_active && fm::spotcap_ok() && !fm::spotcap_failed()) {
                        // Subtract exact measured XApu pipeline lag when XApu is actively replacing Custom packets!
                        const uint32_t eff_lag = fm::game_audio_audible_lag_ms();
                        pos_ms = (pos_ms > eff_lag) ? (pos_ms - eff_lag) : 0u;
                    }
                } else if (xapu_carrier_active) {
                    // RadioEngine::now_playing() already subtracted 300 ms from g_written; restore raw written pos
                    // and subtract true audible lag (+45 ms visual onset lead).
                    const uint32_t aud_lag = fm::game_audio_audible_lag_ms();
                    const uint32_t raw_written_ms = pos_ms + 300u;
                    const uint32_t eff_lag = (aud_lag > 45u) ? (aud_lag - 45u) : 0u;
                    pos_ms = (raw_written_ms > eff_lag) ? (raw_written_ms - eff_lag) : 0u;
                }
            }
            // Monotonic high-resolution QPC playhead smoothing so word-by-word lyrics prefill glides cleanly at 60 Hz
            // without SMTC/UIA polling jitter or 50 ms decode-chunk staircase steps.
            {
                static LARGE_INTEGER s_qpc_freq{};
                static LARGE_INTEGER s_qpc_prev{};
                static double s_smooth_ms = 0.0;
                static std::string s_smooth_track;
                static uint32_t s_seen_seek_seq = 0;
                if (s_qpc_freq.QuadPart == 0) QueryPerformanceFrequency(&s_qpc_freq);
                LARGE_INTEGER qnow{};
                QueryPerformanceCounter(&qnow);
                double dt_ms = (s_qpc_prev.QuadPart != 0 && s_qpc_freq.QuadPart > 0)
                    ? (double(qnow.QuadPart - s_qpc_prev.QuadPart) * 1000.0 / double(s_qpc_freq.QuadPart))
                    : 16.6;
                s_qpc_prev = qnow;
                dt_ms = std::clamp(dt_ms, 0.0, 120.0);

                const std::string tkey = artist + "\t" + title;
                const uint32_t cur_seek_seq = g_lyr_seek_seq.load(std::memory_order_acquire);
                const bool recent_seek = (g_last_bridge_seek_ms != 0 && (now_ms - g_last_bridge_seek_ms) < 1600ULL);
                if (tkey != s_smooth_track || g_loading_live.load()) {
                    s_smooth_track = tkey;
                    s_seen_seek_seq = cur_seek_seq;
                    g_seek_latch_until_ms = 0;
                    s_smooth_ms = double(pos_ms);
                } else if (g_seek_latch_until_ms > now_ms && g_seek_latch_base_ms >= 0.0) {
                    // Hold optimistic post-seek playhead seamlessly across async IPC & XApu ring refill so clicking a lyric
                    // NEVER bounces back to the pre-seek line or races ~400ms ahead while XApu rebuffers!
                    const double el_ms = (g_seek_latch_qpc != 0 && s_qpc_freq.QuadPart > 0 && qnow.QuadPart > g_seek_latch_qpc)
                        ? (double(qnow.QuadPart - g_seek_latch_qpc) * 1000.0 / double(s_qpc_freq.QuadPart))
                        : 0.0;
                    const double rebuf_delay_ms = (g_game_sound && !allow_pc_fallback) ? 350.0 : 0.0;
                    const double eff_el_ms = (el_ms > rebuf_delay_ms) ? (el_ms - rebuf_delay_ms) : 0.0;
                    const double latched_ms = g_seek_latch_base_ms + (disp_playing ? eff_el_ms : 0.0);
                    s_seen_seek_seq = cur_seek_seq;
                    if ((now_ms - g_last_bridge_seek_ms) >= 320ULL && std::fabs(double(pos_ms) - latched_ms) <= 220.0) {
                        g_seek_latch_until_ms = 0;
                        s_smooth_ms = double(pos_ms);
                    } else {
                        s_smooth_ms = latched_ms;
                    }
                } else if (cur_seek_seq != s_seen_seek_seq) {
                    s_seen_seek_seq = cur_seek_seq;
                    s_smooth_ms = double(pos_ms);
                } else if (!disp_playing) {
                    s_smooth_ms = double(pos_ms);
                } else {
                    s_smooth_ms += dt_ms;
                    const double diff = double(pos_ms) - s_smooth_ms;
                    const double snap_thresh = recent_seek ? 220.0 : 420.0;
                    if (std::fabs(diff) > snap_thresh) {
                        s_smooth_ms = double(pos_ms);
                    } else {
                        const double alpha = 1.0 - std::exp(-dt_ms / (recent_seek ? 95.0 : 175.0));
                        const double next_ms = s_smooth_ms + diff * alpha;
                        // Keep playhead strictly monotonic for tiny jitter (<90ms), while converging rapidly on real drift
                        if (next_ms >= s_smooth_ms || diff < -90.0) {
                            s_smooth_ms = next_ms;
                        }
                    }
                }
                if (dur_ms > 0 && s_smooth_ms > double(dur_ms)) s_smooth_ms = double(dur_ms);
                if (s_smooth_ms < 0.0) s_smooth_ms = 0.0;
                pos_ms = (uint32_t)(s_smooth_ms + 0.5);
                g_last_published_pos_ms = pos_ms;
            }
            if (g_loading_live.load() || title.empty()) {
                std::lock_guard<std::mutex> lk(g_live_meta_mu);
                title = g_live_meta_title;
                artist = g_live_meta_artist;
                if (g_loading_live.load()) {
                    pos_ms = 0;
                    if (g_live_meta_dur_ms > 0) dur_ms = g_live_meta_dur_ms;
                } else if (dur_ms == 0) {
                    dur_ms = g_live_meta_dur_ms;
                }
            } else if (dur_ms == 0 && cur_st_idx == g_live_station_idx) {
                std::lock_guard<std::mutex> lk(g_live_meta_mu);
                if (title == g_live_meta_title && g_live_meta_dur_ms > 0) {
                    dur_ms = g_live_meta_dur_ms;
                }
            }
            g_bridge->radio_pos_ms = pos_ms;
            g_bridge->radio_dur_ms = dur_ms;
            uint32_t np_seq = g_radio.now_playing_seq();
            static int s_last_logo_src = -1;
            const int cur_logo_src = (cur_st_idx == g_spotify_station_idx)    ? 1
                                   : (cur_st_idx == g_apple_station_idx)      ? 2
                                   : (cur_st_idx == g_soundcloud_station_idx) ? 3
                                   : (cur_st_idx == g_live_station_idx)       ? g_stream_brand_kind.load() : 0;
            static std::string s_last_lyr_key;
            static std::string s_last_art_track_key;
            static uint32_t s_last_lyr_dur = 0;
            const std::string cur_art_track_key = std::to_string(cur_logo_src) + "|" + artist + "\t" + title;
            if (cur_logo_src != s_last_logo_src && !g_loading_live.load()) {
                s_last_logo_src = cur_logo_src;
                s_last_art_track_key = cur_art_track_key;
                g_thumb_gen.fetch_add(1);
                g_thumb_from_smtc = false;
                { std::lock_guard<std::mutex> klk(g_thumb_key_mu); g_last_thumb_key.clear(); }
                { std::lock_guard<std::mutex> rlk(g_resolved_mu); g_resolved_key.clear(); }
                if (title.empty() || is_placeholder_meta(artist, title)) {
                    g_thumb_have_art = false;
                    fm::custom_logo_reset_default_for_source(cur_logo_src);
                }
                fm::NowPlaying disp_np = np;
                disp_np.title = title;
                disp_np.artist = artist;
                update_wheel_artwork(disp_np);
                if (!title.empty() && !is_placeholder_meta(artist, title)) {
                    s_last_lyr_key = artist + "\t" + title;
                    s_last_lyr_dur = dur_ms;
                    g_am_lyr_manual_idx = -1;
                    fetch_lyrics_for(artist, title, dur_ms);
                }
                g_song_seq = np_seq;
            } else if ((np_seq != g_song_seq || cur_art_track_key != s_last_art_track_key) &&
                       !g_loading_live.load() && !title.empty()) {
                g_song_seq = np_seq;
                s_last_art_track_key = cur_art_track_key;
                fm::NowPlaying disp_np = np;
                disp_np.title = title;
                disp_np.artist = artist;
                update_wheel_artwork(disp_np);
                if (!is_placeholder_meta(artist, title)) {
                    s_last_lyr_key = artist + "\t" + title;
                    s_last_lyr_dur = dur_ms;
                    g_am_lyr_manual_idx = -1;
                    fetch_lyrics_for(artist, title, dur_ms);
                } else if (g_artist_shm) {
                    std::lock_guard<std::mutex> alk(g_artist_mu);
                    g_artist_shm->lyrics_count = 0;
                    g_artist_shm->lyrics_word_count = 0;
                    g_artist_shm->lyrics_loading = 0;
                    ++g_artist_shm->seq;
                }
            } else if (!g_loading_live.load() && !title.empty() && !is_placeholder_meta(artist, title)) {
                const std::string lyr_key = artist + "\t" + title;
                const bool dur_changed = dur_ms >= 5000u &&
                    (s_last_lyr_dur < 5000u ||
                     std::abs(static_cast<int>(dur_ms) - static_cast<int>(s_last_lyr_dur)) >= 3500);
                if (lyr_key != s_last_lyr_key || dur_changed) {
                    s_last_lyr_key = lyr_key;
                    s_last_lyr_dur = dur_ms;
                    fetch_lyrics_for(artist, title, dur_ms);
                }
            }
            g_bridge->radio_seq = np_seq;
            copy_str(g_bridge->radio_title, sizeof(g_bridge->radio_title), title);
            copy_str(g_bridge->radio_artist, sizeof(g_bridge->radio_artist), artist);
            copy_str(g_bridge->radio_source, sizeof(g_bridge->radio_source),
                     narrow(g_radio.station_name(g_radio.station_index())));

            std::vector<std::string> q_snap;
            bool popped_queue = false;
            static uint64_t s_last_popped_qid = 0;
            {
                std::lock_guard<std::mutex> lk(g_live_meta_mu);
                auto same_ci = [](const std::string& a, const std::string& b) {
                    if (a.size() != b.size() || a.empty()) return false;
                    for (size_t i = 0; i < a.size(); ++i) {
                        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
                    }
                    return true;
                };
                if (cur_st_idx == g_live_station_idx && !g_loading_live.load() && !g_live_queue.empty()) {
                    if (np.qid != 0 && np.qid != s_last_popped_qid) {
                        for (size_t qi = 0; qi < g_live_queue.size(); ++qi) {
                            if (g_live_queue[qi].qid == np.qid) {
                                g_live_queue.erase(g_live_queue.begin() + static_cast<ptrdiff_t>(qi));
                                s_last_popped_qid = np.qid;
                                popped_queue = true;
                                break;
                            }
                        }
                    } else if (np.qid == 0 && !title.empty() && same_ci(title, g_live_queue.front().title)) {
                        g_live_queue.erase(g_live_queue.begin());
                        popped_queue = true;
                    }
                }
                q_snap.reserve(g_live_queue.size());
                for (const auto& qm : g_live_queue) q_snap.push_back(qm.key);
            }
            if (popped_queue) {
                sync_live_queue_to_engine();
                publish_queue_to_shm();
                g_queue_cv.notify_all();
            }
            std::memset(g_bridge->up_next, 0, sizeof(g_bridge->up_next));
            for (size_t idx = 0; idx < q_snap.size() && idx < 5; ++idx) {
                copy_str(g_bridge->up_next[idx], sizeof(g_bridge->up_next[idx]), q_snap[idx]);
            }
            load_ui_prefs();
            if (g_bridge) {
                g_bridge->native_ui_prefs = 0x100u
                    | (g_ui_theme_idx.load() % 6u)
                    | (g_ui_widget_enabled.load() ? 0x10u : 0u)
                    | (g_ui_landscape_forced.load() ? 0x20u : 0u)
                    | (fm::ihack_wants_hold_up() ? 0x4000u : 0u);
            }
            fm::PhoneCardState card{};
            card.active = !title.empty() || disp_playing;
            card.playing = disp_playing;
            card.shuffle = g_shuffle.load();
            card.earbuds_warning = !audible;
            card.widget_enabled = g_ui_widget_enabled.load();
            card.landscape_forced = g_ui_landscape_forced.load();
            card.virus_mode = g_ui_virus_mode.load();
            card.source_kind = (cur_st_idx == g_spotify_station_idx)    ? 1u
                             : (cur_st_idx == g_apple_station_idx)      ? 2u
                             : (cur_st_idx == g_soundcloud_station_idx) ? 3u
                             : (cur_st_idx == g_live_station_idx && g_stream_brand_kind.load() == 3) ? 3u : 0u;
            card.theme_idx = g_ui_theme_idx.load() % 6u;
            card.detonation_sec = std::clamp<uint32_t>(g_ui_detonation_sec.load(), 5u, 10u);
            card.phone_blast_type = g_ui_phone_blast_type.load() & 1u;
            card.eq_preset = std::min<uint32_t>(g_ui_eq_preset.load(), EQ_UI_NUM_PRESETS - 1);
            card.eq_reverb = std::min<uint32_t>(g_ui_eq_reverb.load(), EQ_UI_NUM_REVERBS - 1);
            card.volume = (uint32_t)g_radio.volume();
            card.pos_ms = pos_ms;
            card.dur_ms = dur_ms;
            copy_str(card.title, sizeof(card.title), title);
            copy_str(card.artist, sizeof(card.artist), artist);
            copy_str(card.source, sizeof(card.source),
                     narrow(g_radio.station_name(g_radio.station_index())));
            {
                uint32_t ps = pos_ms / 1000u, ds = dur_ms / 1000u;
                std::string inf;
                char tb[32];
                std::snprintf(tb, sizeof(tb), "%u:%02u / %u:%02u", ps / 60u, ps % 60u, ds / 60u, ds % 60u);
                inf = tb;
                if (!audible) inf += "  |  Put on Earbuds or Tune Car";
                copy_str(card.info, sizeof(card.info), inf);

                char sb[96];
                std::snprintf(sb, sizeof(sb), "Vol: %u%%", card.volume);
                std::string un = sb;
                if (g_bridge && g_bridge->up_next[0][0] != '\0') {
                    un += "\nNext: ";
                    un += g_bridge->up_next[0];
                }
                copy_str(card.up_next, sizeof(card.up_next), un);
            }
            if (!g_loading_live.load() && !title.empty() && !is_placeholder_meta(artist, title)) {
                record_play_history(artist, title, dur_ms);
            }
            populate_apple_music_card(card, audible, cur_st_idx);
            fm::PhoneCardActions card_act{};
            fm::rbf_phone_tick(&card, &card_act);
            g_bridge->widget_focused = (phone_up && card_act.widget_focused) ? 1u : 0u;
            handle_phone_actions(card_act);
            {
                static bool s_prev_accept = false;
                static bool s_prev_overlay = false;
                static ULONGLONG s_overlay_closed_ms = 0;
                static ULONGLONG s_last_launch_ms = 0;
                const ULONGLONG now_ms = GetTickCount64();
                const bool overlay_open = (g_bridge && g_bridge->phone_theme_idx != 0xFFFFFFFFu && (g_bridge->phone_theme_idx & 0x100u) != 0);
                if (s_prev_overlay && !overlay_open) {
                    s_overlay_closed_ms = now_ms;
                    fm::rbf_phone_on_overlay_closed();
                }
                s_prev_overlay = overlay_open;
                if (card_act.open_hub_pressed || card_act.open_ihack_pressed || card_act.open_pressed) {
                    s_last_launch_ms = now_ms;
                }
                uint16_t pad_btns = 0;
                uint8_t pad_lt = 0, pad_rt = 0;
                int16_t pad_ly = 0, pad_lx = 0;
                read_pad_state(pad_btns, pad_lt, pad_rt, &pad_ly, &pad_lx);
                DWORD fg_pid = 0;
                HWND fg_hwnd = GetForegroundWindow();
                if (fg_hwnd) GetWindowThreadProcessId(fg_hwnd, &fg_pid);
                const bool game_fg = (fg_pid == GetCurrentProcessId());
                const bool kb_accept = game_fg &&
                    (((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0) ||
                     ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0) ||
                     ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0));
                const bool accept_now = ((pad_btns & 0x1000u) != 0) || kb_accept;
                const bool accept_edge = accept_now && !s_prev_accept;
                s_prev_accept = accept_now;
                static uint32_t s_last_hle_acc = 0;
                const uint32_t hle_acc = (g_bridge && g_bridge->magic == BRIDGE_MAGIC) ? g_bridge->home_accept_seq : 0u;
                const bool hle_accept_edge = (hle_acc != 0 && hle_acc != s_last_hle_acc);
                s_last_hle_acc = hle_acc;
                const bool kero_open = (g_kero &&
                    g_kero->size >= (offsetof(KeroseneApiV1, get_state) + sizeof(g_kero->get_state)) &&
                    g_kero->get_state &&
                    ((g_kero->get_state(g_kero->context) & KEROSENE_STATE_MENU_OPEN) != 0));
                const bool has_overlay_bridge = (g_bridge && g_bridge->phone_theme_idx != 0xFFFFFFFFu);
                const int focused_app = fm::rbf_phone_focused_custom_app();
                if (has_overlay_bridge && (accept_edge || hle_accept_edge) && focused_app == 1 &&
                    !overlay_open && !kero_open &&
                    !card_act.in_native_app && !card_act.widget_focused &&
                    !card_act.open_hub_pressed && !card_act.open_ihack_pressed &&
                    (now_ms - s_overlay_closed_ms >= 300ULL) &&
                    (now_ms - s_last_launch_ms >= 500ULL)) {
                    s_last_launch_ms = now_ms;
                    fm::rbf_phone_trigger_open(focused_app);
                    fm::PhoneCardActions fb_act{};
                    fm::rbf_phone_tick(&card, &fb_act);
                    handle_phone_actions(fb_act);
                }
                static bool s_prev_wp_back = false;
                static ULONGLONG s_stuck_back_down_ms = 0;
                static bool s_stuck_back_fired = false;
                fm::rbf_phone_wp_page_handle_pad(pad_btns, game_fg, pad_ly, pad_lx);
                const bool kb_bk_any = game_fg &&
                    (((GetAsyncKeyState(VK_BACK) & 0x8000) != 0) || ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0));
                const bool bk_any_now = ((pad_btns & 0x2000u) != 0) || kb_bk_any;
                if ((fm::rbf_phone_in_wp_screen() || fm::rbf_phone_eq_screen_open() || fm::rbf_phone_wp_page_open() || fm::rbf_phone_rt_screen_open()) &&
                    !overlay_open && !kero_open) {
                    if (bk_any_now && !s_prev_wp_back) {
                        if (fm::rbf_phone_in_wp_screen()) {
                            fm::rbf_phone_clear_wp_screen();
                        } else if (kb_bk_any && fm::rbf_phone_wp_page_open()) {
                            fm::rbf_phone_close_wp_page();
                        } else if (kb_bk_any && fm::rbf_phone_eq_screen_open()) {
                            // Gamepad B (0x2000) already fires hk_EvPost 0x728E4B44; keyboard Backspace/Esc fallback closes EQ too!
                            fm::rbf_phone_close_eq_screen();
                        } else if (kb_bk_any && fm::rbf_phone_rt_screen_open()) {
                            fm::rbf_phone_close_rt_screen();
                        }
                    }
                    s_prev_wp_back = bk_any_now;
                } else {
                    s_prev_wp_back = ((pad_btns & 0x2000u) != 0);
                }
                if (ped.valid() && PED::IS_PED_RAGDOLL(ped) != FALSE) {
                    g_am_view_page = 0;
                    g_am_prev_player_view = 0;
                    g_am_lyr_manual_idx = -1;
                    fm::rbf_phone_force_close_cellphone();
                    s_stuck_back_down_ms = 0;
                    s_stuck_back_fired = false;
                } else if (bk_any_now && !overlay_open && !kero_open) {
                    if (s_stuck_back_down_ms == 0) {
                        s_stuck_back_down_ms = now_ms;
                        s_stuck_back_fired = false;
                    } else if (!s_stuck_back_fired && (now_ms - s_stuck_back_down_ms) >= 480ULL) {
                        s_stuck_back_fired = true;
                        g_am_view_page = 0;
                        g_am_prev_player_view = 0;
                        g_am_lyr_manual_idx = -1;
                        fm::rbf_phone_force_close_cellphone();
                        if (fm::ihack_is_active()) {
                            fm::ihack_deactivate(false);
                        }
                        if (ped.valid()) {
                            TASK::CLEAR_PED_SECONDARY_TASK(ped);
                            if (!in_veh && PED::IS_PED_RUNNING_MOBILE_PHONE_TASK(ped, FALSE) != FALSE) {
                                TASK::CLEAR_PED_TASKS(ped, FALSE, FALSE);
                            }
                        }
                        logf("imedia: cleared stuck phone state (hold B escape)");
                    }
                } else {
                    s_stuck_back_down_ms = 0;
                    s_stuck_back_fired = false;
                }
            }
            // Never scrub tracks silently via L2/R2 analog triggers while walking/aiming with the phone open:
            // intentional scrubbing uses the dedicated iMedia Scrub Bar (Left/Right) or Lyrics line selection.
            tick_phone_trigger_seek(dt, false);
            g_bridge->dpad_radio_ui = tick_dpad_radio_ui(phone_up, in_veh, wheel_cur_now, audible, title, artist, cur_st_idx);
        } else {
            g_am_view_page = 0;
            g_am_prev_player_view = 0;
            g_am_lyr_manual_idx = -1;
            if (!fm::ihack_is_camera_open(fm::adapter::game_base_addr())) {
                fm::rbf_phone_on_phone_closed();
            }
            fm::PhoneCardActions card_act{};
            fm::rbf_phone_tick(nullptr, &card_act);
            if (g_bridge) g_bridge->widget_focused = 0u;
            tick_phone_trigger_seek(dt, false);
            handle_phone_actions(card_act);
            const auto np_fb = g_radio.now_playing();
            tick_dpad_radio_ui(phone_up, in_veh, wheel_cur_now, audible, np_fb.title, np_fb.artist, cur_st_idx);
        }
    }
}

void onPlayPause(void*) {
    if (!can_control_playback()) {
        logf("imedia: PlayPause ignored (no earbuds, vehicle, or hijacked speaker active)");
        return;
    }
    const int cur_st = g_radio.station_index();
    const bool is_live = (cur_st == g_spotify_station_idx ||
                          cur_st == g_apple_station_idx ||
                          cur_st == g_soundcloud_station_idx);
    const bool aud_now = g_last_audible.load(std::memory_order_acquire);
    const ULONGLONG now_pp = GetTickCount64();
    bool currently_playing = aud_now && !g_user_paused.load();
    if (is_live && aud_now) {
        auto sp = fm::spotify_state();
        const bool resume_pend = now_pp < g_live_resume_pending_until_ms.load(std::memory_order_acquire);
        if (sp.found) currently_playing = (sp.playing || resume_pend) && !g_user_paused.load();
    }
    const bool next_paused = currently_playing;
    g_user_paused = next_paused;
    if (next_paused) {
        g_live_resume_pending_until_ms.store(0, std::memory_order_release);
        g_radio.set_playing(false);
        if (is_live) fm::spotify_pause_explicit();
        if (g_game_sound) fm::game_feed_flush();
    } else {
        if (is_live) g_live_resume_pending_until_ms.store(now_pp + 1200ULL, std::memory_order_release);
        if (g_last_in_veh.load(std::memory_order_acquire) && !aud_now) {
            g_force_tune_veh.store(true, std::memory_order_release);
        }
        if (is_live) fm::spotify_resume_explicit();
        g_radio.set_playing(true);
        fm::wheel_select_custom();
        if (g_game_sound) fm::game_audio_bump_transition();
    }
    logf("imedia: PlayPause -> paused=%d (live=%d audible=%d)", next_paused ? 1 : 0, is_live ? 1 : 0, aud_now ? 1 : 0);
}
void onNext(void*) { advance_next_track(); }
void onPrev(void*) {
    if (!can_control_playback()) {
        logf("imedia: Prev ignored (no earbuds, vehicle, or hijacked speaker active)");
        return;
    }
    g_user_paused = false;
    g_am_lyr_manual_idx = -1;
    g_seek_latch_until_ms = 0;
    if (g_game_sound) fm::game_feed_flush();
    g_radio.prev_track();
}
void select_source_station_by_kind(int src_code) {
    // src_code: 0 = Local Music, 1 = Spotify, 2 = Apple Music, 3 = SoundCloud, 4 = Live Link
    const bool allow_play = can_control_playback();
    if (allow_play) g_user_paused = false;
    ++g_live_req_id;
    g_loading_live = false;

    int target_st = 0;
    int brand = 0;
    if (src_code == 1 && g_spotify_station_idx >= 0) {
        target_st = g_spotify_station_idx;
        brand = 1;
    } else if (src_code == 2 && g_apple_station_idx >= 0) {
        target_st = g_apple_station_idx;
        brand = 2;
    } else if (src_code == 3 && g_soundcloud_station_idx >= 0) {
        target_st = g_soundcloud_station_idx;
        brand = 3;
    } else if (src_code == 4 && g_live_station_idx >= 0) {
        target_st = g_live_station_idx;
        brand = 0;
    }
    g_stream_brand_kind.store(brand);
    while (g_radio.station_index() != target_st && g_radio.station_count() > 1) {
        g_radio.next_station();
    }
    const bool aud_now = g_last_audible.load(std::memory_order_acquire);
    g_radio.set_playing(aud_now);
    if (allow_play) {
        if (g_last_in_veh.load(std::memory_order_acquire) && !aud_now) {
            g_force_tune_veh.store(true, std::memory_order_release);
        }
        if (target_st == g_spotify_station_idx ||
            target_st == g_apple_station_idx ||
            target_st == g_soundcloud_station_idx) {
            fm::spotify_resume_explicit();
        }
        fm::wheel_select_custom();
    }
    if (g_game_sound) {
        fm::game_feed_flush();
        fm::game_audio_bump_transition();
    }
    g_song_seq = 0;
    g_thumb_gen.fetch_add(1);
    g_thumb_have_art = false;
    g_thumb_from_smtc = false;
    { std::lock_guard<std::mutex> klk(g_thumb_key_mu); g_last_thumb_key.clear(); }
    { std::lock_guard<std::mutex> rlk(g_resolved_mu); g_resolved_key.clear(); }
    fm::custom_logo_reset_default_for_source(brand);
    const bool is_yt_st = (target_st == g_live_station_idx) ||
        (std::find(g_yt_station_idx.begin(), g_yt_station_idx.end(), target_st) != g_yt_station_idx.end());
    if (!is_yt_st) {
        std::lock_guard<std::mutex> lk(g_live_meta_mu);
        g_live_meta_title.clear();
        g_live_meta_artist.clear();
        g_live_meta_dur_ms = 0;
        g_live_queue.clear();
    }
    logf("imedia: selected source -> %s (st=%d)",
         narrow(g_radio.station_name(g_radio.station_index())).c_str(), g_radio.station_index());
}

void onNextSource(void*) {
    const bool allow_play = can_control_playback();
    if (allow_play) g_user_paused = false;
    ++g_live_req_id;
    g_loading_live = false;
    g_stream_brand_kind.store(0);
    g_radio.next_station();
    const int st_idx = g_radio.station_index();
    const int next_src = (st_idx == g_spotify_station_idx)    ? 1
                       : (st_idx == g_apple_station_idx)      ? 2
                       : (st_idx == g_soundcloud_station_idx) ? 3 : 0;
    const bool aud_now = g_last_audible.load(std::memory_order_acquire);
    g_radio.set_playing(aud_now);
    if (allow_play && (st_idx == g_spotify_station_idx ||
                       st_idx == g_apple_station_idx ||
                       st_idx == g_soundcloud_station_idx)) {
        fm::spotify_resume_explicit();
    }
    if (g_game_sound) {
        fm::game_feed_flush();
        fm::game_audio_bump_transition();
    }
    g_thumb_gen.fetch_add(1);
    g_thumb_have_art = false;
    g_thumb_from_smtc = false;
    { std::lock_guard<std::mutex> klk(g_thumb_key_mu); g_last_thumb_key.clear(); }
    { std::lock_guard<std::mutex> rlk(g_resolved_mu); g_resolved_key.clear(); }
    fm::custom_logo_reset_default_for_source(next_src);
    const bool is_yt_st = (st_idx == g_live_station_idx) ||
        (std::find(g_yt_station_idx.begin(), g_yt_station_idx.end(), st_idx) != g_yt_station_idx.end());
    if (!is_yt_st) {
        std::lock_guard<std::mutex> lk(g_live_meta_mu);
        g_live_meta_title.clear();
        g_live_meta_artist.clear();
        g_live_meta_dur_ms = 0;
        g_live_queue.clear();
    }
}

void onSelectLocalSource(void*)      { select_source_station_by_kind(0); }
void onSelectSpotifySource(void*)    { select_source_station_by_kind(1); }
void onSelectAppleSource(void*)      { select_source_station_by_kind(2); }
void onSelectSoundCloudSource(void*) { select_source_station_by_kind(3); }
void onSelectLiveSource(void*)       { select_source_station_by_kind(4); }
void onAlwaysPlay(void*, int32_t v) { g_always_play = v != 0; }
void onShuffle(void*, int32_t v) { bool s = v != 0; g_shuffle = s; g_radio.set_shuffle(s); }
void onAddClipboardUrl(void*) {
    if (!OpenClipboard(nullptr)) return;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (h) {
        const wchar_t* w = static_cast<const wchar_t*>(GlobalLock(h));
        if (w) {
            std::string url = trim_copy(narrow(w));
            GlobalUnlock(h);
            if (!url.empty()) {
                add_live_youtube_url(url);
            }
        }
    }
    CloseClipboard();
}

void onUseLatestGalleryWp(void*) { fm::custom_logo_set_gallery_wallpaper("LATEST"); }
void onRandomAppWp(void*) { fm::custom_logo_set_gallery_wallpaper("RANDOM_APP"); }

std::thread g_early_conn_thread;
} // namespace

extern "C" {
KEROSENE_EXPORT int32_t KEROSENE_CALL kerosene_addon_info(KeroseneAddonInfoV1* out) {
    out->abi_major = KEROSENE_ADDON_ABI_MAJOR;
    out->abi_minor = 1;
    std::snprintf(out->id, sizeof(out->id), "imedia.radio");
    std::snprintf(out->name, sizeof(out->name), "Local Radio");
    std::snprintf(out->version, sizeof(out->version), "1.1");
    return KEROSENE_OK;
}

KEROSENE_EXPORT int32_t KEROSENE_CALL kerosene_addon_init(const KeroseneApiV1* api) {
    if (api->size < sizeof(KeroseneApiV1)) return KEROSENE_UNSUPPORTED_ABI;
    g_kero = api;
    void* c = api->context;
    const KeroMenu page = api->menu_create(c, "Local Radio");
    api->add_action(c, page, "Play / Pause", "Toggle custom radio playback", onPlayPause, nullptr);
    api->add_action(c, page, "Next Track", "Skip to next track", onNext, nullptr);
    api->add_action(c, page, "Previous Track", "Previous track", onPrev, nullptr);
    api->add_action(c, page, "Next Source", "Cycle Local / Spotify / Apple Music / SoundCloud / YouTube", onNextSource, nullptr);
    api->add_action(c, page, "Source: Local Music", "Switch directly to Local Music folder", onSelectLocalSource, nullptr);
    api->add_action(c, page, "Source: Spotify", "Switch directly to Spotify app / web player", onSelectSpotifySource, nullptr);
    api->add_action(c, page, "Source: Apple Music", "Switch directly to Apple Music app / web player", onSelectAppleSource, nullptr);
    api->add_action(c, page, "Source: SoundCloud", "Switch directly to SoundCloud app / web player", onSelectSoundCloudSource, nullptr);
    api->add_action(c, page, "Source: Live Link", "Switch directly to Live Link / YouTube", onSelectLiveSource, nullptr);
    api->add_action(c, page, "Paste Clipboard URL", "Add copied YouTube / SoundCloud / Spotify link from Windows clipboard", onAddClipboardUrl, nullptr);
    api->add_toggle(c, page, "Earbuds / Headphones Mode", "Allow Local Radio playback while walking on foot", g_always_play.load() ? 1 : 0, onAlwaysPlay, nullptr);
    api->add_toggle(c, page, "Shuffle", "Shuffle tracks", g_shuffle.load() ? 1 : 0, onShuffle, nullptr);
    api->add_action(c, page, "Use Latest Gallery Photo Wallpaper", "Set your most recent in-game photo as phone wallpaper", onUseLatestGalleryWp, nullptr);
    api->add_action(c, page, "Random App Wallpaper", "Switch phone wallpaper to a random app wallpaper", onRandomAppWp, nullptr);
    return KEROSENE_OK;
}
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_mod = hModule;
        DisableThreadLibraryCalls(hModule);
        fm::wheel_set_icon_slot(-1);
        fm::custom_logo_start_early(&logf);
        g_early_stop = false;
        g_early_conn_thread = std::thread([]() {
            bool rbf_done = false;
            bool audio_done = false;
            for (int i = 0; i < 600 && !g_early_stop.load(); ++i) {
                if (!rbf_done) rbf_done = fm::adapter::diag_has("no_rbf") ? true : fm::rbf_phone_install(&logf);
                if (!audio_done) audio_done = fm::game_audio_install_early_connect(&logf);
                if (rbf_done && audio_done) break;
                Sleep(50);
            }
        });
        scriptRegister(hModule, script_main);
    } else if (reason == DLL_PROCESS_DETACH) {
        const bool quick_detach = (lpReserved != nullptr);
        g_early_stop = true;
        g_queue_cv.notify_all();
        if (!quick_detach && g_early_conn_thread.joinable()) g_early_conn_thread.join();
        else if (g_early_conn_thread.joinable()) g_early_conn_thread.detach();
        fm::spotcap_stop(quick_detach);
        fm::spotify_stop(quick_detach);
        if (!quick_detach) {
            fm::custom_logo_stop_early();
            fm::ihack_shutdown();
            fm::rbf_phone_uninstall();
            fm::game_audio_uninstall();
            fm::radio_objects_uninstall();
            fm::world_mix_uninstall();
            g_radio.stop();
            fm::yt_stop();
        }
        clear_cache_dir();
        if (!quick_detach) scriptUnregister(hModule);
        if (g_bridge) UnmapViewOfFile(g_bridge);
        if (g_map) CloseHandle(g_map);
    }
    return TRUE;
}
