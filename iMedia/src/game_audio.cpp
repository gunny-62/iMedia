// game_audio.cpp  --  see game_audio.hpp.
#include "game_audio.hpp"
#include "game_adapter.hpp"
#include "audio_fx.hpp"
#include "wheel_probe.hpp"   // find_game_base

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fm {
namespace {

#include "station_table.inc"   // generated from the research catalog: audio.rpf offset -> station, song, length

// legacyI 1.0.2.1: where xapu.dll!XApuEnqueueCommand's address is kept in the game's import table.
constexpr uintptr_t kEnqueueIatRva = adapter::rva::platform::kXApuEnqueueIat;
// ... and xapu.dll!XApuDequeueResult's. The decoded sound is changed when the game collects it here: a
// runner may decode on its own threads after XApuEnqueueCommand returns (LARP_AUDIO_ASYNC), and
// then only a result the game dequeues is sure to hold the decoded packet.
constexpr uintptr_t kDequeueIatRva = adapter::rva::platform::kXApuDequeueIat;
constexpr uint32_t kActivate = 1, kDeactivate = 2, kProcess = 3;
constexpr unsigned kRate = 48000;                  // the game's decode rate
constexpr size_t kRing = kRate * 16;               // 16 s of your music, stereo
// XApu bursts ~6 packets (120 ms) on stream start; keeping kLead = 520 ms (and kFlushRebuf = 320 ms)
// maintains a rock-solid ~280-360 ms live safety cushion in g_ring so Windows scheduler jitter never underruns!
constexpr uint64_t kLead = kRate * 52 / 100;         // 520 ms initial stream lead
constexpr uint64_t kTooOld = kRate * 95 / 100;       // re-center cleanly if a stream ever lags >950 ms behind live write head
constexpr uint64_t kFlushRebuf = kRate * 32 / 100;   // 320 ms cushion after explicit skip/flush/seek
constexpr uint64_t kUnderrunRebuf = kRate * 28 / 100;// 280 ms smooth recovery if a mid-song underrun ever occurs
constexpr float kSameLength = 0.2f;                // seconds
constexpr uint8_t kCustomSource = 1;               // Custom's songs come from radio_back_country

using ConnectFn = HRESULT (*)(const uint8_t* input, void* output, void** handle);
using EnqueueFn = HRESULT (*)(void* handle, const uint8_t* command, uint32_t* total);
using DequeueFn = HRESULT (*)(void* handle, uint8_t* result);

LogFn g_log = nullptr;
void** g_conn_slot = nullptr;
std::atomic<ConnectFn> g_conn_next{nullptr};
void** g_slot = nullptr;
std::atomic<EnqueueFn> g_next{nullptr};
void** g_dq_slot = nullptr;
std::atomic<DequeueFn> g_dq_next{nullptr};
std::atomic<bool> g_on{false};

struct ConnInfo {
    uint32_t process = 0;
    uint32_t chunk = 0;
    uint32_t options = 0;
};
std::mutex g_conn_mu;
std::unordered_map<void*, ConnInfo> g_conns;

// ---- fingerprints: crc32(previous packet) << 32 | crc32(packet) -> catalog item (1-based) ----
std::vector<std::pair<uint64_t, uint32_t>> g_index;
uint32_t g_crc[256];

void crc_init()
{
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        g_crc[i] = c;
    }
}

uint32_t crc32(const uint8_t* p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = g_crc[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// The DJ's own recordings (dj-index.lsix, made from the game's audio files by make_dj_index.py):
// 1 = Back Country's DJ lines at the end of songs. (2 was taken for song intros, but that part of the
// game's files is its horn and car alarm bank; the list no longer contains it.)
std::vector<std::pair<uint64_t, uint32_t>> g_dj_index;

uint32_t index_find(const std::vector<std::pair<uint64_t, uint32_t>>& index, uint64_t key)
{
    auto it = std::lower_bound(index.begin(), index.end(), std::make_pair(key, 0u));
    return it != index.end() && it->first == key ? it->second : 0;
}
uint32_t index_find(uint64_t key) { return index_find(g_index, key); }

bool load_index(const std::wstring& path, std::vector<std::pair<uint64_t, uint32_t>>& g_index)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    static const char kMagic[8] = {'L', 'S', 'I', 'X', 1, 0, 0, 0};
    char hdr[12] = {};
    uint32_t n = 0;
    bool ok = fread(hdr, 1, 12, f) == 12 && memcmp(hdr, kMagic, 8) == 0;
    if (ok) {
        memcpy(&n, hdr + 8, 4);
        std::vector<uint8_t> raw((size_t)n * 12);
        ok = n > 0 && fread(raw.data(), 1, raw.size(), f) == raw.size();
        if (ok) {
            g_index.resize(n);
            for (uint32_t i = 0; i < n; ++i) {
                memcpy(&g_index[i].first, &raw[(size_t)i * 12], 8);
                memcpy(&g_index[i].second, &raw[(size_t)i * 12 + 8], 4);
            }
            if (!std::is_sorted(g_index.begin(), g_index.end())) std::sort(g_index.begin(), g_index.end());
        }
    }
    fclose(f);
    return ok;
}

// ---- song lengths ----
constexpr size_t kStations = sizeof(kStationHashes) / sizeof(kStationHashes[0]);
constexpr size_t kItems = sizeof(kCatalog) / sizeof(kCatalog[0]);
std::atomic<float> g_custom_len{0.0f};
std::atomic<float> g_station_len[kStations];

std::atomic<unsigned long long> g_custom_song_ms{0};   // when Custom's current song started (tick time)
std::atomic<unsigned long long> g_custom_play_start_ms{0}; // when Custom playback turned on
std::atomic<bool> g_custom_playing{false};              // Custom is heard (your car or a speaker near you)
std::atomic<bool> g_suppress_wanted_score{false};       // Suppress un-indexed stereo interactive chase/panic score stems while Custom plays
std::atomic<bool> g_ihack_near{false};                  // Active iHack hijacked world/store/vehicle source near player
std::atomic<bool> g_ihack_venue_hijacked{false};        // Player is inside an interior venue whose audio is hijacked
std::atomic<float> g_master_vol{1.0f};                  // iMedia volume (0..1) for hijacked store speakers
std::atomic<bool> g_game_paused{false};                 // Pause Menu / Pause Map / Frontend active
std::atomic<unsigned long long> g_script_hb_ms{0};      // Last unpaused script_main heartbeat (GetTickCount64)
std::atomic<bool> g_was_paused_xapu{false};             // Latched while XApu muted for Pause/Map so resume flushes stale tail
std::atomic<float> g_bass_rumble_out{0.0f};             // [0..1] real-time bass/kick haptics strength for ShakePadFromAudio
std::atomic<unsigned long long> g_bass_rumble_ms{0};    // Timestamp of latest audible bass/kick sample block
std::atomic<long long> g_dj_muted{0};

struct BassHapticsDetector {
    float lp1 = 0.0f;        // ~110 Hz 1st pole
    float lp2 = 0.0f;        // ~110 Hz 2nd pole (clean sub/kick isolation, -24 dB/oct above mids/vocals)
    float sub_lp = 0.0f;     // ~65 Hz deep 808 sub pole
    float fast_env = 0.0f;   // 2.5 ms attack / 38 ms decay kick envelope
    float slow_Base = 0.0f;  // 145 ms adaptive floor so steady basslines don't buzz endlessly while kicks punch
    float fast_sub = 0.0f;   // 4 ms attack / 50 ms decay sub envelope
    float slow_sub = 0.0f;   // 160 ms adaptive sub floor so sustained 808 drones settle instead of shaking nonstop
    float rumble_hold = 0.0f;// Crisp 30 ms tactile motor release

    void reset() {
        lp1 = lp2 = sub_lp = fast_env = slow_Base = fast_sub = slow_sub = rumble_hold = 0.0f;
    }

    float process_block(const float* l, const float* r, size_t frames, unsigned rate, float vol_scale) {
        if (!frames || !rate || vol_scale <= 0.001f) {
            rumble_hold = 0.0f;
            return 0.0f;
        }
        const float sr = static_cast<float>(std::clamp(rate, 8000u, 192000u));
        const float a110 = 1.0f - std::exp(-2.0f * 3.14159265f * 110.0f / sr);
        const float a65  = 1.0f - std::exp(-2.0f * 3.14159265f * 65.0f / sr);
        const float att_fast = 1.0f - std::exp(-1.0f / (0.0024f * sr));
        const float dec_fast = 1.0f - std::exp(-1.0f / (0.0360f * sr));
        const float att_slow = 1.0f - std::exp(-1.0f / (0.1450f * sr));
        const float dec_slow = 1.0f - std::exp(-1.0f / (0.0850f * sr));
        const float att_sub  = 1.0f - std::exp(-1.0f / (0.0040f * sr));
        const float dec_sub  = 1.0f - std::exp(-1.0f / (0.0480f * sr));
        const float rel_hold = 1.0f - std::exp(-1.0f / (0.0300f * sr));

        float peak_strength = 0.0f;
        for (size_t i = 0; i < frames; ++i) {
            const float mono = 0.5f * (l ? (r ? (l[i] + r[i]) : (2.0f * l[i])) : 0.0f);
            lp1 += (mono - lp1) * a110;
            lp2 += (lp1 - lp2) * a110;
            sub_lp += (lp2 - sub_lp) * a65;

            const float bass_mag = std::fabs(lp2);
            const float sub_mag  = std::fabs(sub_lp);
            fast_env += (bass_mag - fast_env) * ((bass_mag > fast_env) ? att_fast : dec_fast);
            slow_Base += (fast_env - slow_Base) * ((fast_env > slow_Base) ? att_slow : dec_slow);
            fast_sub += (sub_mag - fast_sub) * ((sub_mag > fast_sub) ? att_sub : dec_sub);
            slow_sub += (fast_sub - slow_sub) * ((fast_sub > slow_sub) ? att_slow : dec_slow);

            // Isolate real kick transients & fresh 808 hits above the sustained low-end floor so bass-heavy tracks
            // feel clean, tight, and natural without continuous buzzing or overpowering motor shake:
            const float kick_transient = (std::max)(0.0f, fast_env - 0.85f * slow_Base);
            const float sub_transient  = (std::max)(0.0f, fast_sub - 0.78f * slow_sub);
            const float raw_drive = (kick_transient * 1.95f + sub_transient * 0.90f + sub_mag * 0.16f) *
                                    std::clamp(vol_scale, 0.0f, 1.05f);

            float target = 0.0f;
            if (raw_drive > 0.115f) {
                const float norm = std::clamp((raw_drive - 0.115f) / 0.42f, 0.0f, 1.0f);
                target = 0.13f + 0.29f * std::pow(norm, 0.85f);
            }
            if (target >= rumble_hold) {
                rumble_hold = target;
            } else {
                rumble_hold += (target - rumble_hold) * rel_hold;
                if (rumble_hold < 0.035f) rumble_hold = 0.0f;
            }
            if (rumble_hold > peak_strength) peak_strength = rumble_hold;
        }
        return std::clamp(peak_strength, 0.0f, 0.42f);
    }
};
std::mutex g_bass_mu;
BassHapticsDetector g_bass_det;

bool is_xapu_paused_now(unsigned long long now_ms) {
    if (g_game_paused.load(std::memory_order_relaxed)) return true;
    if (adapter::is_audio_engine_paused()) return true;
    const unsigned long long hb = g_script_hb_ms.load(std::memory_order_relaxed);
    // ViceHook suspends script_main() immediately on Pause Menu / Pause Map: if script ticks stalled >120 ms, mute XApu at once!
    if (hb != 0 && now_ms > hb && (now_ms - hb) > 120ULL) return true;
    return false;
}

// Test builds: every packet that matches the DJ list goes to dj-matches.txt, so recordings that aren't the
// DJ (horn, siren, alarm) can be found and taken out of dj-index.lsix.
#ifndef IMEDIACR_DJ_MATCH_LOG
#define IMEDIACR_DJ_MATCH_LOG 0
#endif
FILE* g_match_file = nullptr;
long g_match_lines = 0;
constexpr long kMaxMatchLines = 200000;

void match_note(uint64_t stream_key, uint64_t key, uint32_t which, double into, const char* action)
{
    if (!g_match_file || g_match_lines >= kMaxMatchLines) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::fprintf(g_match_file, "%02d:%02d:%02d.%03d stream=%016llx key=%016llx kind=%s into=%.1f len=%.1f custom=%d %s\n",
                 t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, (unsigned long long)stream_key,
                 (unsigned long long)key, which == 1 ? "end" : "intro", into, g_custom_len.load(),
                 g_custom_playing.load() ? 1 : 0, action);
    ++g_match_lines;
    std::fflush(g_match_file);   // matches are rare now; keep each one even if the game is closed abruptly
}

// 0: not Custom's song. 1: Custom's song. 2: Custom's song, but a real station plays the very same song
// right now (Custom shares Back Country's songs), so the stream could be either.
int is_custom_song(float len)
{
    const float c = g_custom_len.load();
    // The game's length for the playing song is a little under the catalog's (about 0.05-0.1 s).
    const float dc = std::fabs(c - len);
    if (len <= 0 || c <= 0 || dc > kSameLength) return 0;
    int result = 1;
    for (size_t i = 0; i < kStations; ++i) {
        const float v = g_station_len[i].load();
        if (v <= 0) continue;
        if (std::fabs(v - c) < 0.02f) result = 2;            // the same song as Custom's, on a real station
        else if (std::fabs(v - len) <= dc) return 0;         // another station's song of nearly the same length
    }
    return result;
}

// ---- your music: a ring of stereo float at 48 kHz ----
std::mutex g_ring_mu;
std::vector<float> g_ring(kRing * 2);
uint64_t g_written = 0;            // frames written so far
uint64_t g_flush_at = 0;           // frame where the newest song / skip starts
uint64_t g_shared_cursor = 0;      // shared read position driven by the primary active custom stream
uint64_t g_shared_cursor_start = 0;// start cursor of the latest primary packet (keeps multi-speaker venue streams sample-aligned)
uint64_t g_primary_stream_key = 0; // sticky primary stream key so secondary venue speakers never leapfrog g_shared_cursor
unsigned long long g_shared_cursor_ms = 0;
bool g_shared_cursor_valid = false;
uint64_t g_burst_ref_cursor = 0;   // primary stream cursor at start of latest XApu prefetch burst
unsigned long long g_burst_ref_ms = 0;
uint32_t g_xapu_prefetch_ms = 0;   // measured XApu burst prefetch depth (ms) beyond real-time drain
unsigned g_in_rate = 0;
double g_in_pos = 1.0;             // resampler read position in g_work
std::vector<float> g_work;         // last 3 input frames, then the new ones (stereo)

// ---- decode streams ----
struct Stream {
    bool have_prev = false;
    uint32_t prev_crc = 0;
    bool custom = false;
    bool cursor_set = false;
    bool starved = false;
    bool flush_wait = false;
    uint32_t fade_in = 0;
    uint64_t cursor = 0;
    double frac = 0.0;
    // Packets, matched and replaced ones (counters), the catalog item it plays, its channels.
    uint32_t packets = 0, matched = 0, replaced = 0, item = 0, ch = 0;
    bool dj = false;                 // silenced as Custom's DJ
    bool was_custom = false;
    bool was_carrying = false;       // true while dj_carry is actively feeding music on a muted DJ stream
    bool dj_noted = false;           // "left alone" logged once
    unsigned long long start_ms = 0; // when stream first activated / saw packets
    unsigned long long resume_ms = 0;// when stream resumed after >=200ms idle gap
    unsigned long long last_ms = 0;  // last packet
    bool ever_item = false;
};
std::mutex g_st_mu;
std::unordered_map<uint64_t, Stream> g_streams;   // key: connection handle ^ stream id
std::atomic<unsigned long long> g_last_heard{0};
std::atomic<unsigned long long> g_last_custom_music_ms{0};
std::atomic<uint64_t> g_active_custom_stream_key{0};
std::atomic<unsigned long long> g_active_custom_stream_ms{0};
std::atomic<uint64_t> g_dj_carry_key{0};
std::atomic<unsigned long long> g_dj_carry_ms{0};
std::atomic<unsigned long long> g_last_custom_src_ms{0};
std::atomic<bool> g_dj_cutin_flag{false};
std::atomic<long long> g_replaced{0}, g_missed{0};
void* g_last_custom_conn = nullptr;
uint64_t g_last_custom_deact_key = 0;
unsigned long long g_last_custom_deact_ms = 0;

uint64_t stream_key(void* h, uint32_t stream) { return (uint64_t)(uintptr_t)h * 0x9E3779B97F4A7C15ull ^ stream; }

bool seh_copy(void* dst, const void* src, size_t n)
{
    __try { memcpy(dst, src, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool seh_zero(void* dst, size_t n)
{
    __try { memset(dst, 0, n); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Writes `frames` of your music for this stream into the game's decoded buffer.
void fill(Stream& s, uint64_t skey, bool is_dj_carry, float* out, uint32_t frames, uint32_t ch, bool deinterleaved, uint32_t chunk)
{
    static thread_local std::vector<float> lbuf, rbuf, ibuf;
    lbuf.assign(frames, 0.0f);
    rbuf.assign(frames, 0.0f);
    bool is_prim_bass = false;
    {
        std::lock_guard<std::mutex> lk(g_ring_mu);
        const uint64_t w = g_written;
        const unsigned long long fill_now_ms = GetTickCount64();
        const bool have_primary = g_shared_cursor_valid && g_primary_stream_key != 0 &&
                                  (fill_now_ms - g_shared_cursor_ms) <= 240ULL;
        const bool is_primary = !is_dj_carry &&
                                (!have_primary || g_primary_stream_key == skey);
        const bool drive_shared = is_primary || (is_dj_carry && (!have_primary || g_primary_stream_key == skey));
        bool reset_burst_ref = false;
        if (drive_shared && (!g_shared_cursor_valid || (fill_now_ms - g_shared_cursor_ms) > 320ULL)) {
            reset_burst_ref = true;
        }
        if (!s.cursor_set) {
            if (g_shared_cursor_valid && g_shared_cursor >= g_flush_at && g_shared_cursor <= w &&
                g_shared_cursor + kTooOld >= w) {
                // Multi-speaker venue streams align directly to the primary stream's live cursor without
                // rewinding 320ms backward or starting ahead of the buffered cushion.
                const uint64_t ref_cur =
                    ((fill_now_ms - g_shared_cursor_ms) <= 28ULL && g_shared_cursor_start >= g_flush_at)
                        ? g_shared_cursor_start
                        : g_shared_cursor;
                s.cursor = ref_cur;
            } else {
                s.cursor = w > kLead ? w - kLead : 0;
                if (w < g_flush_at + kFlushRebuf) {
                    s.starved = true;
                    s.flush_wait = true;
                }
                reset_burst_ref = true;
            }
            s.cursor_set = true;
            s.frac = 0.0;
            s.fade_in = 48;
        } else if (s.cursor + kTooOld < w || s.cursor > w) {
            if (!is_primary && have_primary && g_shared_cursor >= g_flush_at && g_shared_cursor <= w) {
                s.cursor = g_shared_cursor;
            } else {
                s.cursor = w > kLead ? w - kLead : 0;
                reset_burst_ref = true;
            }
            s.frac = 0.0;
            s.fade_in = 48;
        }
        if (s.cursor < g_flush_at) {
            s.cursor = g_flush_at;   // skipped: the old audio is not played out
            s.frac = 0.0;
            const uint64_t post_flush_avail = (w > s.cursor) ? (w - s.cursor) : 0;
            s.flush_wait = (post_flush_avail < kFlushRebuf);
            s.starved = s.flush_wait;
            s.fade_in = 48;
            reset_burst_ref = true;
        }
        const uint64_t avail = (w > s.cursor) ? (w - s.cursor) : 0;
        if (s.starved) {
            const uint64_t target_buf = s.flush_wait ? kFlushRebuf : kUnderrunRebuf;
            if (avail >= target_buf) {
                s.starved = false;
                s.flush_wait = false;
                s.frac = 0.0;
                s.fade_in = 48;
                reset_burst_ref = true;
            }
        }
        if (!s.starved && avail == 0) {
            s.starved = true;
            s.flush_wait = false;
            s.frac = 0.0;
            s.fade_in = 48;
            static std::atomic<int> s_underrun_logs{24};
            if (g_log && s_underrun_logs.fetch_sub(1) > 0) {
                g_log("game-sound: ring underrun skey=%016llx w=%llu (rebuf=%u ms)",
                      (unsigned long long)skey, (unsigned long long)w, unsigned(kUnderrunRebuf * 1000 / kRate));
            }
        }
        if (!s.starved && avail > 0) {
            const uint64_t pkt_start_cursor = s.cursor;
            if (!drive_shared && have_primary && (fill_now_ms - g_shared_cursor_ms) <= 65ULL &&
                g_shared_cursor_start >= g_flush_at && g_shared_cursor_start <= w) {
                const int64_t skew = static_cast<int64_t>(s.cursor) - static_cast<int64_t>(g_shared_cursor_start);
                if (std::llabs(skew) > static_cast<int64_t>(kRate / 12)) {
                    // Re-align multi-speaker secondary stream cleanly if it ever drifted >83 ms from the primary stream
                    s.cursor = g_shared_cursor_start;
                    s.frac = 0.0;
                    s.fade_in = 48;
                }
            }
            const uint64_t cur_avail = (w > s.cursor) ? (w - s.cursor) : 0;
            // Wide deadband [160 ms .. 560 ms] at exact 1.0x integer rate; gentle micro-servo outside so
            // normal playback locks onto the bit-exact integer read path (s.frac == 0.0) with zero interpolation hiss.
            double step = 1.0;
            if (cur_avail < (kRate * 16 / 100))      step = 0.9985; // <160 ms: rebuild cushion (-0.15%, imperceptible)
            else if (cur_avail > (kRate * 56 / 100)) step = 1.0015; // >560 ms: gently trim excess cushion (+0.15%)
            if (!drive_shared && have_primary && (fill_now_ms - g_shared_cursor_ms) <= 65ULL &&
                g_shared_cursor_start >= g_flush_at) {
                const int64_t skew = static_cast<int64_t>(s.cursor) - static_cast<int64_t>(g_shared_cursor_start);
                if (skew > 96)       step -= 0.0015;
                else if (skew < -96 && cur_avail > (kRate * 16 / 100)) step += 0.0015;
            }
            const bool ihack_boost = g_ihack_near.load(std::memory_order_relaxed);
            const bool venue_pa = g_ihack_venue_hijacked.load(std::memory_order_relaxed);
            // Match the game's native radio/PA output drive: large multi-speaker club/bar PA gets full 1.10x drive
            // (with the game's native per-speaker authored dB preserved in world_mix.cpp), while stores/props stay clean at 1.03x.
            const float ih_gain = !ihack_boost ? 1.0f : (venue_pa ? 1.10f : 1.03f);
            const uint64_t ring_min = (w > kRing) ? (w - kRing) : 0ULL;
            const uint64_t safe_min = (ring_min > g_flush_at) ? ring_min : g_flush_at;
            uint32_t take = 0;
            for (uint32_t i = 0; i < frames; ++i) {
                if (s.cursor >= w) break;
                const size_t k1 = (size_t)(s.cursor % kRing) * 2;
                float raw_l = g_ring[k1];
                float raw_r = g_ring[k1 + 1];
                if (s.frac > 1e-6 && (s.cursor + 1) < w) {
                    // 4-point Catmull-Rom cubic interpolation: completely transparent up to 20 kHz (zero linear-interp static!)
                    const uint64_t c0 = (s.cursor > safe_min) ? (s.cursor - 1) : s.cursor;
                    const uint64_t c2 = s.cursor + 1;
                    const uint64_t c3 = ((s.cursor + 2) < w) ? (s.cursor + 2) : c2;
                    const size_t k0 = (size_t)(c0 % kRing) * 2;
                    const size_t k2 = (size_t)(c2 % kRing) * 2;
                    const size_t k3 = (size_t)(c3 % kRing) * 2;
                    const float t = static_cast<float>(s.frac);
                    auto catmull = [&](float y0, float y1, float y2, float y3) -> float {
                        const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
                        const float b = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
                        const float d = -0.5f * y0 + 0.5f * y2;
                        return ((a * t + b) * t + d) * t + y1;
                    };
                    raw_l = catmull(g_ring[k0],     raw_l, g_ring[k2],     g_ring[k3]);
                    raw_r = catmull(g_ring[k0 + 1], raw_r, g_ring[k2 + 1], g_ring[k3 + 1]);
                }
                float g = ih_gain;
                if (s.fade_in > 0) {
                    g *= float(49 - s.fade_in) / 48.0f;
                    --s.fade_in;
                }
                float lv = raw_l * g;
                float rv = raw_r * g;
                lbuf[i] = std::clamp(lv, -0.98f, 0.98f);
                rbuf[i] = std::clamp(rv, -0.98f, 0.98f);
                ++take;
                if (step == 1.0 && s.frac == 0.0) {
                    ++s.cursor;
                } else {
                    double cur_step = step;
                    if (step == 1.0) {
                        // Smoothly glide fractional phase back to 0.0 (~0.02%, inaudible) to re-enter bit-exact integer reads
                        if (s.frac < 0.5) cur_step = (s.frac <= 0.00025) ? (1.0 - s.frac) : 0.9998;
                        else              cur_step = ((1.0 - s.frac) <= 0.00025) ? (1.0 + (1.0 - s.frac)) : 1.0002;
                    }
                    s.frac += cur_step;
                    while (s.frac >= 1.0) {
                        s.frac -= 1.0;
                        ++s.cursor;
                    }
                    if (step == 1.0 && (s.frac < 1e-6 || s.frac > 0.999999)) {
                        if (s.frac > 0.5) ++s.cursor;
                        s.frac = 0.0;
                    }
                }
            }
            if (take < frames) {
                const uint32_t ramp = (std::min)(take, 32u);
                for (uint32_t r = 0; r < ramp; ++r) {
                    const uint32_t idx = take - ramp + r;
                    const float fg = float(ramp - 1 - r) / float(ramp);
                    lbuf[idx] *= fg;
                    rbuf[idx] *= fg;
                }
                s.starved = true;
                s.flush_wait = false;
                s.frac = 0.0;
                s.fade_in = 48;
                static std::atomic<int> s_partial_logs{24};
                if (g_log && s_partial_logs.fetch_sub(1) > 0) {
                    g_log("game-sound: partial packet underrun skey=%016llx take=%u/%u w=%llu",
                          (unsigned long long)skey, take, frames, (unsigned long long)w);
                }
            }
            if (drive_shared) {
                if (reset_burst_ref || g_burst_ref_ms == 0 || pkt_start_cursor < g_burst_ref_cursor) {
                    g_burst_ref_cursor = pkt_start_cursor;
                    g_burst_ref_ms = fill_now_ms;
                    g_xapu_prefetch_ms = 115u;
                }
                const unsigned long long burst_wall_ms = fill_now_ms - g_burst_ref_ms;
                if (burst_wall_ms <= 360ULL && s.cursor >= g_burst_ref_cursor) {
                    const uint64_t consumed_ms = ((s.cursor - g_burst_ref_cursor) * 1000ULL) / kRate;
                    if (consumed_ms > burst_wall_ms) {
                        // Cap to XApu's real ~6-9 packet (120-180 ms) hardware queue so a post-Pause-Menu catch-up
                        // burst never latches a phantom 1020 ms delay for the rest of the session!
                        const uint32_t pf = (uint32_t)std::clamp<uint64_t>(consumed_ms - burst_wall_ms, 0ULL, 180ULL);
                        if (pf > g_xapu_prefetch_ms) g_xapu_prefetch_ms = pf;
                    }
                } else if (g_xapu_prefetch_ms > 120u) {
                    --g_xapu_prefetch_ms;
                }
                g_primary_stream_key = skey;
                g_shared_cursor_start = pkt_start_cursor;
                g_shared_cursor = s.cursor;
                g_shared_cursor_ms = fill_now_ms;
                g_shared_cursor_valid = true;
            }
        }
        is_prim_bass = (g_primary_stream_key == skey);
    }
    if (frames > 0 && is_prim_bass) {
        // Drive controller bass/kick haptics from the primary audible XApu stream (no redundant second g_ring_mu lock).
        const unsigned long long b_now = GetTickCount64();
        std::lock_guard<std::mutex> blk(g_bass_mu);
        const float mv = std::clamp(g_master_vol.load(std::memory_order_relaxed), 0.0f, 1.0f);
        const float v_scale = (mv <= 0.01f) ? 0.0f : (0.42f + 0.48f * mv);
        const float strength = g_bass_det.process_block(lbuf.data(), rbuf.data(), frames, kRate, v_scale);
        g_bass_rumble_out.store(strength, std::memory_order_relaxed);
        g_bass_rumble_ms.store(b_now, std::memory_order_relaxed);
    }
    if (deinterleaved && ch == 2) {
        const uint32_t stride = chunk > 0 ? chunk : frames;
        seh_copy(out, lbuf.data(), (size_t)frames * sizeof(float));
        seh_copy(out + stride, rbuf.data(), (size_t)frames * sizeof(float));
    } else if (ch == 2) {
        ibuf.resize((size_t)frames * 2);
        for (uint32_t i = 0; i < frames; ++i) {
            ibuf[i * 2] = lbuf[i];
            ibuf[i * 2 + 1] = rbuf[i];
        }
        seh_copy(out, ibuf.data(), ibuf.size() * sizeof(float));
    } else {
        ibuf.resize(frames);
        for (uint32_t i = 0; i < frames; ++i) ibuf[i] = 0.5f * (lbuf[i] + rbuf[i]);
        seh_copy(out, ibuf.data(), ibuf.size() * sizeof(float));
    }
}

// A PROCESS command whose decoded sound is changed when the game dequeues its result.
struct Pending {
    uint64_t key = 0;        // stream_key(handle, stream)
    uint32_t stream = 0, sequence = 0;
    bool custom = false, dj = false, venue_dj = false, lead_in_carry = false, score_mute = false;
    uintptr_t out = 0;
    uint32_t frames = 0, out_len = 0;
    uint32_t conn_options = 0, conn_chunk = 0;
};
std::unordered_map<void*, std::deque<Pending>> g_pending;   // by connection handle, in enqueue order
constexpr size_t kMaxPending = 1024;                        // per connection; older ones are dropped
std::atomic<long long> g_unmatched{0};

// Fingerprints one packet (the packet is the game's input, readable before it is decoded) and decides
// what happens to its decoded sound. Called with g_st_mu held.
void analyse(Stream& s, uint64_t skey, const uint8_t* c, uint32_t frames, uint32_t in_len, uintptr_t in_ptr, uint32_t out_len)
{
    const unsigned long long now = GetTickCount64();
    if (s.start_ms == 0) {
        s.start_ms = now;
        s.resume_ms = now;
    } else if (s.last_ms != 0 && now - s.last_ms > 200) {
        s.resume_ms = now;
    }
    const bool custom_active = g_custom_playing.load();
    if (!custom_active) {
        s.custom = false;
        s.dj = false;
        s.was_custom = false;
    } else if (s.was_custom) {
        // Keep Custom locked on this stream even during un-indexed DJ voice lines / station IDs.
        s.custom = true;
    }
    uint8_t pkt[4096];
    if (in_ptr && in_len >= 24 && in_len <= sizeof pkt && seh_copy(pkt, (const void*)in_ptr, in_len)) {
        const uint32_t crc = crc32(pkt, in_len);
        if (s.have_prev) {
            if (const uint32_t item = index_find((uint64_t)s.prev_crc << 32 | crc); item >= 1 && item <= kItems) {
                const CatItem& ci = kCatalog[item - 1];
                if (ci.station == kCustomSource) g_last_custom_src_ms = now;
                bool custom = false;
                if (custom_active) {
                    const bool ihack_active = g_ihack_near.load(std::memory_order_relaxed);
                    if (s.custom || s.was_custom) {
                        // Keep lock continuously on our stream even across Back Country song/DJ/news transitions.
                        custom = true;
                    } else if (ci.station == kCustomSource) {
                        // ONLY Back Country Radio (kCustomSource) streams can ever be Custom's carrier!
                        // Previously matching any station's music allowed unrelated NPC/club songs that shared
                        // the exact same length (e.g. NI_LE_CABE 178.6s vs RHINESTONE_COWBOY 178.6s) to steal lock!
                        const int m = (strcmp(ci.role, "music") == 0) ? is_custom_song(ci.seconds) : 0;
                        const bool len_diff = std::fabs(g_station_len[kCustomSource].load() - ci.seconds) > kSameLength;
                        Stream* other = nullptr;
                        for (auto& kv : g_streams) {
                            if (&kv.second != &s && kv.second.custom && now - kv.second.last_ms < 250) {
                                other = &kv.second;
                                break;
                            }
                        }
                        if (m == 1) {
                            const bool other_is_m1 = other && other->item >= 1 && other->item <= kItems &&
                                                     kCatalog[other->item - 1].station == kCustomSource &&
                                                     strcmp(kCatalog[other->item - 1].role, "music") == 0 &&
                                                     is_custom_song(kCatalog[other->item - 1].seconds) == 1;
                            // Take over immediately if no other Custom stream is live, OR if replacing an m=0
                            // fallback / older ended carrier track; NEVER steal from a healthy live m=1 carrier!
                            if (!other || !other_is_m1 || (s.packets <= 150 && other->packets > 150 && (now - other->last_ms >= 90))) {
                                custom = true;
                            }
                        } else if (strcmp(ci.role, "music") != 0 || len_diff || ihack_active) {
                            const unsigned long long pstart = g_custom_play_start_ms.load();
                            const unsigned long long s_ts = std::max(s.start_ms, s.resume_ms);
                            const unsigned long long o_ts = other ? std::max(other->start_ms, other->resume_ms) : 0;
                            // NEVER steal Custom lock from a healthy live `other` stream just because `ihack_active` is true!
                            if (!other) {
                                custom = true;
                                if (g_log) g_log("game-sound: recognized Custom's song skey=%016llx (%s, %.1f s, m=%d, ihack=%d, pkts=%u)",
                                                 (unsigned long long)skey, ci.title, ci.seconds, m, ihack_active ? 1 : 0, s.packets);
                            } else if (s.packets <= 150 && other->packets > 150 && strcmp(ci.role, "music") == 0 &&
                                       ((s_ts >= pstart && o_ts < pstart) || (now - other->last_ms >= 450))) {
                                // Steal Custom lock when the previous stream is stale, ending, or from an older track.
                                other->custom = false;
                                other->was_custom = false;
                                other->dj = true;
                                custom = true;
                                if (g_log) g_log("game-sound: switched Custom lock to fresh stream skey=%016llx (%s, pkts=%u, old_pkts=%u)",
                                                 (unsigned long long)skey, ci.title, s.packets, other->packets);
                            }
                        }
                    }
                    // Strict single-stream guarantee across car, earbuds, AND hijacked venues (all 17+ speakers in a
                    // venue share ONE RAGE radio decode stream!): NEVER let two XApu streams play Custom simultaneously
                    // during carrier track crossfades or near NPC cars (which summed to +6 dB loud & overdriven!).
                    if (custom && !s.custom) {
                        g_active_custom_stream_key.store(skey, std::memory_order_relaxed);
                        g_active_custom_stream_ms.store(now, std::memory_order_relaxed);
                        for (auto& kv : g_streams) {
                            if (&kv.second != &s && kv.second.custom) {
                                kv.second.custom = false;
                                kv.second.was_custom = false;
                                kv.second.dj = true;
                            }
                        }
                    } else if (custom) {
                        g_active_custom_stream_key.store(skey, std::memory_order_relaxed);
                        g_active_custom_stream_ms.store(now, std::memory_order_relaxed);
                    }
                }
                auto has_other_active_custom = [&]() {
                    for (const auto& kv : g_streams) {
                        if (&kv.second != &s && kv.second.custom && now - kv.second.last_ms < 250) return true;
                    }
                    return false;
                };
                if (!custom_active) {
                    s.dj = false;
                } else if (custom) {
                    s.dj = false;
                } else if (ci.station == kCustomSource && strcmp(ci.role, "music") != 0) {
                    // Never let non-music Back Country DJ, ads, or station ID clips bleed through while Custom plays,
                    // while leaving real Back Country Radio music on nearby NPC cars untouched.
                    s.dj = true;
                    g_dj_cutin_flag.store(true, std::memory_order_release);
                } else if (strcmp(ci.role, "music") == 0) {
                    s.dj = false;
                }
                if (custom != s.custom && g_log)
                    g_log("game-sound: a stream %s Custom's song (%s, %.1f s)", custom ? "plays" : "no longer plays",
                          ci.title, ci.seconds);
                s.custom = custom;
                if (custom) s.was_custom = true;
                s.item = item;
                s.ever_item = true;
                ++s.matched;
            }
        }
        // Custom's DJ: one of the DJ's own recordings while Custom is near you.
        if (s.have_prev && !s.custom && !g_dj_index.empty()) {
            const uint64_t key = (uint64_t)s.prev_crc << 32 | crc;
            if (const uint32_t which = index_find(g_dj_index, key)) {
                const unsigned long long now = GetTickCount64();
                const unsigned long long song_ms = g_custom_song_ms.load();
                const double into = song_ms ? (now - song_ms) / 1000.0 : -1.0;
                static std::atomic<int> s_dj_logs{300};
                const char* action = s.dj ? "muted" : "left";
                if (!s.dj) {
                    // The DJ list holds only the DJ's own lines, so a match while Custom is near is the DJ.
                    // (A window around the song's start and end was tried: the song's start time isn't
                    // known well enough, and it let real DJ lines through.)
                    const bool custom_near = g_custom_playing.load() || g_ihack_near.load() ||
                        (g_last_heard.load() != 0 && (now - g_last_heard.load()) < 5000ULL);
                    if (custom_near) {
                        s.dj = true;
                        g_dj_cutin_flag.store(true, std::memory_order_release);
                        action = "muted";
                        ++g_dj_muted;
                        if (g_log && s_dj_logs.fetch_sub(1) > 0)
                            g_log("game-sound: silenced Custom's DJ (%s), %.1f s into Custom's song",
                                  which == 1 ? "end-of-song line" : "song intro", into);
                    } else if (!s.dj_noted && g_log && s_dj_logs.fetch_sub(1) > 0) {
                        s.dj_noted = true;
                        g_log("game-sound: the DJ's recording plays but Custom isn't near you; left alone");
                    }
                }
                match_note(skey, key, which, into, action);
            }
        }
        s.prev_crc = crc;
        s.have_prev = true;
    } else {
        s.have_prev = false;
    }

    s.last_ms = GetTickCount64();
    ++s.packets;
    if (frames) s.ch = out_len / (4 * frames) >= 2 ? 2 : 1;
}

// Changes one decoded packet: silence for the DJ, your music for Custom's song. Called with g_st_mu held.
void apply(const Pending& p, const uint8_t* result)
{
    uint32_t rf = 0, rol = 0;
    uintptr_t rout = 0;
    if (result) {
        memcpy(&rf, result + 0x30, 4);
        memcpy(&rol, result + 0x34, 4);
        memcpy(&rout, result + 0x38, 8);
    }
    uintptr_t dst = rout ? rout : p.out;
    uint32_t frames = rf ? rf : p.frames;
    uint32_t out_len = rol ? rol : p.out_len;
    if (!dst || !frames) return;
    Stream& s = g_streams[p.key];
    const bool deint = (p.conn_options & 4u) != 0;
    const unsigned long long now_ms = GetTickCount64();
    if (is_xapu_paused_now(now_ms)) {
        // Hard-silence 100% of Custom / DJ / hijacked XApu packets during Pause Menu & Pause Map (0.0 ms leak!).
        seh_zero(reinterpret_cast<void*>(dst), out_len);
        g_was_paused_xapu.store(true, std::memory_order_relaxed);
        g_bass_rumble_out.store(0.0f, std::memory_order_relaxed);
        return;
    }
    if (g_was_paused_xapu.exchange(false, std::memory_order_acq_rel)) {
        // Leaving Pause Menu / Map: drop any pre-pause ring backlog so live playback resumes cleanly without a stale burst.
        std::lock_guard<std::mutex> lk(g_ring_mu);
        if (g_written > kFlushRebuf) {
            const uint64_t min_cur = g_written - kFlushRebuf;
            if (g_flush_at < min_cur) g_flush_at = min_cur;
        }
        g_shared_cursor_valid = false;
        g_burst_ref_ms = 0;
        s.cursor_set = false;
        s.fade_in = 48;
    }
    const bool custom_now = g_custom_playing.load();
    if (p.custom && custom_now) {
        g_last_custom_music_ms.store(now_ms, std::memory_order_relaxed);
    }
    const bool is_stereo_pkt = deint
        ? (p.conn_chunk > 0 && out_len >= (p.conn_chunk + frames) * 4u)
        : (frames > 0 && out_len >= frames * 8u);
    bool any_active_custom_stream = false;
    for (const auto& kv : g_streams) {
        if (&kv.second != &s && kv.second.custom && (now_ms - kv.second.last_ms) < 55ULL) {
            any_active_custom_stream = true;
            break;
        }
    }
    const unsigned long long lcm = g_last_custom_music_ms.load(std::memory_order_relaxed);
    bool dj_carry = false;
    const bool allow_carry_fmt = is_stereo_pkt || (p.venue_dj && frames >= 256);
    // If the previous Custom song stream already deactivated (!any_active_custom_stream), bridge immediately (0 ms gap!);
    // otherwise wait 65 ms (> normal 20-45 ms XApu batch jitter) so an overlapping tail packet never blips.
    const bool primary_stopped = !any_active_custom_stream || lcm == 0 || (now_ms - lcm) >= 65ULL;
    if (p.lead_in_carry && !p.custom && !s.custom && !s.ever_item && custom_now && is_stereo_pkt && !any_active_custom_stream) {
        g_dj_carry_key.store(p.key, std::memory_order_relaxed);
        g_dj_carry_ms.store(now_ms, std::memory_order_relaxed);
        dj_carry = true;
    } else if (p.dj && !p.custom && !s.custom && custom_now && allow_carry_fmt && frames >= (p.venue_dj ? 256u : 480u) &&
               primary_stopped) {
        const uint64_t cur_carry = g_dj_carry_key.load(std::memory_order_relaxed);
        const unsigned long long cur_ms = g_dj_carry_ms.load(std::memory_order_relaxed);
        if (cur_carry == p.key || cur_carry == 0 || cur_ms == 0 || !any_active_custom_stream || (now_ms - cur_ms) >= 65ULL) {
            g_dj_carry_key.store(p.key, std::memory_order_relaxed);
            g_dj_carry_ms.store(now_ms, std::memory_order_relaxed);
            dj_carry = true;
        }
    }
    // CRITICAL: If another fresh stream took over Custom lock while this stream still had pre-enqueued
    // `Pending` packets in `g_pending[h]` (`s.dj` is now true OR another key owns `g_active_custom_stream_key`),
    // immediately silence these superseded packets so two streams NEVER overlap +6 dB in the RAGE mixer!
    const uint64_t active_k = g_active_custom_stream_key.load(std::memory_order_relaxed);
    const unsigned long long active_ms = g_active_custom_stream_ms.load(std::memory_order_relaxed);
    const bool superseded_stream =
        s.dj ||
        (active_k != 0 && active_k != p.key && active_ms != 0 && (now_ms - active_ms) < 120ULL);
    const bool eff_custom = !superseded_stream && (p.custom || s.custom);
    if (eff_custom && custom_now) {
        g_last_custom_music_ms.store(now_ms, std::memory_order_relaxed);
        g_active_custom_stream_key.store(p.key, std::memory_order_relaxed);
        g_active_custom_stream_ms.store(now_ms, std::memory_order_relaxed);
    }
    if (!eff_custom) {
        if (dj_carry && !s.was_carrying) {
            // Re-lock freshly onto g_shared_cursor whenever DJ / lead-in carry takes over from primary music!
            s.cursor_set = false;
        }
        s.was_carrying = dj_carry;
    } else {
        s.was_carrying = false;
    }
    if ((superseded_stream && !dj_carry) || (p.dj && !dj_carry && !eff_custom) || (eff_custom && !custom_now) ||
        (p.score_mute && g_suppress_wanted_score.load(std::memory_order_relaxed) && custom_now && !eff_custom && !dj_carry)) {
        seh_zero(reinterpret_cast<void*>(dst), out_len);
    }
    if ((eff_custom || dj_carry) && custom_now) {
        if (!any_active_custom_stream) {
            std::lock_guard<std::mutex> lk(g_ring_mu);
            if (g_primary_stream_key != 0 && g_primary_stream_key != p.key) {
                auto it_prim = g_streams.find(g_primary_stream_key);
                if (it_prim == g_streams.end() || !it_prim->second.custom || (now_ms - it_prim->second.last_ms) >= 55ULL) {
                    g_primary_stream_key = p.key;
                }
            }
        }
        ++s.replaced;
        uint32_t ch = s.ch ? s.ch : 2;
        if (deint && p.conn_chunk > 0 && out_len >= (p.conn_chunk + frames) * 4u) ch = 2;
        else if (!deint && frames > 0) ch = out_len / (4u * frames) >= 2u ? 2u : 1u;
        const uint32_t n = deint ? frames : (std::min)(frames, out_len / (4u * ch));
        static std::atomic<int> s_apply_logs{5};
        static std::atomic<bool> s_logged_nonzero{false};
        if (s_apply_logs.load(std::memory_order_relaxed) > 0 || !s_logged_nonzero.load(std::memory_order_relaxed)) {
            uint64_t w = 0;
            { std::lock_guard<std::mutex> lk(g_ring_mu); w = g_written; }
            if ((s_apply_logs.load(std::memory_order_relaxed) > 0 && s_apply_logs.fetch_sub(1) > 0) ||
                (w > 0 && !s_logged_nonzero.exchange(true))) {
                if (g_log) {
                    g_log("game-sound: apply pf=%u rf=%u pol=%u rol=%u ch=%u n=%u deint=%d chunk=%u written=%llu",
                          p.frames, rf, p.out_len, rol, ch, n, deint ? 1 : 0, p.conn_chunk, (unsigned long long)w);
                }
            }
        }
        fill(s, p.key, dj_carry && !eff_custom, reinterpret_cast<float*>(dst), n, ch, deint, p.conn_chunk);
        g_last_heard = GetTickCount64();
        ++g_replaced;
    }
}

HRESULT hooked_connect(const uint8_t* input, void* output, void** handle)
{
    const ConnectFn next = g_conn_next.load();
    const HRESULT hr = next(input, output, handle);
    if (SUCCEEDED(hr) && input && handle && *handle) {
        ConnInfo ci{};
        memcpy(&ci.process, input + 0, 4);
        memcpy(&ci.chunk, input + 16, 4);
        memcpy(&ci.options, input + 20, 4);
        {
            std::lock_guard<std::mutex> lk(g_conn_mu);
            g_conns[*handle] = ci;
        }
        if (g_log) g_log("game-sound: XApuConnect handle=%p proc=%u chunk=%u opts=%u",
                         *handle, ci.process, ci.chunk, ci.options);
    }
    return hr;
}

HRESULT hooked_enqueue(void* h, const uint8_t* cmd, uint32_t* total)
{
    const EnqueueFn next = g_next.load();
    uint8_t c[64];
    if (!g_on.load() || !cmd || !seh_copy(c, cmd, sizeof c)) return next(h, cmd, total);
    uint32_t kind, stream, sequence;
    memcpy(&kind, c, 4);
    memcpy(&stream, c + 4, 4);
    memcpy(&sequence, c + 8, 4);
    if (kind != kActivate && kind != kDeactivate && kind != kProcess) return next(h, cmd, total);

    const uint64_t key = stream_key(h, stream);
    if (kind != kProcess) {
        const HRESULT hr = next(h, cmd, total);
        std::lock_guard<std::mutex> lk(g_st_mu);
        auto it_old = g_streams.find(key);
        if (it_old != g_streams.end() && (it_old->second.custom || it_old->second.was_custom || it_old->second.was_carrying)) {
            g_last_custom_conn = h;
            g_last_custom_deact_key = key;
            g_last_custom_deact_ms = GetTickCount64();
            std::lock_guard<std::mutex> rlk(g_ring_mu);
            if (g_primary_stream_key == key) g_primary_stream_key = 0;
        }
        if (kind == kDeactivate) {
            if (it_old != g_streams.end()) g_streams.erase(it_old);
        } else {
            Stream st{};
            st.start_ms = GetTickCount64();
            g_streams[key] = st;
            // Keep g_streams bounded so audio-thread scans under g_st_mu never grow unbounded over long sessions.
            if (g_streams.size() > 64) {
                const unsigned long long prune_now = st.start_ms;
                for (auto pit = g_streams.begin(); pit != g_streams.end();) {
                    if (pit->first != key && !pit->second.custom && !pit->second.dj &&
                        pit->second.last_ms != 0 && prune_now > pit->second.last_ms &&
                        (prune_now - pit->second.last_ms) > 15000ULL) {
                        pit = g_streams.erase(pit);
                    } else {
                        ++pit;
                    }
                }
            }
        }
        return hr;
    }

    // Process: { id[24], pitch_ramp, target_pitch, first_frame, frame_count, input_length, input*, output_length, output* }
    uint32_t frames, in_len, out_len;
    uintptr_t in_ptr, out_ptr;
    memcpy(&frames, c + 36, 4);
    memcpy(&in_len, c + 40, 4);
    memcpy(&in_ptr, c + 44, 8);
    memcpy(&out_len, c + 52, 4);
    memcpy(&out_ptr, c + 56, 8);

    ConnInfo ci{};
    {
        std::lock_guard<std::mutex> lk(g_conn_mu);
        auto it = g_conns.find(h);
        if (it != g_conns.end()) ci = it->second;
    }

    bool queued = false;
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        Stream& s = g_streams[key];
        analyse(s, key, c, frames, in_len, in_ptr, out_len);
        if (s.custom) {
            g_last_custom_conn = h;
        }
        const bool is_stereo = (ci.options & 4u)
            ? (ci.chunk > 0 && out_len >= (ci.chunk + frames) * 4u)
            : (frames > 0 && out_len >= frames * 8u);
        const unsigned long long now = GetTickCount64();
        const unsigned long long pstart = g_custom_play_start_ms.load();
        const bool ihack_act = g_ihack_near.load(std::memory_order_relaxed);
        const bool venue_hij = g_ihack_venue_hijacked.load(std::memory_order_relaxed);
        const bool transition_mute =
            g_custom_playing.load() && !s.custom && !s.dj && !s.ever_item &&
            pstart != 0 && (now - pstart) < (ihack_act ? 4000ULL : 2600ULL) &&
            (ihack_act || s.packets <= 96) &&
            is_stereo && frames >= 256;
        // Bridge un-indexed intro packets (~35-45 packets / ~750 ms before custom-index.lsix fingerprint lock!)
        // whenever our active Custom carrier track finishes and the game activates the next carrier track on the same stream/connection!
        bool any_live_custom = false;
        for (const auto& kv : g_streams) {
            if (&kv.second != &s && kv.second.custom && (now - kv.second.last_ms) < 55ULL) {
                any_live_custom = true;
                break;
            }
        }
        const unsigned long long lcm_enq = g_last_custom_music_ms.load(std::memory_order_relaxed);
        const bool recent_custom_carrier =
            (key == g_last_custom_deact_key && g_last_custom_deact_ms != 0 && (now - g_last_custom_deact_ms) <= 4500ULL) ||
            (h == g_last_custom_conn && (
                (g_last_custom_deact_ms != 0 && (now - g_last_custom_deact_ms) <= 4500ULL) ||
                (lcm_enq != 0 && (now - lcm_enq) <= 4500ULL)));
        const bool lead_in_carry =
            g_custom_playing.load() && !s.custom && !s.dj && !s.ever_item &&
            !any_live_custom && recent_custom_carrier &&
            s.packets <= 120 && is_stereo && frames >= 480;
        // Silence indexed non-custom radio track packets inside a hijacked interior venue.
        const bool venue_dj_override =
            venue_hij && g_custom_playing.load() && !s.custom && s.ever_item && frames >= 256;
        // Silence un-indexed stereo interactive chase/panic score stems while Custom is playing during police/wanted events
        // (never sets dj/venue_dj so it never steals dj_carry, and leaves mono speech/dispatch & indexed NPC radios untouched).
        const bool wanted_score_mute =
            g_custom_playing.load() && g_suppress_wanted_score.load(std::memory_order_relaxed) &&
            !s.custom && !s.dj && !s.ever_item && !lead_in_carry &&
            is_stereo && frames >= 480 && s.packets >= 3;
        if ((s.custom || s.dj || transition_mute || venue_dj_override || lead_in_carry || wanted_score_mute) && out_ptr) {
            auto& q = g_pending[h];
            if (q.size() >= kMaxPending) q.pop_front();
            q.push_back(Pending{key, stream, sequence, s.custom, s.dj || transition_mute || venue_dj_override, venue_dj_override, lead_in_carry, wanted_score_mute, out_ptr, frames, out_len, ci.options, ci.chunk});
            queued = true;
        }
    }
    const HRESULT hr = next(h, cmd, total);
    if (FAILED(hr) && queued) {
        // Not queued after all (queue full, bad stream): its sound never comes.
        std::lock_guard<std::mutex> lk(g_st_mu);
        auto& q = g_pending[h];
        for (auto it = q.end(); it != q.begin();) {
            --it;
            if (it->key == key && it->sequence == sequence && it->out == out_ptr) { q.erase(it); break; }
        }
    }
    return hr;
}

// XApuDequeueResult: the game collects one finished command. Its result starts with the command's id
// { kind, stream, sequence, options, context }; the decoded sound is in the game's buffer by now.
HRESULT hooked_dequeue(void* h, uint8_t* result)
{
    const DequeueFn next = g_dq_next.load();
    const HRESULT hr = next(h, result);
    if (hr != S_OK || !result || !g_on.load()) return hr;
    uint8_t res[0x48]{};
    if (!seh_copy(res, result, sizeof res)) return hr;
    uint32_t kind, stream, sequence;
    memcpy(&kind, res, 4);
    memcpy(&stream, res + 4, 4);
    memcpy(&sequence, res + 8, 4);
    if (kind != kProcess) return hr;

    std::lock_guard<std::mutex> lk(g_st_mu);
    auto pit = g_pending.find(h);
    if (pit == g_pending.end() || pit->second.empty()) return hr;
    auto& q = pit->second;
    // Results come in the order commands were queued; match the stream and its command's number.
    auto found = q.end();
    for (auto it = q.begin(); it != q.end(); ++it)
        if (it->stream == stream && it->sequence == sequence) { found = it; break; }
    if (found == q.end()) {
        ++g_unmatched;
        return hr;
    }
    apply(*found, res);
    q.erase(found);
    return hr;
}

bool readable(const void* p, size_t n, bool exec)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    if (exec && !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
        return false;
    return static_cast<const uint8_t*>(p) + n <= static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}

bool patch(void** slot, void* fn, void** old)
{
    return adapter::hooks::swap_iat_ptr(slot, fn, old);
}

std::mutex g_install_mu;
std::mutex g_preload_mu;
std::atomic<int> g_preload_state{0}; // 0=idle, 1=loading, 2=ready, 3=failed
std::vector<std::pair<uint64_t, uint32_t>> g_preloaded_index;
std::vector<std::pair<uint64_t, uint32_t>> g_preloaded_dj_index;

DWORD WINAPI preload_indexes_proc(LPVOID param)
{
    auto* path_ptr = reinterpret_cast<std::wstring*>(param);
    const std::wstring index_path = path_ptr ? *path_ptr : std::wstring();
    delete path_ptr;
    std::vector<std::pair<uint64_t, uint32_t>> idx, dj_idx;
    const bool ok = load_index(index_path, idx);
    if (ok) {
        std::wstring dj = index_path;
        const size_t slash = dj.find_last_of(L"\\/");
        dj = (slash == std::wstring::npos ? std::wstring() : dj.substr(0, slash + 1)) + L"dj-index.lsix";
        (void)load_index(dj, dj_idx);
    }
    {
        std::lock_guard<std::mutex> lk(g_preload_mu);
        if (ok) {
            g_preloaded_index = std::move(idx);
            g_preloaded_dj_index = std::move(dj_idx);
            g_preload_state.store(2, std::memory_order_release);
        } else {
            g_preload_state.store(3, std::memory_order_release);
        }
    }
    return 0;
}

bool install_connect_hook(uint8_t* base, LogFn log)
{
    if (g_conn_slot) return true;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!readable(dos, sizeof(IMAGE_DOS_HEADER), false) || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (!readable(nt, sizeof(IMAGE_NT_HEADERS64), false) || nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return false;
    auto* imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; readable(imp, sizeof(IMAGE_IMPORT_DESCRIPTOR), false) && imp->Name; ++imp) {
        const char* dll = reinterpret_cast<const char*>(base + imp->Name);
        if (!readable(dll, 8, false) || _stricmp(dll, "xapu.dll") != 0) continue;
        auto* ilt = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto** iat = reinterpret_cast<void**>(base + imp->FirstThunk);
        for (size_t i = 0; readable(&ilt[i], sizeof(IMAGE_THUNK_DATA64), false) && ilt[i].u1.AddressOfData; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL64(ilt[i].u1.Ordinal)) continue;
            auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + ilt[i].u1.AddressOfData);
            if (!readable(ibn->Name, 12, false)) continue;
            if (strcmp(ibn->Name, "XApuConnect") == 0 && readable(&iat[i], sizeof(void*), false) && readable(iat[i], 1, true)) {
                void* old = nullptr;
                g_conn_next = reinterpret_cast<ConnectFn>(iat[i]);
                if (patch(&iat[i], reinterpret_cast<void*>(&hooked_connect), &old)) {
                    g_conn_slot = &iat[i];
                    if (log) log("game-sound: hooked XApuConnect via PE IAT (slot %zu)", i);
                    return true;
                }
            }
        }
    }
    return false;
}

} // namespace

void game_audio_preload_indexes(const std::wstring& index_path)
{
    if (index_path.empty()) return;
    int exp = 0;
    if (!g_preload_state.compare_exchange_strong(exp, 1, std::memory_order_acq_rel)) return;
    auto* p = new std::wstring(index_path);
    HANDLE ht = CreateThread(nullptr, 0, preload_indexes_proc, p, 0, nullptr);
    if (ht) {
        CloseHandle(ht);
    } else {
        delete p;
        g_preload_state.store(0, std::memory_order_release);
    }
}

bool game_audio_install_early_connect(LogFn log)
{
    std::lock_guard<std::mutex> lk(g_install_mu);
    if (!g_log) g_log = log;
    uint8_t* base = adapter::game_base();
    if (!base) return false;
    return install_connect_hook(base, log);
}

bool game_audio_install(LogFn log, const std::wstring& index_path)
{
    std::lock_guard<std::mutex> lk(g_install_mu);
    g_log = log;
    if (g_slot) return true;
    uint8_t* base = adapter::game_base();
    if (!base) { log("game-sound: the game was not found in memory"); return false; }
    auto** slot = reinterpret_cast<void**>(base + kEnqueueIatRva);
    if (!readable(slot, sizeof(void*), false) || !readable(*slot, 1, true)) {
        log("game-sound: the game's audio decoder import is not where expected (another game version?)");
        return false;
    }
    crc_init();
    // Use asynchronously preloaded indexes when ready (zero 19 MB script-thread hitch!).
    // If still loading on the background thread, yield cleanly to retry on the next 1s tick instead of stalling script_main!
    const int pst = g_preload_state.load(std::memory_order_acquire);
    if (pst == 1) {
        return false;
    }
    bool idx_ok = false;
    bool dj_ok = false;
    if (pst == 2) {
        std::lock_guard<std::mutex> plk(g_preload_mu);
        if (!g_preloaded_index.empty()) {
            g_index = std::move(g_preloaded_index);
            g_dj_index = std::move(g_preloaded_dj_index);
            idx_ok = true;
            dj_ok = !g_dj_index.empty();
        }
    }
    if (!idx_ok) {
        if (!load_index(index_path, g_index)) {
            log("game-sound: fingerprint index %ls missing or unreadable", index_path.c_str());
            return false;
        }
        std::wstring dj = index_path;
        const size_t slash = dj.find_last_of(L"\\/");
        dj = (slash == std::wstring::npos ? std::wstring() : dj.substr(0, slash + 1)) + L"dj-index.lsix";
        dj_ok = load_index(dj, g_dj_index);
    }
    // Load g_dj_index BEFORE setting g_on = true so the XApu audio thread never races against vector allocation/sort!
    g_work.assign(3 * 2, 0.0f);
    g_next = reinterpret_cast<EnqueueFn>(*slot);
    void* old = nullptr;
    if (!patch(slot, reinterpret_cast<void*>(&hooked_enqueue), &old)) {
        log("game-sound: cannot change the decoder import");
        return false;
    }
    g_slot = slot;
    auto** dq_slot = reinterpret_cast<void**>(base + kDequeueIatRva);
    if (readable(dq_slot, sizeof(void*), false) && readable(*dq_slot, 1, true)) {
        g_dq_next = reinterpret_cast<DequeueFn>(*dq_slot);
        if (patch(dq_slot, reinterpret_cast<void*>(&hooked_dequeue), &old)) g_dq_slot = dq_slot;
    }
    if (!g_dq_slot) {
        log("game-sound: cannot wrap the decoder's result import; Custom is not heard through the game");
        patch(g_slot, reinterpret_cast<void*>(g_next.load()), &old);
        g_slot = nullptr;
        return false;
    }
    install_connect_hook(base, log);
    g_on = true;
    log("game-sound: on (%zu fingerprints, %zu songs); Custom is heard through the game's own sound", g_index.size(), kItems);
    if (dj_ok) {
        log("game-sound: DJ silencer ready (%zu fingerprints of the DJ's own recordings)", g_dj_index.size());
#if IMEDIACR_DJ_MATCH_LOG
        std::wstring dj = index_path;
        const size_t slash = dj.find_last_of(L"\\/");
        const std::wstring ml = (slash == std::wstring::npos ? std::wstring() : dj.substr(0, slash + 1)) + L"dj-matches.txt";
        g_match_file = _wfopen(ml.c_str(), L"a");
        if (g_match_file) {
            std::fprintf(g_match_file, "# new session\n");
            std::fflush(g_match_file);
            log("game-sound: test build: sounds matching the DJ list are written to dj-matches.txt");
        }
#endif
    } else {
        log("game-sound: dj-index.lsix missing; the DJ is not silenced");
    }
    return true;
}

void game_audio_uninstall()
{
    g_on = false;
    {
        std::lock_guard<std::mutex> lk(g_st_mu);
        if (g_match_file) { std::fclose(g_match_file); g_match_file = nullptr; }
    }
    if (g_conn_slot) {
        void* old = nullptr;
        patch(g_conn_slot, reinterpret_cast<void*>(g_conn_next.load()), &old);
        g_conn_slot = nullptr;
    }
    if (g_slot) {
        void* old = nullptr;
        patch(g_slot, reinterpret_cast<void*>(g_next.load()), &old);
        g_slot = nullptr;
    }
    if (g_dq_slot) {
        void* old = nullptr;
        patch(g_dq_slot, reinterpret_cast<void*>(g_dq_next.load()), &old);
        g_dq_slot = nullptr;
    }
}

bool game_audio_installed() { return g_slot != nullptr; }

size_t game_audio_station_count() { return kStations; }
uint32_t game_audio_station_hash(size_t i) { return i < kStations ? kStationHashes[i] : 0; }

void game_audio_set_lengths(float custom, const float* stations, size_t n)
{
    if (std::fabs(custom - g_custom_len.load()) > 0.05f) g_custom_song_ms = GetTickCount64();
    g_custom_len = custom;
    for (size_t i = 0; i < kStations; ++i) g_station_len[i] = i < n ? stations[i] : 0.0f;
}

std::atomic<float> g_feed_boost{1.0f};

void game_feed_set_boost_db(float db) { g_feed_boost = std::pow(10.0f, std::clamp(db, -12.0f, 18.0f) / 20.0f); }

// High-headroom punchy soft-clipper: 100% linear unity below 0.88f (completely clean below max volume),
// smoothly saturating extreme hot peaks into [-0.995f, 0.995f] at max volume with ZERO gain-reduction ducking
// so loud songs hit full 0 dBFS punch instead of getting held back on every kick drum!
float g_lim_gain = 1.0f;

inline float soft_clip_punch(float x)
{
    constexpr float kKnee = 0.88f;
    constexpr float kHead = 0.115f; // 0.88 + 0.115 = 0.995 max
    const float ax = std::fabs(x);
    if (ax <= kKnee) return x;
    const float over = (ax - kKnee) / kHead;
    const float sat = kKnee + kHead * std::tanh(over);
    return (x >= 0.0f) ? sat : -sat;
}

inline void limit_stereo_clean(float& l, float& r)
{
    l = soft_clip_punch(l);
    r = soft_clip_punch(r);
}

void game_feed_push_float(const float* in, size_t frames, unsigned rate, float gain)
{
    if (!g_on.load() || !in || !rate || !frames) return;
    std::lock_guard<std::mutex> lk(g_ring_mu);
    const float boost = g_feed_boost.load() * gain;
    if (rate == kRate) {
        // Direct 48 kHz 32-bit float fast-path (WASAPI process loopback): zero int16_t quantization noise,
        // zero Catmull-Rom cubic resampler ringing, and zero per-packet g_work vector memmoves!
        if (g_in_rate != kRate) {
            g_in_rate = kRate;
            g_in_pos = 1.0;
            g_work.assign(3 * 2, 0.0f);
        }
        for (size_t f = 0; f < frames; ++f) {
            float out_l = in[f * 2] * boost;
            float out_r = in[f * 2 + 1] * boost;
            if (!std::isfinite(out_l)) out_l = 0.0f;
            if (!std::isfinite(out_r)) out_r = 0.0f;
            audio_fx_process(out_l, out_r);
            limit_stereo_clean(out_l, out_r);
            const size_t w = (size_t)(g_written % kRing) * 2;
            g_ring[w]     = out_l;
            g_ring[w + 1] = out_r;
            ++g_written;
        }
        return;
    }
    if (rate != g_in_rate) {
        g_in_rate = rate;
        g_in_pos = 1.0;
        g_work.assign(3 * 2, 0.0f);
    }
    const size_t old = g_work.size() / 2;
    g_work.resize((old + frames) * 2);
    for (size_t i = 0; i < frames * 2; ++i) {
        const float v = in[i] * gain;
        g_work[old * 2 + i] = std::isfinite(v) ? v : 0.0f;
    }
    const float resamp_boost = g_feed_boost.load();
    const size_t total = g_work.size() / 2;
    const double step = (double)rate / kRate;
    while (g_in_pos + 2.0 < (double)total) {
        const size_t i = (size_t)g_in_pos;
        if (i < 1) { g_in_pos = 1.0; continue; }
        const float t = (float)(g_in_pos - (double)i);
        const size_t w = (size_t)(g_written % kRing) * 2;
        float out[2];
        for (int c = 0; c < 2; ++c) {
            const float y0 = g_work[(i - 1) * 2 + c], y1 = g_work[i * 2 + c], y2 = g_work[(i + 1) * 2 + c],
                        y3 = g_work[(i + 2) * 2 + c];
            const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
            const float b = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
            const float d = -0.5f * y0 + 0.5f * y2;
            out[c] = (((a * t + b) * t + d) * t + y1) * resamp_boost;
        }
        audio_fx_process(out[0], out[1]);
        limit_stereo_clean(out[0], out[1]);
        g_ring[w]     = out[0];
        g_ring[w + 1] = out[1];
        ++g_written;
        g_in_pos += step;
    }
    const size_t pos_floor = (size_t)std::max(0.0, std::floor(g_in_pos));
    const size_t keep_from = (total > 3) ? std::min(total - 3, pos_floor > 0 ? pos_floor - 1 : 0) : 0;
    if (keep_from > 0) {
        g_work.erase(g_work.begin(), g_work.begin() + keep_from * 2);
        g_in_pos -= (double)keep_from;
    }
}

void game_feed_push(const int16_t* in, size_t frames, unsigned rate, float gain)
{
    if (!g_on.load() || !in || !rate || !frames) return;
    static thread_local std::vector<float> s_conv;
    s_conv.resize(frames * 2);
    const float k = 1.0f / 32768.0f;
    for (size_t i = 0; i < frames * 2; ++i) s_conv[i] = in[i] * k;
    game_feed_push_float(s_conv.data(), frames, rate, gain);
}

void game_audio_set_custom_playing(bool on)
{
    const bool prev = g_custom_playing.exchange(on);
    if (on && !prev) g_custom_play_start_ms = GetTickCount64();
    if (!on) {
        g_active_custom_stream_key.store(0, std::memory_order_relaxed);
        g_active_custom_stream_ms.store(0, std::memory_order_relaxed);
    }
}

void game_audio_set_wanted_score_suppress(bool on)
{
    g_suppress_wanted_score.store(on, std::memory_order_relaxed);
}

void game_audio_set_ihack_near(bool on)
{
    g_ihack_near.store(on, std::memory_order_relaxed);
}

void game_audio_set_ihack_venue_hijacked(bool on)
{
    g_ihack_venue_hijacked.store(on, std::memory_order_relaxed);
}

bool game_audio_ihack_venue_hijacked()
{
    return g_ihack_venue_hijacked.load(std::memory_order_relaxed);
}

void game_audio_set_volume(float vol)
{
    if (vol < 0.0f) vol = 0.0f;
    if (vol > 1.0f) vol = 1.0f;
    g_master_vol.store(vol, std::memory_order_relaxed);
}

void game_audio_set_game_paused(bool paused)
{
    const bool prev = g_game_paused.exchange(paused, std::memory_order_acq_rel);
    if (paused) {
        g_bass_rumble_out.store(0.0f, std::memory_order_relaxed);
        if (!prev) {
            g_was_paused_xapu.store(true, std::memory_order_relaxed);
            std::lock_guard<std::mutex> blk(g_bass_mu);
            g_bass_det.reset();
        }
    }
}

void game_audio_heartbeat()
{
    g_script_hb_ms.store(GetTickCount64(), std::memory_order_relaxed);
}

void game_audio_feed_bass_pcm(const float* stereo, size_t frames, unsigned rate, float vol_scale)
{
    if (!stereo || !frames || !rate) return;
    if (is_xapu_paused_now(GetTickCount64())) return;
    static thread_local std::vector<float> tl_l, tl_r;
    tl_l.resize(frames);
    tl_r.resize(frames);
    for (size_t i = 0; i < frames; ++i) {
        tl_l[i] = stereo[i * 2];
        tl_r[i] = stereo[i * 2 + 1];
    }
    std::lock_guard<std::mutex> blk(g_bass_mu);
    const float strength = g_bass_det.process_block(tl_l.data(), tl_r.data(), frames, rate, vol_scale);
    g_bass_rumble_out.store(strength, std::memory_order_relaxed);
    g_bass_rumble_ms.store(GetTickCount64(), std::memory_order_relaxed);
}

float game_audio_poll_bass_rumble()
{
    const unsigned long long now = GetTickCount64();
    if (is_xapu_paused_now(now)) return 0.0f;
    const unsigned long long ts = g_bass_rumble_ms.load(std::memory_order_relaxed);
    if (ts == 0 || now > ts + 85ULL) return 0.0f;
    return g_bass_rumble_out.load(std::memory_order_relaxed);
}

void game_audio_bump_transition()
{
    g_custom_play_start_ms = GetTickCount64();
}

void game_feed_flush()
{
    std::lock_guard<std::mutex> lk(g_ring_mu);
    g_flush_at = g_written;
    g_shared_cursor_valid = false;
    g_shared_cursor_start = 0;
    g_primary_stream_key = 0;
    g_shared_cursor_ms = 0;
    g_burst_ref_cursor = g_written;
    g_burst_ref_ms = 0;
    g_xapu_prefetch_ms = 0;
    g_lim_gain = 1.0f;
}

bool game_audio_custom_heard(unsigned ms)
{
    const unsigned long long t = g_last_heard.load();
    return t && GetTickCount64() - t < ms;
}

bool game_audio_custom_stream_recent(unsigned ms)
{
    const unsigned long long t = g_last_custom_src_ms.load();
    return t && GetTickCount64() - t < ms;
}

void game_audio_stats(long long* replaced, long long* missed)
{
    *replaced = g_replaced.load();
    *missed = g_missed.load();
}

bool game_audio_dj_cutin_detected()
{
    if (g_dj_cutin_flag.exchange(false, std::memory_order_acq_rel)) return true;
    const float clen = g_custom_len.load(std::memory_order_relaxed);
    const unsigned long long cs = g_custom_song_ms.load(std::memory_order_relaxed);
    if (g_custom_playing.load(std::memory_order_relaxed) && clen > 25.0f && cs != 0) {
        const double elapsed = double(GetTickCount64() - cs) / 1000.0;
        if (elapsed >= double(clen) - 8.5 && elapsed <= double(clen) + 15.0) return true;
    }
    return false;
}

unsigned long long game_audio_written_frames()
{
    std::lock_guard<std::mutex> lk(g_ring_mu);
    return (unsigned long long)g_written;
}

uint32_t game_audio_ring_lag_ms()
{
    std::lock_guard<std::mutex> lk(g_ring_mu);
    if (!g_shared_cursor_valid || g_written <= g_shared_cursor) return 550u;
    const uint64_t diff = g_written - g_shared_cursor;
    const uint64_t ms = (diff * 1000ULL) / kRate;
    return (uint32_t)std::clamp<uint64_t>(ms, 100ULL, 1500ULL);
}

uint32_t game_audio_ring_avail_ms()
{
    std::lock_guard<std::mutex> lk(g_ring_mu);
    if (!g_shared_cursor_valid) {
        const uint64_t d = (g_written > g_flush_at) ? (g_written - g_flush_at) : 0ULL;
        return (uint32_t)((d * 1000ULL) / kRate);
    }
    if (g_written <= g_shared_cursor) return 0u;
    return (uint32_t)(((g_written - g_shared_cursor) * 1000ULL) / kRate);
}

uint32_t game_audio_audible_lag_ms()
{
    std::lock_guard<std::mutex> lk(g_ring_mu);
    if (!g_shared_cursor_valid) {
        const uint64_t d = (g_written > g_flush_at) ? (g_written - g_flush_at) : 0ULL;
        const uint32_t ring_ms = (uint32_t)std::min<uint64_t>((d * 1000ULL) / kRate, 1200ULL);
        return std::clamp<uint32_t>(ring_ms + 100u, 100u, 1200u);
    }
    const uint32_t ring_ms = (g_written > g_shared_cursor)
        ? (uint32_t)std::min<uint64_t>(((g_written - g_shared_cursor) * 1000ULL) / kRate, 1400ULL)
        : 0u;
    // Exact Conservation-of-Frames pipeline delay: remaining g_ring cushion + measured XApu burst prefetch
    // + ~65 ms downstream XApu voice buffer, RAGE audMixer, and host WASAPI output latency.
    const uint32_t pf_ms = std::clamp<uint32_t>(g_xapu_prefetch_ms ? g_xapu_prefetch_ms : 115u, 80u, 180u);
    return std::clamp<uint32_t>(ring_ms + pf_ms + 65u, 150u, 1050u);
}

} // namespace fm
