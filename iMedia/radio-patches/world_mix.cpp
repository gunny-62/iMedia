// world_mix.cpp  --  see world_mix.hpp.
//
// Found in the game binary (1.0.2.1):
//   +0x195F6C0 station* pick_for_genre(radio* obj, genre* wanted)          a driver's taste
//   +0x7AF4E0  station* pick_from_list(radio* obj, list* weighted, bool)   a place's genre list
//   +0x9C9040  station* station_by_hash(radio* obj, uint32 hash)          hash 0xEBE23568 = any station
//   A driver with no taste ("unspecified") and the 0xEBE23568 hash both draw a random wheel station,
//   whatever its genre: that is how Custom got picked "by chance" before it had a genre.
// All three start with whole instructions in their first 5 bytes and no rip-relative code (pushes; the
// third push rsi / sub rsp,20h), so those bytes move to a trampoline unchanged; the jump to the detour
// goes through a stub near the game image. The 5-byte jump is written in one 8-byte store (the
// functions are 16-byte aligned), so a game thread running the function meanwhile never sees half of it.
// One place asks every frame (game+0x7ABC36, the sound emitter setup); see roll().

#include "world_mix.hpp"
#include "game_adapter.hpp"
#include "wheel_inject.hpp"
#include "wheel_probe.hpp"

#include <windows.h>
#include <intrin.h>

#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fm {
namespace {

constexpr uintptr_t kPickGenreRva          = adapter::rva::world_mix::kPickGenre;
constexpr uint8_t kPickGenreBytes[8] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53};   // push r15/r14/rsi/rdi/rbp/rbx
constexpr uintptr_t kPickListRva           = adapter::rva::world_mix::kPickList;
constexpr uint8_t kPickListBytes[8] = {0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41};   // push rbp/r15/r14/r13/r12
constexpr uintptr_t kByHashRva             = adapter::rva::world_mix::kStationByHash;
constexpr uint8_t kByHashBytes[9] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x81, 0xFA, 0x68, 0x35};   // push rsi; sub rsp,20h; cmp edx,..
constexpr uintptr_t kEmitterSetupRva       = adapter::rva::world_mix::kEmitterSetup;
constexpr uint8_t kEmitterSetupBytes[9] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x48}; // push r14/rsi/rdi/rbx; sub rsp,48h
constexpr uintptr_t kStaticTickRva         = adapter::rva::world_mix::kStaticTick;
constexpr uint8_t kStaticTickBytes[6] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x58}; // push rsi; push rdi; sub rsp,58h
constexpr uintptr_t kEnvGetRadioRva        = adapter::rva::world_mix::kEnvGetRadio;
constexpr uint8_t kEnvGetRadioBytes[6] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28}; // push rsi; push rdi; sub rsp,28h
constexpr uintptr_t kStaticUpdateRva       = adapter::rva::world_mix::kStaticUpdate;
constexpr uint8_t kStaticUpdateBytes[7] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30}; // push rsi; push rdi; push rbx; sub rsp,30h
constexpr uintptr_t kEmitterEnableQueryRva = adapter::rva::world_mix::kEmitterEnableQuery;
constexpr uint8_t kEmitterEnableQueryBytes[6] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55}; // push r15; push r14; push r13
constexpr uintptr_t kCheckCondRva          = adapter::rva::world_mix::kCheckCondition;
constexpr uint8_t kCheckCondBytes[9] = {0x48, 0x83, 0xEC, 0x38, 0x48, 0x8D, 0x54, 0x24, 0x2C}; // sub rsp,38h; lea rdx,[rsp+2Ch]
constexpr uintptr_t kStaticVolUpdateRva    = adapter::rva::world_mix::kStaticVolUpdate;
constexpr uint8_t kStaticVolUpdateBytes[6] = {0x41, 0x56, 0x56, 0x57, 0x55, 0x53}; // push r14/rsi/rdi/rbp/rbx (6B)
constexpr uintptr_t kStaticRadioVolRva     = adapter::rva::world_mix::kStaticRadioVol;
constexpr uint8_t kStaticRadioVolBytes[10] = {0x48, 0x83, 0xEC, 0x38, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x20}; // sub rsp,38h; vmovaps [rsp+20h],xmm6 (10B)
constexpr uintptr_t kStaticSetVolDbRva     = adapter::rva::world_mix::kStaticSetVolDb;
constexpr uint8_t kStaticSetVolDbBytes[10] = {0x48, 0x83, 0xEC, 0x38, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x20}; // sub rsp,38h; vmovaps [rsp+20h],xmm6 (10B)
constexpr uintptr_t kShouldMuteRadioRva    = adapter::rva::world_mix::kShouldMuteRadio;
constexpr uint8_t kShouldMuteRadioBytes[9] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x28}; // push r14/rsi/rdi/rbx; sub rsp,28h (9B)
constexpr uintptr_t kIsMusicPlayingRva     = adapter::rva::world_mix::kIsInteractiveMusicPlaying;
constexpr uint8_t kIsMusicPlayingBytes[7]  = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20}; // push rsi/rdi/rbx; sub rsp,20h (7B)
constexpr uint32_t kAnyStationHash = 0xEBE23568u;
constexpr int kStolen = 5;

bool rd(const void* a, void* out, size_t n)
{
    if ((uintptr_t)a < 0x10000) return false;
    __try { memcpy(out, a, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool rd64(const void* a, uint64_t& out)
{
    return rd(a, &out, sizeof(out));
}

bool wr32(void* a, uint32_t v)
{
    if ((uintptr_t)a < 0x10000) return false;
    __try { *reinterpret_cast<uint32_t*>(a) = v; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool wr64(void* a, uint64_t v)
{
    if ((uintptr_t)a < 0x10000) return false;
    __try { *reinterpret_cast<uint64_t*>(a) = v; return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool wr_bytes(void* a, const void* src, size_t n)
{
    if ((uintptr_t)a < 0x10000) return false;
    __try { memcpy(a, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

using PickGenreFn = uint64_t (*)(uint64_t obj, uint64_t genre);
using PickListFn = uint64_t (*)(uint64_t obj, uint64_t list, uint64_t flag);
using ByHashFn = uint64_t (*)(uint64_t obj, uint32_t hash);
using EmitterSetupFn = uint64_t (*)(uint64_t info_out, uint64_t emitter_def);
using StaticTickFn = uint64_t (*)(uint64_t emitter_obj);
using EnvGetRadioFn = uint64_t (*)(uint64_t env_grp, uint64_t out);
using StaticUpdateFn = uint64_t (*)(uint64_t emitter_obj, uint64_t snd_ctx);
using EmitterEnableQueryFn = uint64_t (*)(uint64_t out_state, uint64_t em_ref);
using CheckCondFn = uint32_t (*)(uint32_t cond_id);
using StaticVolFn = uint64_t (*)(uint64_t emitter_obj, float gain);
using StaticSetVolDbFn = void (*)(uint64_t snd_slot_ptr, float vol_db);
using MusicQueryFn = uint8_t (*)(uint64_t mgr);
PickGenreFn g_orig_genre = nullptr;
PickListFn g_orig_list = nullptr;
ByHashFn g_orig_hash = nullptr;
EmitterSetupFn g_orig_emitter = nullptr;
StaticTickFn g_orig_static_tick = nullptr;
EnvGetRadioFn g_orig_get_radio = nullptr;
StaticUpdateFn g_orig_static_update = nullptr;
EmitterEnableQueryFn g_orig_enable_query = nullptr;
CheckCondFn g_orig_check_cond = nullptr;
StaticVolFn g_orig_static_vol = nullptr;
StaticVolFn g_orig_radio_vol = nullptr;
StaticSetVolDbFn g_orig_set_vol_db = nullptr;
MusicQueryFn g_orig_should_mute_radio = nullptr;
MusicQueryFn g_orig_is_music_playing = nullptr;
uintptr_t g_game_base_addr = 0;
std::atomic<bool> g_custom_radio_active{false};
thread_local bool t_force_hijacked_emitter_cond = false;
LogFn g_wm_log = nullptr;

enum class Mode { genre, none, any };
volatile Mode g_mode = Mode::genre;
volatile int g_share = 10;

struct Hook {
    uint8_t* target = nullptr;
    uint8_t saved[kStolen] = {};
};
Hook g_hook_genre, g_hook_list, g_hook_hash, g_hook_emitter, g_hook_static_tick, g_hook_get_radio;
Hook g_hook_static_update, g_hook_enable_query, g_hook_check_cond;
Hook g_hook_static_vol, g_hook_radio_vol, g_hook_set_vol_db;
Hook g_hook_should_mute_radio, g_hook_is_music_playing;
uint8_t* g_page = nullptr;

struct HijackedZone {
    float x = 0.0f, y = 0.0f, z = 0.0f;
    float radius = 14.0f;
    uint64_t env_key = 0;
};
std::mutex g_mu;   // roll()'s table
std::mutex g_em_mu;
struct SavedEmitterSoundSlot {
    uint8_t raw[24] = {};
    bool valid = false;
};
std::unordered_set<uint64_t> g_hijacked_emitters;
std::unordered_set<uint64_t> g_hijacked_envs;
std::unordered_set<uint64_t> g_active_interior_emitters;
std::unordered_map<uint64_t, SavedEmitterSoundSlot> g_saved_sound_slots;
std::unordered_map<uint64_t, float> g_saved_slot_db;
std::unordered_map<uint64_t, ULONGLONG> g_muted_emitters;
std::vector<HijackedZone> g_hijacked_zones;
std::vector<WorldEmitterInfo> g_emitters;
std::atomic<bool> g_player_in_hijacked_zone{false};
std::atomic<bool> g_has_hijacked_static{false};
std::atomic<bool> g_has_muted_static{false};
std::atomic<bool> g_interior_hijack_active{false};
std::atomic<bool> g_scanner_active{false};
std::atomic<int> g_3d_em_logs{0};

constexpr float kOutdoorCombineRadiusM = 10.0f;
constexpr float kZoneFallbackRadiusM   = 42.0f;

bool inside_matching_zone_locked(float x, float y, float z, uint64_t env_key)
{
    const bool int_hij = g_interior_hijack_active.load(std::memory_order_relaxed);
    for (const auto& zn : g_hijacked_zones) {
        const float dx = x - zn.x, dy = y - zn.y, dz = z - zn.z;
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (zn.env_key != 0 && env_key != 0 && zn.env_key == env_key) {
            if (d2 <= (55.0f * 55.0f)) return true;
        }
        // Club DJ booths, mezzanines, and truss speaker rigs inside an active interior venue often have distinct sub-env_keys.
        // Outdoors (no active interior hijack), keep cross-env matching tight (16m) so hijacking one patio/shop
        // never bleeds into a separate building 35m down the block!
        if (zn.env_key != 0) {
            if (int_hij) {
                if (std::abs(dz) <= 10.5f && d2 <= (zn.radius * zn.radius)) return true;
            } else {
                if (std::abs(dz) <= 6.0f && d2 <= (16.0f * 16.0f)) return true;
            }
        } else {
            if (std::abs(dz) <= 4.5f && d2 <= (zn.radius * zn.radius)) return true;
        }
    }
    return false;
}

bool inside_any_zone_locked(float x, float y, float z)
{
    for (const auto& zn : g_hijacked_zones) {
        const float dx = x - zn.x, dy = y - zn.y, dz = z - zn.z;
        const float max_dz = (zn.env_key != 0) ? 10.5f : 5.0f;
        if (std::abs(dz) > max_dz) continue;
        if ((dx * dx + dy * dy + dz * dz) <= (zn.radius * zn.radius)) return true;
    }
    return false;
}

bool try_extract_emitter_pos(const uint8_t* def, float& x, float& y, float& z)
{
    if (!def) return false;
    uint8_t buf[0x28]{};
    if (!rd(def, buf, sizeof(buf))) return false;
    // Scan StaticEmitter metadata header (+0x04..+0x24, both aligned and packed) for finite world XYZ vector.
    static const size_t kCandOffsets[] = {
        0x08, 0x0C, 0x10, 0x14, 0x18, 0x1C, 0x09, 0x05, 0x0D, 0x11, 0x15
    };
    for (size_t off : kCandOffsets) {
        if (off + 12 > sizeof(buf)) continue;
        float vx = 0.0f, vy = 0.0f, vz = 0.0f;
        memcpy(&vx, buf + off + 0, 4);
        memcpy(&vy, buf + off + 4, 4);
        memcpy(&vz, buf + off + 8, 4);
        if (!std::isfinite(vx) || !std::isfinite(vy) || !std::isfinite(vz)) continue;
        if (std::abs(vx) > 0.01f && std::abs(vy) > 0.01f &&
            std::abs(vx) < 16000.0f && std::abs(vy) < 16000.0f &&
            vz > -300.0f && vz < 1500.0f) {
            x = vx; y = vy; z = vz;
            return true;
        }
    }
    return false;
}

uint32_t read_station_hash_safe(uint64_t station_ptr)
{
    if (!station_ptr || station_ptr < 0x10000) return 0;
    uint32_t h = 0;
    // audRadioStation stores its metadata/name hash at +0x10 / +0x14 or +0x08; best-effort diagnostic id.
    if (rd(reinterpret_cast<const void*>(station_ptr + 0x10), &h, 4) && h != 0) return h;
    return static_cast<uint32_t>(station_ptr & 0xFFFFFFFFu);
}

uint64_t mix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// Share decision: a fresh roll for each pick, but the same answer while the same asker (calling code,
// its argument and the station the game chose) keeps asking within 2 seconds: some places ask every frame.
bool roll(uint64_t key)
{
    struct Seen { uint64_t key; uint64_t tick; bool custom; };
    static Seen s_seen[64] = {};
    static uint64_t s_rng = GetTickCount64() ^ 0x5DEECE66Dull;
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_mu);
    Seen* oldest = &s_seen[0];
    for (Seen& s : s_seen) {
        if (s.key == key && s.tick && now - s.tick < 2000) { s.tick = now; return s.custom; }
        if (s.tick < oldest->tick) oldest = &s;
    }
    s_rng = mix64(s_rng);
    *oldest = {key, now, (int)(s_rng % 100) < g_share};
    return oldest->custom;
}

// The mode applied to one pick. again() asks the game once more; who/what identify the asker.
template <class Again>
uint64_t apply(uint64_t st, Again again, uint64_t who, uint64_t what)
{
    const Mode mode = g_mode;
    if (mode == Mode::genre) return st;
    const uint64_t custom = (uint64_t)wheel_clone();
    if (!custom) return st;
    for (int i = 0; i < 8 && st == custom; ++i) st = again();
    if (st == custom) st = 0;   // nothing but Custom came up: no station, like an empty pick
    // Hand the game Custom only while it is really in the station list (it can drop out until re-added).
    if (mode == Mode::any && st && roll(mix64(who * 31 + mix64(what) + mix64(st))) && wheel_custom_on_wheel())
        st = custom;
    return st;
}

uint64_t detour_genre(uint64_t obj, uint64_t genre)
{
    const uint64_t st = g_orig_genre(obj, genre);
    return apply(st, [&] { return g_orig_genre(obj, genre); }, (uint64_t)_ReturnAddress(), genre);
}

uint64_t detour_list(uint64_t obj, uint64_t list, uint64_t flag)
{
    const uint64_t st = g_orig_list(obj, list, flag);
    // If caller explicitly passed Custom's RadioStationSettings (e.g. iHack tuning a vehicle via
    // _CHANGE_ENTITY_RADIO_STATION), allow Custom instead of rejecting it to 0 (silent).
    if (list && list == (uint64_t)wheel_custom_settings()) return st;
    return apply(st, [&] { return g_orig_list(obj, list, flag); }, (uint64_t)_ReturnAddress(), list);
}

uint64_t detour_hash(uint64_t obj, uint32_t hash)
{
    const uint64_t st = g_orig_hash(obj, hash);
    if (hash != kAnyStationHash) return st;   // a named station (Custom included) stays what was asked
    return apply(st, [&] { return g_orig_hash(obj, hash); }, (uint64_t)_ReturnAddress(), hash);
}

uint64_t detour_emitter(uint64_t info_out, uint64_t emitter_def)
{
    const uint64_t ret = g_orig_emitter(info_out, emitter_def);
    if (!info_out || !emitter_def) return ret;
    const bool int_hij = g_interior_hijack_active.load(std::memory_order_relaxed);
    const bool any_hij = g_has_hijacked_static.load(std::memory_order_relaxed) || int_hij;
    const bool scanning = g_scanner_active.load(std::memory_order_relaxed);
    if (!any_hij && !scanning) return ret;

    uint64_t cur_st = 0;
    rd(reinterpret_cast<const void*>(info_out), &cur_st, sizeof(cur_st));
    const uint64_t custom = (uint64_t)wheel_clone();
    bool is_hijacked = int_hij;

    const ULONGLONG now = GetTickCount64();
    const bool in_hijacked_zone = int_hij || g_player_in_hijacked_zone.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_em_mu);
        if (!is_hijacked) {
            is_hijacked = (g_hijacked_emitters.find(emitter_def) != g_hijacked_emitters.end());
        }
        WorldEmitterInfo* slot = nullptr;
        WorldEmitterInfo* oldest = nullptr;
        for (auto& e : g_emitters) {
            if (e.key == emitter_def) { slot = &e; break; }
            if (!e.hijacked && (!oldest || e.last_seen_ms < oldest->last_seen_ms)) oldest = &e;
        }
        if (!slot) {
            if (g_emitters.size() < 256) {
                g_emitters.push_back({});
                slot = &g_emitters.back();
            } else if (oldest) {
                slot = oldest;
            }
        }
        if (slot) {
            if (slot->key != emitter_def) {
                *slot = {};
                slot->key = emitter_def;
                slot->has_pos = try_extract_emitter_pos(
                    reinterpret_cast<const uint8_t*>(emitter_def), slot->x, slot->y, slot->z);
                if (!is_hijacked) slot->orig_station = read_station_hash_safe(cur_st);
            } else if (!slot->has_pos) {
                slot->has_pos = try_extract_emitter_pos(
                    reinterpret_cast<const uint8_t*>(emitter_def), slot->x, slot->y, slot->z);
            }
            if (!is_hijacked && any_hij) {
                if (slot->has_pos && inside_any_zone_locked(slot->x, slot->y, slot->z)) {
                    g_hijacked_emitters.insert(emitter_def);
                    is_hijacked = true;
                } else if (!slot->has_pos && in_hijacked_zone) {
                    // DJ booth / interior stream definitions without an inline XYZ header while player is inside a hijacked venue
                    is_hijacked = true;
                }
            }
            if (!is_hijacked && cur_st != custom && cur_st != 0) {
                slot->orig_station = read_station_hash_safe(cur_st);
            }
            if (is_hijacked && custom && wr64(reinterpret_cast<void*>(info_out), custom)) {
                cur_st = custom;
            }
            slot->active_station = (custom && cur_st == custom) ? 0x43555354u : read_station_hash_safe(cur_st);
            slot->hijacked = is_hijacked;
            slot->last_seen_ms = now;
        } else if (is_hijacked && custom && wr64(reinterpret_cast<void*>(info_out), custom)) {
            cur_st = custom;
        }
    }
    return ret;
}

uint64_t detour_static_tick(uint64_t obj)
{
    const uint64_t ret = g_orig_static_tick ? g_orig_static_tick(obj) : 0;
    if (!obj) return ret;
    const bool int_hij = g_interior_hijack_active.load(std::memory_order_relaxed);
    const bool any_hij = g_has_hijacked_static.load(std::memory_order_relaxed) || int_hij;
    const bool scanning = g_scanner_active.load(std::memory_order_relaxed);
    if (!any_hij && !scanning) return ret;

    uint64_t env_grp = 0, pos_ptr = 0, cur_st = 0;
    rd64(reinterpret_cast<const void*>(obj + 0x3E8), env_grp);
    rd64(reinterpret_cast<const void*>(obj + 0x3F0), pos_ptr);
    rd64(reinterpret_cast<const void*>(obj + 0x4C8), cur_st);

    float xyz[3]{};
    const bool valid_pos = pos_ptr && rd(reinterpret_cast<const void*>(pos_ptr), xyz, sizeof(xyz)) &&
        std::isfinite(xyz[0]) && std::isfinite(xyz[1]) && std::isfinite(xyz[2]) &&
        (std::abs(xyz[0]) > 0.05f || std::abs(xyz[1]) > 0.05f) &&
        std::abs(xyz[0]) < 16000.0f && std::abs(xyz[1]) < 16000.0f &&
        xyz[2] > -300.0f && xyz[2] < 1500.0f;

    const uint64_t custom = (uint64_t)wheel_clone();
    const ULONGLONG now = GetTickCount64();
    const bool in_hij_zone = int_hij || g_player_in_hijacked_zone.load(std::memory_order_relaxed);
    bool is_hijacked = false;
    bool newly_logged = false;
    {
        std::lock_guard<std::mutex> lk(g_em_mu);
        is_hijacked = int_hij ||
                      (g_hijacked_emitters.find(obj) != g_hijacked_emitters.end()) ||
                      (env_grp && g_hijacked_envs.find(env_grp) != g_hijacked_envs.end());
        if (!is_hijacked && valid_pos && inside_matching_zone_locked(xyz[0], xyz[1], xyz[2], env_grp)) {
            g_hijacked_emitters.insert(obj);
            if (env_grp) g_hijacked_envs.insert(env_grp);
            is_hijacked = true;
        } else if (!is_hijacked && !valid_pos && in_hij_zone) {
            is_hijacked = true;
        }
        if ((scanning || any_hij)) {
            uint64_t base_env_snd = 0;
            uint32_t base_env_h134 = 0;
            if (env_grp > 0x10000) {
                rd64(reinterpret_cast<const void*>(env_grp + 0x110), base_env_snd);
                rd(reinterpret_cast<const void*>(env_grp + 0x134), &base_env_h134, sizeof(base_env_h134));
            }
            uint8_t cur_slot24[24]{};
            uint64_t cur_snd_def = 0;
            uint32_t cur_prio = 0;
            if (rd(reinterpret_cast<const void*>(obj + 0x400), cur_slot24, sizeof(cur_slot24))) {
                memcpy(&cur_snd_def, cur_slot24, sizeof(cur_snd_def));
                memcpy(&cur_prio, cur_slot24 + 0x10, sizeof(cur_prio));
                // Never cache a CShockingEvent violence/gunfire silence override (prio > 2 or != [env_grp+0x110],
                // written by 0x0502CE78 -> 0x00240E40 when shooting in a club)!
                const bool is_peaceful_radio_slot =
                    cur_snd_def > 0x10000 && cur_slot24[0x14] == 0 && cur_prio <= 2u &&
                    (base_env_snd <= 0x10000 || cur_snd_def == base_env_snd);
                if (is_peaceful_radio_slot) {
                    auto& sv = g_saved_sound_slots[obj];
                    memcpy(sv.raw, cur_slot24, sizeof(cur_slot24));
                    sv.valid = true;
                }
            }
            if (is_hijacked && custom) {
                // Keep hijacked club/interior static emitter alive during shootouts when 0x0502CD60 / 0x00240E40
                // replaces [obj + 0x400] with a high-priority CShockingEvent audNullSound (cur_snd_def != base_env_snd, prio > 2)
                // or clears bit 0x02 on [[env_grp + 0xF0] + 0xA0]!
                const bool slot_overridden =
                    (cur_snd_def <= 0x10000) || (cur_prio > 2u) || (cur_slot24[0x14] != 0) ||
                    (base_env_snd > 0x10000 && cur_snd_def != base_env_snd);
                if (slot_overridden) {
                    if (base_env_snd > 0x10000) {
                        uint8_t synth[24]{};
                        const uint32_t prio2 = 2u;
                        memcpy(synth + 0x00, &base_env_snd, 8);
                        memcpy(synth + 0x0C, &base_env_h134, 4);
                        memcpy(synth + 0x10, &prio2, 4);
                        synth[0x14] = 0;
                        wr_bytes(reinterpret_cast<void*>(obj + 0x400), synth, 24);
                    } else {
                        auto it_sv = g_saved_sound_slots.find(obj);
                        if (it_sv != g_saved_sound_slots.end() && it_sv->second.valid) {
                            wr_bytes(reinterpret_cast<void*>(obj + 0x400), it_sv->second.raw, 24);
                        }
                    }
                }
                if (env_grp > 0x10000) {
                    uint64_t env_sub = 0;
                    if (rd64(reinterpret_cast<const void*>(env_grp + 0xF0), env_sub) && env_sub > 0x10000) {
                        uint8_t fl_a0 = 0;
                        if (rd(reinterpret_cast<const void*>(env_sub + 0xA0), &fl_a0, 1) && (fl_a0 & 0x02u) == 0) {
                            fl_a0 |= 0x02u;
                            wr_bytes(reinterpret_cast<void*>(env_sub + 0xA0), &fl_a0, 1);
                        }
                    }
                }
            }
        }
        if (is_hijacked && custom) {
            wr64(reinterpret_cast<void*>(obj + 0x4C8), custom);
            wr32(reinterpret_cast<void*>(obj + 0x4D8), 4u);
            cur_st = custom;
        }
        if ((scanning || any_hij) && valid_pos) {
            WorldEmitterInfo* slot = nullptr;
            WorldEmitterInfo* oldest = nullptr;
            for (auto& e : g_emitters) {
                if (e.key == obj) { slot = &e; break; }
                if (!e.hijacked && (!oldest || e.last_seen_ms < oldest->last_seen_ms)) oldest = &e;
            }
            if (!slot) {
                if (g_emitters.size() < 256) {
                    g_emitters.push_back({});
                    slot = &g_emitters.back();
                } else if (oldest) {
                    slot = oldest;
                }
            }
            if (slot) {
                if (slot->key != obj) {
                    *slot = {};
                    slot->key = obj;
                    newly_logged = (g_3d_em_logs.fetch_add(1) < 24);
                    slot->env_key = env_grp;
                    slot->has_pos = true;
                    slot->x = xyz[0];
                    slot->y = xyz[1];
                    slot->z = xyz[2];
                    if (!is_hijacked && cur_st != custom && cur_st != 0) {
                        slot->orig_station = read_station_hash_safe(cur_st);
                        slot->orig_station_ptr = cur_st;
                    }
                    slot->active_station = (custom && cur_st == custom) ? 0x43555354u : read_station_hash_safe(cur_st);
                    slot->hijacked = is_hijacked;
                    slot->last_seen_ms = now;
                } else if (is_hijacked != slot->hijacked || (now - slot->last_seen_ms) >= 500ULL) {
                    slot->env_key = env_grp;
                    slot->x = xyz[0];
                    slot->y = xyz[1];
                    slot->z = xyz[2];
                    if (!is_hijacked && cur_st != custom && cur_st != 0) {
                        slot->orig_station = read_station_hash_safe(cur_st);
                        slot->orig_station_ptr = cur_st;
                    }
                    slot->active_station = (custom && cur_st == custom) ? 0x43555354u : read_station_hash_safe(cur_st);
                    slot->hijacked = is_hijacked;
                    slot->last_seen_ms = now;
                }
            }
        }
    }
    if (newly_logged && g_wm_log) {
        g_wm_log("world mix: 3D speaker 0x%llX env=0x%llX pos=(%.1f, %.1f, %.1f) st=0x%08X",
                 (unsigned long long)obj, (unsigned long long)env_grp,
                 xyz[0], xyz[1], xyz[2], read_station_hash_safe(cur_st));
    }
    return ret;
}

uint32_t detour_check_cond(uint32_t cond_id)
{
    const uint32_t ret = g_orig_check_cond ? g_orig_check_cond(cond_id) : 0;
    if (ret == 0 && t_force_hijacked_emitter_cond && cond_id <= 0xFFFFFFFDu) {
        return 1u;
    }
    return ret;
}

uint64_t detour_enable_query(uint64_t out_state, uint64_t em_ref)
{
    const uint64_t ret = g_orig_enable_query ? g_orig_enable_query(out_state, em_ref) : 0;
    if (!out_state) return ret;
    const bool int_hij = g_interior_hijack_active.load(std::memory_order_relaxed);
    const bool in_zone = int_hij ||
        (g_has_hijacked_static.load(std::memory_order_relaxed) &&
         g_player_in_hijacked_zone.load(std::memory_order_relaxed));
    if (in_zone) {
        uint32_t st = 0;
        if (rd(reinterpret_cast<const void*>(out_state), &st, sizeof(st)) && st == 2u) {
            wr32(reinterpret_cast<void*>(out_state), 1u);
        }
    }
    return ret;
}

uint64_t detour_static_update(uint64_t obj, uint64_t snd_ctx)
{
    if (!g_orig_static_update) return 0;
    bool is_hijacked = false;
    const bool int_hij = g_interior_hijack_active.load(std::memory_order_relaxed);
    const bool any_hij = g_has_hijacked_static.load(std::memory_order_relaxed) || int_hij;
    if (obj && any_hij) {
        uint64_t env_grp = 0;
        rd64(reinterpret_cast<const void*>(obj + 0x3E8), env_grp);
        if (int_hij) {
            is_hijacked = true;
            std::lock_guard<std::mutex> lk(g_em_mu);
            if (g_active_interior_emitters.size() < 512) {
                g_active_interior_emitters.insert(obj);
            }
        } else {
            std::lock_guard<std::mutex> lk(g_em_mu);
            is_hijacked = (g_hijacked_emitters.find(obj) != g_hijacked_emitters.end()) ||
                          (env_grp && g_hijacked_envs.find(env_grp) != g_hijacked_envs.end());
        }
        if (is_hijacked) {
            // Re-assert bit 0x02 BEFORE 0x01F74D58 runs so 0x01F74E27 (STOP 0xD9E9814E) never fires during club violence!
            if (env_grp > 0x10000) {
                uint64_t env_sub = 0;
                if (rd64(reinterpret_cast<const void*>(env_grp + 0xF0), env_sub) && env_sub > 0x10000) {
                    uint8_t fl_a0 = 0;
                    if (rd(reinterpret_cast<const void*>(env_sub + 0xA0), &fl_a0, 1) && (fl_a0 & 0x02u) == 0) {
                        fl_a0 |= 0x02u;
                        wr_bytes(reinterpret_cast<void*>(env_sub + 0xA0), &fl_a0, 1);
                    }
                }
            }
            const uint64_t custom = (uint64_t)wheel_clone();
            if (custom) {
                wr64(reinterpret_cast<void*>(obj + 0x4C8), custom);
                wr32(reinterpret_cast<void*>(obj + 0x4D8), 4u);
            }
        }
    }
    const bool prev_force = t_force_hijacked_emitter_cond;
    if (is_hijacked) t_force_hijacked_emitter_cond = true;
    const uint64_t ret = g_orig_static_update(obj, snd_ctx);
    t_force_hijacked_emitter_cond = prev_force;
    return ret;
}

bool is_static_emitter_hijacked_fast(uint64_t obj)
{
    if (!obj) return false;
    const bool int_hij = g_interior_hijack_active.load(std::memory_order_relaxed);
    if (int_hij) return true;
    if (!g_has_hijacked_static.load(std::memory_order_relaxed)) return false;
    uint64_t env_grp = 0;
    rd64(reinterpret_cast<const void*>(obj + 0x3E8), env_grp);
    std::lock_guard<std::mutex> lk(g_em_mu);
    return (g_hijacked_emitters.find(obj) != g_hijacked_emitters.end()) ||
           (env_grp && g_hijacked_envs.find(env_grp) != g_hijacked_envs.end());
}

bool is_static_emitter_slot_hijacked_fast(uint64_t snd_slot_ptr)
{
    if (snd_slot_ptr <= 0x10400) return false;
    const bool int_hij = g_interior_hijack_active.load(std::memory_order_relaxed);
    if (!int_hij && !g_has_hijacked_static.load(std::memory_order_relaxed)) return false;
    const uint64_t cand_a = snd_slot_ptr - 0x338;
    const uint64_t cand_b = snd_slot_ptr - 0x340;
    std::lock_guard<std::mutex> lk(g_em_mu);
    if (g_hijacked_emitters.find(cand_a) != g_hijacked_emitters.end() ||
        g_hijacked_emitters.find(cand_b) != g_hijacked_emitters.end()) {
        return true;
    }
    if (int_hij) {
        if (g_active_interior_emitters.find(cand_a) != g_active_interior_emitters.end() ||
            g_active_interior_emitters.find(cand_b) != g_active_interior_emitters.end()) {
            return true;
        }
        for (const auto& e : g_emitters) {
            if (e.key == cand_a || e.key == cand_b) return true;
        }
    }
    return false;
}

bool is_static_emitter_muted_fast(uint64_t obj)
{
    if (!obj || !g_has_muted_static.load(std::memory_order_relaxed)) return false;
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_em_mu);
    auto it = g_muted_emitters.find(obj);
    if (it == g_muted_emitters.end()) return false;
    if (now >= it->second) {
        g_muted_emitters.erase(it);
        if (g_muted_emitters.empty()) g_has_muted_static.store(false, std::memory_order_relaxed);
        return false;
    }
    return true;
}

bool is_static_emitter_slot_muted_fast(uint64_t snd_slot_ptr)
{
    if (snd_slot_ptr <= 0x10400 || !g_has_muted_static.load(std::memory_order_relaxed)) return false;
    return is_static_emitter_muted_fast(snd_slot_ptr - 0x338) ||
           is_static_emitter_muted_fast(snd_slot_ptr - 0x340);
}

void detour_set_vol_db(uint64_t snd_slot_ptr, float vol_db)
{
    if (!g_orig_set_vol_db) return;
    // Zero-lock fast-path on the real-time audio thread whenever no speakers are hijacked, muted, or being scanned.
    const bool int_hij = g_interior_hijack_active.load(std::memory_order_relaxed);
    const bool any_hij = int_hij || g_has_hijacked_static.load(std::memory_order_relaxed);
    const bool any_mut = g_has_muted_static.load(std::memory_order_relaxed);
    const bool scanning = g_scanner_active.load(std::memory_order_relaxed);
    if (!any_hij && !any_mut && !scanning) {
        g_orig_set_vol_db(snd_slot_ptr, vol_db);
        return;
    }
    if (any_mut && is_static_emitter_slot_muted_fast(snd_slot_ptr)) {
        g_orig_set_vol_db(snd_slot_ptr, -100.0f);
        return;
    }
    // Preserve the game's real per-speaker authored dB level while blocking mid-song ambient/dialogue/combat
    // ducking on hijacked speakers — single g_em_mu acquisition (never double-locked).
    if (snd_slot_ptr > 0x10400 && std::isfinite(vol_db)) {
        const uint64_t cand_a = snd_slot_ptr - 0x338;
        const uint64_t cand_b = snd_slot_ptr - 0x340;
        std::lock_guard<std::mutex> lk(g_em_mu);
        bool hij = false;
        if (any_hij) {
            if (g_hijacked_emitters.find(cand_a) != g_hijacked_emitters.end() ||
                g_hijacked_emitters.find(cand_b) != g_hijacked_emitters.end()) {
                hij = true;
            } else if (int_hij) {
                if (g_active_interior_emitters.find(cand_a) != g_active_interior_emitters.end() ||
                    g_active_interior_emitters.find(cand_b) != g_active_interior_emitters.end()) {
                    hij = true;
                } else {
                    for (const auto& e : g_emitters) {
                        if (e.key == cand_a || e.key == cand_b) { hij = true; break; }
                    }
                }
            }
        }
        if (!hij) {
            if (vol_db >= -36.0f) {
                if (g_saved_slot_db.size() >= 2048 && g_saved_slot_db.find(snd_slot_ptr) == g_saved_slot_db.end()) {
                    g_saved_slot_db.clear();
                }
                g_saved_slot_db[snd_slot_ptr] = vol_db;
            }
        } else {
            auto it = g_saved_slot_db.find(snd_slot_ptr);
            if (it == g_saved_slot_db.end()) {
                const float init_db = (vol_db >= -24.0f) ? vol_db : -2.0f;
                if (g_saved_slot_db.size() >= 2048) g_saved_slot_db.clear();
                g_saved_slot_db[snd_slot_ptr] = init_db;
                if (vol_db < init_db) vol_db = init_db;
            } else {
                if (vol_db > it->second) {
                    it->second = vol_db;
                } else if (vol_db < it->second - 1.5f) {
                    vol_db = it->second;
                }
            }
        }
    }
    g_orig_set_vol_db(snd_slot_ptr, vol_db);
}

uint64_t detour_static_vol(uint64_t obj, float gain)
{
    if (!g_orig_static_vol) return 0;
    if (is_static_emitter_muted_fast(obj)) {
        return g_orig_static_vol(obj, 0.0f);
    }
    // 0x01F74E40 multiplies the speaker's stored linear volume in-place by `gain`!
    // Leave normal spatial/occlusion `gain` (>= 0.015f) and stored authored dB completely untouched so room distance,
    // walls, hallways, and speaker sizes sound 100% accurate; only block hard combat zero-mutes (gain < 0.015f).
    if (gain < 0.015f && is_static_emitter_hijacked_fast(obj)) {
        gain = 1.0f;
    }
    return g_orig_static_vol(obj, gain);
}

uint64_t detour_radio_vol(uint64_t obj, float gain)
{
    if (!g_orig_radio_vol) return 0;
    if (is_static_emitter_muted_fast(obj)) {
        return g_orig_radio_vol(obj, 0.0f);
    }
    if (gain < 0.015f && is_static_emitter_hijacked_fast(obj)) {
        gain = 1.0f;
    }
    return g_orig_radio_vol(obj, gain);
}

uint64_t detour_get_radio(uint64_t env_grp, uint64_t out)
{
    const uint64_t ret = g_orig_get_radio ? g_orig_get_radio(env_grp, out) : 0;
    if (!env_grp || !out) return ret;
    const bool int_hij = g_interior_hijack_active.load(std::memory_order_relaxed);
    if (!g_has_hijacked_static.load(std::memory_order_relaxed) && !int_hij) return ret;
    bool hij = int_hij;
    if (!hij) {
        std::lock_guard<std::mutex> lk(g_em_mu);
        hij = (g_hijacked_envs.find(env_grp) != g_hijacked_envs.end());
    }
    if (hij) {
        const uint64_t custom = (uint64_t)wheel_clone();
        if (custom) {
            wr64(reinterpret_cast<void*>(out), custom);
            wr32(reinterpret_cast<void*>(out + 0x10), 4u);
        }
    }
    return ret;
}

uint8_t detour_should_mute_radio(uint64_t mgr)
{
    if (g_custom_radio_active.load(std::memory_order_relaxed)) {
        return 0u;
    }
    return g_orig_should_mute_radio ? g_orig_should_mute_radio(mgr) : 0u;
}

uint8_t detour_is_music_playing(uint64_t mgr)
{
    if (g_custom_radio_active.load(std::memory_order_relaxed) && g_game_base_addr) {
        const uintptr_t ret_addr = reinterpret_cast<uintptr_t>(_ReturnAddress());
        if (ret_addr > g_game_base_addr) {
            const uintptr_t ret_rva = ret_addr - g_game_base_addr;
            if (ret_rva == adapter::rva::world_mix::kMusicMuteRetDynMixer ||
                ret_rva == adapter::rva::world_mix::kMusicMuteRetRadioArb ||
                ret_rva == adapter::rva::world_mix::kMusicMuteRetVolFade ||
                ret_rva == adapter::rva::world_mix::kMusicMuteRetStaticEm ||
                ret_rva == adapter::rva::world_mix::kMusicMuteRetPlayerRadio) {
                return 0u;
            }
        }
    }
    return g_orig_is_music_playing ? g_orig_is_music_playing(mgr) : 0u;
}

// Trampoline at page+off (stolen bytes, jump back), stub at page+off+32 (jump to the detour), then
// the 5-byte atomic jump at the target. Returns the trampoline, or null.
uint8_t* hook(Hook& h, uint8_t* target, size_t off, void* detour, size_t stolen = kStolen)
{
    uint8_t* tramp = g_page + off;
    memcpy(tramp, target, stolen);
    adapter::hooks::write_abs_jmp14(tramp + stolen, target + stolen);
    uint8_t* stub = tramp + 32;
    adapter::hooks::write_abs_jmp14(stub, detour);
    const int64_t rel = (int64_t)(stub - (target + 5));
    if (rel > INT32_MAX || rel < INT32_MIN) return nullptr;
    uint8_t patch[kStolen] = {0xE9};
    const int32_t r32 = (int32_t)rel;
    memcpy(patch + 1, &r32, 4);
    memcpy(h.saved, target, kStolen);
    if (!adapter::hooks::write_code_atomic5(target, patch)) return nullptr;
    h.target = target;
    return tramp;
}

void unhook(Hook& h)
{
    adapter::hooks::restore_detour(h.target, h.saved, kStolen, true);
}

bool install(LogFn L)
{
    if (g_hook_genre.target) return true;
    static bool s_failed = false;
    if (s_failed) return false;
    s_failed = true;
    uint8_t* base = adapter::game_base();
    if (!base) { s_failed = false; return false; }
    g_game_base_addr = reinterpret_cast<uintptr_t>(base);
    uint8_t a[8] = {}, b[8] = {}, h[sizeof kByHashBytes] = {};
    if (!rd(base + kPickGenreRva, a, 8) || memcmp(a, kPickGenreBytes, 8) != 0 ||
        !rd(base + kPickListRva, b, 8) || memcmp(b, kPickListBytes, 8) != 0 ||
        !rd(base + kByHashRva, h, sizeof h) || memcmp(h, kByHashBytes, sizeof h) != 0) {
        L("world mix: the game's station pickers are not where expected; world_genre none/any off");
        return false;
    }
    if (!g_page) g_page = adapter::hooks::alloc_near_exec_page(base);
    if (!g_page) { L("world mix: no memory near the game; world_genre none/any off"); return false; }
    uint8_t* t1 = hook(g_hook_genre, base + kPickGenreRva, 0, (void*)&detour_genre);
    if (t1) g_orig_genre = reinterpret_cast<PickGenreFn>(t1);
    uint8_t* t2 = t1 ? hook(g_hook_list, base + kPickListRva, 64, (void*)&detour_list) : nullptr;
    if (t2) g_orig_list = reinterpret_cast<PickListFn>(t2);
    uint8_t* t3 = t2 ? hook(g_hook_hash, base + kByHashRva, 128, (void*)&detour_hash) : nullptr;
    if (t3) g_orig_hash = reinterpret_cast<ByHashFn>(t3);
    if (!t1 || !t2 || !t3) {
        unhook(g_hook_list);
        unhook(g_hook_genre);
        L("world mix: could not hook the game's station pickers; world_genre none/any off");
        return false;
    }
    uint8_t e[sizeof(kEmitterSetupBytes)] = {};
    g_wm_log = L;
    if (rd(base + kEmitterSetupRva, e, sizeof(e)) && memcmp(e, kEmitterSetupBytes, sizeof(e)) == 0) {
        uint8_t* t4 = hook(g_hook_emitter, base + kEmitterSetupRva, 192, (void*)&detour_emitter);
        if (t4) {
            g_orig_emitter = reinterpret_cast<EmitterSetupFn>(t4);
            L("world mix: static audio emitter hook active (iHack world emitter hijack ready)");
        }
    } else {
        L("world mix: static emitter setup signature mismatch; continuing without static emitter hook");
    }
    uint8_t st[sizeof(kStaticTickBytes)] = {};
    uint8_t gr[sizeof(kEnvGetRadioBytes)] = {};
    if (rd(base + kStaticTickRva, st, sizeof(st)) && memcmp(st, kStaticTickBytes, sizeof(st)) == 0 &&
        rd(base + kEnvGetRadioRva, gr, sizeof(gr)) && memcmp(gr, kEnvGetRadioBytes, sizeof(gr)) == 0) {
        uint8_t* t5 = hook(g_hook_static_tick, base + kStaticTickRva, 256, (void*)&detour_static_tick, 6);
        uint8_t* t6 = t5 ? hook(g_hook_get_radio, base + kEnvGetRadioRva, 320, (void*)&detour_get_radio, 6) : nullptr;
        if (t5 && t6) {
            g_orig_static_tick = reinterpret_cast<StaticTickFn>(t5);
            g_orig_get_radio = reinterpret_cast<EnvGetRadioFn>(t6);
            L("world mix: 3D static speaker & radio query hooks active");
        } else {
            if (t5) unhook(g_hook_static_tick);
        }
    }
    uint8_t su[sizeof(kStaticUpdateBytes)] = {};
    uint8_t eq[sizeof(kEmitterEnableQueryBytes)] = {};
    uint8_t cc[sizeof(kCheckCondBytes)] = {};
    if (rd(base + kStaticUpdateRva, su, sizeof(su)) && memcmp(su, kStaticUpdateBytes, sizeof(su)) == 0 &&
        rd(base + kEmitterEnableQueryRva, eq, sizeof(eq)) && memcmp(eq, kEmitterEnableQueryBytes, sizeof(eq)) == 0 &&
        rd(base + kCheckCondRva, cc, sizeof(cc)) && memcmp(cc, kCheckCondBytes, sizeof(cc)) == 0) {
        uint8_t* t7 = hook(g_hook_static_update, base + kStaticUpdateRva, 384, (void*)&detour_static_update, 7);
        uint8_t* t8 = t7 ? hook(g_hook_enable_query, base + kEmitterEnableQueryRva, 448, (void*)&detour_enable_query, 6) : nullptr;
        uint8_t* t9 = t8 ? hook(g_hook_check_cond, base + kCheckCondRva, 512, (void*)&detour_check_cond, 9) : nullptr;
        if (t7 && t8 && t9) {
            g_orig_static_update = reinterpret_cast<StaticUpdateFn>(t7);
            g_orig_enable_query = reinterpret_cast<EmitterEnableQueryFn>(t8);
            g_orig_check_cond = reinterpret_cast<CheckCondFn>(t9);
            L("world mix: hijacked venue combat/shootout persistence hooks active");
        } else {
            if (t8) unhook(g_hook_enable_query);
            if (t7) unhook(g_hook_static_update);
        }
    }
    uint8_t sv[sizeof(kStaticVolUpdateBytes)] = {};
    uint8_t rv[sizeof(kStaticRadioVolBytes)] = {};
    uint8_t sdb[sizeof(kStaticSetVolDbBytes)] = {};
    if (rd(base + kStaticVolUpdateRva, sv, sizeof(sv)) && memcmp(sv, kStaticVolUpdateBytes, sizeof(sv)) == 0 &&
        rd(base + kStaticRadioVolRva, rv, sizeof(rv)) && memcmp(rv, kStaticRadioVolBytes, sizeof(rv)) == 0) {
        uint8_t* t10 = hook(g_hook_static_vol, base + kStaticVolUpdateRva, 576, (void*)&detour_static_vol, 6);
        uint8_t* t11 = t10 ? hook(g_hook_radio_vol, base + kStaticRadioVolRva, 640, (void*)&detour_radio_vol, 10) : nullptr;
        if (t10 && t11) {
            g_orig_static_vol = reinterpret_cast<StaticVolFn>(t10);
            g_orig_radio_vol = reinterpret_cast<StaticVolFn>(t11);
            if (rd(base + kStaticSetVolDbRva, sdb, sizeof(sdb)) && memcmp(sdb, kStaticSetVolDbBytes, sizeof(sdb)) == 0) {
                uint8_t* t12 = hook(g_hook_set_vol_db, base + kStaticSetVolDbRva, 704, (void*)&detour_set_vol_db, 10);
                if (t12) {
                    g_orig_set_vol_db = reinterpret_cast<StaticSetVolDbFn>(t12);
                }
            }
            L("world mix: hijacked speaker combat-ducking & dB-reset hooks active (set_db=%d)", g_orig_set_vol_db ? 1 : 0);
        } else {
            if (t10) unhook(g_hook_static_vol);
        }
    }
    uint8_t smr[sizeof(kShouldMuteRadioBytes)] = {};
    uint8_t imp[sizeof(kIsMusicPlayingBytes)] = {};
    if (rd(base + kShouldMuteRadioRva, smr, sizeof(smr)) && memcmp(smr, kShouldMuteRadioBytes, sizeof(smr)) == 0) {
        uint8_t* t13 = hook(g_hook_should_mute_radio, base + kShouldMuteRadioRva, 768, (void*)&detour_should_mute_radio, 9);
        if (t13) g_orig_should_mute_radio = reinterpret_cast<MusicQueryFn>(t13);
    }
    if (rd(base + kIsMusicPlayingRva, imp, sizeof(imp)) && memcmp(imp, kIsMusicPlayingBytes, sizeof(imp)) == 0) {
        uint8_t* t14 = hook(g_hook_is_music_playing, base + kIsMusicPlayingRva, 832, (void*)&detour_is_music_playing, 7);
        if (t14) g_orig_is_music_playing = reinterpret_cast<MusicQueryFn>(t14);
    }
    L("world mix: wanted/chase score radio-persistence hooks active (mute=%d playing=%d)",
      g_orig_should_mute_radio ? 1 : 0, g_orig_is_music_playing ? 1 : 0);
    return true;
}

} // namespace

uint32_t world_genre_hash(const char* name)
{
    const std::string s = std::string("radio_genre_") + (name ? name : "");
    uint32_t h = 0;
    for (char ch : s) {
        h += (uint8_t)((ch >= 'A' && ch <= 'Z') ? ch - 'A' + 'a' : ch);
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

void world_mix_set_policy(LogFn L, const char* world_genre, int share, bool hooks)
{
    std::string name;
    for (const char* p = world_genre ? world_genre : ""; *p; ++p)
        name += (*p >= 'A' && *p <= 'Z') ? char(*p - 'A' + 'a') : *p;
    const Mode mode = (name.empty() || name == "none" || name == "off" || name == "0") ? Mode::none
                    : name == "any" ? Mode::any : Mode::genre;
    g_share = share < 0 ? 0 : share > 100 ? 100 : share;
    if (!hooks) { g_mode = Mode::genre; return; }
    if (mode != Mode::genre && !install(L)) { g_mode = Mode::genre; return; }
    if (g_mode == mode) return;
    g_mode = mode;
    if (mode == Mode::none)
        L("world mix: never: a car or place whose pick lands on Custom picks again (world_genre=none)");
    else if (mode == Mode::any)
        L("world mix: any genre: about %d%% of the stations picked for cars and places become Custom "
          "(world_genre=any, world_share=%d; fixed stations stay)", (int)g_share, (int)g_share);
}

void world_mix_set_custom_radio_active(bool active)
{
    g_custom_radio_active.store(active, std::memory_order_relaxed);
}

void world_mix_set_scanner_active(bool active)
{
    g_scanner_active.store(active, std::memory_order_relaxed);
}

void world_mix_set_interior_hijack(bool active)
{
    const bool prev = g_interior_hijack_active.exchange(active, std::memory_order_relaxed);
    if (!active && prev) {
        std::lock_guard<std::mutex> lk(g_em_mu);
        g_active_interior_emitters.clear();
    }
}

static void restore_static_emitter_safe(const WorldEmitterInfo& e, ULONGLONG now)
{
    if (!e.has_pos || e.key <= 0x10000) return;
    // Never poke a stale/streamed-out emitter object pointer from the script thread
    if (!e.last_seen_ms || now < e.last_seen_ms || (now - e.last_seen_ms) > 2000ULL) return;
    if (e.orig_station_ptr > 0x10000) {
        wr64(reinterpret_cast<void*>(e.key + 0x4C8), e.orig_station_ptr);
        wr32(reinterpret_cast<void*>(e.key + 0x4D8), 4u);
    } else {
        // State 4 tells the audio engine obj+0x4C8 is a live audRadioStation*;
        // writing 0 with state 4 causes an immediate NULL+0x58 dereference at game+0x509510D.
        wr32(reinterpret_cast<void*>(e.key + 0x4D8), 0u);
        wr64(reinterpret_cast<void*>(e.key + 0x4C8), 0ULL);
    }
}

void world_mix_set_emitter_hijacked(uint64_t key, bool hijacked)
{
    if (!key) return;
    uint64_t env_key = 0;
    uint32_t orig_st = 0;
    bool has_pos = false;
    float hx = 0.0f, hy = 0.0f, hz = 0.0f;
    int affected = 0;
    {
        std::lock_guard<std::mutex> lk(g_em_mu);
        for (const auto& e : g_emitters) {
            if (e.key == key) {
                if (e.env_key) env_key = e.env_key;
                orig_st = e.orig_station;
                if (e.has_pos) { has_pos = true; hx = e.x; hy = e.y; hz = e.z; }
                break;
            }
        }
        if (hijacked) {
            g_hijacked_emitters.insert(key);
            if (env_key) g_hijacked_envs.insert(env_key);
            if (has_pos) {
                bool dup_zone = false;
                for (const auto& zn : g_hijacked_zones) {
                    if (zn.env_key == env_key && env_key != 0) { dup_zone = true; break; }
                    const float dx = zn.x - hx, dy = zn.y - hy, dz = zn.z - hz;
                    if (zn.env_key == env_key && (dx * dx + dy * dy + dz * dz) <= 64.0f) { dup_zone = true; break; }
                }
                if (!dup_zone) {
                    g_hijacked_zones.push_back({hx, hy, hz, env_key ? kZoneFallbackRadiusM : kOutdoorCombineRadiusM, env_key});
                }
                // Accurately map venue speakers:
                // - Indoor venue (env_key != 0): combine ONLY speakers sharing the EXACT same building/venue env_key!
                // - Outdoor speaker (env_key == 0): combine ONLY un-grouped outdoor speakers within 10m & same floor.
                for (auto& e : g_emitters) {
                    bool match = false;
                    if (env_key != 0) {
                        match = (e.env_key == env_key);
                    } else if (e.has_pos && e.env_key == 0) {
                        const float dx = e.x - hx, dy = e.y - hy, dz = e.z - hz;
                        match = (std::abs(dz) <= 4.0f) && ((dx * dx + dy * dy + dz * dz) <= (kOutdoorCombineRadiusM * kOutdoorCombineRadiusM));
                    }
                    if (match) {
                        e.hijacked = true;
                        g_hijacked_emitters.insert(e.key);
                        if (e.env_key) g_hijacked_envs.insert(e.env_key);
                        ++affected;
                    }
                }
            } else {
                for (auto& e : g_emitters) {
                    if (e.key == key || (env_key != 0 && e.env_key == env_key)) {
                        e.hijacked = true;
                        g_hijacked_emitters.insert(e.key);
                        ++affected;
                    }
                }
            }
        } else {
            g_hijacked_emitters.erase(key);
            if (has_pos || env_key != 0) {
                std::vector<HijackedZone> removed_zones;
                for (size_t i = 0; i < g_hijacked_zones.size();) {
                    bool rm = false;
                    const auto& zn = g_hijacked_zones[i];
                    if (env_key != 0 && zn.env_key == env_key) {
                        rm = true;
                    } else if (has_pos) {
                        const float dx = zn.x - hx;
                        const float dy = zn.y - hy;
                        const float dz = zn.z - hz;
                        const float r = (zn.radius > kOutdoorCombineRadiusM) ? zn.radius : kOutdoorCombineRadiusM;
                        rm = (std::abs(dz) <= 10.5f) && ((dx * dx + dy * dy + dz * dz) <= (r * r));
                    }
                    if (rm) {
                        removed_zones.push_back(zn);
                        g_hijacked_zones.erase(g_hijacked_zones.begin() + static_cast<ptrdiff_t>(i));
                    } else {
                        ++i;
                    }
                }
                for (auto& e : g_emitters) {
                    bool match = (e.key == key);
                    if (!match && env_key != 0 && e.env_key == env_key) {
                        match = true;
                    }
                    if (!match && e.hijacked) {
                        for (const auto& rz : removed_zones) {
                            if (rz.env_key != 0 && e.env_key == rz.env_key) { match = true; break; }
                            if (e.has_pos) {
                                const float dx = e.x - rz.x, dy = e.y - rz.y, dz = e.z - rz.z;
                                if (std::abs(dz) <= 10.5f && (dx * dx + dy * dy + dz * dz) <= (rz.radius * rz.radius)) {
                                    match = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (!match && has_pos && e.has_pos && e.env_key == 0) {
                        const float dx = e.x - hx, dy = e.y - hy, dz = e.z - hz;
                        match = (std::abs(dz) <= 4.0f) && ((dx * dx + dy * dy + dz * dz) <= (kOutdoorCombineRadiusM * kOutdoorCombineRadiusM));
                    }
                    if (match) {
                        e.hijacked = false;
                        g_hijacked_emitters.erase(e.key);
                        restore_static_emitter_safe(e, GetTickCount64());
                        ++affected;
                    }
                }
            } else {
                for (auto& e : g_emitters) {
                    if (e.key == key) {
                        e.hijacked = false;
                        restore_static_emitter_safe(e, GetTickCount64());
                        ++affected;
                    }
                }
            }
            // Rebuild g_hijacked_envs cleanly from remaining hijacked emitters
            g_hijacked_envs.clear();
            for (const auto& e : g_emitters) {
                if (e.hijacked && e.env_key) g_hijacked_envs.insert(e.env_key);
            }
            if (g_hijacked_zones.empty()) {
                g_player_in_hijacked_zone.store(false, std::memory_order_relaxed);
            }
        }
        g_has_hijacked_static.store(!g_hijacked_emitters.empty() || !g_hijacked_zones.empty(), std::memory_order_relaxed);
    }
    if (g_wm_log) {
        g_wm_log("world mix: speaker 0x%llX env=0x%llX hijack=%d orig_st=0x%08X combined=%d",
                 (unsigned long long)key, (unsigned long long)env_key, hijacked ? 1 : 0, orig_st, affected);
    }
}

void world_mix_set_player_pos(float x, float y, float z)
{
    if (!g_has_hijacked_static.load(std::memory_order_relaxed)) {
        g_player_in_hijacked_zone.store(false, std::memory_order_relaxed);
        return;
    }
    std::lock_guard<std::mutex> lk(g_em_mu);
    const bool in_z = !g_hijacked_zones.empty() && inside_any_zone_locked(x, y, z);
    g_player_in_hijacked_zone.store(in_z, std::memory_order_relaxed);
}

bool world_mix_is_emitter_hijacked(uint64_t key)
{
    if (!key || !g_has_hijacked_static.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lk(g_em_mu);
    return g_hijacked_emitters.find(key) != g_hijacked_emitters.end();
}

void world_mix_mute_emitter(uint64_t key, uint64_t duration_ms)
{
    if (!key) return;
    const ULONGLONG until = GetTickCount64() + (duration_ms ? duration_ms : 60000ULL);
    {
        std::lock_guard<std::mutex> lk(g_em_mu);
        g_muted_emitters[key] = until;
        g_has_muted_static.store(true, std::memory_order_relaxed);
    }
    if (g_orig_set_vol_db && key > 0x10400) {
        g_orig_set_vol_db(key + 0x338, -100.0f);
    }
    if (g_orig_static_vol && key > 0x10000) {
        g_orig_static_vol(key, 0.0f);
    }
    if (g_wm_log) {
        g_wm_log("world mix: muted detonated speaker 0x%llX for %llums",
                 (unsigned long long)key, (unsigned long long)duration_ms);
    }
}

bool world_mix_is_emitter_muted(uint64_t key)
{
    return is_static_emitter_muted_fast(key);
}

void world_mix_clear_hijacked_emitters()
{
    std::lock_guard<std::mutex> lk(g_em_mu);
    g_hijacked_emitters.clear();
    g_active_interior_emitters.clear();
    g_saved_sound_slots.clear();
    g_saved_slot_db.clear();
    g_muted_emitters.clear();
    g_hijacked_envs.clear();
    g_hijacked_zones.clear();
    g_player_in_hijacked_zone.store(false, std::memory_order_relaxed);
    g_interior_hijack_active.store(false, std::memory_order_relaxed);
    g_has_hijacked_static.store(false, std::memory_order_relaxed);
    g_has_muted_static.store(false, std::memory_order_relaxed);
    const ULONGLONG now = GetTickCount64();
    for (auto& e : g_emitters) {
        if (e.hijacked) {
            restore_static_emitter_safe(e, now);
        }
        e.hijacked = false;
    }
}

std::vector<WorldEmitterInfo> world_mix_active_emitters(uint64_t max_age_ms)
{
    const ULONGLONG now = GetTickCount64();
    std::vector<WorldEmitterInfo> out;
    std::lock_guard<std::mutex> lk(g_em_mu);
    for (auto it = g_muted_emitters.begin(); it != g_muted_emitters.end();) {
        if (now >= it->second) it = g_muted_emitters.erase(it);
        else ++it;
    }
    if (g_muted_emitters.empty()) g_has_muted_static.store(false, std::memory_order_relaxed);
    for (const auto& e : g_emitters) {
        if (g_muted_emitters.find(e.key) != g_muted_emitters.end()) continue;
        if (max_age_ms == 0 || e.hijacked || (e.last_seen_ms && now >= e.last_seen_ms && (now - e.last_seen_ms) <= max_age_ms)) {
            out.push_back(e);
        }
    }
    return out;
}

bool world_mix_any_hijacked_emitter_active(uint64_t max_age_ms)
{
    if (!g_has_hijacked_static.load(std::memory_order_relaxed)) return false;
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_em_mu);
    for (const auto& e : g_emitters) {
        if (e.hijacked && e.last_seen_ms && now >= e.last_seen_ms && (now - e.last_seen_ms) <= max_age_ms) {
            return true;
        }
    }
    return false;
}

void world_mix_uninstall()
{
    g_custom_radio_active.store(false, std::memory_order_relaxed);
    unhook(g_hook_is_music_playing);
    unhook(g_hook_should_mute_radio);
    unhook(g_hook_set_vol_db);
    unhook(g_hook_radio_vol);
    unhook(g_hook_static_vol);
    unhook(g_hook_check_cond);
    unhook(g_hook_enable_query);
    unhook(g_hook_static_update);
    unhook(g_hook_get_radio);
    unhook(g_hook_static_tick);
    unhook(g_hook_emitter);
    unhook(g_hook_hash);
    unhook(g_hook_list);
    unhook(g_hook_genre);
}

} // namespace fm
