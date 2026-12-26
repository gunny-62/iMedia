// text_hook.cpp  --  give the Custom station its own wheel name (no other text is touched).
//
// Found in the game binary (1.0.2.1):
//   0x375D280  GetText(ctx, labelHash, flag)            -> text source, then source->vfunc[1]
//   0x37580D0  FindTextSource(ctx, labelHash, ...)      (locked by 0xAB444B8)
//   0x3758400  walk loaded text dictionaries             -> calls 0x4FFE10 per dictionary
//   0x4FFE10   DictLookup(u32 dictionary, u32 labelHash) -> text object*, or null
//              (swiss table: 16-byte groups, entries {u32 hash, ..., object* at +8}); one caller.
//
// The PS5 mod hooked text lookup for the borrowed label and rewrote the string. Here 0x4FFE10 is
// hooked instead: a NEW label (kCustomLabel) returns a private copy of a real text object whose
// string pointer points at the user's name. Every other label goes straight to the original
// function, so no station's text is modified.

#include "text_hook.hpp"
#include "game_adapter.hpp"
#include "wheel_probe.hpp"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace fm {
size_t custom_logo_wp_count();
bool custom_logo_wp_name_copy(size_t slot, char* out, size_t cap);
void rbf_phone_on_wp_lookup_enter();
bool ihack_is_active();
bool ihack_is_intercepting_waink();
namespace {

constexpr uintptr_t kDictLookupRva = adapter::rva::text::kDictLookup;
constexpr uint8_t kPrologue[14] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x89, 0xC8, 0xF7, 0xD0, 0xA9, 0xFF, 0xFF, 0x3F, 0x00};

using DictLookupFn = void*(__fastcall*)(uint32_t dict, uint32_t hash);
DictLookupFn g_orig = nullptr;
std::atomic<void*> g_template{nullptr};   // a real text object (for the template label)
std::atomic<void*> g_fake{nullptr};       // our object for kCustomLabel
uint32_t g_template_label = 0;
// g_mem layout: +0x000 Custom's name object, +0x020 song title object, +0x030 artist object,
// +0x400 / +0x800 name buffers, +0x1000 trampoline, +0x2000 / +0x2400 title buffers,
// +0x2800 / +0x2C00 artist buffers. Each text object is {vtable, text pointer}; the pointer is
// switched between its two buffers so a reader on another thread never sees half-written text.
uint8_t* g_mem = nullptr;
bool g_installed = false;
int g_kind = 0;                           // 1 = UTF-8, 2 = UTF-16 (as the template uses)
int g_active = 0;                         // which name buffer the fake object points at

constexpr size_t kMemSize = 0x20000;
constexpr size_t kNameBuf[2] = {0x400, 0x800};   // two 0x400-byte buffers (trampoline is at +0x1000)

struct WpTextSlot {
    uint32_t hash;
    size_t wp_idx;
};
constexpr WpTextSlot kWpLabels[] = {
    {0xD4455102u, 0},  // Cyan Circles [00]
    {0x42D2AE1Bu, 1},  // Green Circles
    {0xEA707D58u, 2},  // Teal Circles
    {0x511B4AACu, 3},  // Livid Circles
    {0x8E124499u, 4},  // Orange Circles
    {0xC2352CB6u, 5},  // Rose Circles
    {0xB04708DAu, 6},  // iFruit Glow
    {0xE9F0FC2Du, 7},  // Rainbow Strip
    {0xD59BD383u, 8},  // Rainbow Rings
    {0x3A15B722u, 9},  // Rainbow Spiral
    {0x287313DDu, 10}, // Rose Bokeh
    {0x42C4487Fu, 11}, // Blue Bokeh
    {0x70F3A4DDu, 12}, // Green Bokeh
    {0x5F5D01B0u, 13}, // Orange Bokeh
    {0x9D877E04u, 14}, // Wet Rose Gradient
    {0x8BF9DAE9u, 15}, // Wet Blue Gradient
    {0xBCD03C95u, 16}, // Wet Green Gradient
    {0xAAA19838u, 17}, // Wet Orange Gradient
    {0xDC2D7B4Fu, 18}, // Hilltop
    {0xFF76BE41u, 19}, // Lookout Tower
    {0xD2C9E4E8u, 20}, // Palm Tree Sunrise
    {0xEDE51B1Eu, 21}, // Desert Tree
    {0xB7212D97u, 22}, // Beach Sunset
    {0x34DD5913u, 23}, // Family
    {0x09B8D2C5u, 24}, // Boardwalk
};
constexpr size_t kNumWpLabels = sizeof(kWpLabels) / sizeof(kWpLabels[0]);
std::atomic<bool> g_wp_text_ready{false};
std::atomic<void*> g_wp_objs[kNumWpLabels]{};
std::atomic<int> g_last_wp_idx{-1};
std::atomic<unsigned long long> g_last_wp_lookup_ms{0};
std::atomic<uint32_t> g_wp_distinct_mask{0};
std::atomic<unsigned long long> g_wp_mask_t0{0};
std::atomic<uintptr_t> g_base_cached{0};
std::atomic<unsigned long long> g_wp_diag_until{0};
std::atomic<LogFn> g_wp_diag_log{nullptr};
std::mutex g_wp_build_mu;

// The wheel's song lines: labels joaat("<id>S") / joaat("<id>A") for a made-up text id that changes
// with every song (so the wheel never keeps stale text). 0 = no label.
constexpr uint32_t kSongTextIdBase = 9900000;
struct SongText {
    size_t obj;
    size_t buf[2];
    int active;
    std::atomic<uint32_t> label;
};
SongText g_song[2] = {{0x20, {0x2000, 0x2400}, 0, {0}}, {0x30, {0x2800, 0x2C00}, 0, {0}}};   // title, artist
std::atomic<bool> g_song_ready{false};
uint32_t g_song_n = 0;
std::atomic<bool> g_media_focused{false};
std::atomic<volatile uint32_t*> g_media_ptr{nullptr};
std::atomic<uint32_t> g_settings_hash{0};
std::atomic<void*> g_media_obj{nullptr};
std::atomic<void*> g_ihack_prompt_obj{nullptr};
std::atomic<void*> g_ihack_phone_prompt_obj{nullptr};
std::atomic<void*> g_ihack_overload_prompt_obj{nullptr};
constexpr uint32_t kIHackPhonePromptHash    = 0x49485048u; // "HACK PHONE"
constexpr uint32_t kIHackOverloadPromptHash = 0x49484F56u; // "OVERLOAD"
constexpr uint32_t kWainkItPromptHash = 0xC80338C7u; // "~BLIP_APP_AI_ASSISTANT~ WA~case_lower~i~case_end~NK IT"
constexpr uint32_t kWainkBlipNameHash = 0xF7BD72DCu; // "~BLIP_APP_AI_ASSISTANT~ WAiNK"
std::atomic<uint32_t> g_waink_hashes[8]{};
std::atomic<int> g_ihack_prompt_buf{0};
std::atomic<LogFn> g_text_log{nullptr};

bool has_waink_ci(const char* s)
{
    if (!s) return false;
    for (size_t i = 0; s[i] && i < 120; ++i) {
        auto lc = [](char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; };
        if (lc(s[i]) == 'w' && lc(s[i + 1]) == 'a' && lc(s[i + 2]) == 'i' &&
            lc(s[i + 3]) == 'n' && lc(s[i + 4]) == 'k') {
            return true;
        }
    }
    return false;
}

// Writes text into a 0x400-byte buffer in the template's encoding. Returns false if it can't be encoded.
bool write_text(uint8_t* str, const std::string& text)
{
    memset(str, 0, 0x400);
    if (g_kind == 1) {
        size_t n = text.size() < 0x3FF ? text.size() : 0x3FF;
        while (n > 0 && n < text.size() && ((unsigned char)text[n] & 0xC0) == 0x80) --n;   // whole characters only
        memcpy(str, text.data(), n);
        return true;
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, reinterpret_cast<wchar_t*>(str), 0x1FF);
    if (n <= 0) {
        // Too long for the buffer: take the longest prefix that fits.
        std::wstring w(text.size() + 1, L'\0');
        const int m = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, w.data(), (int)w.size());
        if (m <= 0) return false;
        wchar_t* ws = reinterpret_cast<wchar_t*>(str);
        wcsncpy(ws, w.c_str(), 0x1FE);
        ws[0x1FE] = 0;   // the failed call may have left bytes here
    }
    return true;
}

// "Open": the radio wheel asks for this prompt every frame while it is on screen (song bar signal).
bool rd(uintptr_t a, void* out, size_t n); int text_kind(uintptr_t p, char* preview, size_t pn); constexpr uint32_t kWheelOpenLabel = 0x6CE078BDu;
std::atomic<unsigned long long> g_open_ms{0};
std::atomic<unsigned long long> g_custom_label_ms{0};

void* __fastcall detour(uint32_t dict, uint32_t hash)
{
    if (hash == kWheelOpenLabel) g_open_ms.store(GetTickCount64(), std::memory_order_relaxed);
    if (hash == kCustomLabel) {
        g_custom_label_ms.store(GetTickCount64(), std::memory_order_relaxed);
        if (void* f = g_fake.load(std::memory_order_acquire)) return f;
    }
    if (hash == kIHackPhonePromptHash) {
        if (void* p = g_ihack_phone_prompt_obj.load(std::memory_order_acquire)) return p;
    }
    if (hash == kIHackOverloadPromptHash) {
        if (void* o = g_ihack_overload_prompt_obj.load(std::memory_order_acquire)) return o;
    }
    if (hash && ihack_is_intercepting_waink()) {
        if (hash == kWainkItPromptHash || hash == kWainkBlipNameHash) {
            if (void* ih = g_ihack_prompt_obj.load(std::memory_order_acquire)) return ih;
        }
        for (const auto& wh : g_waink_hashes) {
            const uint32_t h = wh.load(std::memory_order_relaxed);
            if (h == 0) break;
            if (h == hash) {
                if (void* ih = g_ihack_prompt_obj.load(std::memory_order_acquire)) return ih;
                break;
            }
        }
    }
    if (g_song_ready.load(std::memory_order_acquire)) {
        for (const SongText& s : g_song) {
            if (hash && hash == s.label.load(std::memory_order_acquire)) return g_mem + s.obj;
        }
    }
    if (hash && g_wp_text_ready.load(std::memory_order_acquire)) {
        for (size_t i = 0; i < kNumWpLabels; ++i) {
            if (hash == kWpLabels[i].hash) {
                const unsigned long long now_ms = GetTickCount64();
                const size_t widx = kWpLabels[i].wp_idx;
                g_last_wp_idx.store(static_cast<int>(widx), std::memory_order_relaxed);
                g_last_wp_lookup_ms.store(now_ms, std::memory_order_relaxed);
                const unsigned long long prev_t0 = g_wp_mask_t0.load(std::memory_order_relaxed);
                if (prev_t0 == 0 || (now_ms - prev_t0) > 600ULL) {
                    g_wp_mask_t0.store(now_ms, std::memory_order_relaxed);
                    g_wp_distinct_mask.store((widx < 32) ? (1u << widx) : 0u, std::memory_order_relaxed);
                } else if (widx < 32) {
                    uint32_t m = g_wp_distinct_mask.fetch_or(1u << widx, std::memory_order_relaxed) | (1u << widx);
                    int bits = 0;
                    for (uint32_t tmp = m; tmp; tmp &= (tmp - 1)) ++bits;
                    if (bits >= 3) {
                        rbf_phone_on_wp_lookup_enter();
                    }
                }
                if (void* wp = g_wp_objs[i].load(std::memory_order_acquire)) return wp;
                break;
            }
        }
    }
    void* r = g_orig(dict, hash);
    // Only scan UI dictionary (0x28003C4) during one-time init or active diagnostic window;
    // skip subtitles / ambient text dicts completely to keep zero overhead on text lookups.
    const bool ih_act = (hash != 0 && dict == 0x28003C4u && ihack_is_intercepting_waink());
    const bool need_init = !g_template.load(std::memory_order_relaxed) || g_settings_hash.load(std::memory_order_relaxed) == 0;
    const bool need_waink_cap = (hash != 0 && dict == 0x28003C4u && g_waink_hashes[1].load(std::memory_order_relaxed) == 0);
    const bool diag = (g_wp_diag_until.load(std::memory_order_relaxed) != 0 &&
                       dict == 0x28003C4u &&
                       GetTickCount64() < g_wp_diag_until.load(std::memory_order_relaxed));
    bool scan_hash = need_init || diag;
    if (!scan_hash && (need_waink_cap || ih_act)) {
        static std::atomic<uint32_t> s_seen_ih[64]{};
        static std::atomic<uint32_t> s_ih_idx{0};
        bool already = false;
        for (const auto& s : s_seen_ih) {
            if (s.load(std::memory_order_relaxed) == hash) { already = true; break; }
        }
        if (!already) {
            const uint32_t slot = s_ih_idx.fetch_add(1, std::memory_order_relaxed) & 63u;
            s_seen_ih[slot].store(hash, std::memory_order_relaxed);
            scan_hash = true;
        }
    }
    if (r && scan_hash) {
        uint64_t vt = 0, ptr = 0;
        const uintptr_t base = g_base_cached.load(std::memory_order_relaxed);
        char prev[64]{};
        if (rd((uintptr_t)r, &vt, 8) && rd((uintptr_t)r + 8, &ptr, 8) && adapter::is_in_game_image(base, vt) && text_kind((uintptr_t)ptr, prev, sizeof(prev)) != 0) {
            if (!g_template.load(std::memory_order_relaxed)) g_template.store(r, std::memory_order_release);
            if (g_settings_hash.load(std::memory_order_relaxed) == 0 && _stricmp(prev, "Settings") == 0) {
                g_settings_hash.store(hash, std::memory_order_relaxed);
            }
            if (has_waink_ci(prev)) {
                for (auto& wh : g_waink_hashes) {
                    uint32_t cur = wh.load(std::memory_order_relaxed);
                    if (cur == hash) break;
                    if (cur == 0 && wh.compare_exchange_strong(cur, hash, std::memory_order_acq_rel)) {
                        if (LogFn L = g_text_log.load(std::memory_order_relaxed)) {
                            L("ihack: captured WAiNK text dict=0x%X hash=0x%08X text=\"%s\"", dict, hash, prev);
                        }
                        break;
                    }
                }
                if (ih_act) {
                    if (void* ih = g_ihack_prompt_obj.load(std::memory_order_acquire)) return ih;
                }
            }
            if (diag) {
                static std::atomic<uint32_t> seen[48]{};
                bool is_new = false;
                for (auto& s : seen) {
                    uint32_t cur = s.load(std::memory_order_relaxed);
                    if (cur == hash) break;
                    if (cur == 0 && s.compare_exchange_strong(cur, hash)) { is_new = true; break; }
                }
                if (is_new) {
                    if (LogFn L = g_wp_diag_log.load(std::memory_order_relaxed)) {
                        L("wp_diag: dict=0x%X hash=0x%08X text=\"%s\"", dict, hash, prev);
                    }
                }
            }
        }
    }
    return r;
}

uint32_t joaat(const char* s)
{
    uint32_t h = 0;
    for (; *s; ++s) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        h += (uint8_t)c;
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

bool rd(uintptr_t a, void* out, size_t n)
{
    if (a < 0x10000) return false;
    __try { memcpy(out, reinterpret_cast<const void*>(a), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// NUL-terminated printable text (UTF-8) or UTF-16 at p? Returns 1 = UTF-8, 2 = UTF-16, 0 = no.
int text_kind(uintptr_t p, char* preview, size_t pn)
{
    uint8_t b[128];
    if (p < 0x10000 || p > 0x7FFFFFFFFFFFull || !rd(p, b, sizeof b)) return 0;
    size_t n = 0;
    while (n < sizeof b && b[n] && (b[n] >= 0x20 || b[n] == '\t')) ++n;
    if (n >= 2 && n < sizeof b && b[n] == 0) {
        snprintf(preview, pn, "%.*s", (int)n, reinterpret_cast<char*>(b));
        return 1;
    }
    size_t w = 0;
    while (w * 2 + 1 < sizeof b && b[w * 2 + 1] == 0 && b[w * 2] >= 0x20) ++w;
    if (w >= 2 && w * 2 + 1 < sizeof b && b[w * 2] == 0 && b[w * 2 + 1] == 0) {
        size_t k = 0;
        for (; k < w && k + 1 < pn; ++k) preview[k] = (char)b[k * 2];
        preview[k] = 0;
        return 2;
    }
    return 0;
}

} // namespace

bool text_hook_install(LogFn L, uint32_t template_label)
{
    if (g_installed) return true;
    uint8_t* base = adapter::game_base();
    if (!base) { L("text: game image not found"); return false; }
    uint8_t* target = base + kDictLookupRva;
    uint8_t cur[14] = {};
    if (!rd((uintptr_t)target, cur, 14) || memcmp(cur, kPrologue, 14) != 0) {
        L("text: dictionary lookup not where expected (different game build?), using fallback name");
        return false;
    }
    g_template_label = template_label;
    g_text_log.store(L, std::memory_order_release);
    g_base_cached.store((uintptr_t)base, std::memory_order_release);
    g_mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMemSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_mem) { L("text: alloc failed"); return false; }

    void* orig = nullptr;
    if (!adapter::hooks::install_abs_detour(target, kPrologue, 14, g_mem + 0x1000, &detour, nullptr, &orig)) {
        L("text: VirtualProtect failed");
        return false;
    }
    g_orig = reinterpret_cast<DictLookupFn>(orig);
    g_installed = true;
    L("text: hooked dictionary lookup at game+%X; Custom label %08X", (unsigned)kDictLookupRva, kCustomLabel);
    return true;
}

bool text_hook_have_template() { return g_template.load() != nullptr; }
bool text_hook_ready() { return g_fake.load() != nullptr; }
void text_hook_disable()
{
    g_song_ready = false;
    g_fake = nullptr;
}

bool text_hook_build(LogFn L, const std::string& name)
{
    if (g_fake.load()) return true;
    const uintptr_t t = (uintptr_t)g_template.load();
    if (!t || name.empty()) return false;
    uint8_t obj[0x100] = {};
    if (!rd(t, obj, sizeof obj)) { L("text: template object unreadable"); return false; }
    for (int off = 0; off < 0x40; off += 16) {
        L("text: template +%02X: %016llx %016llx", off, *reinterpret_cast<unsigned long long*>(obj + off),
          *reinterpret_cast<unsigned long long*>(obj + off + 8));
    }
    // Text objects are { vtable (in the game image), const char* text }: on 1.0.2.1 the text is at +8.
    const uintptr_t base = adapter::game_base_addr();
    const uint64_t vt = *reinterpret_cast<uint64_t*>(obj);
    if (!adapter::is_in_game_image(base, vt)) {
        L("text: template object has no vtable at +0 (%llx); using fallback name", (unsigned long long)vt);
        return false;
    }
    const int field = 8;
    char preview[96] = {};
    const int kind = text_kind((uintptr_t)*reinterpret_cast<uint64_t*>(obj + field), preview, sizeof preview);
    if (!kind) { L("text: template +8 is not text; using fallback name"); return false; }
    L("text: template text at +%02X (%s): \"%s\"", field, kind == 1 ? "UTF-8" : "UTF-16", preview);

    uint8_t* fake = g_mem;
    memset(g_mem, 0, 0x1000);
    memcpy(fake, obj, 0x10);   // vtable + text pointer only
    g_kind = kind;
    g_active = 0;
    if (!write_text(g_mem + kNameBuf[0], name)) return false;
    const uint64_t sp = (uint64_t)(uintptr_t)(g_mem + kNameBuf[0]);
    memcpy(fake + field, &sp, 8);
    // The song title / artist objects: same model, each pointing at its first (empty) buffer.
    for (SongText& s : g_song) {
        memcpy(g_mem + s.obj, obj, 0x10);
        memset(g_mem + s.buf[0], 0, 0x400);
        const uint64_t bp = (uint64_t)(uintptr_t)(g_mem + s.buf[0]);
        memcpy(g_mem + s.obj + field, &bp, 8);
        s.active = 0;
        s.label = 0;
    }
    g_song_ready.store(true, std::memory_order_release);
    if (write_text(g_mem + 0x3000, "iMedia")) {
        memcpy(g_mem + 0x040, obj, 0x10);
        const uint64_t mp = (uint64_t)(uintptr_t)(g_mem + 0x3000);
        memcpy(g_mem + 0x040 + field, &mp, 8);
        g_media_obj.store(g_mem + 0x040, std::memory_order_release);
    }
    if (write_text(g_mem + 0x11400, "HACK IT")) {
        memcpy(g_mem + 0x11000, obj, 0x10);
        const uint64_t ip = (uint64_t)(uintptr_t)(g_mem + 0x11400);
        memcpy(g_mem + 0x11000 + field, &ip, 8);
        g_ihack_prompt_buf.store(0, std::memory_order_relaxed);
        g_ihack_prompt_obj.store(g_mem + 0x11000, std::memory_order_release);
    }
    if (write_text(g_mem + 0x12000, "HACK PHONE")) {
        memcpy(g_mem + 0x11020, obj, 0x10);
        const uint64_t pp = (uint64_t)(uintptr_t)(g_mem + 0x12000);
        memcpy(g_mem + 0x11020 + field, &pp, 8);
        g_ihack_phone_prompt_obj.store(g_mem + 0x11020, std::memory_order_release);
    }
    if (write_text(g_mem + 0x12400, "OVERLOAD")) {
        memcpy(g_mem + 0x11040, obj, 0x10);
        const uint64_t op = (uint64_t)(uintptr_t)(g_mem + 0x12400);
        memcpy(g_mem + 0x11040 + field, &op, 8);
        g_ihack_overload_prompt_obj.store(g_mem + 0x11040, std::memory_order_release);
    }
    g_fake = fake;
    L("text: Custom label %08X now reads \"%s\"", kCustomLabel, name.c_str());
    text_hook_refresh_wallpapers();
    return true;
}

bool text_hook_set(const std::string& text)
{
    if (!g_fake.load() || !g_kind || text.empty()) return false;
    // Fill the buffer the game is NOT reading, then switch the text pointer in one aligned
    // 8-byte store, so a lookup on another thread sees either the old or the new name.
    const int next = g_active ^ 1;
    if (!write_text(g_mem + kNameBuf[next], text)) return false;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(g_mem + 8), (LONG64)(uintptr_t)(g_mem + kNameBuf[next]));
    g_active = next;
    return true;
}

bool text_hook_set_song(const std::string& title, const std::string& artist)
{
    if (!g_fake.load() || !g_kind || !g_song_ready.load()) return false;
    const uint32_t id = kSongTextIdBase + (g_song_n++ % 10000);
    const std::string* text[2] = {&title, &artist};
    for (int i = 0; i < 2; ++i) {
        SongText& s = g_song[i];
        if (text[i]->empty()) { s.label.store(0, std::memory_order_release); continue; }
        // Fill the buffer the game is not reading, switch the pointer, then publish the new label.
        const int next = s.active ^ 1;
        if (!write_text(g_mem + s.buf[next], *text[i])) { s.label.store(0, std::memory_order_release); continue; }
        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(g_mem + s.obj + 8), (LONG64)(uintptr_t)(g_mem + s.buf[next]));
        s.active = next;
        char b[16];
        snprintf(b, sizeof b, "%u%c", id, i == 0 ? 'S' : 'A');
        s.label.store(joaat(b), std::memory_order_release);
    }
    return true;
}

uint32_t text_hook_song_label(bool artist)
{
    if (!g_fake.load(std::memory_order_relaxed)) return 0;
    return g_song[artist ? 1 : 0].label.load(std::memory_order_acquire);
}

unsigned long long text_hook_wheel_open_ms() { return g_open_ms.load(); }
unsigned long long text_hook_custom_label_ms() { return g_custom_label_ms.load(std::memory_order_relaxed); }

void text_hook_set_media_focus(bool focused) { g_media_focused.store(focused, std::memory_order_relaxed); }
void text_hook_set_media_focus_ptr(volatile uint32_t* p) { g_media_ptr.store(p, std::memory_order_relaxed); }

void text_hook_diag_wp_window(LogFn log, unsigned ms)
{
    if (log) g_wp_diag_log.store(log, std::memory_order_relaxed);
    g_wp_diag_until.store(ms ? (GetTickCount64() + ms) : 0ULL, std::memory_order_release);
}

void text_hook_refresh_wallpapers(bool force)
{
    void* tmpl = g_template.load(std::memory_order_acquire);
    if (!tmpl || !g_mem || !g_kind) return;
    if (custom_logo_wp_count() == 0) return;
    std::lock_guard<std::mutex> lk(g_wp_build_mu);
    if (!force && g_wp_text_ready.load(std::memory_order_relaxed)) return;
    uint8_t tpl[0x10]{};
    if (!rd((uintptr_t)tmpl, tpl, sizeof(tpl))) return;
    static int s_wp_alt = 0;
    if (force) s_wp_alt ^= 1;
    const size_t alt_off = s_wp_alt ? 0x400u : 0u;
    for (size_t i = 0; i < kNumWpLabels; ++i) {
        char nm[256]{};
        if (!custom_logo_wp_name_copy(kWpLabels[i].wp_idx, nm, sizeof(nm)) || !nm[0]) {
            g_wp_objs[i].store(nullptr, std::memory_order_release);
            continue;
        }
        const size_t obj_off = 0x4000 + i * 0x20;
        const size_t str_off = 0x4400 + i * 0x800 + alt_off;
        if (obj_off + 0x20 > 0x4400 || str_off + 0x400 > kMemSize) break;
        uint8_t* obj = g_mem + obj_off;
        uint8_t* str = g_mem + str_off;
        if (!g_wp_objs[i].load(std::memory_order_relaxed)) memcpy(obj, tpl, 0x10);
        if (write_text(str, nm)) {
            const uint64_t sp = (uint64_t)(uintptr_t)str;
            InterlockedExchange64(reinterpret_cast<volatile LONG64*>(obj + 8), (LONG64)sp);
            g_wp_objs[i].store(obj, std::memory_order_release);
        }
    }
    g_wp_text_ready.store(true, std::memory_order_release);
}

void text_hook_refresh_wallpapers()
{
    text_hook_refresh_wallpapers(false);
}

int text_hook_last_wp_idx()
{
    return g_last_wp_idx.load(std::memory_order_relaxed);
}

void text_hook_clear_last_wp_idx()
{
    g_last_wp_idx.store(-1, std::memory_order_relaxed);
    g_last_wp_lookup_ms.store(0, std::memory_order_relaxed);
    g_wp_distinct_mask.store(0, std::memory_order_relaxed);
    g_wp_mask_t0.store(0, std::memory_order_relaxed);
}

bool text_hook_wp_lookup_recent(unsigned long long within_ms)
{
    const unsigned long long ts = g_last_wp_lookup_ms.load(std::memory_order_relaxed);
    if (!ts) return false;
    return (GetTickCount64() - ts) <= within_ms;
}

void text_hook_set_ihack_prompt(const char* text)
{
    void* obj = g_ihack_prompt_obj.load(std::memory_order_acquire);
    if (!obj || !g_mem || !g_kind || !text || !text[0]) return;
    const int next = g_ihack_prompt_buf.load(std::memory_order_relaxed) ^ 1;
    const size_t buf_off = next ? 0x11800u : 0x11400u;
    if (!write_text(g_mem + buf_off, text)) return;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(static_cast<uint8_t*>(obj) + 8),
                          static_cast<LONG64>(reinterpret_cast<uintptr_t>(g_mem + buf_off)));
    g_ihack_prompt_buf.store(next, std::memory_order_relaxed);
}

} // namespace fm
