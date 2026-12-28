#include "ringtone.hpp"
#include "game_adapter.hpp"
#include "mf_audio.hpp"

#include "dr_wav.h"
#include "dr_mp3.h"
#include "dr_flac.h"

extern "C" {
    struct stb_vorbis;
    int stb_vorbis_decode_filename(const char* filename, int* channels, int* sample_rate, short** output);
}

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace fm {
namespace {

constexpr uint32_t kOutRate        = 48000u;
constexpr uint32_t kBlockFrames    = 960u;    // 20 ms at 48 kHz
constexpr size_t   kNumWaveBufs    = 4u;
constexpr int      kRowsPerPage    = 16;
constexpr size_t   kMaxDecodeSec   = 30u;     // cap decoded ringtone at 30 s
constexpr uint32_t kPreviewMaxMs   = 12000u;  // auto-stop ringtone preview after 12 s
constexpr uint32_t kTextMaxMs      = 5500u;   // cap text alert playback at 5.5 s
constexpr ULONGLONG kPreviewDebounceMs = 160ULL;

// Verified GTA 6 Build 1.0.2.1 RVAs & exact prologues (zero RIP-relative instructions in stolen bytes)
constexpr uintptr_t kStartPedPhoneTextAlertRva = 0x0588C290ull;
constexpr uintptr_t kStartPedPhoneRingtoneRva  = 0x0588C360ull;
constexpr uintptr_t kStopRingtoneRva           = 0x019FD540ull;

// Verified GTA 6 Build 1.0.2.1 native audio RVAs (resident wavebank 0xBF776689 — no bank streaming needed)
constexpr uintptr_t kAudSoundSetInitRva        = 0x0132AD80ull;
constexpr uintptr_t kAudSoundSetFindRva        = 0x051FCD00ull;
constexpr uintptr_t kAudSoundRefCheckRva       = 0x05213EE0ull;
constexpr uintptr_t kAudPedPhoneStartSoundRva  = 0x01B97E80ull;
constexpr uintptr_t kFrontendAudioEntityRva    = 0x0AB43450ull;
constexpr uintptr_t kAudSoundHandleSetRva      = 0x0513CCB0ull;
constexpr uintptr_t kAudEntityCreatePersistRva = 0x00F29110ull;
constexpr uintptr_t kAudSoundPrepareRva        = 0x008404B0ull; // int (snd, wave_slot, allow_load, priority) -> 0=PREPARING, 1=PREPARED, 2=FAILED
constexpr uintptr_t kAudSoundPlayRva           = 0x004A7A60ull; // void (snd) -> sets m_ShouldPlay
constexpr uintptr_t kAudSoundInitParamsCtorRva = 0x052B3070ull;
constexpr uintptr_t kAudSoundInitParamsDtorRva = 0x04DE1380ull;
constexpr uintptr_t kAudSoundHandleResolveRva  = 0x04DA31B0ull;
constexpr uintptr_t kAudSoundStopAndForgetRva  = 0x009519A0ull; // void (snd, allow_release, release_reason)

// Verified GTA 6 Build 1.0.2.1 script SoundSet & preview RVAs (exact functions used by Settings -> Ringtone script 947d998bd81f7ac1.zscript)
constexpr uintptr_t kScriptCreateSoundSetRva   = 0x04C0EA10ull; // int32_t (uint32_t setHash, bool flag)
constexpr uintptr_t kScriptRequestSoundSetRva  = 0x05E90050ull; // void    (int32_t setHandle) -> streams wavebank into g_WaveSlotMgr
constexpr uintptr_t kScriptIsSoundSetReadyRva  = 0x05E90090ull; // bool    (int32_t setHandle)
constexpr uintptr_t kScriptReleaseSoundSetRva  = 0x05E90000ull; // void    (int32_t setHandle)
constexpr uintptr_t kScriptCreateSoundRva      = 0x04C0E9C0ull; // int32_t (int32_t setHandle, uint32_t soundHash, void** pManagedOpts)
constexpr uintptr_t kScriptPlaySoundParamsRva  = 0x058624F0ull; // void    (int32_t soundId, void** pManagedParams)
constexpr uintptr_t kScriptStopSoundRva        = 0x04C0E790ull; // void    (int32_t soundId, int32_t releaseMs)

// Native GTA 6 SoundSet hashes (from sounds.dat166.rel / StartPedPhone* disassembly)
constexpr uint32_t kSetPedPhoneDefault    = 0xA3BAB11Du; // Stock ped phone soundset (Ring_Loop / Text_Alert / Ring_Single)
constexpr uint32_t kSetCellphoneRingtones = 0x346A89ABu; // Cellphone_Ringtones (10 stock ringtones)
constexpr uint32_t kSetPlayerRingtones    = 0xE73FE5CDu; // Phone_Ringtones_Player (3 player ringtones)
constexpr uint32_t kSetPhoneDefault       = 0x028C8633u; // Phone_SoundSet_Default (Text_Arrive_Tone, Notification, Message_Sent)

struct NativeSoundDef {
    const char* id;
    const char* label;
    uint32_t    set_hash;
    uint32_t    sound_hash;
};

static const NativeSoundDef kNativeRingtones[] = {
    { "native:Cellphone_Ringtone_01", "Wind Chimes",       kSetCellphoneRingtones, 0x5F82227Du },
    { "native:Cellphone_Ringtone_02", "Dreamy",            kSetCellphoneRingtones, 0x1AAC98D3u },
    { "native:Cellphone_Ringtone_03", "Beeps",             kSetCellphoneRingtones, 0x40CCE513u },
    { "native:Cellphone_Ringtone_04", "Retro",             kSetCellphoneRingtones, 0xA8503420u },
    { "native:Cellphone_Ringtone_05", "Beam Me Up",        kSetCellphoneRingtones, 0x969790AFu },
    { "native:Cellphone_Ringtone_06", "Bugging",           kSetCellphoneRingtones, 0x55960EA5u },
    { "native:Cellphone_Ringtone_07", "Echo",              kSetCellphoneRingtones, 0x843AEBEEu },
    { "native:Cellphone_Ringtone_08", "Samba Nights",      kSetCellphoneRingtones, 0xC53DEDF7u },
    { "native:Cellphone_Ringtone_09", "Digital Raindrops", kSetCellphoneRingtones, 0xB3064988u },
    { "native:Cellphone_Ringtone_10", "Eerie",             kSetCellphoneRingtones, 0x21752790u },
};

static const NativeSoundDef kNativeTextAlerts[] = {
    { "native:Text_Arrive_Tone", "Text Arrive",  kSetPhoneDefault,    0x3673E096u },
    { "native:Notification",     "Notification", kSetPhoneDefault,    0x175D347Au },
    { "native:Message_Sent",     "Message Sent", kSetPhoneDefault,    0x2F7C3C18u },
    { "native:Ring_Single",      "Ring Single",  kSetPedPhoneDefault, 0x6DC2E5D0u },
};

static const uint8_t kStartRingtonePrologue[15] = {
    0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x48, 0x48, 0x89, 0xCE, 0x48, 0x89, 0xD1
};
static const uint8_t kStopRingtonePrologue[22] = {
    0x56, 0x48, 0x83, 0xEC, 0x20,
    0xC6, 0x81, 0xB4, 0x00, 0x00, 0x00, 0x00,
    0xC7, 0x81, 0x98, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF
};

enum class EntryKind : uint8_t {
    StockDefault = 0,
    Silent       = 1,
    NativeSound  = 2,
    CustomFile   = 3,
};

struct AudioEntry {
    EntryKind    kind = EntryKind::StockDefault;
    std::string  filename_utf8; // "" for Stock Default, "native:<id>" for native, "<file>" for custom
    std::string  display_name;  // "Stock Default", native label, or filename stem
    std::wstring full_path;     // full path on disk (CustomFile only)
    uint32_t     sound_set_hash  = 0;
    uint32_t     sound_name_hash = 0;
};

struct DecodedClip {
    std::vector<int16_t> pcm; // interleaved 48 kHz stereo int16
    uint32_t             frames = 0;
};

enum class PlayMode : uint8_t {
    None         = 0,
    PreviewRing  = 1,
    PreviewText  = 2,
    IncomingCall = 3,
    TextAlert    = 4,
};

LogFn g_log = nullptr;
std::wstring g_mods_ringtone_dir;
std::wstring g_imedia_ringtone_dir;

std::mutex g_state_mtx;
std::vector<AudioEntry> g_ring_entries;
std::vector<AudioEntry> g_text_entries;
std::string g_sel_ringtone; // UTF-8 filename or "native:<id>" ("" = Stock Default)
std::string g_sel_text;     // UTF-8 filename or "native:<id>" ("" = Stock Default)
uint8_t     g_ui_mode = 0;  // 0 = Ringtone, 1 = Text Alert
int         g_ui_page = 0;

// Decoded PCM cache (keyed by full_path lowercase)
std::mutex g_cache_mtx;
std::unordered_map<std::wstring, std::shared_ptr<DecodedClip>> g_clip_cache;

// Active playback state shared with waveOut worker
std::mutex g_play_mtx;
std::shared_ptr<DecodedClip> g_play_clip;
size_t    g_play_pos_frames  = 0;
size_t    g_play_played_frames = 0;
size_t    g_play_max_frames  = 0;
size_t    g_play_gap_frames  = 0;
bool      g_play_loop        = false;
PlayMode  g_play_mode        = PlayMode::None;
uint32_t  g_play_gen         = 0;

std::atomic<bool> g_play_active{false};
std::atomic<bool> g_play_paused{false};
std::atomic<bool> g_shutdown{false};
std::atomic<bool> g_inited{false};
std::atomic<bool> g_incoming_call_active{false};

// Preview debounce + async decode request
std::mutex g_req_mtx;
bool         g_pending_preview = false;
ULONGLONG    g_pending_preview_at_ms = 0;
bool         g_pending_preview_is_native = false;
uint32_t     g_pending_preview_set_hash = 0;
uint32_t     g_pending_preview_sound_hash = 0;
std::wstring g_pending_preview_path;
RingtoneKind g_pending_preview_kind = RingtoneKind::Ringtone;

// Native preview state (accessed strictly on the main game thread inside ringtone_tick())
uint64_t          g_native_preview_hdl       = 0;
int32_t           g_script_preview_sound_id  = -1;
int32_t           g_ringtone_set_handle      = -1;
bool              g_ringtone_set_ready_logged = false;
bool              g_native_preview_active    = false;
ULONGLONG         g_native_preview_end_ms    = 0;
std::atomic<bool> g_native_stop_req{false};

bool         g_decode_req_valid = false;
std::wstring g_decode_req_path;
PlayMode     g_decode_req_mode = PlayMode::None;
uint32_t     g_decode_req_gen  = 0;

HANDLE g_wave_wake_evt   = nullptr;
HANDLE g_wave_thread     = nullptr;
HANDLE g_decode_wake_evt = nullptr;
HANDLE g_decode_thread   = nullptr;

// Detour state
uint8_t* g_hook_page = nullptr;
uint8_t* g_target_ring = nullptr;
uint8_t* g_target_text = nullptr;
uint8_t* g_target_stop = nullptr;
uint8_t  g_saved_ring[15]{};
uint8_t  g_saved_text[15]{};
uint8_t  g_saved_stop[22]{};

using StartPedPhoneFn = void(__fastcall*)(void* task, void* ped);
using StopRingtoneFn  = void(__fastcall*)(void* aud_ent);
StartPedPhoneFn g_orig_start_ring = nullptr;
StartPedPhoneFn g_orig_start_text = nullptr;
StopRingtoneFn  g_orig_stop_ring  = nullptr;

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring to_lower_w(const std::wstring& s) {
    std::wstring r = s;
    for (wchar_t& c : r) {
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    }
    return r;
}

std::string to_lower_a(const std::string& s) {
    std::string r = s;
    for (char& c : r) {
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    }
    return r;
}

bool is_supported_audio_ext(const std::wstring& name) {
    size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = to_lower_w(name.substr(dot));
    return ext == L".mp3" || ext == L".wav" || ext == L".ogg" ||
           ext == L".flac" || ext == L".m4a" || ext == L".aac" || ext == L".wma";
}

std::string make_display_name(const std::wstring& filename) {
    size_t dot = filename.find_last_of(L'.');
    std::wstring stem = (dot != std::wstring::npos && dot > 0) ? filename.substr(0, dot) : filename;
    std::string utf8 = wide_to_utf8(stem);
    if (utf8.size() > 42) {
        utf8.resize(39);
        utf8 += "...";
    }
    return utf8;
}

void copy_str(char* dst, size_t cap, const std::string& src) {
    if (!dst || cap == 0) return;
    size_t n = std::min(src.size(), cap - 1);
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

// Resample interleaved int16 (1 or >=2 ch) at src_rate to 48 kHz stereo int16, normalize gently, apply 8 ms fade edges.
std::shared_ptr<DecodedClip> finalize_pcm_to_48k_stereo(const int16_t* src, size_t src_frames, uint32_t src_ch, uint32_t src_rate) {
    if (!src || src_frames == 0 || src_ch == 0 || src_rate == 0) return nullptr;
    const size_t max_src_frames = std::min(src_frames, (size_t)src_rate * kMaxDecodeSec);
    const double ratio = (double)src_rate / (double)kOutRate;
    const size_t out_frames = std::max<size_t>(1, (size_t)((double)max_src_frames / ratio));

    auto clip = std::make_shared<DecodedClip>();
    clip->pcm.resize(out_frames * 2u);
    clip->frames = (uint32_t)out_frames;

    float peak = 0.0f;
    std::vector<float> tmp(out_frames * 2u);
    for (size_t i = 0; i < out_frames; ++i) {
        double pos = (double)i * ratio;
        size_t i0 = (size_t)pos;
        if (i0 >= max_src_frames) i0 = max_src_frames - 1;
        size_t i1 = (i0 + 1 < max_src_frames) ? (i0 + 1) : i0;
        float frac = (float)(pos - (double)i0);

        float l0 = src[i0 * src_ch] / 32768.0f;
        float r0 = (src_ch >= 2 ? src[i0 * src_ch + 1] : src[i0 * src_ch]) / 32768.0f;
        float l1 = src[i1 * src_ch] / 32768.0f;
        float r1 = (src_ch >= 2 ? src[i1 * src_ch + 1] : src[i1 * src_ch]) / 32768.0f;
        float l = l0 + (l1 - l0) * frac;
        float r = r0 + (r1 - r0) * frac;
        tmp[i * 2u]     = l;
        tmp[i * 2u + 1] = r;
        peak = std::max(peak, std::max(std::fabs(l), std::fabs(r)));
    }

    // Gentle normalization targeting ~0.72 full scale so ringtones sit nicely in the GTA 6 mix
    float gain = 0.72f;
    if (peak > 0.02f) {
        gain = std::clamp(0.72f / peak, 0.25f, 3.0f);
    }
    const size_t fade_f = std::min<size_t>(out_frames / 4u, (size_t)(kOutRate * 8u / 1000u));
    for (size_t i = 0; i < out_frames; ++i) {
        float env = 1.0f;
        if (fade_f > 0) {
            if (i < fade_f) env = (float)i / (float)fade_f;
            else if (i + fade_f > out_frames) env = (float)(out_frames - i) / (float)fade_f;
        }
        float l = std::clamp(tmp[i * 2u]     * gain * env, -0.98f, 0.98f);
        float r = std::clamp(tmp[i * 2u + 1] * gain * env, -0.98f, 0.98f);
        clip->pcm[i * 2u]     = (int16_t)(l * 32767.0f);
        clip->pcm[i * 2u + 1] = (int16_t)(r * 32767.0f);
    }
    return clip;
}

std::shared_ptr<DecodedClip> decode_audio_file(const std::wstring& full_path) {
    if (full_path.empty()) return nullptr;
    const std::wstring key = to_lower_w(full_path);
    {
        std::lock_guard<std::mutex> lk(g_cache_mtx);
        auto it = g_clip_cache.find(key);
        if (it != g_clip_cache.end()) return it->second;
    }

    std::shared_ptr<DecodedClip> result;
    size_t dot = full_path.find_last_of(L'.');
    std::wstring ext = (dot != std::wstring::npos) ? to_lower_w(full_path.substr(dot)) : L"";

    // Read file into memory for dr_wav / dr_mp3 / dr_flac (handles Unicode paths cleanly)
    std::vector<uint8_t> raw;
    if (ext == L".wav" || ext == L".mp3" || ext == L".flac") {
        FILE* f = _wfopen(full_path.c_str(), L"rb");
        if (f) {
            _fseeki64(f, 0, SEEK_END);
            int64_t sz = _ftelli64(f);
            _fseeki64(f, 0, SEEK_SET);
            if (sz > 0 && sz <= 64LL * 1024LL * 1024LL) {
                raw.resize((size_t)sz);
                if (std::fread(raw.data(), 1, raw.size(), f) != raw.size()) raw.clear();
            }
            std::fclose(f);
        }
    }

    if (ext == L".wav" && !raw.empty()) {
        unsigned int ch = 0, sr = 0;
        drwav_uint64 total = 0;
        int16_t* pcm = drwav_open_memory_and_read_pcm_frames_s16(raw.data(), raw.size(), &ch, &sr, &total, nullptr);
        if (pcm) {
            result = finalize_pcm_to_48k_stereo(pcm, (size_t)total, ch, sr);
            drwav_free(pcm, nullptr);
        }
    } else if (ext == L".mp3" && !raw.empty()) {
        drmp3_config cfg{};
        drmp3_uint64 total = 0;
        int16_t* pcm = drmp3_open_memory_and_read_pcm_frames_s16(raw.data(), raw.size(), &cfg, &total, nullptr);
        if (pcm) {
            result = finalize_pcm_to_48k_stereo(pcm, (size_t)total, cfg.channels, cfg.sampleRate);
            drmp3_free(pcm, nullptr);
        }
    } else if (ext == L".flac" && !raw.empty()) {
        unsigned int ch = 0, sr = 0;
        drflac_uint64 total = 0;
        int16_t* pcm = drflac_open_memory_and_read_pcm_frames_s16(raw.data(), raw.size(), &ch, &sr, &total, nullptr);
        if (pcm) {
            result = finalize_pcm_to_48k_stereo(pcm, (size_t)total, ch, sr);
            drflac_free(pcm, nullptr);
        }
    } else if (ext == L".ogg") {
        // stb_vorbis_decode_filename takes ANSI/UTF-8 path; convert via short path if needed
        wchar_t short_buf[MAX_PATH]{};
        std::wstring use_path = full_path;
        if (GetShortPathNameW(full_path.c_str(), short_buf, MAX_PATH) > 0) use_path = short_buf;
        std::string p8 = wide_to_utf8(use_path);
        int ch = 0, sr = 0;
        short* pcm = nullptr;
        int total = stb_vorbis_decode_filename(p8.c_str(), &ch, &sr, &pcm);
        if (total > 0 && pcm) {
            result = finalize_pcm_to_48k_stereo(pcm, (size_t)total, (uint32_t)ch, (uint32_t)sr);
            std::free(pcm);
        }
    }

    // Fallback to Windows Media Foundation (handles .m4a, .aac, .wma, and any non-standard mp3/wav)
    if (!result) {
        MfAudioFile mf;
        if (mf.open(full_path) && mf.channels() > 0 && mf.rate() > 0) {
            const size_t ch = mf.channels();
            const size_t max_frames = (size_t)mf.rate() * kMaxDecodeSec;
            std::vector<int16_t> buf;
            buf.reserve(std::min<size_t>(max_frames, (size_t)mf.rate() * 8u) * ch);
            int16_t chunk[4096 * 2];
            size_t total = 0;
            while (total < max_frames) {
                size_t want = std::min<size_t>(4096u, max_frames - total);
                size_t got = mf.read(chunk, want);
                if (got == 0) break;
                buf.insert(buf.end(), chunk, chunk + got * ch);
                total += got;
            }
            if (total > 0) {
                result = finalize_pcm_to_48k_stereo(buf.data(), total, (uint32_t)ch, mf.rate());
            }
        }
    }

    if (result) {
        std::lock_guard<std::mutex> lk(g_cache_mtx);
        if (g_clip_cache.size() >= 16) g_clip_cache.clear();
        g_clip_cache[key] = result;
    } else if (g_log) {
        g_log("ringtone: failed to decode '%s'", wide_to_utf8(full_path).c_str());
    }
    return result;
}

void start_clip_playback(const std::shared_ptr<DecodedClip>& clip, PlayMode mode) {
    if (!clip || clip->frames == 0) return;
    {
        std::lock_guard<std::mutex> lk(g_play_mtx);
        g_play_clip = clip;
        g_play_pos_frames = 0;
        g_play_played_frames = 0;
        g_play_mode = mode;
        ++g_play_gen;
        if (mode == PlayMode::IncomingCall) {
            g_play_loop = true;
            g_play_max_frames = 0; // loop until StopRingtone / phone closed
            // Add a short 0.45s gap between repeats if clip is shorter than 3.5s
            g_play_gap_frames = (clip->frames < kOutRate * 35u / 10u) ? (kOutRate * 45u / 100u) : 0u;
        } else if (mode == PlayMode::PreviewRing) {
            g_play_loop = true;
            g_play_max_frames = (size_t)kOutRate * kPreviewMaxMs / 1000u;
            g_play_gap_frames = (clip->frames < kOutRate * 35u / 10u) ? (kOutRate * 45u / 100u) : 0u;
        } else {
            // PreviewText or TextAlert: one-shot capped at 5.5s
            g_play_loop = false;
            g_play_max_frames = (size_t)kOutRate * kTextMaxMs / 1000u;
            g_play_gap_frames = 0u;
        }
    }
    if (mode == PlayMode::IncomingCall) {
        g_incoming_call_active.store(true, std::memory_order_release);
    }
    g_play_active.store(true, std::memory_order_release);
    if (g_wave_wake_evt) SetEvent(g_wave_wake_evt);
}

void stop_playback_internal(bool only_preview, bool only_incoming) {
    bool stopped = false;
    {
        std::lock_guard<std::mutex> lk(g_play_mtx);
        if (only_preview && g_play_mode != PlayMode::PreviewRing && g_play_mode != PlayMode::PreviewText) {
            return;
        }
        if (only_incoming && g_play_mode != PlayMode::IncomingCall) {
            return;
        }
        g_play_mode = PlayMode::None;
        g_play_clip.reset();
        g_play_pos_frames = 0;
        g_play_played_frames = 0;
        ++g_play_gen;
        stopped = true;
    }
    if (stopped) {
        if (!only_preview) g_incoming_call_active.store(false, std::memory_order_release);
        g_play_active.store(false, std::memory_order_release);
        if (g_wave_wake_evt) SetEvent(g_wave_wake_evt);
    }
}

void enqueue_async_play(const std::wstring& path, PlayMode mode) {
    if (path.empty()) return;
    // Fast path: if already cached, start immediately with zero latency!
    {
        std::lock_guard<std::mutex> lk(g_cache_mtx);
        auto it = g_clip_cache.find(to_lower_w(path));
        if (it != g_clip_cache.end() && it->second) {
            start_clip_playback(it->second, mode);
            return;
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_req_mtx);
        g_decode_req_path = path;
        g_decode_req_mode = mode;
        g_decode_req_valid = true;
        ++g_decode_req_gen;
    }
    if (g_decode_wake_evt) SetEvent(g_decode_wake_evt);
}

DWORD WINAPI decode_worker_proc(LPVOID) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (!g_shutdown.load(std::memory_order_acquire)) {
        std::wstring path;
        PlayMode mode = PlayMode::None;
        uint32_t gen = 0;
        {
            std::lock_guard<std::mutex> lk(g_req_mtx);
            if (g_decode_req_valid) {
                path = g_decode_req_path;
                mode = g_decode_req_mode;
                gen  = g_decode_req_gen;
                g_decode_req_valid = false;
            }
        }
        if (path.empty()) {
            if (g_decode_wake_evt) WaitForSingleObject(g_decode_wake_evt, 150);
            else Sleep(30);
            continue;
        }
        auto clip = decode_audio_file(path);
        if (!clip) continue;
        // Only start playback if no newer request superseded us
        bool still_latest = false;
        {
            std::lock_guard<std::mutex> lk(g_req_mtx);
            still_latest = (!g_decode_req_valid && g_decode_req_gen == gen);
        }
        if (still_latest && !g_shutdown.load(std::memory_order_acquire)) {
            start_clip_playback(clip, mode);
        }
    }
    if (SUCCEEDED(hr)) CoUninitialize();
    return 0;
}

DWORD WINAPI wave_worker_proc(LPVOID) {
    WAVEFORMATEX wfx{};
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = kOutRate;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = 4;
    wfx.nAvgBytesPerSec = kOutRate * 4u;

    HANDLE buf_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HWAVEOUT hwo   = nullptr;
    WAVEHDR  hdrs[kNumWaveBufs]{};
    alignas(16) int16_t pcm_bufs[kNumWaveBufs][kBlockFrames * 2u]{};
    bool prepared[kNumWaveBufs]{};
    uint32_t silent_blocks = 0;

    auto close_device = [&]() {
        if (hwo) {
            waveOutReset(hwo);
            for (size_t b = 0; b < kNumWaveBufs; ++b) {
                if (prepared[b]) {
                    waveOutUnprepareHeader(hwo, &hdrs[b], sizeof(WAVEHDR));
                    prepared[b] = false;
                }
            }
            waveOutClose(hwo);
            hwo = nullptr;
        }
    };

    while (!g_shutdown.load(std::memory_order_acquire)) {
        if (!g_play_active.load(std::memory_order_acquire)) {
            if (hwo) {
                close_device();
            }
            if (g_wave_wake_evt) WaitForSingleObject(g_wave_wake_evt, 120);
            else Sleep(25);
            continue;
        }

        if (!hwo) {
            if (waveOutOpen(&hwo, WAVE_MAPPER, &wfx, reinterpret_cast<DWORD_PTR>(buf_evt), 0, CALLBACK_EVENT) != MMSYSERR_NOERROR || !hwo) {
                hwo = nullptr;
                Sleep(40);
                continue;
            }
            for (size_t b = 0; b < kNumWaveBufs; ++b) {
                std::memset(&hdrs[b], 0, sizeof(WAVEHDR));
                hdrs[b].lpData         = reinterpret_cast<LPSTR>(pcm_bufs[b]);
                hdrs[b].dwBufferLength = kBlockFrames * 4u;
                if (waveOutPrepareHeader(hwo, &hdrs[b], sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
                    hdrs[b].dwFlags |= WHDR_DONE;
                    prepared[b] = true;
                }
            }
            silent_blocks = 0;
        }

        size_t free_idx = kNumWaveBufs;
        for (size_t b = 0; b < kNumWaveBufs; ++b) {
            if (prepared[b] && (hdrs[b].dwFlags & WHDR_DONE) != 0) {
                free_idx = b;
                break;
            }
        }
        if (free_idx == kNumWaveBufs) {
            if (buf_evt) WaitForSingleObject(buf_evt, 25);
            else Sleep(5);
            continue;
        }

        int16_t* out = pcm_bufs[free_idx];
        std::memset(out, 0, kBlockFrames * 4u);
        bool done_now = false;
        const bool paused = g_play_paused.load(std::memory_order_relaxed);

        if (!paused) {
            std::lock_guard<std::mutex> lk(g_play_mtx);
            if (!g_play_clip || g_play_clip->frames == 0 || g_play_mode == PlayMode::None) {
                done_now = true;
            } else {
                const size_t total_cycle = (size_t)g_play_clip->frames + g_play_gap_frames;
                for (uint32_t i = 0; i < kBlockFrames; ++i) {
                    if (g_play_max_frames > 0 && g_play_played_frames >= g_play_max_frames) {
                        done_now = true;
                        break;
                    }
                    if (g_play_pos_frames < g_play_clip->frames) {
                        out[i * 2u]     = g_play_clip->pcm[g_play_pos_frames * 2u];
                        out[i * 2u + 1] = g_play_clip->pcm[g_play_pos_frames * 2u + 1];
                    }
                    ++g_play_pos_frames;
                    ++g_play_played_frames;
                    if (g_play_pos_frames >= total_cycle) {
                        if (g_play_loop) {
                            g_play_pos_frames = 0;
                        } else {
                            done_now = true;
                            break;
                        }
                    }
                }
                if (done_now) {
                    g_play_mode = PlayMode::None;
                    g_play_clip.reset();
                }
            }
            silent_blocks = 0;
        } else {
            ++silent_blocks;
        }

        hdrs[free_idx].dwFlags &= ~WHDR_DONE;
        waveOutWrite(hwo, &hdrs[free_idx], sizeof(WAVEHDR));

        if (done_now) {
            g_incoming_call_active.store(false, std::memory_order_release);
            g_play_active.store(false, std::memory_order_release);
            // Let the final block drain smoothly (~60 ms) before closing device
            Sleep(60);
            if (!g_play_active.load(std::memory_order_acquire)) {
                close_device();
            }
        }
    }

    close_device();
    if (buf_evt) CloseHandle(buf_evt);
    return 0;
}

// ---- SEH-Guarded Native GTA 6 Audio Engine Helpers (POD-only for MSVC __try/__except) ----------
struct AudSoundSet {
    void*    ptr;
    uint32_t hash;
    uint32_t meta_ref;
    uint64_t gen;
};

using AudSoundSetInitFn        = bool(__fastcall*)(void* ss, uint32_t set_hash);
using AudSoundSetFindFn        = uint64_t*(__fastcall*)(const void* ptr, uint32_t meta_ref, uint64_t* out_ref, uint32_t sound_hash);
using AudSoundRefCheckFn       = void(__fastcall*)(const uint64_t* in_ref, uint64_t* out_resolved);
using AudPedPhoneStartSoundFn  = void(__fastcall*)(void* aud_ent);
using AudSoundHandleSetFn      = void(__fastcall*)(uint64_t* handle, void* snd);
using AudEntityCreatePersistFn = bool(__fastcall*)(void* aud_ent, uint64_t sound_ref, uint64_t* out_handle, void* init_params);
using AudSoundPrepareFn        = int(__fastcall*)(void* aud_sound, void* wave_slot, uint8_t allow_load, uint32_t priority);
using AudSoundPlayFn           = void(__fastcall*)(void* aud_sound);
using AudInitParamsCtorFn      = void(__fastcall*)(void* params);
using AudInitParamsDtorFn      = void(__fastcall*)(void* subobj);
using AudSoundHandleResolveFn  = void*(__fastcall*)(uint64_t* handle);
using AudSoundStopAndForgetFn  = void(__fastcall*)(void* aud_sound, uint8_t allow_release, uint32_t release_reason);

bool resolve_native_sound_ref_seh(uint8_t* base, uint32_t set_hash, uint32_t sound_hash, uint64_t* out_ref) {
    if (!base || !out_ref || set_hash == 0 || sound_hash == 0) return false;
    *out_ref = 0;
    __try {
        AudSoundSet ss{};
        ss.ptr      = nullptr;
        ss.hash     = 0;
        ss.meta_ref = 0xFFFFFFFFu;
        ss.gen      = 0;

        auto init_fn  = reinterpret_cast<AudSoundSetInitFn>(base + kAudSoundSetInitRva);
        auto find_fn  = reinterpret_cast<AudSoundSetFindFn>(base + kAudSoundSetFindRva);
        auto check_fn = reinterpret_cast<AudSoundRefCheckFn>(base + kAudSoundRefCheckRva);

        init_fn(&ss, set_hash);
        if (!ss.ptr) return false;

        uint64_t ref = 0xFFFFFFFFFFFFFFFFull;
        find_fn(ss.ptr, ss.meta_ref, &ref, sound_hash);

        // 0x05213EE0 writes a full 8-byte QWORD to out_resolved!
        uint64_t resolved = 0;
        check_fn(&ref, &resolved);
        uint32_t chk_lo = static_cast<uint32_t>(resolved & 0xFFFFFFFFull);
        if ((chk_lo - 1u) > 0xFFFFFFFCu) return false;

        *out_ref = ref;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool start_ped_phone_sound_seh(uint8_t* base, void* aud_ent, uint64_t sound_ref) {
    if (!base || !aud_ent || sound_ref == 0) return false;
    __try {
        *reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(aud_ent) + 0xA4) = sound_ref;
        auto start_fn = reinterpret_cast<AudPedPhoneStartSoundFn>(base + kAudPedPhoneStartSoundRva);
        start_fn(aud_ent);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void stop_native_preview_seh(uint8_t* base, uint64_t* handle) {
    if (!base || !handle) return;
    __try {
        auto resolve_fn = reinterpret_cast<AudSoundHandleResolveFn>(base + kAudSoundHandleResolveRva);
        auto stop_fn    = reinterpret_cast<AudSoundStopAndForgetFn>(base + kAudSoundStopAndForgetRva);
        auto set_fn     = reinterpret_cast<AudSoundHandleSetFn>(base + kAudSoundHandleSetRva);
        void* snd = resolve_fn(handle);
        if (snd) {
            stop_fn(snd, 1u, 0x7585D45Du);
        }
        set_fn(handle, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *handle = 0;
    }
}

bool play_native_preview_seh(uint8_t* base, uint64_t sound_ref, uint64_t* handle) {
    if (!base || !handle || sound_ref == 0) return false;
    __try {
        alignas(16) uint8_t params[0x3A0];
        std::memset(params, 0, sizeof(params));

        auto params_ctor = reinterpret_cast<AudInitParamsCtorFn>(base + kAudSoundInitParamsCtorRva);
        auto params_dtor = reinterpret_cast<AudInitParamsDtorFn>(base + kAudSoundInitParamsDtorRva);
        auto set_fn      = reinterpret_cast<AudSoundHandleSetFn>(base + kAudSoundHandleSetRva);
        auto create_fn   = reinterpret_cast<AudEntityCreatePersistFn>(base + kAudEntityCreatePersistRva);
        auto resolve_fn  = reinterpret_cast<AudSoundHandleResolveFn>(base + kAudSoundHandleResolveRva);
        auto prep_fn     = reinterpret_cast<AudSoundPrepareFn>(base + kAudSoundPrepareRva);
        auto play_fn     = reinterpret_cast<AudSoundPlayFn>(base + kAudSoundPlayRva);
        auto stop_fn     = reinterpret_cast<AudSoundStopAndForgetFn>(base + kAudSoundStopAndForgetRva);

        params_ctor(params);
        params[0x396] |= 4u;                                         // AllowLoad
        *reinterpret_cast<uint32_t*>(params + 0x308) = 1u;           // IsFrontend / TrackEntity
        *reinterpret_cast<uint16_t*>(params + 0x274) = 0u;           // BucketId = 0

        set_fn(handle, nullptr);
        void* fe_aud = static_cast<void*>(base + kFrontendAudioEntityRva);
        bool ok = create_fn(fe_aud, sound_ref, handle, params);
        params_dtor(params + 0x37A);
        if (!ok) return false;

        void* snd = resolve_fn(handle);
        if (!snd) return false;

        int prep_res = prep_fn(snd, nullptr, 0u, 0u);
        if (prep_res == 2) { // AUD_PREPARE_FAILED
            stop_fn(snd, 1u, 0x7585D45Du);
            set_fn(handle, nullptr);
            return false;
        }
        play_fn(snd); // 0x004A7A60: sets m_ShouldPlay = 1 so audio engine actually plays it!
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *handle = 0;
        return false;
    }
}

using ScriptCreateSoundSetFn  = int32_t(__fastcall*)(uint32_t sound_set_hash, bool flag);
using ScriptRequestSoundSetFn = void(__fastcall*)(int32_t set_handle);
using ScriptIsSoundSetReadyFn = bool(__fastcall*)(int32_t set_handle);
using ScriptReleaseSoundSetFn = void(__fastcall*)(int32_t set_handle);
using ScriptCreateSoundFn     = int32_t(__fastcall*)(int32_t set_handle, uint32_t sound_hash, void** p_managed_opts);
using ScriptPlaySoundParamsFn = void(__fastcall*)(int32_t sound_id, void** p_managed_params);
using ScriptStopSoundFn       = void(__fastcall*)(int32_t sound_id, int32_t release_ms);

struct alignas(16) ScriptSoundCreateOptsPayload {
    uint8_t  pad00[16]; // +0x00..+0x0F
    uint32_t mode;      // +0x10 (1 = stop existing & recreate)
    uint8_t  flag14;    // +0x14 (1)
    uint8_t  flag15;    // +0x15 (0)
    uint8_t  pad16[10]; // +0x16..+0x1F
};
static_assert(offsetof(ScriptSoundCreateOptsPayload, mode) == 0x10, "mode offset");
static_assert(offsetof(ScriptSoundCreateOptsPayload, flag14) == 0x14, "flag14 offset");

struct alignas(16) ScriptSoundPlayParamsPayload {
    uint32_t play_mode;   // +0x00 (0 = entity/frontend)
    uint32_t ent_lo;      // +0x04
    uint32_t ent_hi;      // +0x08
    uint32_t ent_pad_lo;  // +0x0C
    uint32_t ent_pad_hi;  // +0x10
    uint8_t  pad14[12];   // +0x14..+0x1F
    float    pos[4];      // +0x20..+0x2F (MUST be 16-byte aligned for vmovaps!)
    uint8_t  flag30;      // +0x30
    uint8_t  pad31[3];    // +0x31..+0x33
    uint32_t field34;     // +0x34
    uint8_t  flag38;      // +0x38
    uint8_t  pad39[3];    // +0x39..+0x3B
    uint32_t field3c;     // +0x3C (1)
    uint8_t  flag40;      // +0x40
    uint8_t  pad41[15];   // +0x41..+0x4F
};
static_assert(offsetof(ScriptSoundPlayParamsPayload, pos) == 0x20, "pos offset must be 0x20");
static_assert(offsetof(ScriptSoundPlayParamsPayload, field3c) == 0x3C, "field3c offset must be 0x3C");

template <typename T>
struct FakeManagedAudioArg {
    alignas(16) uint8_t lead[16]; // pass &lead[8] so (*p) + 8 == &payload (16-byte aligned!)
    T payload;
};

int32_t ensure_ringtone_soundset_seh(uint8_t* base, int32_t* io_handle, bool* out_ready) {
    if (!base || !io_handle || !out_ready) return -1;
    *out_ready = false;
    __try {
        auto create_fn = reinterpret_cast<ScriptCreateSoundSetFn>(base + kScriptCreateSoundSetRva);
        auto req_fn    = reinterpret_cast<ScriptRequestSoundSetFn>(base + kScriptRequestSoundSetRva);
        auto ready_fn  = reinterpret_cast<ScriptIsSoundSetReadyFn>(base + kScriptIsSoundSetReadyRva);
        if (*io_handle < 0) {
            *io_handle = create_fn(kSetCellphoneRingtones, false);
        }
        if (*io_handle >= 0) {
            bool rdy = ready_fn(*io_handle);
            if (!rdy) {
                req_fn(*io_handle);
                rdy = ready_fn(*io_handle);
            }
            *out_ready = rdy;
        }
        return *io_handle;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void stop_script_sound_seh(uint8_t* base, int32_t* io_sound_id) {
    if (!base || !io_sound_id || *io_sound_id < 0) return;
    __try {
        auto stop_fn = reinterpret_cast<ScriptStopSoundFn>(base + kScriptStopSoundRva);
        stop_fn(*io_sound_id, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    *io_sound_id = -1;
}

int32_t play_script_ringtone_seh(uint8_t* base, int32_t set_handle, uint32_t sound_hash) {
    if (!base || set_handle < 0 || sound_hash == 0) return -1;
    __try {
        auto create_fn = reinterpret_cast<ScriptCreateSoundFn>(base + kScriptCreateSoundRva);
        auto play_fn   = reinterpret_cast<ScriptPlaySoundParamsFn>(base + kScriptPlaySoundParamsRva);

        FakeManagedAudioArg<ScriptSoundCreateOptsPayload> opts;
        std::memset(&opts, 0, sizeof(opts));
        opts.payload.mode   = 1u;
        opts.payload.flag14 = 1u;
        void* p_opts = &opts.lead[8];

        int32_t sid = create_fn(set_handle, sound_hash, &p_opts);
        if (sid < 0) return -1;

        FakeManagedAudioArg<ScriptSoundPlayParamsPayload> params;
        std::memset(&params, 0, sizeof(params));
        params.payload.play_mode = 0u;
        params.payload.field3c   = 1u;
        void* p_params = &params.lead[8];

        play_fn(sid, &p_params);
        return sid;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void stop_player_phone_preview_seh(uint8_t* base, void* aud_ent) {
    if (!base || !aud_ent) return;
    __try {
        auto resolve_fn = reinterpret_cast<AudSoundHandleResolveFn>(base + kAudSoundHandleResolveRva);
        auto stop_fn    = reinterpret_cast<AudSoundStopAndForgetFn>(base + kAudSoundStopAndForgetRva);
        auto set_fn     = reinterpret_cast<AudSoundHandleSetFn>(base + kAudSoundHandleSetRva);
        uint64_t* hdl   = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(aud_ent) + 0xAC);
        void* snd       = resolve_fn(hdl);
        if (snd) {
            stop_fn(snd, 1u, 0x7585D45Du);
        }
        set_fn(hdl, nullptr);
        if (g_orig_stop_ring) g_orig_stop_ring(aud_ent);
        else reinterpret_cast<StopRingtoneFn>(base + kStopRingtoneRva)(aud_ent);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void* get_local_phone_aud_ent() {
    const auto& api = adapter::api();
    uint8_t* local_ped = (api.p_local_ped) ? *api.p_local_ped : nullptr;
    if (!local_ped || !api.get_ped_phone_aud_ent) return nullptr;
    return api.get_ped_phone_aud_ent(local_ped);
}

void stop_native_preview_main_thread() {
    g_native_stop_req.store(false, std::memory_order_release);
    if (!g_native_preview_active && g_native_preview_hdl == 0 && g_script_preview_sound_id < 0) return;
    uint8_t* base = adapter::game_base();
    if (base) {
        if (g_script_preview_sound_id >= 0) {
            stop_script_sound_seh(base, &g_script_preview_sound_id);
        }
        if (void* aud_ent = get_local_phone_aud_ent()) {
            stop_player_phone_preview_seh(base, aud_ent);
        }
        if (g_native_preview_hdl != 0) {
            stop_native_preview_seh(base, &g_native_preview_hdl);
        }
    } else {
        g_native_preview_hdl = 0;
        g_script_preview_sound_id = -1;
    }
    g_native_preview_active = false;
    g_native_preview_end_ms = 0;
}

void start_native_preview_main_thread(uint32_t set_hash, uint32_t sound_hash, bool is_text) {
    stop_native_preview_main_thread();
    uint8_t* base = adapter::game_base();
    if (!base) return;

    // For Cellphone_Ringtones (0x346A89AB), use GTA VI's exact Settings -> Ringtone script playback pipeline
    // (0x04C0EA10 + 0x05E90050 streams its non-resident wavebank; 0x04C0E9C0 + 0x058624F0 plays it cleanly).
    if (set_hash == kSetCellphoneRingtones) {
        bool ready = false;
        ensure_ringtone_soundset_seh(base, &g_ringtone_set_handle, &ready);
        if (g_ringtone_set_handle >= 0) {
            int32_t sid = play_script_ringtone_seh(base, g_ringtone_set_handle, sound_hash);
            if (sid >= 0) {
                g_script_preview_sound_id = sid;
                g_native_preview_active   = true;
                g_native_preview_end_ms   = GetTickCount64() + (is_text ? kTextMaxMs : 4500u);
                if (g_log) g_log("ringtone: native script preview playing (setHdl=%d ready=%d sid=%d snd=0x%08X)",
                                 g_ringtone_set_handle, ready ? 1 : 0, sid, sound_hash);
                return;
            }
            if (g_log) g_log("ringtone: native script preview failed (setHdl=%d ready=%d snd=0x%08X)",
                             g_ringtone_set_handle, ready ? 1 : 0, sound_hash);
        }
    }

    uint64_t ref = 0;
    if (!resolve_native_sound_ref_seh(base, set_hash, sound_hash, &ref)) {
        if (g_log) g_log("ringtone: native preview resolve failed (set=0x%08X snd=0x%08X)", set_hash, sound_hash);
        return;
    }
    // Play resident sounds (Stock Default Ring_Loop / Phone_SoundSet_Default text alerts) via player phone entity
    if (void* aud_ent = get_local_phone_aud_ent()) {
        stop_player_phone_preview_seh(base, aud_ent);
        if (start_ped_phone_sound_seh(base, aud_ent, ref)) {
            g_native_preview_active = true;
            g_native_preview_end_ms = GetTickCount64() + (is_text ? kTextMaxMs : 4500u);
            if (g_log) g_log("ringtone: native preview playing on player phone (set=0x%08X snd=0x%08X ref=0x%llX)", set_hash, sound_hash, (unsigned long long)ref);
            return;
        }
    }
    if (play_native_preview_seh(base, ref, &g_native_preview_hdl)) {
        g_native_preview_active = true;
        g_native_preview_end_ms = GetTickCount64() + (is_text ? kTextMaxMs : 4500u);
        if (g_log) g_log("ringtone: native preview playing on frontend (set=0x%08X snd=0x%08X ref=0x%llX)", set_hash, sound_hash, (unsigned long long)ref);
    } else if (g_log) {
        g_log("ringtone: native preview play failed (set=0x%08X snd=0x%08X ref=0x%llX)", set_hash, sound_hash, (unsigned long long)ref);
    }
}

const std::vector<AudioEntry>& active_list_locked(uint8_t mode) {
    return (mode == 1) ? g_text_entries : g_ring_entries;
}

const AudioEntry* find_entry_locked(const std::vector<AudioEntry>& list, const std::string& id_utf8) {
    if (id_utf8.empty()) return list.empty() ? nullptr : &list[0];
    std::string target = to_lower_a(id_utf8);
    for (size_t i = 1; i < list.size(); ++i) {
        if (to_lower_a(list[i].filename_utf8) == target) {
            return &list[i];
        }
    }
    return nullptr;
}

std::string find_display_for_file_locked(const std::vector<AudioEntry>& list, const std::string& id_utf8) {
    const AudioEntry* e = find_entry_locked(list, id_utf8);
    return e ? e->display_name : "Stock Default";
}

// ---- Native GTA 6 Engine Hooks -----------------------------------------------------------------
void __fastcall hk_StartPedPhoneRingtone(void* task, void* ped) {
    const auto& api = adapter::api();
    uint8_t* local_ped = (api.p_local_ped) ? *api.p_local_ped : nullptr;
    if (ped && local_ped && ped == local_ped) {
        AudioEntry sel{};
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(g_state_mtx);
            const AudioEntry* e = find_entry_locked(g_ring_entries, g_sel_ringtone);
            if (e && e->kind != EntryKind::StockDefault) {
                sel = *e;
                found = true;
            }
        }
        if (found && sel.kind == EntryKind::Silent) {
            if (task) {
                uint64_t* flags = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(task) + 0x518);
                *flags |= 0x08000000ULL;
            }
            if (g_log) g_log("ringtone: intercepted local player incoming call -> Silent");
            return;
        }
        if (found && sel.kind == EntryKind::CustomFile && !sel.full_path.empty()) {
            // Keep CTaskMobilePhone's ringing state bit intact while suppressing stock "Ring_Loop"
            if (task) {
                uint64_t* flags = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(task) + 0x518);
                *flags |= 0x08000000ULL;
            }
            if (g_log) g_log("ringtone: intercepted local player incoming call -> playing custom '%s'", sel.display_name.c_str());
            enqueue_async_play(sel.full_path, PlayMode::IncomingCall);
            return;
        }
        if (found && sel.kind == EntryKind::NativeSound && api.get_ped_phone_aud_ent) {
            uint8_t* base = adapter::game_base();
            uint64_t ref = 0;
            void* aud_ent = api.get_ped_phone_aud_ent(ped);
            if (base && aud_ent && resolve_native_sound_ref_seh(base, sel.sound_set_hash, sel.sound_name_hash, &ref)) {
                if (start_ped_phone_sound_seh(base, aud_ent, ref)) {
                    if (task) {
                        uint64_t* flags = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(task) + 0x518);
                        *flags |= 0x08000000ULL;
                    }
                    if (g_log) g_log("ringtone: intercepted local player incoming call -> playing native '%s'", sel.display_name.c_str());
                    return;
                }
            }
        }
    }
    if (g_orig_start_ring) g_orig_start_ring(task, ped);
}

void __fastcall hk_StartPedPhoneTextAlert(void* task, void* ped) {
    const auto& api = adapter::api();
    uint8_t* local_ped = (api.p_local_ped) ? *api.p_local_ped : nullptr;
    if (ped && local_ped && ped == local_ped) {
        AudioEntry sel{};
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(g_state_mtx);
            const AudioEntry* e = find_entry_locked(g_text_entries, g_sel_text);
            if (e && e->kind != EntryKind::StockDefault) {
                sel = *e;
                found = true;
            }
        }
        if (found && sel.kind == EntryKind::Silent) {
            if (task) {
                uint64_t* flags = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(task) + 0x518);
                *flags |= 0x08000000ULL;
            }
            if (g_log) g_log("ringtone: intercepted local player text alert -> Silent");
            return;
        }
        if (found && sel.kind == EntryKind::CustomFile && !sel.full_path.empty()) {
            if (task) {
                uint64_t* flags = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(task) + 0x518);
                *flags |= 0x08000000ULL;
            }
            if (g_log) g_log("ringtone: intercepted local player text alert -> playing custom '%s'", sel.display_name.c_str());
            enqueue_async_play(sel.full_path, PlayMode::TextAlert);
            return;
        }
        if (found && sel.kind == EntryKind::NativeSound && api.get_ped_phone_aud_ent) {
            uint8_t* base = adapter::game_base();
            uint64_t ref = 0;
            void* aud_ent = api.get_ped_phone_aud_ent(ped);
            if (base && aud_ent && resolve_native_sound_ref_seh(base, sel.sound_set_hash, sel.sound_name_hash, &ref)) {
                if (start_ped_phone_sound_seh(base, aud_ent, ref)) {
                    if (task) {
                        uint64_t* flags = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(task) + 0x518);
                        *flags |= 0x08000000ULL;
                    }
                    if (g_log) g_log("ringtone: intercepted local player text alert -> playing native '%s'", sel.display_name.c_str());
                    return;
                }
            }
        }
    }
    if (g_orig_start_text) g_orig_start_text(task, ped);
}

void __fastcall hk_StopRingtone(void* aud_ent) {
    if (g_orig_stop_ring) g_orig_stop_ring(aud_ent);
    if (g_incoming_call_active.load(std::memory_order_acquire) && aud_ent) {
        const auto& api = adapter::api();
        uint8_t* local_ped = (api.p_local_ped) ? *api.p_local_ped : nullptr;
        if (local_ped && api.get_ped_phone_aud_ent) {
            uint8_t* local_aud = api.get_ped_phone_aud_ent(local_ped);
            if (local_aud == aud_ent) {
                stop_playback_internal(false, true);
            }
        }
    }
}

void install_ringtone_hooks() {
    if (adapter::diag_has("no_ringtone_hooks")) return;
    uint8_t* base = adapter::game_base();
    if (!base) return;
    g_hook_page = adapter::hooks::alloc_exec_page(0x1000);
    if (!g_hook_page) return;

    void* orig1 = nullptr;
    void* orig2 = nullptr;
    void* orig3 = nullptr;
    g_target_ring = base + kStartPedPhoneRingtoneRva;
    g_target_text = base + kStartPedPhoneTextAlertRva;
    g_target_stop = base + kStopRingtoneRva;

    bool ok1 = adapter::hooks::install_abs_detour(
        g_target_ring, kStartRingtonePrologue, sizeof(kStartRingtonePrologue),
        g_hook_page + 0x000, reinterpret_cast<const void*>(&hk_StartPedPhoneRingtone),
        g_saved_ring, &orig1);
    if (ok1) g_orig_start_ring = reinterpret_cast<StartPedPhoneFn>(orig1);

    bool ok2 = adapter::hooks::install_abs_detour(
        g_target_text, kStartRingtonePrologue, sizeof(kStartRingtonePrologue),
        g_hook_page + 0x080, reinterpret_cast<const void*>(&hk_StartPedPhoneTextAlert),
        g_saved_text, &orig2);
    if (ok2) g_orig_start_text = reinterpret_cast<StartPedPhoneFn>(orig2);

    bool ok3 = adapter::hooks::install_abs_detour(
        g_target_stop, kStopRingtonePrologue, sizeof(kStopRingtonePrologue),
        g_hook_page + 0x100, reinterpret_cast<const void*>(&hk_StopRingtone),
        g_saved_stop, &orig3);
    if (ok3) g_orig_stop_ring = reinterpret_cast<StopRingtoneFn>(orig3);

    if (g_log) {
        g_log("ringtone: hooks installed (ring=%d text=%d stop=%d)", ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0);
    }
}

void scan_dir_into(const std::wstring& dir, std::vector<AudioEntry>& out, std::unordered_map<std::string, bool>& seen) {
    if (dir.empty()) return;
    WIN32_FIND_DATAW fd{};
    std::wstring pat = dir + L"\\*";
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring fname = fd.cFileName;
        if (!is_supported_audio_ext(fname)) continue;
        std::string u8 = wide_to_utf8(fname);
        std::string key = to_lower_a(u8);
        if (seen.find(key) != seen.end()) continue;
        seen[key] = true;
        AudioEntry e;
        e.kind          = EntryKind::CustomFile;
        e.filename_utf8 = u8;
        e.display_name  = make_display_name(fname);
        e.full_path     = dir + L"\\" + fname;
        out.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

} // namespace

void ringtone_init(LogFn log, const std::wstring& imedia_dir) {
    if (g_inited.exchange(true, std::memory_order_acq_rel)) return;
    g_log = log;
    g_shutdown.store(false, std::memory_order_release);

    // Store custom ringtones inside <imedia_dir>\ringtones\ (e.g. plugins\iMedia\ringtones\ or mods\iMedia\ringtones\)
    if (!imedia_dir.empty()) {
        std::wstring base_dir = imedia_dir;
        while (!base_dir.empty() && (base_dir.back() == L'\\' || base_dir.back() == L'/')) base_dir.pop_back();
        g_imedia_ringtone_dir = base_dir + L"\\ringtones";
        g_mods_ringtone_dir   = base_dir + L"\\ringtone"; // silent legacy fallback inside iMedia\ (not auto-created)
        CreateDirectoryW(g_imedia_ringtone_dir.c_str(), nullptr);
    }

    ringtone_rescan();

    g_wave_wake_evt   = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_decode_wake_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_wave_thread     = CreateThread(nullptr, 0, wave_worker_proc, nullptr, 0, nullptr);
    g_decode_thread   = CreateThread(nullptr, 0, decode_worker_proc, nullptr, 0, nullptr);

    install_ringtone_hooks();

    if (g_log) {
        g_log("ringtone: initialized dir='%s' (%zu ringtones, %zu text alerts)",
              wide_to_utf8(g_imedia_ringtone_dir).c_str(), g_ring_entries.size(), g_text_entries.size());
    }
}

void ringtone_shutdown() {
    if (!g_inited.exchange(false, std::memory_order_acq_rel)) return;
    g_shutdown.store(true, std::memory_order_release);
    stop_playback_internal(false, false);
    g_native_stop_req.store(true, std::memory_order_release);
    if (g_wave_wake_evt) SetEvent(g_wave_wake_evt);
    if (g_decode_wake_evt) SetEvent(g_decode_wake_evt);
    if (g_wave_thread) { WaitForSingleObject(g_wave_thread, 1000); CloseHandle(g_wave_thread); g_wave_thread = nullptr; }
    if (g_decode_thread) { WaitForSingleObject(g_decode_thread, 1000); CloseHandle(g_decode_thread); g_decode_thread = nullptr; }
    if (g_wave_wake_evt) { CloseHandle(g_wave_wake_evt); g_wave_wake_evt = nullptr; }
    if (g_decode_wake_evt) { CloseHandle(g_decode_wake_evt); g_decode_wake_evt = nullptr; }
}

void ringtone_rescan() {
    std::vector<AudioEntry> custom_files;
    std::unordered_map<std::string, bool> seen;
    scan_dir_into(g_imedia_ringtone_dir, custom_files, seen);
    scan_dir_into(g_mods_ringtone_dir, custom_files, seen);
    if (custom_files.size() > 1) {
        std::sort(custom_files.begin(), custom_files.end(), [](const AudioEntry& a, const AudioEntry& b) {
            return to_lower_a(a.display_name) < to_lower_a(b.display_name);
        });
    }

    // Ringtone list: Stock Default -> Custom files -> Silent + 10 Native GTA 6 Ringtones (exact in-game names)
    std::vector<AudioEntry> ring_list;
    ring_list.reserve(2 + custom_files.size() + sizeof(kNativeRingtones) / sizeof(kNativeRingtones[0]));
    ring_list.push_back(AudioEntry{EntryKind::StockDefault, "", "Stock Default", L"", kSetPedPhoneDefault, 0x40CAC53Bu});
    for (const auto& c : custom_files) ring_list.push_back(c);
    ring_list.push_back(AudioEntry{EntryKind::Silent, "native:Silent", "Silent", L"", 0u, 0u});
    for (const auto& n : kNativeRingtones) {
        ring_list.push_back(AudioEntry{EntryKind::NativeSound, n.id, n.label, L"", n.set_hash, n.sound_hash});
    }

    // Text Alert list: Stock Default -> Custom files -> Silent + 4 Native GTA 6 Text Alerts
    std::vector<AudioEntry> text_list;
    text_list.reserve(2 + custom_files.size() + sizeof(kNativeTextAlerts) / sizeof(kNativeTextAlerts[0]));
    text_list.push_back(AudioEntry{EntryKind::StockDefault, "", "Stock Default", L"", kSetPedPhoneDefault, 0x2E6C3E0Au});
    for (const auto& c : custom_files) text_list.push_back(c);
    text_list.push_back(AudioEntry{EntryKind::Silent, "native:Silent", "Silent", L"", 0u, 0u});
    for (const auto& n : kNativeTextAlerts) {
        text_list.push_back(AudioEntry{EntryKind::NativeSound, n.id, n.label, L"", n.set_hash, n.sound_hash});
    }

    std::lock_guard<std::mutex> lk(g_state_mtx);
    g_ring_entries = std::move(ring_list);
    g_text_entries = std::move(text_list);
    const auto& cur_list = active_list_locked(g_ui_mode);
    int total_pages = std::max(1, ((int)cur_list.size() + kRowsPerPage - 1) / kRowsPerPage);
    if (g_ui_page >= total_pages) g_ui_page = total_pages - 1;
    if (g_ui_page < 0) g_ui_page = 0;
}

void ringtone_set_saved_files(const char* ringtone_utf8, const char* text_tone_utf8) {
    std::lock_guard<std::mutex> lk(g_state_mtx);
    g_sel_ringtone = ringtone_utf8 ? ringtone_utf8 : "";
    g_sel_text     = text_tone_utf8 ? text_tone_utf8 : "";
}

std::string ringtone_get_saved_ringtone() {
    std::lock_guard<std::mutex> lk(g_state_mtx);
    return g_sel_ringtone;
}

std::string ringtone_get_saved_text_tone() {
    std::lock_guard<std::mutex> lk(g_state_mtx);
    return g_sel_text;
}

void ringtone_ui_on_open() {
    ringtone_rescan();
    {
        std::lock_guard<std::mutex> lk(g_state_mtx);
        g_ui_page = 0;
    }
    ringtone_preview_stop();
}

void ringtone_ui_on_close() {
    ringtone_preview_stop();
}

void ringtone_ui_toggle_mode(int delta) {
    ringtone_preview_stop();
    std::lock_guard<std::mutex> lk(g_state_mtx);
    g_ui_mode = (uint8_t)(((int)g_ui_mode + (delta >= 0 ? 1 : 1)) & 1);
    g_ui_page = 0;
}

void ringtone_ui_step_page(int delta) {
    ringtone_preview_stop();
    std::lock_guard<std::mutex> lk(g_state_mtx);
    const auto& list = active_list_locked(g_ui_mode);
    int total_pages = std::max(1, ((int)list.size() + kRowsPerPage - 1) / kRowsPerPage);
    if (total_pages <= 1) return;
    g_ui_page = (g_ui_page + delta + total_pages) % total_pages;
}

void ringtone_ui_on_slot_focused(int slot_idx) {
    AudioEntry entry{};
    RingtoneKind kind = RingtoneKind::Ringtone;
    {
        std::lock_guard<std::mutex> lk(g_state_mtx);
        kind = (g_ui_mode == 1) ? RingtoneKind::TextAlert : RingtoneKind::Ringtone;
        const auto& list = active_list_locked(g_ui_mode);
        int idx = g_ui_page * kRowsPerPage + slot_idx;
        if (slot_idx < 0 || slot_idx >= kRowsPerPage || idx < 0 || idx >= (int)list.size()) {
            return;
        }
        entry = list[(size_t)idx];
    }

    // Stop any previous preview immediately (custom waveOut + native frontend handle on next main-thread tick)
    stop_playback_internal(true, false);
    g_native_stop_req.store(true, std::memory_order_release);

    std::lock_guard<std::mutex> lk(g_req_mtx);
    if (entry.kind == EntryKind::Silent) {
        g_pending_preview = false;
        g_pending_preview_is_native = false;
        g_pending_preview_path.clear();
        return;
    }
    g_pending_preview       = true;
    g_pending_preview_at_ms = GetTickCount64() + kPreviewDebounceMs;
    g_pending_preview_kind  = kind;
    if (entry.kind == EntryKind::CustomFile) {
        g_pending_preview_is_native  = false;
        g_pending_preview_set_hash   = 0;
        g_pending_preview_sound_hash = 0;
        g_pending_preview_path       = entry.full_path;
    } else {
        g_pending_preview_is_native  = true;
        g_pending_preview_set_hash   = entry.sound_set_hash;
        g_pending_preview_sound_hash = entry.sound_name_hash;
        g_pending_preview_path.clear();
    }
}

bool ringtone_ui_on_slot_selected(int slot_idx) {
    AudioEntry entry{};
    RingtoneKind kind = RingtoneKind::Ringtone;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(g_state_mtx);
        kind = (g_ui_mode == 1) ? RingtoneKind::TextAlert : RingtoneKind::Ringtone;
        const auto& list = active_list_locked(g_ui_mode);
        int idx = g_ui_page * kRowsPerPage + slot_idx;
        if (slot_idx < 0 || slot_idx >= kRowsPerPage || idx < 0 || idx >= (int)list.size()) {
            return false;
        }
        entry = list[(size_t)idx];
        std::string& dst = (kind == RingtoneKind::TextAlert) ? g_sel_text : g_sel_ringtone;
        if (dst != entry.filename_utf8) {
            dst = entry.filename_utf8;
            changed = true;
        }
    }
    // Also trigger an immediate preview when clicking A so selecting any sound always gives audio feedback
    stop_playback_internal(true, false);
    g_native_stop_req.store(true, std::memory_order_release);
    if (entry.kind != EntryKind::Silent) {
        std::lock_guard<std::mutex> lk(g_req_mtx);
        g_pending_preview       = true;
        g_pending_preview_at_ms = GetTickCount64(); // immediate on next main-thread tick
        g_pending_preview_kind  = kind;
        if (entry.kind == EntryKind::CustomFile) {
            g_pending_preview_is_native  = false;
            g_pending_preview_set_hash   = 0;
            g_pending_preview_sound_hash = 0;
            g_pending_preview_path       = entry.full_path;
        } else {
            g_pending_preview_is_native  = true;
            g_pending_preview_set_hash   = entry.sound_set_hash;
            g_pending_preview_sound_hash = entry.sound_name_hash;
            g_pending_preview_path.clear();
        }
    }
    if (g_log) {
        g_log("ringtone: selected %s -> '%s'",
              (kind == RingtoneKind::TextAlert) ? "TextAlert" : "Ringtone",
              entry.display_name.c_str());
    }
    return changed;
}

RingtoneUiSnapshot ringtone_ui_snapshot() {
    RingtoneUiSnapshot s{};
    std::lock_guard<std::mutex> lk(g_state_mtx);
    const auto& list = active_list_locked(g_ui_mode);
    s.mode = g_ui_mode;
    s.total_items = std::max(1, (int)list.size());
    s.total_pages = std::max(1, (s.total_items + kRowsPerPage - 1) / kRowsPerPage);
    if (g_ui_page >= s.total_pages) g_ui_page = s.total_pages - 1;
    if (g_ui_page < 0) g_ui_page = 0;
    s.page = g_ui_page;

    const std::string& cur_sel = (g_ui_mode == 1) ? g_sel_text : g_sel_ringtone;
    const std::string cur_sel_lc = to_lower_a(cur_sel);
    copy_str(s.mode_label, sizeof(s.mode_label), (g_ui_mode == 1) ? "<  Text Alert  >" : "<  Ringtone  >");
    copy_str(s.active_label, sizeof(s.active_label), find_display_for_file_locked(list, cur_sel));

    std::string main_rt_disp = find_display_for_file_locked(g_ring_entries, g_sel_ringtone);
    if (main_rt_disp == "Stock Default") main_rt_disp = "Default";
    if (main_rt_disp.size() > 18) { main_rt_disp.resize(15); main_rt_disp += "..."; }
    copy_str(s.main_row_val, sizeof(s.main_row_val), main_rt_disp + "  >");

    char foot[160]{};
    if (s.total_pages > 1) {
        std::snprintf(foot, sizeof(foot), "Page %d/%d  |  L/R: Page  |  A: Select  |  B: Back", s.page + 1, s.total_pages);
    } else {
        std::snprintf(foot, sizeof(foot), "Highlight: Auto-Preview  |  A: Select  |  B: Back");
    }
    copy_str(s.footer_hint, sizeof(s.footer_hint), foot);

    const int base = s.page * kRowsPerPage;
    s.visible_count = std::clamp((int)list.size() - base, 1, kRowsPerPage);
    s.active_slot_on_page = 99;
    for (int i = 0; i < kRowsPerPage; ++i) {
        int idx = base + i;
        if (idx < (int)list.size()) {
            copy_str(s.slot_names[i], sizeof(s.slot_names[i]), list[(size_t)idx].display_name);
            bool match = (cur_sel.empty() && idx == 0) ||
                         (!cur_sel.empty() && idx > 0 && to_lower_a(list[(size_t)idx].filename_utf8) == cur_sel_lc);
            if (match) s.active_slot_on_page = i;
        } else {
            copy_str(s.slot_names[i], sizeof(s.slot_names[i]), " ");
        }
    }
    return s;
}

void ringtone_preview_stop() {
    {
        std::lock_guard<std::mutex> lk(g_req_mtx);
        g_pending_preview = false;
        g_pending_preview_is_native = false;
        g_pending_preview_set_hash = 0;
        g_pending_preview_sound_hash = 0;
        g_pending_preview_path.clear();
        // Cancel any in-flight preview decode
        if (g_decode_req_valid && (g_decode_req_mode == PlayMode::PreviewRing || g_decode_req_mode == PlayMode::PreviewText)) {
            g_decode_req_valid = false;
            ++g_decode_req_gen;
        }
    }
    stop_playback_internal(true, false);
    g_native_stop_req.store(true, std::memory_order_release);
}

void ringtone_tick(bool phone_up, bool rt_page_open) {
    if (!g_inited.load(std::memory_order_acquire)) return;

    const bool paused = adapter::is_audio_engine_paused();
    g_play_paused.store(paused, std::memory_order_relaxed);

    // Keep Cellphone_Ringtones (0x346A89AB) wavebank streamed in whenever Settings -> Ringtone is open
    // or a native Cellphone_Ringtone_* is selected (so both previews and incoming calls are instantly audible!).
    bool need_rt_bank = rt_page_open;
    if (!need_rt_bank) {
        std::lock_guard<std::mutex> lk(g_state_mtx);
        if (g_sel_ringtone.rfind("native:Cellphone_Ringtone_", 0) == 0) {
            need_rt_bank = true;
        }
    }
    bool rt_bank_ready = false;
    if (need_rt_bank) {
        if (uint8_t* base = adapter::game_base()) {
            ensure_ringtone_soundset_seh(base, &g_ringtone_set_handle, &rt_bank_ready);
            if (rt_bank_ready && !g_ringtone_set_ready_logged) {
                g_ringtone_set_ready_logged = true;
                if (g_log) g_log("ringtone: Cellphone_Ringtones wavebank loaded (setHdl=%d)", g_ringtone_set_handle);
            }
        }
    }

    // Handle any cross-thread request to stop the active native preview handle
    if (g_native_stop_req.exchange(false, std::memory_order_acq_rel)) {
        stop_native_preview_main_thread();
    }

    // Stop preview immediately if phone closes, user leaves Settings -> Ringtone, or game is paused
    if (!phone_up || !rt_page_open) {
        ringtone_preview_stop();
        stop_native_preview_main_thread();
    } else if (paused) {
        if (g_native_preview_active) {
            stop_native_preview_main_thread();
        }
    } else {
        // Auto-stop native preview after timeout
        if (g_native_preview_active && GetTickCount64() >= g_native_preview_end_ms) {
            stop_native_preview_main_thread();
        }

        // Fire debounced auto-preview (defer slightly if Cellphone_Ringtones bank is still streaming in)
        bool fire = false;
        bool fire_native = false;
        uint32_t fire_set = 0;
        uint32_t fire_snd = 0;
        std::wstring fire_path;
        RingtoneKind fire_kind = RingtoneKind::Ringtone;
        {
            std::lock_guard<std::mutex> lk(g_req_mtx);
            ULONGLONG now_ms = GetTickCount64();
            if (g_pending_preview && now_ms >= g_pending_preview_at_ms) {
                bool wait_bank = (g_pending_preview_is_native &&
                                  g_pending_preview_set_hash == kSetCellphoneRingtones &&
                                  !rt_bank_ready &&
                                  (now_ms - g_pending_preview_at_ms) < 2000ULL);
                if (!wait_bank) {
                    fire = true;
                    fire_native = g_pending_preview_is_native;
                    fire_set    = g_pending_preview_set_hash;
                    fire_snd    = g_pending_preview_sound_hash;
                    fire_path   = g_pending_preview_path;
                    fire_kind   = g_pending_preview_kind;
                    g_pending_preview = false;
                }
            }
        }
        if (fire) {
            if (fire_native) {
                start_native_preview_main_thread(fire_set, fire_snd, fire_kind == RingtoneKind::TextAlert);
            } else if (!fire_path.empty()) {
                enqueue_async_play(fire_path, (fire_kind == RingtoneKind::TextAlert) ? PlayMode::PreviewText : PlayMode::PreviewRing);
            }
        }
    }

    // Watchdog: if incoming-call ringtone is playing, verify CTaskMobilePhone is still ringing
    if (g_incoming_call_active.load(std::memory_order_acquire)) {
        const auto& api = adapter::api();
        uint8_t* local_ped = (api.p_local_ped) ? *api.p_local_ped : nullptr;
        bool still_ringing = false;
        if (local_ped && api.get_active_phone_task) {
            uint8_t* task = static_cast<uint8_t*>(api.get_active_phone_task(local_ped));
            if (task) {
                uint64_t flags = *reinterpret_cast<const uint64_t*>(task + 0x518);
                if ((flags & 0x08000000ULL) != 0) still_ringing = true;
            }
        }
        if (!still_ringing) {
            stop_playback_internal(false, true);
        }
    }
}

} // namespace fm
