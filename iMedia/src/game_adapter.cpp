#include "game_adapter.hpp"
#include "wheel_probe.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <string>
#include <cstring>
#include <cwchar>
#include <mutex>

namespace fm::adapter {

namespace {
const std::string& diag_text() {
    static std::string s_text;
    static bool s_loaded = false;
    if (!s_loaded) {
        s_loaded = true;
        HMODULE self = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(&diag_text), &self) && self) {
            char path[MAX_PATH] = {};
            const DWORD n = GetModuleFileNameA(self, path, MAX_PATH);
            char* slash = (n > 0 && n < MAX_PATH) ? std::strrchr(path, '\\') : nullptr;
            if (slash) {
                slash[1] = 0;
                std::strncat(path, "imedia_diag.txt", MAX_PATH - std::strlen(path) - 1);
                HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
                if (h != INVALID_HANDLE_VALUE) {
                    char buf[1024] = {};
                    DWORD got = 0;
                    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
                    CloseHandle(h);
                    s_text.assign(buf, got);
                    for (auto& c : s_text) c = static_cast<char>((c >= 'A' && c <= 'Z') ? c + 32 : c);
                }
            }
        }
    }
    return s_text;
}
} // namespace

bool diag_has(const char* token) {
    if (!token || !*token) return false;
    const std::string& t = diag_text();
    const size_t len = std::strlen(token);
    for (size_t p = t.find(token); p != std::string::npos; p = t.find(token, p + 1)) {
        const bool l_ok = (p == 0) || !(std::isalnum(static_cast<unsigned char>(t[p - 1])) || t[p - 1] == '_');
        const bool r_ok = (p + len >= t.size()) ||
                          !(std::isalnum(static_cast<unsigned char>(t[p + len])) || t[p + len] == '_');
        if (l_ok && r_ok) return true;
    }
    return false;
}

void diag_log_active(LogFn log) {
    if (!log) return;
    static const char* kTokens[] = {"no_ihack_hooks", "no_patches", "no_rbf", "no_text", "no_radio_hooks", "no_ihack_tick"};
    char line[256] = {};
    for (const char* tk : kTokens) {
        if (diag_has(tk)) {
            std::strncat(line, " ", sizeof(line) - std::strlen(line) - 1);
            std::strncat(line, tk, sizeof(line) - std::strlen(line) - 1);
        }
    }
    log("diag: imedia_diag.txt active switches:%s", line[0] ? line : " (none)");
}

namespace {

bool verify_bytes_seh(uintptr_t addr, const uint8_t* expected, size_t len) {
    if (addr < 0x10000ull || !expected || len == 0) return false;
    __try {
        return std::memcmp(reinterpret_cast<const void*>(addr), expected, len) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename Fn>
Fn resolve_verified_fn(uintptr_t base, uintptr_t rva, const uint8_t* expected, size_t len) {
    if (!base) return nullptr;
    const uintptr_t addr = base + rva;
    return verify_bytes_seh(addr, expected, len) ? reinterpret_cast<Fn>(addr) : nullptr;
}

template <typename Fn>
Fn resolve_direct_fn(uintptr_t base, uintptr_t rva) {
    return base ? reinterpret_cast<Fn>(base + rva) : nullptr;
}

} // namespace

// ------------------------------------------------------------------------------------------------
// Base Image Discovery & Safe Memory Probing
// ------------------------------------------------------------------------------------------------
uint8_t* game_base() {
    static std::atomic<uint8_t*> s_cached{nullptr};
    if (uint8_t* p = s_cached.load(std::memory_order_acquire)) return p;
    uint8_t* found = fm::find_game_base();
    if (found) s_cached.store(found, std::memory_order_release);
    return found;
}

uintptr_t game_base_addr() {
    return reinterpret_cast<uintptr_t>(game_base());
}

bool readable_mem(uintptr_t addr, size_t len) {
    if (addr < 0x10000ull || len == 0) return false;
    __try {
        volatile uint8_t acc = 0;
        const auto* ptr = reinterpret_cast<const volatile uint8_t*>(addr);
        for (size_t i = 0; i < len; ++i) acc ^= ptr[i];
        (void)acc;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ------------------------------------------------------------------------------------------------
// Unified Hook, Trampoline, IAT-Swap & Memory-Patch Primitives
// ------------------------------------------------------------------------------------------------
namespace hooks {

uint8_t* alloc_exec_page(size_t bytes) {
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
}

uint8_t* alloc_near_exec_page(uint8_t* where, size_t bytes) {
    if (!where) return nullptr;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t step = 1; step < 0x7000; ++step) {
        const uintptr_t at = (reinterpret_cast<uintptr_t>(where) & ~(gran - 1)) - step * gran;
        if (void* p = VirtualAlloc(reinterpret_cast<void*>(at), bytes, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
            return static_cast<uint8_t*>(p);
        }
    }
    return nullptr;
}

void write_abs_jmp14(uint8_t* at, const void* to) {
    at[0] = 0xFF;
    at[1] = 0x25;
    std::memset(at + 2, 0, 4);
    const uint64_t addr = reinterpret_cast<uint64_t>(to);
    std::memcpy(at + 6, &addr, 8);
}

bool write_code_bytes(void* dst, const void* src, size_t len) {
    if (!dst || !src || len == 0) return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &old_prot)) return false;
    std::memcpy(dst, src, len);
    FlushInstructionCache(GetCurrentProcess(), dst, len);
    DWORD ign = 0;
    VirtualProtect(dst, len, old_prot, &ign);
    return true;
}

bool write_code_atomic5(uint8_t* dst, const uint8_t bytes5[5]) {
    if (!dst || !bytes5 || (reinterpret_cast<uintptr_t>(dst) & 7u) != 0) return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(dst, 8, PAGE_EXECUTE_READWRITE, &old_prot)) return false;
    auto* p = reinterpret_cast<volatile LONG64*>(dst);
    LONG64 cur = *p, next = 0;
    do {
        next = cur;
        std::memcpy(&next, bytes5, 5);
    } while (InterlockedCompareExchange64(p, next, cur) != cur && ((cur = *p), true));
    FlushInstructionCache(GetCurrentProcess(), dst, 8);
    DWORD ign = 0;
    VirtualProtect(dst, 8, old_prot, &ign);
    return true;
}

bool swap_iat_ptr(void** slot, void* replacement, void** orig_out) {
    if (!slot || !readable_mem(reinterpret_cast<uintptr_t>(slot), sizeof(void*))) return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot)) return false;
    void* prev = InterlockedExchangePointer(slot, replacement);
    if (orig_out) *orig_out = prev;
    DWORD ign = 0;
    VirtualProtect(slot, sizeof(void*), old_prot, &ign);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    return true;
}

bool install_abs_detour(uint8_t* target, const uint8_t* expected, size_t stolen_len,
                        uint8_t* tramp_slot, const void* detour,
                        uint8_t* saved_out, void** orig_out, uint8_t pad_byte) {
    if (!target || !tramp_slot || !detour || stolen_len < 14 || stolen_len > 32) return false;
    if (!readable_mem(reinterpret_cast<uintptr_t>(target), stolen_len)) return false;
    if (expected && std::memcmp(target, expected, stolen_len) != 0) return false;

    uint8_t orig[32]{};
    std::memcpy(orig, target, stolen_len);
    if (saved_out) std::memcpy(saved_out, orig, stolen_len);

    std::memcpy(tramp_slot, orig, stolen_len);
    write_abs_jmp14(tramp_slot + stolen_len, target + stolen_len);

    uint8_t patch[32]{};
    write_abs_jmp14(patch, detour);
    if (stolen_len > 14) std::memset(patch + 14, pad_byte, stolen_len - 14);

    if (!write_code_bytes(target, patch, stolen_len)) return false;
    if (orig_out) *orig_out = tramp_slot;
    return true;
}

bool install_rel_detour(uint8_t* target, const uint8_t* expected, size_t verify_len, size_t stolen_len,
                        uint8_t* near_page, size_t off, const void* detour,
                        uint8_t* saved_out, void** orig_out, bool atomic5) {
    if (!target || !near_page || !detour || stolen_len < 5 || stolen_len > 16) return false;
    const size_t check_n = (std::max)(verify_len, stolen_len);
    if (!readable_mem(reinterpret_cast<uintptr_t>(target), check_n)) return false;
    if (expected && verify_len > 0 && std::memcmp(target, expected, verify_len) != 0) return false;

    uint8_t orig[16]{};
    std::memcpy(orig, target, stolen_len);
    if (saved_out) std::memcpy(saved_out, orig, stolen_len);

    uint8_t* tramp = near_page + off;
    std::memcpy(tramp, orig, stolen_len);
    write_abs_jmp14(tramp + stolen_len, target + stolen_len);

    uint8_t* stub = tramp + 32;
    write_abs_jmp14(stub, detour);

    const int64_t rel = static_cast<int64_t>(stub - (target + 5));
    if (rel > INT32_MAX || rel < INT32_MIN) return false;

    uint8_t patch[16]{};
    patch[0] = 0xE9;
    const int32_t r32 = static_cast<int32_t>(rel);
    std::memcpy(patch + 1, &r32, 4);
    if (stolen_len > 5) std::memset(patch + 5, 0x90, stolen_len - 5);

    const bool ok = (atomic5 && stolen_len == 5)
        ? write_code_atomic5(target, patch)
        : write_code_bytes(target, patch, stolen_len);
    if (!ok) return false;
    if (orig_out) *orig_out = tramp;
    return true;
}

void restore_detour(uint8_t*& target, const uint8_t* saved, size_t len, bool atomic5) {
    if (!target || !saved || len == 0) return;
    if (atomic5 && len == 5) {
        write_code_atomic5(target, saved);
    } else {
        write_code_bytes(target, saved, len);
    }
    target = nullptr;
}

} // namespace hooks

// ------------------------------------------------------------------------------------------------
// Lock-Free Once-Initialized Engine API Table
// ------------------------------------------------------------------------------------------------
const Api& api() {
    static Api s_api{};
    static std::atomic<bool> s_ready{false};
    static std::mutex s_init_mu;

    if (s_ready.load(std::memory_order_acquire)) return s_api;

    const uintptr_t base = game_base_addr();
    if (!base) return s_api;

    std::lock_guard<std::mutex> lk(s_init_mu);
    if (s_ready.load(std::memory_order_relaxed)) return s_api;

    s_api.base = base;

    // Radio / Audio
    static constexpr uint8_t kStationOfProl[8] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x58, 0x48, 0x89};
    s_api.station_of       = resolve_verified_fn<Api::StationOfFn>(base, rva::radio::kGetEntityRadioStation, kStationOfProl, 8);
    if (!s_api.station_of) {
        s_api.station_of   = resolve_direct_fn<Api::StationOfFn>(base, rva::radio::kGetEntityRadioStation);
    }
    s_api.change_ent_radio = resolve_direct_fn<Api::ChangeEntRadioFn>(base, rva::radio::kChangeEntityRadioStation);
    s_api.get_veh_audio    = resolve_direct_fn<Api::GetVehAudioFn>(base, rva::radio::kGetVehicleAudioEntity);
    static constexpr uint8_t kGetRadioROProl[8] = {0x0F, 0xB6, 0x41, 0x30, 0x49, 0x89, 0xC8, 0x83};
    s_api.get_radio_ro     = resolve_verified_fn<Api::GetVehAudioFn>(base, rva::radio::kGetRadioEntityRO, kGetRadioROProl, 8);
    if (!s_api.get_radio_ro) {
        s_api.get_radio_ro = resolve_direct_fn<Api::GetVehAudioFn>(base, rva::radio::kGetRadioEntityRO);
    }
    s_api.tune_veh_audio   = resolve_direct_fn<Api::TuneVehAudioFn>(base, rva::radio::kTuneVehicleAudio);
    s_api.get_emitter_ref  = resolve_direct_fn<Api::GetEmitterRefFn>(base, rva::radio::kGetEmitterRef);
    s_api.get_emitter_st   = resolve_direct_fn<Api::GetEmitterStFn>(base, rva::radio::kGetEmitterStation);
    s_api.tune_emitter     = resolve_direct_fn<Api::TuneEmitterFn>(base, rva::radio::kTuneStaticEmitter);
    s_api.p_aud_paused     = reinterpret_cast<const uint8_t*>(base + rva::radio::kAudioEnginePausedByte);
    s_api.p_ccontrol       = reinterpret_cast<uint8_t*>(base + rva::prompts_input::kCControlSingleton);
    s_api.p_vib_strength   = reinterpret_cast<const float*>(base + rva::prompts_input::kVibrationStrengthFloat);
    static constexpr uint8_t kShakePadAudioProl[8] = {0x48, 0x83, 0xEC, 0x38, 0xC5, 0xF2, 0x59, 0x05};
    s_api.shake_pad_from_audio = resolve_verified_fn<Api::ShakePadAudioFn>(
        base, rva::prompts_input::kShakePadFromAudio, kShakePadAudioProl, 8);
    s_api.is_valid_io_dev  = resolve_direct_fn<Api::IsValidIoDevFn>(base, rva::prompts_input::kIsValidIoDeviceIdx);
    s_api.get_io_dev_by_idx= resolve_direct_fn<Api::GetIoDevByIdxFn>(base, rva::prompts_input::kGetIoDeviceByIdx);
    s_api.dyn_cast_iopad   = resolve_direct_fn<Api::DynCastIoPadFn>(base, rva::prompts_input::kDynamicCastIoPad);
    s_api.get_sys_time_ms  = resolve_direct_fn<Api::GetSysTimeMsFn>(base, rva::prompts_input::kGetSystemTimeMs);

    // UI / WAiNK / Input
    static constexpr uint8_t kWaink3pProl[6] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28};
    s_api.p_ui_sys_mgr      = reinterpret_cast<void* const*>(base + rva::ui_waink::kUiSysMgrPtr);
    s_api.p_task_ctrl       = reinterpret_cast<void* const*>(base + rva::ui_waink::kPlayerTaskControllerPtr);
    s_api.find_active_comp  = resolve_direct_fn<Api::FindActiveCompFn>(base, rva::ui_waink::kFindActiveOpenComp);
    s_api.get_ui_comp       = resolve_direct_fn<Api::GetUiCompFn>(base, rva::ui_waink::kGetUiComp);
    s_api.is_ui_comp_open   = resolve_direct_fn<Api::IsUiCompOpenFn>(base, rva::ui_waink::kIsUiCompOpen);
    static constexpr uint8_t kUiScreenActiveProl[10] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCF};
    s_api.is_ui_screen_active = resolve_verified_fn<Api::IsUiScreenActiveFn>(
        base, rva::ui_waink::kIsUiScreenActiveOnStack, kUiScreenActiveProl, 10);
    static constexpr uint8_t kPhoneTaskProl[5] = {0x48, 0x83, 0xEC, 0x28, 0xE8};
    static constexpr uint8_t kExpandedRadarProl[8] = {0x53, 0x48, 0x83, 0xEC, 0x20, 0x89, 0xCB, 0xE8};
    s_api.is_any_waink_open = resolve_direct_fn<Api::IsAnyWainkOpenFn>(base, rva::ui_waink::kIsAnyWainkOrCamOpen);
    s_api.is_expanded_radar_open = resolve_verified_fn<Api::IsExpandedRadarOpenFn>(
        base, rva::ui_waink::kIsExpandedRadarOrMarkersOpen, kExpandedRadarProl, 8);
    s_api.get_mobile_phone_task = resolve_verified_fn<Api::GetMobilePhoneTaskFn>(base, rva::ui_waink::kGetMobilePhoneTask, kPhoneTaskProl, 5);
    s_api.start_waink_3p    = resolve_verified_fn<Api::StartWaink3pFn>(base, rva::ui_waink::kStartPlayer3rdPersonWaink, kWaink3pProl, 6);
    s_api.enable_ctrl       = resolve_direct_fn<Api::EnableCtrlFn>(base, rva::prompts_input::kEnableControlAction);
    static constexpr uint8_t kResolvePromptProl[5] = {0x56, 0x48, 0x83, 0xEC, 0x20};
    static constexpr uint8_t kPromptRawFlagProl[8] = {0x8A, 0x81, 0x7D, 0x0C, 0x00, 0x00, 0xA8, 0x08};
    static constexpr uint8_t kPromptSetRawProl[8]  = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE};
    s_api.resolve_prompt    = resolve_verified_fn<Api::ResolvePromptFn>(base, rva::prompts_input::kResolvePromptById, kResolvePromptProl, 5);
    s_api.prompt_enable_raw = resolve_verified_fn<Api::PromptEnableRawFn>(base, rva::prompts_input::kPromptEnableRawText, kPromptRawFlagProl, 8);
    s_api.prompt_set_raw_str= resolve_verified_fn<Api::PromptSetRawStrFn>(base, rva::prompts_input::kPromptSetRawString, kPromptSetRawProl, 8);
    s_api.ui_prompt_mutex   = reinterpret_cast<void*>(base + rva::phone_ui::kBindMutex);
    s_api.ui_prompt_lock    = resolve_direct_fn<Api::UiMutexFn>(base, rva::phone_ui::kBindLockFn);
    s_api.ui_prompt_unlock  = resolve_direct_fn<Api::UiMutexFn>(base, rva::phone_ui::kBindUnlockFn);

    // Core ECS / World / Physics / Scenarios
    static constexpr uint8_t kCreateCompProl[8] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};
    static constexpr uint8_t kDoorProl[5]       = {0x89, 0xC8, 0x25, 0x00, 0x00};
    static constexpr uint8_t kPhMatXref[7]      = {0x48, 0x8B, 0x05, 0xCB, 0x01, 0x53, 0x06};
    static constexpr uint8_t kPhysInstProl[6]   = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x0F};
    static constexpr uint8_t kObjPhysProl[7]    = {0x48, 0x8D, 0x81, 0xA0, 0x04, 0x00, 0x00};
    static constexpr uint8_t kAudColProl[10]    = {0x41, 0x89, 0xD0, 0x48, 0x89, 0xCA, 0x48, 0x8B, 0x49, 0x20};
    static constexpr uint8_t kFindScenProl[7]   = {0x48, 0x81, 0xEC, 0xD8, 0x00, 0x00, 0x00};
    static constexpr uint8_t kScenEntProl[7]    = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20};
    static constexpr uint8_t kScenHashProl[7]   = {0x48, 0x83, 0xEC, 0x28, 0x8B, 0x41, 0x0C};

    s_api.p_local_ped       = reinterpret_cast<uint8_t* const*>(base + rva::ecs_world::kLocalPlayerPedPtr);
    s_api.p_ped_pool        = reinterpret_cast<const uint8_t* const*>(base + rva::ecs_world::kPedPoolPtr);
    s_api.p_obj_pool        = reinterpret_cast<const uint8_t* const*>(base + rva::ecs_world::kObjectPoolPtr);
    s_api.p_dummy_obj_pool  = reinterpret_cast<const uint8_t* const*>(base + rva::ecs_world::kDummyObjectPoolPtr);
    s_api.p_building_pool   = reinterpret_cast<const uint8_t* const*>(base + rva::ecs_world::kBuildingPoolPtr);
    s_api.world_rep_root    = reinterpret_cast<void*>(base + rva::ecs_world::kWorldRepRoot);
    s_api.p_comp_mgr        = reinterpret_cast<void* const*>(base + rva::ecs_world::kComponentMgrPtr);
    if (verify_bytes_seh(base + rva::ecs_world::kPhMaterialMgrXref, kPhMatXref, 7)) {
        s_api.p_ph_mat_mgr  = reinterpret_cast<const uint8_t* const*>(base + rva::ecs_world::kPhMaterialMgrPtr);
    }
    s_api.has_obj_inline_ph = verify_bytes_seh(base + rva::ecs_world::kGetObjInlinePhys, kObjPhysProl, 7);
    s_api.p_scen_mgr        = reinterpret_cast<void* const*>(base + rva::ecs_world::kScenarioMgrPtr);
    s_api.p_scen_info_mgr   = reinterpret_cast<void* const*>(base + rva::ecs_world::kScenarioInfoMgrPtr);
    s_api.phys_arch_store1  = reinterpret_cast<void*>(base + rva::ecs_world::kPhysArchStore1);
    s_api.phys_arch_store2  = reinterpret_cast<void*>(base + rva::ecs_world::kPhysArchStore2);
    s_api.phys_arch_store3  = reinterpret_cast<void*>(base + rva::ecs_world::kPhysArchStore3);

    s_api.resolve_entity    = resolve_direct_fn<Api::ResolveEntityFn>(base, rva::ecs_world::kResolveEntity);
    s_api.create_comp       = resolve_verified_fn<Api::CreateCompFn>(base, rva::ecs_world::kCreateComponent, kCreateCompProl, 8);
    s_api.sector_to_world   = resolve_direct_fn<Api::SectorToWorldFn>(base, rva::ecs_world::kSectorToWorld);
    s_api.queue_ent_delete  = resolve_direct_fn<Api::QueueEntDeleteFn>(base, rva::ecs_world::kQueueEntityDelete);
    s_api.bone_idx_by_id    = resolve_direct_fn<Api::BoneIdxByIdFn>(base, rva::ecs_world::kBoneIdxById);
    s_api.is_door_comp      = resolve_verified_fn<Api::IsDoorCompFn>(base, rva::ecs_world::kIsDoorComp, kDoorProl, 5);
    s_api.get_obj_ext       = resolve_direct_fn<Api::GetObjExtFn>(base, rva::ecs_world::kGetObjExtComp);
    s_api.find_tag_ext      = resolve_direct_fn<Api::FindTagExtFn>(base, rva::ecs_world::kFindTagInExtList);
    s_api.get_phys_inst     = resolve_verified_fn<Api::GetPhysInstFn>(base, rva::ecs_world::kGetEntityPhysInst, kPhysInstProl, 6);
    s_api.get_aud_col       = resolve_verified_fn<Api::GetAudColFn>(base, rva::ecs_world::kGetModelAudioCollision, kAudColProl, 10);
    s_api.find_scenarios    = resolve_verified_fn<Api::FindScenariosFn>(base, rva::ecs_world::kFindScenarioPointsInArea, kFindScenProl, 7);
    s_api.get_scen_ent      = resolve_verified_fn<Api::GetScenEntFn>(base, rva::ecs_world::kGetScenarioAttachedEntity, kScenEntProl, 7);
    s_api.get_scen_hash     = resolve_verified_fn<Api::GetScenHashFn>(base, rva::ecs_world::kGetScenarioTypeHash, kScenHashProl, 7);
    static constexpr uint8_t kWorldRepProl[5]     = {0xE9, 0x0B, 0x00, 0x00, 0x00};
    static constexpr uint8_t kModelPhArchProl[8]  = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x0F, 0xB6, 0x81};
    static constexpr uint8_t kEntPhBoundProl[9]   = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xCE};
    static constexpr uint8_t kFwStoreSlotProl[8]  = {0x81, 0xE2, 0xFF, 0xFF, 0x3F, 0x00, 0x41, 0xB8};
    static constexpr uint8_t kHashDomainProl[8]   = {0x89, 0xC8, 0x48, 0x8B, 0x0D, 0x8F, 0xCB, 0xA3};
    static constexpr uint8_t kEntHasTagProl[8]    = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};
    static constexpr uint8_t kPromoteEntProl[8]   = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53};
    static constexpr uint8_t kEntToGuidProl[8]    = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC};
    static constexpr uint8_t kLookupMKeyProl[8]   = {0x81, 0xE1, 0xFF, 0xFF, 0x3F, 0x00, 0x81, 0xF9};
    s_api.for_all_world_ent = resolve_verified_fn<Api::ForAllWorldEntFn>(base, rva::ecs_world::kForAllWorldEntities, kWorldRepProl, 5);
    s_api.get_model_ph_arch   = resolve_verified_fn<Api::GetModelPhArchFn>(base, rva::ecs_world::kGetModelPhysArchetype, kModelPhArchProl, 8);
    s_api.get_entity_ph_bound = resolve_verified_fn<Api::GetEntityPhBoundFn>(base, rva::ecs_world::kGetEntityPhBound, kEntPhBoundProl, 9);
    s_api.get_fw_store_slot = resolve_verified_fn<Api::GetFwStoreSlotFn>(base, rva::ecs_world::kGetFwStoreSlot, kFwStoreSlotProl, 8);
    s_api.hash_str_domain   = resolve_verified_fn<Api::HashStrDomainFn>(base, rva::ecs_world::kHashStringByDomain, kHashDomainProl, 8);
    s_api.entity_has_tag    = resolve_verified_fn<Api::EntityHasTagFn>(base, rva::ecs_world::kEntityHasTag, kEntHasTagProl, 8);
    s_api.promote_entity    = resolve_verified_fn<Api::PromoteEntityFn>(base, rva::ecs_world::kPromoteEntityToObject, kPromoteEntProl, 8);
    s_api.entity_to_guid    = resolve_verified_fn<Api::EntityToGuidFn>(base, rva::ecs_world::kEntityToScriptGuid, kEntToGuidProl, 8);
    s_api.lookup_model_key  = resolve_verified_fn<Api::LookupModelKeyFn>(base, rva::ecs_world::kLookupModelKey, kLookupMKeyProl, 8);

    // SafeZone / Combat / Story-Character Components
    static constexpr uint8_t kComp15Prol[5]       = {0xB8, 0x11, 0x05, 0x00, 0x00};
    static constexpr uint8_t kUnlockHealthProl[5] = {0x56, 0x57, 0x53, 0x48, 0x83};

    s_api.p_weap_restrict_mgr   = reinterpret_cast<uint8_t* const*>(base + rva::combat_story::kWeaponRestrictionMgrPtr);
    s_api.get_entity_rec        = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetEntityRecord);
    s_api.get_weap_flags        = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetWeaponFlagsComp);
    s_api.get_dmg_flags         = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetDamageFlagsComp);
    s_api.get_reset_flags       = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetResetFlagsComp);
    s_api.get_comp_4a           = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetComp4A);
    s_api.get_comp_2a           = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetComp2A);
    s_api.get_comp_4b           = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetComp4B);
    s_api.enable_ped_weaps      = resolve_direct_fn<Api::EnablePedWeapsFn>(base, rva::combat_story::kEnablePedWeapons);
    s_api.get_task_cfg          = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetTaskConfigComp);
    s_api.get_pers_comp         = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetPersCharComp);
    s_api.get_ped_dmg_proof     = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetPedDamageProofComp);
    s_api.get_ent_proof         = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetEntityProofComp);
    s_api.is_ped_incap_state    = resolve_direct_fn<Api::IsEcsBoolFn>(base, rva::combat_story::kIsPedIncapState);
    s_api.is_ped_dead_state     = resolve_direct_fn<Api::IsEcsBoolFn>(base, rva::combat_story::kIsPedDeadState);
    s_api.get_ped_health_state  = resolve_direct_fn<Api::IsEcsBoolFn>(base, rva::combat_story::kGetPedHealthState);
    s_api.get_invinc_comp17     = resolve_direct_fn<Api::GetEcsU64Fn>(base, rva::combat_story::kGetInvincibilityComp17);
    s_api.get_gore_comp15       = resolve_direct_fn<Api::GetEcsPtrFn>(base, rva::combat_story::kGetHealthAndGoreComp15);
    s_api.get_gore_comp15_verif = resolve_verified_fn<Api::GetEcsPtrFn>(base, rva::combat_story::kGetHealthAndGoreComp15, kComp15Prol, 5);
    s_api.unlock_health_ceiling = resolve_verified_fn<Api::UnlockHealthDataFn>(base, rva::combat_story::kUnlockHealthDataCeiling, kUnlockHealthProl, 5);
    s_api.get_health_comp_alt   = resolve_direct_fn<Api::GetEcsPtrFn>(base, rva::combat_story::kGetHealthCompAlt);
    s_api.is_ped_alive          = resolve_direct_fn<Api::IsPedAliveFn>(base, rva::combat_story::kIsPedAlive);
    s_api.get_pers_ext          = resolve_direct_fn<Api::GetEcsPtrFn>(base, rva::combat_story::kGetPersExt);
    s_api.get_pers_comp_2b      = resolve_direct_fn<Api::GetEcsPtrFn>(base, rva::combat_story::kGetPersComp2B);
    s_api.get_script_ext        = resolve_direct_fn<Api::GetEcsPtrFn>(base, rva::combat_story::kGetScriptExt);
    s_api.get_pers_rec          = resolve_direct_fn<Api::GetPersRecordFn>(base, rva::combat_story::kGetPersRecord);
    static constexpr uint8_t kFindPlantedTaskProl[7] = {0x48, 0x83, 0xEC, 0x28, 0x80, 0xF9, 0x03};
    s_api.find_planted_sticky_task = resolve_verified_fn<Api::FindPlantedStickyTaskFn>(
        base, rva::combat_story::kFindPedPlantedStickyTask, kFindPlantedTaskProl, 7);
    static constexpr uint8_t kStickySlotPtrProl[7] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x31, 0xD2};
    s_api.get_planted_sticky_slot_ptr = resolve_verified_fn<Api::GetPlantedStickySlotPtrFn>(
        base, rva::combat_story::kGetPlantedStickySlotPtr, kStickySlotPtrProl, 7);
    static constexpr uint8_t kStickySlotIdxProl[8] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};
    s_api.get_planted_sticky_slot_idx = resolve_verified_fn<Api::GetPlantedStickySlotIdxFn>(
        base, rva::combat_story::kGetPlantedStickySlotIdx, kStickySlotIdxProl, 8);
    static constexpr uint8_t kBlockingDmgTaskProl[5] = {0x53, 0x48, 0x83, 0xEC, 0x20};
    s_api.has_blocking_dmg_task = resolve_verified_fn<Api::HasBlockingDmgTaskFn>(
        base, rva::combat_story::kHasPedBlockingDmgTask, kBlockingDmgTaskProl, 5);
    static constexpr uint8_t kWeapMgrComp43Prol[7] = {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00};
    s_api.get_weap_mgr_comp43 = resolve_verified_fn<Api::GetEcsPtrFn>(
        base, rva::combat_story::kGetPedWeaponMgrComp43, kWeapMgrComp43Prol, 7);

    // Gore & Ragdoll
    static constexpr uint8_t kSetRagProl[5]    = {0x56, 0x48, 0x83, 0xEC, 0x20};
    static constexpr uint8_t kGoreCtorProl[5]  = {0x56, 0x48, 0x83, 0xEC, 0x20};
    static constexpr uint8_t kGoreBitProl[5]   = {0xB8, 0x01, 0x00, 0x00, 0x00};
    static constexpr uint8_t kGoreApplyProl[8] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};

    s_api.p_gore_mgr        = reinterpret_cast<void* const*>(base + rva::gore::kGoreMgrPtr);
    s_api.get_ragdoll_comp  = resolve_direct_fn<Api::GetEcsPtrFn>(base, rva::gore::kGetRagdollComp);
    s_api.set_ragdoll_state = resolve_verified_fn<Api::SetRagdollStateFn>(base, rva::gore::kSetRagdollState, kSetRagProl, 5);
    s_api.gore_req_ctor     = resolve_verified_fn<Api::GoreReqCtorFn>(base, rva::gore::kGoreReqCtor, kGoreCtorProl, 5);
    s_api.gore_req_set_bit  = resolve_verified_fn<Api::GoreReqSetBitFn>(base, rva::gore::kGoreReqSetBit, kGoreBitProl, 5);
    s_api.apply_gore_req    = resolve_verified_fn<Api::ApplyGoreReqFn>(base, rva::gore::kApplyGoreReq, kGoreApplyProl, 8);

    // Ped Mobile Phone Inventory & CTaskMobilePhone
    static constexpr uint8_t kEcsProl[7]       = {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00};
    static constexpr uint8_t kSlotProl[4]      = {0x48, 0x83, 0xEC, 0x28};
    static constexpr uint8_t kCntProl[3]       = {0x56, 0x57, 0x53};
    static constexpr uint8_t kAtProl[6]        = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28};
    static constexpr uint8_t kGetTaskProl[6]   = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28};
    static constexpr uint8_t kUseNativeProl[4] = {0x48, 0x83, 0xEC, 0x68};
    static constexpr uint8_t kGiveTaskProl[7]  = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30};
    static constexpr uint8_t kInitReqProl[7]   = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20};
    static constexpr uint8_t kInitSubProl[6]   = {0x0F, 0xB6, 0xC2, 0xC1, 0xE0, 0x09};
    static constexpr uint8_t kSpawnProl[8]     = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57};
    static constexpr uint8_t kCondProl[3]      = {0x31, 0xD2, 0xE9};

    s_api.p_phone_item_cnt      = reinterpret_cast<const uint16_t*>(base + rva::ped_phone::kPhoneItemTableCount);
    s_api.p_phone_item_tab      = reinterpret_cast<const uintptr_t*>(base + rva::ped_phone::kPhoneItemTablePtr);
    s_api.get_ped_inv           = resolve_verified_fn<Api::GetEcsPtrFn>(base, rva::ped_phone::kGetPedInventory, kEcsProl, 7);
    s_api.get_inv_slot          = resolve_verified_fn<Api::GetInvSlotFn>(base, rva::ped_phone::kGetInventorySlot, kSlotProl, 4);
    s_api.get_slot_obj_cnt      = resolve_verified_fn<Api::GetSlotObjCntFn>(base, rva::ped_phone::kGetSlotObjectCount, kCntProl, 3);
    static constexpr uint8_t kPropObjProl[12] = {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00, 0x3D, 0x00, 0x00, 0x08, 0x00};
    s_api.get_slot_obj_at       = resolve_verified_fn<Api::GetSlotObjAtFn>(base, rva::ped_phone::kGetSlotObjectAt, kAtProl, 6);
    s_api.get_phone_obj_comp    = resolve_verified_fn<Api::GetEcsPtrFn>(base, rva::ped_phone::kGetPhoneObjectComp, kEcsProl, 7);
    s_api.get_prop_obj_comp     = resolve_verified_fn<Api::GetEcsPtrFn>(base, rva::ped_phone::kGetPropObjectComp, kPropObjProl, 12);
    s_api.get_active_phone_task = resolve_verified_fn<Api::GetActivePhoneTaskFn>(base, rva::ped_phone::kGetActivePhoneTask, kGetTaskProl, 6);
    s_api.task_use_phone        = resolve_verified_fn<Api::TaskUsePhoneFn>(base, rva::ped_phone::kTaskUseMobilePhoneImpl, kUseNativeProl, 4);
    s_api.give_phone_task       = resolve_verified_fn<Api::GivePhoneTaskFn>(base, rva::ped_phone::kGiveMobilePhoneTask, kGiveTaskProl, 7);
    s_api.init_phone_req        = resolve_verified_fn<Api::InitPhoneReqFn>(base, rva::ped_phone::kInitPhoneTaskReq, kInitReqProl, 7);
    s_api.init_phone_sub        = resolve_verified_fn<Api::InitPhoneSubFn>(base, rva::ped_phone::kInitPhoneTaskSub, kInitSubProl, 6);
    s_api.is_mobile_cond        = resolve_verified_fn<Api::IsMobileCondFn>(base, rva::ped_phone::kIsMobilePhoneCondition, kCondProl, 3);
    s_api.spawn_phone_task      = resolve_verified_fn<Api::SpawnPhoneTaskFn>(base, rva::ped_phone::kSpawnMobilePhoneTask, kSpawnProl, 8);
    static constexpr uint8_t kPedScenTaskProl[8] = {0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28};
    static constexpr uint8_t kSeatScenProl[8]    = {0x56, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x85};
    static constexpr uint8_t kPresetTagProl[9]   = {0x56, 0x57, 0x0F, 0xB7, 0x05, 0x2F, 0x58, 0x15, 0x08};
    static constexpr uint8_t kScorePresetProl[9] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55};
    static constexpr uint8_t kGiveSecTaskProl[12] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};
    s_api.get_ped_scen_task     = resolve_verified_fn<Api::GetPedScenTaskFn>(base, rva::ped_phone::kGetPedScenarioTask, kPedScenTaskProl, 8);
    s_api.is_seated_scen_task   = resolve_verified_fn<Api::IsSeatedScenTaskFn>(base, rva::ped_phone::kIsSeatedScenarioTask, kSeatScenProl, 8);
    s_api.has_phone_preset_tag  = resolve_verified_fn<Api::HasPhonePresetTagFn>(base, rva::ped_phone::kHasPhonePresetTag, kPresetTagProl, 9);
    s_api.score_phone_preset    = resolve_verified_fn<Api::ScorePhonePresetFn>(base, rva::ped_phone::kScorePhonePreset, kScorePresetProl, 9);
    s_api.give_phone_sec_task   = resolve_verified_fn<Api::GivePhoneSecTaskFn>(base, rva::ped_phone::kGiveMobilePhoneSecondary, kGiveSecTaskProl, 12);
    static constexpr uint8_t kFindPedPhoneProl[12] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x44, 0x89, 0xC3, 0x89, 0xD7};
    static constexpr uint8_t kInitReqPresetProl[12] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x44, 0x89, 0xC6, 0x89, 0xD7};
    static constexpr uint8_t kTryValSpawnProl[12]  = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81};
    static constexpr uint8_t kSpeechComp1EProl[12] = {0x89, 0xC8, 0x25, 0x00, 0x00, 0x3E, 0x00, 0x3D, 0x00, 0x00, 0x06, 0x00};
    s_api.find_ped_phone_task      = resolve_verified_fn<Api::FindPedPhoneTaskFn>(base, rva::ped_phone::kFindPedMobilePhoneTask, kFindPedPhoneProl, 12);
    s_api.init_phone_req_preset    = resolve_verified_fn<Api::InitPhoneReqPresetFn>(base, rva::ped_phone::kInitPhoneTaskReqPreset, kInitReqPresetProl, 12);
    s_api.try_validate_spawn_phone = resolve_verified_fn<Api::TryValidateSpawnPhoneFn>(base, rva::ped_phone::kTryValidateAndSpawnPhone, kTryValSpawnProl, 12);
    s_api.get_speech_comp_1e       = resolve_verified_fn<Api::GetEcsPtrFn>(base, rva::ped_phone::kGetPedSpeechComp1E, kSpeechComp1EProl, 12);
    s_api.p_game_time_ms           = reinterpret_cast<const uint32_t*>(base + rva::ped_phone::kGameTimeMsPtr);
    static constexpr uint8_t kInitScenSpeechProl[12] = {0xC5, 0xF8, 0x57, 0xC0, 0x31, 0xC0, 0xC5, 0xF8, 0x11, 0x01, 0x48, 0x89};
    static constexpr uint8_t kPickScenSpeechProl[12] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83};
    static constexpr uint8_t kHasScenCondBitProl[12] = {0x56, 0x57, 0x0F, 0xB7, 0x05, 0xEF, 0xCE, 0xF9, 0x03, 0x48, 0x85, 0xC0};
    s_api.init_scen_speech_out     = resolve_verified_fn<Api::InitScenSpeechOutFn>(base, rva::ped_phone::kInitScenarioSpeechOut, kInitScenSpeechProl, 12);
    s_api.pick_scen_speech         = resolve_verified_fn<Api::PickScenarioSpeechFn>(base, rva::ped_phone::kPickScenarioSpeech, kPickScenSpeechProl, 12);
    s_api.has_scen_cond_bit        = resolve_verified_fn<Api::HasScenCondBitFn>(base, rva::ped_phone::kHasScenarioCondBit, kHasScenCondBitProl, 12);
    static constexpr uint8_t kStartPedRingProl[11]   = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x48, 0x48, 0x89};
    static constexpr uint8_t kGetPedPhoneAudProl[12] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x48, 0x8B, 0xB9, 0x9C, 0x00, 0x00, 0x00};
    s_api.start_ped_ringtone       = resolve_verified_fn<Api::StartPedRingtoneFn>(base, rva::ped_phone::kStartPedPhoneRingtone, kStartPedRingProl, 11);
    s_api.get_ped_phone_aud_ent    = resolve_verified_fn<Api::GetPedPhoneAudEntFn>(base, rva::ped_phone::kGetPedPhoneAudioEnt, kGetPedPhoneAudProl, 12);

    s_ready.store(true, std::memory_order_release);
    return s_api;
}

uint32_t query_entity_station_hash(const uint64_t raw_ent[2]) {
    if (!raw_ent || (!raw_ent[0] && !raw_ent[1])) return 0;
    const auto& a = api();
    if (!a.station_of) return 0;
    uint32_t h = 0;
    __try {
        a.station_of(&h, raw_ent);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return h;
}

bool is_audio_engine_paused() {
    const auto& a = api();
    if (!a.p_aud_paused) return false;
    __try {
        return (*a.p_aud_paused) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_radio_wheel_ui_open() {
    const auto& a = api();
    if (!a.p_ui_sys_mgr || !a.find_active_comp) return false;
    __try {
        void* mgr = *a.p_ui_sys_mgr;
        if (!mgr) return false;
        // Check 0xA549D9FC (Hold-Left-D-Pad VEHICLE / RADIO / ON DEMAND carousel, verified via 0x036B1A80 & 0x0173434B):
        // require [comp + 0x1F0] != nullptr, [comp + 0x80] == 1, and st70 in {1, 7} (excludes 2..6 pre-load, 8 closing, 9 dormant!).
        if (void* comp = a.find_active_comp(mgr, rva::ui_waink::kVehicleQuickMenuUiHash)) {
            const auto* bc = static_cast<const uint8_t*>(comp);
            const uint32_t st70 = *reinterpret_cast<const uint32_t*>(bc + 0x70);
            const uint32_t fl80 = *reinterpret_cast<const uint32_t*>(bc + 0x80);
            void* const    scr  = *reinterpret_cast<void* const*>(bc + 0x1F0);
            if (scr != nullptr && fl80 == 1u && (st70 == 1u || st70 == 7u)) {
                return true;
            }
        }
        static constexpr uint32_t kStandaloneRadioWheelHashes[2] = {
            rva::ui_waink::kRadioWheelVehicleUiHash,  // 0x1A3D21D8
            rva::ui_waink::kRadioWheelEmitterUiHash,  // 0xE7298C29
        };
        for (uint32_t h : kStandaloneRadioWheelHashes) {
            void* comp = a.find_active_comp(mgr, h);
            if (!comp) continue;
            const auto* bc = static_cast<const uint8_t*>(comp);
            const uint32_t st70 = *reinterpret_cast<const uint32_t*>(bc + 0x70);
            void* const    scr  = *reinterpret_cast<void* const*>(bc + 0x1F0);
            // Strictly require st70 == 1 or 7 (never 8 closing or 9 dormant cached component!)
            if (scr != nullptr && (st70 == 1u || st70 == 7u)) {
                return true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return false;
}

void shake_pad_from_audio_safe(int dur_ms, float strength) {
    if (dur_ms <= 0 || !(strength > 0.0f)) return;
    const auto& a = api();
    if (!a.shake_pad_from_audio) return;
    __try {
        if (a.p_aud_paused && (*a.p_aud_paused) != 0) return;
        a.shake_pad_from_audio(dur_ms, strength);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

namespace {

struct RawXiGamepad {
    uint16_t buttons;
    uint8_t  lt, rt;
    int16_t  lx, ly, rx, ry;
};
struct RawXiState {
    uint32_t     packet;
    RawXiGamepad gp;
};
struct RawXiVibration {
    uint16_t left_motor;  // low-frequency heavy motor
    uint16_t right_motor; // high-frequency crisp motor
};

using XiGetStateFn = DWORD(WINAPI*)(DWORD, RawXiState*);
using XiSetStateFn = DWORD(WINAPI*)(DWORD, RawXiVibration*);
using XiEnableFn   = void(WINAPI*)(BOOL);

using SdlLockJoysticksFn   = void(__cdecl*)();
using SdlUnlockJoysticksFn = void(__cdecl*)();
using SdlGetGamepadsFn     = uint32_t*(__cdecl*)(int*);
using SdlGetGamepadFromIdFn= void*(__cdecl*)(uint32_t);
using SdlGetGamepadNameFn  = const char*(__cdecl*)(void*);
using SdlRumbleGamepadFn   = bool(__cdecl*)(void*, uint16_t, uint16_t, uint32_t);
using SdlFreeFn            = void(__cdecl*)(void*);
using SdlGetErrorFn        = const char*(__cdecl*)();

LogFn                     g_rumble_log = nullptr;
std::mutex                g_rumble_lifecycle_mu;
HANDLE                    g_rumble_evt = nullptr;
HANDLE                    g_rumble_thread = nullptr;
std::atomic<bool>         g_rumble_stop{false};
std::atomic<bool>         g_rumble_paused{false};
std::atomic<bool>         g_has_physical_pad{false};
std::atomic<int>          g_xinput_slot{-1};
std::atomic<void*>        g_live_iopad_ptr{nullptr};
std::atomic<uint32_t>     g_cached_iopad_dev_handle{0xFFFFFFFFu};
std::atomic<uint32_t>     g_slot_rumble_packed[4]{{0u}, {0u}, {0u}, {0u}};
std::atomic<uint32_t>     g_target_rumble_packed{0u}; // max across connected ioPad slots 0..3: (left_lo << 16) | right_hi
std::atomic<ULONGLONG>    g_target_rumble_nonzero_ms{0ULL};
std::atomic<uint32_t>     g_stat_iopad_nz_frames{0u};
std::atomic<uint32_t>     g_stat_peak_lo{0u};
std::atomic<uint32_t>     g_stat_peak_hi{0u};
std::atomic<bool>         g_logged_rumble_init{false};
std::atomic<bool>         g_logged_first_hw_rumble{false};
std::atomic<bool>         g_logged_canshake_unblock{false};
std::atomic<bool>         g_logged_mnk_dev_redirect{false};

DWORD WINAPI rumble_worker_proc(LPVOID) {
    XiGetStateFn xi_get = nullptr;
    XiSetStateFn xi_set = nullptr;
    XiEnableFn   xi_enable = nullptr;

    // Prefer C:\Windows\System32\xinput1_4.dll directly so we talk straight to xusb22.sys without proxy layers,
    // falling back to already-loaded xinput modules if needed.
    wchar_t sys_xi_path[MAX_PATH] = {};
    if (GetSystemDirectoryW(sys_xi_path, MAX_PATH - 32) > 0) {
        wcscat_s(sys_xi_path, MAX_PATH, L"\\xinput1_4.dll");
        if (HMODULE hsys = LoadLibraryW(sys_xi_path)) {
            auto gs = reinterpret_cast<XiGetStateFn>(GetProcAddress(hsys, "XInputGetState"));
            auto ss = reinterpret_cast<XiSetStateFn>(GetProcAddress(hsys, "XInputSetState"));
            if (gs && ss) {
                xi_get = gs;
                xi_set = ss;
                xi_enable = reinterpret_cast<XiEnableFn>(GetProcAddress(hsys, "XInputEnable"));
            }
        }
    }
    if (!xi_set) {
        const wchar_t* const kDlls[3] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
        for (const wchar_t* dll_name : kDlls) {
            HMODULE hm = GetModuleHandleW(dll_name);
            if (!hm) hm = LoadLibraryW(dll_name);
            if (!hm) continue;
            auto gs = reinterpret_cast<XiGetStateFn>(GetProcAddress(hm, "XInputGetState"));
            auto ss = reinterpret_cast<XiSetStateFn>(GetProcAddress(hm, "XInputSetState"));
            if (gs && ss) {
                xi_get = gs;
                xi_set = ss;
                xi_enable = reinterpret_cast<XiEnableFn>(GetProcAddress(hm, "XInputEnable"));
                break;
            }
        }
    }

    if (xi_enable) {
        xi_enable(TRUE);
    }

    SdlLockJoysticksFn    sdl_lock = nullptr;
    SdlUnlockJoysticksFn  sdl_unlock = nullptr;
    SdlGetGamepadsFn      sdl_get_pads = nullptr;
    SdlGetGamepadFromIdFn sdl_from_id = nullptr;
    SdlGetGamepadNameFn   sdl_get_name = nullptr;
    SdlRumbleGamepadFn    sdl_rumble = nullptr;
    SdlFreeFn             sdl_free = nullptr;
    SdlGetErrorFn         sdl_get_err = nullptr;
    bool                  sdl_resolved = false;

    auto try_resolve_sdl = [&]() {
        if (sdl_resolved) return;
        HMODULE hsdl = GetModuleHandleW(L"SDL3.dll");
        if (!hsdl) return;
        sdl_lock     = reinterpret_cast<SdlLockJoysticksFn>(GetProcAddress(hsdl, "SDL_LockJoysticks"));
        sdl_unlock   = reinterpret_cast<SdlUnlockJoysticksFn>(GetProcAddress(hsdl, "SDL_UnlockJoysticks"));
        sdl_get_pads = reinterpret_cast<SdlGetGamepadsFn>(GetProcAddress(hsdl, "SDL_GetGamepads"));
        sdl_from_id  = reinterpret_cast<SdlGetGamepadFromIdFn>(GetProcAddress(hsdl, "SDL_GetGamepadFromID"));
        sdl_get_name = reinterpret_cast<SdlGetGamepadNameFn>(GetProcAddress(hsdl, "SDL_GetGamepadName"));
        sdl_rumble   = reinterpret_cast<SdlRumbleGamepadFn>(GetProcAddress(hsdl, "SDL_RumbleGamepad"));
        sdl_free     = reinterpret_cast<SdlFreeFn>(GetProcAddress(hsdl, "SDL_free"));
        sdl_get_err  = reinterpret_cast<SdlGetErrorFn>(GetProcAddress(hsdl, "SDL_GetError"));
        sdl_resolved = (sdl_get_pads && sdl_from_id && sdl_rumble);
    };
    try_resolve_sdl();

    auto is_sony_dualsense_pad_name = [](const char* nm) -> bool {
        if (!nm || !nm[0]) return false;
        char low[128]{};
        for (size_t i = 0; i + 1 < sizeof(low) && nm[i]; ++i) {
            const unsigned char c = static_cast<unsigned char>(nm[i]);
            low[i] = static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c);
        }
        return std::strstr(low, "dualsense") != nullptr ||
               std::strstr(low, "ps5") != nullptr ||
               std::strstr(low, "dualshock") != nullptr ||
               std::strstr(low, "ps4") != nullptr;
    };

    int active_slot = -1;

    auto send_sdl_rumble = [&](uint16_t lo, uint16_t hi, uint32_t dur_ms, const char** out_name) -> int {
        try_resolve_sdl();
        if (!sdl_resolved) return -1;
        int ok_cnt = 0;
        int pad_cnt = 0;
        int skipped_ds = 0;
        if (sdl_lock) sdl_lock();
        uint32_t* ids = sdl_get_pads(&pad_cnt);
        if (ids) {
            for (int i = 0; i < pad_cnt; ++i) {
                if (void* gp = sdl_from_id(ids[i])) {
                    g_has_physical_pad.store(true, std::memory_order_relaxed);
                    const char* gp_name = sdl_get_name ? sdl_get_name(gp) : nullptr;
                    if (out_name && !*out_name && gp_name) {
                        *out_name = gp_name;
                    }
                    // Vodka 0.9.2+ drives Sony DualSense / DualShock adaptive triggers, haptic boost, dynamic lightbar,
                    // and controller speaker natively over HID; skip raw SDL_RumbleGamepad on non-XInput Sony pads so we
                    // never overwrite DualSense HID trigger/lightbar state while keeping engine haptics active!
                    if (active_slot < 0 && is_sony_dualsense_pad_name(gp_name)) {
                        ++skipped_ds;
                        continue;
                    }
                    if (sdl_rumble(gp, lo, hi, dur_ms)) {
                        ++ok_cnt;
                    }
                }
            }
            if (sdl_free) sdl_free(ids);
        }
        if (sdl_unlock) sdl_unlock();
        if (pad_cnt <= 0) return -1;
        return (ok_cnt == 0 && skipped_ds > 0) ? 0 : ok_cnt;
    };
    ULONGLONG last_probe_ms = 0;
    ULONGLONG last_send_ms = 0;
    ULONGLONG last_enable_ms = 0;
    ULONGLONG last_stats_ms = GetTickCount64();
    uint32_t last_sent_packed = 0u;
    uint32_t stat_sdl_ok = 0u;
    uint32_t stat_xi_ok = 0u;

    auto probe_slot = [&]() {
        if (!xi_get) return;
        for (DWORD i = 0; i < 4; ++i) {
            RawXiState st{};
            if (xi_get(i, &st) == ERROR_SUCCESS) {
                active_slot = static_cast<int>(i);
                g_xinput_slot.store(active_slot, std::memory_order_relaxed);
                g_has_physical_pad.store(true, std::memory_order_relaxed);
                return;
            }
        }
        active_slot = -1;
        g_xinput_slot.store(-1, std::memory_order_relaxed);
    };

    probe_slot();
    last_probe_ms = GetTickCount64();

    while (!g_rumble_stop.load(std::memory_order_acquire)) {
        if (g_rumble_evt) {
            WaitForSingleObject(g_rumble_evt, 35);
        } else {
            Sleep(35);
        }
        if (g_rumble_stop.load(std::memory_order_acquire)) break;

        const ULONGLONG now_ms = GetTickCount64();
        if (active_slot < 0 && (now_ms - last_probe_ms) >= 1500ULL) {
            last_probe_ms = now_ms;
            probe_slot();
        }

        const bool paused = g_rumble_paused.load(std::memory_order_relaxed) || is_audio_engine_paused();
        uint32_t want = paused ? 0u : g_target_rumble_packed.load(std::memory_order_acquire);
        if (want != 0u) {
            const ULONGLONG nz_ms = g_target_rumble_nonzero_ms.load(std::memory_order_relaxed);
            // Safety deadman cutoff: if game thread stopped feeding frames (loading/freeze), zero motors after 260 ms.
            if (nz_ms == 0ULL || (now_ms > nz_ms && (now_ms - nz_ms) > 260ULL)) {
                want = 0u;
                for (auto& sl : g_slot_rumble_packed) sl.store(0u, std::memory_order_relaxed);
                g_target_rumble_packed.store(0u, std::memory_order_relaxed);
            }
        }

        const bool changed = (want != last_sent_packed);
        const bool keepalive = (want != 0u && (now_ms - last_send_ms) >= 110ULL);
        if (changed || keepalive) {
            const uint16_t lo = static_cast<uint16_t>((want >> 16) & 0xFFFFu);
            const uint16_t hi = static_cast<uint16_t>(want & 0xFFFFu);

            // 1) Deliver through SDL3.dll's own open SDL_Gamepad* handle (fixes Vodka 0.8.1's SetRumbleState Xbox skip
            //    and works with SDL 3.4.20's HIDAPI_GIP / RAWINPUT / WGI drivers!).
            const char* sdl_pad_name = nullptr;
            const int sdl_res = send_sdl_rumble(lo, hi, (want != 0u) ? 600u : 0u, &sdl_pad_name);
            if (sdl_res > 0 && want != 0u) ++stat_sdl_ok;

            // 2) Deliver through System32\xinput1_4.dll!XInputSetState (direct xusb22.sys IOCTL bypass when WGI ignores focus).
            DWORD xi_rc = ERROR_DEVICE_NOT_CONNECTED;
            if (xi_set && active_slot >= 0) {
                if (want != 0u && xi_enable && (now_ms - last_enable_ms) >= 2000ULL) {
                    last_enable_ms = now_ms;
                    xi_enable(TRUE);
                }
                RawXiVibration vib{lo, hi};
                xi_rc = xi_set(static_cast<DWORD>(active_slot), &vib);
                if (xi_rc == ERROR_SUCCESS) {
                    if (want != 0u) ++stat_xi_ok;
                } else if (xi_rc == ERROR_DEVICE_NOT_CONNECTED) {
                    active_slot = -1;
                    g_xinput_slot.store(-1, std::memory_order_relaxed);
                    last_probe_ms = now_ms;
                }
            }

            if (sdl_res >= 0 || xi_rc == ERROR_SUCCESS) {
                last_sent_packed = want;
                last_send_ms = now_ms;
                if (want != 0u && !g_logged_first_hw_rumble.exchange(true, std::memory_order_relaxed) && g_rumble_log) {
                    const char* serr = (sdl_res == 0 && sdl_get_err) ? sdl_get_err() : "";
                    g_rumble_log("imedia: first hardware vibration delivered (left_lo=%u right_hi=%u sdl_ok=%d pad=\"%s\" xi_slot=%d xi_rc=%lu%s%s)",
                                 unsigned(lo), unsigned(hi), sdl_res,
                                 sdl_pad_name ? sdl_pad_name : "?",
                                 active_slot, static_cast<unsigned long>(xi_rc),
                                 (serr && serr[0]) ? " sdl_err=" : "", (serr && serr[0]) ? serr : "");
                }
            }
        }

        if ((now_ms - last_stats_ms) >= 10000ULL) {
            last_stats_ms = now_ms;
            const uint32_t nz_frames = g_stat_iopad_nz_frames.exchange(0u, std::memory_order_relaxed);
            const uint32_t pk_lo = g_stat_peak_lo.exchange(0u, std::memory_order_relaxed);
            const uint32_t pk_hi = g_stat_peak_hi.exchange(0u, std::memory_order_relaxed);
            if ((nz_frames > 0u || stat_sdl_ok > 0u || stat_xi_ok > 0u) && g_rumble_log) {
                g_rumble_log("imedia: rumble 10s summary (nz_frames=%u peak_lo=%u peak_hi=%u sdl_sends=%u xi_sends=%u)",
                             nz_frames, pk_lo, pk_hi, stat_sdl_ok, stat_xi_ok);
            }
            stat_sdl_ok = 0u;
            stat_xi_ok = 0u;
        }
    }

    send_sdl_rumble(0, 0, 0, nullptr);
    if (xi_set && active_slot >= 0) {
        RawXiVibration zero_vib{0, 0};
        xi_set(static_cast<DWORD>(active_slot), &zero_vib);
    }
    return 0;
}

bool resolve_valid_iopad_handle_seh(const Api& a, uint32_t& out_handle) {
    if (!a.is_valid_io_dev || !a.get_io_dev_by_idx || !a.dyn_cast_iopad) return false;
    __try {
        void* want_pad = g_live_iopad_ptr.load(std::memory_order_relaxed);
        const uint32_t cached = g_cached_iopad_dev_handle.load(std::memory_order_relaxed);
        if (cached != 0xFFFFFFFFu && (cached & 0xF00000u) != 0xF00000u && a.is_valid_io_dev(cached)) {
            void* dev = a.get_io_dev_by_idx(cached);
            void* as_pad = dev ? a.dyn_cast_iopad(dev) : nullptr;
            if (as_pad && (!want_pad || as_pad == want_pad)) {
                out_handle = cached;
                return true;
            }
        }
        // Scan slots 0..31 matching the live connected ioPad* (preferring pad_slot 0 = [ioPad+0x2C]==0, NEVER an unconnected pad slot!).
        for (uint32_t i = 0; i < 32u; ++i) {
            if (!a.is_valid_io_dev(i)) continue;
            void* dev = a.get_io_dev_by_idx(i);
            void* as_pad = dev ? a.dyn_cast_iopad(dev) : nullptr;
            if (!as_pad) continue;
            if (want_pad && as_pad != want_pad) continue;
            const uint32_t user_slot = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(as_pad) + 0x2C);
            if (!want_pad && user_slot != 0u) continue;
            out_handle = i;
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

} // namespace

void rumble_bridge_init(LogFn log) {
    std::lock_guard<std::mutex> lk(g_rumble_lifecycle_mu);
    if (log) g_rumble_log = log;
    if (g_rumble_thread) return;
    g_rumble_stop.store(false, std::memory_order_release);
    if (!g_rumble_evt) {
        g_rumble_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    g_rumble_thread = CreateThread(nullptr, 0, &rumble_worker_proc, nullptr, 0, nullptr);
}

void rumble_bridge_shutdown() {
    HANDLE th = nullptr;
    HANDLE ev = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_rumble_lifecycle_mu);
        g_target_rumble_packed.store(0u, std::memory_order_release);
        g_rumble_stop.store(true, std::memory_order_release);
        th = g_rumble_thread;
        ev = g_rumble_evt;
        g_rumble_thread = nullptr;
        g_rumble_evt = nullptr;
    }
    if (ev) SetEvent(ev);
    if (th) {
        WaitForSingleObject(th, 500);
        CloseHandle(th);
    }
    if (ev) CloseHandle(ev);
}

void rumble_bridge_set_paused(bool paused) {
    const bool prev = g_rumble_paused.exchange(paused, std::memory_order_acq_rel);
    if (paused && !prev) {
        for (auto& sl : g_slot_rumble_packed) sl.store(0u, std::memory_order_relaxed);
        g_target_rumble_packed.store(0u, std::memory_order_release);
        if (g_rumble_evt) SetEvent(g_rumble_evt);
    }
}

uint8_t on_can_shake_pad_hook(void* c_ctrl, const void* effect, uint8_t(__fastcall* orig_fn)(void*, const void*)) {
    if (!c_ctrl || !effect || !orig_fn) return 0u;
    if (g_rumble_paused.load(std::memory_order_relaxed) || is_audio_engine_paused()) return 0u;
    const uint8_t orig_ok = orig_fn(c_ctrl, effect);
    if (orig_ok != 0u) return orig_ok;

    if (!g_has_physical_pad.load(std::memory_order_relaxed)) return 0u;
    const auto& a = api();
    __try {
        const auto* cb = static_cast<const uint8_t*>(c_ctrl);
        const uint8_t vib_enabled = cb[0x388C];
        const float vib_str = a.p_vib_strength ? *a.p_vib_strength : 1.0f;
        // Respect the user's in-game Vibration toggle & slider if explicitly turned off in Settings!
        if (vib_enabled == 0u || !(vib_str > 0.001f)) return 0u;

        if (a.get_sys_time_ms) {
            const uint32_t now_game_ms = a.get_sys_time_ms();
            const uint32_t cooldown_until = *reinterpret_cast<const uint32_t*>(cb + 0x260);
            if (now_game_ms < cooldown_until) return 0u;
        }

        if (!g_logged_canshake_unblock.exchange(true, std::memory_order_relaxed) && g_rumble_log) {
            const uint8_t b258 = cb[0x258];
            const int32_t d382c = *reinterpret_cast<const int32_t*>(cb + 0x382C);
            const uint32_t dev3844 = *reinterpret_cast<const uint32_t*>(cb + 0x3844);
            g_rumble_log("imedia: CanShakePad unblocked for connected controller (b258=%u d382c=%d dev3844=0x%X vib=%.2f)",
                         unsigned(b258), int(d382c), unsigned(dev3844), double(vib_str));
        }
        return 1u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0u;
    }
}

void on_tick_rumble_hook(void(__fastcall* orig_fn)()) {
    if (!orig_fn) return;
    const auto& a = api();
    if (!a.p_ccontrol) {
        orig_fn();
        return;
    }

    uint32_t* p_active_dev = nullptr;
    uint32_t saved_dev = 0u;
    bool swapped_dev = false;
    __try {
        uint8_t* cb = a.p_ccontrol;
        // Prevent 0x00C15FFE's per-frame `scale *= 0.8f` SafeZone decay from collapsing [CControl + 0x25C] to 0.0f
        // inside clubs & SafeZones (1.25f * 0.8f = 1.0f in SafeZone; outside SafeZone 0x00C15E65 overwrites with 1.0f,
        // and 0x00538E5C clamps <= 1.0f!).
        *reinterpret_cast<float*>(cb + 0x25C) = 1.25f;

        if (g_has_physical_pad.load(std::memory_order_relaxed) &&
            a.is_valid_io_dev && a.get_io_dev_by_idx && a.dyn_cast_iopad) {
            p_active_dev = reinterpret_cast<uint32_t*>(cb + 0x3844);
            saved_dev = *p_active_dev;
            bool cur_is_iopad = false;
            if ((saved_dev & 0xF00000u) != 0xF00000u && a.is_valid_io_dev(saved_dev)) {
                void* dev = a.get_io_dev_by_idx(saved_dev);
                void* as_pad = dev ? a.dyn_cast_iopad(dev) : nullptr;
                if (as_pad) {
                    cur_is_iopad = true;
                    const uint32_t user_slot = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(as_pad) + 0x2C);
                    if (user_slot == 0u || as_pad == g_live_iopad_ptr.load(std::memory_order_relaxed)) {
                        g_cached_iopad_dev_handle.store(saved_dev, std::memory_order_relaxed);
                    }
                }
            }
            if (!cur_is_iopad) {
                uint32_t pad_handle = 0u;
                if (resolve_valid_iopad_handle_seh(a, pad_handle)) {
                    *p_active_dev = pad_handle;
                    swapped_dev = true;
                    if (!g_logged_mnk_dev_redirect.exchange(true, std::memory_order_relaxed) && g_rumble_log) {
                        g_rumble_log("imedia: CControl::TickRumble redirected active device 0x%X -> ioPad handle 0x%X (mnk coexist)",
                                     unsigned(saved_dev), unsigned(pad_handle));
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        swapped_dev = false;
    }

    orig_fn();

    if (swapped_dev && p_active_dev) {
        __try {
            *p_active_dev = saved_dev;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
}

void on_tick_player_pad_rumble_hook(void* player_rumble, void(__fastcall* orig_fn)(void*)) {
    if (!orig_fn) return;
    if (player_rumble && reinterpret_cast<uintptr_t>(player_rumble) >= 0x10000ull) {
        __try {
            // Prevent 0x00538E09's per-frame `scale *= 0.8f` SafeZone decay on CPlayerPadRumble [+0x2F4] (0x0A9E7C70..3)
            // from decaying to 0.0f and multiplying [ioPad + 0x490/+0x494] by 0.0f at 0x00538D06!
            *reinterpret_cast<float*>(static_cast<uint8_t*>(player_rumble) + 0x2F4) = 1.25f;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    orig_fn(player_rumble);
}

void on_iopad_update_hook(void* io_pad, void(__fastcall* orig_fn)(void*)) {
    if (!orig_fn) return;
    if (!io_pad || reinterpret_cast<uintptr_t>(io_pad) < 0x10000ull) {
        orig_fn(io_pad);
        return;
    }

    if (!g_rumble_thread) {
        rumble_bridge_init(g_rumble_log);
    }

    const auto& a = api();
    __try {
        auto* pb = static_cast<uint8_t*>(io_pad);
        const uint32_t pad_slot = *reinterpret_cast<const uint32_t*>(pb + 0x2C);
        const uint8_t orig_has_rumble = pb[0x46C];
        if (pad_slot == 0u) {
            g_live_iopad_ptr.store(io_pad, std::memory_order_relaxed);
            if (orig_has_rumble != 0u) {
                g_has_physical_pad.store(true, std::memory_order_relaxed);
            } else if (g_has_physical_pad.load(std::memory_order_relaxed)) {
                // Ensure ioPad::Update (0x007A4512) runs its native rumble commit + per-frame [0x490/0x494] reset!
                pb[0x46C] = 1u;
            }
        }

        if (pad_slot < 4u) {
            // Read the game's exact mixed dual-motor floats BEFORE orig_fn consumes and zeroes them at 0x007A463D..0x007A4647:
            //   [ioPad + 0x494] = GameInputRumbleParams::lowFrequency  (left heavy bass/thump motor)
            //   [ioPad + 0x490] = GameInputRumbleParams::highFrequency (right crisp/gunfire motor)
            // CRITICAL: the game calls ioPad::Update on ALL 4 ioPad instances (pad_slot 0..3) every frame!
            // Store per-slot values and combine with MAX across slots 0..3 so unconnected slots 1..3 (which are always 0)
            // NEVER overwrite slot 0's live vibration back to 0 microseconds later!
            float lo_f = *reinterpret_cast<const float*>(pb + 0x494);
            float hi_f = *reinterpret_cast<const float*>(pb + 0x490);
            if (!std::isfinite(lo_f)) lo_f = 0.0f;
            if (!std::isfinite(hi_f)) hi_f = 0.0f;

            const bool paused = g_rumble_paused.load(std::memory_order_relaxed) ||
                                (a.p_aud_paused && (*a.p_aud_paused) != 0u);
            const uint8_t vib_on = a.p_ccontrol ? a.p_ccontrol[0x388C] : 1u;
            const float vib_str = a.p_vib_strength ? *a.p_vib_strength : 1.0f;
            if (paused || vib_on == 0u || !(vib_str > 0.001f)) {
                lo_f = 0.0f;
                hi_f = 0.0f;
            }

            lo_f = std::clamp(lo_f, 0.0f, 1.0f);
            hi_f = std::clamp(hi_f, 0.0f, 1.0f);
            const uint16_t lo_u16 = static_cast<uint16_t>(std::clamp(static_cast<int>(lo_f * 65535.0f + 0.5f), 0, 65535));
            const uint16_t hi_u16 = static_cast<uint16_t>(std::clamp(static_cast<int>(hi_f * 65535.0f + 0.5f), 0, 65535));
            const uint32_t slot_packed = (static_cast<uint32_t>(lo_u16) << 16) | static_cast<uint32_t>(hi_u16);
            g_slot_rumble_packed[pad_slot].store(slot_packed, std::memory_order_relaxed);

            uint16_t max_lo = 0u;
            uint16_t max_hi = 0u;
            for (uint32_t si = 0; si < 4u; ++si) {
                const uint32_t sp = g_slot_rumble_packed[si].load(std::memory_order_relaxed);
                const uint16_t slo = static_cast<uint16_t>((sp >> 16) & 0xFFFFu);
                const uint16_t shi = static_cast<uint16_t>(sp & 0xFFFFu);
                if (slo > max_lo) max_lo = slo;
                if (shi > max_hi) max_hi = shi;
            }
            const uint32_t combined = (static_cast<uint32_t>(max_lo) << 16) | static_cast<uint32_t>(max_hi);

            if (slot_packed != 0u) {
                g_target_rumble_nonzero_ms.store(GetTickCount64(), std::memory_order_relaxed);
                g_stat_iopad_nz_frames.fetch_add(1u, std::memory_order_relaxed);
                uint32_t cur_plo = g_stat_peak_lo.load(std::memory_order_relaxed);
                while (lo_u16 > cur_plo && !g_stat_peak_lo.compare_exchange_weak(cur_plo, lo_u16, std::memory_order_relaxed)) {}
                uint32_t cur_phi = g_stat_peak_hi.load(std::memory_order_relaxed);
                while (hi_u16 > cur_phi && !g_stat_peak_hi.compare_exchange_weak(cur_phi, hi_u16, std::memory_order_relaxed)) {}
            }

            const uint32_t prev = g_target_rumble_packed.exchange(combined, std::memory_order_acq_rel);
            if (combined != prev && g_rumble_evt) {
                SetEvent(g_rumble_evt);
            }

            if (pad_slot == 0u && !g_logged_rumble_init.exchange(true, std::memory_order_relaxed) && g_rumble_log) {
                const uint32_t dev3844 = a.p_ccontrol ? *reinterpret_cast<const uint32_t*>(a.p_ccontrol + 0x3844) : 0u;
                g_rumble_log("imedia: rumble bridge ready (pad_slot=%u xinput_slot=%d vib_on=%u vib_str=%.2f has_rumble_46c=%u dev3844=0x%X)",
                             unsigned(pad_slot), g_xinput_slot.load(std::memory_order_relaxed),
                             unsigned(vib_on), double(vib_str), unsigned(orig_has_rumble), unsigned(dev3844));
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }

    orig_fn(io_pad);
}

bool set_prompt_raw_text_safe(int prompt_id, const char* utf8, bool hold_ring_attr) {
    if (prompt_id == 0 || !utf8) return false;
    const auto& a = api();
    if (!a.resolve_prompt || !a.prompt_enable_raw || !a.prompt_set_raw_str) return false;
    bool ok = false;
    bool locked = false;
    __try {
        if (a.ui_prompt_lock && a.ui_prompt_unlock && a.ui_prompt_mutex) {
            a.ui_prompt_lock(a.ui_prompt_mutex);
            locked = true;
        }
        void* prompt = a.resolve_prompt(prompt_id);
        if (prompt && reinterpret_cast<uintptr_t>(prompt) >= 0x10000) {
            a.prompt_enable_raw(prompt);
            a.prompt_set_raw_str(prompt, utf8);
            // Allow this native HUD prompt to render while handheld WAiNK / phone camera / Radio Wheel is open:
            //   bit 18 in [+0xC60]: bypasses 0x006FA320 suppression checks immediately (0x006FA346: bt [rdx+0xC60], 0x12)
            //   bit  3 in [+0xC60]: marks prompt permitted during phone/camera active flag ([rf+0x62]&4 at 0x006FA4D5)
            //   attr 18 in [+0xC0]: passes CPromptManager filter mask (+0xD0 / +0xE0 = 0x40000)
            //   attr 31 in [+0xC0]: 0x0047E7DC reads float [mode_obj+0x14] directly for the circular hold ring (hold mode only)
            //   attr 61 in [+0xC0]: bypasses 0x04FBD200 CControl-disabled check at 0x006FA56B / 0x006FBBE1 / 0x006FC0D4
            //   NOTE: attr 45 (1ull<<45) MUST remain 0 — 0x0097C0EB treats attr 45 as frozen and skips clearing [+0xBD8]=2!
            auto* pb = static_cast<uint8_t*>(prompt);
            *reinterpret_cast<uint32_t*>(pb + 0xC60ull) |= (1u << 18) | (1u << 3);
            uint64_t attrs = *reinterpret_cast<uint64_t*>(pb + 0xC0ull);
            attrs &= ~(1ull << 45);
            if (hold_ring_attr) {
                attrs |= (1ull << 18) | (1ull << 31) | (1ull << 61);
            } else {
                attrs &= ~(1ull << 31);
                attrs |= (1ull << 18) | (1ull << 61);
            }
            *reinterpret_cast<uint64_t*>(pb + 0xC0ull) = attrs;
            ok = true;
        }
        if (locked) {
            locked = false;
            a.ui_prompt_unlock(a.ui_prompt_mutex);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (locked && a.ui_prompt_unlock && a.ui_prompt_mutex) {
            __try { a.ui_prompt_unlock(a.ui_prompt_mutex); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return false;
    }
    return ok;
}

bool sync_prompt_hold_progress_safe(int prompt_id, float progress_01, bool actively_holding) {
    if (prompt_id == 0) return false;
    const auto& a = api();
    if (!a.resolve_prompt) return false;
    if (progress_01 < 0.0f) progress_01 = 0.0f;
    else if (progress_01 > 1.0f) progress_01 = 1.0f;
    bool ok = false;
    bool locked = false;
    __try {
        if (a.ui_prompt_lock && a.ui_prompt_unlock && a.ui_prompt_mutex) {
            a.ui_prompt_lock(a.ui_prompt_mutex);
            locked = true;
        }
        void* prompt = a.resolve_prompt(prompt_id);
        if (prompt && reinterpret_cast<uintptr_t>(prompt) >= 0x10000) {
            auto* pb = static_cast<uint8_t*>(prompt);
            uint8_t* mode_obj = *reinterpret_cast<uint8_t**>(pb + 0xC40ull);
            if (!mode_obj || reinterpret_cast<uintptr_t>(mode_obj) < 0x10000) {
                mode_obj = pb + 0xC08ull;
            }
            const uint8_t want_hold = actively_holding ? 1u : 0u;
            float* p_prog = reinterpret_cast<float*>(mode_obj + 0x14ull);
            if (mode_obj[0x10] != want_hold || *p_prog != progress_01) {
                mode_obj[0x10] = want_hold;
                *p_prog = progress_01;
                pb[0x124] |= 2u; // mark dirty so 0x006FB93A / 0x006FC080 pushes updated hold ring to fwui
            }
            ok = true;
        }
        if (locked) {
            locked = false;
            a.ui_prompt_unlock(a.ui_prompt_mutex);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (locked && a.ui_prompt_unlock && a.ui_prompt_mutex) {
            __try { a.ui_prompt_unlock(a.ui_prompt_mutex); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return false;
    }
    return ok;
}

bool query_prompt_diag_safe(int prompt_id, uint32_t* out_bd8, uint64_t* out_c0, uint8_t* out_124, int32_t* out_bf8) {
    if (prompt_id == 0) return false;
    const auto& a = api();
    if (!a.resolve_prompt) return false;
    bool ok = false;
    bool locked = false;
    __try {
        if (a.ui_prompt_lock && a.ui_prompt_unlock && a.ui_prompt_mutex) {
            a.ui_prompt_lock(a.ui_prompt_mutex);
            locked = true;
        }
        void* prompt = a.resolve_prompt(prompt_id);
        if (prompt && reinterpret_cast<uintptr_t>(prompt) >= 0x10000) {
            const auto* pb = static_cast<const uint8_t*>(prompt);
            if (out_bd8) *out_bd8 = *reinterpret_cast<const uint32_t*>(pb + 0xBD8ull);
            if (out_c0)  *out_c0  = *reinterpret_cast<const uint64_t*>(pb + 0xC0ull);
            if (out_124) *out_124 = pb[0x124];
            if (out_bf8) *out_bf8 = *reinterpret_cast<const int32_t*>(pb + 0xBF8ull);
            ok = true;
        }
        if (locked) {
            locked = false;
            a.ui_prompt_unlock(a.ui_prompt_mutex);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (locked && a.ui_prompt_unlock && a.ui_prompt_mutex) {
            __try { a.ui_prompt_unlock(a.ui_prompt_mutex); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return false;
    }
    return ok;
}

// ------------------------------------------------------------------------------------------------
// Centralized Memory Patch Suites (SafeZone, Story Combat, Interior Holster, Gore, Phone Hand)
// ------------------------------------------------------------------------------------------------
namespace patches {

namespace {

struct BytePatchEntry {
    uintptr_t rva;
    uint8_t   expected_len;
    uint8_t   expected[16];
    uint8_t   patch_len;
    uint8_t   patch[16];
    uint8_t*  applied_addr;
    uint8_t   saved[16];
};

// Global SafeZone, Passive Interior, Throwable & Story-Character Combat Unlocks (Build 1.0.2.1)
BytePatchEntry g_safezone_patches[] = {
    // IsActionRestricted (0x00577830): weapon wheel lock (0x16), aim/shoot (0x17/0x1B), melee (0x3B), throw (0x51) -> return 0
    {0x00577830, 7,  {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x40}, 3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    // IsWeaponWhitelistedInSafeZone (0x005777F0): 1 = weapon whitelisted/allowed in SafeZone
    {0x005777F0, 5,  {0x56, 0x48, 0x83, 0xEC, 0x20},             3, {0xB0, 0x01, 0xC3}, nullptr, {}},
    // GetWeaponSlotRestrictions (0x0253A070): *outCount (r8+4) = 0; return 0
    {0x0253A070, 10, {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x38, 0x8B},
                     10, {0x45, 0x31, 0xC9, 0x45, 0x89, 0x48, 0x04, 0x31, 0xC0, 0xC3}, nullptr, {}},
    // CanDamageInSafeZone (0x05E09E90) -> return 1
    {0x05E09E90, 6,  {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28},       3, {0xB0, 0x01, 0xC3}, nullptr, {}},
    // NOTE: IsLocalPlayerInSafeZone (0x005DB430) is called ONLY by audNorthAudioEngine (0x005DB3B0, 0x005DB6E9, 0x04848F26)
    // to activate club/SafeZone dynamic audio & PadHaptics mix scene 0xAB0410F1 — handled by smart detour in ihack.cpp!
    // NOTE: IsSafeZoneBitRestricted_A (0x04F68BD0), QuerySafeZoneVolBit (0x05289370), FindSafeZoneVolWithBit (0x052893A0),
    // and IsAgitationSuppressedBySafeZone (0x053C0740) are handled by smart detours in ihack.cpp so weapon/combat/gore bits
    // stay unlocked (0) while AI crowd-calm & phone-camera peace bits (0x10, 0x12, 0x13, 0x28, 0x2D, 0x39) stay active!
    // IsSafeZoneBitRestricted_B (0x05E53D50) -> return 0
    {0x05E53D50, 6,  {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28},       3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    // SetSafeZoneMode (0x01C69AB0): force [rcx + 0xB8] = 0; ret
    {0x01C69AB0, 11, {0x8B, 0x81, 0xB8, 0x00, 0x00, 0x00, 0x39, 0xD0, 0x74, 0x23, 0x83},
                     11, {0xC7, 0x81, 0xB8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC3}, nullptr, {}},
    // CanPedAim in-line SafeZone +0xC4 check (0x001A8C11)
    {0x001A8C11, 2,  {0x75, 0x34},                               2, {0x90, 0x90}, nullptr, {}},
    // SafeZone +0xC4 per-frame writer (0x036C5F70) -> ret
    {0x036C5F70, 6,  {0x41, 0x56, 0x56, 0x57, 0x55, 0x53},       1, {0xC3}, nullptr, {}},
    // IsSafeZoneMaskRestricted (0x005778D0) -> return 0
    {0x005778D0, 6,  {0x41, 0x56, 0x56, 0x57, 0x53, 0x48},       3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    // GetPedForcedHolsterReason (0x0255D355)
    {0x0255D355, 2,  {0x75, 0xD3},                               2, {0x90, 0x90}, nullptr, {}},
    // IsSafeZoneBit53Restricted (0x05E09E60) & IsSafeZoneBit86Restricted (0x038482B0) -> return 0
    {0x05E09E60, 5,  {0x48, 0x83, 0xEC, 0x28, 0xE8},             3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    {0x038482B0, 5,  {0x56, 0x48, 0x83, 0xEC, 0x50},             3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    // Secondary SafeZone +0xC4 writer (0x036C5DFD) & +0xC4 weapon check (0x045445EC)
    {0x036C5DFD, 6,  {0x89, 0x87, 0xC4, 0x00, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x045445EC, 2,  {0x74, 0x02},                               2, {0xEB, 0x02}, nullptr, {}},
    // CSafeZoneManager volume tick (0x036C1FA4): nop direct RequestHolster
    {0x036C1FA4, 5,  {0xE8, 0xF7, 0x79, 0x3C, 0xFE},             5, {0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // CWeaponWheel::ApplySelection (0x0253AEB6 & 0x0253AEC3)
    {0x0253AEB6, 6,  {0x0F, 0x82, 0x29, 0x03, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x0253AEC3, 6,  {0x0F, 0x85, 0x1C, 0x03, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // CPlayerInfo::CanPlayerFire (0x03B000A0) -> return 1
    {0x03B000A0, 8,  {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53}, 3, {0xB0, 0x01, 0xC3}, nullptr, {}},
    // CPedWeaponController::CanPedFireOrAim (0x03AFFC83, 0x03AFFC8C, 0x03AFFEC8)
    {0x03AFFC83, 2,  {0x75, 0x2C},                               2, {0x90, 0x90}, nullptr, {}},
    {0x03AFFC8C, 2,  {0x75, 0x23},                               2, {0x90, 0x90}, nullptr, {}},
    {0x03AFFEC8, 6,  {0x0F, 0x85, 0x38, 0x01, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // CanPedAttackTargetWithWeapon (0x03AFAD42)
    {0x03AFAD42, 2,  {0x75, 0x21},                               2, {0xEB, 0x21}, nullptr, {}},
    // CPlayerInteractiveFocus (0x01A26EFE, 0x040BB532, 0x040BB5C3, 0x040BB5EA, 0x040BC288)
    {0x01A26EFE, 2,  {0x74, 0x2C},                               2, {0xEB, 0x2C}, nullptr, {}},
    {0x040BB532, 2,  {0x75, 0x20},                               2, {0xEB, 0x20}, nullptr, {}},
    {0x040BB5C3, 2,  {0x73, 0x20},                               2, {0xEB, 0x20}, nullptr, {}},
    {0x040BB5EA, 2,  {0x72, 0x4E},                               2, {0x90, 0x90}, nullptr, {}},
    {0x040BC288, 2,  {0x74, 0x0C},                               2, {0x74, 0x1E}, nullptr, {}},
    // PLAYER::DISABLE_PLAYER_FIRING_IMPL (0x0451A430) -> ret
    {0x0451A430, 7,  {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30}, 1, {0xC3}, nullptr, {}},
    // CSafeZone::CanTargetPedInSafeZone (0x00577710) -> return 1
    {0x00577710, 8,  {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53}, 3, {0xB0, 0x01, 0xC3}, nullptr, {}},
    // CanAimOrAttackEntity (0x01FEDA50) -> return 1
    {0x01FEDA50, 7,  {0x56, 0x48, 0x83, 0xEC, 0x20, 0xBA, 0x16}, 3, {0xB0, 0x01, 0xC3}, nullptr, {}},
    // CanPlayerLockOnTarget (0x01287B14): preserve R3/MMB scope view
    {0x01287B14, 6,  {0x0F, 0x84, 0xB9, 0x00, 0x00, 0x00},       6, {0xE9, 0xBA, 0x00, 0x00, 0x00, 0x90}, nullptr, {}},
    // CanPedAim (0x001A8BF4) & CTaskAimGun (0x036A8B1F, 0x036A8B2D)
    {0x001A8BF4, 2,  {0x75, 0x51},                               2, {0x90, 0x90}, nullptr, {}},
    {0x036A8B1F, 6,  {0x0F, 0x85, 0xD5, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x036A8B2D, 6,  {0x0F, 0x85, 0xC7, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // CanPlayerFocusOrAim (0x00D0E267 & 0x00D0E7BA)
    {0x00D0E267, 2,  {0x75, 0x09},                               2, {0xEB, 0x36}, nullptr, {}},
    {0x00D0E7BA, 2,  {0x75, 0x69},                               2, {0x90, 0x90}, nullptr, {}},
    // CPlayerPedTargeting::GetFriendlyBlockedTargetPed (0x0103B570) -> nullptr
    {0x0103B570, 6,  {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28},       3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    // IsTargetFriendlyBlockedIcon (0x040F7920) -> 0
    {0x040F7920, 5,  {0x56, 0x48, 0x83, 0xEC, 0x20},             3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    // IsPlayerWeaponBlockedByFriendlyTarget (0x00D1BB00) -> 0
    {0x00D1BB00, 8,  {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57}, 3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    // Prevent [focus+0x15F0/+0x15F2/+0x15F4] weapon-block flags
    {0x0103B3DB, 7,  {0xC6, 0x86, 0xF4, 0x15, 0x00, 0x00, 0x01}, 7, {0xC6, 0x86, 0xF4, 0x15, 0x00, 0x00, 0x00}, nullptr, {}},
    {0x0103D1A1, 7,  {0xC6, 0x86, 0xF2, 0x15, 0x00, 0x00, 0x01}, 7, {0xC6, 0x86, 0xF2, 0x15, 0x00, 0x00, 0x00}, nullptr, {}},
    {0x0103D1AD, 7,  {0xC6, 0x86, 0xF0, 0x15, 0x00, 0x00, 0x01}, 7, {0xC6, 0x86, 0xF0, 0x15, 0x00, 0x00, 0x00}, nullptr, {}},
    {0x0103D3D9, 7,  {0xC6, 0x86, 0xF2, 0x15, 0x00, 0x00, 0x01}, 7, {0xC6, 0x86, 0xF2, 0x15, 0x00, 0x00, 0x00}, nullptr, {}},
    {0x0103D514, 7,  {0xC6, 0x86, 0xF2, 0x15, 0x00, 0x00, 0x01}, 7, {0xC6, 0x86, 0xF2, 0x15, 0x00, 0x00, 0x00}, nullptr, {}},
    // CheckSafeZoneTarget74 (0x0103D5AF..0x0103D5D9)
    {0x0103D5AF, 2,  {0x75, 0xB1},                               2, {0x90, 0x90}, nullptr, {}},
    {0x0103D5B8, 2,  {0x74, 0xAA},                               2, {0xEB, 0xAA}, nullptr, {}},
    {0x0103D5D0, 2,  {0x75, 0x90},                               2, {0x90, 0x90}, nullptr, {}},
    {0x0103D5D9, 2,  {0x74, 0xB1},                               2, {0xEB, 0xB1}, nullptr, {}},
    // UI Focus 0x80 circle-with-slash icon gates on ENTITY_TYPE_PED
    {0x02FF8153, 6,  {0x0F, 0x85, 0x2F, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x02FF8160, 6,  {0x0F, 0x85, 0x22, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x02FF816D, 6,  {0x0F, 0x85, 0x15, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x02FF817A, 6,  {0x0F, 0x85, 0x08, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x02FF819A, 6,  {0x0F, 0x84, 0xF8, 0x02, 0x00, 0x00},       6, {0xE9, 0xF9, 0x02, 0x00, 0x00, 0x90}, nullptr, {}},
    // CPedDamageCalculator::CanDamageEntity (0x01C1FA00) weapon-immunity reset-flag gate
    {0x01C1FE64, 6,  {0x0F, 0x85, 0xB2, 0xFB, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x01C1FE71, 6,  {0x0F, 0x85, 0xA5, 0xFB, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // CPlayerInteractiveFocus 0x59 / 0x69 / 0x70 chest circle-with-slash icon on story characters
    {0x02FF7803, 4,  {0x84, 0xC0, 0x74, 0x52},                   4, {0x90, 0x90, 0xEB, 0x52}, nullptr, {}},
    {0x02FF7878, 6,  {0xF6, 0x40, 0x10, 0x40, 0x74, 0x4D},       6, {0x90, 0x90, 0x90, 0x90, 0xEB, 0x4D}, nullptr, {}},
    {0x02FF7A4E, 6,  {0xF6, 0x40, 0x12, 0xC0, 0x74, 0x42},       6, {0x90, 0x90, 0x90, 0x90, 0xEB, 0x42}, nullptr, {}},
    {0x02FF7C87, 6,  {0x0F, 0x84, 0x41, 0x02, 0x00, 0x00},       6, {0xE9, 0x42, 0x02, 0x00, 0x00, 0x90}, nullptr, {}},
    // UpdateWeaponBlockControls +0x15F4 (0x0103B3BB)
    {0x0103B3BB, 2,  {0x74, 0x25},                               2, {0xEB, 0x25}, nullptr, {}},
    // CPedDamageCalculator friendly/story damage bit-2 block & CTaskGun story fire abort
    {0x01C17EEC, 7,  {0x44, 0x0F, 0xB6, 0xE0, 0x45, 0x01, 0xE4}, 7, {0x45, 0x31, 0xE4, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x036FEA3E, 6,  {0x0F, 0x85, 0xDC, 0xFD, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // NOTE: NEVER patch 0x00DBCBB0 -> 1! 0x00DBCBB0 is IsPedThreateningTarget; forcing it to 1 causes CEvent 0x1E1
    // (0x036A9EFE) to fire hostile threat/aggro events on NPCs when pointing the phone camera or bare-handed focus!
    // 3D 0x62 circle-slash icon (0x040C75A0) & CTaskGun::EvalTargetRestriction
    {0x040C75A0, 5,  {0x31, 0xC0, 0x83, 0xF9, 0x62},             5, {0x31, 0xC0, 0xC3, 0x90, 0x90}, nullptr, {}},
    {0x036B837A, 2,  {0x74, 0x25},                               2, {0xEB, 0x25}, nullptr, {}},
    {0x036B83C9, 2,  {0x74, 0x27},                               2, {0xEB, 0x27}, nullptr, {}},
    {0x036B847B, 4,  {0x84, 0xC0, 0x74, 0x05},                   4, {0x90, 0x90, 0xEB, 0x05}, nullptr, {}},
    // CPed::CanPlayerTargetAndShootEntity (0x05B2B780)
    {0x05B2B7CD, 6,  {0x0F, 0x85, 0x84, 0x00, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x05B2B806, 2,  {0x75, 0x4F},                               2, {0x90, 0x90}, nullptr, {}},
    {0x05B2B815, 2,  {0x75, 0x44},                               2, {0x90, 0x90}, nullptr, {}},
    {0x05B2B821, 2,  {0x75, 0x34},                               2, {0x90, 0x90}, nullptr, {}},
    {0x05B2B82D, 2,  {0x75, 0x28},                               2, {0x90, 0x90}, nullptr, {}},
    // Story/PersChar mortality in CPedDamageCalculator::CanDamagePed
    {0x01C06024, 2,  {0x74, 0x0E},                               2, {0xEB, 0x0E}, nullptr, {}},
    {0x01C0605B, 2,  {0x75, 0xC9},                               2, {0x90, 0x90}, nullptr, {}},
    {0x01C0606D, 2,  {0x75, 0xB7},                               2, {0x90, 0x90}, nullptr, {}},
    {0x01C06073, 2,  {0x75, 0xB1},                               2, {0x90, 0x90}, nullptr, {}},
    // SafeZone carriable / held-object throw unlock (0x00DCEE80)
    {0x00DCEE80, 11, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55},
                     11, {0x48, 0x85, 0xD2, 0x74, 0x03, 0xC6, 0x02, 0x00, 0x31, 0xC0, 0xC3}, nullptr, {}},
    // Story-character (CPersChar) circle-slash, [focus+0x15F1], & mortality unlocks
    {0x0103D272, 7,  {0xC6, 0x86, 0xF1, 0x15, 0x00, 0x00, 0x01}, 7, {0xC6, 0x86, 0xF1, 0x15, 0x00, 0x00, 0x00}, nullptr, {}},
    {0x0103D354, 7,  {0xC6, 0x86, 0xF1, 0x15, 0x00, 0x00, 0x01}, 7, {0xC6, 0x86, 0xF1, 0x15, 0x00, 0x00, 0x00}, nullptr, {}},
    {0x056C5EFD, 6,  {0x0F, 0x84, 0x50, 0x01, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x040C6C29, 7,  {0xC6, 0x05, 0x28, 0x15, 0x8E, 0x05, 0x01}, 7, {0xC6, 0x05, 0x28, 0x15, 0x8E, 0x05, 0x00}, nullptr, {}},
    {0x040C6E3B, 7,  {0xC6, 0x05, 0x18, 0x13, 0x8E, 0x05, 0x01}, 7, {0xC6, 0x05, 0x18, 0x13, 0x8E, 0x05, 0x00}, nullptr, {}},
    // Suppress leftover RDR2 CanShowStudyPrompt (0x00D72920 -> return 0), which otherwise turns on 'STUDY (RB)' on human
    // civilians inside SafeZone volumes (0x00B41F40 -> [0x099A8162/63] = 1) once SafeZone focus action 0x64 is unlocked!
    {0x00D72920, 6,  {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28},       3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    {0x04F8BE30, 6,  {0x83, 0xE1, 0x08, 0x81, 0xE2, 0x00},       3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    // Block script-thread story scripts & CPersChar tick from re-locking targeting/aiming
    {0x04BE1BE0, 5,  {0x53, 0x48, 0x83, 0xEC, 0x20},             1, {0xC3}, nullptr, {}},
    {0x04BE1DD0, 5,  {0x53, 0x48, 0x83, 0xEC, 0x30},             1, {0xC3}, nullptr, {}},
    {0x04BE1E40, 5,  {0x53, 0x48, 0x83, 0xEC, 0x20},             1, {0xC3}, nullptr, {}},
    {0x04BE1EB0, 6,  {0x56, 0x53, 0x48, 0x83, 0xEC, 0x28},       1, {0xC3}, nullptr, {}},
    {0x04BE1F20, 6,  {0x56, 0x53, 0x48, 0x83, 0xEC, 0x28},       1, {0xC3}, nullptr, {}},
    {0x04BE1FA0, 5,  {0x53, 0x48, 0x83, 0xEC, 0x20},             1, {0xC3}, nullptr, {}},
    {0x04F870D1, 5,  {0x48, 0x89, 0xD9, 0xBA, 0x06},             2, {0xEB, 0xF2}, nullptr, {}},
    // Story-character direct aiming & bullet targeting gates
    {0x00D1C4FD, 7,  {0xF6, 0x81, 0x4D, 0x0E, 0x00, 0x00, 0x04}, 5, {0xE9, 0xF6, 0xFE, 0xFF, 0xFF}, nullptr, {}},
    {0x00CE12D4, 6,  {0x0F, 0x85, 0x32, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x00CE2CBD, 6,  {0x0F, 0x85, 0x5A, 0x01, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x00F5C2C0, 6,  {0x0F, 0x85, 0x89, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x05B2B7AA, 6,  {0x0F, 0x85, 0xA7, 0x00, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x05B2B7B7, 6,  {0x0F, 0x85, 0x9A, 0x00, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x05B2B7E6, 2,  {0x75, 0x6F},                               2, {0x90, 0x90}, nullptr, {}},
    // CPedDamageCalculator::CanDamagePed task 0x8B & task 0x13F immunities
    {0x01C06082, 2,  {0x75, 0xA4},                               2, {0x90, 0x90}, nullptr, {}},
    {0x01C06094, 2,  {0x75, 0x92},                               2, {0x90, 0x90}, nullptr, {}},
    // Friendly / story-character weapon-lower pose & CTaskGun 0x139 trigger lockouts
    {0x004E94B0, 7,  {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30}, 3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    {0x036F9A80, 6,  {0x41, 0x56, 0x56, 0x57, 0x53, 0x48},       3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    {0x03628240, 5,  {0x56, 0x48, 0x83, 0xEC, 0x20},             3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    {0x00D1B470, 6,  {0x56, 0x48, 0x83, 0xEC, 0x40, 0xC5},       3, {0xB0, 0x01, 0xC3}, nullptr, {}},
    {0x04334570, 6,  {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28},       3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    {0x011FFB10, 8,  {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54},
                     6,  {0xC6, 0x02, 0x00, 0xB0, 0x01, 0xC3}, nullptr, {}},
    {0x059B4750, 8,  {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54},
                     5,  {0x41, 0xC6, 0x00, 0x00, 0xC3}, nullptr, {}},
    {0x03705599, 2,  {0x74, 0x17},                               2, {0xEB, 0x1E}, nullptr, {}},
    {0x036FE8D1, 6,  {0x0F, 0x88, 0x1E, 0x01, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x036FE8E1, 6,  {0x0F, 0x85, 0x39, 0xFF, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x036FE8EB, 9,  {0x83, 0xF8, 0x02, 0x0F, 0x84, 0x94, 0x00, 0x00, 0x00},
                     9,  {0xE9, 0x4C, 0x03, 0x00, 0x00, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x040BA4D7, 2,  {0x75, 0xE8},                               2, {0x90, 0x90}, nullptr, {}},
    {0x040BA4E0, 2,  {0x75, 0xDF},                               2, {0x90, 0x90}, nullptr, {}},
    // Player-only CanAttackTargetFocus (0x00D1C50F) & EvalReticleState / UpdateHudReticle story blocks
    {0x00D1C50F, 14, {0x41, 0xF6, 0x84, 0x24, 0x91, 0x00, 0x00, 0x00, 0x01, 0x44, 0x88, 0x7C, 0x24, 0x3B},
                     14, {0x48, 0x39, 0xDE, 0x0F, 0x84, 0xF8, 0x00, 0x00, 0x00, 0xE9, 0x68, 0x01, 0x00, 0x00}, nullptr, {}},
    {0x027F24A2, 7,  {0x41, 0x8A, 0x8F, 0xF6, 0x15, 0x00, 0x00}, 7, {0x31, 0xC9, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x00BBB2C1, 4,  {0x8B, 0x44, 0xC8, 0x04},                   4, {0x31, 0xC0, 0x90, 0x90}, nullptr, {}},
    // Gun-barrel / crosshair story-tag fire-block raycasts & IsTargetFireBlocked
    {0x043333D2, 6,  {0x0F, 0x85, 0xA6, 0x00, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x0433347C, 2,  {0x74, 0x26},                               2, {0xEB, 0x26}, nullptr, {}},
    {0x043345E0, 6,  {0x41, 0x56, 0x56, 0x57, 0x55, 0x53},       3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    {0x0433ABB8, 6,  {0x0F, 0x85, 0x1E, 0xFF, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x0433AC62, 6,  {0x0F, 0x85, 0x74, 0xFE, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x02DAC332, 6,  {0x0F, 0x85, 0xAE, 0x00, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x02DAC3E4, 2,  {0x74, 0x30},                               2, {0xEB, 0x30}, nullptr, {}},
    // CWeapon::ProcessBulletHit story-tag drop & target fire blocks
    {0x01C1D7C0, 6,  {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28},       3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    {0x00F5C2D9, 6,  {0x0F, 0x85, 0xB6, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x00F5C30B, 6,  {0x0F, 0x85, 0x49, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x00F5C388, 2,  {0x74, 0x6C},                               2, {0x90, 0x90}, nullptr, {}},
    {0x00F5C3BA, 6,  {0x0F, 0x85, 0xFF, 0x00, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x050AA88F, 4,  {0x08, 0xD8, 0x34, 0x01},                   4, {0xB0, 0x01, 0x90, 0x90}, nullptr, {}},
    // Global [0x0A02D008] weapon-fire restriction key 0xA69693E6
    {0x00450900, 12, {0xE9, 0x2B, 0x00, 0x00, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC},
                     12, {0x31, 0xC0, 0x41, 0x81, 0xF8, 0xE6, 0x93, 0x96, 0xA6, 0x75, 0x25, 0xC3}, nullptr, {}},
    {0x004509F0, 16, {0x41, 0xB0, 0x01, 0xE9, 0x08, 0x00, 0x00, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC},
                     16, {0x31, 0xC0, 0x81, 0xFA, 0xE6, 0x93, 0x96, 0xA6, 0x74, 0x05, 0x41, 0xB0, 0x01, 0xEB, 0x01, 0xC3}, nullptr, {}},
    {0x01ABD024, 9,  {0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC},
                     9,  {0x48, 0x83, 0xC1, 0x08, 0xE9, 0xD3, 0x39, 0x99, 0xFE}, nullptr, {}},
    {0x01ABD030, 11, {0x48, 0x83, 0xC1, 0x08, 0xE9, 0xC7, 0x39, 0x99, 0xFE, 0xCC, 0xCC},
                     11, {0x81, 0xFA, 0xE6, 0x93, 0x96, 0xA6, 0x75, 0xEC, 0x31, 0xC0, 0xC3}, nullptr, {}},
    // CanDamagePed scenario/interaction task rejections & NPC non-lethal knockdown lock
    {0x01C060D9, 6,  {0x0F, 0x85, 0x47, 0xFF, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x01C0615B, 6,  {0x0F, 0x85, 0xC5, 0xFE, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x01C06175, 6,  {0x0F, 0x85, 0xAB, 0xFE, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x01C06191, 6,  {0x0F, 0x85, 0x8F, 0xFE, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x01C061E7, 6,  {0x0F, 0x85, 0x39, 0xFE, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x04BDFCF6, 4,  {0x41, 0x80, 0xF0, 0x01},                   4, {0x45, 0x31, 0xC0, 0x90}, nullptr, {}},
    {0x04BDFCFF, 3,  {0x80, 0xF3, 0x01},                         3, {0x31, 0xDB, 0x90}, nullptr, {}},
    {0x04BDFD27, 3,  {0x80, 0xF2, 0x01},                         3, {0x31, 0xD2, 0x90}, nullptr, {}},
    // Suppress only 0x00B2CB00 HUD warning text popups on protected/friendly NPC hits (keep native white/yellow-incap/red-kill reticle hitmarkers & 0x025F51B0 hit feedback intact!)
    {0x026DA017, 5,  {0xE8, 0xE4, 0x2A, 0x45, 0xFE},             5, {0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x01B975C1, 5,  {0xE8, 0x3A, 0x55, 0xF9, 0xFE},             5, {0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x01C084F4, 5,  {0xE8, 0x07, 0x46, 0xF2, 0xFE},             5, {0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // SafeZone throwable weapon unlocks (GROUP_THROWN 0x5C4C5883, IsPedInInteriorBlockingThrowables 0x02EE6560, & CTaskThrowProjectile gates):
    // 0x02EE6560 gates ALL 3 throwable checks: 0x04ABBFF9 (CanSelectOrEquipWeapon before inverted 0x51 check!),
    // 0x036C4771 (CanUseThrowableWeapon), and 0x036C3DEB (GetQuickThrowBlockReason 0xE5).
    {0x02EE6560, 5,  {0x56, 0x48, 0x83, 0xEC, 0x20},             3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    // Bypass vtable+0x70 SafeZone restricted weapon-group bitmask check (GROUP_THROWN bit 0x0A) in 0x0049E200
    {0x0049E328, 6,  {0x0F, 0x85, 0xCF, 0x01, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x043635F0, 8,  {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC},
                     8,  {0xC7, 0x42, 0x04, 0x00, 0x00, 0x00, 0x00, 0xC3}, nullptr, {}},
    // NOTE: NEVER patch 0x04F68B50 callers inside CTaskMelee (0x04738BB2..0x04752DEC): 0x04F68B50 ([comp4a + 0xCCC0] & 2) is
    // CPed::bIsInPairedGrappleOrSyncedAnim, NOT a SafeZone flag — patching those 8 branches broke indoor club grapple/clinch/combo sync!
    // Physics ped-collision aggro filter (0x040B0DB0): allow on-foot player collisions (r13b == 3) to query SafeZone calm bits 0x12/0x13 too
    {0x040B0E58, 2,  {0x75, 0x49},                               2, {0x90, 0x90}, nullptr, {}},
    // No-throw spatial volumes (0x01200D60 -> 0), portal-room throw clearance (0x016149B0 -> 1), & SafeZone bit-0x16 throw blocks (0x37F)
    {0x01200D60, 7,  {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53}, 3, {0x31, 0xC0, 0xC3}, nullptr, {}},
    {0x016149B0, 7,  {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20}, 3, {0xB0, 0x01, 0xC3}, nullptr, {}},
    {0x036C3D53, 2,  {0x74, 0x78},                               2, {0x90, 0x90}, nullptr, {}},
    {0x036C4966, 6,  {0x0F, 0x84, 0x8A, 0x01, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x039A4918, 6,  {0x0F, 0x84, 0xB6, 0x00, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // NOTE: Interior throwable lockout & CActionCondition throw gates (0x00FBAB18, 0x03B16778, 0x038CF671, 0x036FE969..0x00D2E357)
    // live in g_throwable_held_patches below so they NEVER alter indoor unarmed/melee CActionFinder evaluation or R3/MMB gun aim!
    // NOTE: 0x020409A2 (aim-throw 'outdoors' condition) is now handled per-player by the 0x04EDD090 detour in ihack.cpp
    // (only while the local player holds a throwable), so it is no longer patched for every ped.
    // Story-character gun dismemberment & gore unlocks (archetype +0x100A/+0x101, friendly group 0x00C60F00, outfit NoGore tags, & task 7 mesh gate)
    {0x026CFC9A, 6,  {0x0F, 0x84, 0xFF, 0x09, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x026CFD5A, 2,  {0x74, 0x0D},                               2, {0xEB, 0x0D}, nullptr, {}},
    {0x026CFE5A, 6,  {0x0F, 0x85, 0x3F, 0x08, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x026CFE8C, 6,  {0x0F, 0x84, 0x0D, 0x08, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x026D5F83, 2,  {0x75, 0x3F},                               2, {0x90, 0x90}, nullptr, {}},
    {0x026D5F8D, 2,  {0x75, 0x35},                               2, {0x90, 0x90}, nullptr, {}},
    {0x026D5F9F, 6,  {0x0F, 0x85, 0xB9, 0x00, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x026D610D, 6,  {0x0F, 0x85, 0x51, 0x01, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x033A97CC, 6,  {0x41, 0x83, 0xFE, 0x0C, 0x74, 0x34},       6, {0xE9, 0x68, 0x02, 0x00, 0x00, 0x90}, nullptr, {}},
    {0x01C2BB4F, 6,  {0x0F, 0x85, 0xD5, 0x00, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // Interior/zone NoGore flag (0x04F68BD0 flag 2) aborting gun dismemberment inside motels, shops & safehouses
    {0x026CFF0E, 6,  {0x0F, 0x85, 0x8B, 0x07, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // Story task clamping CHealthData max state to 0 (0x02B840F0 edx=0) so first shots / headshots never progress to incap/death
    {0x04682679, 5,  {0xE9, 0x72, 0x1A, 0x50, 0xFE},             5, {0xC3, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    // CHealthData init: story-character config [+0xCB]==1 calls 0x04BBC750(r8b=1) -> max health state 1 (knockdown-only) + lock.
    // Skipping it lets the first hit incapacitate/kill natively and avoids a later unlock that aborts the hacked-phone task.
    {0x0151A490, 5,  {0xE8, 0xBB, 0x22, 0x6A, 0x03},             5, {0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
};

// Club/interior forced-holster blockers (enabled only inside interiors when not in melee/disarm combat)
BytePatchEntry g_interior_holster_patches[] = {
    {0x04AB6BB0, 6,  {0x48, 0x83, 0xEC, 0x28, 0x89, 0xD0},       1, {0xC3}, nullptr, {}},
    {0x04AA4502, 5,  {0x80, 0xE1, 0xDF, 0x08, 0xD9},             5, {0x80, 0xC9, 0x20, 0x90, 0x90}, nullptr, {}},
    {0x04AB610C, 2,  {0x89, 0xCB},                               2, {0xB3, 0x01}, nullptr, {}},
    {0x04ABD990, 7,  {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x50}, 1, {0xC3}, nullptr, {}},
};

// Direct 0x0014CA20(0x6FB18363) interior throwable lockout/forced-holster gates & CActionCondition indoor throw gates.
// Enabled ONLY while the local player actively holds a throwable: keeping them off when unarmed/melee/armed-with-gun
// preserves 100% native indoor melee CActionFinder/obstruction/grapple selection AND native R3/MMB first-person gun aim.
BytePatchEntry g_throwable_held_patches[] = {
    {0x00FBAB18, 2,  {0x75, 0x0A},                               2, {0x90, 0x90}, nullptr, {}},
    {0x03B16778, 2,  {0x74, 0x3C},                               2, {0xEB, 0x3C}, nullptr, {}},
    {0x038CF671, 6,  {0x89, 0xC6, 0x40, 0x80, 0xF6, 0x01},       6, {0x40, 0xB6, 0x01, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x036FE969, 6,  {0x0F, 0x85, 0xB1, 0xFE, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x036FEACA, 6,  {0x0F, 0x85, 0x50, 0xFD, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x02040D30, 2,  {0x75, 0x45},                               2, {0x90, 0x90}, nullptr, {}},
    {0x036AC89D, 2,  {0x75, 0x1D},                               2, {0x90, 0x90}, nullptr, {}},
    {0x036FD527, 6,  {0x0F, 0x85, 0x70, 0x03, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x036EFEA7, 6,  {0x0F, 0x85, 0xE3, 0x04, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x036EDCAC, 6,  {0x0F, 0x85, 0xE0, 0x02, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
};

// Remote sticky-bomb detonator CActionCondition gates inside 0x00D2E000 (calls CanLocalRemoteTrigger at 0x00D2E040).
// Kept active whenever the player holds a throwable OR has a planted sticky bomb in a SafeZone (even after holstering
// or switching to a gun/unarmed!) while staying off otherwise so unarmed melee & R3 gun aim remain 100% native.
BytePatchEntry g_planted_sticky_patches[] = {
    {0x00D2E452, 6,  {0x0F, 0x84, 0x27, 0x01, 0x00, 0x00},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
    {0x00D2E357, 6,  {0x0F, 0x84, 0xEF, 0xFD, 0xFF, 0xFF},       6, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, {}},
};

enum : uint32_t { kSzGrpCore = 1u, kSzGrpTarget = 2u, kSzGrpStory = 4u, kSzGrpDamage = 8u, kSzGrpAll = 15u };

uint32_t safezone_patch_group(uintptr_t rva) {
    switch (rva) {
        case 0x03AFAD42: case 0x01A26EFE: case 0x040BB532: case 0x040BB5C3: case 0x040BB5EA: case 0x040BC288:
        case 0x00577710: case 0x01FEDA50: case 0x01287B14: case 0x0103B570: case 0x040F7920: case 0x00D1BB00:
        case 0x0103B3DB: case 0x0103D1A1: case 0x0103D1AD: case 0x0103D3D9: case 0x0103D514:
        case 0x0103D5AF: case 0x0103D5B8: case 0x0103D5D0: case 0x0103D5D9:
        case 0x02FF8153: case 0x02FF8160: case 0x02FF816D: case 0x02FF817A: case 0x02FF819A:
            return kSzGrpTarget;
        case 0x02FF7803: case 0x02FF7878: case 0x02FF7A4E: case 0x02FF7C87:
        case 0x0103B3BB:
        case 0x040C75A0: case 0x036B837A: case 0x036B83C9: case 0x036B847B:
        case 0x05B2B7CD: case 0x05B2B806: case 0x05B2B815: case 0x05B2B821: case 0x05B2B82D:
        case 0x0103D272: case 0x0103D354: case 0x056C5EFD: case 0x040C6C29: case 0x040C6E3B:
        case 0x04F8BE30: case 0x00D1C4FD: case 0x00D1C50F: case 0x027F24A2: case 0x00BBB2C1:
        case 0x00450900: case 0x004509F0: case 0x01ABD024: case 0x01ABD030:
        case 0x004E94B0: case 0x036F9A80: case 0x03628240: case 0x00D1B470: case 0x04334570:
        case 0x011FFB10: case 0x059B4750: case 0x03705599: case 0x036FE8D1: case 0x036FE8E1: case 0x036FE8EB:
        case 0x040BA4D7: case 0x040BA4E0:
        case 0x043333D2: case 0x0433347C: case 0x043345E0: case 0x0433ABB8: case 0x0433AC62:
        case 0x02DAC332: case 0x02DAC3E4:
        case 0x01C1D7C0: case 0x00F5C2D9: case 0x00F5C30B: case 0x00F5C388: case 0x00F5C3BA: case 0x050AA88F:
        case 0x026DA017: case 0x01B975C1: case 0x01C084F4:
        case 0x026CFC9A: case 0x026CFD5A: case 0x026CFE5A: case 0x026CFE8C:
        case 0x026D5F83: case 0x026D5F8D: case 0x026D5F9F: case 0x026D610D: case 0x033A97CC: case 0x01C2BB4F:
        case 0x026CFF0E: case 0x04682679: case 0x0151A490:
            return kSzGrpStory;
        case 0x05E09E90: case 0x01C1FE64: case 0x01C1FE71: case 0x01C17EEC: case 0x036FEA3E:
        case 0x01C06024: case 0x01C0605B: case 0x01C0606D: case 0x01C06073:
        case 0x01C06082: case 0x01C06094: case 0x01C060D9: case 0x01C0615B: case 0x01C06175: case 0x01C06191: case 0x01C061E7:
        case 0x04BDFCF6: case 0x04BDFCFF: case 0x04BDFD27:
            return kSzGrpDamage;
        default:
            return kSzGrpCore;
    }
}

uint32_t sz_diag_disabled_mask(int m) {
    switch (m) {
        case 1: return kSzGrpAll;
        case 4: return kSzGrpTarget;
        case 5: return kSzGrpStory;
        case 6: return kSzGrpDamage;
        case 7: return kSzGrpCore;
        default: return 0u;
    }
}

bool apply_entry(uint8_t* base, BytePatchEntry& p) {
    if (p.applied_addr) return true;
    uint8_t* tgt = base + p.rva;
    const size_t n = (std::max)(p.expected_len, p.patch_len);
    if (!readable_mem(reinterpret_cast<uintptr_t>(tgt), n)) return false;
    if (std::memcmp(tgt, p.expected, p.expected_len) != 0) return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(tgt, n, PAGE_EXECUTE_READWRITE, &old_prot)) return false;
    std::memcpy(p.saved, tgt, p.patch_len);
    std::memcpy(tgt, p.patch, p.patch_len);
    FlushInstructionCache(GetCurrentProcess(), tgt, n);
    DWORD ign = 0;
    VirtualProtect(tgt, n, old_prot, &ign);
    p.applied_addr = tgt;
    return true;
}

void restore_entry(BytePatchEntry& p) {
    if (!p.applied_addr) return;
    hooks::write_code_bytes(p.applied_addr, p.saved, p.patch_len);
    p.applied_addr = nullptr;
}

struct GorePatchSite {
    uintptr_t rva;
    uint8_t   len;
    uint8_t   exp[8];
    uint8_t   pat[8];
    uint8_t*  addr;
    DWORD     old_prot;
    bool      on;
};

GorePatchSite g_gore_sites[] = {
    {0x04BE8618, 6, {0x41, 0xB8, 0x19, 0xDE, 0x33, 0x81}, {0x41, 0xB8, 0x19, 0xDE, 0x33, 0x81}, nullptr, 0, false},
    {0x026CF47E, 6, {0x41, 0xB8, 0x77, 0x3E, 0xC5, 0x34}, {0x41, 0xB8, 0x77, 0x3E, 0xC5, 0x34}, nullptr, 0, false},
    {0x04BE8712, 2, {0x74, 0x1B}, {0xEB, 0x1B}, nullptr, 0, false},
    {0x026D5F20, 8, {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57}, {0x66, 0xC7, 0x01, 0x00, 0x00, 0x31, 0xC0, 0xC3}, nullptr, 0, false},
    {0x026D6118, 6, {0x0F, 0x82, 0x33, 0x01, 0x00, 0x00}, {0xE9, 0x34, 0x01, 0x00, 0x00, 0x90}, nullptr, 0, false},
    {0x026D625A, 8, {0xF6, 0x40, 0x52, 0x04, 0x40, 0x0F, 0x94, 0xC7}, {0x40, 0xB7, 0x01, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, 0, false},
    {0x026D429A, 2, {0x7D, 0x05}, {0xEB, 0x1A}, nullptr, 0, false},
    {0x026D29B7, 2, {0x7D, 0x18}, {0xEB, 0x18}, nullptr, 0, false},
    {0x026D421A, 7, {0x41, 0x83, 0x7D, 0x00, 0x00, 0x79, 0x1D}, {0x66, 0xC7, 0x06, 0x02, 0x00, 0xEB, 0x24}, nullptr, 0, false},
    {0x026D32A0, 6, {0x0F, 0x84, 0xA1, 0x04, 0x00, 0x00}, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, 0, false},
    {0x026D32B3, 6, {0x0F, 0x85, 0x8E, 0x04, 0x00, 0x00}, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, 0, false},
    {0x026D46D9, 6, {0x0F, 0x85, 0x91, 0x00, 0x00, 0x00}, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr, 0, false},
    {0x026D46EE, 6, {0x0F, 0x88, 0xE6, 0x01, 0x00, 0x00}, {0xE9, 0xE7, 0x01, 0x00, 0x00, 0x90}, nullptr, 0, false},
};
constexpr size_t kGoreSiteCount = sizeof(g_gore_sites) / sizeof(g_gore_sites[0]);
bool      g_gore_window_on = false;
ULONGLONG g_gore_window_until_ms = 0;

struct HandPatchSite { uintptr_t rva; uint8_t exp[7]; uint8_t pat[7]; uint8_t* addr; };
HandPatchSite g_hand_sites[] = {
    {rva::ped_phone::kPhoneHandReadSiteA, {0x41, 0x8A, 0x9D, 0x44, 0x01, 0x00, 0x00}, {0x30, 0xDB, 0x90, 0x90, 0x90, 0x90, 0x90}, nullptr},
    {rva::ped_phone::kPhoneHandReadSiteB, {0x45, 0x8A, 0x85, 0x44, 0x01, 0x00, 0x00}, {0x45, 0x30, 0xC0, 0x90, 0x90, 0x90, 0x90}, nullptr},
};
bool g_hand_patch_on = false;

} // namespace

void set_interior_holster_patches_enabled(bool enable) {
    static bool s_enabled = false;
    if (enable == s_enabled) return;
    if (enable) {
        uint8_t* base = game_base();
        if (!base) return;
        for (auto& p : g_interior_holster_patches) apply_entry(base, p);
        s_enabled = true;
    } else {
        for (auto& p : g_interior_holster_patches) restore_entry(p);
        s_enabled = false;
    }
}

// Hold-D-Pad-Down Expanded Radar / waypoint MARKERS cursor needs the game's own weapon-fire restriction (key
// 0xA69693E6) and crosshair/targeting raycasts. Bisected (Ctrl+F8 modes 45/52/53): these story-combat patches hide the
// waypoint selection crosshair, so they are reverted to vanilla bytes while that HUD is open (no gun use is possible
// there anyway) and re-applied when it closes.
void set_waypoint_hud_suspend(bool suspend) {
    static bool s_suspended = false;
    if (suspend == s_suspended) return;
    static constexpr uintptr_t kWaypointHudRvas[] = {
        0x00BBB2C1, 0x043333D2, 0x0433347C, 0x043345E0, 0x0433ABB8, 0x0433AC62, 0x02DAC332, 0x02DAC3E4, 0x01C1D7C0,
        0x00F5C2D9, 0x00F5C30B, 0x00F5C388, 0x00F5C3BA, 0x050AA88F, 0x00450900, 0x004509F0, 0x01ABD024, 0x01ABD030,
    };
    uint8_t* base = game_base();
    if (!base) return;
    for (auto& p : g_safezone_patches) {
        bool match = false;
        for (uintptr_t r : kWaypointHudRvas) {
            if (p.rva == r) { match = true; break; }
        }
        if (!match) continue;
        if (suspend) restore_entry(p);
        else apply_entry(base, p);
    }
    s_suspended = suspend;
}

void set_throwable_held_patches_enabled(bool enable) {
    static bool s_enabled = false;
    if (enable == s_enabled) return;
    if (enable) {
        uint8_t* base = game_base();
        if (!base) return;
        for (auto& p : g_throwable_held_patches) apply_entry(base, p);
        s_enabled = true;
    } else {
        for (auto& p : g_throwable_held_patches) restore_entry(p);
        s_enabled = false;
    }
}

void set_planted_sticky_patches_enabled(bool enable) {
    static bool s_enabled = false;
    if (enable == s_enabled) return;
    if (enable) {
        uint8_t* base = game_base();
        if (!base) return;
        for (auto& p : g_planted_sticky_patches) apply_entry(base, p);
        s_enabled = true;
    } else {
        for (auto& p : g_planted_sticky_patches) restore_entry(p);
        s_enabled = false;
    }
}

void install_safezone_patches(LogFn log) {
    uint8_t* base = game_base();
    if (!base) return;
    int applied = 0;
    for (auto& p : g_safezone_patches) {
        if (apply_entry(base, p)) {
            ++applied;
        } else if (log) {
            log("ihack: SafeZone patch skipped at RVA 0x%08llX (bytes modified externally)",
                static_cast<unsigned long long>(p.rva));
        }
    }
    if (log) {
        log("ihack: SafeZone unlock patches active (%d/%zu)", applied, sizeof(g_safezone_patches) / sizeof(g_safezone_patches[0]));
    }
}

void uninstall_safezone_patches() {
    set_right_hand_phone_patch(false);
    set_outfit_no_gore_tag_bypass(false, nullptr);
    gore_window_close();
    set_interior_holster_patches_enabled(false);
    set_throwable_held_patches_enabled(false);
    set_planted_sticky_patches_enabled(false);
    for (auto& p : g_safezone_patches) restore_entry(p);
}

const char* safezone_diag_mode_name(int m) {
    switch (m) {
        case 1:  return "EVERYTHING OFF (all patches + hooks + scrubs)";
        case 2:  return "Weapon/control hooks OFF only";
        case 3:  return "Live player SafeZone scrub OFF only";
        case 4:  return "Targeting/lock-on patch group OFF";
        case 5:  return "Story-character patch group OFF";
        case 6:  return "Damage/mortality patch group OFF";
        case 7:  return "SafeZone core patch group OFF";
        case 8:  return "ALL static patches OFF (hooks + scrub ON)";
        case 9:  return "SafeZone/AI-calm hooks OFF only";
        case 10: return "Core chunk A OFF";
        case 11: return "Core chunk B OFF";
        case 12: return "Core chunk C OFF";
        case 13: return "Core chunk D OFF";
        case 14: return "Core chunk E OFF";
        case 15: return "Core chunk F OFF";
        case 16: return "Core chunk G OFF";
        case 17: return "Core chunk H OFF";
        case 18: case 19: case 20: case 21: case 22: case 23: case 24: case 25: case 26:
                 return "Single chunk-G patch OFF (see log)";
        case 27: return "Hooks + scrubs OFF, all patches ON";
        case 28: return "All patches OFF + weapon/control hooks OFF";
        case 29: return "All patches OFF + live scrub OFF";
        case 30: return "All patches OFF + SafeZone/AI hooks OFF";
        case 31: return "Mode 27 + targeting patches OFF";
        case 32: return "Mode 27 + story patches OFF";
        case 33: return "Mode 27 + damage patches OFF";
        case 34: return "Mode 27 + core patches OFF";
        case 35: return "Story patches OFF + player scrub OFF";
        case 36: return "Story patches OFF + story-ped pool scrub OFF";
        case 37: case 38: case 39: case 40: case 41: case 42: case 43: case 44:
                 return "Both scrubs OFF + one story chunk OFF (see log)";
        case 45: return "Story patches OFF + pool scrub part A (restriction mgr) OFF";
        case 46: return "Story patches OFF + pool scrub part B (player pers flag) OFF";
        case 47: return "Story patches OFF + pool scrub part C (per-ped scrub) OFF";
        case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55:
                 return "Pool scrub OFF + story OFF except ONE chunk ON (see log)";
        default: return "Normal (all ON)";
    }
}

void apply_safezone_diag_mode(int mode, LogFn log) {
    uint8_t* base = game_base();
    if (!base) return;
    uint32_t off_mask = sz_diag_disabled_mask(mode);
    if (mode == 8 || mode == 28 || mode == 29 || mode == 30) off_mask = kSzGrpAll;
    if (mode == 31) off_mask = kSzGrpTarget;
    if (mode == 32) off_mask = kSzGrpStory;
    if (mode == 33) off_mask = kSzGrpDamage;
    if (mode == 34) off_mask = kSzGrpCore;
    if (mode == 35 || mode == 36 || (mode >= 45 && mode <= 47)) off_mask = kSzGrpStory;
    // Core sub-chunks (modes 10..17): split the core group into 8 contiguous chunks in table order.
    int core_total = 0, story_total = 0;
    for (auto& p : g_safezone_patches) {
        if (safezone_patch_group(p.rva) == kSzGrpCore) ++core_total;
        if (safezone_patch_group(p.rva) == kSzGrpStory) ++story_total;
    }
    const int story_chunk = (story_total + 7) / 8;
    const int want_story_chunk = (mode >= 37 && mode <= 44) ? (mode - 37) : -1;
    int story_idx = 0;
    const int chunk = (core_total + 7) / 8;
    const int want_chunk = (mode >= 10 && mode <= 17) ? (mode - 10) : -1;
    const int want_single = (mode >= 18 && mode <= 26) ? (6 * chunk + (mode - 18)) : -1;
    int on = 0, off = 0, core_idx = 0;
    char rvas[640] = {};
    for (auto& p : g_safezone_patches) {
        const uint32_t grp = safezone_patch_group(p.rva);
        bool want_off = (grp & off_mask) != 0;
        if (grp == kSzGrpCore) {
            if (want_chunk >= 0 && chunk > 0 && (core_idx / chunk) == want_chunk) want_off = true;
            if (want_single >= 0 && core_idx == want_single) want_off = true;
            ++core_idx;
        }
        if (grp == kSzGrpStory) {
            if (want_story_chunk >= 0 && story_chunk > 0 && (story_idx / story_chunk) == want_story_chunk) want_off = true;
            if (mode >= 48 && mode <= 55) {
                // Inverse: every story patch OFF except chunk (mode - 48), which stays ON.
                want_off = !(story_chunk > 0 && (story_idx / story_chunk) == (mode - 48));
                if (!want_off) {
                    char one[16];
                    std::snprintf(one, sizeof(one), " %08llX", static_cast<unsigned long long>(p.rva));
                    std::strncat(rvas, one, sizeof(rvas) - std::strlen(rvas) - 1);
                }
            }
            ++story_idx;
        }
        if (want_off) {
            restore_entry(p);
            ++off;
            if (want_chunk >= 0 || want_single >= 0 || want_story_chunk >= 0) {
                char one[16];
                std::snprintf(one, sizeof(one), " %08llX", static_cast<unsigned long long>(p.rva));
                std::strncat(rvas, one, sizeof(rvas) - std::strlen(rvas) - 1);
            }
        } else {
            if (apply_entry(base, p)) ++on;
        }
    }
    if (mode == 1 || mode == 27 || (mode >= 31 && mode <= 34)) set_interior_holster_patches_enabled(false);
    if (log) log("ihack: DIAG mode %d: %s (patches on=%d off=%d)%s%s", mode, safezone_diag_mode_name(mode), on, off,
                 rvas[0] ? " rvas:" : "", rvas);
}

bool gore_window_open(uint32_t upper_bone_hash, ULONGLONG now_ms, ULONGLONG dur_ms) {
    const uintptr_t base = game_base_addr();
    if (!base) return false;
    if (!g_gore_window_on) {
        for (auto& s : g_gore_sites) {
            uint8_t* a = reinterpret_cast<uint8_t*>(base + s.rva);
            if (!readable_mem(reinterpret_cast<uintptr_t>(a), s.len) || std::memcmp(a, s.exp, s.len) != 0) return false;
        }
        for (auto& s : g_gore_sites) {
            s.addr = reinterpret_cast<uint8_t*>(base + s.rva);
            if (!VirtualProtect(s.addr, s.len, PAGE_EXECUTE_READWRITE, &s.old_prot)) {
                g_gore_window_on = true;
                gore_window_close();
                return false;
            }
            s.on = true;
        }
        g_gore_window_on = true;
    }
    for (size_t i = 0; i < kGoreSiteCount; ++i) {
        auto& s = g_gore_sites[i];
        std::memcpy(s.addr, s.pat, s.len);
        if (i <= 1) std::memcpy(s.addr + 2, &upper_bone_hash, 4);
        FlushInstructionCache(GetCurrentProcess(), s.addr, s.len);
    }
    g_gore_window_until_ms = now_ms + dur_ms;
    return true;
}

void gore_window_close(LogFn log, const LONG gore_counts[3], const LONG gore_bcounts[3]) {
    if (!g_gore_window_on) return;
    for (size_t i = kGoreSiteCount; i-- > 0;) {
        auto& s = g_gore_sites[i];
        if (!s.on || !s.addr) continue;
        std::memcpy(s.addr, s.exp, s.len);
        FlushInstructionCache(GetCurrentProcess(), s.addr, s.len);
        DWORD ign = 0;
        VirtualProtect(s.addr, s.len, s.old_prot, &ign);
        s.on = false;
    }
    g_gore_window_on = false;
    if (log && gore_counts && gore_bcounts) {
        log("ihack: gore window closed: pipeline calls during window 4660=%ld AmputateJoint=%ld AmputateMesh=%ld | mesh paths async=%ld direct=%ld hide_applied=%ld",
            gore_counts[0], gore_counts[1], gore_counts[2],
            gore_bcounts[0], gore_bcounts[1], gore_bcounts[2]);
    }
}

bool is_gore_window_open() { return g_gore_window_on; }
bool gore_window_expired(ULONGLONG now_ms) { return g_gore_window_on && now_ms >= g_gore_window_until_ms; }

bool set_outfit_no_gore_tag_bypass(bool enable, DWORD* saved_prot_inout) {
    // 0x033A97CC is permanently active in g_safezone_patches[] for limb dismemberment; also scoped-bypass 0x033A9110
    // (6B jne 0x033A93C2 gating head decapitation on tag 0x378AD10C / no_gore_head 0x2F9EEF6E) during apply_gore_req.
    if (saved_prot_inout) *saved_prot_inout = PAGE_EXECUTE_READ;
    static uint8_t* s_head_gate_addr = nullptr;
    static constexpr uint8_t kExpHeadGate[6] = {0x0F, 0x85, 0xAC, 0x02, 0x00, 0x00};
    static constexpr uint8_t kNopHeadGate[6] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    if (enable) {
        if (!s_head_gate_addr) {
            const uintptr_t base = game_base_addr();
            if (base != 0) {
                uint8_t* a = reinterpret_cast<uint8_t*>(base + rva::gore::kGoreHeadTagGateSite);
                if (readable_mem(reinterpret_cast<uintptr_t>(a), 6) && std::memcmp(a, kExpHeadGate, 6) == 0) {
                    if (hooks::write_code_bytes(a, kNopHeadGate, 6)) {
                        s_head_gate_addr = a;
                    }
                }
            }
        }
    } else if (s_head_gate_addr) {
        hooks::write_code_bytes(s_head_gate_addr, kExpHeadGate, 6);
        s_head_gate_addr = nullptr;
    }
    return true;
}

void set_right_hand_phone_patch(bool on) {
    if (on == g_hand_patch_on) return;
    if (on) {
        const uintptr_t base = game_base_addr();
        if (!base) return;
        for (auto& s : g_hand_sites) {
            uint8_t* a = reinterpret_cast<uint8_t*>(base + s.rva);
            if (!readable_mem(reinterpret_cast<uintptr_t>(a), 7) || std::memcmp(a, s.exp, 7) != 0) return;
        }
        for (auto& s : g_hand_sites) {
            uint8_t* a = reinterpret_cast<uint8_t*>(base + s.rva);
            if (hooks::write_code_bytes(a, s.pat, 7)) s.addr = a;
        }
        g_hand_patch_on = true;
    } else {
        for (auto& s : g_hand_sites) {
            if (!s.addr) continue;
            hooks::write_code_bytes(s.addr, s.exp, 7);
            s.addr = nullptr;
        }
        g_hand_patch_on = false;
    }
}

} // namespace patches

namespace ipc {

// Channels 0..6 interface with the current VODKA/LARP runner's phone overlay binary (vodka.exe).
const wchar_t* shm_name(ShmChannel ch) {
    switch (ch) {
        case ShmChannel::Bridge:     return L"Local\x5c\x46ruit\x42\x61sket_Bridge";
        case ShmChannel::Input:      return L"Local\x5c\x46ruit\x42\x61sket_Input";
        case ShmChannel::Artist:     return L"Local\x5c\x46ruit\x42\x61sket_Artist";
        case ShmChannel::WpList:     return L"Local\x5c\x46ruit\x42\x61sket_WpList";
        case ShmChannel::Wp:         return L"Local\x5c\x46ruit\x42\x61sket_Wp";
        case ShmChannel::Logo:       return L"Local\x5c\x46ruit\x42\x61sket_Logo";
        case ShmChannel::Art:        return L"Local\x5c\x46ruit\x42\x61sket_Art";
        default:                     return L"Local\\iMedia_Bridge";
    }
}

} // namespace ipc

} // namespace fm::adapter
