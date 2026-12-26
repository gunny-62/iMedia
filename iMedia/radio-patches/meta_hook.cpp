// meta_hook.cpp  --  let the game find the Custom station by its name hash.
//
// AUDIO::_CHANGE_ENTITY_RADIO_STATION (impl 0x4C0E3F0) and, most likely, save-game restore resolve a
// station hash through the audio metadata store:
//     settings = 0x4E7E0F0(store, hash, 0x36 /* RadioStationSettings */)
// and then find the audRadioStation whose asset is that settings object. Custom's settings object
// is the plugin's own copy (not in the metadata files), so that lookup returned null and the game
// could never tune to Custom by name. This hooks 0x4E7E0F0 and answers ONLY for
// (kCustomHash, type 0x36); every other lookup goes to the game unchanged.

#include "meta_hook.hpp"
#include "game_adapter.hpp"
#include "wheel_inject.hpp"
#include "wheel_probe.hpp"

#include <windows.h>

#include <atomic>
#include <cstring>

namespace fm {
namespace {

constexpr uintptr_t kMetaLookupRva = adapter::rva::radio::kAudioMetaLookup;
// push rsi; push rdi; push rbx; sub rsp,20h; xor r9d,r9d; mov edi,r8d; mov rbx,rcx  (16 bytes, no RIP-relative)
constexpr uint8_t kPrologue[16] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x45,
                                   0x31, 0xC9, 0x44, 0x89, 0xC7, 0x48, 0x89, 0xCB};
constexpr uint32_t kTypeRadioStationSettings = 0x36;

using MetaLookupFn = void*(__fastcall*)(void* store, uint32_t hash, uint32_t type);
MetaLookupFn g_orig = nullptr;
std::atomic<void*> g_custom_settings{nullptr};
bool g_installed = false;

void* __fastcall detour(void* store, uint32_t hash, uint32_t type)
{
    if (hash == kCustomHash && type == kTypeRadioStationSettings) {
        if (void* s = g_custom_settings.load()) return s;
    }
    return g_orig(store, hash, type);
}

bool rd(uintptr_t a, void* out, size_t n)
{
    __try { memcpy(out, reinterpret_cast<const void*>(a), n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

} // namespace

bool meta_hook_install(LogFn L)
{
    if (g_installed) return true;
    uint8_t* base = adapter::game_base();
    if (!base) return false;
    uint8_t* target = base + kMetaLookupRva;
    uint8_t* tramp = adapter::hooks::alloc_exec_page();
    if (!tramp) return false;
    void* orig = nullptr;
    if (!adapter::hooks::install_abs_detour(target, kPrologue, 16, tramp, &detour, nullptr, &orig)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        L("meta: audio metadata lookup not where expected; Custom can't be restored by name");
        return false;
    }
    g_orig = reinterpret_cast<MetaLookupFn>(orig);
    g_installed = true;
    L("meta: hooked audio metadata lookup at game+%X (answers only for Custom)", (unsigned)kMetaLookupRva);
    return true;
}

void meta_hook_set_custom_settings(void* settings) { g_custom_settings = settings; }

} // namespace fm
