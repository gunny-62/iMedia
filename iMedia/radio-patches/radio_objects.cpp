// radio_objects.cpp  --  learn the radio objects the game's script uses (see radio_objects.hpp).
//
// Found in the game binary (1.0.2.1): the handler of AUDIO::_PUSH_ENTITY_RADIO_OVERRIDE
// (0x334FA1E99A0A0520) is at 0x4BF73E0 and starts "push rsi; sub rsp,40h; cmp dword [rcx+10h],0".
// Its first 5 bytes become a jump to a stub near the game image; the stub runs detour(), which reads
// the entity (args 0-1 of the native call context) and then runs the original through a trampoline.

#include "radio_objects.hpp"
#include "game_adapter.hpp"
#include "wheel_probe.hpp"

#include <windows.h>

#include <cstring>
#include <mutex>

namespace fm {
namespace {

constexpr uintptr_t kPushOverrideRva = adapter::rva::radio::kPushEntityRadioOverride;
// push rsi / sub rsp,40h / cmp dword ptr [rcx+10h],0
constexpr uint8_t kPrologue[9] = {0x56, 0x48, 0x83, 0xEC, 0x40, 0x83, 0x79, 0x10, 0x00};
constexpr int kStolen = 5;   // push rsi + sub rsp,40h
constexpr size_t kMaxObjects = 32;

using HandlerFn = void (*)(void* ctx);
HandlerFn g_orig = nullptr;
uint8_t* g_target = nullptr;
uint8_t* g_page = nullptr;
uint8_t g_saved[kStolen] = {};

std::mutex g_mu;
std::vector<RadioObject> g_objects;

bool rd(const void* a, void* out, size_t n)
{
    __try { memcpy(out, a, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void remember(uint64_t lo, uint64_t hi)
{
    if (!lo && !hi) return;
    std::lock_guard<std::mutex> lk(g_mu);
    for (const RadioObject& o : g_objects)
        if (o.lo == lo && o.hi == hi) return;
    if (g_objects.size() >= kMaxObjects) g_objects.erase(g_objects.begin());
    g_objects.push_back({lo, hi});
}

void detour(void* ctx)
{
    // Native call context: [ctx] = argument slots (8 bytes each), [ctx+10h] = argument count.
    uint64_t* args = nullptr;
    int32_t count = 0;
    uint64_t ent[2] = {};
    if (rd(ctx, &args, 8) && rd((uint8_t*)ctx + 0x10, &count, 4) && count >= 2 && args && rd(args, ent, 16))
        remember(ent[0], ent[1]);
    g_orig(ctx);
}

} // namespace

bool radio_objects_install(LogFn L)
{
    if (g_target) return true;
    uint8_t* base = adapter::game_base();
    if (!base) return false;
    uint8_t* target = base + kPushOverrideRva;
    g_page = adapter::hooks::alloc_near_exec_page(base);
    if (!g_page) { L("radios: no memory near the game; radio objects unavailable"); return false; }
    void* orig = nullptr;
    if (!adapter::hooks::install_rel_detour(target, kPrologue, sizeof(kPrologue), kStolen, g_page, 0, &detour, g_saved, &orig)) {
        VirtualFree(g_page, 0, MEM_RELEASE);
        g_page = nullptr;
        L("radios: the entity radio override function is not where expected; radio objects unavailable");
        return false;
    }
    g_orig = reinterpret_cast<HandlerFn>(orig);
    g_target = target;
    L("radios: watching the game's radio objects (hook at game+%X)", (unsigned)kPushOverrideRva);
    return true;
}

void radio_objects_uninstall()
{
    adapter::hooks::restore_detour(g_target, g_saved, kStolen);
}

std::vector<RadioObject> radio_objects_list()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_objects;
}

void radio_objects_forget(const RadioObject& o)
{
    std::lock_guard<std::mutex> lk(g_mu);
    for (size_t i = 0; i < g_objects.size(); ++i)
        if (g_objects[i].lo == o.lo && g_objects[i].hi == o.hi) { g_objects.erase(g_objects.begin() + i); return; }
}

} // namespace fm
