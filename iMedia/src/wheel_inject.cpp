// wheel_inject.cpp  --  put a "Custom" station on the radio wheel (PC / Xbox build 1.0.2.1).
//
// Port of custom radio's PS5 game_add_custom() + game_ui_entry() (src/player/game.c), with offsets
// confirmed by the wheel probe on the user's PC build:
//
//                         PS5 (PPSA38500)   PC 1.0.2.1   probe evidence
//   radio object ptr      eboot+0xDCEC6C0   +0x0AB5CDF8  object found, list/counts valid
//   UI table / count      +0x008 / +0x010   same         24 entries, fd094486 + 914c61b6 present
//   station list          +0x040            same         22 wheel stations in order
//   total count           +0x840            same         141
//   wheel count           +0x964            same         22
//   list-changed flag     +0x978            +0x978?      (byte written, see below)
//   current station       +0xF68            +0xF60       current-station pointer
//   station asset ptr     +0x368            +0x360       hashes resolve at +0x360
//   station self-ptrs     0/18/198/270      0/18/190/268
//
// The clone lives in memory this plugin allocates (PS5 had to borrow an unused BSS page).
// Instead of the PS5's field-by-field reset (its offsets before +0x190 are not known on PC yet),
// the template station is copied whole, its self-pointers are rebased, and the cloned asset
// gets the Custom hash with its track lists cleared, so the game has nothing to play on it.

#include "wheel_inject.hpp"
#include "game_adapter.hpp"
#include "wheel_probe.hpp"
#include "world_mix.hpp"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace fm {
namespace {

constexpr uintptr_t kRadioPtrRva = adapter::rva::radio::kRadioAudioEntityPtr;
constexpr uint32_t O_TAB = 0x8, O_TAB_CNT = 0x10, O_LIST = 0x40, O_COUNT = 0x840, O_WHEEL = 0x964;
constexpr uint32_t O_CHANGE = 0x978, O_CUR = 0xF60;
constexpr uint32_t ST_SIZE = 0x668;     // PS5 0x670, minus the 8-byte shift seen on PC
constexpr uint32_t ST_ASSET = 0x360;
constexpr uint32_t AS_OFF = 0x700, AS_MAX = 0x400;
constexpr uint32_t ATMAP_OFF = 0x1000;    // private 1-bucket music-only atMap inside g_clone (0x2000 alloc)
constexpr uint32_t kMusicCategoryHash = 0x2BE42A81u; // verified via ChooseNextTrack 0x245DF3C & PickNextCategory 0x1CB405
constexpr uint32_t ICON_DONOR = 0x914C61B6u;
constexpr uint32_t kTemplateStationHash = 0xFD094486u;   // joaat("radio_mudclub"), Thrillbilly Mud Club Radio

uintptr_t g_obj = 0;
uint8_t* g_clone = nullptr;   // 0x2000 bytes: station at +0, asset at +0x700, private music-only atMap at +0x1000
bool g_built = false;

// Hook ShouldPlayOverlay3 (game+0x04EDDAC0, called by audRadioStation::UpdateQueue 0x00219B3E)
// so song-specific DJ intros/outros and RadioStationSettings Array 2 station IDs ("This is Back Country Radio")
// NEVER fire on Custom (g_clone), while every other station (including Back Country Radio) is 100% untouched.
constexpr uintptr_t kOverlay3Rva = adapter::rva::radio::kShouldPlayOverlay3;
constexpr uint8_t kOverlay3Prologue[16] = {
    0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC,
    0x28, 0x48, 0x8D, 0xB1, 0x58, 0x01, 0x00, 0x00
};
using ShouldPlayOverlay3Fn = uint8_t(__fastcall*)(uintptr_t station);
ShouldPlayOverlay3Fn g_orig_overlay3 = nullptr;
bool g_overlay3_hooked = false;

uint8_t __fastcall overlay3_detour(uintptr_t station)
{
    if (g_clone && station == reinterpret_cast<uintptr_t>(g_clone)) return 0;
    return g_orig_overlay3(station);
}

void install_overlay3_hook(LogFn L)
{
    if (g_overlay3_hooked) return;
    uint8_t* base = adapter::game_base();
    if (!base) return;
    uint8_t* target = base + kOverlay3Rva;
    uint8_t* tramp = adapter::hooks::alloc_exec_page();
    if (!tramp) return;
    void* orig = nullptr;
    if (!adapter::hooks::install_abs_detour(target, kOverlay3Prologue, 16, tramp, &overlay3_detour, nullptr, &orig)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        L("wheel: ShouldPlayOverlay3 prologue mismatch at game+%X", (unsigned)kOverlay3Rva);
        return;
    }
    g_orig_overlay3 = reinterpret_cast<ShouldPlayOverlay3Fn>(orig);
    g_overlay3_hooked = true;
    L("wheel: hooked ShouldPlayOverlay3 at game+%X (blocks DJ intros/outros/IDs on Custom only)", (unsigned)kOverlay3Rva);
}
int g_icon_slot = 0;
uint32_t g_label = 0xFD094486u;   // text label for Custom's name (set by the plugin)
uint8_t* g_tab = nullptr;
bool g_silence = true;

// World mix: the genre Custom carries, so passing cars and world radios can pick it (see
// wheel_set_world_genre). Station +0x380 points at the station's genre object (game metadata type
// 0x15: header "15 xx aa aa aa 00 00 00", name hash joaat("RADIO_GENRE_<name>") at +8). Every
// genre-based pick in the game (a driver's taste, a shop's or bar's genre list) compares this
// pointer, so while it is empty the game never chooses Custom by itself.
constexpr uint32_t ST_GENRE = 0x380;
std::string g_genre_name;         // as written in radio.ini ("" = none)
uint64_t g_genre_want = 0;        // genre object Custom should carry (0 = none)
uint64_t g_tpl_genre = 0;         // the template station's own genre object (a known good one)
bool g_genre_resolved = false;

bool rd(uintptr_t a, void* out, size_t n)
{
    if (a < 0x10000) return false;
    __try { memcpy(out, reinterpret_cast<const void*>(a), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool wr(uintptr_t a, const void* in, size_t n)
{
    if (a < 0x10000) return false;
    __try { memcpy(reinterpret_cast<void*>(a), in, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
uint64_t rq(uintptr_t a) { uint64_t v = 0; rd(a, &v, 8); return v; }
uint32_t rd32(uintptr_t a) { uint32_t v = 0; rd(a, &v, 4); return v; }

uint32_t station_hash(uintptr_t s)
{
    const uint64_t a = rq(s + ST_ASSET);
    return a ? rd32(a + 8) : 0;
}

void hexdump(LogFn L, const char* tag, uintptr_t a, size_t n)
{
    for (size_t off = 0; off < n; off += 32) {
        uint8_t b[32] = {};
        rd(a + off, b, 32);
        char line[128];
        int k = snprintf(line, sizeof line, "%s +%03zX:", tag, off);
        for (int i = 0; i < 32; ++i) k += snprintf(line + k, sizeof line - k, i % 8 ? "%02x" : " %02x", b[i]);
        L("%s", line);
    }
}

bool is_genre_obj(uint64_t p)
{
    uint8_t h[8];
    return rd((uintptr_t)p, h, 8) && h[0] == 0x15 && h[2] == 0xAA && h[3] == 0xAA && h[4] == 0xAA &&
           h[5] == 0 && h[6] == 0 && h[7] == 0;
}

// A genre object the game is using, to search the others from: they all sit together in the game's
// radio data (about 1.5 KB for the 79 genres of 1.0.2.1).
uint64_t known_genre()
{
    if (is_genre_obj(g_tpl_genre)) return g_tpl_genre;
    const uint32_t wheel = g_obj ? rd32(g_obj + O_WHEEL) : 0;
    for (uint32_t i = 0; i < wheel && i < 64; ++i) {
        const uint64_t s = rq(g_obj + O_LIST + 8ull * i);
        if (s && s != (uint64_t)(uintptr_t)g_clone && is_genre_obj(rq((uintptr_t)s + ST_GENRE)))
            return rq((uintptr_t)s + ST_GENRE);
    }
    return 0;
}

// The genre object with this name hash, searched near a known one.
uint64_t find_genre(uint64_t from, uint32_t hash)
{
    constexpr uint64_t kSpan = 0x4000;
    static uint8_t buf[2 * kSpan + 16];
    const uint64_t lo = (from - kSpan) & ~0xFFFull;
    const size_t n = sizeof buf - 16;
    for (size_t off = 0; off < n; off += 0x1000)   // page by page: an unreadable page stays zero
        if (!rd((uintptr_t)(lo + off), buf + off, 0x1000)) memset(buf + off, 0, 0x1000);
    memset(buf + n, 0, 16);
    for (size_t i = 0; i + 12 <= n; ++i) {
        if (buf[i] != 0x15 || buf[i + 2] != 0xAA || buf[i + 3] != 0xAA || buf[i + 4] != 0xAA ||
            buf[i + 5] || buf[i + 6] || buf[i + 7])
            continue;
        uint32_t h;
        memcpy(&h, buf + i + 8, 4);
        if (h == hash) return lo + i;
    }
    return 0;
}

void resolve_genre(LogFn L)
{
    g_genre_resolved = true;
    g_genre_want = 0;
    std::string name;
    for (char ch : g_genre_name) name += (ch >= 'A' && ch <= 'Z') ? char(ch - 'A' + 'a') : ch;
    if (name.empty() || name == "none" || name == "off" || name == "0") {
        L("world mix: Custom has no genre (world_genre=none)");
        return;
    }
    if (name == "any") {
        L("world mix: Custom has no genre of its own (world_genre=any): world_share decides how often");
        return;
    }
    const uint64_t from = known_genre();
    if (!from) { L("world mix: no station genre found to start from; Custom stays out of the mix"); return; }
    g_genre_want = find_genre(from, world_genre_hash(name.c_str()));
    if (g_genre_want)
        L("world mix: Custom has the genre '%s': cars and world radios that like it may play Custom",
          name.c_str());
    else
        L("world mix: the game has no genre '%s' (see the list in radio.ini); Custom stays out of the mix",
          name.c_str());
}

bool find_object(LogFn L)
{
    uint8_t* base = adapter::game_base();
    static bool said = false;
    if (!base) { if (!said) L("wheel: game image not found"); said = true; return false; }
    g_obj = (uintptr_t)rq((uintptr_t)base + kRadioPtrRva);
    if (!g_obj) { if (!said) L("wheel: radio object not created yet, waiting"); said = true; return false; }
    return true;
}

// Custom's own name/logo record in the wheel's UI table ({station hash, text label, logo, 0}).
// The PS5 mod re-labelled the fd094486 (Thrillbilly) record instead; this appends a new one so
// every existing record stays exactly as the game made it.
void ui_entry(LogFn L, uint32_t wheel)
{
    const uintptr_t tab = (uintptr_t)rq(g_obj + O_TAB);
    uint16_t cnt = 0, cap = 0;
    rd(g_obj + O_TAB_CNT, &cnt, 2);
    rd(g_obj + O_TAB_CNT + 2, &cap, 2);
    if (!tab || !cnt || cnt > 200) { L("wheel: ui table not as expected (%u)", cnt); return; }

    // Logo: copied by value from another record (that record is not changed).
    // station_icon = -1: the logo of the hidden station Custom is copied from (Thrillbilly Mud Club
    // Radio, not on the wheel); custom_logo.cpp gives that texture the user's own logo.
    uint32_t want = ICON_DONOR;
    if (g_icon_slot == -1)
        want = kTemplateStationHash;
    else if (g_icon_slot > 0 && (uint32_t)g_icon_slot < wheel)
        want = station_hash((uintptr_t)rq(g_obj + O_LIST + 8ull * (g_icon_slot - 1)));
    auto find_logo = [&](uint32_t hash) -> uint64_t {
        for (uint16_t i = 0; i < cnt; ++i)
            if (rd32(tab + i * 0x18u) == hash) return rq(tab + i * 0x18u + 8);
        return 0;
    };
    uint64_t logo = find_logo(want);
    if (!logo && want != ICON_DONOR) {
        L("wheel: no logo for station %08X (station_icon=%d), using the default", want, g_icon_slot);
        logo = find_logo(ICON_DONOR);
    }

    for (uint16_t i = 0; i < cnt; ++i)
        if (rd32(tab + i * 0x18u) == kCustomHash) {
            const uint32_t lbl = g_label;
            wr(tab + i * 0x18u + 4, &lbl, 4);
            if (logo) wr(tab + i * 0x18u + 8, &logo, 8);
            L("wheel: Custom ui record already present (%u), refreshed", i);
            return;
        }

    uint8_t rec[0x18] = {};
    memcpy(rec, &kCustomHash, 4);
    memcpy(rec + 4, &g_label, 4);
    memcpy(rec + 8, &logo, 8);
    L("wheel: ui table %llx count %u capacity %u", (unsigned long long)tab, cnt, cap);
    if (cap > cnt && cap < 1024) {
        // Room in the game's own array: append in place.
        const uint16_t c1 = cnt + 1;
        if (wr(tab + cnt * 0x18u, rec, sizeof rec) && wr(g_obj + O_TAB_CNT, &c1, 2))
            L("wheel: Custom ui record appended (%u, label %08X)", cnt, g_label);
        return;
    }
    // Full: move the table to our own (larger) copy. The game's array is left allocated.
    if (!g_tab) g_tab = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!g_tab || (cnt + 1u) * 0x18u > 0x4000) { L("wheel: ui table copy failed"); return; }
    if (!rd(tab, g_tab, cnt * 0x18u)) { L("wheel: ui table unreadable"); return; }
    memcpy(g_tab + cnt * 0x18u, rec, sizeof rec);
    const uint64_t nt = (uint64_t)(uintptr_t)g_tab;
    const uint16_t c1 = cnt + 1;
    bool ok = wr(g_obj + O_TAB, &nt, 8) && wr(g_obj + O_TAB_CNT, &c1, 2);
    if (ok && cap >= cnt && cap < 1024) { const uint16_t nc = c1; ok = wr(g_obj + O_TAB_CNT + 2, &nc, 2); }
    L("wheel: ui table moved to %p with a Custom record (label %08X) %s", g_tab, g_label, ok ? "ok" : "FAILED");
}

bool build_clone(LogFn L, uintptr_t tpl)
{
    if (!g_clone) {
        g_clone = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!g_clone) { L("wheel: VirtualAlloc failed"); return false; }
    }
    memset(g_clone, 0, 0x2000);
    if (!rd(tpl, g_clone, ST_SIZE)) { L("wheel: template unreadable"); return false; }

    // Rebase pointers that point inside the template onto the clone.
    const uintptr_t c = (uintptr_t)g_clone;
    int rebased = 0;
    for (uint32_t k = 0; k + 8 <= ST_SIZE; k += 8) {
        uint64_t v;
        memcpy(&v, g_clone + k, 8);
        if (v >= tpl && v < tpl + ST_SIZE) { v = c + (v - tpl); memcpy(g_clone + k, &v, 8); ++rebased; }
    }

    // PS5 game_add_custom() resets the clone to an empty, idle station. Offsets mapped to PC using the
    // template dumps (PS5 +0x14/+0x20/+0x120 unchanged on PC; PS5 +0x338.. and +0x370.. are 8 lower).
    auto put32 = [&](uint32_t o, uint32_t v) { memcpy(g_clone + o, &v, 4); };
    auto put64 = [&](uint32_t o, uint64_t v) { memcpy(g_clone + o, &v, 8); };
    put32(0x14, 0);                                   // inline list count
    memset(g_clone + 0x20, 0, 0x100);                 // inline list storage (+0x18 still points here)
    put32(0x120, 10); put64(0x124, 0); put32(0x12C, 0);
    put64(0x330, 0xFFFFFFFFull); put32(0x338, 0); put64(0x340, 0x7F); put64(0x348, 0x7F);
    memset(g_clone + 0x350, 0, 0x10);
    memcpy(&g_tpl_genre, g_clone + ST_GENRE, 8);      // the template's genre, before it is cleared
    memset(g_clone + 0x368, 0, 0x38);                 // playback state after the asset pointer
                                                      // (the genre at +0x380 too: set again below)
    put64(0x3A0, 0xBFF0000000000000ull);              // -1.0
    memset(g_clone + 0x3E7, 0, 0x60A - 0x3E7);
    put32(0x61C, 0xFFFFFFFFu);                        // no physical slot
    // Lock station to pure music-only mode from frame 0 (verified via 0x1CB250/0x1CB450/0xF3D4F0/0x4C02D20):
    //   +0x64E = 0 -> disables RadioStationTransitionTable in PickNextCategory (always picks 0x2BE42A81 MUSIC)
    //   +0x64F = 0 -> MUST remain 0! (0xF3D4F0 rejects 0x2BE42A81 MUSIC if bit 0 of +0x64F is set!)
    //   +0x652 = 1 -> SET_RADIO_STATION_MUSIC_ONLY flag
    g_clone[0x64E] = 0;
    g_clone[0x64F] = 0;
    g_clone[0x652] = 1;
    if (g_silence) {
        // Runtime track lists copied from the template (atMap buckets + count): empty them so the
        // game has no song to stream on Custom.
        put64(0x3B8, 0);
        put32(0x3C0, 0);
        put64(0x3D0, 0);
        put32(0x3D8, 0);
    } else {
        // Isolate Custom's primary tracklist atMap (+0x3B8/+0x3C0) to a private 1-bucket map containing
        // ONLY 0x2BE42A81 (pure music, confirmed 2 music tracklists on Back Country), stripping all 6
        // DJ/station-ID/intro/outro/news/ad categories, while KEEPING secondary atMap (+0x3D0/+0x3D8, tl1)
        // intact so playback never starves.
        const uint64_t tpl_buckets = rq(tpl + 0x3B8);
        const uint32_t tpl_nbuckets = rd32(tpl + 0x3C0);
        uint64_t music_list_ptr = 0;
        uint32_t seen_nodes = 0;
        char keys_buf[320] = {};
        int kpos = 0;
        if (tpl_buckets && tpl_nbuckets > 0 && tpl_nbuckets <= 256) {
            for (uint32_t b = 0; b < tpl_nbuckets; ++b) {
                uint64_t node = rq((uintptr_t)tpl_buckets + 8ull * b);
                int guard = 0;
                while (node && guard++ < 32) {
                    const uint32_t key = rd32((uintptr_t)node);
                    const uint64_t val = rq((uintptr_t)node + 8);
                    const uint64_t nxt = rq((uintptr_t)node + 16);
                    const uint32_t cnt = val ? rd32((uintptr_t)val + 4) : 0;
                    ++seen_nodes;
                    if (kpos < (int)sizeof(keys_buf) - 24)
                        kpos += snprintf(keys_buf + kpos, sizeof(keys_buf) - kpos, "%s%08X(%u)", kpos ? "," : "", key, cnt);
                    if (key == kMusicCategoryHash && val) music_list_ptr = val;
                    node = nxt;
                }
            }
        }
        if (music_list_ptr) {
            const uint64_t node_addr = c + ATMAP_OFF + 0x10;
            put64(ATMAP_OFF + 0x00, node_addr);
            put32(ATMAP_OFF + 0x10, kMusicCategoryHash);
            put32(ATMAP_OFF + 0x14, 0);
            put64(ATMAP_OFF + 0x18, music_list_ptr);
            put64(ATMAP_OFF + 0x20, 0);
            put64(0x3B8, c + ATMAP_OFF);
            put32(0x3C0, 1);
            L("wheel: isolated private music-only atMap (kept %08X=%llx, kept tl1 intact, stripped %u categories from [%s])",
              kMusicCategoryHash, (unsigned long long)music_list_ptr, seen_nodes > 0 ? seen_nodes - 1 : 0, keys_buf);
        } else {
            L("wheel: WARNING music category %08X not found in template atMap (%u buckets, %u nodes: [%s])",
              kMusicCategoryHash, tpl_nbuckets, seen_nodes, keys_buf);
        }
    }

    // Asset (RadioStationSettings): copy, give it the Custom hash, strip TransitionTable (+0x18) and DJ/Ident (+0x20).
    const uintptr_t asset = (uintptr_t)rq(tpl + ST_ASSET);
    uint8_t as[AS_MAX] = {};
    if (!asset || !rd(asset, as, AS_MAX)) { L("wheel: template asset unreadable"); return false; }
    uint32_t alen = AS_MAX;
    for (uint32_t k = 12; k + 5 <= AS_MAX; ++k)
        if (as[k] == 0x10 && as[k + 2] == 0xa0 && as[k + 3] == 0xaa && as[k + 4] == 0xaa) { alen = k; break; }
    memcpy(as + 8, &kCustomHash, 4);
    // Zero TransitionTable (+0x18), DJ/Overlay SoundSet (+0x1C), DJ/Ident (+0x20), Overlay2 (+0x24),
    // and Overlay1 (+0x28) so PickNextCategory unconditionally picks 0x2BE42A81 (MUSIC) and
    // ShouldPlayOverlay1 (0x53EA870) & ShouldPlayOverlay2 (0x555DD80) always return false.
    uint32_t orig_trans = 0, orig_ss = 0, orig_ident = 0, orig_ov2 = 0, orig_ov1 = 0;
    memcpy(&orig_trans, as + 0x18, 4);
    memcpy(&orig_ss,    as + 0x1C, 4);
    memcpy(&orig_ident, as + 0x20, 4);
    memcpy(&orig_ov2,   as + 0x24, 4);
    memcpy(&orig_ov1,   as + 0x28, 4);
    memset(as + 0x18, 0, 20);
    if (g_silence) {
        if (alen > 0x48) { memset(as + 0x3c, 0, 4); memset(as + 0x40, 0, alen - 0x40); }
        memset(as + 0x38, 0, 4);
    }
    memcpy(g_clone + AS_OFF, as, alen);
    const uint64_t ca = c + AS_OFF;
    memcpy(g_clone + ST_ASSET, &ca, 8);
    install_overlay3_hook(L);
    L("wheel: stripped RadioStationSettings trans=%08X ss=%08X ident=%08X ov2=%08X ov1=%08X -> 0 (pure music standalone)",
      orig_trans, orig_ss, orig_ident, orig_ov2, orig_ov1);

    uint64_t tl0 = 0, tl1 = 0;
    memcpy(&tl0, g_clone + 0x3C0, 8);
    memcpy(&tl1, g_clone + 0x3D8, 8);
    uint32_t as38 = 0, as3c = 0, as40 = 0, as44 = 0, as48 = 0;
    memcpy(&as38, as + 0x38, 4);
    memcpy(&as3c, as + 0x3C, 4);
    memcpy(&as40, as + 0x40, 4);
    memcpy(&as44, as + 0x44, 4);
    memcpy(&as48, as + 0x48, 4);
    L("wheel: clone %p from template %llx (hash %08X, %d self-pointers rebased, asset %u bytes, tl0=%llx tl1=%llx as[38..48]=%08X %08X %08X %08X %08X)", g_clone,
      (unsigned long long)tpl, station_hash(tpl), rebased, alen, (unsigned long long)tl0, (unsigned long long)tl1, as38, as3c, as40, as44, as48);
    g_built = true;
    resolve_genre(L);
    memcpy(g_clone + ST_GENRE, &g_genre_want, 8);
    return true;
}

} // namespace

void wheel_set_world_genre(const char* name)
{
    g_genre_name = name ? name : "";
    g_genre_want = 0;
    g_genre_resolved = false;
}

void wheel_keep_genre(LogFn L)
{
    if (!g_built) return;
    // Keep pure music-only flags locked on Custom in case a mission/cutscene resets station flags.
    if (g_clone[0x64E] != 0) g_clone[0x64E] = 0;
    if (g_clone[0x64F] != 0) g_clone[0x64F] = 0;
    if (g_clone[0x652] != 1) g_clone[0x652] = 1;
    if (!g_genre_resolved) resolve_genre(L);
    uint64_t cur = 0;
    if (!rd((uintptr_t)g_clone + ST_GENRE, &cur, 8) || cur == g_genre_want) return;
    wr((uintptr_t)g_clone + ST_GENRE, &g_genre_want, 8);
    static int s_said = 0;
    if (s_said++ < 3) L("world mix: the game changed Custom's genre (%llx); set back", (unsigned long long)cur);
}

void wheel_set_icon_slot(int slot) { g_icon_slot = slot; }
void wheel_set_silence(bool on) { g_silence = on; }
void wheel_set_label(uint32_t label) { g_label = label; }

void* wheel_custom_settings() { return g_built ? g_clone + AS_OFF : nullptr; }

uintptr_t wheel_clone() { return g_built ? (uintptr_t)g_clone : 0; }

bool wheel_custom_on_wheel()
{
    if (!g_obj || !g_built) return false;
    const uint32_t wheel = rd32(g_obj + O_WHEEL);
    if (wheel == 0 || wheel > 64) return false;
    for (uint32_t i = 0; i < wheel; ++i)
        if ((uintptr_t)rq(g_obj + O_LIST + 8ull * i) == (uintptr_t)g_clone) return true;
    return false;
}

bool wheel_custom_is_current()
{
    return g_obj && g_built && (uintptr_t)rq(g_obj + O_CUR) == (uintptr_t)g_clone;
}

void wheel_select_custom()
{
    if (g_obj && g_built && g_clone) {
        uint64_t val = (uint64_t)g_clone;
        wr(g_obj + O_CUR, &val, 8);
    }
}

bool wheel_inject(LogFn L)
{
    if (!find_object(L)) return false;
    if (wheel_custom_on_wheel()) return true;

    const uint32_t count = rd32(g_obj + O_COUNT), wheel = rd32(g_obj + O_WHEEL);
    L("wheel: obj %llx count %u wheel %u", (unsigned long long)g_obj, count, wheel);
    if (count < 100 || count > 250 || wheel < 10 || wheel > 40) {
        L("wheel: unexpected count/wheel, not touching anything");
        return false;
    }
    uint64_t list[256] = {};
    if (!rd(g_obj + O_LIST, list, 8ull * (count + 1))) { L("wheel: list unreadable"); return false; }

    // Already in the list beyond the wheel (e.g. game rebuilt the wheel)? Then treat as fresh.
    if (!g_built) {
        const uintptr_t cur = (uintptr_t)rq(g_obj + O_CUR);
        uintptr_t tpl = 0;
        for (uint32_t i = 0; i < wheel && !tpl; ++i) { const uintptr_t s = (uintptr_t)list[i]; if (s && s != cur && station_hash(s) == 0xF2082835u && rq(s) == s && rq(s + 0x18) == s + 0x20 && rq(s + 0x190) == s + 0x198 && rq(s + 0x268) == s + 0x270) tpl = s; } for (uint32_t i = 1; i < wheel && !tpl; ++i) {
            const uintptr_t s = (uintptr_t)list[i];
            if (!s || s == cur) continue;
            if (rq(s) == s && rq(s + 0x18) == s + 0x20 && rq(s + 0x190) == s + 0x198 && rq(s + 0x268) == s + 0x270)
                tpl = s;
        }
        if (!tpl) { L("wheel: no idle wheel station matched the template layout"); return false; }
        if (!build_clone(L, tpl)) return false;
    }

    for (uint32_t i = 0; i < count; ++i)
        if ((uintptr_t)list[i] == (uintptr_t)g_clone) {
            L("wheel: Custom is in the station list at %u but off the wheel (%u); not re-adding", i, wheel);
            return false;
        }

    // Insert at list[wheel] and shift the off-wheel stations up by one (their order is kept).
    const uint64_t clone = (uint64_t)(uintptr_t)g_clone;
    const uint32_t c1 = count + 1, w1 = wheel + 1;
    bool ok = wr(g_obj + O_LIST + 8ull * (wheel + 1), &list[wheel], 8ull * (count - wheel));
    ok = ok && wr(g_obj + O_COUNT, &c1, 4);
    ok = ok && wr(g_obj + O_LIST + 8ull * wheel, &clone, 8);
    ok = ok && wr(g_obj + O_WHEEL, &w1, 4);
    const uint8_t one = 1;
    ok = ok && wr(g_obj + O_CHANGE, &one, 1);
    if (!ok) { L("wheel: list write failed"); return false; }
    L("wheel: Custom added to the wheel at slot %u (wheel now %u, total %u)", wheel, w1, c1);
    ui_entry(L, w1);
    return true;
}

} // namespace fm
