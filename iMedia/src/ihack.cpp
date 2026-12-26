#include "ihack.hpp"

#include "main.h"
#include <mmsystem.h>
#include "natives.h"

#ifdef near
#undef near
#endif
#ifdef far
#undef far
#endif

#include "game_audio.hpp"
#include "game_adapter.hpp"
#include "radio_objects.hpp"
#include "rbf_phone.hpp"
#include "song_hook.hpp"
#include "wheel_inject.hpp"
#include "wheel_probe.hpp"
#include "world_mix.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <string>
#include <utility>
#include <vector>

namespace fm {
void text_hook_set_ihack_prompt(const char* text);
void game_audio_set_ihack_venue_hijacked(bool on);
namespace {

constexpr uint16_t kPadDpadUp    = 0x0001u;
constexpr uint16_t kPadDpadRight = 0x0008u;
constexpr uint16_t kPadRb        = 0x0200u;
constexpr uint16_t kPadB         = 0x2000u;
constexpr uint16_t kPadX         = 0x4000u;
constexpr uint16_t kPadY         = 0x8000u;

constexpr float kScanRadiusM        = 26.0f;
constexpr float kRadioPropRadiusM   = 26.0f;
constexpr float kElecOutdoorRadiusM = 14.0f;
constexpr float kElecIndoorRadiusM  = 11.5f;
constexpr float kPedPhoneRadiusM    = 12.0f;
constexpr float kVehRadiusM         = 19.0f;
constexpr float kHackDurationS    = 0.65f;
constexpr float kUnhackDurationS  = 0.40f;
constexpr ULONGLONG kDblTapMs     = 380ULL;
std::atomic<uint32_t> g_detonation_sec{5}; // Configurable 5..10s in native Settings app
std::atomic<uint32_t> g_phone_blast_type{0}; // 0 = Heavy (scale 0.85), 1 = Compact (scale 0.16)
std::atomic<bool>     g_virus_mode{false}; // Configurable ON/OFF in native Settings app (iHack Virus Mode)
// The game crSkeletonData uses 32-bit JOAAT hashes of lowercase bone names (not legacy 16-bit ELF tags!)
constexpr int   kBonePhRHand      = static_cast<int>(0x81D2D8BEu); // joaat("ph_r_hand")
constexpr int   kBoneSkelRHand    = static_cast<int>(0xB35ABA83u); // joaat("skel_r_hand")
constexpr int   kBoneIkRHand      = static_cast<int>(0x04666F78u); // joaat("ik_r_hand")
constexpr int   kBoneSkelRForearm = static_cast<int>(0xB409B89Du); // joaat("skel_r_forearm")
constexpr int   kBoneSkelHead     = static_cast<int>(0x34C53E77u); // joaat("skel_head")
constexpr int   kBoneSkelSpine3   = static_cast<int>(0x2B3FA955u); // joaat("skel_spine3")
constexpr int   kBoneSkelSpine2   = static_cast<int>(0xF242374Fu); // joaat("skel_spine2")
constexpr uint32_t  kIHackOwnerId      = 0x69486163u; // 'iHac'
constexpr float     kDisconnectRadiusM = 76.2f; // 250 feet
constexpr Hash      kInputCoverHash    = 0xDE794E3Eu; // RB on controller, Q on keyboard

IHackLogFn g_log = nullptr;
std::wstring g_mod_dir;
int g_tex_music = -1;
int g_tex_hacked = -1;
int g_tex_ihack_logo = -1;
int g_tex_overload = -1;
int g_tex_phone = -1;
int g_tex_phone_armed = -1;
int g_tex_btn_x = -1;
int g_tex_btn_r = -1;
bool g_tex_tried = false;

std::atomic<bool> g_active{false};
std::atomic<int>  g_prompt_mode{0}; // 0=scan, 1=hijack, 2=restore
std::atomic<ULONGLONG> g_activated_ms{0};
ULONGLONG g_applist_ready_ms = 0;
ULONGLONG g_last_close_enforce_ms = 0;
bool g_pending_waink = false;
std::atomic<bool> g_pending_waink_flag{false};
std::atomic<ULONGLONG> g_quick_launch_armed_until_ms{0};
int  g_pending_phone_frames = 0;
ULONGLONG g_pending_waink_t0 = 0;
ULONGLONG g_pending_waink_retry_ms = 0;
std::atomic<ULONGLONG> g_hold_up_until_ms{0};
bool g_reset_exit_keys = false;

inline void set_pending_waink(bool v) {
    g_pending_waink = v;
    g_pending_waink_flag.store(v, std::memory_order_release);
}

// Prompt hooks (suppress native WAiNK IT hold/prompt and drive our own native HACK AUDIO prompt)
using PromptSetTextFn = void(__fastcall*)(void* prompt, const char* text);
using PromptHoldDoneFn = uint8_t(__fastcall*)(int prompt_id);
using PromptSetVisFn   = void(__fastcall*)(int prompt_id, uint8_t visible);
PromptSetTextFn  g_orig_prompt_set_text = nullptr;
PromptHoldDoneFn g_orig_prompt_hold_done = nullptr;
PromptSetVisFn   g_orig_prompt_set_vis = nullptr;
using DisableCtrlFn    = void(__fastcall*)(int pad_idx, uint32_t action_hash, uint8_t disable_rel);
using DisableAllCtrlFn = void(__fastcall*)(int pad_idx);
using SuppressStareFn  = uint8_t(__fastcall*)();
using FindSzVolBitFn   = void*(__fastcall*)(const float* world_pos4, uint32_t bit);
using QuerySzVolBitFn  = uint8_t(__fastcall*)(const float* world_pos4, uint32_t bit);
using IsSzBitRestrAFn  = uint8_t(__fastcall*)(const void* sec_pos16, uint32_t ent_rec_id, uint32_t bit);
using IsAgitSuppBySzFn = uint8_t(__fastcall*)(const void* c_ped);
using CanUseIntWeapTagFn = uint8_t(__fastcall*)(const void* c_ped, uint32_t tag_hash);
std::atomic<bool> g_holding_throwable_flag{false};
std::atomic<bool> g_has_planted_sticky_flag{false};
std::atomic<uint32_t> g_throwable_equip_gen{0};
std::atomic<int> g_player_interior_id{0};
std::atomic<bool> g_switch_ui_flag{false};
std::atomic<bool> g_dpad_down_hud_flag{false};
std::atomic<bool> g_in_safezone_weap_ctrl_zone{false};
// Live in-game bisection (Ctrl+F8 cycles): 0 normal, 1 everything off, 2 weapon/control hooks off, 3 live ECS scrub off,
// 4 targeting/focus patches off, 5 story patches off, 6 damage patches off, 7 SafeZone core patches off.
std::atomic<int> g_diag_mode{0};
// Pool-scrub sub-parts that can be switched off by diag modes 45..47 (and all of them by 36..44).
std::atomic<bool> g_diag_skip_pool_rmgr{false};   // weapon-restriction mgr 0xA69693E6 entry zeroing
std::atomic<bool> g_diag_skip_pool_pers{false};   // local player PersComp +0x25 &= ~2
std::atomic<bool> g_diag_skip_pool_peds{false};   // per-ped story protection scrub + dead story cleanup
std::atomic<bool> g_sticky_recent_flag{false};
std::atomic<bool> g_waypoint_hud_flag{false};
std::atomic<bool> g_game_paused_flag{false};       // game timer stalled or audNorthAudioEngine paused (pause menu / pause map open)
std::atomic<bool> g_player_in_sz_vol_flag{false};  // local player is genuinely inside a SafeZone volume (restores club audio/PadHaptics scene 0xAB0410F1)
std::atomic<bool> g_planted_sticky_native{false};  // local player's sticky bomb projectile exists (script-thread native query)
inline bool diag_mode_is_combo27(int m) { return m == 1 || m == 27 || (m >= 31 && m <= 34); }
inline bool diag_bypass_all() {
    const int m = g_diag_mode.load(std::memory_order_relaxed);
    return diag_mode_is_combo27(m) || m == 9 || m == 30;
}
inline bool diag_bypass_ctrl_hooks() {
    const int m = g_diag_mode.load(std::memory_order_relaxed);
    return diag_mode_is_combo27(m) || m == 2 || m == 28;
}
using ThrowEquippedEvalFn = uint32_t(__fastcall*)(void* self, void* ctx);
using ThrowAimEvalFn = uint32_t(__fastcall*)(void* ctx);
using PedOutdoorsFn = uint8_t(__fastcall*)(const void* ped, uint8_t a, uint8_t b);
PedOutdoorsFn g_orig_ped_outdoors = nullptr;
uint8_t* g_ped_outdoors_target = nullptr;
uint8_t g_ped_outdoors_saved[8] = {};
using PedInRestrictedZoneFn = uint8_t(__fastcall*)(const void* ped);
PedInRestrictedZoneFn g_orig_ped_restricted = nullptr;
uint8_t* g_ped_restricted_target = nullptr;
uint8_t g_ped_restricted_saved[8] = {};
using IsPedHoldingIndoorBanWeapFn = uint8_t(__fastcall*)(const void* ped);
IsPedHoldingIndoorBanWeapFn g_orig_holding_indoor_ban_weap = nullptr;
uint8_t* g_holding_indoor_ban_weap_target = nullptr;
uint8_t g_holding_indoor_ban_weap_saved[6] = {};
using CanLocalRemoteTriggerFn = uint8_t(__fastcall*)();
CanLocalRemoteTriggerFn g_orig_can_local_remote_trigger = nullptr;
uint8_t* g_can_local_remote_trigger_target = nullptr;
uint8_t g_can_local_remote_trigger_saved[5] = {};
using QuerySzAtPosFn = void*(__fastcall*)(const float* world_pos4, const void* filter12, uint32_t a3, void* out32);
QuerySzAtPosFn g_orig_query_sz_at_pos = nullptr;
uint8_t* g_query_sz_at_pos_target = nullptr;
uint8_t g_query_sz_at_pos_saved[10] = {};
using CanPedReactToBumpFn = uint8_t(__fastcall*)(const void* npc_ped, const void* collider_ent);
CanPedReactToBumpFn g_orig_can_ped_react_to_bump = nullptr;
uint8_t* g_can_ped_react_to_bump_target = nullptr;
uint8_t g_can_ped_react_to_bump_saved[6] = {};
using CanPedReactToBumpInnerFn = uint8_t(__fastcall*)(const void* target_ent, const void* instigator_ent);
CanPedReactToBumpInnerFn g_orig_can_ped_react_to_bump_inner = nullptr;
uint8_t* g_can_ped_react_to_bump_inner_target = nullptr;
uint8_t g_can_ped_react_to_bump_inner_saved[9] = {};
using CanPedAgitateInZoneFn = uint8_t(__fastcall*)(const void* c_ped);
CanPedAgitateInZoneFn g_orig_can_ped_agitate = nullptr;
uint8_t* g_can_ped_agitate_target = nullptr;
uint8_t g_can_ped_agitate_saved[7] = {};
using CanPedEscalateAgitationFn = uint8_t(__fastcall*)(const void* c_ped, uint32_t flags);
CanPedEscalateAgitationFn g_orig_can_ped_escalate_agitation = nullptr;
uint8_t* g_can_ped_escalate_agitation_target = nullptr;
uint8_t g_can_ped_escalate_agitation_saved[5] = {};
using IsBumpHostileInZoneFn = uint8_t(__fastcall*)(const void* bumped_ped, const void* bumper_ent);
IsBumpHostileInZoneFn g_orig_is_bump_hostile_in_zone = nullptr;
uint8_t* g_is_bump_hostile_in_zone_target = nullptr;
uint8_t g_is_bump_hostile_in_zone_saved[10] = {};
std::atomic<uint32_t> g_sticky_sz_tick_hits{0};
using CanPedAgitateOnVehBrushFn = uint8_t(__fastcall*)(const void* collider_ped, const void* veh_ent);
CanPedAgitateOnVehBrushFn g_orig_can_ped_agitate_veh_brush = nullptr;
uint8_t* g_can_ped_agitate_veh_brush_target = nullptr;
uint8_t g_can_ped_agitate_veh_brush_saved[7] = {};
using IsScopeBlockedByFocusFn = uint8_t(__fastcall*)(const uint8_t* sub10a8);
IsScopeBlockedByFocusFn g_orig_is_scope_blocked_by_focus = nullptr;
uint8_t* g_is_scope_blocked_target = nullptr;
uint8_t g_is_scope_blocked_saved[7] = {};
using PlayerInteractiveFocusUpdateFn = void(__fastcall*)(uint8_t* foc);
PlayerInteractiveFocusUpdateFn g_orig_interactive_focus_update = nullptr;
uint8_t* g_interactive_focus_update_target = nullptr;
uint8_t g_interactive_focus_update_saved[6] = {};
using PlayerAimControllerUpdateFn = void(__fastcall*)(uint8_t* sub10a8);
PlayerAimControllerUpdateFn g_orig_aim_controller_update = nullptr;
uint8_t* g_aim_controller_update_target = nullptr;
uint8_t g_aim_controller_update_saved[7] = {};
using PlayerAimControllerPostUpdateFn = void(__fastcall*)(uint8_t* sub10a8);
PlayerAimControllerPostUpdateFn g_orig_aim_controller_post_update = nullptr;
uint8_t* g_aim_controller_post_update_target = nullptr;
uint8_t g_aim_controller_post_update_saved[6] = {};
using EvalTargetExt12WeaponGateFn = uint32_t(__fastcall*)(const uint8_t* attacker_ped, const void* target_ent);
EvalTargetExt12WeaponGateFn g_orig_eval_target_ext12_weap_gate = nullptr;
uint8_t* g_eval_target_ext12_weap_gate_target = nullptr;
uint8_t g_eval_target_ext12_weap_gate_saved[8] = {};
using IsFriendlyOrStoryTargetGateFn = uint8_t(__fastcall*)(const uint8_t* attacker_ped, const void* target_ent, const void* weapon_obj, uint8_t use_targ);
IsFriendlyOrStoryTargetGateFn g_orig_is_friendly_story_target_gate = nullptr;
uint8_t* g_is_friendly_story_target_gate_target = nullptr;
uint8_t g_is_friendly_story_target_gate_saved[6] = {};
using EvalReticleTargetWeaponGateFn = uint32_t(__fastcall*)(const uint8_t* attacker_ped, const void* target_info, const void* weapon_obj);
EvalReticleTargetWeaponGateFn g_orig_eval_reticle_target_weap_gate = nullptr;
uint8_t* g_eval_reticle_target_weap_gate_target = nullptr;
uint8_t g_eval_reticle_target_weap_gate_saved[6] = {};
using IsLocalPlayerInSzAudioFn = uint8_t(__fastcall*)();
IsLocalPlayerInSzAudioFn g_orig_is_local_player_in_sz_audio = nullptr;
uint8_t* g_is_local_player_in_sz_audio_target = nullptr;
uint8_t g_is_local_player_in_sz_audio_saved[5] = {};
using CanShakePadFn = uint8_t(__fastcall*)(void* c_ctrl, const void* effect);
CanShakePadFn g_orig_can_shake_pad = nullptr;
uint8_t* g_can_shake_pad_target = nullptr;
uint8_t g_can_shake_pad_saved[6] = {};
using TickRumbleFn = void(__fastcall*)();
TickRumbleFn g_orig_tick_rumble = nullptr;
uint8_t* g_tick_rumble_target = nullptr;
uint8_t g_tick_rumble_saved[8] = {};
using TickPlayerPadRumbleFn = void(__fastcall*)(void* player_rumble);
TickPlayerPadRumbleFn g_orig_tick_player_pad_rumble = nullptr;
uint8_t* g_tick_player_pad_rumble_target = nullptr;
uint8_t g_tick_player_pad_rumble_saved[8] = {};
using IoPadUpdateFn = void(__fastcall*)(void* io_pad);
IoPadUpdateFn g_orig_iopad_update = nullptr;
uint8_t* g_iopad_update_target = nullptr;
uint8_t g_iopad_update_saved[8] = {};
bool local_ped_has_planted_sticky_seh();
ThrowEquippedEvalFn g_orig_throw_equipped_eval = nullptr;
ThrowAimEvalFn g_orig_throw_aim_eval = nullptr;
uint8_t* g_throw_equipped_eval_target = nullptr;
uint8_t* g_throw_aim_eval_target = nullptr;
uint8_t g_throw_equipped_eval_saved[7] = {};
uint8_t g_throw_aim_eval_saved[8] = {};
DisableCtrlFn    g_orig_disable_ctrl = nullptr;
DisableAllCtrlFn g_orig_disable_all_ctrl = nullptr;
SuppressStareFn  g_orig_suppress_stare = nullptr;
FindSzVolBitFn   g_orig_find_sz_vol_bit = nullptr;
QuerySzVolBitFn  g_orig_query_sz_vol_bit = nullptr;
IsSzBitRestrAFn  g_orig_is_sz_bit_restr_a = nullptr;
IsAgitSuppBySzFn g_orig_is_agit_supp_by_sz = nullptr;
CanUseIntWeapTagFn g_orig_can_use_int_weap_tag = nullptr;
uint8_t* g_prompt_target = nullptr;
uint8_t* g_hold_target = nullptr;
uint8_t* g_vis_target = nullptr;
uint8_t* g_disable_ctrl_target = nullptr;
uint8_t* g_disable_all_ctrl_target = nullptr;
uint8_t* g_suppress_stare_target = nullptr;
uint8_t* g_find_sz_vol_target = nullptr;
uint8_t* g_query_sz_vol_target = nullptr;
uint8_t* g_sz_bit_restr_a_target = nullptr;
uint8_t* g_agit_supp_by_sz_target = nullptr;
uint8_t* g_can_use_int_weap_tag_target = nullptr;
uint8_t* g_tackle_a_target = nullptr;
uint8_t* g_tackle_b_target = nullptr;
uint8_t* g_slot_query_guard_target = nullptr;
uint8_t* g_veh_dmg_guard_target = nullptr;
uint8_t* g_prompt_page = nullptr;
uint8_t g_prompt_saved[7] = {};
uint8_t g_hold_saved[5] = {};
uint8_t g_vis_saved[5] = {};
uint8_t g_disable_ctrl_saved[6] = {};
uint8_t g_disable_all_ctrl_saved[6] = {};
uint8_t g_suppress_stare_saved[5] = {};
uint8_t g_find_sz_vol_saved[6] = {};
uint8_t g_query_sz_vol_saved[8] = {};
uint8_t g_sz_bit_restr_a_saved[6] = {};
uint8_t g_agit_supp_by_sz_saved[6] = {};
uint8_t g_can_use_int_weap_tag_saved[6] = {};
uint8_t g_tackle_a_saved[7] = {};
uint8_t g_tackle_b_saved[6] = {};
uint8_t g_slot_query_guard_saved[6] = {};
uint8_t g_veh_dmg_guard_saved[10] = {};
uint8_t* g_gore_hook_target[3] = {};
uint8_t g_gore_hook_saved[3][6] = {};
volatile LONG* g_gore_counter[3] = {};
inline LONG gore_count(int i) { return g_gore_counter[i] ? *g_gore_counter[i] : -1; }
uint8_t* g_gore_bhook_target[3] = {};
uint8_t g_gore_bhook_saved[3][10] = {};
uint8_t g_gore_bhook_len[3] = {};
volatile LONG* g_gore_bcounter[3] = {};
inline LONG gore_bcount(int i) { return g_gore_bcounter[i] ? *g_gore_bcounter[i] : -1; }
std::atomic<bool> g_allow_player_weap_ctrl{false};
std::atomic<bool> g_suppress_camera_agitation{false};
std::atomic<bool> g_panic_active_flag{false};
std::atomic<bool> g_player_armed_flag{false};
std::atomic<bool> g_player_hostile_combat_flag{false};
std::atomic<bool> g_calm_venue_flag{false};
std::atomic<bool> g_unarmed_social_focus_flag{false}; // true while holding LT unarmed to Greet/Provoke (plus dialogue hold)
std::atomic<bool> g_unarmed_lt_held_flag{false};      // true while actively holding LT/RMB unarmed (so X/B Greet/Provoke aren't overridden by melee)
std::atomic<bool> g_phone_or_cam_flag{false};
std::atomic<int>   g_active_speaker_profile{0};
std::atomic<float> g_active_speaker_dist{9999.0f};
std::atomic<int> g_waink_prompt_id{0};
std::atomic<int> g_ihack_prompt_id{0};
int g_ihack_prompt_label_state = -1; // -1=unset, 0="HACK AUDIO", 1="RESTORE AUDIO"
char g_prompt_hijack_lbl[] = "~w~HACK IT";
char g_prompt_restore_lbl[] = "~w~RESTORE";
char g_prompt_scan_lbl[] = "HACK IT";
bool g_logged_scan_once = false;

// Cached by ihack_tick (script thread): whether the game actually runs the mobile-phone task.
std::atomic<bool> g_game_phone_task_up{false};

constexpr uint32_t  kWainkQuickHash         = 0xBD00AEA7u; // 3rd-person vehicle-target handheld WAiNK ([mgr+0xB0])
constexpr uint32_t  kWainkCompHash          = 0xA4F6F7FEu; // Standalone / ped-target WAiNK component ([mgr+0xB0])
constexpr uint32_t  kWainkFreeHudHashA      = 0xE7F2BAD4u; // 3rd-person free-roam no-target WAiNK HUD A (0x02867905)
constexpr uint32_t  kWainkFreeHudHashB      = 0x4A03C1B7u; // 3rd-person free-roam no-target WAiNK HUD B (0x02867919)
constexpr uint32_t  kCameraAppHash          = 0x4C890E2Cu; // PHONE_APP_CAMERA / UiCameraApp with WAiNK PiP ([mgr+0xB0])
constexpr uint32_t  kCameraPipHash          = 0x476FD113u; // Camera / WAiNK PiP viewport component ([mgr+0xB0])

void* find_single_open_waink_comp(uintptr_t game_base, void* mgr, uint32_t hash) {
    (void)game_base;
    const auto& api = adapter::api();
    if (!api.find_active_comp || !api.get_ui_comp) return nullptr;
    // Note: 0x04F9FED0 (is_ui_comp_open) returns 1 even when st70 == 8 (closing) or st70 == 9 (dormant/closed in pool
    // with preloaded bit +0xD8&1). Only st70 == 1 (active) and st70 == 7 (opening/visible) are genuinely open on screen!
    if (void* active = api.find_active_comp(mgr, hash)) {
        const auto* base_a = reinterpret_cast<const uint8_t*>(active);
        const uint32_t st_a = *reinterpret_cast<const uint32_t*>(base_a + 0x70);
        if ((st_a == 1u || st_a == 7u) && base_a[0x80] != 0u) {
            return active;
        }
    }
    void* comp = api.get_ui_comp(mgr, hash);
    if (!comp) return nullptr;
    const auto* base_c = reinterpret_cast<const uint8_t*>(comp);
    const uint32_t st70 = *reinterpret_cast<const uint32_t*>(base_c + 0x70);
    if ((st70 == 1u || st70 == 7u) && base_c[0x80] != 0u) {
        return comp;
    }
    return nullptr;
}

void* find_open_waink_comp_safe(uintptr_t game_base, uint32_t* out_matched_hash = nullptr) {
    if (out_matched_hash) *out_matched_hash = 0;
    const auto& api = adapter::api();
    if (!game_base || !api.p_ui_sys_mgr) return nullptr;
    __try {
        void* mgr = *api.p_ui_sys_mgr;
        if (!mgr) return nullptr;
        // IMPORTANT: Do NOT pass 0x047008ED (kHandheldWainkViewfinderHash) or 0x044558E2 (kPhoneCameraViewfinderHash) to
        // get_ui_comp — those preloaded components keep st70==1 && +0x80==1 while closed and MUST be queried via
        // UISystemManager::IsScreenActive (0x00494BE0, api.is_ui_screen_active)!
        static constexpr uint32_t kAllCamHashes[4] = {
            kWainkQuickHash, kWainkCompHash, kWainkFreeHudHashA, kWainkFreeHudHashB
        };
        for (uint32_t h : kAllCamHashes) {
            if (void* c = find_single_open_waink_comp(game_base, mgr, h)) {
                if (out_matched_hash) *out_matched_hash = h;
                return c;
            }
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool is_weapon_wheel_ui_open_seh();

bool is_handheld_3p_waink_open_safe(uintptr_t game_base) {
    if (is_weapon_wheel_ui_open_seh()) return false;
    if (find_open_waink_comp_safe(game_base) != nullptr) return true;
    const auto& api = adapter::api();
    if (!game_base || !api.p_ui_sys_mgr || !api.is_ui_screen_active) return false;
    __try {
        void* mgr = *api.p_ui_sys_mgr;
        if (!mgr) return false;
        return api.is_ui_screen_active(mgr, adapter::rva::ui_waink::kHandheldWainkViewfinderHash) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_waink_camera_open_safe(uintptr_t game_base) {
    if (is_handheld_3p_waink_open_safe(game_base)) return true;
    const auto& api = adapter::api();
    if (!game_base) return false;
    __try {
        if (g_game_phone_task_up.load(std::memory_order_relaxed)) {
            if (api.p_ui_sys_mgr) {
                if (void* mgr = *api.p_ui_sys_mgr) {
                    if (find_single_open_waink_comp(game_base, mgr, kCameraAppHash) != nullptr ||
                        find_single_open_waink_comp(game_base, mgr, kCameraPipHash) != nullptr ||
                        (api.is_ui_screen_active &&
                         api.is_ui_screen_active(mgr, adapter::rva::ui_waink::kPhoneCameraViewfinderHash) != 0)) {
                        return true;
                    }
                }
            }
            if (api.p_local_ped && api.get_mobile_phone_task) {
                const uint8_t* lp = *api.p_local_ped;
                if (lp && reinterpret_cast<uintptr_t>(lp) >= 0x10000) {
                    const uint8_t* ph = api.get_mobile_phone_task(lp);
                    if (ph && reinterpret_cast<uintptr_t>(ph) >= 0x10000) {
                        if ((ph[0xA9] & 2u) != 0) {
                            return true;
                        }
                    }
                }
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Detects the game's actual native Phone Camera Viewfinder UI (0x044558E2) & Handheld WAiNK UI (0x047008ED)
// checked in 0x00494B80 -> 0x00494BE0, kept separate from is_waink_camera_open_safe so opening the regular
// Phone Camera app keeps camera/aggro guards active without auto-opening iHack.
uint32_t native_phone_camera_state_mask_safe(uintptr_t game_base, uint32_t* out_task_134 = nullptr, uint8_t* out_task_a9 = nullptr) {
    // bit0 viewfinder screen active, bit1 handheld WAiNK screen active, bit2 camera app comp, bit3 camera PiP comp,
    // bit4 phone-task camera flag ([+0xA9]&2), bit5 phone-task pending value ([+0x134] != 0)
    const auto& api = adapter::api();
    uint32_t m = 0;
    if (!game_base) return 0;
    __try {
        if (api.p_ui_sys_mgr) {
            void* mgr = *api.p_ui_sys_mgr;
            if (mgr) {
                if (api.is_ui_screen_active) {
                    if (api.is_ui_screen_active(mgr, adapter::rva::ui_waink::kPhoneCameraViewfinderHash) != 0) m |= 1u;
                    if (api.is_ui_screen_active(mgr, adapter::rva::ui_waink::kHandheldWainkViewfinderHash) != 0) m |= 2u;
                }
                if (find_single_open_waink_comp(game_base, mgr, kCameraAppHash)) m |= 4u;
                if (find_single_open_waink_comp(game_base, mgr, kCameraPipHash)) m |= 8u;
            }
        }
        if (api.p_local_ped && api.get_mobile_phone_task) {
            const uint8_t* lp = *api.p_local_ped;
            if (lp && reinterpret_cast<uintptr_t>(lp) >= 0x10000) {
                const uint8_t* ph = api.get_mobile_phone_task(lp);
                if (ph && reinterpret_cast<uintptr_t>(ph) >= 0x10000) {
                    const uint8_t a9 = ph[0xA9];
                    const uint32_t v134 = *reinterpret_cast<const uint32_t*>(ph + 0x134);
                    if (out_task_a9) *out_task_a9 = a9;
                    if (out_task_134) *out_task_134 = v134;
                    if ((a9 & 2u) != 0) m |= 16u;
                    if (v134 != 0u) m |= 32u;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return m;
}

bool is_native_phone_camera_app_open_safe(uintptr_t game_base) {
    const uint32_t m = native_phone_camera_state_mask_safe(game_base);
    // All four UI viewfinder/camera components stay instantiated in UISystemManager after their first open, so only
    // treat them as an active phone camera while the mobile-phone task is genuinely running (3rd-person handheld WAiNK
    // is already covered directly by is_waink_camera_open_safe()).
    return (m & (1u | 2u | 4u | 8u | 16u | 32u)) != 0 && g_game_phone_task_up.load(std::memory_order_relaxed);
}

bool is_native_phone_camera_app_open_safe_legacy(uintptr_t game_base) {
    const auto& api = adapter::api();
    if (!game_base) return false;
    __try {
        if (api.p_ui_sys_mgr) {
            void* mgr = *api.p_ui_sys_mgr;
            if (mgr) {
                if (find_single_open_waink_comp(game_base, mgr, adapter::rva::ui_waink::kPhoneCameraViewfinderHash) != nullptr ||
                    find_single_open_waink_comp(game_base, mgr, adapter::rva::ui_waink::kHandheldWainkViewfinderHash) != nullptr ||
                    find_single_open_waink_comp(game_base, mgr, kCameraAppHash) != nullptr ||
                    find_single_open_waink_comp(game_base, mgr, kCameraPipHash) != nullptr) {
                    return true;
                }
            }
        }
        if (api.p_local_ped && api.get_mobile_phone_task) {
            const uint8_t* lp = *api.p_local_ped;
            if (lp && reinterpret_cast<uintptr_t>(lp) >= 0x10000) {
                const uint8_t* ph = api.get_mobile_phone_task(lp);
                if (ph && reinterpret_cast<uintptr_t>(ph) >= 0x10000) {
                    if ((ph[0xA9] & 2u) != 0 || *reinterpret_cast<const uint32_t*>(ph + 0x134) != 0u) {
                        return true;
                    }
                }
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool read_waink_state_safe(uintptr_t game_base, uint32_t& out_veh_hdl, uint32_t& out_state, uint32_t& out_sub) {
    out_veh_hdl = 0x1FFFFu;
    out_state = 0;
    out_sub = 0;
    const auto& api = adapter::api();
    if (!game_base || !api.p_ui_sys_mgr || !api.get_ui_comp) return false;
    __try {
        uint32_t matched_hash = 0;
        void* comp = find_open_waink_comp_safe(game_base, &matched_hash);
        if (!comp) {
            void* mgr = *api.p_ui_sys_mgr;
            if (!mgr) return false;
            for (uint32_t h : {kWainkQuickHash, kWainkCompHash, kWainkFreeHudHashA, kWainkFreeHudHashB, kCameraAppHash, kCameraPipHash}) {
                comp = api.get_ui_comp(mgr, h);
                if (comp) { matched_hash = h; break; }
            }
        }
        if (!comp) return false;
        const auto* base_c = reinterpret_cast<const uint8_t*>(comp);
        if (matched_hash == kWainkQuickHash || matched_hash == kWainkCompHash) {
            out_veh_hdl = (*reinterpret_cast<const uint32_t*>(base_c + 0x58)) & 0x1FFFFu;
        }
        out_state = *reinterpret_cast<const uint32_t*>(base_c + 0x70);
        out_sub   = *reinterpret_cast<const uint32_t*>(base_c + 0x78);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool clear_waink_target_safe(uintptr_t game_base) {
    const auto& api = adapter::api();
    if (!game_base || !api.p_ui_sys_mgr || !api.get_ui_comp) return false;
    __try {
        void* mgr = *api.p_ui_sys_mgr;
        if (!mgr) return false;
        bool any = false;
        for (uint32_t h : {kWainkQuickHash, kWainkCompHash}) {
            void* comp = api.get_ui_comp(mgr, h);
            if (!comp) continue;
            auto* base_c = reinterpret_cast<uint8_t*>(comp);
            *reinterpret_cast<uint32_t*>(base_c + 0x58) = 0x1FFFFu;
            any = true;
        }
        return any;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool launch_waink_quick_direct_seh(uintptr_t game_base) {
    const auto& api = adapter::api();
    if (!game_base || !api.start_waink_3p || !api.p_task_ctrl || !api.p_local_ped) return false;
    __try {
        void* task_ctrl = *api.p_task_ctrl;
        void* local_ped = *api.p_local_ped;
        if (!task_ctrl || reinterpret_cast<uintptr_t>(local_ped) < 0x10000) return false;
        adapter::WainkTaskReq req{nullptr, 0u, 0u};
        api.start_waink_3p(&req);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

enum class ElecDeviceKind : uint8_t {
    None        = 0,
    CctvCamera  = 1,
    PosRegister = 2,
    CardReader  = 3,
    AtmKiosk    = 4,
    TvDisplay   = 5,
    Computer    = 6,
    Vending     = 7,
    Arcade      = 8,
    AlarmPanel  = 9,
    Payphone    = 10,
    DjEquipment = 11,
    GenericElec = 12,
};

struct ElecObjSignals {
    uintptr_t c_ent = 0;
    bool is_door = false;
    bool tag_atm = false;
    bool tag_cctv = false;
    bool tag_alarm = false;
    bool tag_phone = false;
    bool tag_radio = false;
    bool mat_tv_screen = false;
    bool mat_vending = false;
    bool mat_arcade = false;
    bool mat_atm_or_reg = false;
    bool mat_electronic = false;
    bool mat_speaker = false;
    bool mat_printer = false;
    bool mat_glass_lens = false; // glass/lens surface (for ceiling dome/bullet security cameras & screens)
    bool mat_has_rigid_shell = false; // plastic or metal shell
    bool mat_door_surface = false; // explicit door_* physics material
    bool mat_non_elec_kitchen_or_goods = false; // ceramic/porcelain/food/cardboard/cloth/stone/plumbing
    uint32_t aud_mat_a = 0;
    uint32_t aud_mat_b = 0;
    uint8_t mat_count = 0;
    char mat_summary[96]{};

    bool has_electronic_material() const {
        return mat_tv_screen || mat_vending || mat_arcade || mat_atm_or_reg || mat_electronic || mat_printer;
    }
};

inline char ascii_lower_ch(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool ci_contains_sub(const char* hay, const char* needle) {
    if (!hay || !needle || !needle[0]) return false;
    for (size_t i = 0; hay[i] != '\0' && i < 80; ++i) {
        size_t j = 0;
        while (needle[j] != '\0' && hay[i + j] != '\0' && (i + j) < 88 &&
               ascii_lower_ch(hay[i + j]) == ascii_lower_ch(needle[j])) {
            ++j;
        }
        if (needle[j] == '\0') return true;
    }
    return false;
}

// Matches `tok` only at the start of `hay` or immediately after `_`, `-`, `/`, or ` ` (so "elec" never matches "select").
bool ci_contains_token_prefix(const char* hay, const char* tok) {
    if (!hay || !tok || !tok[0]) return false;
    for (size_t i = 0; hay[i] != '\0' && i < 80; ++i) {
        if (i > 0) {
            const char prev = hay[i - 1];
            if (prev != '_' && prev != '-' && prev != '/' && prev != ' ') continue;
        }
        size_t j = 0;
        while (tok[j] != '\0' && hay[i + j] != '\0' && (i + j) < 88 &&
               ascii_lower_ch(hay[i + j]) == ascii_lower_ch(tok[j])) {
            ++j;
        }
        if (tok[j] == '\0') return true;
    }
    return false;
}

void classify_single_ph_material_name(const char* name, ElecObjSignals& out) {
    if (!name || !name[0]) return;
    // Validate printable ASCII material name from phMaterialMgr
    char buf[64]{};
    size_t len = 0;
    for (; len < 63 && name[len] != '\0'; ++len) {
        const unsigned char uch = static_cast<unsigned char>(name[len]);
        if (uch < 0x20u || uch > 0x7Eu) return;
        buf[len] = ascii_lower_ch(name[len]);
    }
    if (len < 2) return;
    buf[len] = '\0';

    if (out.mat_count < 6) {
        const size_t cur = std::strlen(out.mat_summary);
        if (cur + len + 2 < sizeof(out.mat_summary) && !ci_contains_sub(out.mat_summary, buf)) {
            if (cur > 0) {
                out.mat_summary[cur] = ',';
                std::memcpy(out.mat_summary + cur + 1, buf, len + 1);
            } else {
                std::memcpy(out.mat_summary, buf, len + 1);
            }
        }
    }
    ++out.mat_count;

    // 1) Screen / CRT / LCD / LED / TV display surfaces (exclude windscreen, bug/mesh/fence/wire screens)
    const bool is_mesh_or_windscreen =
        ci_contains_sub(buf, "windscreen") || ci_contains_sub(buf, "sunscreen") ||
        ci_contains_sub(buf, "mesh") || ci_contains_sub(buf, "fence") ||
        ci_contains_sub(buf, "wire") || ci_contains_sub(buf, "door") || ci_contains_sub(buf, "net");
    if (!is_mesh_or_windscreen &&
        (ci_contains_sub(buf, "tvscreen") || ci_contains_token_prefix(buf, "tv") ||
         ci_contains_sub(buf, "screen") || ci_contains_sub(buf, "monitor") ||
         ci_contains_token_prefix(buf, "lcd") || ci_contains_token_prefix(buf, "crt") ||
         ci_contains_sub(buf, "oled") || ci_contains_sub(buf, "display") ||
         ci_contains_sub(buf, "plasma"))) {
        out.mat_tv_screen = true;
    }

    // 2) Vending / Arcade / ATM / Cash-Register / POS / Speaker / Printer specific materials
    if (ci_contains_token_prefix(buf, "vend")) {
        out.mat_vending = true;
    }
    if (ci_contains_sub(buf, "arcade") || ci_contains_sub(buf, "jukebox") || ci_contains_sub(buf, "pinball")) {
        out.mat_arcade = true;
    }
    if ((ci_contains_sub(buf, "atm") && !ci_contains_sub(buf, "atmosph")) ||
        ci_contains_token_prefix(buf, "kiosk") || ci_contains_sub(buf, "bank_teller") ||
        ci_contains_sub(buf, "cashreg") || ci_contains_sub(buf, "cash_reg") ||
        ci_contains_token_prefix(buf, "cash") || ci_contains_token_prefix(buf, "till") ||
        ci_contains_sub(buf, "register") || ci_contains_token_prefix(buf, "pos") ||
        ci_contains_sub(buf, "eftpos") || ci_contains_sub(buf, "pinpad") ||
        ci_contains_sub(buf, "cardreader") || ci_contains_sub(buf, "checkout")) {
        out.mat_atm_or_reg = true;
    }
    if (ci_contains_sub(buf, "speaker") || ci_contains_token_prefix(buf, "radio") ||
        ci_contains_sub(buf, "boombox") || ci_contains_sub(buf, "hifi") ||
        ci_contains_sub(buf, "soundbar") || ci_contains_sub(buf, "subwoofer")) {
        out.mat_speaker = true;
    }
    if (ci_contains_sub(buf, "printer") || ci_contains_sub(buf, "copier") || ci_contains_token_prefix(buf, "fax")) {
        out.mat_printer = true;
        out.mat_electronic = true;
    }

    // 3) Electronic / Computer / Circuit / Keypad / Breaker / Audio gear materials
    const bool is_power_infra =
        ci_contains_sub(buf, "fence") || ci_contains_sub(buf, "pole") ||
        ci_contains_sub(buf, "pylon") || ci_contains_sub(buf, "rail") || ci_contains_sub(buf, "cable");
    if (!is_power_infra &&
        (ci_contains_token_prefix(buf, "elec") || (ci_contains_token_prefix(buf, "comp") && !ci_contains_sub(buf, "composite")) ||
         ci_contains_sub(buf, "computer") || ci_contains_sub(buf, "laptop") ||
         ci_contains_sub(buf, "keyboard") || ci_contains_sub(buf, "server") ||
         ci_contains_sub(buf, "cctv") || ci_contains_sub(buf, "keypad") ||
         ci_contains_sub(buf, "circuit") || ci_contains_sub(buf, "fusebox") ||
         ci_contains_sub(buf, "breaker") || ci_contains_sub(buf, "turntable") ||
         ci_contains_sub(buf, "mixer") || ci_contains_sub(buf, "scanner"))) {
        out.mat_electronic = true;
    }

    // 4) Track rigid shell, glass/lens, explicit door surfaces, vs kitchen plumbing / food / groceries / soft furnishings
    if (ci_contains_token_prefix(buf, "door")) {
        out.mat_door_surface = true;
    }
    if (ci_contains_sub(buf, "glass") || ci_contains_sub(buf, "perspex") || ci_contains_sub(buf, "plexiglass")) {
        out.mat_glass_lens = true;
    }
    if (ci_contains_sub(buf, "plastic") || ci_contains_sub(buf, "metal") ||
        ci_contains_sub(buf, "aluminium") || ci_contains_sub(buf, "aluminum") || ci_contains_sub(buf, "steel")) {
        out.mat_has_rigid_shell = true;
    }
    // Note: composite electronics (printers with paper trays, vintage wood-cased TVs/speakers/registers) may carry a secondary
    // paper or wood sub-bound, so only flag non-electronic soft/plumbing/masonry materials here.
    if (ci_contains_sub(buf, "ceramic") || ci_contains_sub(buf, "porcelain") || ci_contains_sub(buf, "clay") ||
        ci_contains_sub(buf, "food") || ci_contains_sub(buf, "meat") || ci_contains_sub(buf, "bread") ||
        ci_contains_sub(buf, "fruit") || ci_contains_sub(buf, "cardboard") ||
        ci_contains_sub(buf, "cloth") || ci_contains_sub(buf, "fabric") || ci_contains_sub(buf, "leather") ||
        ci_contains_sub(buf, "mattress") || ci_contains_sub(buf, "carpet") || ci_contains_sub(buf, "cushion") ||
        ci_contains_sub(buf, "pillow") || ci_contains_sub(buf, "concrete") ||
        ci_contains_sub(buf, "brick") || ci_contains_sub(buf, "stone") || ci_contains_sub(buf, "marble") ||
        ci_contains_sub(buf, "tile") || ci_contains_sub(buf, "plaster") || ci_contains_sub(buf, "foliage") ||
        ci_contains_sub(buf, "dirt") || ci_contains_sub(buf, "grass")) {
        out.mat_non_elec_kitchen_or_goods = true;
    }
}

constexpr uint32_t joaat_ci_const(const char* s) {
    uint32_t h = 0;
    for (size_t i = 0; s && s[i] != '\0'; ++i) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        h += static_cast<uint8_t>(c);
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    h += (h << 15);
    return h;
}

// Binary-verified 16-bit ELF-mod hash from phMaterialMgr::FindMaterialByName (0x01BDCC60 -> 0x015C9830 -> 0x05523250):
// retail game strips phMaterial::m_Name ([mat + 0x18] == nullptr), storing material names only in the live
// red-black tree [ph_mgr + 0x398] (uint16_t elf_mod_hash -> uint16_t mat_idx) + 32-bit VFXGROUP_* hashes at [ph_mgr + 0x3C8].
uint16_t ph_material_elf16_hash(const char* name) {
    if (!name || !name[0] || name[0] == '|') return 0;
    uint32_t h = 0;
    for (size_t i = 0; name[i] != '\0' && name[i] != '|' && i < 64; ++i) {
        unsigned char uch = static_cast<unsigned char>(name[i]);
        if (uch >= 'a' && uch <= 'z') uch = static_cast<unsigned char>(uch - 0x20u);
        const int32_t sc = static_cast<int32_t>(static_cast<int8_t>(uch));
        const uint32_t sum = (h << 4) + static_cast<uint32_t>(sc);
        const uint32_t lo = sum & 0x0FFFFFFFu;
        const uint32_t hi = (sum >> 24) & 0xFFFFFFF0u;
        h = lo ^ hi;
    }
    const uint64_t rcx = (static_cast<uint64_t>(h) * 0x1002605BULL) >> 43;
    const uint32_t rem = h - static_cast<uint32_t>(rcx * 0x7FEDULL) + 0x12u;
    return static_cast<uint16_t>(rem & 0xFFFFu);
}

int32_t lookup_ph_material_idx_by_hash16(const uint8_t* ph_mgr, uint16_t key16) {
    if (!ph_mgr || key16 == 0u) return -1;
    const uint8_t* tree_head = *reinterpret_cast<const uint8_t* const*>(ph_mgr + 0x398ull);
    const uintptr_t th = reinterpret_cast<uintptr_t>(tree_head);
    if (!tree_head || th < 0x10000ull || th >= 0x00007FFFFFFFFFFFull || (th & 7ull) != 0ull) return -1;
    const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(tree_head + 0x08ull);
    const uint8_t* cand = tree_head;
    int guard = 0;
    while (cur && reinterpret_cast<uintptr_t>(cur) >= 0x10000ull &&
           reinterpret_cast<uintptr_t>(cur) < 0x00007FFFFFFFFFFFull && guard++ < 28) {
        if (cur[0x19] != 0u) break;
        const uint16_t nk = *reinterpret_cast<const uint16_t*>(cur + 0x1Aull);
        if (nk >= key16) {
            cand = cur;
            cur = *reinterpret_cast<const uint8_t* const*>(cur + 0x00ull);
        } else {
            cur = *reinterpret_cast<const uint8_t* const*>(cur + 0x10ull);
        }
    }
    if (!cand || cand == tree_head || cand[0x19] != 0u) return -1;
    if (*reinterpret_cast<const uint16_t*>(cand + 0x1Aull) != key16) return -1;
    return static_cast<int32_t>(*reinterpret_cast<const uint16_t*>(cand + 0x1Cull));
}

const char* resolve_retail_ph_material_name(const uint8_t* ph_mgr, uint32_t idx) {
    static constexpr size_t kMaxCachedMats = 2048;
    static const char* s_idx_names[kMaxCachedMats]{};
    static const uint8_t* s_built_for_mgr = nullptr;
    static uint32_t s_built_for_cnt = 0;
    if (!ph_mgr || idx >= kMaxCachedMats) return nullptr;
    const uint32_t cur_cnt = (std::max)(*reinterpret_cast<const uint32_t*>(ph_mgr + 0x18ull),
                                        static_cast<uint32_t>(*reinterpret_cast<const uint16_t*>(ph_mgr + 0x390ull)));
    if (s_built_for_mgr != ph_mgr || s_built_for_cnt != cur_cnt) {
        std::memset(s_idx_names, 0, sizeof(s_idx_names));
        s_built_for_mgr = ph_mgr;
        s_built_for_cnt = cur_cnt;
        static constexpr const char* kRageMaterialVocab[] = {
            "tvscreen", "phys_tvscreen", "tv_screen", "screen", "glass_tv", "monitor", "computer_screen",
            "lcd", "lcd_screen", "led_screen", "crt", "oled", "display", "plasma",
            "vending_machine", "phys_vending_machine", "vending", "vend_machine",
            "arcade", "arcade_machine", "jukebox", "pinball",
            "atm", "phys_atm", "atm_machine", "atm_screen", "kiosk", "bank_teller",
            "cash_register", "cashreg", "register", "till", "pos", "eftpos", "pinpad", "cardreader", "checkout",
            "electronic", "phys_electronic", "electronics", "elec", "elec_box", "electrical",
            "computer", "phys_computer", "laptop", "keyboard", "server", "cctv", "cctv_camera",
            "keypad", "circuit", "fusebox", "breaker", "turntable", "mixer", "scanner",
            "printer", "copier", "fax",
            "speaker", "phys_speaker", "radio", "phys_radio", "boombox", "hifi", "soundbar", "subwoofer",
            "door_wood", "door_metal", "door_glass", "door_plastic", "door_garage",
            "glass", "glass_shoot_through", "glass_bulletproof", "glass_opaque", "glass_medium", "glass_weak",
            "perspex", "plexiglass", "fibreglass", "windscreen", "windscreen_weak", "windscreen_strong", "car_glass",
            "plastic", "plastic_hard", "plastic_hollow", "plastic_clear", "plastic_high_density",
            "plastic_ hollow", "phys_plastic", "car_plastic",
            "metal", "metal_solid", "metal_hollow", "metal_thin", "metal_solid_small", "metal_solid_medium",
            "metal_solid_road_surface", "metal_corrugated_iron", "metal_manhole", "metal_railing",
            "metal_chainlink", "metal_fence", "metal_duct", "metal_grille", "metal_cellphone",
            "sheet_metal", "aluminium", "aluminum", "steel", "stainless_steel", "chrome", "iron", "brass", "copper", "car_metal",
            "wood", "wood_solid", "wood_solid_small", "wood_solid_medium", "wood_solid_large", "wood_solid_polished",
            "wood_hollow", "wood_hollow_small", "wood_hollow_medium", "wood_hollow_large", "wood_old_creaky", "plywood",
            "ceramic", "porcelain", "clay", "terracotta", "pottery",
            "cardboard", "cardboard_sheet", "cardboard_box", "paper",
            "cloth", "fabric", "leather", "carpet", "carpet_solid", "carpet_floorboard",
            "mattress", "foam", "rubber", "rubber_hollow", "linoleum", "cushion", "pillow", "upholstery",
            "concrete", "concrete_pavement", "concrete_dusty", "tarmac", "asphalt", "paving", "paving_slab",
            "brick", "cobblestone", "stone", "rock", "marble", "granite", "tile", "ceramic_tile", "roof_tile", "plaster", "drywall",
            "dirt", "dirt_dry", "mud", "mud_soft", "Mud_hard", "sand", "sand_loose", "sand_compact", "sand_wet", "gravel",
            "grass", "grass_short", "grass_long", "foliage", "bushes", "twigs", "leaves", "tree_bark",
            "meat", "bread", "fruit", "food", "default",
        };
        for (const char* vocab : kRageMaterialVocab) {
            const int32_t midx = lookup_ph_material_idx_by_hash16(ph_mgr, ph_material_elf16_hash(vocab));
            if (midx >= 0 && static_cast<size_t>(midx) < kMaxCachedMats && s_idx_names[midx] == nullptr) {
                s_idx_names[midx] = vocab;
            }
        }
    }
    return s_idx_names[idx];
}

// Classifies phMaterial's live 32-bit VFXGROUP_* JOAAT hash ([mat + 0x64] -> [ph_mgr + 0x3C8] + vfx_idx * 0x2C,
// binary-verified at 0x01912330 & 0x038FA56A) so even brand-new Leonida material names classify deterministically!
const char* classify_ph_material_vfxgroup_hash(uint32_t vfx_hash) {
    switch (vfx_hash) {
        case joaat_ci_const("VFXGROUP_TVSCREEN"):
        case joaat_ci_const("TVSCREEN"):
            return "tvscreen";
        case joaat_ci_const("VFXGROUP_ELECTRONIC"):
        case joaat_ci_const("VFXGROUP_ELECTRONICS"):
        case joaat_ci_const("VFXGROUP_COMPUTER"):
        case joaat_ci_const("VFXGROUP_VENDING_MACHINE"):
        case joaat_ci_const("VFXGROUP_ATM"):
        case joaat_ci_const("ELECTRONIC"):
            return "electronic";
        case joaat_ci_const("VFXGROUP_GLASS"):
        case joaat_ci_const("VFXGROUP_GLASS_BULLETPROOF"):
        case joaat_ci_const("VFXGROUP_GLASS_SHOOT_THROUGH"):
        case joaat_ci_const("VFXGROUP_GLASS_MEDIUM"):
        case joaat_ci_const("VFXGROUP_GLASS_WEAK"):
        case joaat_ci_const("VFXGROUP_PLASTIC_CLEAR"):
        case joaat_ci_const("VFXGROUP_CAR_GLASS"):
        case joaat_ci_const("GLASS"):
            return "glass";
        case joaat_ci_const("VFXGROUP_PLASTIC"):
        case joaat_ci_const("VFXGROUP_PLASTIC_HARD"):
        case joaat_ci_const("VFXGROUP_PLASTIC_HOLLOW"):
        case joaat_ci_const("VFXGROUP_CAR_PLASTIC"):
        case joaat_ci_const("PLASTIC"):
            return "plastic";
        case joaat_ci_const("VFXGROUP_METAL"):
        case joaat_ci_const("VFXGROUP_METAL_SOLID"):
        case joaat_ci_const("VFXGROUP_METAL_HOLLOW"):
        case joaat_ci_const("VFXGROUP_METAL_THIN"):
        case joaat_ci_const("VFXGROUP_CAR_METAL"):
        case joaat_ci_const("METAL"):
            return "metal";
        case joaat_ci_const("VFXGROUP_CERAMIC"):
        case joaat_ci_const("CERAMIC"):
            return "ceramic";
        case joaat_ci_const("VFXGROUP_CARDBOARD"):
            return "cardboard";
        case joaat_ci_const("VFXGROUP_CLOTH"):
        case joaat_ci_const("VFXGROUP_CARPET_FABRIC"):
            return "cloth";
        case joaat_ci_const("VFXGROUP_CONCRETE"):
        case joaat_ci_const("VFXGROUP_PAVING"):
        case joaat_ci_const("VFXGROUP_TARMAC"):
            return "concrete";
        case joaat_ci_const("VFXGROUP_STONE"):
        case joaat_ci_const("VFXGROUP_BRICK"):
        case joaat_ci_const("VFXGROUP_MARBLE"):
            return "stone";
        case joaat_ci_const("VFXGROUP_DIRT_DRY"):
        case joaat_ci_const("VFXGROUP_MUD_SOFT"):
        case joaat_ci_const("VFXGROUP_SAND_LOOSE"):
        case joaat_ci_const("VFXGROUP_SAND_COMPACT"):
        case joaat_ci_const("VFXGROUP_GRAVEL"):
            return "dirt";
        case joaat_ci_const("VFXGROUP_GRASS"):
        case joaat_ci_const("VFXGROUP_BUSHES"):
        case joaat_ci_const("VFXGROUP_LEAVES"):
        case joaat_ci_const("VFXGROUP_TREE_BARK"):
            return "foliage";
        case joaat_ci_const("VFXGROUP_WOOD"):
        case joaat_ci_const("VFXGROUP_WOOD_DUSTY"):
            return "wood";
        default:
            return nullptr;
    }
}

bool readable_ptr(uint64_t p, size_t n);

void collect_phbound_materials_recursive(uintptr_t game_base, const uint8_t* ph_mgr, const uint8_t* bound,
                                         int depth, ElecObjSignals& out) {
    const uintptr_t b_addr = reinterpret_cast<uintptr_t>(bound);
    if (!bound || b_addr < 0x10000ull || b_addr >= 0x00007FFFFFFFFFFFull || (b_addr & 7ull) != 0ull || depth > 2) return;
    const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(bound);
    if (!adapter::is_in_game_image(game_base, vt)) return;

    const uintptr_t fn_num  = *reinterpret_cast<const uintptr_t*>(vt + 0x58ull);
    const uintptr_t fn_get  = *reinterpret_cast<const uintptr_t*>(vt + 0x50ull);
    const uintptr_t fn_part = *reinterpret_cast<const uintptr_t*>(vt + 0x48ull);
    if (!adapter::is_in_game_image(game_base, fn_num) ||
        !adapter::is_in_game_image(game_base, fn_get)) {
        return;
    }
    const uintptr_t fn58_rva = fn_num - game_base;
    const uintptr_t fn50_rva = fn_get - game_base;
    const uintptr_t fn48_rva = adapter::is_in_game_image(game_base, fn_part) ? (fn_part - game_base) : 0ull;

    // 1) phBoundComposite (bound[0x10] == 0x0A, vt+0x58 == 0x006D9A90, verified at 0x05034967 [+0x98] & 0x047CD357 [+0x9A]):
    if (bound[0x10] == 0x0Au || fn58_rva == 0x006D9A90ull) {
        const uint16_t n98 = *reinterpret_cast<const uint16_t*>(bound + 0x98);
        const uint16_t n9a = *reinterpret_cast<const uint16_t*>(bound + 0x9A);
        const uint16_t nchild = (n98 > n9a) ? n98 : n9a;
        const auto* children = *reinterpret_cast<const uint8_t* const* const*>(bound + 0x70);
        if (children && reinterpret_cast<uintptr_t>(children) >= 0x10000ull &&
            reinterpret_cast<uintptr_t>(children) < 0x00007FFFFFFFFFFFull && nchild > 0) {
            const uint16_t cap = (nchild < 32u) ? nchild : 32u;
            for (uint16_t i = 0; i < cap; ++i) {
                collect_phbound_materials_recursive(game_base, ph_mgr, children[i], depth + 1, out);
            }
        }
        return;
    }

    // Binary-verified at 0x047CD313 & 0x05006EBC..0x05006F34:
    // - [ph_mgr + 0x10] is a 64-bit material index mask (0xFF in retail game; ~0ULL only before load).
    // - [ph_mgr + 0x18] is mat_cnt, [ph_mgr + 0x1C] is stride (0x90), and [ph_mgr + 0x20] IS the phMaterial array!
    const uint64_t raw_mask64 = *reinterpret_cast<const uint64_t*>(ph_mgr + 0x10);
    const uint32_t id_mask    = (raw_mask64 != 0ull && raw_mask64 != ~0ull) ? static_cast<uint32_t>(raw_mask64) : 0xFFu;
    const uint32_t mat_cnt    = *reinterpret_cast<const uint32_t*>(ph_mgr + 0x18);
    const uint32_t stride     = *reinterpret_cast<const uint32_t*>(ph_mgr + 0x1C);
    const uint8_t* mat_arr    = *reinterpret_cast<const uint8_t* const*>(ph_mgr + 0x20);
    if (!mat_arr || reinterpret_cast<uintptr_t>(mat_arr) < 0x10000ull ||
        reinterpret_cast<uintptr_t>(mat_arr) >= 0x00007FFFFFFFFFFFull ||
        mat_cnt == 0u || stride < 0x20u || stride > 0x400u) {
        return;
    }

    const uint8_t* vfx_arr = *reinterpret_cast<const uint8_t* const*>(ph_mgr + 0x3C8ull);
    const uint16_t vfx_cnt = *reinterpret_cast<const uint16_t*>(ph_mgr + 0x3D0ull);
    const bool have_vfx = vfx_arr && reinterpret_cast<uintptr_t>(vfx_arr) >= 0x10000ull &&
                          reinterpret_cast<uintptr_t>(vfx_arr) < 0x00007FFFFFFFFFFFull && vfx_cnt > 0u && vfx_cnt <= 512u;

    auto record_mat_id = [&](uint64_t mid) {
        const uint32_t idx = static_cast<uint32_t>(mid) & id_mask;
        if (idx >= mat_cnt) return;
        const uint8_t* gmat = mat_arr + static_cast<size_t>(idx) * static_cast<size_t>(stride);
        const char* mname = *reinterpret_cast<const char* const*>(gmat + 0x18ull);
        if (mname && reinterpret_cast<uintptr_t>(mname) >= 0x10000ull &&
            reinterpret_cast<uintptr_t>(mname) < 0x00007FFFFFFFFFFFull) {
            classify_single_ph_material_name(mname, out);
            return;
        }
        // retail game path: [gmat + 0x18] is stripped to nullptr; resolve exact material name via [ph_mgr + 0x398]
        // 16-bit ELF red-black tree AND [gmat + 0x64] -> [ph_mgr + 0x3C8] VFXGROUP_* hash (stride 0x90 verified at 0x038FA4F4)!
        const char* tree_name = resolve_retail_ph_material_name(ph_mgr, idx);
        if (tree_name) {
            classify_single_ph_material_name(tree_name, out);
        }
        if (stride >= 0x70u && have_vfx) {
            const int32_t vfx_idx = *reinterpret_cast<const int32_t*>(gmat + 0x64ull);
            if (vfx_idx >= 0 && vfx_idx < static_cast<int32_t>(vfx_cnt)) {
                const uint32_t vfx_hash = *reinterpret_cast<const uint32_t*>(
                    vfx_arr + static_cast<size_t>(vfx_idx) * 0x2Cull);
                if (const char* vfx_name = classify_ph_material_vfxgroup_hash(vfx_hash)) {
                    classify_single_ph_material_name(vfx_name, out);
                }
            }
        }
    };

    // 2) phBoundBVH (0x0667B160) & phBoundGeometry (0x0667B510):
    //    vt+0x58 == 0x05508370 (byte[bound + 0x120] = num_materials), vt+0x50 == 0x05290560 (qword[bound + 0xF0] = uint64_t* mat_ids).
    if (fn58_rva == 0x05508370ull && fn50_rva == 0x05290560ull) {
        const int nm = static_cast<int>(bound[0x120]);
        if (nm <= 0) return;
        const auto* mats = *reinterpret_cast<const uint64_t* const*>(bound + 0xF0ull);
        if (!mats || reinterpret_cast<uintptr_t>(mats) < 0x10000ull ||
            reinterpret_cast<uintptr_t>(mats) >= 0x00007FFFFFFFFFFFull) {
            return;
        }
        const int cap_m = (nm < 32) ? nm : 32;
        for (int m = 0; m < cap_m; ++m) {
            record_mat_id(mats[m]);
        }
        return;
    }

    // 3) phBoundBox (0x0667B6B0) / Cylinder (0x0667B850) / Sphere / Capsule / Disc primitives:
    //    vt+0x58 == 0x051005C0 (returns 1); vt+0x48 == 0x052F2030 or 0x008F5B40 (vt+0x50 is 0x00004810 on Box/Cylinder!).
    if (fn58_rva == 0x051005C0ull &&
        (fn48_rva == 0x052F2030ull || fn48_rva == 0x008F5B40ull ||
         fn50_rva == 0x052F2030ull || fn50_rva == 0x008F5B40ull || fn50_rva == 0x00004810ull)) {
        record_mat_id(*reinterpret_cast<const uint32_t*>(bound + 0x4Cull));
    }
}

// Strict engine inspection of any CEntity* (CObject type=4, CDummyObject type=5, or dynamic CBuilding type=1):
// - Rejects doors (CDoorComponent 0x04F51B50, CEntity::HasTag 0x00DBE3F0, & fwExtensibleBase "door"/"doors").
// - Checks CEntity::HasTag ("cctv" 0x1D793667, "alarm" 0x02C719AD, "phone" 0x515F8E76, "radio" 0x6E24E5B7).
// - Walks live phInst ([c_ent + 0x28] -> phArchetype [+0x08] -> phBound [+0x18], verified at 0x00F5EF3A..0x00F5EF42)
//   OR un-instanced CBaseModelInfo::GetPhysicsArchetype (0x04E91330 -> phBound [+0x18]) so static CDummyObject ATMs,
//   cash registers, monitors, printers, and shelf speakers have full phMaterialMgr surface inspection before promotion!
bool try_entity_has_tag_seh(const adapter::Api& api, uint8_t* c_ent, uint32_t tag) {
    if (!api.entity_has_tag || !c_ent) return false;
    __try {
        // Fast canonical pointer validation (zero VirtualQuery syscalls!) before calling 0x00DBE3F0:
        const uint64_t p78 = *reinterpret_cast<const uint64_t*>(c_ent + 0x78);
        const uint64_t p80 = *reinterpret_cast<const uint64_t*>(c_ent + 0x80);
        const bool ok78 = (p78 == 0ull) || (p78 >= 0x10000ull && p78 < 0x00007FFFFFFFFFFFull && (p78 & 7ull) == 0ull);
        const bool ok80 = (p80 == 0ull) || (p80 >= 0x10000ull && p80 < 0x00007FFFFFFFFFFFull && (p80 & 7ull) == 0ull);
        if (!ok78 || !ok80 || (p78 == 0ull && p80 == 0ull)) return false;
        return api.entity_has_tag(c_ent, tag) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const uint8_t* get_model_ph_arch_any_thread_seh(const adapter::Api& api, const uint8_t* model_info) {
    if (!model_info || reinterpret_cast<uintptr_t>(model_info) < 0x10000ull ||
        reinterpret_cast<uintptr_t>(model_info) >= 0x00007FFFFFFFFFFFull) {
        return nullptr;
    }
    __try {
        if (api.get_model_ph_arch) {
            const uint8_t* arch = api.get_model_ph_arch(model_info);
            if (arch && reinterpret_cast<uintptr_t>(arch) >= 0x10000ull) return arch;
        }
        // TLS-free mirror of CBaseModelInfo::GetPhysicsArchetype (0x04E91355..0x04E913CF):
        // On script threads (TLS[+0xA19] == 0), 0x04E91330 returns nullptr whenever ([mi + 0x84] & 8) == 0,
        // hiding phBound materials on static CDummyObject / CBuilding ATMs, kiosks, registers, and wall panels!
        // CRITICAL: 0x0003B530 faults if (slot_idx & 0x3FFFFF) == 0x3FFFFF (indexes [rax + 0x1FFFFFFF]), so guard all 3 kinds!
        if (!api.get_fw_store_slot) return nullptr;
        const uint32_t kind = static_cast<uint32_t>(model_info[0x84]) & 7u;
        const uint32_t slot_idx = *reinterpret_cast<const uint32_t*>(model_info + 0x58);
        if (((~slot_idx) & 0x3FFFFFu) == 0u) return nullptr;
        if (kind == 1u && api.phys_arch_store1) {
            uint8_t* slot = api.get_fw_store_slot(api.phys_arch_store1, slot_idx);
            if (!slot || reinterpret_cast<uintptr_t>(slot) < 0x10000ull) return nullptr;
            const uint8_t* frag = *reinterpret_cast<const uint8_t* const*>(slot);
            if (!frag || reinterpret_cast<uintptr_t>(frag) < 0x10000ull) return nullptr;
            return *reinterpret_cast<const uint8_t* const*>(frag + 0x18);
        }
        if (kind == 2u && api.phys_arch_store2) {
            uint8_t* slot = api.get_fw_store_slot(api.phys_arch_store2, slot_idx);
            if (!slot || reinterpret_cast<uintptr_t>(slot) < 0x10000ull) return nullptr;
            return *reinterpret_cast<const uint8_t* const*>(slot);
        }
        if (kind == 3u && api.phys_arch_store3) {
            uint8_t* slot = api.get_fw_store_slot(api.phys_arch_store3, slot_idx);
            if (!slot || reinterpret_cast<uintptr_t>(slot) < 0x10000ull) return nullptr;
            const uint8_t* dict = *reinterpret_cast<const uint8_t* const*>(slot);
            if (!dict || reinterpret_cast<uintptr_t>(dict) < 0x10000ull) return nullptr;
            const uint8_t* arr = *reinterpret_cast<const uint8_t* const*>(dict + 0x30);
            if (!arr || reinterpret_cast<uintptr_t>(arr) < 0x10000ull) return nullptr;
            const size_t sub = static_cast<size_t>(model_info[0x82]);
            return *reinterpret_cast<const uint8_t* const*>(arr + sub * 8ull);
        }
        return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool inspect_electronic_cent_seh(uintptr_t game_base, uint8_t* c_ent, ElecObjSignals& out) {
    out = ElecObjSignals{};
    if (!game_base || !c_ent || reinterpret_cast<uintptr_t>(c_ent) < 0x10000ull) return false;
    __try {
        const auto& api = adapter::api();
        out.c_ent = reinterpret_cast<uintptr_t>(c_ent);
        const uint8_t etype = c_ent[0x30];
        if (api.entity_has_tag) {
            if (try_entity_has_tag_seh(api, c_ent, 0xBEF83F1Bu) || try_entity_has_tag_seh(api, c_ent, 0x87C4912Bu)) {
                out.is_door = true;
                return false;
            }
            if (try_entity_has_tag_seh(api, c_ent, 0x81B00DFBu) ||
                try_entity_has_tag_seh(api, c_ent, 0x543BB6E3u)) out.tag_atm   = true; // joaat("atm") & .rdata ATM pair 0x061CA988
            if (try_entity_has_tag_seh(api, c_ent, 0x1D793667u)) out.tag_cctv  = true;
            if (try_entity_has_tag_seh(api, c_ent, 0x02C719ADu)) out.tag_alarm = true;
            if (try_entity_has_tag_seh(api, c_ent, 0x515F8E76u)) out.tag_phone = true;
            if (try_entity_has_tag_seh(api, c_ent, 0x6E24E5B7u)) out.tag_radio = true;
        }
        const uint32_t ecs_id = (etype == 4) ? *reinterpret_cast<const uint32_t*>(c_ent + 0x9C) : 0u;
        // CRITICAL NOTE: NEVER call 0x04F51B50 (api.is_door_comp) to test for doors! Binary disassembly of 0x04F51B50
        // proves it tests `(ecs_id & 0x3E0000) == 0x80000` + ECS slot 5 (`CObjectComponent`), returning 1 for 100% of
        // all `CObject` props in the game (which previously rejected EVERY ATM, cash register, monitor, and vending machine)!
        // Real doors carry CEntity::HasTag / ext_list tag "door" (0xBEF83F1B) or "doors" (0x87C4912B) or door_* phMaterials.
        if (ecs_id != 0) {
            if (etype == 4 && api.get_obj_ext && api.find_tag_ext) {
                uint8_t* obj_comp = api.get_obj_ext(ecs_id);
                if (obj_comp) {
                    const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(obj_comp);
                    if (adapter::is_in_game_image(game_base, vt)) {
                        const uintptr_t get_list_fn = *reinterpret_cast<const uintptr_t*>(vt + 0x160ull);
                        if (adapter::is_in_game_image(game_base, get_list_fn)) {
                            void* ext_list = reinterpret_cast<void*(__fastcall*)(void*)>(get_list_fn)(obj_comp);
                            if (ext_list) {
                                if (api.find_tag_ext(ext_list, 0xBEF83F1Bu) || api.find_tag_ext(ext_list, 0x87C4912Bu)) {
                                    out.is_door = true;
                                    return false;
                                }
                                if (api.find_tag_ext(ext_list, 0x81B00DFBu) ||
                                    api.find_tag_ext(ext_list, 0x543BB6E3u)) out.tag_atm   = true;
                                if (api.find_tag_ext(ext_list, 0x1D793667u)) out.tag_cctv  = true;
                                if (api.find_tag_ext(ext_list, 0x02C719ADu)) out.tag_alarm = true;
                                if (api.find_tag_ext(ext_list, 0x515F8E76u)) out.tag_phone = true;
                                if (api.find_tag_ext(ext_list, 0x6E24E5B7u)) out.tag_radio = true;
                            }
                        }
                    }
                }
            }
        }

        // Inspect phBound surface materials via cached phMaterialMgr
        if (api.p_ph_mat_mgr) {
            const uint8_t* ph_mgr = *api.p_ph_mat_mgr;
            if (ph_mgr && reinterpret_cast<uintptr_t>(ph_mgr) >= 0x10000) {
                auto try_collect_from_arch = [&](const uint8_t* ph_arch) {
                    const uintptr_t pa = reinterpret_cast<uintptr_t>(ph_arch);
                    if (!ph_arch || pa < 0x10000ull || pa >= 0x00007FFFFFFFFFFFull || (pa & 7ull) != 0ull) {
                        return;
                    }
                    // Verified at 0x00F5EF42: phBound* sits at [phArchetype + 0x18] (fallback to +0x08 if null)
                    const uint8_t* ph_bound = *reinterpret_cast<const uint8_t* const*>(ph_arch + 0x18);
                    if (!ph_bound || reinterpret_cast<uintptr_t>(ph_bound) < 0x10000ull) {
                        ph_bound = *reinterpret_cast<const uint8_t* const*>(ph_arch + 0x08);
                    }
                    if (ph_bound && reinterpret_cast<uintptr_t>(ph_bound) >= 0x10000ull &&
                        reinterpret_cast<uintptr_t>(ph_bound) < 0x00007FFFFFFFFFFFull) {
                        collect_phbound_materials_recursive(game_base, ph_mgr, ph_bound, 0, out);
                    }
                };

                // 0) Direct the game CEntity::GetPhBound (0x0501D6A0) when available
                if (api.get_entity_ph_bound) {
                    const uint8_t* direct_b = api.get_entity_ph_bound(c_ent);
                    if (direct_b && reinterpret_cast<uintptr_t>(direct_b) >= 0x10000ull &&
                        reinterpret_cast<uintptr_t>(direct_b) < 0x00007FFFFFFFFFFFull) {
                        collect_phbound_materials_recursive(game_base, ph_mgr, direct_b, 0, out);
                    }
                }
                // 1) Fragment instance (0x0501D6A9..0x0501D6F6: GetEntityFragInst 0x04E258F0 -> [frag+0x1A8]/[frag+0x1A0] -> [+0x18] = phArchetype*)
                if (out.mat_count == 0 && (c_ent[0xB0] & 0x10u) != 0 && api.get_phys_inst) {
                    uint8_t* frag_inst = api.get_phys_inst(c_ent);
                    if (frag_inst && reinterpret_cast<uintptr_t>(frag_inst) >= 0x10000ull &&
                        reinterpret_cast<uintptr_t>(frag_inst) < 0x00007FFFFFFFFFFFull &&
                        (reinterpret_cast<uintptr_t>(frag_inst) & 7ull) == 0ull) {
                        const uint8_t* ftype = *reinterpret_cast<const uint8_t* const*>(frag_inst + 0x1A8ull);
                        if (!ftype || reinterpret_cast<uintptr_t>(ftype) < 0x10000ull) {
                            ftype = *reinterpret_cast<const uint8_t* const*>(frag_inst + 0x1A0ull);
                        }
                        if (ftype && reinterpret_cast<uintptr_t>(ftype) >= 0x10000ull &&
                            reinterpret_cast<uintptr_t>(ftype) < 0x00007FFFFFFFFFFFull) {
                            try_collect_from_arch(*reinterpret_cast<const uint8_t* const*>(ftype + 0x18ull));
                        }
                    }
                }
                // 2) Live dynamic entity component at [c_ent + 0x28] (verified at 0x00F5EF3A..0x00F5EF4B & 0x0501D6C1):
                //    [c_ent + 0x28] -> [+0x08] (phInst*) -> [+0x18] (phArchetype*) -> [+0x18] (phBound*)!
                if (out.mat_count == 0) {
                    const uint8_t* dyn_comp = *reinterpret_cast<const uint8_t* const*>(c_ent + 0x28ull);
                    if (dyn_comp && reinterpret_cast<uintptr_t>(dyn_comp) >= 0x10000ull &&
                        reinterpret_cast<uintptr_t>(dyn_comp) < 0x00007FFFFFFFFFFFull &&
                        (reinterpret_cast<uintptr_t>(dyn_comp) & 7ull) == 0ull) {
                        const uint8_t* ph_inst = *reinterpret_cast<const uint8_t* const*>(dyn_comp + 0x08ull);
                        if (ph_inst && reinterpret_cast<uintptr_t>(ph_inst) >= 0x10000ull &&
                            reinterpret_cast<uintptr_t>(ph_inst) < 0x00007FFFFFFFFFFFull &&
                            (reinterpret_cast<uintptr_t>(ph_inst) & 7ull) == 0ull) {
                            try_collect_from_arch(*reinterpret_cast<const uint8_t* const*>(ph_inst + 0x18ull));
                        }
                    }
                }
                // 3) Un-instanced CDummyObject / CBuilding / sleeping CObject: TLS-free CBaseModelInfo physics archetype lookup
                if (out.mat_count == 0) {
                    const uint8_t* model_info = *reinterpret_cast<const uint8_t* const*>(c_ent + 0x20);
                    try_collect_from_arch(get_model_ph_arch_any_thread_seh(api, model_info));
                }
                if (out.mat_count == 0 && etype == 4 && api.has_obj_inline_ph) {
                    const uint8_t* ph_bound = *reinterpret_cast<const uint8_t* const*>(c_ent + 0x4A0ull + 0x140ull);
                    if (ph_bound && reinterpret_cast<uintptr_t>(ph_bound) >= 0x10000ull &&
                        reinterpret_cast<uintptr_t>(ph_bound) < 0x00007FFFFFFFFFFFull) {
                        collect_phbound_materials_recursive(game_base, ph_mgr, ph_bound, 0, out);
                    }
                }
            }
        }
        if (out.mat_door_surface && !out.tag_atm && !out.has_electronic_material()) {
            out.is_door = true;
            return false;
        }
        // Inspect ModelAudioCollisionSettings
        if (api.get_aud_col) {
            const uint8_t* aud_col = api.get_aud_col(c_ent, -1);
            if (aud_col && reinterpret_cast<uintptr_t>(aud_col) >= 0x10000) {
                out.aud_mat_a = *reinterpret_cast<const uint32_t*>(aud_col + 0x74);
                out.aud_mat_b = *reinterpret_cast<const uint32_t*>(aud_col + 0x7C);
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void probe_cent_phbound_seh(uintptr_t game_base, uint8_t* acent, uintptr_t& out_pb, uint8_t& out_btype, uintptr_t& out_fn58) {
    out_pb = 0;
    out_btype = 0xFF;
    out_fn58 = 0;
    if (!game_base || !acent) return;
    const auto& api_a = adapter::api();
    __try {
        const uint8_t* pb = api_a.get_entity_ph_bound ? api_a.get_entity_ph_bound(acent) : nullptr;
        if (!pb) {
            const uint8_t* mi = *reinterpret_cast<const uint8_t* const*>(acent + 0x20);
            const uint8_t* arch = get_model_ph_arch_any_thread_seh(api_a, mi);
            if (arch && reinterpret_cast<uintptr_t>(arch) >= 0x10000ull) {
                pb = *reinterpret_cast<const uint8_t* const*>(arch + 0x18);
            }
        }
        if (pb && reinterpret_cast<uintptr_t>(pb) >= 0x10000ull) {
            out_pb = reinterpret_cast<uintptr_t>(pb);
            out_btype = pb[0x10];
            const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(pb);
            if (adapter::is_in_game_image(game_base, vt)) {
                const uintptr_t f58 = *reinterpret_cast<const uintptr_t*>(vt + 0x58ull);
                if (adapter::is_in_game_image(game_base, f58)) out_fn58 = f58 - game_base;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool inspect_electronic_obj_seh(uintptr_t game_base, const Entity& obj, ElecObjSignals& out) {
    out = ElecObjSignals{};
    if (!game_base || (!obj.a && !obj.b)) return false;
    __try {
        const auto& api = adapter::api();
        if (!api.resolve_entity) return false;
        const uint64_t raw[2] = {obj.a, obj.b};
        uint8_t* c_ent = api.resolve_entity(raw);
        if (!c_ent) return false;
        return inspect_electronic_cent_seh(game_base, c_ent, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct RawWorldPropCand {
    uint8_t* c_ent = nullptr;
    Vector3  pos{};
    float    d2 = 0.0f;
    uint8_t  etype = 0;
};

struct WorldPropQueryCtx {
    const adapter::Api* api = nullptr;
    Vector3 center{};
    float max_r2 = 0.0f;
    RawWorldPropCand* out = nullptr;
    int count = 0;
    int cap = 0;
    uintptr_t* seen_ht = nullptr;
    uint32_t seen_mask = 0;
    int worst_i = -1;
    float worst_d2 = -1.0f;
    bool objects_only = false;
};

static inline bool wp_seen_insert(WorldPropQueryCtx& ctx, uint8_t* c_ent) {
    if (!ctx.seen_ht || ctx.seen_mask == 0u) return false;
    const uintptr_t key = reinterpret_cast<uintptr_t>(c_ent);
    uint32_t h = static_cast<uint32_t>((key >> 4u) ^ (key >> 16u)) * 2654435761u;
    uint32_t slot = h & ctx.seen_mask;
    for (uint32_t probe = 0; probe < 16u; ++probe) {
        const uintptr_t cur = ctx.seen_ht[slot];
        if (cur == key) return true; // already seen
        if (cur == 0u) {
            ctx.seen_ht[slot] = key;
            return false;
        }
        slot = (slot + 1u) & ctx.seen_mask;
    }
    return false;
}

void push_world_prop_cand_inline(WorldPropQueryCtx& ctx, uint8_t* c_ent) {
    if (!c_ent || reinterpret_cast<uintptr_t>(c_ent) < 0x10000ull ||
        reinterpret_cast<uintptr_t>(c_ent) >= 0x00007FFFFFFFFFFFull) {
        return;
    }
    const uint8_t etype = c_ent[0x30];
    if (ctx.objects_only) {
        if (etype != 4u) return;
    } else {
        // Never consider CPed (3); match the game's OBJECT::GET_CLOSEST_OBJECT_OF_TYPE filter (0x029DE8A9: 0x9036 >> ([c_ent+0xB4]>>1))
        if (etype == 3u) return;
        const uint32_t btype = (static_cast<uint32_t>(c_ent[0xB4]) >> 1u) & 0x1Fu;
        const bool is_prop_type = (((0x9036u >> btype) & 1u) != 0u) || (etype == 4u || etype == 5u || etype == 1u);
        if (!is_prop_type) return;
    }
    if (*reinterpret_cast<const uint16_t*>(c_ent + 0xC0) == 12u ||
        *reinterpret_cast<const uint16_t*>(c_ent + 0xC2) == 12u) {
        return;
    }
    if (!ctx.objects_only) {
        const uint8_t* model_info = *reinterpret_cast<const uint8_t* const*>(c_ent + 0x20);
        if (!model_info || reinterpret_cast<uintptr_t>(model_info) < 0x10000ull ||
            reinterpret_cast<uintptr_t>(model_info) >= 0x00007FFFFFFFFFFFull) {
            return;
        }
        // Filter out giant MLO room shells, walls, sidewalks, and buildings by bounding-box extents right at the octree callback,
        // so static CBuilding / CDummyObject ATM kiosks and wall ATM bezels (<= 3.6m) are kept without crowding raw_cands!
        const float* mn = reinterpret_cast<const float*>(model_info + 0x30);
        const float* mx = reinterpret_cast<const float*>(model_info + 0x40);
        const float sx = std::fabs(mx[0] - mn[0]);
        const float sy = std::fabs(mx[1] - mn[1]);
        const float sz = std::fabs(mx[2] - mn[2]);
        const float min_dim = (std::min)(sx, (std::min)(sy, sz));
        const float max_dim = (std::max)(sx, (std::max)(sy, sz));
        if (!std::isfinite(sx + sy + sz) || min_dim < 0.024f || max_dim < 0.10f ||
            sx > 3.60f || sy > 3.60f || sz > 3.60f) {
            return;
        }
    }
    alignas(16) float wpos[4]{};
    ctx.api->sector_to_world(c_ent + 0x70, wpos);
    if (!std::isfinite(wpos[0] + wpos[1] + wpos[2]) || (wpos[0] == 0.0f && wpos[1] == 0.0f && wpos[2] == 0.0f)) return;
    const float dx = wpos[0] - ctx.center.x, dy = wpos[1] - ctx.center.y, dz = wpos[2] - ctx.center.z;
    const float d2 = dx * dx + dy * dy + dz * dz;
    if (d2 > ctx.max_r2) return;
    if (wp_seen_insert(ctx, c_ent)) return;
    if (ctx.count < ctx.cap) {
        const int idx = ctx.count++;
        ctx.out[idx] = RawWorldPropCand{c_ent, Vector3{wpos[0], wpos[1], wpos[2]}, d2, etype};
        if (d2 > ctx.worst_d2) {
            ctx.worst_d2 = d2;
            ctx.worst_i = idx;
        }
    } else if (ctx.worst_i >= 0 && d2 < ctx.worst_d2) {
        ctx.out[ctx.worst_i] = RawWorldPropCand{c_ent, Vector3{wpos[0], wpos[1], wpos[2]}, d2, etype};
        int wi = 0;
        float wd2 = ctx.out[0].d2;
        for (int i = 1; i < ctx.count; ++i) {
            if (ctx.out[i].d2 > wd2) {
                wd2 = ctx.out[i].d2;
                wi = i;
            }
        }
        ctx.worst_i = wi;
        ctx.worst_d2 = wd2;
    }
}

uint8_t __fastcall world_prop_octree_cb(uint8_t* c_ent, void* user_ctx) {
    if (c_ent && user_ctx) {
        push_world_prop_cand_inline(*static_cast<WorldPropQueryCtx*>(user_ctx), c_ent);
    }
    return 1u;
}

// Isolated per-source SEH helpers so a fault in ONE pool or octree query NEVER wipes out props found by the others!
void collect_octree_props_seh(WorldPropQueryCtx& ctx, const Vector3& center, float radius) {
    if (!ctx.api->for_all_world_ent || !ctx.api->world_rep_root) return;
    __try {
        alignas(16) uint8_t qvol[0x60]{};
        auto* mn = reinterpret_cast<float*>(qvol + 0x00);
        auto* mx = reinterpret_cast<float*>(qvol + 0x10);
        auto* cr = reinterpret_cast<float*>(qvol + 0x20);
        mn[0] = center.x - radius; mn[1] = center.y - radius; mn[2] = center.z - radius; mn[3] = 0.0f;
        mx[0] = center.x + radius; mx[1] = center.y + radius; mx[2] = center.z + radius; mx[3] = radius * 2.0f;
        cr[0] = center.x;          cr[1] = center.y;          cr[2] = center.z;          cr[3] = radius;
        *reinterpret_cast<uint64_t*>(qvol + 0x50) = 0ull;
        *reinterpret_cast<uint64_t*>(qvol + 0x58) = 0x0000000100000000ull;
        ctx.api->for_all_world_ent(qvol, &world_prop_octree_cb, &ctx, 0x10u, ctx.api->world_rep_root, 3u, 1u, 0u, 0x20u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void collect_entity_pool_props_seh(WorldPropQueryCtx& ctx, const uint8_t* const* p_pool, int32_t max_reasonable) {
    if (!p_pool) return;
    __try {
        const uint8_t* pool = *p_pool;
        if (!pool || reinterpret_cast<uintptr_t>(pool) < 0x10000ull) return;
        uint8_t* base_arr       = *reinterpret_cast<uint8_t* const*>(pool + 0x00);
        const uint32_t stride   = *reinterpret_cast<const uint32_t*>(pool + 0x08);
        const int32_t  max_cnt  = *reinterpret_cast<const int32_t*>(pool + 0x0C);
        const uint32_t* flags   = *reinterpret_cast<const uint32_t* const*>(pool + 0x28);
        const uint32_t used_m   = *reinterpret_cast<const uint32_t*>(pool + 0x30);
        if (!base_arr || !flags || max_cnt <= 0 || max_cnt > max_reasonable || used_m == 0u) return;
        if (stride >= 16u && stride < 0x80u) {
            // Indirect pointer pool (e.g. CObjectPool, stride=16 -> [slot+8] & ~0xF)
            for (int32_t i = 0; i < max_cnt; ++i) {
                if ((flags[i] & used_m) != used_m) continue;
                const uint64_t raw_p = *reinterpret_cast<const uint64_t*>(base_arr + static_cast<size_t>(i) * stride + 8ull);
                auto* c_ent = reinterpret_cast<uint8_t*>(raw_p & ~0xFULL);
                push_world_prop_cand_inline(ctx, c_ent);
            }
        } else if (stride >= 0x80u && stride <= 0x1000u) {
            // Inline entity storage pool (CDummyObjectPool / CBuildingPool)
            for (int32_t i = 0; i < max_cnt; ++i) {
                if ((flags[i] & used_m) != used_m) continue;
                uint8_t* c_ent = base_arr + static_cast<size_t>(i) * stride;
                push_world_prop_cand_inline(ctx, c_ent);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Sweeps the game's fwWorldRepMulti spatial octree + CObjectPool (O(log N) + small dynamic pool, O(1) hash dedup)
// instead of brute-forcing 393,216 CDummyObjectPool + CBuildingPool slots across the entire map every 1.6s!
int collect_nearby_world_props_seh(uintptr_t game_base, const Vector3& center, float radius,
                                   RawWorldPropCand* out_arr, int max_out, bool objects_only = false) {
    if (!game_base || !out_arr || max_out <= 0) return 0;
    const auto& api = adapter::api();
    if (!api.sector_to_world) return 0;
    constexpr uint32_t kHtSize = 4096u;
    uintptr_t seen_ht[kHtSize]{};
    WorldPropQueryCtx ctx{&api, center, radius * radius, out_arr, 0, max_out, seen_ht, kHtSize - 1u, -1, -1.0f, objects_only};
    if (!objects_only) {
        collect_octree_props_seh(ctx, center, radius);
    }
    collect_entity_pool_props_seh(ctx, api.p_obj_pool, 65536);
    return ctx.count;
}

// Guard against fwScriptGuid pool exhaustion (game+0xD3BBEF int3 assert inside 0x00D3BB00).
// Pool pointer sits at game_base + 0x098F84A0 (+0x0C capacity, +0x10 active count).
static bool has_script_guid_headroom_seh(uint32_t min_free = 128u) {
    const uintptr_t gbase = adapter::game_base_addr();
    if (!gbase) return true;
    __try {
        const uint8_t* pool = *reinterpret_cast<const uint8_t* const*>(gbase + 0x098F84A0ull);
        if (!pool || reinterpret_cast<uintptr_t>(pool) < 0x10000ull ||
            reinterpret_cast<uintptr_t>(pool) >= 0x00007FFFFFFFFFFFull) {
            return true;
        }
        const uint32_t cap  = *reinterpret_cast<const uint32_t*>(pool + 0x0C);
        const uint32_t used = *reinterpret_cast<const uint32_t*>(pool + 0x10);
        if (cap == 0u || cap > 2000000u) return true;
        return (used + min_free) < cap;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

bool read_cent_model_dims_seh(uint8_t* c_ent, uint64_t& out_mkey,
                              float& out_sx, float& out_sy, float& out_sz, float& out_min_z,
                              bool& out_not_carriable) {
    out_mkey = 0;
    out_sx = out_sy = out_sz = out_min_z = 0.0f;
    out_not_carriable = true;
    if (!c_ent || reinterpret_cast<uintptr_t>(c_ent) < 0x10000ull) return false;
    __try {
        const auto& api = adapter::api();
        const uint8_t* mi = *reinterpret_cast<const uint8_t* const*>(c_ent + 0x20);
        if (!mi || reinterpret_cast<uintptr_t>(mi) < 0x10000ull) return false;
        const float* mn = reinterpret_cast<const float*>(mi + 0x30);
        const float* mx = reinterpret_cast<const float*>(mi + 0x40);
        const float sx = std::fabs(mx[0] - mn[0]);
        const float sy = std::fabs(mx[1] - mn[1]);
        const float sz = std::fabs(mx[2] - mn[2]);
        if (!std::isfinite(sx + sy + sz) || (sx <= 0.01f && sy <= 0.01f && sz <= 0.01f) ||
            sx >= 20.0f || sy >= 20.0f || sz >= 20.0f) {
            return false;
        }
        out_sx = sx;
        out_sy = sy;
        out_sz = sz;
        out_min_z = mn[2];
        if (c_ent[0x30] == 4) {
            out_not_carriable = (c_ent[0xED] & 1u) == 0u;
        }
        if (api.lookup_model_key) {
            const uint32_t midx = (*reinterpret_cast<const uint32_t*>(mi + 0x5C)) & 0x3FFFFFu;
            if (midx != 0x3FFFFFu) {
                const uint8_t* entry = api.lookup_model_key(midx);
                if (entry && reinterpret_cast<uintptr_t>(entry) >= 0x10000ull) {
                    out_mkey = *reinterpret_cast<const uint64_t*>(entry + 0x60);
                }
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// the game's exact 0x04C200C2..0x04C200F2 promotion + script GUID creation from OBJECT::GET_CLOSEST_OBJECT_OF_TYPE:
// called ONLY on matched electronics / radio-speaker targets (never on background clutter).
bool promote_c_entity_to_script_handle_seh(uint8_t* c_ent, Entity& out_ent) {
    out_ent = Entity{};
    if (!c_ent || reinterpret_cast<uintptr_t>(c_ent) < 0x10000ull) return false;
    if (!has_script_guid_headroom_seh(128u)) return false;
    const auto& api = adapter::api();
    if (!api.entity_to_guid) return false;
    __try {
        const uint8_t* mi = *reinterpret_cast<const uint8_t* const*>(c_ent + 0x20);
        if (mi && reinterpret_cast<uintptr_t>(mi) >= 0x10000ull &&
            *reinterpret_cast<void* const*>(c_ent + 0x28) == nullptr &&
            (mi[0x84] & 0x08u) != 0 && api.promote_entity) {
            api.promote_entity(c_ent, 3u);
        }
        alignas(16) uint64_t raw[2]{0, 0};
        api.entity_to_guid(c_ent, raw, 2u);
        out_ent.a = raw[0];
        out_ent.b = raw[1];
        return out_ent.valid();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_ent = Entity{};
        return false;
    }
}

ElecDeviceKind match_electronic_scenario_hash(uint32_t h) {
    if (h == 0u || h == 0x6C8555B7u) return ElecDeviceKind::None;
    switch (h) {
        // ATM
        case 0x2ED50331u: // PROP_HUMAN_ATM
        case 0xDC96931Cu: // WORLD_HUMAN_ATM
        case 0xA29ECA01u: // WORLD_HUMAN_STAND_ATM
        case 0xF2D19076u: // PROP_HUMAN_STAND_ATM
        case 0xDF76E2C7u: // PROP_HUMAN_ATM_KIOSK
        case 0xC2827E0Eu: // WORLD_HUMAN_ATM_KIOSK
            return ElecDeviceKind::AtmKiosk;
        // Cashier / Cash Register / Till
        case 0xFF1FEF8Du: // PROP_HUMAN_CASHIER
        case 0x318EC5EDu: // WORLD_HUMAN_CASHIER
        case 0xB63CCCC4u: // WORLD_HUMAN_STAND_CASHIER
        case 0xD2A7935Fu: // WORLD_HUMAN_SHOP_KEEPER
        case 0x98D08FE2u: // PROP_HUMAN_REGISTER
        case 0x10539023u: // PROP_HUMAN_CASH_REGISTER
        case 0x73779F16u: // PROP_HUMAN_TILL
        case 0x78AF5E54u: // WORLD_HUMAN_TILL
        case 0x8E0ECEF9u: // PROP_HUMAN_STORE_CLERK
        case 0xDE31B607u: // WORLD_HUMAN_STORE_CLERK
            return ElecDeviceKind::PosRegister;
        // Vending Machine
        case 0xFA0E9F28u: // PROP_HUMAN_VENDING
        case 0x6CD0CDDBu: // PROP_HUMAN_VENDING_MACHINE
        case 0xDABB1840u: // WORLD_HUMAN_VENDING
        case 0x8E852BF1u: // WORLD_HUMAN_VENDING_MACHINE
        case 0x3340E9AFu: // PROP_HUMAN_DRINK_VENDING
        case 0xE27FC7D9u: // PROP_HUMAN_SNACK_VENDING
            return ElecDeviceKind::Vending;
        // Arcade / Jukebox
        case 0x514C54DDu: // PROP_HUMAN_ARCADE
        case 0x296239EBu: // PROP_HUMAN_ARCADE_MACHINE
        case 0x2F28040Bu: // WORLD_HUMAN_ARCADE
        case 0x185E2558u: // PROP_HUMAN_JUKEBOX
        case 0x49CE0257u: // WORLD_HUMAN_JUKEBOX
            return ElecDeviceKind::Arcade;
        // Club DJ Booth
        case 0x2F5A7ADEu: // WORLD_HUMAN_DJ
        case 0xF2A2FB66u: // PROP_HUMAN_DJ
        case 0xB2EC3E59u: // WORLD_HUMAN_CLUB_DJ
        case 0xF19F5E4Eu: // PROP_HUMAN_CLUB_DJ
            return ElecDeviceKind::DjEquipment;
        // Computer / Terminal
        case 0xB98615D1u: // PROP_HUMAN_SEAT_COMPUTER
        case 0x69BE6ABFu: // PROP_HUMAN_SEAT_COMPUTER_LOW
        case 0x4478231Au: // PROP_HUMAN_COMPUTER
        case 0xE6096E88u: // WORLD_HUMAN_COMPUTER
        case 0x2424BF37u: // PROP_HUMAN_STAND_COMPUTER
            return ElecDeviceKind::Computer;
        default:
            break;
    }
    // Also match the game per-domain string hashes (0x04FC2180) across all active hash domains!
    struct DomScenEntry { uint32_t hash; ElecDeviceKind kind; };
    static std::vector<DomScenEntry> s_dom_entries;
    static bool s_dom_built = false;
    if (!s_dom_built) {
        const auto& api = adapter::api();
        if (api.hash_str_domain) {
            s_dom_built = true;
            struct NamedScen { const char* name; ElecDeviceKind kind; };
            static constexpr NamedScen kScenNames[] = {
                {"PROP_HUMAN_ATM", ElecDeviceKind::AtmKiosk},
                {"WORLD_HUMAN_ATM", ElecDeviceKind::AtmKiosk},
                {"WORLD_HUMAN_STAND_ATM", ElecDeviceKind::AtmKiosk},
                {"PROP_HUMAN_STAND_ATM", ElecDeviceKind::AtmKiosk},
                {"PROP_HUMAN_ATM_KIOSK", ElecDeviceKind::AtmKiosk},
                {"WORLD_HUMAN_ATM_KIOSK", ElecDeviceKind::AtmKiosk},
                {"ATM", ElecDeviceKind::AtmKiosk},
                {"PROP_HUMAN_CASHIER", ElecDeviceKind::PosRegister},
                {"WORLD_HUMAN_CASHIER", ElecDeviceKind::PosRegister},
                {"WORLD_HUMAN_STAND_CASHIER", ElecDeviceKind::PosRegister},
                {"WORLD_HUMAN_SHOP_KEEPER", ElecDeviceKind::PosRegister},
                {"PROP_HUMAN_REGISTER", ElecDeviceKind::PosRegister},
                {"PROP_HUMAN_CASH_REGISTER", ElecDeviceKind::PosRegister},
                {"PROP_HUMAN_TILL", ElecDeviceKind::PosRegister},
                {"PROP_HUMAN_VENDING", ElecDeviceKind::Vending},
                {"PROP_HUMAN_VENDING_MACHINE", ElecDeviceKind::Vending},
                {"WORLD_HUMAN_VENDING", ElecDeviceKind::Vending},
                {"PROP_HUMAN_ARCADE", ElecDeviceKind::Arcade},
                {"PROP_HUMAN_JUKEBOX", ElecDeviceKind::Arcade},
                {"WORLD_HUMAN_DJ", ElecDeviceKind::DjEquipment},
                {"PROP_HUMAN_DJ", ElecDeviceKind::DjEquipment},
                {"PROP_HUMAN_SEAT_COMPUTER", ElecDeviceKind::Computer},
                {"PROP_HUMAN_COMPUTER", ElecDeviceKind::Computer},
            };
            s_dom_entries.reserve(512);
            __try {
                for (uint32_t dom = 0; dom < 20u; ++dom) {
                    for (const auto& ns : kScenNames) {
                        const uint32_t dh = api.hash_str_domain(dom, ns.name);
                        if (dh != 0u && dh != 0x6C8555B7u) {
                            s_dom_entries.push_back({dh, ns.kind});
                        }
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }
    for (const auto& e : s_dom_entries) {
        if (e.hash == h) return e.kind;
    }
    return ElecDeviceKind::None;
}

struct VerifiedScenProp {
    uintptr_t c_ent = 0;
    ElecDeviceKind kind = ElecDeviceKind::None;
    Vector3 world_pos{};
    bool has_world_pos = false;
};

// Queries CScenarioManager ([0x0AB5D000] -> 0x0057B070 FindPointsInArea, verified at 0x044832EA..0x0448332E)
// for scenario points within `radius` that attach to a prop OR sit in world space directly in front of a bank wall ATM,
// with a whitelisted electronic scenario type hash (0x01D6ED60). Cooking/fryer/grill/sink/seating scenarios are never whitelisted.
int collect_electronic_scenario_props_seh(uintptr_t game_base, const Vector3& pos, float radius,
                                          VerifiedScenProp* out_arr, int max_out) {
    const auto& api = adapter::api();
    if (!game_base || !out_arr || max_out <= 0 || !api.find_scenarios || !api.get_scen_ent || !api.get_scen_hash ||
        !api.p_scen_mgr || !api.p_scen_info_mgr) {
        return 0;
    }
    __try {
        void* scen_mgr = *api.p_scen_mgr;
        void* info_mgr = *api.p_scen_info_mgr;
        if (!scen_mgr || !info_mgr) return 0;

        alignas(16) const float pos4[4] = {pos.x, pos.y, pos.z, 0.0f};
        alignas(16) const float rad4[4] = {radius, radius, radius, radius};
        uint8_t* pts[192]{};
        const int found = api.find_scenarios(scen_mgr, pos4, rad4, pts, 192u, 0u, 0u);
        if (found <= 0) return 0;
        const int cap = (found < 192) ? found : 192;
        static bool s_logged_scen_diag = false;
        int scen_diag_n = 0;
        int out_n = 0;
        for (int i = 0; i < cap && out_n < max_out; ++i) {
            const uint8_t* pt = pts[i];
            if (!pt || reinterpret_cast<uintptr_t>(pt) < 0x10000) continue;
            const uint16_t type_idx = *reinterpret_cast<const uint16_t*>(pt + 0x4C);
            const uint32_t sh = api.get_scen_hash(info_mgr, type_idx);
            uint8_t* raw_sc_ent = api.get_scen_ent(pt[0x1C], *reinterpret_cast<void* const*>(pt + 0x20));
            const ElecDeviceKind kind = match_electronic_scenario_hash(sh);
            if (kind == ElecDeviceKind::None) continue;

            uint8_t* c_ent = raw_sc_ent;
            if (c_ent && (reinterpret_cast<uintptr_t>(c_ent) < 0x10000ull || c_ent[0x30] == 3u)) {
                c_ent = nullptr;
            }
            Vector3 sp_pos{};
            bool have_sp_pos = false;
            // Verified at 0x044833BB -> 0x01B258C0: [pt + 0x10] packs the 64-bit script ScenarioPoint handle {u32 lo, u32 hi}
            const uint32_t sp_lo = *reinterpret_cast<const uint32_t*>(pt + 0x10);
            const uint32_t sp_hi = *reinterpret_cast<const uint32_t*>(pt + 0x14);
            if (sp_lo != 0u || sp_hi != 0u) {
                const Entity sp_ent{sp_lo, sp_hi};
                if (TASK::DOES_SCENARIO_POINT_EXIST(sp_ent) != FALSE) {
                    sp_pos = TASK::_GET_SCENARIO_POINT_COORDS(sp_ent, TRUE);
                    if (std::isfinite(sp_pos.x + sp_pos.y + sp_pos.z) &&
                        (sp_pos.x != 0.0f || sp_pos.y != 0.0f || sp_pos.z != 0.0f)) {
                        have_sp_pos = true;
                    }
                }
            }
            if (!c_ent && !have_sp_pos) continue;
            out_arr[out_n++] = VerifiedScenProp{c_ent ? reinterpret_cast<uintptr_t>(c_ent) : 0ull, kind, sp_pos, have_sp_pos};
        }
        if (scen_diag_n > 0) s_logged_scen_diag = true;
        return out_n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

enum class SourceKind {
    StaticEmitter  = 1,
    RadioProp      = 2,
    Vehicle        = 3,
    ElectronicProp = 4,
    PedPhone       = 5,
};

struct DetectedSource {
    SourceKind kind = SourceKind::StaticEmitter;
    uint64_t key = 0;         // emitter_def ptr or entity lo
    uint64_t env_key = 0;     // interior/environment group (for static emitters)
    int      venue_id = 0;    // INTERIOR::GET_INTERIOR_AT_COORDS (exact building/venue MLO id, 0 = outdoors)
    uint64_t ent_hi = 0;      // entity hi (for RadioProp / Vehicle / ElectronicProp / PedPhone)
    uint64_t stable_id = 0;   // persistent ID for RadioProp/ElectronicProp so rotating ITEMSET handles never reset hold
    Vector3 world_pos{};
    Vector3 raw_pos{};
    float dist_m = 0.0f;
    float sx = 0.5f, sy = 0.5f;
    bool on_screen = false;
    bool virtual_pos = false; // indoor/static emitter without explicit header coords
    bool hijacked = false;
    bool armed = false;       // PedPhone armed countdown active
    float fuse_rem_s = 0.0f;  // remaining seconds until PedPhone detonation
    uint32_t station_hash = 0;
    uint32_t model_hash = 0;
    const char* label = "AUDIO SOURCE";
};

struct ArmedPedPhone {
    Entity ped{};
    ULONGLONG armed_at_ms = 0;
    ULONGLONG detonate_at_ms = 0;
    Vector3 last_pos{};
    Hash scen_hash = 0;
    uint8_t stage = 0;
    bool pinged_intro = false;
    bool pinged_warn = false;
    uint8_t hand = 0;              // 0 unknown, 1 right, 2 left (phone prop hand)
    ULONGLONG hand_probe_tick = 0;
    bool gore_done = false;        // detonation phase started; explosion + kill follow at kill_at_ms
    bool arm_detached = false;     // true once 0x033A8E00 reports non-zero limb mask
    ULONGLONG kill_at_ms = 0;
    Vector3 boom_pos{};
    bool held_phone_at_arm = false; // ped was already holding a phone: never re-task or flip hands
    uint8_t phone_mode = 1;         // 1 = text/look at phone in hand (arm gore), 2 = phone call to ear ("Hello?" -> head gore)
    bool is_seated = false;         // seated in booth/chair/stool/vehicle: never force-stand via CLEAR_PED_TASKS
    bool phone_drawn = false;       // true ONLY once a real phone prop/hand-raise is visibly drawn out of pocket
    bool ever_phone_drawn = false;  // latches true once ped draws phone so fallback never loops/re-draws after put-away
    bool phone_at_ear = false;      // true ONLY once the drawn phone/hand physically reaches within <= 0.36m of SKEL_Head
    bool extended_ear_fuse = false; // extends ear-call fuse once upon phone draw so raise-to-ear + "Hello?" completes
    bool ear_hold_ensured = false;  // ensures >= 1.35s hold once phone physically reaches ear before decapitation
    bool said_hello = false;        // phone-call greeting speech triggered
    bool flee_reattached = false;   // single non-clearing in-motion phone attach if ped begins fleeing mid-countdown
    bool virus_infected = false;    // true when infected via iHack Virus Mode proximity contagion
    uintptr_t cped_ptr = 0;         // resolved CPed* for dead/immune tracking
    ULONGLONG last_antiflee_ms = 0;
    ULONGLONG last_ring_ping_ms = 0;
    ULONGLONG ear_reached_ms = 0;   // timestamp when drawn phone physically reached ear/head height
    bool two_handed_phone = false;  // true when both left & right hands are holding the phone prop
    bool ear_fallback_tried = false;
    uint8_t ring_bursts = 0;        // number of 3D incoming smartphone ringtone bursts played before answering
    uint8_t ring_variant = 0;       // per-ped deterministic smartphone ringtone style (0..2)
    uint8_t speech_lines_played = 0;// number of phone-conversation lines spoken while at ear
    ULONGLONG last_speech_ms = 0;   // timestamp of last phone-conversation speech trigger
    ULONGLONG last_vis_phone_ms = 0;// last timestamp a real visible phone prop was seen in hand
    ULONGLONG last_ear_vis_ms = 0;  // last timestamp a visible phone prop was physically near ear/head
    bool standing_up_first = false; // true while a sitting/laying ped plays natural get-up anim before answering
    bool standup_nudge_sent = false;
    ULONGLONG stood_up_at_ms = 0;
    bool hand_fallback_tried = false;
    bool task_cfg_nudged = false;
};

struct VirusImmunePed {
    uint64_t lo = 0;
    uint64_t hi = 0;
    uintptr_t cped_ptr = 0;
    ULONGLONG at_ms = 0;
};

struct ArmedProp {
    Entity obj{};
    SourceKind kind = SourceKind::ElectronicProp;
    uint64_t key = 0;
    ULONGLONG armed_at_ms = 0;
    ULONGLONG detonate_at_ms = 0;
    Vector3 pos{};
    bool small_blast = false; // smaller explosion type (EXP_TAG_BULLET) for ATMs & Cash Registers / POS systems
    bool is_atm = false;      // offset blast outward onto the ATM front door/face instead of inside the cabinet
};

struct DetonatedProp {
    uint64_t lo = 0;
    uint64_t hi = 0;
    Vector3 pos{};
    ULONGLONG at_ms = 0;
};

std::vector<ArmedPedPhone> g_armed_ped_phones;
std::vector<VirusImmunePed> g_virus_immune_peds;
std::vector<ArmedProp> g_armed_props;
std::vector<DetonatedProp> g_detonated_props;
Entity g_glowing_obj{};

struct HijackedEntity {
    uint64_t lo = 0;
    uint64_t hi = 0;
    Vector3  pos{};
    bool     has_pos = false;
    uint32_t orig_station = 0;
    uint64_t orig_station_ptr = 0;
    SourceKind kind = SourceKind::RadioProp;
    ULONGLONG last_enforce_ms = 0;
};

struct HijackedStatic {
    uint64_t key = 0;
    int      venue_id = 0;    // exact the game interior MLO id (0 = outdoors)
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    bool has_anchor = false;
    bool is_emitter = true;
    bool is_large_pa = false; // persisted across playback so multi-speaker PA venues never drop down after 60s
    uint32_t orig_station = 0; // original station hash for outdoor patio / building speaker clusters
};

std::vector<HijackedEntity> g_hijacked_ents;
std::vector<HijackedStatic> g_hijacked_statics;

// ---- Tiny uncompressed RGBA PNG writer (no external deps) ------------------------------------
uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

uint32_t adler32_calc(const uint8_t* data, size_t len) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < len; ++i) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

void push_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(uint8_t((v >> 24) & 0xFF));
    out.push_back(uint8_t((v >> 16) & 0xFF));
    out.push_back(uint8_t((v >> 8) & 0xFF));
    out.push_back(uint8_t(v & 0xFF));
}

void push_chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* payload, size_t len) {
    push_be32(out, uint32_t(len));
    size_t type_pos = out.size();
    out.insert(out.end(), type, type + 4);
    if (len > 0 && payload) out.insert(out.end(), payload, payload + len);
    uint32_t c = crc32_update(0, out.data() + type_pos, 4 + len);
    push_be32(out, c);
}

bool write_rgba_png(const std::wstring& path, int w, int h, const std::vector<uint8_t>& rgba) {
    if (rgba.size() != size_t(w) * size_t(h) * 4) return false;
    std::vector<uint8_t> raw;
    raw.reserve(size_t(h) * (1 + size_t(w) * 4));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0); // filter: None
        const uint8_t* row = &rgba[size_t(y) * size_t(w) * 4];
        raw.insert(raw.end(), row, row + size_t(w) * 4);
    }
    std::vector<uint8_t> zlib;
    zlib.push_back(0x78);
    zlib.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t chunk = std::min<size_t>(65535u, raw.size() - pos);
        const bool last = (pos + chunk >= raw.size());
        zlib.push_back(last ? 0x01 : 0x00);
        uint16_t len16 = uint16_t(chunk);
        uint16_t nlen16 = uint16_t(~len16);
        zlib.push_back(uint8_t(len16 & 0xFF));
        zlib.push_back(uint8_t((len16 >> 8) & 0xFF));
        zlib.push_back(uint8_t(nlen16 & 0xFF));
        zlib.push_back(uint8_t((nlen16 >> 8) & 0xFF));
        zlib.insert(zlib.end(), raw.data() + pos, raw.data() + pos + chunk);
        pos += chunk;
    }
    push_be32(zlib, adler32_calc(raw.data(), raw.size()));

    std::vector<uint8_t> png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr(13, 0);
    ihdr[0] = uint8_t((w >> 24) & 0xFF); ihdr[1] = uint8_t((w >> 16) & 0xFF);
    ihdr[2] = uint8_t((w >> 8) & 0xFF);  ihdr[3] = uint8_t(w & 0xFF);
    ihdr[4] = uint8_t((h >> 24) & 0xFF); ihdr[5] = uint8_t((h >> 16) & 0xFF);
    ihdr[6] = uint8_t((h >> 8) & 0xFF);  ihdr[7] = uint8_t(h & 0xFF);
    ihdr[8] = 8; ihdr[9] = 6; // 8-bit RGBA
    push_chunk(png, "IHDR", ihdr.data(), ihdr.size());
    push_chunk(png, "IDAT", zlib.data(), zlib.size());
    push_chunk(png, "IEND", nullptr, 0);

    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    bool ok = fwrite(png.data(), 1, png.size(), f) == png.size();
    fclose(f);
    return ok;
}

void build_music_marker_rgba(std::vector<uint8_t>& rgba, bool hijacked) {
    constexpr int S = 64;
    rgba.assign(size_t(S) * S * 4, 0);
    const float c = 31.5f;
    auto dist_seg = [](float px, float py, float ax, float ay, float bx, float by) -> float {
        float dx = bx - ax, dy = by - ay;
        float l2 = dx * dx + dy * dy;
        float t = (l2 > 0.0f) ? std::clamp(((px - ax) * dx + (py - ay) * dy) / l2, 0.0f, 1.0f) : 0.0f;
        float qx = ax + t * dx, qy = ay + t * dy;
        return std::sqrt((px - qx) * (px - qx) + (py - qy) * (py - qy));
    };
    auto in_note = [&](float u, float v) -> bool {
        if (dist_seg(u, v, 0.02f, -0.44f, 0.02f, 0.25f) <= 0.068f) return true;
        if (dist_seg(u, v, 0.02f, -0.44f, 0.34f, -0.26f) <= 0.068f) return true;
        if (dist_seg(u, v, 0.34f, -0.26f, 0.29f, -0.05f) <= 0.052f) return true;
        const float hx = (u + 0.12f), hy = (v - 0.27f);
        const float rx = hx * 0.90f + hy * 0.42f;
        const float ry = -hx * 0.42f + hy * 0.90f;
        return (rx * rx) / (0.21f * 0.21f) + (ry * ry) / (0.145f * 0.145f) <= 1.0f;
    };
    for (int y = 0; y < S; ++y) {
        for (int x = 0; x < S; ++x) {
            const float dx = float(x) - c, dy = float(y) - c;
            const float r = std::sqrt(dx * dx + dy * dy);
            const float disc_a = std::clamp((29.5f - r) / 1.1f + 0.5f, 0.0f, 1.0f);
            const float ring = (r >= 25.0f && r <= 28.5f) ? 1.0f : 0.0f;
            int hits = 0;
            for (int qy = 0; qy < 3; ++qy) {
                for (int qx = 0; qx < 3; ++qx) {
                    float u = ((float(x) + (float(qx) + 0.5f) / 3.0f - 0.5f) - c) / 26.0f;
                    float v = ((float(y) + (float(qy) + 0.5f) / 3.0f - 0.5f) - c) / 26.0f;
                    if (in_note(u, v)) ++hits;
                }
            }
            const float nw = float(hits) / 9.0f;
            const float br = hijacked ? 10.0f : 12.0f;
            const float bg = hijacked ? 36.0f : 22.0f;
            const float bb = hijacked ? 24.0f : 38.0f;
            const float ar = hijacked ? 66.0f : 38.0f;
            const float ag = hijacked ? 255.0f : 222.0f;
            const float ab = hijacked ? 175.0f : 255.0f;
            const float fg = std::max(nw, ring * 0.85f);
            const size_t idx = (size_t(y) * S + size_t(x)) * 4;
            rgba[idx + 0] = uint8_t(std::clamp(std::nearbyint(br * (1.0f - fg) + (nw * 255.0f + (1.0f - nw) * ar) * fg), 0.0f, 255.0f));
            rgba[idx + 1] = uint8_t(std::clamp(std::nearbyint(bg * (1.0f - fg) + (nw * 255.0f + (1.0f - nw) * ag) * fg), 0.0f, 255.0f));
            rgba[idx + 2] = uint8_t(std::clamp(std::nearbyint(bb * (1.0f - fg) + (nw * 255.0f + (1.0f - nw) * ab) * fg), 0.0f, 255.0f));
            rgba[idx + 3] = uint8_t(std::clamp(std::nearbyint(disc_a * 235.0f), 0.0f, 255.0f));
        }
    }
}

std::string wide_to_utf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(size_t(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

void build_ihack_reticle_logo_rgba(std::vector<uint8_t>& rgba, bool hijacked) {
    constexpr int S = 128;
    rgba.assign(size_t(S) * S * 4, 0);
    const float c = 63.5f;
    auto dist_seg = [](float px, float py, float ax, float ay, float bx, float by) -> float {
        float dx = bx - ax, dy = by - ay;
        float l2 = dx * dx + dy * dy;
        float t = (l2 > 0.0f) ? std::clamp(((px - ax) * dx + (py - ay) * dy) / l2, 0.0f, 1.0f) : 0.0f;
        float qx = ax + t * dx, qy = ay + t * dy;
        return std::sqrt((px - qx) * (px - qx) + (py - qy) * (py - qy));
    };
    auto in_ihack_glyph = [&](float u, float v) -> int {
        const float r = std::sqrt(u * u + v * v);
        if (r >= 0.64f && r <= 0.74f && (std::abs(u) > 0.22f && std::abs(v) > 0.22f)) return 1;
        if (r >= 0.42f && r <= 0.50f && std::abs(u) > std::abs(v) * 0.78f && std::abs(v) < 0.37f) return 1;
        if (dist_seg(u, v, 0.04f, -0.34f, 0.04f, 0.22f) <= 0.062f) return 2;
        if (dist_seg(u, v, 0.04f, -0.34f, 0.28f, -0.20f) <= 0.062f) return 2;
        if (dist_seg(u, v, 0.28f, -0.20f, 0.25f, -0.04f) <= 0.050f) return 2;
        const float hx = (u + 0.07f), hy = (v - 0.23f);
        const float rx = hx * 0.90f + hy * 0.42f;
        const float ry = -hx * 0.42f + hy * 0.90f;
        if ((rx * rx) / (0.185f * 0.185f) + (ry * ry) / (0.132f * 0.132f) <= 1.0f) return 2;
        return 0;
    };
    const float r1 = hijacked ? 56.0f : 32.0f, g1 = hijacked ? 255.0f : 230.0f, b1 = hijacked ? 176.0f : 255.0f;
    const float r2 = 255.0f, g2 = 255.0f, b2 = 255.0f;
    for (int y = 0; y < S; ++y) {
        for (int x = 0; x < S; ++x) {
            const float dx = float(x) - c, dy = float(y) - c;
            const float rad = std::sqrt(dx * dx + dy * dy);
            const float disc_a = std::clamp((60.5f - rad) / 1.4f + 0.5f, 0.0f, 1.0f);
            if (disc_a <= 0.0f) continue;

            // Smooth dark teal-to-navy circular app badge background + crisp outer rim
            const float grad_t = std::clamp((float(y) / float(S)), 0.0f, 1.0f);
            float br = 8.0f + 10.0f * (1.0f - grad_t);
            float bg = 24.0f + 34.0f * (1.0f - grad_t);
            float bb = 42.0f + 38.0f * (1.0f - grad_t);
            const float rim = std::clamp(1.0f - std::abs(rad - 57.5f) / 2.2f, 0.0f, 1.0f);
            br = br * (1.0f - rim * 0.85f) + r1 * (rim * 0.85f);
            bg = bg * (1.0f - rim * 0.85f) + g1 * (rim * 0.85f);
            bb = bb * (1.0f - rim * 0.85f) + b1 * (rim * 0.85f);

            int hit1 = 0, hit2 = 0;
            for (int qy = 0; qy < 3; ++qy) {
                for (int qx = 0; qx < 3; ++qx) {
                    const float u = ((float(x) + (float(qx) + 0.5f) / 3.0f - 0.5f) - c) / 50.0f;
                    const float v = ((float(y) + (float(qy) + 0.5f) / 3.0f - 0.5f) - c) / 50.0f;
                    const int g = in_ihack_glyph(u, v);
                    if (g == 1) ++hit1;
                    else if (g == 2) ++hit2;
                }
            }
            const float wt = std::min(1.0f, float(hit1 + hit2) / 9.0f);
            float fr = br, fg = bg, fb = bb;
            if (wt > 0.0f) {
                const float w1 = float(hit1) / float(hit1 + hit2);
                const float w2 = 1.0f - w1;
                const float gr = r1 * w1 + r2 * w2;
                const float gg = g1 * w1 + g2 * w2;
                const float gb = b1 * w1 + b2 * w2;
                fr = br * (1.0f - wt) + gr * wt;
                fg = bg * (1.0f - wt) + gg * wt;
                fb = bb * (1.0f - wt) + gb * wt;
            }
            const size_t idx = (size_t(y) * S + size_t(x)) * 4;
            rgba[idx + 0] = uint8_t(std::clamp(std::nearbyint(fr), 0.0f, 255.0f));
            rgba[idx + 1] = uint8_t(std::clamp(std::nearbyint(fg), 0.0f, 255.0f));
            rgba[idx + 2] = uint8_t(std::clamp(std::nearbyint(fb), 0.0f, 255.0f));
            rgba[idx + 3] = uint8_t(std::clamp(std::nearbyint(disc_a * 255.0f), 0.0f, 255.0f));
        }
    }
}

void build_overload_marker_rgba(std::vector<uint8_t>& rgba) {
    constexpr int S = 64;
    rgba.assign(size_t(S) * S * 4, 0);
    const float c = 31.5f;
    auto dist_seg = [](float px, float py, float ax, float ay, float bx, float by) -> float {
        float dx = bx - ax, dy = by - ay;
        float l2 = dx * dx + dy * dy;
        float t = (l2 > 0.0f) ? std::clamp(((px - ax) * dx + (py - ay) * dy) / l2, 0.0f, 1.0f) : 0.0f;
        float qx = ax + t * dx, qy = ay + t * dy;
        return std::sqrt((px - qx) * (px - qx) + (py - qy) * (py - qy));
    };
    auto in_bolt = [&](float u, float v) -> bool {
        if (dist_seg(u, v, 0.14f, -0.46f, -0.22f, 0.04f) <= 0.095f) return true;
        if (dist_seg(u, v, -0.22f, 0.04f, 0.22f, 0.04f) <= 0.085f) return true;
        if (dist_seg(u, v, 0.22f, 0.04f, -0.14f, 0.46f) <= 0.095f) return true;
        return false;
    };
    for (int y = 0; y < S; ++y) {
        for (int x = 0; x < S; ++x) {
            const float dx = float(x) - c, dy = float(y) - c;
            const float r = std::sqrt(dx * dx + dy * dy);
            const float disc_a = std::clamp((29.5f - r) / 1.1f + 0.5f, 0.0f, 1.0f);
            const float ring = (r >= 25.0f && r <= 28.5f) ? 1.0f : 0.0f;
            int hits = 0;
            for (int qy = 0; qy < 3; ++qy) {
                for (int qx = 0; qx < 3; ++qx) {
                    float u = ((float(x) + (float(qx) + 0.5f) / 3.0f - 0.5f) - c) / 26.0f;
                    float v = ((float(y) + (float(qy) + 0.5f) / 3.0f - 0.5f) - c) / 26.0f;
                    if (in_bolt(u, v)) ++hits;
                }
            }
            const float nw = float(hits) / 9.0f;
            const float br = 44.0f, bg = 14.0f, bb = 10.0f;
            const float ar = 255.0f, ag = 92.0f, ab = 42.0f;
            const float fg = std::max(nw, ring * 0.90f);
            const size_t idx = (size_t(y) * S + size_t(x)) * 4;
            rgba[idx + 0] = uint8_t(std::clamp(std::nearbyint(br * (1.0f - fg) + (nw * 255.0f + (1.0f - nw) * ar) * fg), 0.0f, 255.0f));
            rgba[idx + 1] = uint8_t(std::clamp(std::nearbyint(bg * (1.0f - fg) + (nw * 230.0f + (1.0f - nw) * ag) * fg), 0.0f, 255.0f));
            rgba[idx + 2] = uint8_t(std::clamp(std::nearbyint(bb * (1.0f - fg) + (nw * 180.0f + (1.0f - nw) * ab) * fg), 0.0f, 255.0f));
            rgba[idx + 3] = uint8_t(std::clamp(std::nearbyint(disc_a * 238.0f), 0.0f, 255.0f));
        }
    }
}

void build_phone_marker_rgba(std::vector<uint8_t>& rgba, bool armed) {
    constexpr int S = 64;
    rgba.assign(size_t(S) * S * 4, 0);
    const float c = 31.5f;
    auto in_phone = [](float u, float v) -> bool {
        // Smartphone silhouette with screen cutout and bottom home dot
        const bool outer = (std::fabs(u) <= 0.27f && std::fabs(v) <= 0.44f);
        if (!outer) return false;
        const bool screen = (std::fabs(u) <= 0.19f && v >= -0.32f && v <= 0.26f);
        if (screen) {
            // Exclamation mark inside screen
            if (std::fabs(u) <= 0.045f && v >= -0.22f && v <= 0.06f) return true;
            if (std::fabs(u) <= 0.045f && v >= 0.13f && v <= 0.21f) return true;
            return false;
        }
        return true;
    };
    for (int y = 0; y < S; ++y) {
        for (int x = 0; x < S; ++x) {
            const float dx = float(x) - c, dy = float(y) - c;
            const float r = std::sqrt(dx * dx + dy * dy);
            const float disc_a = std::clamp((29.5f - r) / 1.1f + 0.5f, 0.0f, 1.0f);
            const float ring = (r >= 25.0f && r <= 28.5f) ? 1.0f : 0.0f;
            int hits = 0;
            for (int qy = 0; qy < 3; ++qy) {
                for (int qx = 0; qx < 3; ++qx) {
                    float u = ((float(x) + (float(qx) + 0.5f) / 3.0f - 0.5f) - c) / 26.0f;
                    float v = ((float(y) + (float(qy) + 0.5f) / 3.0f - 0.5f) - c) / 26.0f;
                    if (in_phone(u, v)) ++hits;
                }
            }
            const float nw = float(hits) / 9.0f;
            const float br = armed ? 52.0f : 38.0f;
            const float bg = armed ? 10.0f : 26.0f;
            const float bb = armed ? 12.0f : 8.0f;
            const float ar = armed ? 255.0f : 255.0f;
            const float ag = armed ? 48.0f : 190.0f;
            const float ab = armed ? 64.0f : 42.0f;
            const float fg = std::max(nw, ring * 0.90f);
            const size_t idx = (size_t(y) * S + size_t(x)) * 4;
            rgba[idx + 0] = uint8_t(std::clamp(std::nearbyint(br * (1.0f - fg) + (nw * 255.0f + (1.0f - nw) * ar) * fg), 0.0f, 255.0f));
            rgba[idx + 1] = uint8_t(std::clamp(std::nearbyint(bg * (1.0f - fg) + (nw * 255.0f + (1.0f - nw) * ag) * fg), 0.0f, 255.0f));
            rgba[idx + 2] = uint8_t(std::clamp(std::nearbyint(bb * (1.0f - fg) + (nw * 255.0f + (1.0f - nw) * ab) * fg), 0.0f, 255.0f));
            rgba[idx + 3] = uint8_t(std::clamp(std::nearbyint(disc_a * 238.0f), 0.0f, 255.0f));
        }
    }
}

void ensure_marker_textures() {
    if (g_tex_tried || g_mod_dir.empty()) return;
    g_tex_tried = true;
    const std::wstring sub = g_mod_dir + L"\\iMedia";
    CreateDirectoryW(sub.c_str(), nullptr);
    const std::wstring p_idle = sub + L"\\ihack_music.png";
    const std::wstring p_hack = sub + L"\\ihack_music_hacked.png";
    const std::wstring p_logo = sub + L"\\ihack_reticle_logo.png";
    const std::wstring p_ovl  = sub + L"\\ihack_overload.png";
    const std::wstring p_ph   = sub + L"\\ihack_phone.png";
    const std::wstring p_pha  = sub + L"\\ihack_phone_armed.png";
    auto file_exists = [](const std::wstring& p) -> bool {
        return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
    };
    std::vector<uint8_t> rgba;
    if (!file_exists(p_idle)) { build_music_marker_rgba(rgba, false); write_rgba_png(p_idle, 64, 64, rgba); }
    if (!file_exists(p_hack)) { build_music_marker_rgba(rgba, true); write_rgba_png(p_hack, 64, 64, rgba); }
    if (!file_exists(p_logo)) { build_ihack_reticle_logo_rgba(rgba, false); write_rgba_png(p_logo, 128, 128, rgba); }
    if (!file_exists(p_ovl))  { build_overload_marker_rgba(rgba); write_rgba_png(p_ovl, 64, 64, rgba); }
    if (!file_exists(p_ph))   { build_phone_marker_rgba(rgba, false); write_rgba_png(p_ph, 64, 64, rgba); }
    if (!file_exists(p_pha))  { build_phone_marker_rgba(rgba, true); write_rgba_png(p_pha, 64, 64, rgba); }
    g_tex_music = createTexture(wide_to_utf8(p_idle).c_str());
    g_tex_hacked = createTexture(wide_to_utf8(p_hack).c_str());
    g_tex_ihack_logo = createTexture(wide_to_utf8(p_logo).c_str());
    g_tex_overload = createTexture(wide_to_utf8(p_ovl).c_str());
    g_tex_phone = createTexture(wide_to_utf8(p_ph).c_str());
    g_tex_phone_armed = createTexture(wide_to_utf8(p_pha).c_str());

    // Build crisp 64x64 native-style circular (X) controller button & [R] keycap textures for the stacked prompt
    auto build_btn_cap = [&](bool is_x_btn, const std::wstring& out_path) -> int {
        if (file_exists(out_path)) {
            return createTexture(wide_to_utf8(out_path).c_str());
        }
        constexpr int S = 64;
        std::vector<uint8_t> px(size_t(S) * S * 4, 0);
        const float c = 31.5f;
        auto dseg = [](float x, float y, float ax, float ay, float bx, float by) {
            float dx = bx - ax, dy = by - ay;
            float l2 = dx * dx + dy * dy;
            float t = (l2 > 0.0f) ? std::clamp(((x - ax) * dx + (y - ay) * dy) / l2, 0.0f, 1.0f) : 0.0f;
            float qx = ax + t * dx, qy = ay + t * dy;
            return std::sqrt((x - qx) * (x - qx) + (y - qy) * (y - qy));
        };
        auto in_glyph = [&](float u, float v) -> bool {
            if (is_x_btn) {
                return dseg(u, v, -0.24f, -0.28f, 0.24f, 0.28f) <= 0.075f ||
                       dseg(u, v,  0.24f, -0.28f, -0.24f, 0.28f) <= 0.075f;
            }
            // 'R' glyph
            if (dseg(u, v, -0.20f, -0.28f, -0.20f, 0.28f) <= 0.070f) return true;
            if (dseg(u, v, -0.20f, -0.28f,  0.08f, -0.28f) <= 0.068f) return true;
            if (dseg(u, v, -0.20f,  0.00f,  0.08f,  0.00f) <= 0.068f) return true;
            if (u >= 0.02f) {
                const float cyb = -0.14f;
                const float rr = std::sqrt((u - 0.06f) * (u - 0.06f) + (v - cyb) * (v - cyb));
                if (rr >= 0.075f && rr <= 0.205f) return true;
            }
            if (dseg(u, v, 0.02f, 0.01f, 0.21f, 0.28f) <= 0.070f) return true;
            return false;
        };
        for (int y = 0; y < S; ++y) {
            for (int x = 0; x < S; ++x) {
                const float dx = float(x) - c, dy = float(y) - c;
                const float r = std::sqrt(dx * dx + dy * dy);
                float disc_a = 0.0f, rim = 0.0f;
                if (is_x_btn) {
                    disc_a = std::clamp((29.5f - r) / 1.2f + 0.5f, 0.0f, 1.0f);
                    rim = std::clamp(1.0f - std::abs(r - 27.2f) / 1.5f, 0.0f, 1.0f);
                } else {
                    const float qx = std::max(std::abs(dx) - 18.0f, 0.0f);
                    const float qy = std::max(std::abs(dy) - 18.0f, 0.0f);
                    const float sd = std::sqrt(qx * qx + qy * qy) - 8.0f;
                    disc_a = std::clamp(-sd / 1.2f + 0.5f, 0.0f, 1.0f);
                    rim = std::clamp(1.0f - std::abs(sd + 1.8f) / 1.4f, 0.0f, 1.0f);
                }
                if (disc_a <= 0.0f) continue;
                int gh = 0;
                for (int qy = 0; qy < 3; ++qy) {
                    for (int qx = 0; qx < 3; ++qx) {
                        const float u = ((float(x) + (float(qx) + 0.5f) / 3.0f - 0.5f) - c) / 26.0f;
                        const float v = ((float(y) + (float(qy) + 0.5f) / 3.0f - 0.5f) - c) / 26.0f;
                        if (in_glyph(u, v)) ++gh;
                    }
                }
                const float gw = float(gh) / 9.0f;
                const float fg = std::max(gw, rim * 0.82f);
                const float br = is_x_btn ? 20.0f : 235.0f;
                const float bg = is_x_btn ? 24.0f : 238.0f;
                const float bb = is_x_btn ? 30.0f : 242.0f;
                const float gr = is_x_btn ? 245.0f : 18.0f;
                const float gg = is_x_btn ? 248.0f : 20.0f;
                const float gb = is_x_btn ? 252.0f : 24.0f;
                const size_t idx = (size_t(y) * S + size_t(x)) * 4;
                px[idx + 0] = uint8_t(std::clamp(std::nearbyint(br * (1.0f - (is_x_btn ? fg : gw)) + gr * (is_x_btn ? fg : gw)), 0.0f, 255.0f));
                px[idx + 1] = uint8_t(std::clamp(std::nearbyint(bg * (1.0f - (is_x_btn ? fg : gw)) + gg * (is_x_btn ? fg : gw)), 0.0f, 255.0f));
                px[idx + 2] = uint8_t(std::clamp(std::nearbyint(bb * (1.0f - (is_x_btn ? fg : gw)) + gb * (is_x_btn ? fg : gw)), 0.0f, 255.0f));
                px[idx + 3] = uint8_t(std::clamp(std::nearbyint(disc_a * (is_x_btn ? 228.0f : 242.0f)), 0.0f, 255.0f));
            }
        }
        write_rgba_png(out_path, S, S, px);
        return createTexture(wide_to_utf8(out_path).c_str());
    };
    g_tex_btn_x = build_btn_cap(true,  sub + L"\\ihack_btn_x.png");
    g_tex_btn_r = build_btn_cap(false, sub + L"\\ihack_btn_r.png");
    if (g_log) {
        g_log("ihack: marker textures idle=%d hacked=%d logo=%d overload=%d phone=%d armed=%d",
              g_tex_music, g_tex_hacked, g_tex_ihack_logo, g_tex_overload, g_tex_phone, g_tex_phone_armed);
    }
}

// ---- Memory / Native helpers ----------------------------------------------------------------
bool readable_ptr(uint64_t p, size_t n) {
    return adapter::readable_mem(static_cast<uintptr_t>(p), n);
}

uint32_t entity_station_safe(uintptr_t game_base, uint64_t lo, uint64_t hi) {
    if (!game_base || (!lo && !hi)) return 0;
    const uint64_t raw[2] = {lo, hi};
    return adapter::query_entity_station_hash(raw);
}

uint32_t ihack_entity_target_hash() {
    return fm::kCustomHash;
}

struct VehTuneCmd {
    uint64_t station_ptr; // +0x00 audRadioStation*
    uint32_t track_idx;   // +0x08 0xFFFFFFFF
    uint32_t owner_id;    // +0x0C 0
    uint32_t priority;    // +0x10 8
    uint8_t  flag1;       // +0x14 1 (force / turn on)
    uint8_t  flag2;       // +0x15 1
    uint8_t  pad[2];      // +0x16
};

bool change_entity_station_safe(uintptr_t game_base, uint64_t lo, uint64_t hi, uint32_t station_hash, bool is_veh = false, uint64_t* inout_orig_station_ptr = nullptr) {
    if (!game_base || (!lo && !hi) || !station_hash) return false;
    Entity ent{lo, hi};
    if (!ent.valid() || ENTITY::DOES_ENTITY_EXIST(ent) == FALSE) return false;
    if (is_veh) {
        AUDIO::SET_VEH_HAS_NORMAL_RADIO(ent);
    }
    if (station_hash == fm::kCustomHash) {
        adapter::natives::set_entity_radio_volume(ent, 1.0f, FALSE); // keep hijacked club speakers & vehicles unmuted in combat!
    }
    const auto& api = adapter::api();
    const uintptr_t clone = fm::wheel_clone();
    const uint64_t target_ptr = (station_hash == fm::kCustomHash)
                                    ? static_cast<uint64_t>(clone)
                                    : (inout_orig_station_ptr ? *inout_orig_station_ptr : 0ull);
    if (target_ptr && api.resolve_entity) {
        const uint64_t raw[2] = {lo, hi};
        const uint32_t st_before = entity_station_safe(game_base, lo, hi);
        int path_used = 0; // 1 = static emitter ref, 2 = CEntity::GetRadioEntity (CVehicle / CObject / CPed)
        int32_t prev_prio = 0;
        int32_t use_prio = 100;
        __try {
            void* c_ent = api.resolve_entity(raw);
            if (c_ent) {
                alignas(16) uint8_t em_ref[16] = {};
                if (!is_veh && api.get_emitter_ref && api.get_emitter_st && api.tune_emitter &&
                    api.get_emitter_ref(c_ent, em_ref) != 0) {
                    alignas(16) VehTuneCmd cur{};
                    api.get_emitter_st(&cur, em_ref);
                    prev_prio = static_cast<int32_t>(cur.priority);
                    if (station_hash == fm::kCustomHash && inout_orig_station_ptr && *inout_orig_station_ptr == 0 &&
                        cur.station_ptr != 0 && cur.station_ptr != static_cast<uint64_t>(clone)) {
                        *inout_orig_station_ptr = cur.station_ptr;
                    }
                    use_prio = (prev_prio >= 100 && prev_prio < 0x7FFF0000) ? (prev_prio + 1) : 100;
                    alignas(16) VehTuneCmd cmd{};
                    cmd.station_ptr = target_ptr;
                    cmd.track_idx   = 0xFFFFFFFFu;
                    cmd.owner_id    = kIHackOwnerId;
                    cmd.priority    = static_cast<uint32_t>(use_prio);
                    cmd.flag1       = 0u;
                    cmd.flag2       = 0u;
                    api.tune_emitter(em_ref, &cmd);
                    path_used = 1;
                } else if (api.tune_veh_audio && (is_veh ? (api.get_veh_audio != nullptr || api.get_radio_ro != nullptr) : (api.get_radio_ro != nullptr))) {
                    // For CObject props (!is_veh), ALWAYS use read-only get_radio_ro (0x01BE5130) — NEVER get_veh_audio (0x0183B4C0),
                    // which calls 0x00224590 -> 0x0052A0C0 and allocates new audio entities in the fixed pool for non-radio clutter props!
                    void* r_aud = is_veh
                        ? (api.get_veh_audio ? api.get_veh_audio(c_ent) : api.get_radio_ro(c_ent))
                        : api.get_radio_ro(c_ent);
                    if (r_aud) {
                        if (station_hash == fm::kCustomHash && inout_orig_station_ptr && *inout_orig_station_ptr == 0) {
                            const uint64_t cur_st_ptr = *reinterpret_cast<const uint64_t*>(
                                reinterpret_cast<const uint8_t*>(r_aud) + 0x1C0);
                            if (cur_st_ptr != 0 && cur_st_ptr != static_cast<uint64_t>(clone)) {
                                *inout_orig_station_ptr = cur_st_ptr;
                            }
                        }
                        alignas(16) VehTuneCmd cmd{};
                        cmd.station_ptr = target_ptr;
                        cmd.track_idx   = 0xFFFFFFFFu;
                        cmd.owner_id    = is_veh ? 0u : kIHackOwnerId;
                        cmd.priority    = is_veh ? 8u : 100u;
                        cmd.flag1       = 1u;
                        cmd.flag2       = 0u; // 0 = instant switch (skip retune static/fade delay)
                        api.tune_veh_audio(r_aud, &cmd, 0ull);
                        path_used = 2;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            path_used = 0;
        }
        if (path_used != 0) {
            if (!is_veh && g_log) {
                g_log("ihack: prop direct tune path=%d prio=%d st 0x%08X -> 0x%08X (tgt=0x%08X)",
                      path_used, use_prio, st_before, entity_station_safe(game_base, lo, hi), station_hash);
            }
            return true;
        }
    }
    // Fallback: native AUDIO::_SET_STATIC_EMITTER_RADIO_STATION
    const uint32_t st_before = entity_station_safe(game_base, lo, hi);
    bool fb_ok = false;
    __try {
        fb_ok = adapter::natives::set_emitter_radio_station(ent, station_hash, TRUE);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        fb_ok = false;
    }
    if (!is_veh && fb_ok && g_log) {
        g_log("ihack: prop tune native ok=1 st 0x%08X -> 0x%08X (tgt=0x%08X)",
              st_before, entity_station_safe(game_base, lo, hi), station_hash);
    }
    return fb_ok;
}

bool decode_prompt_preview(const char* text, char* out, size_t cap) {
    if (!text || !out || cap < 4 || reinterpret_cast<uintptr_t>(text) < 0x10000) return false;
    uint8_t b[96]{};
    __try { std::memcpy(b, text, sizeof(b)); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (b[0] >= 0x20 && b[1] == 0 && b[2] >= 0x20 && b[3] == 0) {
        size_t k = 0;
        for (size_t i = 0; i + 1 < sizeof(b) && k + 1 < cap; i += 2) {
            if (b[i] == 0 && b[i + 1] == 0) break;
            out[k++] = (b[i] >= 0x20 && b[i] < 0x7F && b[i + 1] == 0) ? static_cast<char>(b[i]) : '?';
        }
        out[k] = '\0';
        return k > 0;
    }
    size_t k = 0;
    for (size_t i = 0; i < sizeof(b) && k + 1 < cap && b[i] != 0; ++i) {
        out[k++] = (b[i] >= 0x20 && b[i] < 0x7F) ? static_cast<char>(b[i]) : '?';
    }
    out[k] = '\0';
    return k > 0;
}

bool contains_ci(const char* hay, const char* needle) {
    if (!hay || !needle || !needle[0]) return false;
    for (size_t i = 0; hay[i] && i < 128; ++i) {
        size_t j = 0;
        while (needle[j] && hay[i + j]) {
            char a = hay[i + j], b = needle[j];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
            ++j;
        }
        if (!needle[j]) return true;
    }
    return false;
}

void __fastcall hk_prompt_set_text(void* prompt, const char* text) {
    // 0x508DB0's 2nd arg is a prompt handle/hash (not a C-string); text_hook.cpp already overrides
    // WAiNK's prompt text cleanly at the dictionary level. Never dereference `text` here!
    if (g_orig_prompt_set_text) {
        g_orig_prompt_set_text(prompt, text);
    }
}

uint8_t __fastcall hk_prompt_hold_done(int prompt_id) {
    const int mine = g_ihack_prompt_id.load(std::memory_order_relaxed);
    if (fm::ihack_is_intercepting_waink() && prompt_id != 0 && prompt_id != mine) {
        const int prev = g_waink_prompt_id.exchange(prompt_id, std::memory_order_relaxed);
        if (prev != prompt_id && g_log) {
            g_log("ihack: captured native WAiNK prompt_id=0x%X (suppressing WAiNK hold)", prompt_id);
        }
        return 0;
    }
    return g_orig_prompt_hold_done ? g_orig_prompt_hold_done(prompt_id) : 0;
}

void __fastcall hk_prompt_set_vis(int prompt_id, uint8_t visible) {
    const int waink = g_waink_prompt_id.load(std::memory_order_relaxed);
    if (fm::ihack_is_intercepting_waink() && prompt_id != 0 && waink != 0 && prompt_id == waink) {
        visible = 0;
    }
    if (g_orig_prompt_set_vis) {
        g_orig_prompt_set_vis(prompt_id, visible);
    }
}

// Returns true whenever a native HUD overlay that repurposes shared buttons (LB / RB / Y / X / Right Stick)
// is active: Hold D-Pad Right Character Switch / Meet Up UI, OR Hold D-Pad Down Expanded Radar & Floating
// Waypoint Markers UI (0x00B79480(0) / fwui component 0xD03133CB).
bool is_expanded_radar_open_seh() {
    const auto& api = adapter::api();
    if (!api.is_expanded_radar_open) return false;
    __try {
        return api.is_expanded_radar_open(0) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_native_hud_overlay_blocking_weap_ctrl_seh() {
    if (g_switch_ui_flag.load(std::memory_order_relaxed) ||
        g_dpad_down_hud_flag.load(std::memory_order_relaxed)) {
        return true;
    }
    const auto& api = adapter::api();
    __try {
        if (api.is_expanded_radar_open && api.is_expanded_radar_open(0) != 0) {
            return true;
        }
        if (api.p_ui_sys_mgr && api.is_ui_screen_active) {
            void* mgr = *api.p_ui_sys_mgr;
            if (mgr) {
                // IMPORTANT: 0xD03133CB (kFloatingMarkersUiHash) is a preloaded HUD component whose get_ui_comp()
                // entry stays st70==1 && +0x80==1 while closed! Query via UISystemManager::IsScreenActive (0x00494BE0,
                // same [mgr+0xE94]/[mgr+0xE98] active-screen check used by 0x04167A20) so normal gameplay is never blocked!
                if (api.is_ui_screen_active(mgr, adapter::rva::ui_waink::kFloatingMarkersUiHash) != 0) {
                    return true;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

void __fastcall hk_disable_control_action(int pad_idx, uint32_t action_hash, uint8_t disable_rel) {
    if (g_switch_ui_flag.load(std::memory_order_relaxed)) {
        static uint32_t s_sw_seen[64] = {};
        static int s_sw_n = 0;
        bool seen = false;
        for (int i = 0; i < s_sw_n; ++i) if (s_sw_seen[i] == action_hash) { seen = true; break; }
        if (!seen && s_sw_n < 64) {
            s_sw_seen[s_sw_n++] = action_hash;
            if (g_log) g_log("ihack: [switch UI] game disables control pad=%d 0x%08X", pad_idx, action_hash);
        }
    }
    if (g_sticky_recent_flag.load(std::memory_order_relaxed) || g_planted_sticky_native.load(std::memory_order_relaxed)) {
        static uint64_t s_dseen[128] = {};
        static int s_dseen_n = 0;
        const int intr = g_player_interior_id.load(std::memory_order_relaxed) != 0 ? 1 : 0;
        const uint64_t key = (static_cast<uint64_t>(action_hash) << 8) | (static_cast<uint64_t>(pad_idx & 0xF) << 1) | intr;
        bool seen = false;
        for (int i = 0; i < s_dseen_n; ++i) if (s_dseen[i] == key) { seen = true; break; }
        if (!seen && s_dseen_n < 128) {
            s_dseen[s_dseen_n++] = key;
            if (g_log) g_log("ihack: [sticky] game disables control pad=%d 0x%08X interior=%d planted=%d", pad_idx, action_hash, intr,
                             g_planted_sticky_native.load(std::memory_order_relaxed) ? 1 : 0);
        }
    }
    if (g_holding_throwable_flag.load(std::memory_order_relaxed)) {
        static uint32_t s_seen[96] = {};
        static int s_seen_n = 0;
        bool seen = false;
        for (int i = 0; i < s_seen_n; ++i) if (s_seen[i] == action_hash) { seen = true; break; }
        if (!seen && s_seen_n < 96) {
            s_seen[s_seen_n++] = action_hash;
            if (g_log) g_log("ihack: [throwable held] game disables control pad=%d 0x%08X (weap_ctrl=%d)", pad_idx, action_hash,
                             g_allow_player_weap_ctrl.load(std::memory_order_relaxed) ? 1 : 0);
        }
    }
    // Keep INPUT_CONTEXT_X (0xE3BF959B), INPUT_INTERACT_LOCKON_NEG (0x26A18F47), and INPUT_FRONTEND_X (0x6DB8C62F)
    // enabled for our native HACK PHONE / OVERLOAD prompt while iHack is open.
    if ((action_hash == 0xE3BF959Bu || action_hash == 0x26A18F47u || action_hash == 0x6DB8C62Fu) && fm::ihack_is_active()) {
        return;
    }
    // Never block native HUD overlays (Hold D-Pad Down Expanded Radar / Waypoint MARKERS [LB] [RB] / CAMERA 1/2/3 (X),
    // or Hold D-Pad Right Character Switch / MEET UP (Y)) from disabling overlapping weapon/context controls.
    if (diag_bypass_ctrl_hooks() || is_native_hud_overlay_blocking_weap_ctrl_seh()) {
        if (g_orig_disable_ctrl) {
            g_orig_disable_ctrl(pad_idx, action_hash, disable_rel);
        }
        return;
    }
    // Keep INPUT_CONTEXT_X (0xE3BF959B) and INPUT_CONTEXT / D-Pad Right (0xB73BCA77) enabled while a planted sticky bomb
    // is active inside a SafeZone/interior (and iHack is closed) so SafeZone scripts cannot block the native DETONATE action.
    if (pad_idx == 0 && (action_hash == 0xE3BF959Bu || action_hash == 0xB73BCA77u) &&
        !fm::ihack_is_active() && !g_pending_waink &&
        g_allow_player_weap_ctrl.load(std::memory_order_relaxed) &&
        g_in_safezone_weap_ctrl_zone.load(std::memory_order_relaxed) &&
        (g_has_planted_sticky_flag.load(std::memory_order_relaxed) || local_ped_has_planted_sticky_seh())) {
        return;
    }
    // Prevent nightclub / SafeZone script-thread scripts (which tick AFTER ASI fibers) from disabling
    // player weapon aiming (LT), fine-aim zoom (R3/MMB), firing (RT), throwing, melee, or weapon selection while phone/iHack is closed!
    if (pad_idx == 0 &&
        g_allow_player_weap_ctrl.load(std::memory_order_relaxed) &&
        g_in_safezone_weap_ctrl_zone.load(std::memory_order_relaxed)) {
        switch (action_hash) {
            case 0x07CE1E61u: // INPUT_ATTACK (RT)
            case 0xF84FA74Fu: // INPUT_AIM (LT — exact the game JOAAT hash!)
            case 0xEB4130DFu: // INPUT_ATTACK2
            case 0x406ADFAEu: // INPUT_ACCURATE_AIM (R3 / Middle Mouse fine-aim zoom — exact the game JOAAT hash!)
            case 0xA4F1006Bu: // INPUT_AIM_ZOOM_A ([CControl+0x2E84] polled by 0x00FCC9DB)
            case 0x73846677u: // INPUT_AIM_ZOOM_B ([CControl+0x2E7C] polled by 0x00FCC9FA)
            case 0x7ABC6A66u: // INPUT_SNIPER_ZOOM
            case 0xE4568AA1u: // INPUT_SNIPER_ZOOM_IN
            case 0xE40CE39Eu: // INPUT_SNIPER_ZOOM_OUT
            case 0xA5BDCD3Cu: // INPUT_SNIPER_ZOOM_IN_ONLY
            case 0x430593AAu: // INPUT_SNIPER_ZOOM_OUT_ONLY
            case 0x6BE9C207u: // INPUT_SNIPER_ZOOM_IN_SECONDARY
            case 0x8A7B8833u: // INPUT_SNIPER_ZOOM_OUT_SECONDARY
            case 0x733901F3u: // INPUT_WEAPON_SPECIAL
            case 0x50BA1A77u: // INPUT_WEAPON_SPECIAL_TWO
            case 0x06052D11u: // The game throwable / grenade action table (.rdata 0x061913E4..0x06191428)
            case 0x7DBCD016u:
            case 0x4E42696Eu:
            case 0x2B3CB3D5u:
            case 0x6F59B6C1u: // INPUT_QUICK_THROW (throw held/carriable objects & quick throw)
            case 0x2BECBDECu:
            case 0x83809060u:
            case 0xE72B43F4u:
            case 0x0B7BF12Du:
            case 0x3F6367B0u:
            case 0x6B4B1347u:
            case 0x0AE69619u:
            case 0x0AF99998u: // INPUT_THROW_GRENADE
            case 0x5B868F4Fu:
            case 0x0283C582u:
            case 0x4CC0E2FEu: // INPUT_SELECT_WEAPON
            case 0x9959A6F0u: // INPUT_LOOK_BEHIND (SDK name; was labelled WEAPON_WHEEL_NEXT)
            case 0xCC1075A7u: // INPUT_WEAPON_WHEEL_PREV
            case 0xAC4BD4F1u: // INPUT_WEAPON_WHEEL_UD
            case 0x4D884C1Du: // INPUT_WEAPON_WHEEL_LR
            case 0xB2F377E8u: // INPUT_MELEE_ATTACK (SDK-verified)
            case 0x215BD5F2u: // INPUT_MELEE_ATTACK_LIGHT (SDK-verified)
            case 0x72C288E6u: // INPUT_MELEE_ATTACK_HEAVY (SDK-verified)
                // While holding LT unarmed to focus on NPCs (Greet/Provoke), let CPlayerInteractiveFocus disable melee
                // on X/B so Greet and Provoke prompts bind cleanly!
                if (g_unarmed_lt_held_flag.load(std::memory_order_relaxed)) {
                    break;
                }
                return;
            case 0xD8F73058u: // INPUT_AIM_IN_AIR (SDK-verified)
            case 0x2EAB0795u: // INPUT_DYNAMIC_SCENARIO (SDK name; was labelled DETONATE)
            case 0xF2B5002Au: // INPUT_PROMPT_DETONATE (bound by 0xA87D41C1 DETONATE prompt at 0x036A087F)
                return;
            default:
                break;
        }
    }
    if (g_orig_disable_ctrl) {
        g_orig_disable_ctrl(pad_idx, action_hash, disable_rel);
    }
}

void __fastcall hk_disable_all_control_actions(int pad_idx) {
    if (g_orig_disable_all_ctrl) {
        g_orig_disable_all_ctrl(pad_idx);
    }
    if (diag_bypass_ctrl_hooks()) return;
    if ((pad_idx == 0 || pad_idx == 2) && fm::ihack_is_active()) {
        const auto& api = adapter::api();
        if (api.enable_ctrl) {
            api.enable_ctrl(pad_idx, 0xE3BF959Bu, 1);
            api.enable_ctrl(pad_idx, 0x26A18F47u, 1);
            api.enable_ctrl(pad_idx, 0x6DB8C62Fu, 1);
        }
        return;
    }
    if (pad_idx == 0 &&
        g_allow_player_weap_ctrl.load(std::memory_order_relaxed) &&
        g_in_safezone_weap_ctrl_zone.load(std::memory_order_relaxed) &&
        !is_native_hud_overlay_blocking_weap_ctrl_seh()) {
        const auto& api = adapter::api();
        if (api.enable_ctrl) {
            static constexpr uint32_t kProtectedWeapActions[] = {
                0x07CE1E61u, 0xF84FA74Fu, 0xEB4130DFu, 0x406ADFAEu,
                0xA4F1006Bu, 0x73846677u,
                0x7ABC6A66u, 0xE4568AA1u, 0xE40CE39Eu, 0xA5BDCD3Cu,
                0x430593AAu, 0x6BE9C207u, 0x8A7B8833u, 0x733901F3u,
                0x50BA1A77u, 0x06052D11u, 0x7DBCD016u, 0x4E42696Eu,
                0x2B3CB3D5u, 0x6F59B6C1u, 0x2BECBDECu, 0x83809060u,
                0xE72B43F4u, 0x0B7BF12Du, 0x3F6367B0u, 0x6B4B1347u, 0x0AE69619u, 0x0AF99998u,
                0x5B868F4Fu, 0x0283C582u, 0x4CC0E2FEu, 0x9959A6F0u,
                0xCC1075A7u, 0xAC4BD4F1u, 0x4D884C1Du, 0xB2F377E8u,
                0x215BD5F2u, 0x72C288E6u, 0x2BECBDECu, 0xD8F73058u, 0x2EAB0795u, 0xF2B5002Au,
            };
            for (uint32_t act : kProtectedWeapActions) {
                api.enable_ctrl(0, act, 1);
            }
            if (g_has_planted_sticky_flag.load(std::memory_order_relaxed) && !fm::ihack_is_active() && !g_pending_waink) {
                api.enable_ctrl(0, 0xE3BF959Bu, 1);
                api.enable_ctrl(0, 0xB73BCA77u, 1);
            }
        }
    }
}

// Pure AI crowd-calm, personal-space & phone-camera filming peace bits in SafeZone masks:
//   0x10 (16): NPC ambient agitation/reaction abort (0x03016CD0, 0x03019972)
//   0x11 (17): Tight-crowd walk/brush-past & proximity bump tolerance ([csz+0x1A]&2 at 0x00C1E5F0 & 0x040FA50D)
//   0x12 (18): Club/bar personal-space & proximity aggro suppression (0x01FAC574, 0x03016CF7, 0x040B0E74, 0x04FC11D1, 0x052892B7)
//   0x13 (19): Paired club/bar personal-space peace bit (0x03016D1E, 0x040B0E97, 0x04FC11FD)
//   0x28 (40) & 0x2D (45): CAgitatedManager SafeZone suppression mask 0x2100 in dword 1 (0x053C07D0, 0x00CDCACC)
//   0x39 (57): NPC phone/camera filming crowd reaction suppression bit (0x01FAC54A)
// NOTE: NEVER include bit 0x38 (56) here — 0x0060C3AE and 0x026CC808 (reason 0x15E) test IsSafeZoneBitRestricted_A(..., 0x38)
// and DISABLE L2/R2 player-to-NPC inspect/dialogue whenever bit 0x38 returns 1!
// NOTE: NEVER write fake calm bits or [csz+0x10] |= 0x09 onto local_ped's CSafeZoneComponent — [csz+0x10]&1 (0x004F4F93)
// and [csz+0x10]&8 (0x0050BADA) directly disable L2/R2 player interactive focus & talking to NPCs!
inline bool is_ai_calm_sz_bit(uint32_t bit) {
    return bit == 0x10u || bit == 0x11u || bit == 0x12u || bit == 0x13u ||
           bit == 0x28u || bit == 0x2Du || bit == 0x39u;
}

bool is_live_phone_or_cam_active() {
    const bool phone_task_up = g_game_phone_task_up.load(std::memory_order_relaxed);
    if (g_phone_or_cam_flag.load(std::memory_order_relaxed) ||
        g_active.load(std::memory_order_relaxed) ||
        (phone_task_up && fm::rbf_phone_camera_open())) {
        return true;
    }
    const auto& api = adapter::api();
    if (!api.base) return false;
    return is_waink_camera_open_safe(api.base) || is_native_phone_camera_app_open_safe(api.base);
}

void* query_orig_sz_vol_seh(const float* world_pos4, uint32_t bit) {
    if (!g_orig_find_sz_vol_bit || !world_pos4 || reinterpret_cast<uintptr_t>(world_pos4) < 0x10000) {
        return nullptr;
    }
    __try {
        alignas(16) float w4[4]{};
        std::memcpy(w4, world_pos4, 16);
        return g_orig_find_sz_vol_bit(w4, bit);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// Queries 0x0103DB80 with an all-ones 96-bit SafeZone filter so EVERY outdoor & indoor CSafeZoneVolume is detected,
// including SafeZones that natively relied on [csz+0xC4] != 0 (0x03019952) rather than specific bits 0x10..0x13!
void* query_orig_any_sz_vol_seh(const float* world_pos4) {
    if (!g_orig_query_sz_at_pos || !world_pos4 || reinterpret_cast<uintptr_t>(world_pos4) < 0x10000) {
        return nullptr;
    }
    __try {
        alignas(16) static constexpr uint32_t kAnySzFilter12[4] = {
            0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u
        };
        alignas(16) float w4[4]{};
        alignas(32) uint8_t zero32[32]{};
        std::memcpy(w4, world_pos4, 16);
        return g_orig_query_sz_at_pos(w4, kAnySzFilter12, 0u, zero32);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool is_sec_pos_in_sz_vol_seh(const void* sec_pos16, uint32_t bit) {
    const auto& api = adapter::api();
    if (!sec_pos16 || reinterpret_cast<uintptr_t>(sec_pos16) < 0x10000 ||
        !api.sector_to_world || !g_orig_find_sz_vol_bit) {
        return false;
    }
    __try {
        alignas(16) uint8_t sec_aligned[16];
        alignas(16) float world4[4]{};
        std::memcpy(sec_aligned, sec_pos16, 16);
        api.sector_to_world(sec_aligned, world4);
        return g_orig_find_sz_vol_bit(world4, bit) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_sec_pos_in_any_sz_vol_seh(const void* sec_pos16) {
    const auto& api = adapter::api();
    if (!sec_pos16 || reinterpret_cast<uintptr_t>(sec_pos16) < 0x10000 || !api.sector_to_world) {
        return false;
    }
    __try {
        alignas(16) uint8_t sec_aligned[16];
        alignas(16) float world4[4]{};
        std::memcpy(sec_aligned, sec_pos16, 16);
        api.sector_to_world(sec_aligned, world4);
        if (query_orig_any_sz_vol_seh(world4) != nullptr) {
            return true;
        }
        if (g_orig_find_sz_vol_bit) {
            static constexpr uint32_t kCalmProbeBits[] = {0x10u, 0x11u, 0x12u, 0x13u, 0x28u, 0x2Du, 0x39u};
            for (uint32_t cb : kCalmProbeBits) {
                if (g_orig_find_sz_vol_bit(world4, cb) != nullptr) {
                    return true;
                }
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_ent_in_any_sz_vol_seh(const void* c_ent) {
    if (!c_ent || reinterpret_cast<uintptr_t>(c_ent) < 0x10000) {
        return false;
    }
    return is_sec_pos_in_any_sz_vol_seh(static_cast<const uint8_t*>(c_ent) + 0x70ull);
}

uint8_t __fastcall hk_should_suppress_stare_agitation() {
    if (g_orig_suppress_stare && g_orig_suppress_stare() != 0) {
        return 1;
    }
    if (diag_bypass_all()) return 0;
    if (g_panic_active_flag.load(std::memory_order_relaxed) ||
        g_unarmed_social_focus_flag.load(std::memory_order_relaxed)) {
        return 0;
    }
    if (g_suppress_camera_agitation.load(std::memory_order_relaxed) ||
        g_calm_venue_flag.load(std::memory_order_relaxed) ||
        is_live_phone_or_cam_active()) {
        return 1;
    }
    return 0;
}

void* __fastcall hk_find_sz_vol_with_bit(const float* world_pos4, uint32_t bit) {
    if (diag_bypass_all()) return query_orig_sz_vol_seh(world_pos4, bit);
    if (!is_ai_calm_sz_bit(bit) || g_panic_active_flag.load(std::memory_order_relaxed)) {
        return nullptr;
    }
    if ((bit == 0x28u || bit == 0x2Du) && g_unarmed_social_focus_flag.load(std::memory_order_relaxed)) {
        return nullptr;
    }
    if (g_player_hostile_combat_flag.load(std::memory_order_relaxed) && !is_live_phone_or_cam_active()) {
        return nullptr;
    }
    if (void* v = query_orig_sz_vol_seh(world_pos4, bit)) {
        return v;
    }
    return query_orig_any_sz_vol_seh(world_pos4);
}

uint8_t __fastcall hk_query_sz_vol_bit(const float* world_pos4, uint32_t bit) {
    if (diag_bypass_all()) return g_orig_query_sz_vol_bit ? g_orig_query_sz_vol_bit(world_pos4, bit) : 0;
    if (!is_ai_calm_sz_bit(bit) || g_panic_active_flag.load(std::memory_order_relaxed)) {
        return 0;
    }
    if ((bit == 0x28u || bit == 0x2Du) && g_unarmed_social_focus_flag.load(std::memory_order_relaxed)) {
        return 0;
    }
    if (g_calm_venue_flag.load(std::memory_order_relaxed)) {
        return 1;
    }
    if ((bit == 0x39u || bit == 0x12u || bit == 0x11u || bit == 0x10u || bit == 0x13u) && is_live_phone_or_cam_active()) {
        return 1;
    }
    if (!g_player_hostile_combat_flag.load(std::memory_order_relaxed)) {
        if (query_orig_sz_vol_seh(world_pos4, bit) != nullptr ||
            query_orig_any_sz_vol_seh(world_pos4) != nullptr) {
            return 1;
        }
    }
    return 0;
}

uint8_t __fastcall hk_is_sz_bit_restricted_a(const void* sec_pos16, uint32_t ent_rec_id, uint32_t bit) {
    if (diag_bypass_all()) return g_orig_is_sz_bit_restr_a ? g_orig_is_sz_bit_restr_a(sec_pos16, ent_rec_id, bit) : 0;
    if (g_panic_active_flag.load(std::memory_order_relaxed)) {
        return 0;
    }
    bool calm_bit = is_ai_calm_sz_bit(bit);
    if (!calm_bit && bit == 0x38u) {
        // 0x03016D45 -> ret 0x03016D4A tests bit 0x38 solely to jump to 0x03016DCD (abort bump/proximity reaction),
        // whereas 0x0060C3AE and 0x026CC812 test bit 0x38 to block L2/R2 NPC inspect/dialogue. Allow 0x38 ONLY at 0x03016D4A!
        const auto& api = adapter::api();
        const uintptr_t ret_rva = api.base
            ? (reinterpret_cast<uintptr_t>(_ReturnAddress()) - api.base)
            : 0;
        if (ret_rva == adapter::rva::combat_story::kBumpAbortSzBit38RetSite) {
            calm_bit = true;
        }
    }
    if (!calm_bit) {
        return 0;
    }
    if ((bit == 0x28u || bit == 0x2Du) && g_unarmed_social_focus_flag.load(std::memory_order_relaxed)) {
        return 0;
    }
    // NOTE: Do NOT return 0 when ent_rec_id == local_ped->ecs_id here! Non-calm weapon/combat/talk bits were ALREADY
    // rejected above, and physics ped-collision filter 0x040B0E74 (0x12) & 0x040B0E97 (0x13) pass local_ped->ecs_id in edx
    // to set r12b = 1 and suppress hostile physics collision flags on every on-foot player bump!
    if (g_calm_venue_flag.load(std::memory_order_relaxed)) {
        return 1;
    }
    if ((bit == 0x39u || bit == 0x12u || bit == 0x11u || bit == 0x10u || bit == 0x13u || bit == 0x38u) &&
        is_live_phone_or_cam_active()) {
        return 1;
    }
    if (!g_player_hostile_combat_flag.load(std::memory_order_relaxed)) {
        if (g_orig_is_sz_bit_restr_a) {
            __try {
                if (g_orig_is_sz_bit_restr_a(sec_pos16, ent_rec_id, bit) != 0) {
                    return 1;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        if (is_sec_pos_in_sz_vol_seh(sec_pos16, bit) || is_sec_pos_in_any_sz_vol_seh(sec_pos16)) {
            return 1;
        }
    }
    return 0;
}

uint8_t __fastcall hk_is_agitation_suppressed_by_sz(const void* c_ped) {
    if (diag_bypass_all()) return g_orig_is_agit_supp_by_sz ? g_orig_is_agit_supp_by_sz(c_ped) : 0;
    if (g_panic_active_flag.load(std::memory_order_relaxed) ||
        g_unarmed_social_focus_flag.load(std::memory_order_relaxed)) {
        return 0;
    }
    if (g_calm_venue_flag.load(std::memory_order_relaxed) || is_live_phone_or_cam_active()) {
        return 1;
    }
    if (!g_player_hostile_combat_flag.load(std::memory_order_relaxed)) {
        if (g_orig_is_agit_supp_by_sz) {
            __try {
                if (g_orig_is_agit_supp_by_sz(c_ped) != 0) {
                    return 1;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        const auto& api = adapter::api();
        const uint8_t* p = static_cast<const uint8_t*>(c_ped);
        if (!p && api.p_local_ped) {
            __try { p = *api.p_local_ped; } __except (EXCEPTION_EXECUTE_HANDLER) { p = nullptr; }
        }
        if (p && reinterpret_cast<uintptr_t>(p) >= 0x10000 && is_ent_in_any_sz_vol_seh(p)) {
            return 1;
        }
    }
    return 0;
}

// 0x04FC0DB0(instigator_ent, target_ent): master gate called by ALL 14 personal-space encroachment (0x03019682 CEventEncroachingPed)
// & tight-crowd bump-agitation sites (0x03016B6E, 0x030161BA, 0x02B014B8, 0x00F0DF51, etc.).
// IMPORTANT: rcx (arg 1) is the bumper/encroacher (local_ped when the player bumps or stands close to an NPC!) and rdx (arg 2)
// is the bumped/encroached NPC! Never filter out arg1 == local_ped — return 0 unconditionally while peaceful in any SafeZone/venue!
uint8_t __fastcall hk_can_ped_react_to_bump(const void* instigator_ent, const void* target_ent) {
    if (!diag_bypass_all() && instigator_ent && target_ent && !g_panic_active_flag.load(std::memory_order_relaxed)) {
        if (g_calm_venue_flag.load(std::memory_order_relaxed) || is_live_phone_or_cam_active()) {
            return 0;
        }
        if (!g_player_hostile_combat_flag.load(std::memory_order_relaxed) &&
            (is_ent_in_any_sz_vol_seh(instigator_ent) || is_ent_in_any_sz_vol_seh(target_ent))) {
            return 0;
        }
    }
    return g_orig_can_ped_react_to_bump ? g_orig_can_ped_react_to_bump(instigator_ent, target_ent) : 0;
}

// 0x00CDCAB0(c_ped): CAgitatedManager NPC loitering / personal-space proximity timer & reaction gate
// (0x039AA1A7, 0x0077B270, 0x0077B2E8, 0x00CDC8F0, 0x034C8AC3).
// IMPORTANT: CAgitatedManager passes local_ped as c_ped when evaluating whether the player standing too close
// can agitate nearby club patrons! Only skip the single non-agitation caller 0x02040B3F (ret 0x02040B44, 0x18B gate)
// so all 5 CAgitatedManager callers return 0 (no agitation) for both local_ped and NPCs while calm in a club/SafeZone.
uint8_t __fastcall hk_can_ped_agitate_in_zone(const void* c_ped) {
    if (!diag_bypass_all() && c_ped && !g_panic_active_flag.load(std::memory_order_relaxed) &&
        !g_unarmed_social_focus_flag.load(std::memory_order_relaxed)) {
        const auto& api = adapter::api();
        const uintptr_t ret_rva = api.base
            ? (reinterpret_cast<uintptr_t>(_ReturnAddress()) - api.base)
            : 0;
        if (ret_rva != adapter::rva::combat_story::kCanPedAgitateNonAgitRetSite) {
            if (g_calm_venue_flag.load(std::memory_order_relaxed) || is_live_phone_or_cam_active()) {
                return 0;
            }
            if (!g_player_hostile_combat_flag.load(std::memory_order_relaxed) && is_ent_in_any_sz_vol_seh(c_ped)) {
                return 0;
            }
        }
    }
    return g_orig_can_ped_agitate ? g_orig_can_ped_agitate(c_ped) : 1;
}

// 0x04FC10B0(target_ent, instigator_ent): inner bump/personal-space gate called directly by 0x026EA487 & 0x026EABFD
// (bypassing 0x04FC0DB0!) that tests [local_ped_csz + 0x1A] & 0x0C (bits 0x12 & 0x13) directly!
uint8_t __fastcall hk_can_ped_react_to_bump_inner(const void* target_ent, const void* instigator_ent) {
    if (!diag_bypass_all() && target_ent && instigator_ent && !g_panic_active_flag.load(std::memory_order_relaxed)) {
        if (g_calm_venue_flag.load(std::memory_order_relaxed) || is_live_phone_or_cam_active()) {
            return 0;
        }
        if (!g_player_hostile_combat_flag.load(std::memory_order_relaxed) &&
            (is_ent_in_any_sz_vol_seh(target_ent) || is_ent_in_any_sz_vol_seh(instigator_ent))) {
            return 0;
        }
    }
    return g_orig_can_ped_react_to_bump_inner ? g_orig_can_ped_react_to_bump_inner(target_ent, instigator_ent) : 0;
}

// 0x0077CDC0(c_ped, flags): CAgitatedManager escalation gate (0x0077C848, 0x0077D06B) that directly tests
// [ped_csz + 0x18 / 0x1C / 0x20] against the global SafeZone agitation suppression mask [0x092DD334].
// Note: 0x0077C848 & 0x0077D06B pass a tagged pointer ([rcx+8], low 4 bits = tag) -> mask with ~0xFull before reading!
uint8_t __fastcall hk_can_ped_escalate_agitation(const void* c_ped, uint32_t flags) {
    if (!diag_bypass_all() && c_ped && !g_panic_active_flag.load(std::memory_order_relaxed) &&
        !g_unarmed_social_focus_flag.load(std::memory_order_relaxed)) {
        if (g_calm_venue_flag.load(std::memory_order_relaxed) || is_live_phone_or_cam_active()) {
            return 0;
        }
        const void* clean_ped = reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(c_ped) & ~0xFull);
        if (!g_player_hostile_combat_flag.load(std::memory_order_relaxed) && is_ent_in_any_sz_vol_seh(clean_ped)) {
            return 0;
        }
    }
    return g_orig_can_ped_escalate_agitation ? g_orig_can_ped_escalate_agitation(c_ped, flags) : 0;
}

// 0x00C1E520(bumped_ped, bumper_ent): tight-crowd bump hostility check (0x00C1E3F6, 0x037039E6, 0x03703C14, 0x0371AC93,
// 0x040FA4E5) that directly tests [bumper_csz + 0x1A] & 2 (bit 0x11) and returns 1 (hostile) when scrubbed to 0.
uint8_t __fastcall hk_is_bump_hostile_in_zone(const void* bumped_ped, const void* bumper_ent) {
    if (!diag_bypass_all() && bumped_ped && bumper_ent && !g_panic_active_flag.load(std::memory_order_relaxed)) {
        if (g_calm_venue_flag.load(std::memory_order_relaxed) || is_live_phone_or_cam_active()) {
            return 0;
        }
        if (!g_player_hostile_combat_flag.load(std::memory_order_relaxed) &&
            (is_ent_in_any_sz_vol_seh(bumped_ped) || is_ent_in_any_sz_vol_seh(bumper_ent))) {
            return 0;
        }
    }
    return g_orig_is_bump_hostile_in_zone ? g_orig_is_bump_hostile_in_zone(bumped_ped, bumper_ent) : 0;
}

// 0x040FA440(collider_ped, veh_ent): direct [player_csz + 0x1A] & 2 brush-past gate (0x040FA50D) bypassed when local_ped's
// CSafeZoneComponent +0x18 is scrubbed to 0 -> return 0 (no agitation) while peaceful in any SafeZone/venue.
uint8_t __fastcall hk_can_ped_agitate_on_veh_brush(const void* collider_ped, const void* veh_ent) {
    if (!diag_bypass_all() && collider_ped && veh_ent && !g_panic_active_flag.load(std::memory_order_relaxed)) {
        if (g_calm_venue_flag.load(std::memory_order_relaxed) || is_live_phone_or_cam_active()) {
            return 0;
        }
        if (!g_player_hostile_combat_flag.load(std::memory_order_relaxed) &&
            (is_ent_in_any_sz_vol_seh(collider_ped) || is_ent_in_any_sz_vol_seh(veh_ent))) {
            return 0;
        }
    }
    return g_orig_can_ped_agitate_veh_brush ? g_orig_can_ped_agitate_veh_brush(collider_ped, veh_ent) : 0;
}

// TLS-free, same-frame check for whether local_ped actively holds a drawn weapon in hand (false when bare-handed or holstered,
// preserving unarmed L2/R2 NPC & story-character social focus/talk with zero frame delay).
bool is_local_ped_actively_armed_seh(const uint8_t* ped) {
    if (!ped || reinterpret_cast<uintptr_t>(ped) < 0x10000 ||
        diag_bypass_all() || !g_allow_player_weap_ctrl.load(std::memory_order_relaxed) ||
        is_live_phone_or_cam_active()) {
        return false;
    }
    const auto& api = adapter::api();
    if (!api.p_local_ped) return false;
    __try {
        const uint8_t* lp = *api.p_local_ped;
        if (!lp || ped != lp) return false;
        const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(lp + 0x9Cull);
        if (ecs_id != 0 && api.get_weap_mgr_comp43) {
            const uint8_t* wm = api.get_weap_mgr_comp43(ecs_id);
            if (wm && reinterpret_cast<uintptr_t>(wm) >= 0x10000) {
                const uint32_t held_hash = *reinterpret_cast<const uint32_t*>(wm + 0x60ull);
                if (held_hash == 0u || held_hash == 0xA2719263u /*WEAPON_UNARMED*/) {
                    return false;
                }
                const uint32_t wflags = *reinterpret_cast<const uint32_t*>(wm + 0x10ull);
                if ((wflags & 0x00200001u) == 0u) {
                    return true;
                }
                return g_holding_throwable_flag.load(std::memory_order_relaxed);
            }
        }
        return g_player_armed_flag.load(std::memory_order_relaxed);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Clear story-character prompt (+0xC9C=2, +0xCB1|=0x40 at 0x01A29B6C/86) and story-dialogue (+0xCB3|=0x80, +0xCB1|=0x08 at 0x00D5228D)
// ADS suppression bits on local CPlayerAimController ([entity_rec+0x10A8]) & [foc10b8+0x10]&1 ONLY while actively holding a drawn weapon.
void scrub_armed_local_aim_controller_seh(uint8_t* sub10a8, const uint8_t* ped) {
    if (!sub10a8 || reinterpret_cast<uintptr_t>(sub10a8) < 0x10000) return;
    __try {
        if (!ped) {
            ped = *reinterpret_cast<const uint8_t* const*>(sub10a8 + 0x08ull);
        }
        if (!is_local_ped_actively_armed_seh(ped)) return;
        *reinterpret_cast<int32_t*>(sub10a8 + 0xC9Cull) = 0;
        sub10a8[0xCB0] &= static_cast<uint8_t>(~0x02u); // checked at 0x0089E66E, 0x0089E68F, 0x0089F3D9 for R3/MMB scope ADS entry!
        sub10a8[0xCB1] &= static_cast<uint8_t>(~0x68u);
        sub10a8[0xCB2] &= static_cast<uint8_t>(~0x01u);
        sub10a8[0xCB3] &= static_cast<uint8_t>(~0xA0u);
        const auto& api = adapter::api();
        if (api.get_entity_rec) {
            const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(ped + 0x9Cull);
            const uint64_t rec = (ecs_id != 0) ? api.get_entity_rec(ecs_id) : 0ull;
            if (rec >= 0x10000) {
                uint8_t* foc10b8 = *reinterpret_cast<uint8_t* const*>(rec + 0x10B8ull);
                if (foc10b8 && reinterpret_cast<uintptr_t>(foc10b8) >= 0x10000) {
                    foc10b8[0x10] &= static_cast<uint8_t>(~0x01u);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall hk_interactive_focus_update(uint8_t* foc) {
    if (g_orig_interactive_focus_update) {
        g_orig_interactive_focus_update(foc);
    }
    if (!foc || reinterpret_cast<uintptr_t>(foc) < 0x10000) return;
    const auto& api = adapter::api();
    if (!api.get_entity_rec) return;
    __try {
        const uint8_t* ped = *reinterpret_cast<const uint8_t* const*>(foc + 0x10ull);
        if (!is_local_ped_actively_armed_seh(ped)) return;
        const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(ped + 0x9Cull);
        const uint64_t rec = (ecs_id != 0) ? api.get_entity_rec(ecs_id) : 0ull;
        if (rec >= 0x10000) {
            uint8_t* sub10a8 = *reinterpret_cast<uint8_t* const*>(rec + 0x10A8ull);
            if (sub10a8 && reinterpret_cast<uintptr_t>(sub10a8) >= 0x10000) {
                scrub_armed_local_aim_controller_seh(sub10a8, ped);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall hk_aim_controller_update(uint8_t* sub10a8) {
    scrub_armed_local_aim_controller_seh(sub10a8, nullptr);
    if (g_orig_aim_controller_update) {
        g_orig_aim_controller_update(sub10a8);
    }
}

void __fastcall hk_aim_controller_post_update(uint8_t* sub10a8) {
    if (g_orig_aim_controller_post_update) {
        g_orig_aim_controller_post_update(sub10a8);
    }
    scrub_armed_local_aim_controller_seh(sub10a8, nullptr);
}

uint32_t __fastcall hk_eval_target_ext12_weapon_gate(const uint8_t* attacker_ped, const void* target_ent) {
    const uint32_t ret = g_orig_eval_target_ext12_weap_gate
                             ? g_orig_eval_target_ext12_weap_gate(attacker_ped, target_ent)
                             : 1u;
    if ((ret == 6u || ret == 8u) && is_local_ped_actively_armed_seh(attacker_ped)) {
        return 1u;
    }
    return ret;
}

// 0x043345E0(attacker_ped, target_ent, weapon_obj, use_targ): friendly / story-character reticle inhibition predicate!
// Called by 0x04334350 (0x043344A9 & 0x043344C9), 0x020C5A39, and 0x027F2B67. Returning 1 causes 0x04334350 to return 0x1A
// BEFORE reaching 0x04333C10, which turns the crosshair greyed-out (0x02C5534B) AND blocks initiating Aim (0xA6D15358) and
// R3 / Middle-Mouse-Scroll Accurate-Aim / Scope ADS (0xE1E8495E at 0x036FC82D) while pointing straight at a story/friendly ped!
uint8_t __fastcall hk_is_friendly_or_story_target_gate(const uint8_t* attacker_ped, const void* target_ent,
                                                       const void* weapon_obj, uint8_t use_targ) {
    const uint8_t ret = g_orig_is_friendly_story_target_gate
                            ? g_orig_is_friendly_story_target_gate(attacker_ped, target_ent, weapon_obj, use_targ)
                            : 0u;
    if (ret != 0u && is_local_ped_actively_armed_seh(attacker_ped)) {
        return 0u;
    }
    return ret;
}

// 0x04334350(attacker_ped, target_info, weapon_obj) -> u32 (1 = allowed; 0x19 / 0x1A / 0x20 / 6 / 8 = greyed-out reticle & ADS block):
// Ensures any remaining story/friendly target inhibition (0x19 reset bit +0x77&0x10, 0x1A friendly ped, 6/8 story ext) clears to 1
// whenever the local player actively holds a drawn weapon, while leaving unarmed/holstered L2/R2 inspect & talk 100% native!
uint32_t __fastcall hk_eval_reticle_target_weapon_gate(const uint8_t* attacker_ped, const void* target_info, const void* weapon_obj) {
    const uint32_t ret = g_orig_eval_reticle_target_weap_gate
                             ? g_orig_eval_reticle_target_weap_gate(attacker_ped, target_info, weapon_obj)
                             : 1u;
    if (ret != 1u && (ret == 0x19u || ret == 0x1Au || ret == 6u || ret == 8u) &&
        is_local_ped_actively_armed_seh(attacker_ped)) {
        return 1u;
    }
    return ret;
}

// 0x040FB720(sub10a8): sole gate called by 0x0089E661, 0x0089E682, 0x0089F3CC, 0x02C7D498, 0x02C81136 when initiating R3/MMB
// first-person scoped/iron-sight ADS. Natively returns 1 (blocking scope entry) whenever an NPC or story ped is under the reticle with
// social/story focus ([foc10b8+0xE32] != 0, action 0x15E, or story prompt/dialogue bits +0xC9C/+0xCB1&0x40/+0xCB2&1/+0xCB3&0x80).
uint8_t __fastcall hk_is_scope_blocked_by_focus(const uint8_t* sub10a8) {
    const uint8_t orig = g_orig_is_scope_blocked_by_focus ? g_orig_is_scope_blocked_by_focus(sub10a8) : 0;
    if (orig == 0 || diag_bypass_all() || !sub10a8 || reinterpret_cast<uintptr_t>(sub10a8) < 0x10000) {
        return orig;
    }
    if ((g_player_armed_flag.load(std::memory_order_relaxed) ||
         g_allow_player_weap_ctrl.load(std::memory_order_relaxed)) &&
        !is_live_phone_or_cam_active()) {
        const auto& api = adapter::api();
        if (api.p_local_ped) {
            __try {
                const uint8_t* lp = *api.p_local_ped;
                const uint8_t* ped = *reinterpret_cast<const uint8_t* const*>(sub10a8 + 8ull);
                if (lp && ped == lp) {
                    if (is_local_ped_actively_armed_seh(lp) || g_player_armed_flag.load(std::memory_order_relaxed)) {
                        return 0;
                    }
                    const bool phys_blocked =
                        ((sub10a8[0xCB1] & 0x40u) != 0) ||
                        (*reinterpret_cast<const int32_t*>(sub10a8 + 0xC9Cull) != 0) ||
                        ((sub10a8[0xCB2] & 0x01u) != 0) ||
                        ((sub10a8[0xCB3] & 0x80u) != 0);
                    if (!phys_blocked) {
                        return 0;
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }
    return orig;
}

uint8_t __fastcall hk_can_ped_use_interior_weapon_tag(const void* c_entity, uint32_t tag_hash) {
    // 0x00DBE3F0 is CEntity::HasTag(CEntity* weapon_obj, uint32_t tag_hash) where rcx is the inventory weapon CObject*
    // (NOT CPed*) and returning 1 means the weapon HAS the interior-restriction tag:
    //   0x6FB18363 = CannotUseThrowableInInterior (grenades, molotovs, sticky bombs, pipe bombs)
    //   0x5AF0AE77 = NonConcealableInInterior (long guns / restricted weapons)
    // Returning 0 tells WeaponWheel, CanEquipWeapon, and throwable action gates that the weapon is NOT interior-restricted!
    if (c_entity && !diag_bypass_all() && (tag_hash == 0x5AF0AE77u || tag_hash == 0x6FB18363u)) {
        if (g_allow_player_weap_ctrl.load(std::memory_order_relaxed)) {
            return 0;
        }
        const auto& api = adapter::api();
        if (api.p_local_ped) {
            __try {
                if (*api.p_local_ped != nullptr) {
                    return 0;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }
    if (g_orig_can_use_int_weap_tag) {
        return g_orig_can_use_int_weap_tag(c_entity, tag_hash);
    }
    return 0;
}

// ---- Throwable action-condition diagnostics ---------------------------------------------------
// Logs every change in the local player's throwable gate result (1 = allowed, anything else = the native block reason),
// so the exact remaining SafeZone/interior gate shows up in ViceHook.log.
bool ctx_is_local_ped_seh(void* ctx) {
    const auto& api = adapter::api();
    if (!ctx || reinterpret_cast<uintptr_t>(ctx) < 0x10000 || !api.p_local_ped) return false;
    __try {
        void* ped = *reinterpret_cast<void**>(ctx);
        return ped != nullptr && ped == *api.p_local_ped;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void log_throw_gate(const char* which, std::atomic<uint32_t>& last, uint32_t ret, bool overridden) {
    static std::atomic<int> s_budget{400};
    if (last.exchange(ret, std::memory_order_relaxed) == ret) return;
    if (g_log && s_budget.fetch_sub(1, std::memory_order_relaxed) > 0) {
        g_log("ihack: throw-gate %s -> 0x%X%s (weap_ctrl=%d armed=%d)", which, ret,
              overridden ? " [overridden -> 1]" : "",
              g_allow_player_weap_ctrl.load(std::memory_order_relaxed) ? 1 : 0,
              g_player_armed_flag.load(std::memory_order_relaxed) ? 1 : 0);
    }
}

uint32_t __fastcall hk_throw_equipped_eval(void* self, void* ctx) {
    const uint32_t ret = g_orig_throw_equipped_eval ? g_orig_throw_equipped_eval(self, ctx) : 1u;
    if (ctx_is_local_ped_seh(ctx)) {
        static std::atomic<uint32_t> s_last{0xFFFFFFFFu};
        log_throw_gate("equipped(036B6ED0)", s_last, ret, false);
    }
    return ret;
}

// 0x04EDD090(ped, 1, 1): override ONLY while the local player is actively holding a throwable inside an interior
// (0x02040994 -> 0x38 aim-throw gate) OR at 0x0369ECF7 (vt=0x064E8560 quick-detonate gate when a sticky bomb is planted),
// NEVER for gun aim/scope camera (0x00FDC537) and NEVER for general indoor conditions after hands are empty.
uint8_t __fastcall hk_ped_outdoors(const void* ped, uint8_t a, uint8_t b) {
    if (ped && a == 1 && b == 1 &&
        g_player_interior_id.load(std::memory_order_relaxed) != 0 &&
        g_allow_player_weap_ctrl.load(std::memory_order_relaxed)) {
        const auto& api = adapter::api();
        const uintptr_t ret_rva = api.base
            ? (reinterpret_cast<uintptr_t>(_ReturnAddress()) - api.base)
            : 0;
        const bool holding_thr = g_holding_throwable_flag.load(std::memory_order_relaxed);
        const bool quick_det_site = (ret_rva == 0x0369ECF7ull) &&
                                    (g_has_planted_sticky_flag.load(std::memory_order_relaxed) ||
                                     local_ped_has_planted_sticky_seh());
        // Never feed 1 into the gun aim/scope camera controller at 0x00FDC537..0x00FDC53C
        if ((holding_thr || quick_det_site) &&
            !(ret_rva >= 0x00FDC400ull && ret_rva < 0x00FDC700ull) && api.p_local_ped) {
            __try {
                if (ped == *api.p_local_ped) return 1;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }
    return g_orig_ped_outdoors ? g_orig_ped_outdoors(ped, a, b) : 0;
}

// 0x04F3EB50(ped) = 'ped's SafeZone component (+0x1080, masks +0x18/+0x1C/+0x20) matches the active restriction mask'.
// It is the game's own SafeZone weapon & remote-detonate gate: 0x0369D770 / 0x036A08D0 return 0x1B1, CTaskThrow
// (0x02C813BF) marks the throw restricted, AND all three sticky-bomb remote-detonation checks (0x0140A30A, 0x017B33A1,
// 0x04F3E91D) call 0x04F3EB50(local_ped) AFTER the sticky bomb is already thrown and the player's hands are empty!
// Report the local player as unrestricted whenever weapon control is allowed.
bool is_local_ped_and_scrub_remote_flags_seh(const void* ped, uint32_t* out_ecs_id = nullptr) {
    const auto& api = adapter::api();
    if (out_ecs_id) *out_ecs_id = 0;
    if (!api.p_local_ped) return false;
    __try {
        const uint8_t* lp = *api.p_local_ped;
        if (!lp || reinterpret_cast<uintptr_t>(lp) < 0x10000) return false;
        if (ped != nullptr && ped != lp) return false;
        const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(lp + 0x9Cull);
        if (out_ecs_id) *out_ecs_id = ecs_id;
        if (ecs_id != 0) {
            if (api.get_entity_rec) {
                const uint64_t rec = api.get_entity_rec(ecs_id);
                if (rec >= 0x10000) {
                    const uint64_t csz = *reinterpret_cast<const uint64_t*>(rec + 0x1080ull);
                    if (csz >= 0x10000) {
                        *reinterpret_cast<uint32_t*>(csz + 0x18ull) = 0u;
                        *reinterpret_cast<uint32_t*>(csz + 0x1Cull) = 0u;
                        *reinterpret_cast<uint32_t*>(csz + 0x20ull) = 0u;
                    }
                }
            }
            if (api.get_reset_flags) {
                const uint64_t rf = api.get_reset_flags(ecs_id);
                if (rf >= 0x10000) {
                    *reinterpret_cast<uint8_t*>(rf + 0x3Bull)  &= static_cast<uint8_t>(~0x04u);
                    *reinterpret_cast<uint8_t*>(rf + 0xC7ull)  &= static_cast<uint8_t>(~0x04u);
                    *reinterpret_cast<uint8_t*>(rf + 0x7Eull)  &= static_cast<uint8_t>(~0x04u);
                    *reinterpret_cast<uint8_t*>(rf + 0x10Aull) &= static_cast<uint8_t>(~0x04u);
                    *reinterpret_cast<uint8_t*>(rf + 0x91ull)  &= static_cast<uint8_t>(~0x20u);
                    *reinterpret_cast<uint8_t*>(rf + 0x11Dull) &= static_cast<uint8_t>(~0x20u);
                }
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint8_t __fastcall hk_ped_in_restricted_zone(const void* ped) {
    if (!diag_bypass_all() && ped && g_allow_player_weap_ctrl.load(std::memory_order_relaxed)) {
        if (is_local_ped_and_scrub_remote_flags_seh(ped)) {
            return 0;
        }
    }
    return g_orig_ped_restricted ? g_orig_ped_restricted(ped) : 0;
}

// 0x036ABEC0(ped): 'held weapon lacks +0x351&0x80 indoor permission' called by 0x038CA797 (interior stance 5) ->
// causes CActionCondition 0x036ABDD0 (vt 0x064C1660) to fail with 0x13E inside clubs when holding a 2nd sticky bomb.
// Skip caller 0x05D72862 so indoor auto-swap condition 0x05D72820 never swaps throwables to pistols.
uint8_t __fastcall hk_is_ped_holding_indoor_ban_weap(const void* ped) {
    if (ped && g_allow_player_weap_ctrl.load(std::memory_order_relaxed) &&
        (g_holding_throwable_flag.load(std::memory_order_relaxed) ||
         g_player_armed_flag.load(std::memory_order_relaxed))) {
        const auto& api = adapter::api();
        const uintptr_t ret_rva = api.base
            ? (reinterpret_cast<uintptr_t>(_ReturnAddress()) - api.base)
            : 0;
        if (ret_rva != 0x05D72862ull && is_local_ped_and_scrub_remote_flags_seh(ped)) {
            return 0u;
        }
    }
    return g_orig_holding_indoor_ban_weap ? g_orig_holding_indoor_ban_weap(ped) : 0u;
}

bool is_weapon_wheel_ui_open_seh() {
    const auto& api = adapter::api();
    if (!api.p_ui_sys_mgr || !api.get_ui_comp) return false;
    __try {
        void* mgr = *api.p_ui_sys_mgr;
        if (!mgr) return false;
        return find_single_open_waink_comp(api.base, mgr, 0x67F7BA9Fu) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool local_ped_has_blocking_dmg_task_seh(uint32_t ecs_id) {
    const auto& api = adapter::api();
    if (ecs_id == 0 || !api.has_blocking_dmg_task) return false;
    __try {
        return api.has_blocking_dmg_task(ecs_id, 1u) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// 0x04F3E8F0() = CanLocalRemoteTrigger(): gates ALL 16 sticky-bomb remote-detonation paths in the game (0x04F3E760 weapon
// lookup, 0x03521C80 HasActiveRemoteDetonator, 0x017B3110/0x00BC52D0 prompt grey-out, 0x00A8B5B0, 0x00CEB020, 0x01FF29F0
// CTask 0x162 scenario interrupt, 0x03062D63 prompt priority, AND 0x0140A365 -> 0x02C39E30 SpawnRemoteDetonate!).
// Inside clubs/SafeZones, CTask 0x162 sets [+0x51E]&0x20 (0x04F3E991), making the original return 0 even after SafeZone
// flags are scrubbed. Allow remote trigger whenever weapon control is active, weapon wheel is closed, and ped is not in
// ragdoll/incap/arrested task 0x8B (0x04F474E0).
// Per-caller change detector for detonation-gate logging (one slot per caller RVA, logs only when that caller's state changes).
bool gate_state_changed(std::atomic<uint64_t>* slots, size_t n, uint32_t caller, uint32_t state) {
    const uint64_t key = (static_cast<uint64_t>(caller) << 32) | state;
    for (size_t i = 0; i < n; ++i) {
        uint64_t cur = slots[i].load(std::memory_order_relaxed);
        if (cur == 0) {
            if (slots[i].compare_exchange_strong(cur, key, std::memory_order_relaxed)) return true;
        }
        if ((cur >> 32) == caller) {
            if (cur == key) return false;
            slots[i].store(key, std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

uint8_t __fastcall hk_can_local_remote_trigger() {
    const bool allow = g_allow_player_weap_ctrl.load(std::memory_order_relaxed);
    // NOTE: the planted-sticky lookup (0x00D2E5C0) returned null even outdoors, so it can't gate this override.
    const bool has_sticky = allow;
    uint32_t ecs_id = 0;
    const bool have_lp = has_sticky && is_local_ped_and_scrub_remote_flags_seh(nullptr, &ecs_id);
    uint8_t ret = g_orig_can_local_remote_trigger ? g_orig_can_local_remote_trigger() : 1u;
    const uint8_t orig_ret = ret;
    if (ret == 0u && have_lp && ecs_id != 0 &&
        !is_weapon_wheel_ui_open_seh() &&
        !is_native_hud_overlay_blocking_weap_ctrl_seh() &&
        !local_ped_has_blocking_dmg_task_seh(ecs_id)) {
        ret = 1u;
    }
    if (g_log) {
        static std::atomic<uint64_t> s_last_rt[24] = {};
        const auto& api_l = adapter::api();
        const uint32_t caller = api_l.base ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - api_l.base) : 0u;
        const uint64_t st = (static_cast<uint64_t>(caller) << 32) | (static_cast<uint64_t>(orig_ret) << 16) |
                            (static_cast<uint64_t>(ret) << 8) | (has_sticky ? 1u : 0u);
        if (gate_state_changed(s_last_rt, 24, caller, static_cast<uint32_t>(st))) {
            static std::atomic<int> s_rt_logs{300};
            if (s_rt_logs.fetch_sub(1, std::memory_order_relaxed) > 0) {
                g_log("ihack: CanLocalRemoteTrigger(04F3E8F0) caller=0x%08X planted=%d orig=%u -> %u",
                      caller, has_sticky ? 1 : 0, orig_ret, ret);
            }
        }
    }
    return ret;
}

bool local_ped_has_planted_sticky_seh() {
    // Cached each script tick from MISC::IS_PROJECTILE_TYPE_WITHIN_DISTANCE (safe to read from any game thread).
    return g_planted_sticky_native.load(std::memory_order_relaxed);
}

// 0x0103DB80(world_pos4, filter12, a3, out32) -> CSafeZoneVolume*:
// Has only TWO external callers in the entire game binary, both of which enforce the SafeZone sticky-bomb lockout
// using filter 0x04F3EC10 (0x400020 | byte+8 bit 0):
//   1) 0x03AF28DB -> ret 0x03AF28E0 in CProjectile::UpdateStickyBombSafeZoneState (0x03AF2750):
//      Already verified projectile owner == local player (0x04DA28F0) and weapon has sticky-bomb flag (+0x34E & 8).
//      When non-null is returned inside a SafeZone, 0x03AF28E6 clears [sticky_proj + 0x30C] = 0 and decrements
//      global counter [0x09254968] to 0, causing DETONATE prompt 0xA87D41C1 (vtable 0x064E50D0 slot +0x250,
//      0x036A0A10) to return 0x1B1 (greyed out), despawning the sticky bomb after 10 s (0x03AF29B8), and aborting
//      CProjectile::Explode (0x03B02F52). Returning nullptr keeps [sticky_proj + 0x30C] == 1 and [0x09254968] >= 1.
//   2) 0x0256883C -> ret 0x02568841 in CProjectileManager::ShouldDetonateStickyBombPredicate (0x02568780),
//      called by 0x007B28BF -> 0x02568730 when DETONATE (0xA87D41C1) triggers:
//      Returning nullptr makes `test rax, rax; sete bl` set bl = 1 so planted sticky bombs inside SafeZones detonate.
void* __fastcall hk_query_sz_at_pos(const float* world_pos4, const void* filter12, uint32_t a3, void* out32) {
    if (!diag_bypass_all()) {
        const auto& api = adapter::api();
        const uintptr_t caller_rva = api.base
            ? (reinterpret_cast<uintptr_t>(_ReturnAddress()) - api.base)
            : 0;
        if (caller_rva == adapter::rva::combat_story::kStickySzTickRetSite) {
            g_sticky_sz_tick_hits.fetch_add(1u, std::memory_order_relaxed);
            return nullptr;
        }
        if (caller_rva == adapter::rva::combat_story::kStickyDetonatePredRetSite) {
            if (g_log) {
                static std::atomic<int> s_det_sz_logs{64};
                if (s_det_sz_logs.fetch_sub(1, std::memory_order_relaxed) > 0) {
                    g_log("ihack: allowed sticky-bomb detonation inside SafeZone volume (0x0256883C)");
                }
            }
            return nullptr;
        }
    }
    return g_orig_query_sz_at_pos ? g_orig_query_sz_at_pos(world_pos4, filter12, a3, out32) : nullptr;
}

// 0x005DB430 (IsLocalPlayerInSafeZone) is called ONLY by audNorthAudioEngine (0x005DB3B0, 0x005DB6E9, 0x04848F26)
// to activate club/SafeZone dynamic audio & PadHaptics bass mix scene 0xAB0410F1. Because we scrub [csz + 0xC4] = 0
// so weapons stay unlocked, the original function returned 0 inside clubs; returning the true SafeZone volume state
// restores native club subwoofer/PadHaptics vibration without re-locking any weapon!
uint8_t __fastcall hk_is_local_player_in_sz_audio() {
    if (!diag_bypass_all() && g_player_in_sz_vol_flag.load(std::memory_order_relaxed)) {
        return 1u;
    }
    return g_orig_is_local_player_in_sz_audio ? g_orig_is_local_player_in_sz_audio() : 0u;
}

uint8_t __fastcall hk_can_shake_pad(void* c_ctrl, const void* effect) {
    if (diag_bypass_all()) {
        return g_orig_can_shake_pad ? g_orig_can_shake_pad(c_ctrl, effect) : 0u;
    }
    return adapter::on_can_shake_pad_hook(c_ctrl, effect, g_orig_can_shake_pad);
}

void __fastcall hk_tick_rumble() {
    if (diag_bypass_all()) {
        if (g_orig_tick_rumble) g_orig_tick_rumble();
        return;
    }
    adapter::on_tick_rumble_hook(g_orig_tick_rumble);
}

void __fastcall hk_tick_player_pad_rumble(void* player_rumble) {
    if (diag_bypass_all()) {
        if (g_orig_tick_player_pad_rumble) g_orig_tick_player_pad_rumble(player_rumble);
        return;
    }
    adapter::on_tick_player_pad_rumble_hook(player_rumble, g_orig_tick_player_pad_rumble);
}

void __fastcall hk_iopad_update(void* io_pad) {
    if (diag_bypass_all()) {
        if (g_orig_iopad_update) g_orig_iopad_update(io_pad);
        return;
    }
    adapter::on_iopad_update_hook(io_pad, g_orig_iopad_update);
}

uint32_t __fastcall hk_throw_aim_eval(void* ctx) {
    uint32_t ret = g_orig_throw_aim_eval ? g_orig_throw_aim_eval(ctx) : 1u;
    if (ctx_is_local_ped_seh(ctx)) {
        static std::atomic<uint32_t> s_last{0xFFFFFFFFu};
        // 0x13E here only comes from the interior stance/motion-task checks (0x038CF630, task 0x11 +0x440, task 0x9C +0x458)
        // that run after every input/ragdoll/vehicle/target check has already passed -> allow the local player's throw.
        const bool ovr = (ret == 0x13Eu) && g_allow_player_weap_ctrl.load(std::memory_order_relaxed);
        log_throw_gate("aim(036B7810)", s_last, ret, ovr);
        if (ovr) ret = 1u;
    }
    return ret;
}

// ---- Generic CActionCondition::Evaluate logger (diagnostic) -------------------------------------
// Every CActionCondition vtable's Evaluate slot is redirected through a tiny per-vtable thunk that calls the original
// and then reports (ctx, ret, idx) here. Changes in the local player's result are logged per condition so the exact
// gate that blocks throwables (or anything else) in SafeZones/interiors shows up by vtable RVA and reason code.
constexpr size_t kMaxCondVtbls = 400;
uint64_t* g_cond_vtbl_slot[kMaxCondVtbls] = {};
uint64_t g_cond_vtbl_orig[kMaxCondVtbls] = {};
uint32_t g_cond_vtbl_rva[kMaxCondVtbls] = {};
std::atomic<uint32_t> g_cond_last[kMaxCondVtbls];
std::atomic<uint8_t> g_cond_logs[kMaxCondVtbls];
size_t g_cond_vtbl_count = 0;
uint8_t* g_cond_thunk_page = nullptr;

uint32_t __fastcall cond_eval_logger(void* ctx, uint32_t ret, uint32_t idx) {
    if (idx < kMaxCondVtbls && ctx_is_local_ped_seh(ctx)) {
        // Differential trace: every time a throwable is (re)equipped, log the FIRST evaluation of each condition (with its
        // result) and every later result change, so an outdoor throw can be compared line-by-line with a failed indoor one.
        if (g_holding_throwable_flag.load(std::memory_order_relaxed) ||
            g_has_planted_sticky_flag.load(std::memory_order_relaxed)) {
            static uint32_t s_gen_seen[kMaxCondVtbls] = {};
            static uint32_t s_thr_last[kMaxCondVtbls] = {};
            static uint16_t s_thr_changes[kMaxCondVtbls] = {};
            static std::atomic<int> s_thr_budget{4000};
            const uint32_t gen = g_throwable_equip_gen.load(std::memory_order_relaxed);
            const bool first = s_gen_seen[idx] != gen;
            if (first) s_thr_changes[idx] = 0;
            if (first || (s_thr_last[idx] != ret && ++s_thr_changes[idx] <= 12)) {
                s_gen_seen[idx] = gen;
                s_thr_last[idx] = ret;
                if (s_thr_budget.fetch_sub(1, std::memory_order_relaxed) > 0 && g_log) {
                    g_log("ihack: thr-trace gen=%u %s vt=0x%08X eval=0x%08X ret=0x%X interior=%d", gen,
                          first ? "FIRST " : "CHANGE", g_cond_vtbl_rva[idx],
                          static_cast<uint32_t>(g_cond_vtbl_orig[idx] - reinterpret_cast<uint64_t>(adapter::game_base())),
                          ret, g_player_interior_id.load(std::memory_order_relaxed) != 0 ? 1 : 0);
                }
            }
        }
        // While the local player holds a throwable, the interior (0x38) and interior-stance (0x13E) rejections are the
        // SafeZone/club throw locks -> allow them so aim-throw & quick-throw work like outdoors.
        bool ovr = false;
        // NOTE: never override 0x05D723E0 (vt 0x064D07A0): letting it pass makes the game run its indoor 'swap to another
        // weapon' action the moment you try to throw (grenade -> pistol).
        // Experiment: the blanket 0x38/0x13E override is OFF. Those codes include 'indoor-only' conditions whose actions
        // (e.g. weapon swap) must stay blocked; the real throw block is handled by the static 0x00D2DED0 patches.
        const bool no_ovr_cond = true;
        if (!no_ovr_cond && (ret == 0x38u || ret == 0x13Eu) && g_holding_throwable_flag.load(std::memory_order_relaxed) &&
            g_allow_player_weap_ctrl.load(std::memory_order_relaxed)) {
            ovr = true;
        }
        const uint32_t prev = g_cond_last[idx].exchange(ret, std::memory_order_relaxed);
        if (prev != ret) {
            static std::atomic<int> s_budget{2500};
            if (g_cond_logs[idx].fetch_add(1, std::memory_order_relaxed) < 10 &&
                s_budget.fetch_sub(1, std::memory_order_relaxed) > 0 && g_log) {
                g_log("ihack: cond vt=0x%08X eval=0x%08X ret 0x%X -> 0x%X%s (armed=%d thr=%d)", g_cond_vtbl_rva[idx],
                      static_cast<uint32_t>(g_cond_vtbl_orig[idx] - reinterpret_cast<uint64_t>(adapter::game_base())),
                      prev, ret, ovr ? " [ovr->1]" : "",
                      g_player_armed_flag.load(std::memory_order_relaxed) ? 1 : 0,
                      g_holding_throwable_flag.load(std::memory_order_relaxed) ? 1 : 0);
            }
        }
        if (ovr) return 1u;
    }
    return ret;
}

void install_action_condition_logger(uint8_t* base) {
    if (!base || g_cond_thunk_page) return;
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const auto* sec = IMAGE_FIRST_SECTION(nt);
        const uint64_t tag0 = reinterpret_cast<uint64_t>(base) + adapter::rva::combat_story::kActionCondVtblSlot0;
        const uint64_t tag1 = reinterpret_cast<uint64_t>(base) + adapter::rva::combat_story::kActionCondVtblSlot1;
        const uint64_t lo = reinterpret_cast<uint64_t>(base);
        const uint64_t hi = lo + nt->OptionalHeader.SizeOfImage;
        g_cond_thunk_page = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMaxCondVtbls * 64, MEM_COMMIT | MEM_RESERVE,
                                                               PAGE_EXECUTE_READWRITE));
        if (!g_cond_thunk_page) return;
        for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s) {
            if (std::memcmp(sec[s].Name, ".rdata", 6) != 0) continue;
            uint64_t* p = reinterpret_cast<uint64_t*>(base + sec[s].VirtualAddress);
            const size_t n = sec[s].Misc.VirtualSize / 8;
            for (size_t i = 0; i + 9 < n && g_cond_vtbl_count < kMaxCondVtbls; ++i) {
                if (p[i] != tag0 || p[i + 1] != tag1) continue;
                const uint64_t eval = p[i + adapter::rva::combat_story::kActionCondEvaluateSlot];
                if (eval < lo || eval >= hi) continue;
                const size_t k = g_cond_vtbl_count;
                uint8_t* t = g_cond_thunk_page + k * 64;
                size_t o = 0;
                auto put = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) t[o++] = x; };
                auto put64 = [&](uint64_t v) { std::memcpy(t + o, &v, 8); o += 8; };
                auto put32 = [&](uint32_t v) { std::memcpy(t + o, &v, 4); o += 4; };
                put({0x53});                         // push rbx
                put({0x48, 0x83, 0xEC, 0x20});       // sub rsp, 0x20
                put({0x48, 0x89, 0xD3});             // mov rbx, rdx (ctx)
                put({0x48, 0xB8}); put64(eval);      // mov rax, orig Evaluate
                put({0xFF, 0xD0});                   // call rax
                put({0x48, 0x89, 0xD9});             // mov rcx, rbx
                put({0x89, 0xC2});                   // mov edx, eax
                put({0x41, 0xB8}); put32(static_cast<uint32_t>(k)); // mov r8d, idx
                put({0x48, 0xB8}); put64(reinterpret_cast<uint64_t>(&cond_eval_logger));
                put({0xFF, 0xD0});                   // call rax
                put({0x48, 0x83, 0xC4, 0x20});       // add rsp, 0x20
                put({0x5B, 0xC3});                   // pop rbx; ret
                uint64_t* slot = &p[i + adapter::rva::combat_story::kActionCondEvaluateSlot];
                g_cond_vtbl_orig[k] = eval;
                g_cond_vtbl_rva[k] = static_cast<uint32_t>(reinterpret_cast<uint8_t*>(&p[i]) - base);
                g_cond_last[k].store(0xFFFFFFFFu, std::memory_order_relaxed);
                g_cond_logs[k].store(0, std::memory_order_relaxed);
                DWORD old = 0;
                if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) continue;
                InterlockedExchange64(reinterpret_cast<volatile LONG64*>(slot), static_cast<LONG64>(reinterpret_cast<uint64_t>(t)));
                VirtualProtect(slot, 8, old, &old);
                g_cond_vtbl_slot[k] = slot;
                ++g_cond_vtbl_count;
            }
        }
        FlushInstructionCache(GetCurrentProcess(), g_cond_thunk_page, kMaxCondVtbls * 64);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (g_log) g_log("ihack: action-condition logger hooked %zu vtables", g_cond_vtbl_count);
}

void uninstall_action_condition_logger() {
    for (size_t k = 0; k < g_cond_vtbl_count; ++k) {
        if (!g_cond_vtbl_slot[k]) continue;
        DWORD old = 0;
        if (VirtualProtect(g_cond_vtbl_slot[k], 8, PAGE_READWRITE, &old)) {
            InterlockedExchange64(reinterpret_cast<volatile LONG64*>(g_cond_vtbl_slot[k]), static_cast<LONG64>(g_cond_vtbl_orig[k]));
            VirtualProtect(g_cond_vtbl_slot[k], 8, old, &old);
        }
        g_cond_vtbl_slot[k] = nullptr;
    }
    g_cond_vtbl_count = 0;
    // Thunk page is intentionally leaked: another thread may still be returning through a thunk.
}

void install_prompt_hook() {
    if (g_prompt_target) return;
    uint8_t* base = adapter::game_base();
    if (!base) return;
    uint8_t* page = adapter::hooks::alloc_near_exec_page(base, 0x2000);
    if (!page) return;

    static constexpr uint8_t kPrologue[7] = {0x48, 0x39, 0x91, 0xD0, 0x0B, 0x00, 0x00};
    uint8_t* prompt_tgt = base + adapter::rva::prompts_input::kPromptSetText;
    void* orig_prompt = nullptr;
    if (!adapter::hooks::install_rel_detour(prompt_tgt, kPrologue, 7, 7, page, 0,
                                            reinterpret_cast<const void*>(&hk_prompt_set_text),
                                            g_prompt_saved, &orig_prompt)) {
        VirtualFree(page, 0, MEM_RELEASE);
        return;
    }
    g_orig_prompt_set_text = reinterpret_cast<PromptSetTextFn>(orig_prompt);
    g_prompt_page = page;
    g_prompt_target = prompt_tgt;

    static constexpr uint8_t kHoldPrologue[5] = {0x56, 0x48, 0x83, 0xEC, 0x20};
    static constexpr uint8_t kVisPrologue[5]  = {0x53, 0x48, 0x83, 0xEC, 0x20};
    void* orig_hold = nullptr;
    void* orig_vis  = nullptr;
    uint8_t* hold_tgt = base + adapter::rva::prompts_input::kPromptHoldDone;
    if (adapter::hooks::install_rel_detour(hold_tgt, kHoldPrologue, 5, 5, page, 64,
                                           reinterpret_cast<const void*>(&hk_prompt_hold_done),
                                           g_hold_saved, &orig_hold)) {
        g_orig_prompt_hold_done = reinterpret_cast<PromptHoldDoneFn>(orig_hold);
        g_hold_target = hold_tgt;
    }
    uint8_t* vis_tgt = base + adapter::rva::prompts_input::kPromptSetVis;
    if (adapter::hooks::install_rel_detour(vis_tgt, kVisPrologue, 5, 5, page, 128,
                                           reinterpret_cast<const void*>(&hk_prompt_set_vis),
                                           g_vis_saved, &orig_vis)) {
        g_orig_prompt_set_vis = reinterpret_cast<PromptSetVisFn>(orig_vis);
        g_vis_target = vis_tgt;
    }

    static constexpr uint8_t kDisableCtrlPrologue[6] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54};
    void* orig_dis_ctrl = nullptr;
    uint8_t* dis_ctrl_tgt = base + adapter::rva::prompts_input::kDisableControlAction;
    if (adapter::hooks::install_rel_detour(dis_ctrl_tgt, kDisableCtrlPrologue, 6, 6, page, 192,
                                           reinterpret_cast<const void*>(&hk_disable_control_action),
                                           g_disable_ctrl_saved, &orig_dis_ctrl)) {
        g_orig_disable_ctrl = reinterpret_cast<DisableCtrlFn>(orig_dis_ctrl);
        g_disable_ctrl_target = dis_ctrl_tgt;
    }

    static constexpr uint8_t kDisableAllCtrlPrologue[6] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28};
    void* orig_dis_all = nullptr;
    uint8_t* dis_all_tgt = base + adapter::rva::prompts_input::kDisableAllControlActions;
    if (adapter::hooks::install_rel_detour(dis_all_tgt, kDisableAllCtrlPrologue, 6, 6, page, 256,
                                           reinterpret_cast<const void*>(&hk_disable_all_control_actions),
                                           g_disable_all_ctrl_saved, &orig_dis_all)) {
        g_orig_disable_all_ctrl = reinterpret_cast<DisableAllCtrlFn>(orig_dis_all);
        g_disable_all_ctrl_target = dis_all_tgt;
    }

    static constexpr uint8_t kSuppressStarePrologue[5] = {0x41, 0x56, 0x56, 0x57, 0x53};
    void* orig_sup_stare = nullptr;
    uint8_t* sup_stare_tgt = base + adapter::rva::ui_waink::kShouldSuppressStareAgitation;
    if (adapter::hooks::install_rel_detour(sup_stare_tgt, kSuppressStarePrologue, 5, 5, page, 448,
                                           reinterpret_cast<const void*>(&hk_should_suppress_stare_agitation),
                                           g_suppress_stare_saved, &orig_sup_stare)) {
        g_orig_suppress_stare = reinterpret_cast<SuppressStareFn>(orig_sup_stare);
        g_suppress_stare_target = sup_stare_tgt;
    }

    static constexpr uint8_t kFindSzVolPrologue[6] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x38};
    void* orig_find_sz = nullptr;
    uint8_t* find_sz_tgt = base + adapter::rva::combat_story::kFindSafeZoneVolWithBit;
    if (adapter::hooks::install_rel_detour(find_sz_tgt, kFindSzVolPrologue, 6, 6, page, 512,
                                           reinterpret_cast<const void*>(&hk_find_sz_vol_with_bit),
                                           g_find_sz_vol_saved, &orig_find_sz)) {
        g_orig_find_sz_vol_bit = reinterpret_cast<FindSzVolBitFn>(orig_find_sz);
        g_find_sz_vol_target = find_sz_tgt;
    }

    static constexpr uint8_t kQuerySzVolPrologue[8] = {0x48, 0x83, 0xEC, 0x38, 0xC5, 0xF8, 0x28, 0x01};
    void* orig_query_sz = nullptr;
    uint8_t* query_sz_tgt = base + adapter::rva::combat_story::kQuerySafeZoneVolBit;
    if (adapter::hooks::install_rel_detour(query_sz_tgt, kQuerySzVolPrologue, 8, 8, page, 576,
                                           reinterpret_cast<const void*>(&hk_query_sz_vol_bit),
                                           g_query_sz_vol_saved, &orig_query_sz)) {
        g_orig_query_sz_vol_bit = reinterpret_cast<QuerySzVolBitFn>(orig_query_sz);
        g_query_sz_vol_target = query_sz_tgt;
    }

    static constexpr uint8_t kSzBitRestrAPrologue[6] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x58};
    void* orig_sz_a = nullptr;
    uint8_t* sz_a_tgt = base + adapter::rva::combat_story::kIsSafeZoneBitRestrictedA;
    if (adapter::hooks::install_rel_detour(sz_a_tgt, kSzBitRestrAPrologue, 6, 6, page, 640,
                                           reinterpret_cast<const void*>(&hk_is_sz_bit_restricted_a),
                                           g_sz_bit_restr_a_saved, &orig_sz_a)) {
        g_orig_is_sz_bit_restr_a = reinterpret_cast<IsSzBitRestrAFn>(orig_sz_a);
        g_sz_bit_restr_a_target = sz_a_tgt;
    }

    static constexpr uint8_t kAgitSuppPrologue[6] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x38};
    void* orig_agit_supp = nullptr;
    uint8_t* agit_supp_tgt = base + adapter::rva::combat_story::kIsAgitationSuppressedBySz;
    if (adapter::hooks::install_rel_detour(agit_supp_tgt, kAgitSuppPrologue, 6, 6, page, 704,
                                           reinterpret_cast<const void*>(&hk_is_agitation_suppressed_by_sz),
                                           g_agit_supp_by_sz_saved, &orig_agit_supp)) {
        g_orig_is_agit_supp_by_sz = reinterpret_cast<IsAgitSuppBySzFn>(orig_agit_supp);
        g_agit_supp_by_sz_target = agit_supp_tgt;
    }

    static constexpr uint8_t kCanUseIntWeapPrologue[6] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55};
    void* orig_int_weap = nullptr;
    uint8_t* int_weap_tgt = base + adapter::rva::combat_story::kCanPedUseInteriorWeapTag;
    if (adapter::hooks::install_rel_detour(int_weap_tgt, kCanUseIntWeapPrologue, 6, 6, page, 768,
                                           reinterpret_cast<const void*>(&hk_can_ped_use_interior_weapon_tag),
                                           g_can_use_int_weap_tag_saved, &orig_int_weap)) {
        g_orig_can_use_int_weap_tag = reinterpret_cast<CanUseIntWeapTagFn>(orig_int_weap);
        g_can_use_int_weap_tag_target = int_weap_tgt;
    }

    static constexpr uint8_t kThrowEquippedPrologue[7] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30};
    void* orig_thr_eq = nullptr;
    uint8_t* thr_eq_tgt = base + adapter::rva::combat_story::kThrowableEquippedEval;
    if (adapter::hooks::install_rel_detour(thr_eq_tgt, kThrowEquippedPrologue, 7, 7, page, 0x900,
                                           reinterpret_cast<const void*>(&hk_throw_equipped_eval),
                                           g_throw_equipped_eval_saved, &orig_thr_eq)) {
        g_orig_throw_equipped_eval = reinterpret_cast<ThrowEquippedEvalFn>(orig_thr_eq);
        g_throw_equipped_eval_target = thr_eq_tgt;
    }

    static constexpr uint8_t kThrowAimPrologue[8] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53};
    void* orig_thr_aim = nullptr;
    uint8_t* thr_aim_tgt = base + adapter::rva::combat_story::kThrowableAimThrowEval;
    if (adapter::hooks::install_rel_detour(thr_aim_tgt, kThrowAimPrologue, 8, 8, page, 0x940,
                                           reinterpret_cast<const void*>(&hk_throw_aim_eval),
                                           g_throw_aim_eval_saved, &orig_thr_aim)) {
        g_orig_throw_aim_eval = reinterpret_cast<ThrowAimEvalFn>(orig_thr_aim);
        g_throw_aim_eval_target = thr_aim_tgt;
    }
    if (g_log) g_log("ihack: throw-gate diagnostics (equipped=%d aim=%d)",
                     g_throw_equipped_eval_target ? 1 : 0, g_throw_aim_eval_target ? 1 : 0);
    {
        static constexpr uint8_t kPedOutdoorsPrologue[8] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54};
        void* orig_po = nullptr;
        uint8_t* po_tgt = base + adapter::rva::combat_story::kPedIsOutdoors;
        if (adapter::hooks::install_rel_detour(po_tgt, kPedOutdoorsPrologue, 8, 8, page, 0x980,
                                               reinterpret_cast<const void*>(&hk_ped_outdoors),
                                               g_ped_outdoors_saved, &orig_po)) {
            g_orig_ped_outdoors = reinterpret_cast<PedOutdoorsFn>(orig_po);
            g_ped_outdoors_target = po_tgt;
        }
        if (g_log) g_log("ihack: throwable outdoors-context hook %s", g_ped_outdoors_target ? "active" : "FAILED");
    }
    {
        // push rsi; sub rsp,0x30; test rcx,rcx  (8 bytes, stops before the rip-relative je)
        static constexpr uint8_t kPedRestrictedPrologue[8] = {0x56, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x85, 0xC9};
        void* orig_pr = nullptr;
        uint8_t* pr_tgt = base + adapter::rva::combat_story::kPedInRestrictedZone;
        if (adapter::hooks::install_rel_detour(pr_tgt, kPedRestrictedPrologue, 8, 8, page, 0x9C0,
                                               reinterpret_cast<const void*>(&hk_ped_in_restricted_zone),
                                               g_ped_restricted_saved, &orig_pr)) {
            g_orig_ped_restricted = reinterpret_cast<PedInRestrictedZoneFn>(orig_pr);
            g_ped_restricted_target = pr_tgt;
        }
        if (g_log) g_log("ihack: throwable SafeZone-restriction hook %s", g_ped_restricted_target ? "active" : "FAILED");
    }
    {
        static constexpr uint8_t kIndoorBanWeapPrologue[6] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28};
        void* orig_ibw = nullptr;
        uint8_t* ibw_tgt = base + adapter::rva::combat_story::kIsPedHoldingIndoorBanWeap;
        if (adapter::hooks::install_rel_detour(ibw_tgt, kIndoorBanWeapPrologue, 6, 6, page, 0xA00,
                                               reinterpret_cast<const void*>(&hk_is_ped_holding_indoor_ban_weap),
                                               g_holding_indoor_ban_weap_saved, &orig_ibw)) {
            g_orig_holding_indoor_ban_weap = reinterpret_cast<IsPedHoldingIndoorBanWeapFn>(orig_ibw);
            g_holding_indoor_ban_weap_target = ibw_tgt;
        }
        static constexpr uint8_t kRemoteTrigPrologue[5] = {0x56, 0x48, 0x83, 0xEC, 0x20};
        void* orig_rt = nullptr;
        uint8_t* rt_tgt = base + adapter::rva::combat_story::kCanLocalRemoteTrigger;
        if (adapter::hooks::install_rel_detour(rt_tgt, kRemoteTrigPrologue, 5, 5, page, 0xA40,
                                               reinterpret_cast<const void*>(&hk_can_local_remote_trigger),
                                               g_can_local_remote_trigger_saved, &orig_rt)) {
            g_orig_can_local_remote_trigger = reinterpret_cast<CanLocalRemoteTriggerFn>(orig_rt);
            g_can_local_remote_trigger_target = rt_tgt;
        }
        // push rsi; push rdi; push rbx; sub rsp, 0x270 (10 bytes, zero RIP-relative operands)
        static constexpr uint8_t kQuerySzAtPosPrologue[10] = {
            0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0x70, 0x02, 0x00, 0x00
        };
        void* orig_qsz_pos = nullptr;
        uint8_t* qsz_pos_tgt = base + adapter::rva::combat_story::kQuerySafeZoneAtPos;
        if (adapter::hooks::install_rel_detour(qsz_pos_tgt, kQuerySzAtPosPrologue, 10, 10, page, 0xA80,
                                               reinterpret_cast<const void*>(&hk_query_sz_at_pos),
                                               g_query_sz_at_pos_saved, &orig_qsz_pos)) {
            g_orig_query_sz_at_pos = reinterpret_cast<QuerySzAtPosFn>(orig_qsz_pos);
            g_query_sz_at_pos_target = qsz_pos_tgt;
        }
        // push r14; push rsi; push rdi; push rbp; push rbx (6 bytes, zero RIP-relative operands)
        static constexpr uint8_t kCanPedReactToBumpPrologue[6] = {
            0x41, 0x56, 0x56, 0x57, 0x55, 0x53
        };
        void* orig_bump = nullptr;
        uint8_t* bump_tgt = base + adapter::rva::combat_story::kCanPedReactToBump;
        if (adapter::hooks::install_rel_detour(bump_tgt, kCanPedReactToBumpPrologue, 6, 6, page, 0xAC0,
                                               reinterpret_cast<const void*>(&hk_can_ped_react_to_bump),
                                               g_can_ped_react_to_bump_saved, &orig_bump)) {
            g_orig_can_ped_react_to_bump = reinterpret_cast<CanPedReactToBumpFn>(orig_bump);
            g_can_ped_react_to_bump_target = bump_tgt;
        }
        // push rsi; push rdi; push rbx; sub rsp, 0x30 (7 bytes, zero RIP-relative operands)
        static constexpr uint8_t kCanPedAgitatePrologue[7] = {
            0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30
        };
        void* orig_agit = nullptr;
        uint8_t* agit_tgt = base + adapter::rva::combat_story::kCanPedAgitateInZone;
        if (adapter::hooks::install_rel_detour(agit_tgt, kCanPedAgitatePrologue, 7, 7, page, 0xB00,
                                               reinterpret_cast<const void*>(&hk_can_ped_agitate_in_zone),
                                               g_can_ped_agitate_saved, &orig_agit)) {
            g_orig_can_ped_agitate = reinterpret_cast<CanPedAgitateInZoneFn>(orig_agit);
            g_can_ped_agitate_target = agit_tgt;
        }
        // push rsi; push rdi; push rbx; sub rsp, 0x20 (7 bytes at 0x040FB720, zero RIP-relative operands)
        static constexpr uint8_t kIsScopeBlockedPrologue[7] = {
            0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20
        };
        void* orig_scope_blk = nullptr;
        uint8_t* scope_blk_tgt = base + adapter::rva::combat_story::kIsScopeBlockedByFocus;
        if (adapter::hooks::install_rel_detour(scope_blk_tgt, kIsScopeBlockedPrologue, 7, 7, page, 0xB40,
                                               reinterpret_cast<const void*>(&hk_is_scope_blocked_by_focus),
                                               g_is_scope_blocked_saved, &orig_scope_blk)) {
            g_orig_is_scope_blocked_by_focus = reinterpret_cast<IsScopeBlockedByFocusFn>(orig_scope_blk);
            g_is_scope_blocked_target = scope_blk_tgt;
        }
        // push rsi; push rdi; push rbx; sub rsp, 0x30 (7 bytes at 0x040FA440, zero RIP-relative operands)
        static constexpr uint8_t kVehBrushPrologue[7] = {
            0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30
        };
        void* orig_vbrush = nullptr;
        uint8_t* vbrush_tgt = base + adapter::rva::combat_story::kCanPedAgitateOnVehBrush;
        if (adapter::hooks::install_rel_detour(vbrush_tgt, kVehBrushPrologue, 7, 7, page, 0xB80,
                                               reinterpret_cast<const void*>(&hk_can_ped_agitate_on_veh_brush),
                                               g_can_ped_agitate_veh_brush_saved, &orig_vbrush)) {
            g_orig_can_ped_agitate_veh_brush = reinterpret_cast<CanPedAgitateOnVehBrushFn>(orig_vbrush);
            g_can_ped_agitate_veh_brush_target = vbrush_tgt;
        }
        // push rsi; sub rsp, 0x30 (5 bytes at 0x005DB430, zero RIP-relative operands)
        static constexpr uint8_t kIsLocalInSzAudioPrologue[5] = {
            0x56, 0x48, 0x83, 0xEC, 0x30
        };
        void* orig_sz_aud = nullptr;
        uint8_t* sz_aud_tgt = base + adapter::rva::radio::kIsLocalPlayerInSafeZoneAudio;
        if (adapter::hooks::install_rel_detour(sz_aud_tgt, kIsLocalInSzAudioPrologue, 5, 5, page, 0xBC0,
                                               reinterpret_cast<const void*>(&hk_is_local_player_in_sz_audio),
                                               g_is_local_player_in_sz_audio_saved, &orig_sz_aud)) {
            g_orig_is_local_player_in_sz_audio = reinterpret_cast<IsLocalPlayerInSzAudioFn>(orig_sz_aud);
            g_is_local_player_in_sz_audio_target = sz_aud_tgt;
        }
        adapter::rumble_bridge_init(g_log);
        // push rsi; push rdi; sub rsp, 0x38 (6 bytes at 0x02233CD0, zero RIP-relative operands)
        static constexpr uint8_t kCanShakePadPrologue[6] = {
            0x56, 0x57, 0x48, 0x83, 0xEC, 0x38
        };
        void* orig_can_shake = nullptr;
        uint8_t* can_shake_tgt = base + adapter::rva::prompts_input::kCanShakePad;
        if (adapter::hooks::install_rel_detour(can_shake_tgt, kCanShakePadPrologue, 6, 6, page, 0xC00,
                                               reinterpret_cast<const void*>(&hk_can_shake_pad),
                                               g_can_shake_pad_saved, &orig_can_shake)) {
            g_orig_can_shake_pad = reinterpret_cast<CanShakePadFn>(orig_can_shake);
            g_can_shake_pad_target = can_shake_tgt;
        }
        // push r15; push r14; push rsi; push rdi; push rbp; push rbx (8 bytes at 0x00C15E10, zero RIP-relative operands)
        static constexpr uint8_t kTickRumblePrologue[8] = {
            0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53
        };
        void* orig_tick_rum = nullptr;
        uint8_t* tick_rum_tgt = base + adapter::rva::prompts_input::kTickRumble;
        if (adapter::hooks::install_rel_detour(tick_rum_tgt, kTickRumblePrologue, 8, 8, page, 0xC40,
                                               reinterpret_cast<const void*>(&hk_tick_rumble),
                                               g_tick_rumble_saved, &orig_tick_rum)) {
            g_orig_tick_rumble = reinterpret_cast<TickRumbleFn>(orig_tick_rum);
            g_tick_rumble_target = tick_rum_tgt;
        }
        // push r15; push r14; push r13; push r12 (8 bytes at 0x007A4150, zero RIP-relative operands)
        static constexpr uint8_t kIoPadUpdatePrologue[8] = {
            0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54
        };
        void* orig_iopad_upd = nullptr;
        uint8_t* iopad_upd_tgt = base + adapter::rva::prompts_input::kIoPadUpdate;
        if (adapter::hooks::install_rel_detour(iopad_upd_tgt, kIoPadUpdatePrologue, 8, 8, page, 0xC80,
                                               reinterpret_cast<const void*>(&hk_iopad_update),
                                               g_iopad_update_saved, &orig_iopad_upd)) {
            g_orig_iopad_update = reinterpret_cast<IoPadUpdateFn>(orig_iopad_upd);
            g_iopad_update_target = iopad_upd_tgt;
        }
        // push r15; push r14; push rsi; push rdi; push rbp; push rbx (8 bytes at 0x00538C60, zero RIP-relative operands)
        static constexpr uint8_t kTickPlayerPadRumblePrologue[8] = {
            0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53
        };
        void* orig_tick_ppr = nullptr;
        uint8_t* tick_ppr_tgt = base + adapter::rva::prompts_input::kTickPlayerPadRumble;
        if (adapter::hooks::install_rel_detour(tick_ppr_tgt, kTickPlayerPadRumblePrologue, 8, 8, page, 0xCC0,
                                               reinterpret_cast<const void*>(&hk_tick_player_pad_rumble),
                                               g_tick_player_pad_rumble_saved, &orig_tick_ppr)) {
            g_orig_tick_player_pad_rumble = reinterpret_cast<TickPlayerPadRumbleFn>(orig_tick_ppr);
            g_tick_player_pad_rumble_target = tick_ppr_tgt;
        }
        // Story-character direct ADS entry hooks (LT/L2/RMB & R3/MMB while armed; unarmed L2/R2 talk untouched):
        // 0x01A29590: push r15; push r14; push r13 (6B)
        static constexpr uint8_t kInteractiveFocusUpdPrologue[6] = {
            0x41, 0x57, 0x41, 0x56, 0x41, 0x55
        };
        void* orig_ifoc_upd = nullptr;
        uint8_t* ifoc_upd_tgt = base + adapter::rva::combat_story::kPlayerInteractiveFocusUpdate;
        if (adapter::hooks::install_rel_detour(ifoc_upd_tgt, kInteractiveFocusUpdPrologue, 6, 6, page, 0xD00,
                                               reinterpret_cast<const void*>(&hk_interactive_focus_update),
                                               g_interactive_focus_update_saved, &orig_ifoc_upd)) {
            g_orig_interactive_focus_update = reinterpret_cast<PlayerInteractiveFocusUpdateFn>(orig_ifoc_upd);
            g_interactive_focus_update_target = ifoc_upd_tgt;
        }
        // 0x0089E410: push rsi; push rdi; push rbx; sub rsp, 0x40 (7B)
        static constexpr uint8_t kAimCtrlUpdPrologue[7] = {
            0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x40
        };
        void* orig_aim_upd = nullptr;
        uint8_t* aim_upd_tgt = base + adapter::rva::combat_story::kPlayerAimControllerUpdate;
        if (adapter::hooks::install_rel_detour(aim_upd_tgt, kAimCtrlUpdPrologue, 7, 7, page, 0xD40,
                                               reinterpret_cast<const void*>(&hk_aim_controller_update),
                                               g_aim_controller_update_saved, &orig_aim_upd)) {
            g_orig_aim_controller_update = reinterpret_cast<PlayerAimControllerUpdateFn>(orig_aim_upd);
            g_aim_controller_update_target = aim_upd_tgt;
        }
        // 0x00D52010: push r15; push r14; push r12 (6B)
        static constexpr uint8_t kAimCtrlPostUpdPrologue[6] = {
            0x41, 0x57, 0x41, 0x56, 0x41, 0x54
        };
        void* orig_aim_post = nullptr;
        uint8_t* aim_post_tgt = base + adapter::rva::combat_story::kPlayerAimControllerPostUpdate;
        if (adapter::hooks::install_rel_detour(aim_post_tgt, kAimCtrlPostUpdPrologue, 6, 6, page, 0xD80,
                                               reinterpret_cast<const void*>(&hk_aim_controller_post_update),
                                               g_aim_controller_post_update_saved, &orig_aim_post)) {
            g_orig_aim_controller_post_update = reinterpret_cast<PlayerAimControllerPostUpdateFn>(orig_aim_post);
            g_aim_controller_post_update_target = aim_post_tgt;
        }
        // 0x04333C10: push rsi; push rdi; push rbp; push rbx; sub rsp, 0x48 (8B)
        static constexpr uint8_t kEvalExt12GatePrologue[8] = {
            0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x48
        };
        void* orig_ext12_gate = nullptr;
        uint8_t* ext12_gate_tgt = base + adapter::rva::combat_story::kEvalTargetExt12WeaponGate;
        if (adapter::hooks::install_rel_detour(ext12_gate_tgt, kEvalExt12GatePrologue, 8, 8, page, 0xDC0,
                                               reinterpret_cast<const void*>(&hk_eval_target_ext12_weapon_gate),
                                               g_eval_target_ext12_weap_gate_saved, &orig_ext12_gate)) {
            g_orig_eval_target_ext12_weap_gate = reinterpret_cast<EvalTargetExt12WeaponGateFn>(orig_ext12_gate);
            g_eval_target_ext12_weap_gate_target = ext12_gate_tgt;
        }
        // 0x043345E0: push r14; push rsi; push rdi; push rbp; push rbx (6B)
        static constexpr uint8_t kFriendlyStoryTargetPrologue[6] = {
            0x41, 0x56, 0x56, 0x57, 0x55, 0x53
        };
        void* orig_friendly_gate = nullptr;
        uint8_t* friendly_gate_tgt = base + adapter::rva::combat_story::kIsFriendlyOrStoryTargetGate;
        if (adapter::hooks::install_rel_detour(friendly_gate_tgt, kFriendlyStoryTargetPrologue, 6, 6, page, 0xE00,
                                               reinterpret_cast<const void*>(&hk_is_friendly_or_story_target_gate),
                                               g_is_friendly_story_target_gate_saved, &orig_friendly_gate)) {
            g_orig_is_friendly_story_target_gate = reinterpret_cast<IsFriendlyOrStoryTargetGateFn>(orig_friendly_gate);
            g_is_friendly_story_target_gate_target = friendly_gate_tgt;
        }
        // 0x04334350: push r15; push r14; push r12 (6B)
        static constexpr uint8_t kEvalReticleGatePrologue[6] = {
            0x41, 0x57, 0x41, 0x56, 0x41, 0x54
        };
        void* orig_reticle_gate = nullptr;
        uint8_t* reticle_gate_tgt = base + adapter::rva::combat_story::kEvalReticleTargetWeaponGate;
        if (adapter::hooks::install_rel_detour(reticle_gate_tgt, kEvalReticleGatePrologue, 6, 6, page, 0xE40,
                                               reinterpret_cast<const void*>(&hk_eval_reticle_target_weapon_gate),
                                               g_eval_reticle_target_weap_gate_saved, &orig_reticle_gate)) {
            g_orig_eval_reticle_target_weap_gate = reinterpret_cast<EvalReticleTargetWeaponGateFn>(orig_reticle_gate);
            g_eval_reticle_target_weap_gate_target = reticle_gate_tgt;
        }
        // 0x04FC10B0: push r14; push rsi; push rdi; push rbx; sub rsp, 0x68 (9B)
        static constexpr uint8_t kBumpInnerPrologue[9] = {
            0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x68
        };
        void* orig_bump_inner = nullptr;
        uint8_t* bump_inner_tgt = base + adapter::rva::combat_story::kCanPedReactToBumpInner;
        if (adapter::hooks::install_rel_detour(bump_inner_tgt, kBumpInnerPrologue, 9, 9, page, 0xE80,
                                               reinterpret_cast<const void*>(&hk_can_ped_react_to_bump_inner),
                                               g_can_ped_react_to_bump_inner_saved, &orig_bump_inner)) {
            g_orig_can_ped_react_to_bump_inner = reinterpret_cast<CanPedReactToBumpInnerFn>(orig_bump_inner);
            g_can_ped_react_to_bump_inner_target = bump_inner_tgt;
        }
        // 0x0077CDC0: push rsi; sub rsp, 0x20 (5B, stops before RIP-rel mov rax at +5)
        static constexpr uint8_t kAgitEscPrologue[5] = {
            0x56, 0x48, 0x83, 0xEC, 0x20
        };
        void* orig_agit_esc = nullptr;
        uint8_t* agit_esc_tgt = base + adapter::rva::combat_story::kCanPedEscalateAgitation;
        if (adapter::hooks::install_rel_detour(agit_esc_tgt, kAgitEscPrologue, 5, 5, page, 0xEC0,
                                               reinterpret_cast<const void*>(&hk_can_ped_escalate_agitation),
                                               g_can_ped_escalate_agitation_saved, &orig_agit_esc)) {
            g_orig_can_ped_escalate_agitation = reinterpret_cast<CanPedEscalateAgitationFn>(orig_agit_esc);
            g_can_ped_escalate_agitation_target = agit_esc_tgt;
        }
        // 0x00C1E520: push r14; push rsi; push rdi; push rbp; push rbx; sub rsp, 0x20 (10B)
        static constexpr uint8_t kBumpHostilePrologue[10] = {
            0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x20
        };
        void* orig_bump_hostile = nullptr;
        uint8_t* bump_hostile_tgt = base + adapter::rva::combat_story::kIsBumpHostileInZone;
        if (adapter::hooks::install_rel_detour(bump_hostile_tgt, kBumpHostilePrologue, 10, 10, page, 0xF00,
                                               reinterpret_cast<const void*>(&hk_is_bump_hostile_in_zone),
                                               g_is_bump_hostile_in_zone_saved, &orig_bump_hostile)) {
            g_orig_is_bump_hostile_in_zone = reinterpret_cast<IsBumpHostileInZoneFn>(orig_bump_hostile);
            g_is_bump_hostile_in_zone_target = bump_hostile_tgt;
        }
        if (g_log) g_log("ihack: remote-trigger & bump SafeZone hooks (indoor_ban=%d can_trig=%d ped_sz_trig=%d sticky_sz_pos=%d bump_peace=%d/%d/%d loiter_peace=%d/%d vbrush=%d scope_npc=%d story_ads=%d/%d/%d/%d/%d/%d sz_aud=%d rumble=%d/%d/%d/%d)",
                         g_holding_indoor_ban_weap_target ? 1 : 0,
                         g_can_local_remote_trigger_target ? 1 : 0,
                         g_ped_restricted_target ? 1 : 0,
                         g_query_sz_at_pos_target ? 1 : 0,
                         g_can_ped_react_to_bump_target ? 1 : 0,
                         g_can_ped_react_to_bump_inner_target ? 1 : 0,
                         g_is_bump_hostile_in_zone_target ? 1 : 0,
                         g_can_ped_agitate_target ? 1 : 0,
                         g_can_ped_escalate_agitation_target ? 1 : 0,
                         g_can_ped_agitate_veh_brush_target ? 1 : 0,
                         g_is_scope_blocked_target ? 1 : 0,
                         g_interactive_focus_update_target ? 1 : 0,
                         g_aim_controller_update_target ? 1 : 0,
                         g_aim_controller_post_update_target ? 1 : 0,
                         g_eval_target_ext12_weap_gate_target ? 1 : 0,
                         g_is_friendly_story_target_gate_target ? 1 : 0,
                         g_eval_reticle_target_weap_gate_target ? 1 : 0,
                         g_is_local_player_in_sz_audio_target ? 1 : 0,
                         g_can_shake_pad_target ? 1 : 0,
                         g_tick_rumble_target ? 1 : 0,
                         g_iopad_update_target ? 1 : 0,
                         g_tick_player_pad_rumble_target ? 1 : 0);
    }
    // Diagnostic-only CActionCondition vtable logger: off by default (put cond_trace in imedia_diag.txt to enable).
    if (adapter::diag_has("cond_trace")) install_action_condition_logger(base);

    // Null-guard CTaskArrest/CopTackle FindTaskByType(..., 0x84) dereferences -> jump cleanly to kCopTackleExitSite when rax == 0!
    {
        auto install_rax_null_guard = [&](uintptr_t site_rva, const uint8_t* exp, size_t len, size_t page_off,
                                          uint8_t*& out_tgt, uint8_t* out_saved) {
            uint8_t* site = base + site_rva;
            uint8_t* exit_site = base + adapter::rva::prompts_input::kCopTackleExitSite;
            static constexpr uint8_t kExitExp[2] = {0x31, 0xC9};
            if (!readable_ptr(reinterpret_cast<uint64_t>(site), len) ||
                !readable_ptr(reinterpret_cast<uint64_t>(exit_site), 2)) return;
            if (std::memcmp(site, exp, len) != 0 || std::memcmp(exit_site, kExitExp, 2) != 0) return;
            uint8_t* stub_g = page + page_off;
            const int64_t rel_g = static_cast<int64_t>(stub_g - (site + 5));
            if (rel_g > INT32_MAX || rel_g < INT32_MIN) return;
            // test rax, rax; jnz +14; jmp [rip+0] -> exit_site; <stolen>; jmp [rip+0] -> site+len
            stub_g[0] = 0x48; stub_g[1] = 0x85; stub_g[2] = 0xC0;
            stub_g[3] = 0x75; stub_g[4] = 0x0E;
            adapter::hooks::write_abs_jmp14(stub_g + 5, exit_site);
            std::memcpy(stub_g + 19, exp, len);
            adapter::hooks::write_abs_jmp14(stub_g + 19 + len, site + len);
            uint8_t jmp_patch[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
            const int32_t r32_g = static_cast<int32_t>(rel_g);
            std::memcpy(jmp_patch + 1, &r32_g, 4);
            std::memcpy(out_saved, site, len);
            if (adapter::hooks::write_code_bytes(site, jmp_patch, len)) {
                out_tgt = site;
            }
        };
        static constexpr uint8_t kTackleExpA[7] = {0x44, 0x8B, 0x80, 0x38, 0x08, 0x00, 0x00};
        static constexpr uint8_t kTackleExpB[6] = {0x8B, 0x90, 0x48, 0x09, 0x00, 0x00};
        install_rax_null_guard(adapter::rva::prompts_input::kCopTackleNullSiteA, kTackleExpA, 7, 320, g_tackle_a_target, g_tackle_a_saved);
        install_rax_null_guard(adapter::rva::prompts_input::kCopTackleNullSiteB, kTackleExpB, 6, 384, g_tackle_b_target, g_tackle_b_saved);

        // Null-guard 0x04E682E0(rcx, rdx) when 0x00FDD29F passes rcx == NULL ([r14] == 0) -> return 0 instead of AV reading [0x60] at 0x04E683B5!
        {
            static constexpr uint8_t kSlotQueryExp[6] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55};
            uint8_t* site = base + adapter::rva::prompts_input::kArraySlotQueryNullSite;
            if (readable_ptr(reinterpret_cast<uint64_t>(site), 6) && std::memcmp(site, kSlotQueryExp, 6) == 0) {
                uint8_t* stub_s = page + 832;
                const int64_t rel_s = static_cast<int64_t>(stub_s - (site + 5));
                if (rel_s <= INT32_MAX && rel_s >= INT32_MIN) {
                    // test rcx, rcx; jnz +3; xor eax, eax; ret; <stolen 6>; jmp [rip+0] -> site+6
                    stub_s[0] = 0x48; stub_s[1] = 0x85; stub_s[2] = 0xC9;
                    stub_s[3] = 0x75; stub_s[4] = 0x03;
                    stub_s[5] = 0x31; stub_s[6] = 0xC0; stub_s[7] = 0xC3;
                    std::memcpy(stub_s + 8, kSlotQueryExp, 6);
                    adapter::hooks::write_abs_jmp14(stub_s + 14, site + 6);
                    uint8_t jp[6] = {0xE9, 0, 0, 0, 0, 0x90};
                    const int32_t r32 = static_cast<int32_t>(rel_s);
                    std::memcpy(jp + 1, &r32, 4);
                    std::memcpy(g_slot_query_guard_saved, site, 6);
                    if (adapter::hooks::write_code_bytes(site, jp, 6)) {
                        g_slot_query_guard_target = site;
                    }
                }
            }
        }

        // Null-guard 0x002F245F (`test byte ptr [rax+0x11], 4; jne 0x2F25F1`) when 0x04DD7540 returns rax == NULL!
        {
            static constexpr uint8_t kVehDmgExp[10] = {0xF6, 0x40, 0x11, 0x04, 0x0F, 0x85, 0x88, 0x01, 0x00, 0x00};
            uint8_t* site = base + adapter::rva::prompts_input::kVehDmgFlagsNullSite;
            if (readable_ptr(reinterpret_cast<uint64_t>(site), 10) && std::memcmp(site, kVehDmgExp, 10) == 0) {
                uint8_t* stub_v = page + 896;
                const int64_t rel_v = static_cast<int64_t>(stub_v - (site + 5));
                if (rel_v <= INT32_MAX && rel_v >= INT32_MIN) {
                    // +0: test rax, rax (3B); +3: jz +20 (-> +25) (2B); +5: test byte ptr [rax+0x11], 4 (4B); +9: jz +14 (-> +25) (2B);
                    // +11: jmp [rip+0] -> 0x002F25F1 (14B); +25: jmp [rip+0] -> 0x002F2469 (14B)
                    stub_v[0] = 0x48; stub_v[1] = 0x85; stub_v[2] = 0xC0;
                    stub_v[3] = 0x74; stub_v[4] = 0x14;
                    stub_v[5] = 0xF6; stub_v[6] = 0x40; stub_v[7] = 0x11; stub_v[8] = 0x04;
                    stub_v[9] = 0x74; stub_v[10] = 0x0E;
                    adapter::hooks::write_abs_jmp14(stub_v + 11, base + adapter::rva::prompts_input::kVehDmgFlagsTrueTarget);
                    adapter::hooks::write_abs_jmp14(stub_v + 25, base + adapter::rva::prompts_input::kVehDmgFlagsSkipTarget);
                    uint8_t jp[10] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90};
                    const int32_t r32 = static_cast<int32_t>(rel_v);
                    std::memcpy(jp + 1, &r32, 4);
                    std::memcpy(g_veh_dmg_guard_saved, site, 10);
                    if (adapter::hooks::write_code_bytes(site, jp, 10)) {
                        g_veh_dmg_guard_target = site;
                    }
                }
            }
        }
    }
    // Diagnostic call counters on the native gore pipeline (fully transparent stubs: `lock inc [counter]`, stolen pushes, jmp back):
    {
        struct CHook { uintptr_t rva; uint8_t exp[6]; size_t stub_off; size_t cnt_off; int idx; };
        static constexpr CHook kHooks[3] = {
            {adapter::rva::gore::kGoreLimbHandler,  {0x41, 0x57, 0x41, 0x56, 0x41, 0x55}, 0x600, 0x700, 0},
            {adapter::rva::gore::kAmputateJoint,    {0x41, 0x57, 0x41, 0x56, 0x56, 0x57}, 0x640, 0x704, 1},
            {adapter::rva::gore::kAmputateLimbMesh, {0x41, 0x57, 0x41, 0x56, 0x41, 0x55}, 0x680, 0x708, 2},
        };
        for (const auto& h : kHooks) {
            uint8_t* site = base + h.rva;
            if (!readable_ptr(reinterpret_cast<uint64_t>(site), 6) || std::memcmp(site, h.exp, 6) != 0) continue;
            uint8_t* stub = page + h.stub_off;
            volatile LONG* cnt = reinterpret_cast<volatile LONG*>(page + h.cnt_off);
            *cnt = 0;
            // lock inc dword ptr [rip + rel32]
            stub[0] = 0xF0; stub[1] = 0xFF; stub[2] = 0x05;
            const int32_t crel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cnt) - reinterpret_cast<intptr_t>(stub + 7));
            std::memcpy(stub + 3, &crel, 4);
            std::memcpy(stub + 7, h.exp, 6);
            adapter::hooks::write_abs_jmp14(stub + 13, site + 6);
            const int64_t rel = static_cast<int64_t>(stub - (site + 5));
            if (rel > INT32_MAX || rel < INT32_MIN) continue;
            uint8_t jp[6] = {0xE9, 0, 0, 0, 0, 0x90};
            const int32_t r32 = static_cast<int32_t>(rel);
            std::memcpy(jp + 1, &r32, 4);
            std::memcpy(g_gore_hook_saved[h.idx], site, 6);
            if (!adapter::hooks::write_code_bytes(site, jp, 6)) continue;
            g_gore_hook_target[h.idx] = site;
            g_gore_counter[h.idx] = cnt;
        }
    }
    if (g_log) g_log("ihack: gore diag counters (4660=%d B830=%d BA20=%d)",
                     g_gore_hook_target[0] ? 1 : 0, g_gore_hook_target[1] ? 1 : 0, g_gore_hook_target[2] ? 1 : 0);
    // Branch counters inside AmputateLimbMesh: 0 = async limb job path, 1 = direct limb path, 2 = limb-hide applier body.
    {
        struct BHook { uintptr_t rva; uint8_t len; uint8_t exp[10]; size_t stub_off; size_t cnt_off; };
        static constexpr BHook kB[3] = {
            {adapter::rva::gore::kAmputateMeshAsyncSite,  10, {0x48, 0x8D, 0x44, 0x24, 0x50, 0x48, 0x8D, 0x54, 0x24, 0x78}, 0x800, 0x70C},
            {adapter::rva::gore::kAmputateMeshDirectSite, 8,  {0x89, 0xE9, 0x48, 0x89, 0xFA, 0x49, 0x89, 0xF0},             0x840, 0x710},
            {adapter::rva::gore::kLimbHideApplierSite,    5,  {0x4C, 0x89, 0xF1, 0x89, 0xC3},                               0x880, 0x714},
        };
        for (int bi = 0; bi < 3; ++bi) {
            const auto& h = kB[bi];
            uint8_t* site = base + h.rva;
            if (!readable_ptr(reinterpret_cast<uint64_t>(site), h.len) || std::memcmp(site, h.exp, h.len) != 0) continue;
            uint8_t* stub = page + h.stub_off;
            volatile LONG* cnt = reinterpret_cast<volatile LONG*>(page + h.cnt_off);
            *cnt = 0;
            stub[0] = 0xF0; stub[1] = 0xFF; stub[2] = 0x05;
            const int32_t crel = static_cast<int32_t>(reinterpret_cast<intptr_t>(cnt) - reinterpret_cast<intptr_t>(stub + 7));
            std::memcpy(stub + 3, &crel, 4);
            std::memcpy(stub + 7, h.exp, h.len);
            adapter::hooks::write_abs_jmp14(stub + 7 + h.len, site + h.len);
            const int64_t rel = static_cast<int64_t>(stub - (site + 5));
            if (rel > INT32_MAX || rel < INT32_MIN) continue;
            uint8_t jp[10] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90};
            const int32_t r32 = static_cast<int32_t>(rel);
            std::memcpy(jp + 1, &r32, 4);
            std::memcpy(g_gore_bhook_saved[bi], site, h.len);
            if (!adapter::hooks::write_code_bytes(site, jp, h.len)) continue;
            g_gore_bhook_target[bi] = site;
            g_gore_bhook_len[bi] = h.len;
            g_gore_bcounter[bi] = cnt;
        }
    }
    if (g_log) g_log("ihack: UI_PROMPT hooks active (set_text=1 hold=%d vis=%d dis_ctrl=%d dis_all=%d sz_calm=%d/%d/%d/%d int_weap=%d crash_guards=%d/%d/%d/%d)",
                     g_hold_target ? 1 : 0, g_vis_target ? 1 : 0,
                     g_disable_ctrl_target ? 1 : 0, g_disable_all_ctrl_target ? 1 : 0,
                     g_find_sz_vol_target ? 1 : 0, g_query_sz_vol_target ? 1 : 0,
                     g_sz_bit_restr_a_target ? 1 : 0, g_agit_supp_by_sz_target ? 1 : 0,
                     g_can_use_int_weap_tag_target ? 1 : 0,
                     g_tackle_a_target ? 1 : 0, g_tackle_b_target ? 1 : 0,
                     g_slot_query_guard_target ? 1 : 0, g_veh_dmg_guard_target ? 1 : 0);
}

void uninstall_prompt_hook() {
    for (int gi = 0; gi < 3; ++gi) {
        adapter::hooks::restore_detour(g_gore_hook_target[gi], g_gore_hook_saved[gi], 6);
        g_gore_counter[gi] = nullptr;
        if (g_gore_bhook_target[gi]) {
            adapter::hooks::restore_detour(g_gore_bhook_target[gi], g_gore_bhook_saved[gi], g_gore_bhook_len[gi]);
        }
        g_gore_bcounter[gi] = nullptr;
    }
    adapter::hooks::restore_detour(g_veh_dmg_guard_target, g_veh_dmg_guard_saved, 10);
    adapter::hooks::restore_detour(g_slot_query_guard_target, g_slot_query_guard_saved, 6);
    adapter::hooks::restore_detour(g_tackle_b_target, g_tackle_b_saved, 6);
    adapter::hooks::restore_detour(g_tackle_a_target, g_tackle_a_saved, 7);
    uninstall_action_condition_logger();
    adapter::hooks::restore_detour(g_is_bump_hostile_in_zone_target, g_is_bump_hostile_in_zone_saved, 10);
    g_orig_is_bump_hostile_in_zone = nullptr;
    adapter::hooks::restore_detour(g_can_ped_escalate_agitation_target, g_can_ped_escalate_agitation_saved, 5);
    g_orig_can_ped_escalate_agitation = nullptr;
    adapter::hooks::restore_detour(g_can_ped_react_to_bump_inner_target, g_can_ped_react_to_bump_inner_saved, 9);
    g_orig_can_ped_react_to_bump_inner = nullptr;
    adapter::hooks::restore_detour(g_eval_reticle_target_weap_gate_target, g_eval_reticle_target_weap_gate_saved, 6);
    g_orig_eval_reticle_target_weap_gate = nullptr;
    adapter::hooks::restore_detour(g_is_friendly_story_target_gate_target, g_is_friendly_story_target_gate_saved, 6);
    g_orig_is_friendly_story_target_gate = nullptr;
    adapter::hooks::restore_detour(g_eval_target_ext12_weap_gate_target, g_eval_target_ext12_weap_gate_saved, 8);
    g_orig_eval_target_ext12_weap_gate = nullptr;
    adapter::hooks::restore_detour(g_aim_controller_post_update_target, g_aim_controller_post_update_saved, 6);
    g_orig_aim_controller_post_update = nullptr;
    adapter::hooks::restore_detour(g_aim_controller_update_target, g_aim_controller_update_saved, 7);
    g_orig_aim_controller_update = nullptr;
    adapter::hooks::restore_detour(g_interactive_focus_update_target, g_interactive_focus_update_saved, 6);
    g_orig_interactive_focus_update = nullptr;
    adapter::hooks::restore_detour(g_tick_player_pad_rumble_target, g_tick_player_pad_rumble_saved, 8);
    g_orig_tick_player_pad_rumble = nullptr;
    adapter::hooks::restore_detour(g_iopad_update_target, g_iopad_update_saved, 8);
    g_orig_iopad_update = nullptr;
    adapter::hooks::restore_detour(g_tick_rumble_target, g_tick_rumble_saved, 8);
    g_orig_tick_rumble = nullptr;
    adapter::hooks::restore_detour(g_can_shake_pad_target, g_can_shake_pad_saved, 6);
    g_orig_can_shake_pad = nullptr;
    adapter::rumble_bridge_shutdown();
    adapter::hooks::restore_detour(g_is_local_player_in_sz_audio_target, g_is_local_player_in_sz_audio_saved, 5);
    g_orig_is_local_player_in_sz_audio = nullptr;
    adapter::hooks::restore_detour(g_can_ped_agitate_veh_brush_target, g_can_ped_agitate_veh_brush_saved, 7);
    g_orig_can_ped_agitate_veh_brush = nullptr;
    adapter::hooks::restore_detour(g_is_scope_blocked_target, g_is_scope_blocked_saved, 7);
    g_orig_is_scope_blocked_by_focus = nullptr;
    adapter::hooks::restore_detour(g_can_ped_agitate_target, g_can_ped_agitate_saved, 7);
    g_orig_can_ped_agitate = nullptr;
    adapter::hooks::restore_detour(g_can_ped_react_to_bump_target, g_can_ped_react_to_bump_saved, 6);
    g_orig_can_ped_react_to_bump = nullptr;
    adapter::hooks::restore_detour(g_query_sz_at_pos_target, g_query_sz_at_pos_saved, 10);
    g_orig_query_sz_at_pos = nullptr;
    adapter::hooks::restore_detour(g_can_local_remote_trigger_target, g_can_local_remote_trigger_saved, 5);
    g_orig_can_local_remote_trigger = nullptr;
    adapter::hooks::restore_detour(g_holding_indoor_ban_weap_target, g_holding_indoor_ban_weap_saved, 6);
    g_orig_holding_indoor_ban_weap = nullptr;
    adapter::hooks::restore_detour(g_ped_outdoors_target, g_ped_outdoors_saved, 8);
    g_orig_ped_outdoors = nullptr;
    adapter::hooks::restore_detour(g_ped_restricted_target, g_ped_restricted_saved, 8);
    g_orig_ped_restricted = nullptr;
    adapter::hooks::restore_detour(g_throw_aim_eval_target, g_throw_aim_eval_saved, 8);
    adapter::hooks::restore_detour(g_throw_equipped_eval_target, g_throw_equipped_eval_saved, 7);
    g_orig_throw_aim_eval = nullptr;
    g_orig_throw_equipped_eval = nullptr;
    adapter::hooks::restore_detour(g_can_use_int_weap_tag_target, g_can_use_int_weap_tag_saved, 6);
    adapter::hooks::restore_detour(g_agit_supp_by_sz_target, g_agit_supp_by_sz_saved, 6);
    adapter::hooks::restore_detour(g_sz_bit_restr_a_target, g_sz_bit_restr_a_saved, 6);
    adapter::hooks::restore_detour(g_query_sz_vol_target, g_query_sz_vol_saved, 8);
    adapter::hooks::restore_detour(g_find_sz_vol_target, g_find_sz_vol_saved, 6);
    adapter::hooks::restore_detour(g_suppress_stare_target, g_suppress_stare_saved, 5);
    adapter::hooks::restore_detour(g_disable_all_ctrl_target, g_disable_all_ctrl_saved, 6);
    adapter::hooks::restore_detour(g_disable_ctrl_target, g_disable_ctrl_saved, 6);
    adapter::hooks::restore_detour(g_vis_target, g_vis_saved, 5);
    adapter::hooks::restore_detour(g_hold_target, g_hold_saved, 5);
    adapter::hooks::restore_detour(g_prompt_target, g_prompt_saved, 7);
    g_orig_can_use_int_weap_tag = nullptr;
    g_orig_is_agit_supp_by_sz = nullptr;
    g_orig_is_sz_bit_restr_a = nullptr;
    g_orig_query_sz_vol_bit = nullptr;
    g_orig_find_sz_vol_bit = nullptr;
    g_orig_suppress_stare = nullptr;
    g_orig_disable_all_ctrl = nullptr;
    g_orig_disable_ctrl = nullptr;
    g_orig_prompt_set_vis = nullptr;
    g_orig_prompt_hold_done = nullptr;
    g_orig_prompt_set_text = nullptr;
    if (g_prompt_page) {
        VirtualFree(g_prompt_page, 0, MEM_RELEASE);
        g_prompt_page = nullptr;
    }
}

// ---- SafeZone / Passive Interior Live ECS Scrub ---------------------------------------------
// Static patch tables (g_safezone_patches[164], g_interior_holster_patches[4], g_gore_sites[15], g_hand_sites[2]) live in game_adapter.cpp.
bool clear_live_safezone_component_seh(uintptr_t game_base,
                                       const Entity* player_ped_handle = nullptr,
                                       bool force_enable_weapons = false,
                                       bool allow_player_weapons = true,
                                       bool in_interior = false,
                                       bool in_melee = false,
                                       bool player_armed = false,
                                       bool* out_had_safezone_activity = nullptr) {
    if (out_had_safezone_activity) *out_had_safezone_activity = in_interior;
    const auto& api = adapter::api();
    if (!game_base || !api.p_local_ped || !api.get_entity_rec || !api.get_weap_flags || !api.get_reset_flags ||
        !api.get_comp_4a || !api.get_comp_2a || !api.get_comp_4b || !api.enable_ped_weaps) {
        return false;
    }
    bool was_weapon_hidden = false;
    __try {
        const uintptr_t local_ped = reinterpret_cast<uintptr_t>(*api.p_local_ped);
        if (local_ped < 0x10000) return false;
        const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(local_ped + 0x9Cull);
        if (ecs_id == 0) return false;

        bool had_safezone_activity = in_interior;
        bool had_holster_lock = false;
        // NOTE: NEVER read or clear [comp4a + 0xCCC0] & 0x06 here — that is CPed's active paired grapple / synced melee flag!
        const uint64_t rec = api.get_entity_rec(ecs_id);
        if (rec >= 0x10000) {
            const uint64_t csz = *reinterpret_cast<const uint64_t*>(rec + 0x1080ull);
            if (csz >= 0x10000 && allow_player_weapons) {
                const uint32_t sz_vol_h = *reinterpret_cast<const uint32_t*>(csz + 0xF8ull);
                const uint32_t m18 = *reinterpret_cast<const uint32_t*>(csz + 0x18ull);
                const uint32_t m1c = *reinterpret_cast<const uint32_t*>(csz + 0x1Cull);
                const uint32_t m20 = *reinterpret_cast<const uint32_t*>(csz + 0x20ull);
                if (m18 != 0 ||
                    m1c != 0 ||
                    m20 != 0 ||
                    (sz_vol_h != 0u && (sz_vol_h & 0x1FFFFu) != 0x1FFFFu)) {
                    had_safezone_activity = true;
                }
                if (*reinterpret_cast<const uint64_t*>(csz + 0x78ull) != 0 ||
                    *reinterpret_cast<const uint32_t*>(csz + 0x98ull) != 0 ||
                    *reinterpret_cast<const uint32_t*>(csz + 0xB8ull) != 0 ||
                    *reinterpret_cast<const uint32_t*>(csz + 0xC4ull) != 0) {
                    had_holster_lock = true;
                    had_safezone_activity = true;
                }
                if (had_safezone_activity) {
                    // Never write [csz+0x10] |= 0x09 or non-zero masks onto local_ped (0x004F4F93 & 0x0050BADA disable L2/R2 NPC inspect/talk!).
                    // All NPC proximity/bump/loiter peace is handled cleanly by hk_can_ped_react_to_bump & hk_can_ped_agitate_in_zone.
                    *reinterpret_cast<uint32_t*>(csz + 0x18ull) = 0u;
                    *reinterpret_cast<uint32_t*>(csz + 0x1Cull) = 0u;
                    *reinterpret_cast<uint32_t*>(csz + 0x20ull) = 0u;
                    std::memset(reinterpret_cast<void*>(csz + 0x78ull), 0, 0x24);
                    *reinterpret_cast<uint32_t*>(csz + 0xB8ull) = 0;
                    *reinterpret_cast<uint32_t*>(csz + 0xC4ull) = 0;
                }
            }
            if (allow_player_weapons && had_safezone_activity) {
                // NOTE: NEVER clear [sub10a8 + 0xCB2] bits 0x04 / 0x40 (those ARE the player's active R3/MMB gun scope zoom state!)
                const uint64_t foc10b0 = *reinterpret_cast<const uint64_t*>(rec + 0x10B0ull);
                if (foc10b0 >= 0x10000) {
                    std::memset(reinterpret_cast<void*>(foc10b0 + 0x15F0ull), 0, 6);
                }
            }
        }
        if (out_had_safezone_activity) *out_had_safezone_activity = had_safezone_activity;

        // Always clear SafeZone remote-trigger block reset flags when player weapons are allowed (even while holding a sticky bomb),
        // because clearing +0x7E/+0x10A/+0x90/+0x11C bit 0x04 never alters equipped weapon state or triggers holster re-equip.
        if (had_safezone_activity && allow_player_weapons && !in_melee) {
            const uint64_t rf_rem = api.get_reset_flags(ecs_id);
            if (rf_rem >= 0x10000) {
                *reinterpret_cast<uint8_t*>(rf_rem + 0x7Eull)  &= static_cast<uint8_t>(~0x04u);
                *reinterpret_cast<uint8_t*>(rf_rem + 0x10Aull) &= static_cast<uint8_t>(~0x04u);
                *reinterpret_cast<uint8_t*>(rf_rem + 0x90ull)  &= static_cast<uint8_t>(~0x04u);
                *reinterpret_cast<uint8_t*>(rf_rem + 0x11Cull) &= static_cast<uint8_t>(~0x04u);
            }
        }

        // Only scrub CPed weapon/holster/switch reset flags when weapon controls are allowed (never while holding phone/camera or in melee)!
        // Never while a throwable is in hand: the throw animation sets the 'weapon hidden' reset flags, and scrubbing them +
        // ENABLE_PED_WEAPONS re-equipped the best gun mid-throw (grenade -> pistol).
        if (had_safezone_activity && allow_player_weapons && !in_melee &&
            !g_holding_throwable_flag.load(std::memory_order_relaxed)) {
            const uint64_t wf = api.get_weap_flags(ecs_id);
            if (wf >= 0x10000) {
                const uint32_t f10 = *reinterpret_cast<const uint32_t*>(wf + 0x10ull);
                if ((f10 & 0x22000040u) != 0 ||
                    (*reinterpret_cast<const uint8_t*>(wf + 0x13ull) & 0x22u) != 0 ||
                    (*reinterpret_cast<const uint8_t*>(wf + 0x15ull) & 0x04u) != 0) {
                    had_holster_lock = true;
                }
                *reinterpret_cast<uint32_t*>(wf + 0x10ull) = f10 & ~0x22000040u;
                *reinterpret_cast<uint8_t*>(wf + 0x13ull) &= static_cast<uint8_t>(~0x22u);
                *reinterpret_cast<uint8_t*>(wf + 0x14ull) &= static_cast<uint8_t>(~0x02u);
                *reinterpret_cast<uint8_t*>(wf + 0x15ull) &= static_cast<uint8_t>(~0x04u);
            }
            const uint64_t rf = api.get_reset_flags(ecs_id);
            if (rf >= 0x10000) {
                if ((*reinterpret_cast<const uint32_t*>(rf + 0x10ull) & 0x00080000u) != 0 ||
                    (*reinterpret_cast<const uint8_t*>(rf + 0x9Eull) & 0x08u) != 0) {
                    had_holster_lock = true;
                    was_weapon_hidden = true;
                }
                *reinterpret_cast<uint32_t*>(rf + 0x10ull) &= ~0x00080000u;
                *reinterpret_cast<uint8_t*>(rf + 0x9Eull)  &= static_cast<uint8_t>(~0x08u);
                *reinterpret_cast<uint8_t*>(rf + 0x25ull)  &= static_cast<uint8_t>(~0x02u);
                *reinterpret_cast<uint8_t*>(rf + 0xB1ull)  &= static_cast<uint8_t>(~0x02u);
                *reinterpret_cast<uint8_t*>(rf + 0x28ull)  &= static_cast<uint8_t>(~0x20u);
                *reinterpret_cast<uint8_t*>(rf + 0xB4ull)  &= static_cast<uint8_t>(~0x20u);
                *reinterpret_cast<uint8_t*>(rf + 0x31ull)  &= static_cast<uint8_t>(~0x60u);
                *reinterpret_cast<uint8_t*>(rf + 0xBDull)  &= static_cast<uint8_t>(~0x60u);
                *reinterpret_cast<uint8_t*>(rf + 0x58ull)  &= static_cast<uint8_t>(~0x10u);
                *reinterpret_cast<uint8_t*>(rf + 0xE4ull)  &= static_cast<uint8_t>(~0x10u);
                *reinterpret_cast<uint8_t*>(rf + 0x3Full)  &= static_cast<uint8_t>(~0x02u);
                *reinterpret_cast<uint8_t*>(rf + 0xCBull)  &= static_cast<uint8_t>(~0x02u);
                *reinterpret_cast<uint8_t*>(rf + 0x84ull)  &= static_cast<uint8_t>(~0x04u);
                *reinterpret_cast<uint8_t*>(rf + 0x110ull) &= static_cast<uint8_t>(~0x04u);
                *reinterpret_cast<uint8_t*>(rf + 0x86ull)  &= static_cast<uint8_t>(~0x40u);
                *reinterpret_cast<uint8_t*>(rf + 0x112ull) &= static_cast<uint8_t>(~0x40u);
                *reinterpret_cast<uint8_t*>(rf + 0x7Eull)  &= static_cast<uint8_t>(~0x04u); // Clear SafeZone remote-detonate block (0x04F3E936)
                *reinterpret_cast<uint8_t*>(rf + 0x10Aull) &= static_cast<uint8_t>(~0x04u); // Clear SafeZone remote-detonate block (0x04F3E93C)
            }
            const uint64_t comp2a = api.get_comp_2a(ecs_id);
            const bool in_nm_ragdoll = (comp2a >= 0x10000) && ((*reinterpret_cast<const uint8_t*>(comp2a + 0x11ull) & 0x02u) != 0);
            if (!in_nm_ragdoll && player_armed) {
                const uint64_t comp4b = api.get_comp_4b(ecs_id);
                if (comp4b >= 0x10000 && (*reinterpret_cast<const uint8_t*>(comp4b + 0x1454ull) & 0x20u) == 0) {
                    *reinterpret_cast<uint8_t*>(comp4b + 0x1454ull) |= 0x20u;
                    had_holster_lock = true;
                }
            }
            if ((force_enable_weapons || had_holster_lock) && player_ped_handle && player_ped_handle->valid()) {
                api.enable_ped_weaps(player_ped_handle, 1u);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return was_weapon_hidden;
}

bool local_ped_has_active_sz_vol_seh() {
    const auto& api = adapter::api();
    if (!api.p_local_ped || !api.get_entity_rec) return false;
    __try {
        const uint8_t* lp = *api.p_local_ped;
        if (!lp || reinterpret_cast<uintptr_t>(lp) < 0x10000) return false;
        const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(lp + 0x9Cull);
        if (ecs_id == 0) return false;
        const uint64_t rec = api.get_entity_rec(ecs_id);
        if (rec < 0x10000) return false;
        const uint64_t csz = *reinterpret_cast<const uint64_t*>(rec + 0x1080ull);
        if (csz < 0x10000) return false;
        const uint32_t sz_vol_h = *reinterpret_cast<const uint32_t*>(csz + 0xF8ull);
        return (sz_vol_h != 0u && (sz_vol_h & 0x1FFFFu) != 0x1FFFFu);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---- native game Right-Arm Gore Dismemberment & 3D Ped Phone Ping / Ringtone -----------------
constexpr uint32_t  kBoneSkelRUpperArm   = 0x0295D8F8u; // joaat("skel_r_upperarm")
constexpr uint32_t  kWeapDblBarrelShotgun = 0xD5CBE3C6u; // Double Barrel Shotgun (native limb dismemberment weapon)

uint64_t  g_active_ringtone_ped_hi   = 0;
ULONGLONG g_active_ringtone_until_ms = 0;
float     g_active_ringtone_atten    = 0.0f;

// ---- Real-Time 20ms Streaming Binaural 3D Smartphone Ringtone Voice (HWAVEOUT) ----------------
struct Ringtone3DShared {
    std::atomic<bool>     active{false};
    std::atomic<bool>     shutdown{false};
    std::atomic<uint64_t> owner_hi{0};
    std::atomic<uint8_t>  variant{0};
    std::atomic<float>    target_gain{0.0f};
    std::atomic<float>    target_pan{0.0f};
    std::atomic<float>    target_behind{0.0f}; // 0 = in front, 1 = directly behind listener
    std::atomic<float>    target_dist_m{4.0f};
};

Ringtone3DShared g_ring3d;
HANDLE           g_ring3d_wake_evt = nullptr;
HANDLE           g_ring3d_thread   = nullptr;
std::atomic<bool> g_ring3d_init_once{false};

DWORD WINAPI ringtone_3d_worker_proc(LPVOID) {
    constexpr uint32_t kRate      = 44100u;
    constexpr uint32_t kBlockFrm  = 882u; // 20 ms per block (50 Hz continuous 3D spatial updates)
    constexpr size_t   kNumBufs   = 4u;
    constexpr float    kTwoPi     = 6.283185307f;
    constexpr size_t   kDelayMask = 63u;  // 64-sample ring buffer for binaural ITD (up to 0.65 ms)

    static constexpr float kMarimbaTimes[6] = {0.00f, 0.135f, 0.270f, 0.405f, 0.555f, 0.695f};
    static constexpr float kMarimbaFreqs[6] = {987.77f, 830.61f, 1318.51f, 1661.22f, 1318.51f, 1975.53f};
    static constexpr float kChordTimes[5]   = {0.00f, 0.165f, 0.330f, 0.495f, 0.670f};
    static constexpr float kChordFreqs[5]   = {880.00f, 1108.73f, 1318.51f, 1760.00f, 1318.51f};

    WAVEFORMATEX wfx{};
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = kRate;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = 4;
    wfx.nAvgBytesPerSec = kRate * 4u;

    HANDLE buf_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HWAVEOUT hwo   = nullptr;
    WAVEHDR  hdrs[kNumBufs]{};
    alignas(16) int16_t pcm_bufs[kNumBufs][kBlockFrm * 2u]{};
    bool prepared[kNumBufs]{};

    auto close_device = [&]() {
        if (hwo) {
            waveOutReset(hwo);
            for (size_t b = 0; b < kNumBufs; ++b) {
                if (prepared[b]) {
                    waveOutUnprepareHeader(hwo, &hdrs[b], sizeof(WAVEHDR));
                    prepared[b] = false;
                }
            }
            waveOutClose(hwo);
            hwo = nullptr;
        }
    };

    float    cur_gain    = 0.0f;
    float    cur_pan     = 0.0f;
    float    cur_behind  = 0.0f;
    float    cur_dist    = 4.0f;
    float    cycle_t     = 0.0f;
    uint64_t last_owner  = 0;
    float    raw_prev    = 0.0f;
    float    hp_prev     = 0.0f;
    float    lp_l        = 0.0f;
    float    lp_r        = 0.0f;
    float    delay_ring[kDelayMask + 1u]{};
    size_t   delay_w     = 0u;
    uint32_t silent_blks = 0u;

    const float hp_alpha = static_cast<float>(kRate) / (static_cast<float>(kRate) + kTwoPi * 1150.0f);

    while (!g_ring3d.shutdown.load(std::memory_order_acquire)) {
        if (!g_ring3d.active.load(std::memory_order_acquire) && cur_gain <= 0.00015f) {
            if (hwo && silent_blks >= 8u) {
                close_device();
            }
            if (!hwo) {
                if (g_ring3d_wake_evt) {
                    WaitForSingleObject(g_ring3d_wake_evt, 120);
                } else {
                    Sleep(30);
                }
                continue;
            }
        }

        if (!hwo) {
            if (waveOutOpen(&hwo, WAVE_MAPPER, &wfx, reinterpret_cast<DWORD_PTR>(buf_evt), 0, CALLBACK_EVENT) != MMSYSERR_NOERROR || !hwo) {
                hwo = nullptr;
                Sleep(40);
                continue;
            }
            for (size_t b = 0; b < kNumBufs; ++b) {
                std::memset(&hdrs[b], 0, sizeof(WAVEHDR));
                hdrs[b].lpData         = reinterpret_cast<LPSTR>(pcm_bufs[b]);
                hdrs[b].dwBufferLength = kBlockFrm * 4u;
                if (waveOutPrepareHeader(hwo, &hdrs[b], sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
                    hdrs[b].dwFlags |= WHDR_DONE;
                    prepared[b] = true;
                }
            }
            silent_blks = 0u;
        }

        size_t free_idx = kNumBufs;
        for (size_t b = 0; b < kNumBufs; ++b) {
            if (prepared[b] && (hdrs[b].dwFlags & WHDR_DONE) != 0) {
                free_idx = b;
                break;
            }
        }
        if (free_idx == kNumBufs) {
            if (buf_evt) WaitForSingleObject(buf_evt, 25);
            else Sleep(5);
            continue;
        }

        const bool     want_on    = g_ring3d.active.load(std::memory_order_acquire) && !g_ring3d.shutdown.load(std::memory_order_relaxed);
        const uint64_t owner_now  = g_ring3d.owner_hi.load(std::memory_order_relaxed);
        const uint8_t  style      = static_cast<uint8_t>(g_ring3d.variant.load(std::memory_order_relaxed) % 3u);
        const float    tgt_gain   = want_on ? g_ring3d.target_gain.load(std::memory_order_relaxed) : 0.0f;
        const float    tgt_pan    = g_ring3d.target_pan.load(std::memory_order_relaxed);
        const float    tgt_behind = g_ring3d.target_behind.load(std::memory_order_relaxed);
        const float    tgt_dist   = g_ring3d.target_dist_m.load(std::memory_order_relaxed);

        if (want_on && owner_now != 0 && owner_now != last_owner) {
            last_owner = owner_now;
            cycle_t    = 0.0f;
            cur_pan    = tgt_pan;
            cur_behind = tgt_behind;
            cur_dist   = tgt_dist;
        }

        int16_t* out = pcm_bufs[free_idx];
        const float inv_n      = 1.0f / static_cast<float>(kBlockFrm);
        const float step_gain  = (tgt_gain - cur_gain) * inv_n;
        const float step_pan   = (tgt_pan - cur_pan) * inv_n;
        const float step_beh   = (tgt_behind - cur_behind) * inv_n;
        const float step_dist  = (tgt_dist - cur_dist) * inv_n;
        const float dt_sample  = 1.0f / static_cast<float>(kRate);

        for (uint32_t i = 0; i < kBlockFrm; ++i) {
            cur_gain   = std::clamp(cur_gain + step_gain, 0.0f, 0.12f);
            cur_pan    = std::clamp(cur_pan + step_pan, -0.86f, 0.86f);
            cur_behind = std::clamp(cur_behind + step_beh, 0.0f, 1.0f);
            cur_dist   = std::clamp(cur_dist + step_dist, 0.3f, 40.0f);

            // 1.55s realistic incoming smartphone ring cadence (~0.92s ring phrase + 0.63s silence)
            const float t = cycle_t;
            cycle_t += dt_sample;
            if (cycle_t >= 1.55f) cycle_t -= 1.55f;

            float raw = 0.0f;
            if (t < 0.95f && (want_on || cur_gain > 0.0001f)) {
                if (style == 0u) {
                    for (int n = 0; n < 6; ++n) {
                        const float dt = t - kMarimbaTimes[n];
                        if (dt >= 0.0f && dt < 0.25f) {
                            const float atk = (dt < 0.003f) ? (dt / 0.003f) : 1.0f;
                            const float body_env = atk * std::exp(-dt * 14.5f);
                            const float strike_env = atk * std::exp(-dt * 58.0f);
                            const float f = kMarimbaFreqs[n];
                            raw += body_env * (0.72f * std::sin(kTwoPi * f * dt) + 0.18f * std::sin(kTwoPi * (2.0f * f) * dt)) +
                                   strike_env * (0.14f * std::sin(kTwoPi * (3.98f * f) * dt));
                        }
                    }
                } else if (style == 1u) {
                    const bool in_b1 = (t >= 0.00f && t < 0.38f);
                    const bool in_b2 = (t >= 0.46f && t < 0.86f);
                    if (in_b1 || in_b2) {
                        const float bt = in_b1 ? t : (t - 0.46f);
                        const float bdur = in_b1 ? 0.38f : 0.40f;
                        const int step = static_cast<int>(bt / 0.048f);
                        const float st = bt - static_cast<float>(step) * 0.048f;
                        const float f = ((step & 1) == 0) ? 1567.98f : 1975.53f;
                        float env = 1.0f;
                        if (bt < 0.006f) env *= (bt / 0.006f);
                        if (bt > bdur - 0.018f) env *= std::clamp((bdur - bt) / 0.018f, 0.0f, 1.0f);
                        if (st < 0.0025f) env *= (0.55f + 0.45f * (st / 0.0025f));
                        raw += env * (0.64f * std::sin(kTwoPi * f * bt) + 0.24f * std::sin(kTwoPi * (2.0f * f) * bt) +
                                      0.10f * std::sin(kTwoPi * (3.0f * f) * bt));
                    }
                } else {
                    for (int n = 0; n < 5; ++n) {
                        const float dt = t - kChordTimes[n];
                        if (dt >= 0.0f && dt < 0.29f) {
                            const float atk = (dt < 0.0035f) ? (dt / 0.0035f) : 1.0f;
                            const float env = atk * std::exp(-dt * 11.5f);
                            const float f = kChordFreqs[n];
                            raw += env * (0.66f * std::sin(kTwoPi * f * dt) + 0.22f * std::sin(kTwoPi * (2.0f * f) * dt) +
                                          0.12f * std::sin(kTwoPi * (2.995f * f) * dt));
                        }
                    }
                }
            }

            // Micro-speaker high-pass (1150 Hz) + binaural ITD delay line + independent head-shadow low-pass per ear!
            const float hp = hp_alpha * (hp_prev + raw - raw_prev);
            raw_prev = raw;
            hp_prev  = hp;

            delay_ring[delay_w] = hp;
            const float abs_pan = std::fabs(cur_pan);
            const size_t itd_samples = static_cast<size_t>(abs_pan * 14.0f); // up to ~0.32 ms natural ear-to-ear arrival delay
            const float sig_near = hp;
            const float sig_far  = delay_ring[(delay_w + (kDelayMask + 1u) - itd_samples) & kDelayMask];
            delay_w = (delay_w + 1u) & kDelayMask;

            const float sig_l = (cur_pan >= 0.0f) ? sig_far  : sig_near;
            const float sig_r = (cur_pan >= 0.0f) ? sig_near : sig_far;

            // Distance air absorption + behind-head pinna low-pass + gentle contralateral head-shadow cutoff:
            const float base_cut = std::clamp((5000.0f - cur_dist * 110.0f) * (1.0f - 0.42f * cur_behind), 1700.0f, 5000.0f);
            const float shadow_l = (cur_pan > 0.0f) ? (1.0f - 0.38f * cur_pan) : 1.0f;
            const float shadow_r = (cur_pan < 0.0f) ? (1.0f - 0.38f * (-cur_pan)) : 1.0f;
            const float cut_l    = std::clamp(base_cut * shadow_l, 1450.0f, 5000.0f);
            const float cut_r    = std::clamp(base_cut * shadow_r, 1450.0f, 5000.0f);
            const float al_l     = (kTwoPi * cut_l) / (static_cast<float>(kRate) + kTwoPi * cut_l);
            const float al_r     = (kTwoPi * cut_r) / (static_cast<float>(kRate) + kTwoPi * cut_r);
            lp_l += al_l * (sig_l - lp_l);
            lp_r += al_r * (sig_r - lp_r);

            // Smooth room-coupled equal-power stereo pan + moderate head-shadow ILD
            const float lg = cur_gain * std::sqrt(0.5f * (1.0f - cur_pan)) * (cur_pan > 0.0f ? (1.0f - 0.28f * cur_pan) : 1.0f);
            const float rg = cur_gain * std::sqrt(0.5f * (1.0f + cur_pan)) * (cur_pan < 0.0f ? (1.0f - 0.28f * (-cur_pan)) : 1.0f);

            out[i * 2u + 0u] = static_cast<int16_t>(std::clamp(lp_l * lg, -0.98f, 0.98f) * 32767.0f);
            out[i * 2u + 1u] = static_cast<int16_t>(std::clamp(lp_r * rg, -0.98f, 0.98f) * 32767.0f);
        }

        if (!want_on && cur_gain <= 0.00015f) {
            ++silent_blks;
        } else {
            silent_blks = 0u;
        }

        hdrs[free_idx].dwFlags &= ~WHDR_DONE;
        if (waveOutWrite(hwo, &hdrs[free_idx], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            hdrs[free_idx].dwFlags |= WHDR_DONE;
            Sleep(10);
        }
    }

    close_device();
    if (buf_evt) CloseHandle(buf_evt);
    return 0;
}

void ensure_ringtone_3d_worker_started() {
    if (g_ring3d_init_once.exchange(true, std::memory_order_acq_rel)) return;
    g_ring3d.shutdown.store(false, std::memory_order_release);
    g_ring3d_wake_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_ring3d_thread   = CreateThread(nullptr, 0, ringtone_3d_worker_proc, nullptr, 0, nullptr);
}

void shutdown_ringtone_3d_worker() {
    g_ring3d.active.store(false, std::memory_order_release);
    g_ring3d.shutdown.store(true, std::memory_order_release);
    if (g_ring3d_wake_evt) SetEvent(g_ring3d_wake_evt);
    if (g_ring3d_thread) {
        WaitForSingleObject(g_ring3d_thread, 400);
        CloseHandle(g_ring3d_thread);
        g_ring3d_thread = nullptr;
    }
    if (g_ring3d_wake_evt) {
        CloseHandle(g_ring3d_wake_evt);
        g_ring3d_wake_evt = nullptr;
    }
    g_ring3d_init_once.store(false, std::memory_order_release);
}

uint8_t* get_ped_live_phone_task_seh(const adapter::Api& api, uint8_t* cped);

bool start_ped_native_ringtone_seh(const Entity& ped) {
    if (!ped.valid() || ENTITY::DOES_ENTITY_EXIST(ped) == FALSE) return false;
    const auto& api = adapter::api();
    if (!api.resolve_entity || !api.start_ped_ringtone) return false;
    __try {
        const uint64_t raw[2] = {ped.a, ped.b};
        uint8_t* cped = api.resolve_entity(raw);
        if (!cped) return false;
        uint8_t* live_task = get_ped_live_phone_task_seh(api, cped);
        alignas(16) uint8_t dummy_task[0x540]{};
        api.start_ped_ringtone(live_task ? static_cast<void*>(live_task) : static_cast<void*>(dummy_task), cped);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void stop_ped_native_ringtone_seh(const Entity& ped) {
    if (!ped.valid() || ENTITY::DOES_ENTITY_EXIST(ped) == FALSE) return;
    const auto& api = adapter::api();
    if (!api.resolve_entity || !api.get_ped_phone_aud_ent) return;
    __try {
        const uint64_t raw[2] = {ped.a, ped.b};
        uint8_t* cped = api.resolve_entity(raw);
        if (!cped) return;
        if (uint8_t* aud_ent = api.get_ped_phone_aud_ent(cped)) {
            if (reinterpret_cast<uintptr_t>(aud_ent) >= 0x10000ull) {
                *reinterpret_cast<uint16_t*>(aud_ent + 0xB4ull) = 0u;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void stop_ped_incoming_ringtone_if_owner(uint64_t ped_hi) {
    if (ped_hi == 0 || g_ring3d.owner_hi.load(std::memory_order_relaxed) == ped_hi) {
        g_ring3d.active.store(false, std::memory_order_release);
        g_ring3d.target_gain.store(0.0f, std::memory_order_relaxed);
    }
    if (ped_hi != 0 && g_active_ringtone_ped_hi == ped_hi) {
        g_active_ringtone_ped_hi   = 0;
        g_active_ringtone_until_ms = 0;
        g_active_ringtone_atten    = 0.0f;
    }
}

void compute_3d_cam_spatial_params(const Vector3& target_pos, const Entity& player_ped,
                                   float& out_dist_m, float& out_pan, float& out_fwd_dot) {
    out_dist_m  = 4.0f;
    out_pan     = 0.0f;
    out_fwd_dot = 1.0f;

    Vector3 cam_p = CAM::GET_FINAL_RENDERED_CAM_COORD();
    if (!std::isfinite(cam_p.x + cam_p.y + cam_p.z) || (cam_p.x == 0.0f && cam_p.y == 0.0f && cam_p.z == 0.0f)) {
        cam_p = CAM::GET_GAMEPLAY_CAM_COORD();
    }
    const bool have_cam_p = std::isfinite(cam_p.x + cam_p.y + cam_p.z) &&
                            !(cam_p.x == 0.0f && cam_p.y == 0.0f && cam_p.z == 0.0f);

    // Measure distance and 3D listener direction from the player's head (matching RAGE's 3rd-person audio listener),
    // NOT from the camera boom 3m behind the player's back (which made peds behind you artificially loud and caused
    // violent L/R swings whenever a ped passed between the camera and the player!).
    Vector3 listener_p = cam_p;
    if (player_ped.valid() && ENTITY::DOES_ENTITY_EXIST(player_ped) != FALSE) {
        const Vector3 pp = ENTITY::GET_ENTITY_COORDS(player_ped, TRUE);
        if (std::isfinite(pp.x + pp.y + pp.z) && !(pp.x == 0.0f && pp.y == 0.0f && pp.z == 0.0f)) {
            listener_p = Vector3{pp.x, pp.y, pp.z + 0.65f};
        }
    }
    if (!std::isfinite(listener_p.x + listener_p.y + listener_p.z) ||
        (listener_p.x == 0.0f && listener_p.y == 0.0f && listener_p.z == 0.0f)) {
        listener_p = target_pos;
    }

    const float dx = target_pos.x - listener_p.x;
    const float dy = target_pos.y - listener_p.y;
    const float dz = target_pos.z - listener_p.z;
    const float d3 = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (std::isfinite(d3)) out_dist_m = d3;

    // Build horizontal camera Forward (F) and Right (R) basis from the rendered camera rotation, then self-verify
    // both signs directly against D3D12 screen projection so panning is 100% locked across all 360 degrees in every view!
    Vector3 cam_rot = CAM::GET_FINAL_RENDERED_CAM_ROT(2);
    if (!std::isfinite(cam_rot.x + cam_rot.y + cam_rot.z) ||
        (cam_rot.x == 0.0f && cam_rot.y == 0.0f && cam_rot.z == 0.0f)) {
        cam_rot = CAM::GET_GAMEPLAY_CAM_ROT(2);
    }
    float fx = 0.0f, fy = 1.0f, fz = 0.0f;
    float rx = 1.0f, ry = 0.0f;
    bool have_basis = false;
    if (std::isfinite(cam_rot.x + cam_rot.z) &&
        !(cam_rot.x == 0.0f && cam_rot.y == 0.0f && cam_rot.z == 0.0f)) {
        constexpr float kDeg2Rad = 3.1415926535f / 180.0f;
        const float px = cam_rot.x * kDeg2Rad;
        const float rz = cam_rot.z * kDeg2Rad;
        const float cp = std::cos(px), sp = std::sin(px);
        const float cz = std::cos(rz), sz = std::sin(rz);
        fx = -sz * cp;
        fy =  cz * cp;
        fz =  sp;
        rx =  cz;
        ry =  sz;
        have_basis = true;
    } else if (have_cam_p) {
        // Fallback: camera-to-player horizontal forward vector
        const float vfx = listener_p.x - cam_p.x;
        const float vfy = listener_p.y - cam_p.y;
        const float vfl = std::sqrt(vfx * vfx + vfy * vfy);
        if (vfl > 0.05f) {
            fx = vfx / vfl;
            fy = vfy / vfl;
            fz = 0.0f;
            rx =  fy;
            ry = -fx;
            have_basis = true;
        }
    }

    if (have_basis && have_cam_p) {
        // Self-verify camera Forward and Right signs against the live rendered projection matrix:
        float scx = 0.5f, scy = 0.5f;
        const Vector3 probe_f{cam_p.x + fx * 4.0f, cam_p.y + fy * 4.0f, cam_p.z + fz * 4.0f};
        bool fwd_on = GRAPHICS::GET_SCREEN_COORD_FROM_WORLD_COORD(
                          probe_f, reinterpret_cast<Any>(&scx), reinterpret_cast<Any>(&scy)) != FALSE &&
                      std::isfinite(scx) && scx >= 0.05f && scx <= 0.95f;
        if (!fwd_on) {
            const Vector3 probe_bf{cam_p.x - fx * 4.0f, cam_p.y - fy * 4.0f, cam_p.z - fz * 4.0f};
            if (GRAPHICS::GET_SCREEN_COORD_FROM_WORLD_COORD(
                    probe_bf, reinterpret_cast<Any>(&scx), reinterpret_cast<Any>(&scy)) != FALSE &&
                std::isfinite(scx) && scx >= 0.05f && scx <= 0.95f) {
                fx = -fx; fy = -fy; fz = -fz;
                rx = -rx; ry = -ry;
                fwd_on = true;
            }
        }
        if (fwd_on) {
            float srx = 0.5f, sry = 0.5f;
            const Vector3 probe_r{cam_p.x + fx * 4.0f + rx * 1.0f, cam_p.y + fy * 4.0f + ry * 1.0f, cam_p.z + fz * 4.0f};
            if (GRAPHICS::GET_SCREEN_COORD_FROM_WORLD_COORD(
                    probe_r, reinterpret_cast<Any>(&srx), reinterpret_cast<Any>(&sry)) != FALSE &&
                std::isfinite(srx) && srx < scx - 0.01f) {
                rx = -rx;
                ry = -ry;
            }
        }
    }

    if (have_basis) {
        const float inv_d3 = 1.0f / (d3 + 0.18f);
        // Smooth distance-aware horizontal norm so a ped right beside you (< 1.2m) pans smoothly without harsh 100% hard-pan snaps
        const float hdist  = std::sqrt(dx * dx + dy * dy);
        const float inv_hd = 1.0f / (hdist + 0.45f);
        out_fwd_dot = std::clamp((dx * fx + dy * fy + dz * fz) * inv_d3, -1.0f, 1.0f);
        out_pan     = std::clamp((dx * rx + dy * ry) * inv_hd, -0.86f, 0.86f);
    }
}

void play_spatial_phone_ping_wav(float dist_m, float pan, float fwd_dot, bool urgent) {
    if (dist_m > 60.0f) return;
    // Subtle, realistic external 3D smartphone upload beep (never harsh/loud up close, gentle rolloff out to 60m):
    const float dir_scale = (fwd_dot < 0.0f)
        ? (0.72f + 0.28f * (1.0f + std::clamp(fwd_dot, -1.0f, 0.0f)))
        : 1.0f;
    const float atten = std::clamp(0.14f / (1.0f + 0.045f * dist_m + 0.0007f * dist_m * dist_m), 0.0f, 0.14f) * dir_scale;
    if (atten < 0.003f) return;

    const ULONGLONG now_tick = GetTickCount64();
    // Do not let a quiet distant Virus Mode upload ping cut off a louder foreground pedestrian's incoming phone ringtone:
    if (!urgent && now_tick < g_active_ringtone_until_ms && atten < g_active_ringtone_atten * 1.10f) {
        return;
    }

    // Prevent quieter distant Virus Mode upload pings on the same frame from aborting a closer upload beep:
    static ULONGLONG s_last_play_ms = 0;
    static float s_last_play_atten = 0.0f;
    static bool s_last_play_urgent = false;
    if ((now_tick - s_last_play_ms) < 150ULL) {
        const bool preempt = (urgent && !s_last_play_urgent) || (atten > s_last_play_atten * 1.18f);
        if (!preempt) return;
    }
    s_last_play_ms = now_tick;
    s_last_play_atten = atten;
    s_last_play_urgent = urgent;
    g_active_ringtone_ped_hi = 0;
    g_active_ringtone_until_ms = 0;
    g_active_ringtone_atten = 0.0f;

    constexpr uint32_t kRate = 44100;
    constexpr uint32_t kFrames = 9702; // 220 ms
    constexpr uint32_t kDataBytes = kFrames * 4;
    static alignas(4) uint8_t s_wav[2][44 + kDataBytes]{};
    static uint32_t s_idx = 0;
    uint8_t* buf = s_wav[(s_idx++) & 1u];

    const auto w16 = [](uint8_t* p, uint16_t v) { std::memcpy(p, &v, 2); };
    const auto w32 = [](uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); };
    std::memcpy(buf + 0, "RIFF", 4);
    w32(buf + 4, 36u + kDataBytes);
    std::memcpy(buf + 8, "WAVEfmt ", 8);
    w32(buf + 16, 16u);
    w16(buf + 20, 1u);          // PCM
    w16(buf + 22, 2u);          // Stereo
    w32(buf + 24, kRate);
    w32(buf + 28, kRate * 4u);
    w16(buf + 32, 4u);
    w16(buf + 34, 16u);
    std::memcpy(buf + 36, "data", 4);
    w32(buf + 40, kDataBytes);

    const float cpan  = std::clamp(pan, -0.92f, 0.92f);
    const float lgain = atten * std::sqrt(0.5f * (1.0f - cpan));
    const float rgain = atten * std::sqrt(0.5f * (1.0f + cpan));
    auto* pcm = reinterpret_cast<int16_t*>(buf + 44);
    constexpr float kTwoPi = 6.283185307f;

    // 1-pole micro-speaker bandpass: high-pass at 900 Hz + gentler air-absorption low-pass so upper harmonics carry 45-65m!
    const float hp_alpha = static_cast<float>(kRate) / (static_cast<float>(kRate) + kTwoPi * 900.0f);
    const float lp_hz    = std::clamp((5600.0f - dist_m * 42.0f) * (fwd_dot < 0.0f ? 0.80f : 1.0f), 2500.0f, 5600.0f);
    const float lp_alpha = (kTwoPi * lp_hz) / (static_cast<float>(kRate) + kTwoPi * lp_hz);
    float raw_prev = 0.0f, hp_prev = 0.0f, lp_state = 0.0f;

    for (uint32_t i = 0; i < kFrames; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kRate);
        float raw = 0.0f;
        if (!urgent) {
            // External NPC smartphone micro-speaker ring/ping chirp (F#6 -> B6)
            if (t < 0.085f) {
                const float env = (t < 0.0025f ? (t / 0.0025f) : 1.0f) * std::exp(-t * 24.0f);
                raw += env * (0.66f * std::sin(kTwoPi * 1479.98f * t) + 0.34f * std::sin(kTwoPi * 2959.96f * t));
            }
            if (t >= 0.076f) {
                const float dt = t - 0.076f;
                const float env = (dt < 0.0025f ? (dt / 0.0025f) : 1.0f) * std::exp(-dt * 19.0f);
                raw += env * (0.68f * std::sin(kTwoPi * 1975.53f * dt) + 0.32f * std::sin(kTwoPi * 3951.07f * dt));
            }
        } else {
            // Rapid double high-pitch overload alert chirp from the NPC's phone right before detonation
            if (t < 0.070f) {
                const float env = (t < 0.002f ? (t / 0.002f) : 1.0f) * std::exp(-t * 26.0f);
                raw += env * (0.66f * std::sin(kTwoPi * 2093.00f * t) + 0.34f * std::sin(kTwoPi * 4186.01f * t));
            }
            if (t >= 0.084f && t < 0.195f) {
                const float dt = t - 0.084f;
                const float env = (dt < 0.002f ? (dt / 0.002f) : 1.0f) * std::exp(-dt * 22.0f);
                raw += env * (0.66f * std::sin(kTwoPi * 2489.02f * dt) + 0.34f * std::sin(kTwoPi * 4978.03f * dt));
            }
        }
        const float hp = hp_alpha * (hp_prev + raw - raw_prev);
        raw_prev = raw;
        hp_prev  = hp;
        lp_state += lp_alpha * (hp - lp_state);
        const float s = lp_state * 1.05f;
        const int32_t l = static_cast<int32_t>(std::clamp(s * lgain, -0.98f, 0.98f) * 32767.0f);
        const int32_t r = static_cast<int32_t>(std::clamp(s * rgain, -0.98f, 0.98f) * 32767.0f);
        pcm[i * 2 + 0] = static_cast<int16_t>(l);
        pcm[i * 2 + 1] = static_cast<int16_t>(r);
    }
    PlaySoundA(reinterpret_cast<LPCSTR>(buf), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

bool get_ped_bone_local_offset_seh(uintptr_t game_base, const Entity& ped_h, const uint32_t* hashes, size_t n_hashes,
                                   Vector3& out_local, int* out_bone_idx = nullptr);
Vector3 get_ped_phone_hand_pos(Entity target_ped, const Vector3& fallback_pos, int* out_bone_idx = nullptr);

bool play_ped_phone_ping_3d_seh(uintptr_t game_base, const Entity& target_ped, const Entity& player_ped, bool urgent = false) {
    if (!game_base || !target_ped.valid()) return false;
    float dist_m = 4.0f;
    float pan = 0.0f;
    float fwd_dot = 1.0f;
    if (ENTITY::DOES_ENTITY_EXIST(target_ped) != FALSE) {
        const Vector3 tp = get_ped_phone_hand_pos(target_ped, ENTITY::GET_ENTITY_COORDS(target_ped, TRUE));
        compute_3d_cam_spatial_params(tp, player_ped, dist_m, pan, fwd_dot);
    }
    // NEVER invoke 0x01D28D60 (g_FrontendAudioEntity), which plays a 2D HUD notification on the player's own phone!
    play_spatial_phone_ping_wav(dist_m, pan, fwd_dot, urgent);
    return true;
}

float compute_ringtone_3d_gain(float dist_m, float fwd_dot) {
    constexpr float kMaxRingRangeM = 25.0f;
    if (dist_m >= kMaxRingRangeM) return 0.0f;
    // True inverse-square 3D pocket/hand smartphone speaker falloff (clear up close at 1-4m, natural drop-off by 10-25m):
    const float edge_t = std::clamp((kMaxRingRangeM - dist_m) / 7.0f, 0.0f, 1.0f);
    const float edge_fade = edge_t * edge_t * (3.0f - 2.0f * edge_t);
    const float dir_scale = (fwd_dot < 0.0f)
        ? (0.50f + 0.50f * (1.0f + std::clamp(fwd_dot, -1.0f, 0.0f)))
        : 1.0f;
    return std::clamp(0.068f / (1.0f + 0.36f * dist_m + 0.052f * dist_m * dist_m), 0.0f, 0.068f) *
           edge_fade * dir_scale;
}

bool force_ped_native_gore_flags_seh(uintptr_t game_base, const Entity& target_ped, bool allow_head = true) {
    const auto& api = adapter::api();
    if (!game_base || !target_ped.valid() || !api.resolve_entity || !api.get_dmg_flags || !api.get_reset_flags) return false;
    __try {
        const uint64_t raw[2] = {target_ped.a, target_ped.b};
        uint8_t* c_ped = api.resolve_entity(raw);
        if (!c_ped) return false;
        const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(c_ped + 0x9Cull);
        if (ecs_id == 0) return false;
        // Clear story damage blocks ([df + 0x12] & ~0x20, [df + 0x39] & ~0x02).
        // CRITICAL: NEVER set [df + 0x10] |= 0x20 here ([df + 0x10] & 0x20 is bIsInVehicle)!
        const uint64_t df = api.get_dmg_flags(ecs_id);
        if (df >= 0x10000) {
            *reinterpret_cast<uint8_t*>(df + 0x12ull) &= static_cast<uint8_t>(~0x20u);
            *reinterpret_cast<uint8_t*>(df + 0x39ull) &= static_cast<uint8_t>(~0x02u);
        }
        // Unlock story-character ragdoll state AT DETONATION TIME ONLY ([ragdollComp + 0x4AC] & 0xF == 4/0/5 -> 2):
        if (api.get_ragdoll_comp && api.set_ragdoll_state) {
            uint8_t* rcomp = api.get_ragdoll_comp(ecs_id);
            if (rcomp && reinterpret_cast<uintptr_t>(rcomp) >= 0x10000) {
                const uint32_t rst = *reinterpret_cast<const uint32_t*>(rcomp + 0x4ACull) & 0xFu;
                if (rst == 0u || rst == 4u || rst == 5u) {
                    api.set_ragdoll_state(rcomp, 2u);
                }
            }
        }
        const uint64_t rf = api.get_reset_flags(ecs_id);
        if (rf >= 0x10000) {
            *reinterpret_cast<uint8_t*>(rf + 0x31ull) |= 0x01u;
            *reinterpret_cast<uint8_t*>(rf + 0xBDull) |= 0x01u;
            // Clear limb dismemberment block (0x40, verified at 0x033A9073).
            // Only clear head decapitation block (0x20, verified at 0x033A9037) when allow_head==true;
            // otherwise explicitly SET 0x20 so neither ADD_EXPLOSION nor any secondary blast can blow off their head!
            if (allow_head) {
                *reinterpret_cast<uint8_t*>(rf + 0x2Eull) &= static_cast<uint8_t>(~(0x40u | 0x20u));
                *reinterpret_cast<uint8_t*>(rf + 0xBAull) &= static_cast<uint8_t>(~(0x40u | 0x20u));
            } else {
                *reinterpret_cast<uint8_t*>(rf + 0x2Eull) = static_cast<uint8_t>((*reinterpret_cast<uint8_t*>(rf + 0x2Eull) & ~0x40u) | 0x20u);
                *reinterpret_cast<uint8_t*>(rf + 0xBAull) = static_cast<uint8_t>((*reinterpret_cast<uint8_t*>(rf + 0xBAull) & ~0x40u) | 0x20u);
            }
            *reinterpret_cast<uint8_t*>(rf + 0x3Full) &= static_cast<uint8_t>(~0x04u);
            *reinterpret_cast<uint8_t*>(rf + 0xCBull) &= static_cast<uint8_t>(~0x04u);
            *reinterpret_cast<uint8_t*>(rf + 0x4Cull) &= static_cast<uint8_t>(~0x10u);
            *reinterpret_cast<uint8_t*>(rf + 0xD8ull) &= static_cast<uint8_t>(~0x10u);
        }
        if (api.get_entity_rec) {
            const uint64_t c4da = api.get_entity_rec(ecs_id);
            if (c4da >= 0x10000) {
                *reinterpret_cast<uint8_t*>(c4da + 0x230ull)  &= static_cast<uint8_t>(~0x08u);
                *reinterpret_cast<uint8_t*>(c4da + 0x1008ull) &= static_cast<uint8_t>(~0x02u);
                *reinterpret_cast<uint8_t*>(c4da + 0x100Aull) |= 0x10u; // Enable dismemberment on entity record (0x026CFC8C)
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

LONG g_gore_cnt_open[3] = {};
LONG g_gore_bcnt_open[3] = {};

void close_gore_window_logged() {
    if (!adapter::patches::is_gore_window_open()) return;
    const LONG dc[3]  = {gore_count(0)  - g_gore_cnt_open[0],  gore_count(1)  - g_gore_cnt_open[1],  gore_count(2)  - g_gore_cnt_open[2]};
    const LONG dbc[3] = {gore_bcount(0) - g_gore_bcnt_open[0], gore_bcount(1) - g_gore_bcnt_open[1], gore_bcount(2) - g_gore_bcnt_open[2]};
    adapter::patches::gore_window_close(g_log, dc, dbc);
}

void tick_gore_window(ULONGLONG now_ms) {
    if (adapter::patches::gore_window_expired(now_ms)) close_gore_window_logged();
}

constexpr uint32_t kBoneSkelLUpperArm = 0x3363E579u; // joaat("skel_l_upperarm")

// Creates the ped's gore component (0x05049640 returned NULL at detonation every time, so the game created it on the
// spot inside AmputateLimbMesh and the stump/limb assets were not streamed yet). Same call the game makes at
// 0x01C2BC47: 0x0052A0C0(g_compMgr [0x0AB56E30], cped, word[cped+0xC0], 0x15, 1, 1, 1, 1, 5).
void* ensure_ped_gore_component_seh(uintptr_t game_base, const Entity& ped) {
    const auto& api = adapter::api();
    if (!game_base || !ped.valid() || !api.resolve_entity || !api.get_gore_comp15_verif || !api.create_comp || !api.p_comp_mgr) {
        return nullptr;
    }
    __try {
        const uint64_t raw[2] = {ped.a, ped.b};
        uint8_t* cped = api.resolve_entity(raw);
        if (!cped) return nullptr;
        const uint32_t ecs = *reinterpret_cast<const uint32_t*>(cped + 0x9C);
        void* gc = api.get_gore_comp15_verif(ecs);
        if (gc) return gc;
        void* mgr = *api.p_comp_mgr;
        if (!mgr) return nullptr;
        const uint32_t idx = *reinterpret_cast<const uint16_t*>(cped + 0xC0);
        api.create_comp(mgr, cped, idx, 0x15u, 1, 1, 1, 1, 5u);
        return api.get_gore_comp15_verif(ecs);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}
constexpr uint32_t kBoneSkelLForearm  = 0x052EA8FAu; // joaat("skel_l_forearm")
constexpr uint32_t kBoneSkelLHand     = 0xA49BBD43u; // joaat("skel_l_hand")
constexpr uint32_t kBonePhLHand       = 0x3331F5D7u; // joaat("ph_l_hand")
constexpr uint32_t kBoneSkelPelvis    = 0x8133DE19u; // joaat("skel_pelvis")
constexpr uint32_t kBoneSkelLThigh    = 0x3314F242u; // joaat("skel_l_thigh")
constexpr uint32_t kBoneSkelLCalf     = 0xAF6F89C0u; // joaat("skel_l_calf")
constexpr uint32_t kBoneSkelLFoot     = 0x3EC3BB37u; // joaat("skel_l_foot")
constexpr uint32_t kBoneSkelRThigh    = 0x364E7F26u; // joaat("skel_r_thigh")
constexpr uint32_t kBoneSkelRCalf     = 0xD1BD2D01u; // joaat("skel_r_calf")
constexpr uint32_t kBoneSkelRFoot     = 0xAFCE3373u; // joaat("skel_r_foot")

enum class PedGoreRegion : uint8_t {
    LeftArm  = 0,
    RightArm = 1,
    LeftLeg  = 2,
    RightLeg = 3,
    Head     = 4,
};

// Verified in GoreLimbMap_033A9730 (0x033A97CC..0x033A9A37) & kApplyGoreReq (0x033A8FB5..0x033A9415):
//   Head / Neck: 0, 1 (mask bits 0x7, fallback 2)
//   Left Arm:    3 = wrist/hand, 4 = forearm/elbow, 5 = upper arm/shoulder (mask 0x38, wounds 15/16)
//   Right Arm:   6 = wrist/hand, 7 = forearm/elbow, 8 = upper arm/shoulder (mask 0x1C0, wounds 17/18)
//   Left Leg:    9 = foot/ankle, 10 = knee/shin, 11 = thigh/full leg (mask 0xE00, wounds 19/20)
//   Right Leg:   12 = foot/ankle, 13 = knee/shin, 14 = thigh/full leg (mask 0x7000, wounds 21/22)
uint64_t apply_ped_gore_region_seh(uintptr_t game_base, const Entity& target_ped, const Entity& attacker_ped, PedGoreRegion region) {
    const auto& api = adapter::api();
    if (!game_base || !target_ped.valid() || !api.resolve_entity || !api.gore_req_ctor || !api.gore_req_set_bit ||
        !api.apply_gore_req || !api.get_gore_comp15 || !api.p_gore_mgr || !api.p_ped_pool) {
        return 0;
    }
    __try {
        void* gore_mgr = *api.p_gore_mgr;
        const uintptr_t ped_pool = reinterpret_cast<uintptr_t>(*api.p_ped_pool);
        if (!gore_mgr || ped_pool < 0x10000) return 0;

        const uint64_t traw[2] = {target_ped.a, target_ped.b};
        uint8_t* cped = api.resolve_entity(traw);
        if (!cped) return 0;

        auto to_pool_handle = [&](uint8_t* p) -> uint32_t {
            if (!p) return 0x1FFFFu;
            const uintptr_t base   = *reinterpret_cast<const uintptr_t*>(ped_pool + 0x00);
            const uint32_t  stride = *reinterpret_cast<const uint32_t*>(ped_pool + 0x08);
            const uint32_t* slots  = *reinterpret_cast<const uint32_t* const*>(ped_pool + 0x28);
            if (!base || !stride || !slots || reinterpret_cast<uintptr_t>(p) < base) return 0x1FFFFu;
            const uint32_t idx = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(p) - base) / stride) & 0x1FFFFu;
            return (slots[idx] & 0xFFFE0000u) | idx;
        };

        const uint32_t ped_ph = to_pool_handle(cped);
        if (ped_ph == 0x1FFFFu) return 0;
        uint32_t att_ph = 0x1FFFFu;
        if (attacker_ped.valid()) {
            const uint64_t araw[2] = {attacker_ped.a, attacker_ped.b};
            att_ph = to_pool_handle(api.resolve_entity(araw));
        }

        // Scoped bypass of head decapitation tag gate (0x033A9110) ONLY when detaching HEAD
        // (limb dismemberment gate 0x033A97CC is already permanently patched in g_safezone_patches[];
        // skipping VirtualProtect on arm/leg detonations avoids multi-core .text TLB shootdown hitches!).
        DWORD old_prot = 0;
        const bool tag_patched = (region == PedGoreRegion::Head) &&
                                 adapter::patches::set_outfit_no_gore_tag_bypass(true, &old_prot);

        static std::atomic<uint64_t> s_rng_seq{0x9E3779B97F4A7C15ull};
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        uint64_t rng = static_cast<uint64_t>(qpc.QuadPart) ^
                       (s_rng_seq.fetch_add(0xBF58476D1CE4E5B9ull, std::memory_order_relaxed)) ^
                       reinterpret_cast<uintptr_t>(cped);
        auto next_rand = [&]() -> uint64_t {
            rng += 0x9E3779B97F4A7C15ull;
            uint64_t z = rng;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            return z ^ (z >> 31);
        };

        uint64_t target_bits = 0x1C0ull;
        uint32_t candidates[3] = {6u, 7u, 8u};
        int n_cands = 3;
        uint32_t full_id = 8u;
        uint32_t wound_a = 17u, wound_b = 18u;
        const char* region_label = "RIGHT arm";
        switch (region) {
            case PedGoreRegion::LeftArm:
                target_bits = 0x38ull;
                candidates[0] = 3u; candidates[1] = 4u; candidates[2] = 5u;
                n_cands = 3;
                full_id = 5u; wound_a = 15u; wound_b = 16u;
                region_label = "LEFT arm";
                break;
            case PedGoreRegion::RightArm:
                target_bits = 0x1C0ull;
                candidates[0] = 6u; candidates[1] = 7u; candidates[2] = 8u;
                n_cands = 3;
                full_id = 8u; wound_a = 17u; wound_b = 18u;
                region_label = "RIGHT arm";
                break;
            case PedGoreRegion::LeftLeg:
                // NEVER select limb_id=9 (foot/ankle only, mask 0x200)! Blow off full thigh/leg (11) or knee/lower-leg (10) ONLY.
                target_bits = 0xC00ull;
                if ((next_rand() % 100ull) < 70ull) {
                    candidates[0] = 11u; candidates[1] = 10u;
                } else {
                    candidates[0] = 10u; candidates[1] = 11u;
                }
                n_cands = 2;
                full_id = 11u; wound_a = 19u; wound_b = 20u;
                region_label = "LEFT leg";
                break;
            case PedGoreRegion::RightLeg:
                // NEVER select limb_id=12 (foot/ankle only, mask 0x1000)! Blow off full thigh/leg (14) or knee/lower-leg (13) ONLY.
                target_bits = 0x6000ull;
                if ((next_rand() % 100ull) < 70ull) {
                    candidates[0] = 14u; candidates[1] = 13u;
                } else {
                    candidates[0] = 13u; candidates[1] = 14u;
                }
                n_cands = 2;
                full_id = 14u; wound_a = 21u; wound_b = 22u;
                region_label = "RIGHT leg";
                break;
            case PedGoreRegion::Head:
                // CRITICAL: limb_id = 0u (mask 0x1) is full head decapitation/explosion! limb_id = 1u (mask 0x2) is only a
                // partial jaw/face wound that leaves the head intact when chosen alone! Always sever limb_id = 0u first!
                target_bits = 0x5ull; // bit 0 (full head) or bit 2 (neck/head fallback)
                candidates[0] = 0u;
                candidates[1] = 2u;
                n_cands = 2;
                full_id = 0u; wound_a = 1u; wound_b = 1u;
                region_label = "HEAD";
                break;
        }
        if (region == PedGoreRegion::LeftArm || region == PedGoreRegion::RightArm) {
            for (int k = n_cands - 1; k > 0; --k) {
                const int j = static_cast<int>(next_rand() % static_cast<uint64_t>(k + 1));
                std::swap(candidates[k], candidates[j]);
            }
        }

        const uint32_t ecs = *reinterpret_cast<const uint32_t*>(cped + 0x9C);
        auto read_severed_mask = [&]() -> uint64_t {
            uint8_t* gc = api.get_gore_comp15(ecs);
            if (!gc) return 0;
            uint8_t* comp20 = *reinterpret_cast<uint8_t* const*>(gc + 0x20);
            return comp20 ? *reinterpret_cast<const uint64_t*>(comp20 + 0x180) : 0;
        };

        const uint16_t orig_var_seed = *reinterpret_cast<const uint16_t*>(cped + 0xF8);
        const uint16_t rand_var_seed = static_cast<uint16_t>(next_rand() & 0xFFFFu);
        *reinterpret_cast<uint16_t*>(cped + 0xF8) = rand_var_seed;

        uint64_t applied_mask = 0;
        uint32_t chosen_id = 0;
        for (int ci = 0; ci < n_cands; ++ci) {
            const uint32_t limb_id = candidates[ci];
            alignas(32) uint8_t req[0xA0]{};
            api.gore_req_ctor(req);
            *reinterpret_cast<uint32_t*>(req + 0x00) = ped_ph;
            *reinterpret_cast<uint32_t*>(req + 0x04) = att_ph;
            std::memset(req + 0x10, 0, 0x20);
            req[0x6C] = 1u;
            req[0x6E] = 1u;
            api.gore_req_set_bit(req, limb_id);
            const uint8_t ok = api.apply_gore_req(gore_mgr, req);
            const uint64_t cur_mask = read_severed_mask();
            if ((cur_mask & target_bits) != 0) {
                applied_mask = cur_mask;
                chosen_id = limb_id;
                break;
            }
            if (region == PedGoreRegion::Head && ci == (n_cands - 1) && ok != 0) {
                applied_mask = (cur_mask != 0) ? cur_mask : 0x1ull;
                chosen_id = limb_id;
                break;
            }
        }

        // Never apply secondary partial face wound (limb_id=1) on top of full HEAD explosion (limb_id=0):
        // queuing limb_id=1 on the same tick can conflict with or mask full head decapitation on cop/uniformed peds!
        if (applied_mask != 0 && region != PedGoreRegion::Head && chosen_id != full_id && (next_rand() & 1ull) != 0) {
            alignas(32) uint8_t wreq[0xA0]{};
            api.gore_req_ctor(wreq);
            *reinterpret_cast<uint32_t*>(wreq + 0x00) = ped_ph;
            *reinterpret_cast<uint32_t*>(wreq + 0x04) = att_ph;
            std::memset(wreq + 0x10, 0, 0x20);
            wreq[0x6C] = 1u;
            wreq[0x6E] = 1u;
            const uint32_t wid = ((next_rand() & 1ull) != 0) ? wound_a : wound_b;
            api.gore_req_set_bit(wreq, wid);
            (void)api.apply_gore_req(gore_mgr, wreq);
            const uint64_t wmask = read_severed_mask();
            if (wmask != 0) applied_mask = wmask;
        }

        *reinterpret_cast<uint16_t*>(cped + 0xF8) = orig_var_seed;

        if (tag_patched) {
            adapter::patches::set_outfit_no_gore_tag_bypass(false, &old_prot);
        }

        if (applied_mask != 0) {
            uint8_t* gc = api.get_gore_comp15(ecs);
            if (gc) {
                gc[0x16] |= 0x20u;
                uint8_t* comp20 = *reinterpret_cast<uint8_t* const*>(gc + 0x20);
                if (comp20) {
                    if (applied_mask & 0x7ull)    *reinterpret_cast<uint32_t*>(comp20 + 0x114) = 0;
                    if (applied_mask & 0x38ull)   *reinterpret_cast<uint32_t*>(comp20 + 0x118) = 0;
                    if (applied_mask & 0x1C0ull)  *reinterpret_cast<uint32_t*>(comp20 + 0x11C) = 0;
                    if (applied_mask & 0xE00ull)  *reinterpret_cast<uint32_t*>(comp20 + 0x120) = 0;
                    if (applied_mask & 0x7000ull) *reinterpret_cast<uint32_t*>(comp20 + 0x124) = 0;
                }
            }
            if (g_log) {
                g_log("ihack: randomized gore detach (%s) limb_id=%u var_seed=0x%04X mask=0x%llX",
                      region_label, chosen_id, unsigned(rand_var_seed),
                      static_cast<unsigned long long>(applied_mask));
            }
        }
        return applied_mask;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

uint64_t apply_ped_limb_detach_seh(uintptr_t game_base, const Entity& target_ped, const Entity& attacker_ped, bool left_arm) {
    return apply_ped_gore_region_seh(game_base, target_ped, attacker_ped,
                                     left_arm ? PedGoreRegion::LeftArm : PedGoreRegion::RightArm);
}

bool explode_ped_arm_native(uintptr_t game_base, Entity target_ped, Entity attacker_ped, bool left_arm, ULONGLONG /*now_ms*/) {
    if (!game_base || !target_ped.valid() || ENTITY::DOES_ENTITY_EXIST(target_ped) == FALSE) return false;
    ensure_ped_gore_component_seh(game_base, target_ped);
    force_ped_native_gore_flags_seh(game_base, target_ped, false);

    const uint64_t mask = apply_ped_limb_detach_seh(game_base, target_ped, attacker_ped, left_arm);
    if (g_log) {
        g_log("ihack: native limb detach (%s arm) applied_mask=0x%llX",
              left_arm ? "LEFT" : "RIGHT", static_cast<unsigned long long>(mask));
    }
    return mask != 0;
}

bool explode_ped_leg_native(uintptr_t game_base, Entity target_ped, Entity attacker_ped, bool left_leg, ULONGLONG /*now_ms*/) {
    if (!game_base || !target_ped.valid() || ENTITY::DOES_ENTITY_EXIST(target_ped) == FALSE) return false;
    ensure_ped_gore_component_seh(game_base, target_ped);
    force_ped_native_gore_flags_seh(game_base, target_ped, false);

    const uint64_t mask = apply_ped_gore_region_seh(
        game_base, target_ped, attacker_ped, left_leg ? PedGoreRegion::LeftLeg : PedGoreRegion::RightLeg);
    if (g_log) {
        g_log("ihack: native leg detach (%s leg) applied_mask=0x%llX",
              left_leg ? "LEFT" : "RIGHT", static_cast<unsigned long long>(mask));
    }
    return mask != 0;
}

bool explode_ped_head_native(uintptr_t game_base, Entity target_ped, Entity attacker_ped, ULONGLONG /*now_ms*/) {
    if (!game_base || !target_ped.valid() || ENTITY::DOES_ENTITY_EXIST(target_ped) == FALSE) return false;
    ensure_ped_gore_component_seh(game_base, target_ped);
    force_ped_native_gore_flags_seh(game_base, target_ped, true);

    const uint64_t mask = apply_ped_gore_region_seh(game_base, target_ped, attacker_ped, PedGoreRegion::Head);
    if (g_log) {
        g_log("ihack: native head detach (HEAD) applied_mask=0x%llX", static_cast<unsigned long long>(mask));
    }
    return mask != 0;
}

ULONGLONG g_panic_flee_until_ms = 0;
ULONGLONG g_flee_pulse_until_ms = 0;

int read_nearby_veh_array_safe(uint64_t arr, Entity* out, int cap) {
    if (arr < 0x10000 || !out || cap <= 0) return 0;
    int n_read = 0;
    __try {
        const uint64_t* q = reinterpret_cast<const uint64_t*>(arr);
        const uint64_t count = q[2];
        if (count > 0 && count <= 256) {
            const uint64_t lim = (count < static_cast<uint64_t>(cap)) ? count : static_cast<uint64_t>(cap);
            for (uint64_t i = 0; i < lim; ++i) {
                out[n_read].a = q[5 + i * 2];
                out[n_read].b = q[6 + i * 2];
                ++n_read;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return n_read;
}

std::vector<Entity> scan_nearby_vehicles(Entity ped, float radius, int max_count) {
    std::vector<Entity> out;
    if (!ped.valid()) return out;
    const Vector3 pc = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
    alignas(16) uint64_t buf[8] = {};
    PED::GET_PED_NEARBY_VEHICLES(ped, reinterpret_cast<Any>(buf));
    Entity raw_vehs[64]{};
    const int n_read = read_nearby_veh_array_safe(buf[0], raw_vehs, 64);
    const float rad2 = radius * radius;
    for (int i = 0; i < n_read && (int)out.size() < max_count; ++i) {
        const Entity& v = raw_vehs[i];
        if (!v.valid()) continue;
        bool dup = false;
        for (const auto& o : out) {
            if (o.a == v.a && o.b == v.b) { dup = true; break; }
        }
        if (dup) continue;
        if (ENTITY::DOES_ENTITY_EXIST(v) == FALSE || ENTITY::IS_ENTITY_A_VEHICLE(v) == FALSE) continue;
        if (ENTITY::IS_ENTITY_ATTACHED_TO_ANY_VEHICLE(v) != FALSE) continue;
        const Vector3 vc = ENTITY::GET_ENTITY_COORDS(v, TRUE);
        const float dx = vc.x - pc.x, dy = vc.y - pc.y, dz = vc.z - pc.z;
        if ((dx * dx + dy * dy + dz * dz) <= rad2) {
            out.push_back(v);
        }
    }
    return out;
}

std::vector<Entity> scan_nearby_peds(Entity player_ped, float radius, int max_count) {
    std::vector<Entity> out;
    if (!player_ped.valid()) return out;
    const Vector3 pc = ENTITY::GET_ENTITY_COORDS(player_ped, TRUE);
    alignas(16) uint64_t buf[8] = {};
    PED::GET_PED_NEARBY_PEDS(player_ped, reinterpret_cast<Any>(buf), -1);
    Entity raw_peds[64]{};
    const int n_read = read_nearby_veh_array_safe(buf[0], raw_peds, 64);
    const float rad2 = radius * radius;
    for (int i = 0; i < n_read && (int)out.size() < max_count; ++i) {
        const Entity& p = raw_peds[i];
        if (!p.valid() || (p.a == player_ped.a && p.b == player_ped.b)) continue;
        bool dup = false;
        for (const auto& o : out) {
            if (o.a == p.a && o.b == p.b) { dup = true; break; }
        }
        if (dup) continue;
        if (ENTITY::DOES_ENTITY_EXIST(p) == FALSE || ENTITY::IS_ENTITY_DEAD(p) != FALSE) continue;
        if (PED::IS_PED_HUMAN(p) == FALSE) continue;
        if (PED::IS_PED_IN_ANY_VEHICLE(p, FALSE, FALSE, FALSE) != FALSE) continue;
        const Vector3 vc = ENTITY::GET_ENTITY_COORDS(p, TRUE);
        const float dx = vc.x - pc.x, dy = vc.y - pc.y, dz = vc.z - pc.z;
        if ((dx * dx + dy * dy + dz * dz) <= rad2) {
            out.push_back(p);
        }
    }
    return out;
}

bool is_prop_recently_detonated(uint64_t lo, uint64_t hi, const Vector3& pos, ULONGLONG now_ms) {
    for (size_t i = 0; i < g_detonated_props.size();) {
        if (now_ms > g_detonated_props[i].at_ms && (now_ms - g_detonated_props[i].at_ms) > 30000ULL) {
            g_detonated_props.erase(g_detonated_props.begin() + static_cast<ptrdiff_t>(i));
            continue;
        }
        const auto& d = g_detonated_props[i];
        const float dx = d.pos.x - pos.x, dy = d.pos.y - pos.y, dz = d.pos.z - pos.z;
        const bool same_ent = (hi != 0 && d.hi != 0 && d.lo == lo && d.hi == hi);
        if (same_ent || (dx * dx + dy * dy + dz * dz) < (0.32f * 0.32f)) return true;
        ++i;
    }
    return false;
}

void set_highlighted_object(Entity obj) {
    if (g_glowing_obj.valid() && (g_glowing_obj.a != obj.a || g_glowing_obj.b != obj.b)) {
        if (ENTITY::DOES_ENTITY_EXIST(g_glowing_obj) != FALSE) {
            OBJECT::SET_OBJECT_GLOW_IN_SAME_TEAM(g_glowing_obj, 0.0f);
        }
        g_glowing_obj = {};
    }
    if (obj.valid() && ENTITY::DOES_ENTITY_EXIST(obj) != FALSE) {
        OBJECT::SET_OBJECT_GLOW_IN_SAME_TEAM(obj, 1.0f);
        g_glowing_obj = obj;
    }
}

bool get_model_size_64(uint64_t model_key, float& out_sx, float& out_sy, float& out_sz, float& out_min_z) {
    if (!model_key) return false;
    struct CachedDim { uint64_t key; float sx, sy, sz, min_z; bool ok; };
    static std::vector<CachedDim> s_dim_cache;
    for (const auto& c : s_dim_cache) {
        if (c.key == model_key) {
            out_sx = c.sx; out_sy = c.sy; out_sz = c.sz; out_min_z = c.min_z;
            return c.ok;
        }
    }
    alignas(16) float mn[4] = {}, mx[4] = {};
    adapter::natives::get_model_dimensions_64(model_key, mn, mx);
    const float sx = std::fabs(mx[0] - mn[0]);
    const float sy = std::fabs(mx[1] - mn[1]);
    const float sz = std::fabs(mx[2] - mn[2]);
    const bool ok = std::isfinite(sx + sy + sz) && (sx > 0.01f || sy > 0.01f || sz > 0.01f) && sx < 20.0f && sy < 20.0f && sz < 20.0f;
    if (s_dim_cache.size() >= 320) s_dim_cache.erase(s_dim_cache.begin());
    s_dim_cache.push_back({model_key, sx, sy, sz, mn[2], ok});
    out_sx = sx; out_sy = sy; out_sz = sz; out_min_z = mn[2];
    return ok;
}

bool clear_cped_ecs_target_protection_inner(uintptr_t game_base,
                                            uint8_t* c_ped,
                                            uint32_t ecs_id,
                                            bool strip_ambient_interior,
                                            bool strip_ai_blocks) {
    const auto& api = adapter::api();
    if (!game_base || ecs_id == 0 || !c_ped || reinterpret_cast<uintptr_t>(c_ped) < 0x10000 ||
        !api.p_local_ped || !api.get_weap_flags || !api.get_dmg_flags ||
        !api.get_reset_flags || !api.get_task_cfg || !api.get_pers_comp || !api.get_ped_dmg_proof ||
        !api.get_ent_proof || !api.is_ped_dead_state || !api.get_invinc_comp17 || !api.get_entity_rec ||
        !api.get_gore_comp15) {
        return false;
    }
    const uint8_t* local_ped = *api.p_local_ped;
    if (local_ped && reinterpret_cast<uintptr_t>(local_ped) >= 0x10000 &&
        *reinterpret_cast<const uint32_t*>(local_ped + 0x9Cull) == ecs_id) {
        return false;
    }
    // Never mutate dead corpses (states 5..6).
    const uint8_t hstate = api.get_ped_health_state ? api.get_ped_health_state(ecs_id) : 0u;
    if (hstate >= 5u || api.is_ped_dead_state(ecs_id) != 0) {
        return false;
    }

    constexpr uint32_t kClearP17Mask =
        (1u << 1) | (1u << 4) | (1u << 6) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11); // 0x0F52u

    const uint64_t wf        = api.get_weap_flags(ecs_id);
    const uint64_t df        = api.get_dmg_flags(ecs_id);
    const uint64_t pcomp     = api.get_pers_comp(ecs_id);
    const uint64_t ped_dmg   = api.get_ped_dmg_proof(ecs_id);
    const uint64_t ent_proof = api.get_ent_proof(ecs_id);
    const uint64_t p17       = api.get_invinc_comp17(ecs_id);
    const uint64_t c4da      = api.get_entity_rec(ecs_id);
    uint8_t*       hcomp     = api.get_gore_comp15(ecs_id);

    const uint32_t e8 = *reinterpret_cast<const uint32_t*>(c_ped + 0xE8ull);
    // Detect peds currently seated in, entering, or exiting a vehicle:
    // - [c_ped + 0xFA] in 9..11 (checked at 0x002F1697 before 0x002F23C0)
    // - [df + 0x10] bit 5 (0x20 = CPed::bIsInVehicle) or [df + 0x898] != nullptr (pMyVehicle, checked at 0x026D5F5B)
    const bool is_in_veh =
        (static_cast<uint8_t>(c_ped[0xFA] - 9u) < 3u) ||
        (df >= 0x10000 && (((*reinterpret_cast<const uint8_t*>(df + 0x10ull) & 0x20u) != 0) ||
                           (*reinterpret_cast<const uint64_t*>(df + 0x898ull) != 0ull)));

    // Note: ambient world-event civilians often carry sext != nullptr without any story protection; only classify true
    // CPersChar / POPTYPE_MISSION peds here (any scripted mission ped with protection bits is still caught by has_prot_bits below).
    const bool is_story_ped =
        (api.get_pers_ext && api.get_pers_ext(ecs_id) != nullptr) ||
        (api.get_pers_comp_2b && api.get_pers_comp_2b(ecs_id) != nullptr &&
         (api.get_pers_comp_2b(ecs_id)[0x2B] & 0x02u) != 0) ||
        ((e8 & 0x380000u) == 0x180000u);

    // Never touch regular ambient drivers/passengers in vehicles (collision/seat transitions temporarily toggle p17/health bits).
    if (is_in_veh && !is_story_ped) {
        return false;
    }

    bool has_prot_bits = false;
    if (wf >= 0x10000 && ((*reinterpret_cast<const uint8_t*>(wf + 0x10ull) & 0x40u) != 0 ||
                          (*reinterpret_cast<const uint8_t*>(wf + 0x12ull) & 0xC4u) != 0)) {
        has_prot_bits = true;
    } else if (df >= 0x10000 && ((*reinterpret_cast<const uint8_t*>(df + 0x12ull) & 0x20u) != 0 ||
                                 (*reinterpret_cast<const uint8_t*>(df + 0x39ull) & 0x02u) != 0)) {
        has_prot_bits = true;
    } else if (pcomp >= 0x10000 &&
               ((*reinterpret_cast<const uint64_t*>(pcomp + 0xE40ull) & 0x000000020000003CULL) != 0 ||
                (*reinterpret_cast<const uint64_t*>(pcomp + 0xE48ull) & 0x0000040000000802ULL) != 0 ||
                (*reinterpret_cast<const uint64_t*>(pcomp + 0xE58ull) & 0x0000000840000000ULL) != 0)) {
        has_prot_bits = true;
    } else if (p17 >= 0x10000 && ((*reinterpret_cast<const uint32_t*>(p17 + 0x10ull) & kClearP17Mask) != 0 ||
                                  (*reinterpret_cast<const uint32_t*>(p17 + 0x14ull) & kClearP17Mask) != 0 ||
                                  *reinterpret_cast<const uint8_t*>(p17 + 0x20ull) != 0u)) {
        has_prot_bits = true;
    } else if (c4da >= 0x10000 && ((*reinterpret_cast<const uint8_t*>(c4da + 0x230ull) & 0x08u) != 0 ||
                                   (*reinterpret_cast<const uint8_t*>(c4da + 0x1008ull) & 0x02u) != 0)) {
        has_prot_bits = true;
    } else if (hcomp && reinterpret_cast<uintptr_t>(hcomp) >= 0x10000) {
        if ((*reinterpret_cast<const uint32_t*>(hcomp + 0x14ull) & 0x12000000u) != 0) {
            has_prot_bits = true;
        } else {
            const uint8_t* comp20 = *reinterpret_cast<const uint8_t* const*>(hcomp + 0x20ull);
            if (comp20 && reinterpret_cast<uintptr_t>(comp20) >= 0x10000) {
                const int32_t min_st = *reinterpret_cast<const int32_t*>(comp20 + 0xB0ull);
                const int32_t max_st = *reinterpret_cast<const int32_t*>(comp20 + 0xB4ull);
                if (comp20[0x89] != 0 || (max_st < 6 && min_st <= 6)) {
                    has_prot_bits = true;
                }
            }
        }
    }

    // Leave regular ambient pedestrians (including peaceful club patrons while unarmed or taking phone photos) 100% untouched
    // so native animations, scenarios, photography tolerance, writhe, and ragdoll run unmodified.
    if (!strip_ambient_interior && !is_story_ped && !has_prot_bits) {
        return false;
    }

    if (wf >= 0x10000) {
        *reinterpret_cast<uint8_t*>(wf + 0x10ull) &= static_cast<uint8_t>(~0x40u); // Clear CannotBeTargeted
        *reinterpret_cast<uint8_t*>(wf + 0x12ull) &= static_cast<uint8_t>(~0xC4u); // Clear story CannotBeTargeted/Icon70
    }
    if (df >= 0x10000) {
        // CRITICAL: NEVER clear [df + 0x10] & 0x20! That bit is CPed::bIsInVehicle (paired with [df + 0x898] pMyVehicle);
        // clearing it makes aggro'd drivers walk on foot with their CVehicle still attached and crashes 0x002F245F (addr=0x11).
        *reinterpret_cast<uint8_t*>(df + 0x12ull) &= static_cast<uint8_t>(~0x20u); // Clear story invulnerability
        *reinterpret_cast<uint8_t*>(df + 0x39ull) &= static_cast<uint8_t>(~0x02u); // Clear story damage block
    }

    // Health states 2, 3, and 4 are downed / yellow-hitmarker writhe states (note 4 & 2 == 0, so check hstate >= 2u!).
    // Do not disturb CPedResetFlags or CPedConfigFlags while writhing on the ground or seated in a vehicle.
    const bool is_incap = (hstate >= 2u) || (api.is_ped_incap_state && api.is_ped_incap_state(ecs_id) != 0);
    if (!is_incap && !is_in_veh) {
        const uint64_t rf = api.get_reset_flags(ecs_id);
        if (rf >= 0x10000) {
            *reinterpret_cast<uint32_t*>(rf + 0x28ull) &= ~0x04u;
            *reinterpret_cast<uint32_t*>(rf + 0xB4ull) &= ~0x04u;
            *reinterpret_cast<uint8_t*>(rf + 0x3Full)  &= static_cast<uint8_t>(~0x04u); // Clear DisableGore reset flag
            *reinterpret_cast<uint8_t*>(rf + 0xCBull)  &= static_cast<uint8_t>(~0x04u);
            *reinterpret_cast<uint8_t*>(rf + 0x51ull)  &= static_cast<uint8_t>(~0x10u);
            *reinterpret_cast<uint8_t*>(rf + 0xDDull)  &= static_cast<uint8_t>(~0x10u);
            *reinterpret_cast<uint8_t*>(rf + 0x52ull)  &= static_cast<uint8_t>(~0x01u);
            *reinterpret_cast<uint8_t*>(rf + 0xDEull)  &= static_cast<uint8_t>(~0x01u);
            *reinterpret_cast<uint8_t*>(rf + 0x75ull)  &= static_cast<uint8_t>(~0x08u);
            *reinterpret_cast<uint8_t*>(rf + 0x101ull) &= static_cast<uint8_t>(~0x08u);
            *reinterpret_cast<uint8_t*>(rf + 0x7Eull)  &= static_cast<uint8_t>(~0x10u);
            *reinterpret_cast<uint8_t*>(rf + 0x10Aull) &= static_cast<uint8_t>(~0x10u);
            *reinterpret_cast<uint8_t*>(rf + 0x74ull)  &= static_cast<uint8_t>(~0x40u);
            *reinterpret_cast<uint8_t*>(rf + 0x100ull) &= static_cast<uint8_t>(~0x40u);
            *reinterpret_cast<uint8_t*>(rf + 0x78ull)  &= static_cast<uint8_t>(~0x80u);
            *reinterpret_cast<uint8_t*>(rf + 0x104ull) &= static_cast<uint8_t>(~0x80u);
            *reinterpret_cast<uint8_t*>(rf + 0x7Bull)  &= static_cast<uint8_t>(~0x04u);
            *reinterpret_cast<uint8_t*>(rf + 0x107ull) &= static_cast<uint8_t>(~0x04u);
            *reinterpret_cast<uint8_t*>(rf + 0x82ull)  &= static_cast<uint8_t>(~0x10u);
            *reinterpret_cast<uint8_t*>(rf + 0x10Eull) &= static_cast<uint8_t>(~0x10u);
            *reinterpret_cast<uint8_t*>(rf + 0x8Aull)  &= static_cast<uint8_t>(~0x40u);
            *reinterpret_cast<uint8_t*>(rf + 0x116ull) &= static_cast<uint8_t>(~0x40u);
            *reinterpret_cast<uint32_t*>(rf + 0x48ull) &= ~0x80000000u;
            *reinterpret_cast<uint32_t*>(rf + 0xD4ull) &= ~0x80000000u;
        }
        // Only strip CPedConfigFlags event-blocking (0x5A8 / 0x5AC / 0x5B4) during active gunfire/explosion panic so
        // peaceful club patrons/bouncers/dancers never aggro when the player uses their phone camera to take pictures!
        if (strip_ai_blocks) {
            const uint64_t tcomp = api.get_task_cfg(ecs_id);
            if (tcomp >= 0x10000) {
                *reinterpret_cast<uint8_t*>(tcomp + 0x5A8ull) &= static_cast<uint8_t>(~0x20u);
                constexpr uint32_t kClearPcf0 = (1u << 1) | (1u << 3) | (1u << 6) | (1u << 7) | (1u << 29);
                *reinterpret_cast<uint32_t*>(tcomp + 0x5ACull) &= ~kClearPcf0;
                *reinterpret_cast<uint32_t*>(tcomp + 0x5B4ull) &= ~kClearPcf0;
            }
        }
    }

    // Clear full 64-bit CPersChar invincibility & story targeting lock bits while keeping CPersChar distance respawn state 100% intact!
    if (pcomp >= 0x10000) {
        *reinterpret_cast<uint64_t*>(pcomp + 0xE40ull) &= ~0x000000020000003CULL;
        *reinterpret_cast<uint64_t*>(pcomp + 0xE48ull) &= ~0x0000040000000802ULL;
        *reinterpret_cast<uint64_t*>(pcomp + 0xE58ull) &= ~0x0000000840000000ULL;
    }
    if (ped_dmg >= 0x10000) {
        *reinterpret_cast<uint8_t*>(ped_dmg + 0x16Dull) &= static_cast<uint8_t>(~0x01u);
        *reinterpret_cast<uint8_t*>(ped_dmg + 0x16Eull) &= static_cast<uint8_t>(~0x01u);
    }
    if (ent_proof >= 0x10000) {
        *reinterpret_cast<uint8_t*>(ent_proof + 0x11ull) &= static_cast<uint8_t>(~0x40u);
    }
    // NOTE: NEVER set c_ped[0xB1] |= 0x04u! [c_ped+0xB1] bit 2 (0x04) is CEntity::bIsDisabledForRemoval (checked at 0x024BC83F,
    // 0x00A3BA00, 0x0186E10B, and 0x02B81304 -> [comp20+0x94]=1.0f), which disabled task/collision solvers and forced ground seizures!
    if ((c_ped[0xB1] & 0x04u) != 0) {
        c_ped[0xB1] &= static_cast<uint8_t>(~0x04u);
    }
    if (p17 >= 0x10000) {
        *reinterpret_cast<uint32_t*>(p17 + 0x10ull) &= ~kClearP17Mask;
        *reinterpret_cast<uint32_t*>(p17 + 0x14ull) &= ~kClearP17Mask;
        *reinterpret_cast<uint8_t*>(p17 + 0x20ull) = 0u;
    }
    if (c4da >= 0x10000) {
        *reinterpret_cast<uint8_t*>(c4da + 0x230ull)  &= static_cast<uint8_t>(~0x08u);
        *reinterpret_cast<uint8_t*>(c4da + 0x1008ull) &= static_cast<uint8_t>(~0x02u);
        *reinterpret_cast<uint8_t*>(c4da + 0x100Aull) |= 0x10u; // Enable gun dismemberment on story character records (0x026CFC8C)
    }
    // Unlock existing CPedHealthComponent & CHealthData terminal state ceiling ([comp20+0xB4]: 1 -> 6) ONCE when locked.
    // Never clear hcomp[0x13] bit 1 (0x02 is the async worker lock bit set at 0x026DF209!).
    if (hcomp && reinterpret_cast<uintptr_t>(hcomp) >= 0x10000) {
        *reinterpret_cast<uint32_t*>(hcomp + 0x14ull) &= ~0x10000000u;
        uint8_t* comp20 = *reinterpret_cast<uint8_t* const*>(hcomp + 0x20ull);
        if (comp20 && reinterpret_cast<uintptr_t>(comp20) >= 0x10000 && api.unlock_health_ceiling) {
            const int32_t min_st = *reinterpret_cast<const int32_t*>(comp20 + 0xB0ull);
            const int32_t max_st = *reinterpret_cast<const int32_t*>(comp20 + 0xB4ull);
            const uint32_t hflags = *reinterpret_cast<const uint32_t*>(hcomp + 0x14ull);
            if (comp20[0x89] != 0 || (max_st < 6 && min_st <= 6) || (hflags & 0x02000000u) != 0) {
                static ULONGLONG s_last_unlock_log_ms = 0;
                const ULONGLONG now_ms = GetTickCount64();
                if (g_log && (now_ms - s_last_unlock_log_ms) >= 1000ULL) {
                    s_last_unlock_log_ms = now_ms;
                    g_log("ihack: health ceiling unlock ecs=0x%08X story=%d lock89=%u min=%d max=%d hstate=%u hflags=0x%08X",
                          ecs_id, is_story_ped ? 1 : 0, static_cast<unsigned>(comp20[0x89]), min_st, max_st,
                          static_cast<unsigned>(hstate), hflags);
                }
                api.unlock_health_ceiling(comp20, hcomp, 0);
            }
        }
        *reinterpret_cast<uint32_t*>(hcomp + 0x14ull) &= ~0x02000000u;
    }
    return true;
}

bool clear_ped_target_protection_seh(uintptr_t game_base,
                                     const Entity& np,
                                     bool strip_ambient_interior = false,
                                     bool strip_ai_blocks = false) {
    const auto& api = adapter::api();
    if (!game_base || (!np.a && !np.b) || !api.resolve_entity) return false;
    __try {
        const uint64_t raw[2] = {np.a, np.b};
        uint8_t* c_ped = api.resolve_entity(raw);
        if (!c_ped) return false;
        const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(c_ped + 0x9Cull);
        if (ecs_id == 0) return false;
        return clear_cped_ecs_target_protection_inner(game_base, c_ped, ecs_id, strip_ambient_interior, strip_ai_blocks);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Fast per-frame direct CPedPool unflagging for protected / story / SafeZone peds (leaves peaceful ambient peds untouched)
void scrub_loaded_story_peds_pool_seh(uintptr_t game_base, bool strip_ambient_interior, bool strip_ai_blocks) {
    const auto& api = adapter::api();
    if (!game_base || !api.p_local_ped || !api.p_ped_pool) return;
    __try {
        if (api.p_weap_restrict_mgr && !g_diag_skip_pool_rmgr.load(std::memory_order_relaxed) &&
            !g_waypoint_hud_flag.load(std::memory_order_relaxed)) {
            uint8_t* rmgr = *api.p_weap_restrict_mgr;
            if (rmgr && reinterpret_cast<uintptr_t>(rmgr) >= 0x10000) {
                uint8_t* rarr = *reinterpret_cast<uint8_t* const*>(rmgr + 0x08ull);
                const uint16_t rcnt = *reinterpret_cast<const uint16_t*>(rmgr + 0x10ull);
                if (rarr && reinterpret_cast<uintptr_t>(rarr) >= 0x10000 && rcnt <= 4096u) {
                    for (uint16_t ri = 0; ri < rcnt; ++ri) {
                        if (*reinterpret_cast<const uint32_t*>(rarr + static_cast<size_t>(ri) * 8u) == 0xA69693E6u) {
                            *reinterpret_cast<uint32_t*>(rarr + static_cast<size_t>(ri) * 8u + 4u) = 0u;
                            break;
                        }
                    }
                }
            }
        }
        uint8_t* local_ped = *api.p_local_ped;
        uint32_t local_ecs = 0;
        if (local_ped && reinterpret_cast<uintptr_t>(local_ped) >= 0x10000) {
            local_ecs = *reinterpret_cast<const uint32_t*>(local_ped + 0x9Cull);
            if (local_ecs != 0 && api.get_pers_comp && !g_diag_skip_pool_pers.load(std::memory_order_relaxed)) {
                const uint64_t lp = api.get_pers_comp(local_ecs);
                if (lp >= 0x10000) {
                    *reinterpret_cast<uint8_t*>(lp + 0x25ull) &= static_cast<uint8_t>(~0x02u);
                }
            }
        }
        const uint8_t* pool = *api.p_ped_pool;
        if (!pool || reinterpret_cast<uintptr_t>(pool) < 0x10000) return;
        const uint8_t* base_arr  = *reinterpret_cast<const uint8_t* const*>(pool + 0x00);
        const uint32_t stride    = *reinterpret_cast<const uint32_t*>(pool + 0x08);
        const uint32_t max_slots = *reinterpret_cast<const uint32_t*>(pool + 0x0C);
        const uint32_t* flags    = *reinterpret_cast<const uint32_t* const*>(pool + 0x28);
        const uint32_t used_mask = *reinterpret_cast<const uint32_t*>(pool + 0x30);
        if (!base_arr || !flags || stride < 0x100 || stride > 0x10000 || max_slots == 0 || max_slots > 2048 || used_mask == 0) {
            return;
        }
        for (uint32_t i = 0; i < max_slots; ++i) {
            if ((flags[i] & used_mask) != used_mask) continue;
            uint8_t* c_ped = const_cast<uint8_t*>(base_arr) + static_cast<size_t>(i) * static_cast<size_t>(stride);
            if (c_ped[0x30] != 3) continue;
            const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(c_ped + 0x9Cull);
            if (ecs_id == 0 || ecs_id == local_ecs) continue;
            if (g_diag_skip_pool_peds.load(std::memory_order_relaxed)) continue;
            (void)clear_cped_ecs_target_protection_inner(
                game_base, c_ped, ecs_id, strip_ambient_interior, strip_ai_blocks);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Story-character-ONLY distant dead-body cleanup & respawn enabler (regular/ambient ped corpses are untouched).
void cleanup_distant_dead_story_peds_seh(uintptr_t game_base) {
    const auto& api = adapter::api();
    if (!game_base || !api.p_local_ped || !api.p_ped_pool || !api.sector_to_world || !api.get_health_comp_alt ||
        !api.is_ped_alive || !api.get_pers_ext || !api.get_pers_comp_2b || !api.get_script_ext ||
        !api.get_pers_rec || !api.queue_ent_delete) {
        return;
    }
    __try {
        if (api.p_weap_restrict_mgr && !g_diag_skip_pool_rmgr.load(std::memory_order_relaxed) &&
            !g_waypoint_hud_flag.load(std::memory_order_relaxed)) {
            uint8_t* rmgr = *api.p_weap_restrict_mgr;
            if (rmgr && reinterpret_cast<uintptr_t>(rmgr) >= 0x10000) {
                uint8_t* rarr = *reinterpret_cast<uint8_t* const*>(rmgr + 0x08ull);
                const uint16_t rcnt = *reinterpret_cast<const uint16_t*>(rmgr + 0x10ull);
                if (rarr && reinterpret_cast<uintptr_t>(rarr) >= 0x10000 && rcnt <= 4096u) {
                    for (uint16_t ri = 0; ri < rcnt; ++ri) {
                        if (*reinterpret_cast<const uint32_t*>(rarr + static_cast<size_t>(ri) * 8u) == 0xA69693E6u) {
                            *reinterpret_cast<uint32_t*>(rarr + static_cast<size_t>(ri) * 8u + 4u) = 0u;
                            break;
                        }
                    }
                }
            }
        }
        uint8_t* local_ped = *api.p_local_ped;
        if (!local_ped || reinterpret_cast<uintptr_t>(local_ped) < 0x10000) return;
        const uint32_t local_ecs = *reinterpret_cast<const uint32_t*>(local_ped + 0x9Cull);

        alignas(16) uint8_t lp_sec[16];
        alignas(16) float lp_pos[4]{};
        std::memcpy(lp_sec, local_ped + 0x70ull, 16);
        api.sector_to_world(lp_sec, lp_pos);
        if (!std::isfinite(lp_pos[0] + lp_pos[1] + lp_pos[2])) return;

        const uint8_t* pool = *api.p_ped_pool;
        if (!pool || reinterpret_cast<uintptr_t>(pool) < 0x10000) return;
        uint8_t* base_arr        = *reinterpret_cast<uint8_t* const*>(pool + 0x00);
        const uint32_t stride    = *reinterpret_cast<const uint32_t*>(pool + 0x08);
        const uint32_t max_slots = *reinterpret_cast<const uint32_t*>(pool + 0x0C);
        const uint32_t* flags    = *reinterpret_cast<const uint32_t* const*>(pool + 0x28);
        const uint32_t used_mask = *reinterpret_cast<const uint32_t*>(pool + 0x30);
        if (!base_arr || !flags || stride < 0x100 || stride > 0x10000 || max_slots == 0 || max_slots > 2048 || used_mask == 0) {
            return;
        }

        constexpr float kRespawnClearDistSq = 185.0f * 185.0f;
        for (uint32_t i = 0; i < max_slots; ++i) {
            if ((flags[i] & used_mask) != used_mask) continue;
            uint8_t* c_ped = base_arr + static_cast<size_t>(i) * static_cast<size_t>(stride);
            if (c_ped[0x30] != 3) continue;
            const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(c_ped + 0x9Cull);
            if (ecs_id == 0 || ecs_id == local_ecs) continue;

            uint8_t* pext = api.get_pers_ext(ecs_id);
            uint8_t* p2b  = api.get_pers_comp_2b(ecs_id);
            uint8_t* sext = api.get_script_ext(ecs_id);
            const uint32_t e8 = *reinterpret_cast<const uint32_t*>(c_ped + 0xE8ull);
            const bool is_mission_pop = ((e8 & 0x380000u) == 0x180000u);
            const bool is_pers_flag   = (p2b != nullptr && (p2b[0x2B] & 0x02u) != 0);
            if (pext == nullptr && sext == nullptr && !is_pers_flag && !is_mission_pop) continue;

            uint8_t* hcomp = api.get_health_comp_alt(ecs_id);
            if (!hcomp || api.is_ped_alive(hcomp) != 0) continue;

            alignas(16) uint8_t ped_sec[16];
            alignas(16) float ped_pos[4]{};
            std::memcpy(ped_sec, c_ped + 0x70ull, 16);
            api.sector_to_world(ped_sec, ped_pos);
            if (!std::isfinite(ped_pos[0] + ped_pos[1] + ped_pos[2])) continue;
            const float dx = ped_pos[0] - lp_pos[0];
            const float dy = ped_pos[1] - lp_pos[1];
            const float dz = ped_pos[2] - lp_pos[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < kRespawnClearDistSq) continue;

            if (pext != nullptr) {
                const uint32_t pers_handle = *reinterpret_cast<const uint32_t*>(pext + 0x48ull);
                uint8_t* pers_rec = api.get_pers_rec(pers_handle);
                if (pers_rec && *reinterpret_cast<const uint32_t*>(pers_rec + 0x208ull) < 0x0Eu) {
                    *reinterpret_cast<uint32_t*>(pers_rec + 0x208ull) = 0x0Eu;
                }
            }
            if (is_mission_pop) {
                *reinterpret_cast<uint32_t*>(c_ped + 0xE8ull) = (e8 & ~0x380000u) | 0x080000u;
            }
            const uint8_t queued = api.queue_ent_delete(c_ped);
            if (queued && g_log) {
                g_log("ihack: queued distant dead story ped ecs=0x%08X (dist=%.0fm pers=%d script=%d) for clean respawn",
                      ecs_id, std::sqrt(d2), pext != nullptr ? 1 : 0, sext != nullptr ? 1 : 0);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void unmute_ped_vocal_audio(Entity np) {
    if (!np.valid()) return;
    AUDIO::DISABLE_PED_PAIN_AUDIO(np, FALSE);
    AUDIO::STOP_PED_SPEAKING(np, FALSE);
    AUDIO::SET_IS_SCRIPTED_SPEECH_DISABLED(np, FALSE);
    PED::_SET_PED_VOICE_VOLUME(np, 1.0f);
}

void trigger_crowd_panic(Entity player_ped, const Vector3& blast_pos, ULONGLONG now_ms, Entity exclude_ped = Entity{}) {
    g_panic_flee_until_ms = now_ms + 2800ULL;
    if (!player_ped.valid() || ENTITY::DOES_ENTITY_EXIST(player_ped) == FALSE) return;
    const bool in_interior = (INTERIOR::GET_INTERIOR_FROM_ENTITY(player_ped) != 0);
    // Only pulse SET_ALL_RANDOM_PEDS_FLEE_THIS_FRAME briefly (<=180ms indoors, single-frame pulse outdoors)
    // instead of hammering RAGE's city-wide pedestrian flee AI/NavMesh pathfinder for 170+ consecutive frames!
    // Outdoors, FIRE::ADD_EXPLOSION already triggers native crowd flee & screaming cleanly.
    g_flee_pulse_until_ms = now_ms + (in_interior ? 220ULL : 60ULL);
    if (in_interior) {
        EVENT::REMOVE_SHOCKING_EVENT_SPAWN_BLOCKING_AREAS();
    }
    PLAYER::SET_ALL_RANDOM_PEDS_FLEE_THIS_FRAME(player_ped);
    const float scan_rad = in_interior ? 16.0f : 14.0f;
    const int scan_cap   = in_interior ? 18 : 10;
    const auto near_peds = scan_nearby_peds(player_ped, scan_rad, scan_cap);
    static constexpr int kPanicPainIds[4] = {8, 9, 7, 6}; // RAGE high/shock/panic/terror scream pain IDs (valid 0..13)
    const int max_screams = in_interior ? 6 : 4;
    int screamed = 0;
    for (size_t idx = 0; idx < near_peds.size(); ++idx) {
        const auto& np = near_peds[idx];
        if (exclude_ped.valid() && np.a == exclude_ped.a && np.b == exclude_ped.b) continue;
        if (ENTITY::IS_ENTITY_DEAD(np) != FALSE) continue;
        bool is_armed = false;
        for (const auto& ap : g_armed_ped_phones) {
            if (ap.ped.a == np.a && ap.ped.b == np.b) { is_armed = true; break; }
        }
        const Vector3 pp = ENTITY::GET_ENTITY_COORDS(np, TRUE);
        const float dx = pp.x - blast_pos.x, dy = pp.y - blast_pos.y, dz = pp.z - blast_pos.z;
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (d2 > (scan_rad * scan_rad)) continue;
        const bool in_scen = (!is_armed && PED::IS_PED_USING_ANY_SCENARIO(np, FALSE) != FALSE);
        if (in_interior || in_scen) {
            ENTITY::SET_ENTITY_INVINCIBLE(np, FALSE);
            ENTITY::SET_ENTITY_CAN_BE_DAMAGED(np, TRUE);
            ENTITY::SET_ENTITY_PROOFS(np, 0, FALSE);
            PED::SET_PED_CAN_RAGDOLL(np, TRUE);
            PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(np, FALSE);
        }
        if (in_scen) {
            PED::SET_PED_SHOULD_PLAY_FLEE_SCENARIO_EXIT(np, blast_pos, 0);
            TASK::CLEAR_PED_TASKS(np, FALSE, FALSE);
        }
        // Trigger audible terrified screams across closest scattering bystanders without saturating the script thread.
        if (screamed < max_screams) {
            unmute_ped_vocal_audio(np);
            const int pain_id = kPanicPainIds[(idx + static_cast<size_t>(now_ms & 3ULL)) & 3u];
            AUDIO::PLAY_PAIN(np, pain_id, 1.0f, FALSE, FALSE);
            ++screamed;
        }
    }
}

struct PendingExtinguish {
    Vector3 pos{};
    ULONGLONG until_ms = 0;
};
std::vector<PendingExtinguish> g_pending_extinguishes;

void detonate_electronic_target(Entity player_ped, Entity obj, const Vector3& fallback_pos, ULONGLONG now_ms,
                                bool small_blast = false, bool is_atm = false) {
    Vector3 pos = fallback_pos;
    int tmp_iset = 0;
    bool has_obj = obj.valid() && ENTITY::DOES_ENTITY_EXIST(obj) != FALSE;
    if (!has_obj) {
        // Resolve expired transient handle or unpromoted static speaker/prop via direct world-prop search at fallback_pos
        const uintptr_t gbase = adapter::game_base_addr();
        RawWorldPropCand near_cands[32]{};
        const int nc = collect_nearby_world_props_seh(gbase, fallback_pos, 1.35f, near_cands, 32);
        float best_d2 = 1.35f * 1.35f;
        uint8_t* best_cent = nullptr;
        for (int i = 0; i < nc; ++i) {
            if (near_cands[i].d2 < best_d2) {
                ElecObjSignals dsig{};
                if (inspect_electronic_cent_seh(gbase, near_cands[i].c_ent, dsig) && dsig.is_door) continue;
                best_d2 = near_cands[i].d2;
                best_cent = near_cands[i].c_ent;
            }
        }
        if (best_cent && promote_c_entity_to_script_handle_seh(best_cent, obj)) {
            has_obj = (ENTITY::DOES_ENTITY_EXIST(obj) != FALSE);
        }
        if (!has_obj) {
            tmp_iset = ITEMSET::CREATE_ITEMSET(TRUE);
            if (tmp_iset != 0 && ITEMSET::IS_ITEMSET_VALID(tmp_iset) != FALSE) {
                (void)ENTITY::_GET_ENTITIES_NEAR_POINT(fallback_pos, 2.0f, tmp_iset, 3);
                const int sz = ITEMSET::GET_ITEMSET_SIZE(tmp_iset);
                float iset_best_d2 = 4.0f;
                for (int i = 0; i < sz && i < 64; ++i) {
                    const int item = ITEMSET::GET_INDEXED_ITEM_IN_ITEMSET(i, tmp_iset);
                    if (!item) continue;
                    Entity cand = MISC::_GET_OBJECT_FROM_INDEXED_ITEM(item);
                    if (!cand.valid()) cand = MISC::_GET_ENTITY_FROM_ITEM(item);
                    if (!cand.valid() || ENTITY::DOES_ENTITY_EXIST(cand) == FALSE || ENTITY::IS_ENTITY_AN_OBJECT(cand) == FALSE) continue;
                    const Vector3 cp = ENTITY::GET_ENTITY_COORDS(cand, TRUE);
                    const float dx = cp.x - fallback_pos.x, dy = cp.y - fallback_pos.y, dz = cp.z - fallback_pos.z;
                    const float d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < iset_best_d2) {
                        iset_best_d2 = d2;
                        obj = cand;
                        has_obj = true;
                    }
                }
            }
        }
    }
    if (has_obj) {
        pos = ENTITY::GET_ENTITY_COORDS(obj, TRUE);
        ENTITY::SET_ENTITY_INVINCIBLE(obj, FALSE);
        ENTITY::SET_ENTITY_CAN_BE_DAMAGED(obj, TRUE);
        ENTITY::SET_ENTITY_PROOFS(obj, 0, FALSE);
    }
    Vector3 blast_pos = pos;
    const Vector3 ppos = (player_ped.valid() && ENTITY::DOES_ENTITY_EXIST(player_ped) != FALSE)
        ? ENTITY::GET_ENTITY_COORDS(player_ped, TRUE) : pos;
    if (is_atm) {
        // Offset blast outward onto the ATM's front safe door / face toward the player instead of inside the hollow cabinet
        float to_px = ppos.x - pos.x, to_py = ppos.y - pos.y;
        const float to_len = std::sqrt(to_px * to_px + to_py * to_py);
        if (to_len > 0.10f) {
            blast_pos.x += (to_px / to_len) * 0.38f;
            blast_pos.y += (to_py / to_len) * 0.38f;
        }
        blast_pos.z += 0.48f;
    } else if (small_blast) {
        blast_pos.z += 0.14f;
    }
    trigger_crowd_panic(player_ped, blast_pos, now_ms);
    // Scale EXP_TAG_GRENADE (0) directly via sizeScale (p2): p2 multiplies ptxEffectInst->m_userZoom,
    // blast radius (6.0m * p2), and flash light radius while preserving full-volume native 3D explosion audio.
    if (small_blast) {
        FIRE::ADD_EXPLOSION(blast_pos, 0, is_atm ? 0.28f : 0.20f, TRUE, FALSE, is_atm ? 0.14f : 0.10f);
        FIRE::STOP_FIRE_IN_RANGE(blast_pos, 3.5f);
        g_pending_extinguishes.push_back({blast_pos, now_ms + 550ULL});
    } else {
        FIRE::ADD_EXPLOSION(blast_pos, 0, 1.0f, TRUE, FALSE, 0.50f);
    }
    if (has_obj) {
        const float horiz_imp = small_blast ? 2.2f : 5.0f;
        const float up_imp    = small_blast ? 1.8f : 4.2f;
        float fx = pos.x - ppos.x, fy = pos.y - ppos.y;
        const float len = std::sqrt(fx * fx + fy * fy);
        if (len > 0.05f) { fx = (fx / len) * horiz_imp; fy = (fy / len) * horiz_imp; }
        else { fx = horiz_imp * 0.6f; fy = horiz_imp * 0.4f; }
        ENTITY::APPLY_FORCE_TO_ENTITY(obj, 1, Vector3{fx, fy, up_imp}, Vector3{1.1f, -0.7f, 0.4f}, 0, FALSE, TRUE, TRUE, FALSE, TRUE);
        ENTITY::SET_ENTITY_HEALTH(obj, 0, player_ped, FALSE, FALSE);
        OBJECT::SET_OBJECT_GLOW_IN_SAME_TEAM(obj, 0.0f);
    }
    if (tmp_iset != 0 && ITEMSET::IS_ITEMSET_VALID(tmp_iset) != FALSE) {
        ITEMSET::DESTROY_ITEMSET(tmp_iset);
    }
    g_detonated_props.push_back({obj.a, obj.b, pos, now_ms});
    if (g_log) {
        g_log("ihack: DETONATED electronic prop 0x%llX at (%.1f, %.1f, %.1f)",
              (unsigned long long)obj.a, pos.x, pos.y, pos.z);
    }
}

bool find_armed_prop_fuse(SourceKind kind, uint64_t lo, uint64_t hi, const Vector3& pos, ULONGLONG now_ms, float& out_rem_s) {
    out_rem_s = 0.0f;
    for (const auto& ap : g_armed_props) {
        bool matched = false;
        if (ap.kind == SourceKind::StaticEmitter) {
            if (kind == SourceKind::StaticEmitter && lo != 0 && ap.key == lo) {
                matched = true;
            }
        } else {
            // In the game 128-bit Entity{lo, hi}, lo (obj.a) is shared across the CObject pool while hi (obj.b) is unique!
            // NEVER match ap.key == lo when hi != 0; match strictly on both (lo, hi) or exact 0.24m raw prop position.
            if (kind != SourceKind::StaticEmitter && lo != 0 && hi != 0 && ap.obj.a == lo && ap.obj.b == hi) {
                matched = true;
            } else if (kind != SourceKind::StaticEmitter) {
                const float dx = ap.pos.x - pos.x, dy = ap.pos.y - pos.y, dz = ap.pos.z - pos.z;
                if ((dx * dx + dy * dy + dz * dz) < (0.24f * 0.24f)) {
                    matched = true;
                }
            }
        }
        if (matched) {
            out_rem_s = (ap.detonate_at_ms > now_ms) ? float(ap.detonate_at_ms - now_ms) * 0.001f : 0.0f;
            return true;
        }
    }
    return false;
}

void arm_electronic_target(Entity obj, SourceKind kind, uint64_t key, const Vector3& raw_pos, ULONGLONG now_ms,
                           bool small_blast = false, bool is_atm = false) {
    const bool has_live_obj = obj.valid() && ENTITY::DOES_ENTITY_EXIST(obj) != FALSE;
    if (kind != SourceKind::StaticEmitter && !has_live_obj &&
        (raw_pos.x == 0.0f && raw_pos.y == 0.0f && raw_pos.z == 0.0f)) {
        return;
    }
    if (has_live_obj) {
        const Entity local_ped = PLAYER::PLAYER_PED_ID();
        if (local_ped.valid() && ENTITY::DOES_ENTITY_EXIST(local_ped) != FALSE) {
            if (ENTITY::IS_ENTITY_ATTACHED_TO_ENTITY(obj, local_ped) != FALSE) return;
        }
    }
    float dummy_rem = 0.0f;
    const uint64_t match_lo = (kind == SourceKind::StaticEmitter || !has_live_obj) ? key : obj.a;
    const uint64_t match_hi = (kind == SourceKind::StaticEmitter || !has_live_obj) ? 0ULL : obj.b;
    if (find_armed_prop_fuse(kind, match_lo, match_hi, raw_pos, now_ms, dummy_rem)) return;
    const uint32_t cfg_sec = std::clamp<uint32_t>(g_detonation_sec.load(std::memory_order_relaxed), 5u, 10u);
    const ULONGLONG fuse_ms = static_cast<ULONGLONG>(cfg_sec) * 1000ULL;
    const Vector3 exact_pos = has_live_obj ? ENTITY::GET_ENTITY_COORDS(obj, TRUE) : raw_pos;
    g_armed_props.push_back({has_live_obj ? obj : Entity{}, kind, match_lo, now_ms, now_ms + fuse_ms, exact_pos, small_blast, is_atm});
    if (g_log) {
        g_log("ihack: ARMED electronic/speaker target lo=0x%llX hi=0x%llX (kind=%d, small=%d, atm=%d, fuse=%.1fs)",
              (unsigned long long)match_lo, (unsigned long long)match_hi, static_cast<int>(kind),
              small_blast ? 1 : 0, is_atm ? 1 : 0, float(fuse_ms) * 0.001f);
    }
}

void tick_armed_props(Entity player_ped, ULONGLONG now_ms) {
    for (size_t fi = 0; fi < g_pending_extinguishes.size();) {
        FIRE::STOP_FIRE_IN_RANGE(g_pending_extinguishes[fi].pos, 3.5f);
        if (now_ms >= g_pending_extinguishes[fi].until_ms) {
            g_pending_extinguishes.erase(g_pending_extinguishes.begin() + static_cast<ptrdiff_t>(fi));
            continue;
        }
        ++fi;
    }
    for (size_t i = 0; i < g_armed_props.size();) {
        auto& ap = g_armed_props[i];
        if (ap.obj.valid() && ENTITY::DOES_ENTITY_EXIST(ap.obj) != FALSE) {
            ap.pos = ENTITY::GET_ENTITY_COORDS(ap.obj, TRUE);
        }
        if (now_ms >= ap.detonate_at_ms) {
            detonate_electronic_target(player_ped, ap.obj, ap.pos, now_ms, ap.small_blast, ap.is_atm);
            if (ap.kind == SourceKind::StaticEmitter && ap.key != 0) {
                fm::world_mix_mute_emitter(ap.key, 60000);
            }
            g_armed_props.erase(g_armed_props.begin() + static_cast<ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

// Reads a ped bone's live 3D model-space translation directly from crSkeleton's object-space SQT buffer
// (buf + (n_slots + 1 + slot) * 48 + 0x10, verified at 0x04DA5086 & 0x04DA591B), then converts to world space
// via the game's sector-aware ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS (0x04DC37C0).
bool get_ped_bone_local_offset_seh(uintptr_t game_base, const Entity& ped_h, const uint32_t* hashes, size_t n_hashes,
                                   Vector3& out_local, int* out_bone_idx) {
    if (out_bone_idx) *out_bone_idx = -1;
    const auto& api = adapter::api();
    if (!game_base || !ped_h.valid() || !hashes || n_hashes == 0 || !api.resolve_entity || !api.bone_idx_by_id) return false;
    __try {
        using SkelGetFn = uintptr_t(__fastcall*)(uintptr_t cped);
        const uint64_t raw[2] = {ped_h.a, ped_h.b};
        const uintptr_t cped = reinterpret_cast<uintptr_t>(api.resolve_entity(raw));
        if (cped < 0x10000) return false;
        const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(cped);
        if (!adapter::is_in_game_image(game_base, vt)) return false;
        const uintptr_t fn = *reinterpret_cast<const uintptr_t*>(vt + 0xA8ull);
        if (!adapter::is_in_game_image(game_base, fn)) return false;
        const uintptr_t skel = reinterpret_cast<SkelGetFn>(fn)(cped);
        if (skel < 0x10000) return false;
        const uintptr_t buf = *reinterpret_cast<const uintptr_t*>(skel);
        const uint32_t count = *reinterpret_cast<const uint32_t*>(skel + 0x1D4);
        const int32_t n_slots = *reinterpret_cast<const int32_t*>(skel + 0x1D8);
        if (buf < 0x10000 || n_slots <= 0 || n_slots > 2048 || count == 0 || count > 4096) return false;
        const uintptr_t slot_tab = buf + static_cast<size_t>(2 * n_slots + 1) * 48;
        const uintptr_t obj_base = buf + static_cast<size_t>(n_slots + 1) * 48;
        for (size_t i = 0; i < n_hashes; ++i) {
            int bidx = -1;
            if (!api.bone_idx_by_id(skel, hashes[i], &bidx) || bidx < 0 || bidx >= static_cast<int>(count)) continue;
            const int16_t sl = *reinterpret_cast<const int16_t*>(slot_tab + static_cast<size_t>(bidx) * 2);
            if (sl < 0 || sl >= n_slots) continue;
            const float* d = reinterpret_cast<const float*>(obj_base + static_cast<size_t>(sl) * 48);
            const float lx = d[4], ly = d[5], lz = d[6];
            if (std::isfinite(lx + ly + lz) && std::fabs(lx) < 3.5f && std::fabs(ly) < 3.5f && std::fabs(lz) < 3.5f) {
                out_local = Vector3{lx, ly, lz};
                if (out_bone_idx) *out_bone_idx = bidx;
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

Vector3 get_ped_phone_hand_pos(Entity target_ped, const Vector3& fallback_pos, int* out_bone_idx) {
    if (out_bone_idx) *out_bone_idx = -1;
    if (!target_ped.valid() || ENTITY::DOES_ENTITY_EXIST(target_ped) == FALSE) return fallback_pos;
    const uintptr_t game_base = adapter::game_base_addr();
    static constexpr uint32_t kHandHashes[] = {
        static_cast<uint32_t>(kBonePhRHand),
        static_cast<uint32_t>(kBoneSkelRHand),
        static_cast<uint32_t>(kBoneIkRHand),
        static_cast<uint32_t>(kBoneSkelRForearm),
    };
    Vector3 loc{};
    if (get_ped_bone_local_offset_seh(game_base, target_ped, kHandHashes, 4, loc, out_bone_idx)) {
        const Vector3 w = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(target_ped, loc);
        if (std::isfinite(w.x + w.y + w.z) && (w.x != 0.0f || w.y != 0.0f || w.z != 0.0f)) {
            return w;
        }
    }
    const Vector3 w_f = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(target_ped, Vector3{0.18f, 0.34f, 0.36f});
    if (std::isfinite(w_f.x + w_f.y + w_f.z) && (w_f.x != 0.0f || w_f.y != 0.0f || w_f.z != 0.0f)) return w_f;
    const Vector3 p = ENTITY::GET_ENTITY_COORDS(target_ped, TRUE);
    return Vector3{p.x, p.y, p.z + 0.42f};
}

Vector3 get_ped_chest_pos(Entity target_ped, const Vector3& fallback_pos) {
    // Do NOT read crSkeleton's in-place SQT scratch buffer here: animation worker threads overwrite obj_base
    // mid-frame with parent-local bone offsets before multiplying to object space, causing vertical marker bounce!
    (void)target_ped;
    return Vector3{fallback_pos.x, fallback_pos.y, fallback_pos.z + 0.38f};
}

bool has_scanner_los_to_prop(Entity ped, Entity obj, const Vector3& ped_pos, const Vector3& target_pt,
                             bool allow_shape_probe = true, float pull_toward_eye_m = 0.0f) {
    if (obj.valid() && (ENTITY::HAS_ENTITY_CLEAR_LOS_TO_ENTITY(ped, obj, FALSE, FALSE) != FALSE ||
                        ENTITY::HAS_ENTITY_CLEAR_LOS_TO_ENTITY(ped, obj, FALSE, TRUE) != FALSE)) {
        return true;
    }
    if (ENTITY::HAS_ENTITY_CLEAR_LOS_TO_COORD(ped, target_pt, FALSE, FALSE) != FALSE ||
        ENTITY::HAS_ENTITY_CLEAR_LOS_TO_COORD(ped, target_pt, FALSE, TRUE) != FALSE) {
        return true;
    }
    if (!allow_shape_probe) return false;
    // Eye / Gameplay-Camera static-building-wall probe (flags = 1 = static MLO walls/floors only):
    // Prevents waist-high wooden checkout counters, bar fronts, candy displays, and DJ booth fronts from
    // occluding countertop Cash Registers, PIN pads, CCTV monitors, and DJ equipment right in front of the player,
    // while still blocking devices behind solid room walls!
    Vector3 eye = CAM::GET_GAMEPLAY_CAM_COORD();
    if (!std::isfinite(eye.x + eye.y + eye.z) || (eye.x == 0.0f && eye.y == 0.0f && eye.z == 0.0f)) {
        eye = Vector3{ped_pos.x, ped_pos.y, ped_pos.z + 0.72f};
    } else {
        eye = Vector3{ped_pos.x * 0.60f + eye.x * 0.40f,
                      ped_pos.y * 0.60f + eye.y * 0.40f,
                      (std::max)(ped_pos.z + 0.68f, eye.z * 0.50f + (ped_pos.z + 0.68f) * 0.50f)};
    }
    Vector3 dst{target_pt.x, target_pt.y, target_pt.z + 0.12f};
    if (pull_toward_eye_m > 0.01f) {
        const float vx = eye.x - dst.x, vy = eye.y - dst.y, vz = eye.z - dst.z;
        const float vlen = std::sqrt(vx * vx + vy * vy + vz * vz);
        if (vlen > pull_toward_eye_m + 0.25f) {
            const float k = pull_toward_eye_m / vlen;
            dst.x += vx * k;
            dst.y += vy * k;
            dst.z += vz * k;
        }
    }
    const int handle = SHAPETEST::START_EXPENSIVE_SYNCHRONOUS_SHAPE_TEST_LOS_PROBE(eye, dst, 1, ped, 7);
    if (handle == 0) return false;
    alignas(16) uint64_t hit_buf[8]{}, end_buf[8]{}, norm_buf[8]{}, ent_buf[8]{};
    const uint32_t st = SHAPETEST::GET_SHAPE_TEST_RESULT(
        handle,
        reinterpret_cast<Any>(hit_buf),
        reinterpret_cast<Any>(end_buf),
        reinterpret_cast<Any>(norm_buf),
        reinterpret_cast<Any>(ent_buf),
        FALSE);
    if (st != 2u) return false;
    if (*reinterpret_cast<const uint32_t*>(hit_buf) == 0u) return true;
    // If raycast hit the CBuilding/CDummyObject ATM's own static collision box (within 0.95m of target_pt), LOS is clear!
    // Check both packed float[3] and RAGE 8-byte-stride scrVector layout ({x, pad, y, pad, z, pad}).
    if (pull_toward_eye_m > 0.01f) {
        const auto* hit_p = reinterpret_cast<const float*>(end_buf);
        if (std::isfinite(hit_p[0] + hit_p[1] + hit_p[2])) {
            const float hx = hit_p[0] - target_pt.x, hy = hit_p[1] - target_pt.y, hz = hit_p[2] - target_pt.z;
            if ((hx * hx + hy * hy + hz * hz) <= (0.95f * 0.95f)) return true;
        }
        if (std::isfinite(hit_p[0] + hit_p[2] + hit_p[4])) {
            const float hx = hit_p[0] - target_pt.x, hy = hit_p[2] - target_pt.y, hz = hit_p[4] - target_pt.z;
            if ((hx * hx + hy * hy + hz * hz) <= (0.95f * 0.95f)) return true;
        }
    }
    return false;
}

const char* classify_electronic_device_label(ElecDeviceKind kind, bool is_indoor,
                                             const ElecObjSignals& sig,
                                             float sx, float sy, float szd, float min_d, float mid_d, float max_d,
                                             float rel_bottom_z) {
    const float max_xy = (std::max)(sx, sy);
    const float min_xy = (std::min)(sx, sy);
    switch (kind) {
        case ElecDeviceKind::CctvCamera:
            return (rel_bottom_z >= 1.10f || !sig.mat_tv_screen) ? "CCTV CAMERA" : "SECURITY MONITOR";
        case ElecDeviceKind::AlarmPanel:
            return "SECURITY PANEL";
        case ElecDeviceKind::Payphone:
            return "PAYPHONE";
        case ElecDeviceKind::DjEquipment:
            return "DJ EQUIPMENT";
        case ElecDeviceKind::PosRegister:
            return "POS / REGISTER";
        case ElecDeviceKind::CardReader:
            return "CARD READER / POS";
        case ElecDeviceKind::AtmKiosk:
            return "ATM";
        case ElecDeviceKind::Vending:
            return "VENDING MACHINE";
        case ElecDeviceKind::Arcade:
            return "ARCADE / JUKEBOX";
        case ElecDeviceKind::TvDisplay:
            return "TV / MONITOR";
        case ElecDeviceKind::Computer:
            if (sig.mat_printer) return "PRINTER / TERMINAL";
            return (szd <= 0.28f && max_xy <= 0.62f) ? "LAPTOP / TERMINAL" : "COMPUTER / TERMINAL";
        default:
            break;
    }
    if (sig.mat_printer) {
        return "PRINTER / TERMINAL";
    }
    if (max_d <= 0.36f && mid_d <= 0.26f && rel_bottom_z >= -0.15f && rel_bottom_z <= 0.65f) {
        return "CARD READER / POS";
    }
    if (szd >= 1.15f && sx >= 0.44f && sy >= 0.38f) {
        if (sig.mat_vending || max_xy >= 0.88f) return "VENDING MACHINE";
        if (sig.mat_arcade) return "ARCADE / JUKEBOX";
        return is_indoor ? "ATM / KIOSK" : "ATM";
    }
    if (sig.mat_tv_screen) {
        if (min_d <= 0.26f && max_xy >= 0.52f && szd >= 0.28f) {
            return "TV / MONITOR";
        }
        if (szd <= 0.28f && max_xy >= 0.28f && max_xy <= 0.62f && (max_xy / (std::max)(min_xy, 0.01f)) >= 1.18f) {
            return "LAPTOP / TERMINAL";
        }
        if (is_indoor && rel_bottom_z >= -0.25f && rel_bottom_z <= 0.55f && max_d <= 0.75f) {
            return "POS / REGISTER";
        }
        return "DISPLAY / MONITOR";
    }
    if (min_d <= 0.24f && rel_bottom_z >= 0.55f && max_d <= 0.90f) {
        return is_indoor ? "SECURITY PANEL" : "BREAKER PANEL";
    }
    if (is_indoor && rel_bottom_z >= -0.20f && rel_bottom_z <= 0.50f && max_d <= 0.68f && szd <= 0.52f) {
        return "POS / TERMINAL";
    }
    return "ELECTRONIC TERMINAL";
}

bool is_ped_in_ecs_incap_or_dead_seh(const Entity& np) {
    const auto& api = adapter::api();
    if ((!np.a && !np.b) || !api.resolve_entity) return false;
    __try {
        const uint64_t raw[2] = {np.a, np.b};
        const uint8_t* c_ped = api.resolve_entity(raw);
        if (!c_ped) return false;
        const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(c_ped + 0x9Cull);
        if (ecs_id == 0) return false;
        if (api.get_ped_health_state && api.get_ped_health_state(ecs_id) >= 2u) return true;
        if (api.is_ped_incap_state && api.is_ped_incap_state(ecs_id) != 0) return true;
        if (api.is_ped_dead_state && api.is_ped_dead_state(ecs_id) != 0) return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

bool is_ped_incapacitated(Entity target_ped) {
    if (!target_ped.valid() || ENTITY::DOES_ENTITY_EXIST(target_ped) == FALSE) return true;
    if (ENTITY::IS_ENTITY_DEAD(target_ped) != FALSE) return true;
    // NOTE: do not use ECS health-state values here; non-downed peds can report states >= 2, which skipped the phone-pull task.
    // Game build 1.0.2.1 leaves downed/incapped peds alive at ~6-20 HP without IS_ENTITY_DEAD (never call IS_PED_IN_WRITHE: hangs VM)
    const int hp = ENTITY::GET_ENTITY_HEALTH(target_ped);
    if (hp <= 25) return true;
    if (PED::IS_PED_RAGDOLL(target_ped) != FALSE) return true;
    // Seated/leaning/booth peds run a scenario and keep their entity root at standing height while the skeleton is
    // lowered, so the head-height test below misread them as "downed". A ped in a scenario is not incapacitated.
    if (PED::IS_PED_USING_ANY_SCENARIO(target_ped, FALSE) != FALSE) return false;
    if (hp >= 100) return false;
    const uintptr_t game_base = adapter::game_base_addr();
    static constexpr uint32_t kHeadHashes[] = {static_cast<uint32_t>(kBoneSkelHead)};
    Vector3 loc{};
    if (get_ped_bone_local_offset_seh(game_base, target_ped, kHeadHashes, 1, loc, nullptr)) {
        const Vector3 hc = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(target_ped, loc);
        const Vector3 pc = ENTITY::GET_ENTITY_COORDS(target_ped, TRUE);
        if (std::isfinite(hc.z) && (hc.z - pc.z) < 0.25f) return true; // lying prone/writhing on ground
    }
    return false;
}

// Queries:
// 1) [CTaskMobilePhone + 0x15C] -> g_ObjectPool [0x0ABBE2E8] (verified at 0x03070D6F & 0x0306C149 — works on ALL ambient NPCs!), and
// 2) CPedInventory + CPedPhoneObjectComponent ([pcomp + 0x164] -> [0x0ABBE2E8] -> 0x053C0100 [+0x18], verified at 0x02961DF8..0x02961EC1).
// Returns 1 = right hand, 2 = left hand, 0 = ped does NOT currently have a spawned 3D mobile phone prop in hand (still in pocket).
int get_ped_equipped_phone_hand_seh(uintptr_t game_base, const Entity& ped,
                                    uint8_t** out_phone_cobj = nullptr,
                                    Vector3* out_prop_world = nullptr,
                                    uint8_t** out_alt_cobj = nullptr) {
    if (out_phone_cobj) *out_phone_cobj = nullptr;
    if (out_prop_world) *out_prop_world = Vector3{};
    if (out_alt_cobj)   *out_alt_cobj   = nullptr;
    const auto& api = adapter::api();
    if (!game_base || !ped.valid() || !api.resolve_entity || !api.p_building_pool) {
        return 0;
    }
    __try {
        const uint64_t raw[2] = {ped.a, ped.b};
        uint8_t* cped = api.resolve_entity(raw);
        if (!cped) return 0;
        const uint32_t ecs = *reinterpret_cast<const uint32_t*>(cped + 0x9C);
        const uint8_t* prop_pool = *api.p_building_pool; // 0x0ABBE2E8 = g_ObjectPool (verified by ViceHook object_pool & 0x03070D84)
        if (!prop_pool || reinterpret_cast<uintptr_t>(prop_pool) < 0x10000ull) return 0;
        uint8_t* pool_base        = *reinterpret_cast<uint8_t* const*>(prop_pool + 0x00);
        const uint32_t pool_str   = *reinterpret_cast<const uint32_t*>(prop_pool + 0x08);
        const uint32_t pool_max   = *reinterpret_cast<const uint32_t*>(prop_pool + 0x0C);
        const uint32_t* pool_fl   = *reinterpret_cast<const uint32_t* const*>(prop_pool + 0x28);
        const uint32_t pool_used  = *reinterpret_cast<const uint32_t*>(prop_pool + 0x30);
        if (!pool_base || !pool_fl || pool_str == 0u || pool_max == 0u || pool_used == 0u) return 0;

        auto resolve_obj_pool_handle = [&](uint32_t ph, uint8_t*& out_ent, uint8_t*& out_sub) -> bool {
            out_ent = nullptr;
            out_sub = nullptr;
            const uint32_t idx = ph & 0x1FFFFu;
            if (idx == 0x1FFFFu || idx >= pool_max) return false;
            const uint32_t sfl = pool_fl[idx];
            // Mask BOTH sides with 0x07FE0000u so upper tag bits 27..31 never false-reject a valid CObjectPool handle!
            if ((sfl & pool_used) != pool_used || (sfl & 0x07FE0000u) != (ph & 0x07FE0000u)) return false;
            out_ent = pool_base + static_cast<size_t>(idx) * pool_str;
            if (api.get_prop_obj_comp) {
                uint8_t* pc8 = api.get_prop_obj_comp(*reinterpret_cast<const uint32_t*>(out_ent + 0x9C));
                if (pc8) out_sub = *reinterpret_cast<uint8_t* const*>(pc8 + 0x18);
            }
            return true;
        };

        // 1) Direct CTaskMobilePhone prop lookup (verified at 0x03070C4A..0x03070DC6):
        //    [ptask + 0x138] is an array of [ptask + 0x140] handles into the task-prop pool [game_base + 0x0AB83D70],
        //    and each live entry `r13` holds the spawned g_ObjectPool phone CObject handle at [r13 + 0x15C]!
        uint8_t* ptask = nullptr;
        if (api.find_ped_phone_task && ecs != 0u) {
            ptask = api.find_ped_phone_task(ecs, 0u, 0u);
        } else if (api.get_mobile_phone_task) {
            ptask = api.get_mobile_phone_task(cped);
        }
        if (ptask && reinterpret_cast<uintptr_t>(ptask) >= 0x10000ull) {
            const uint16_t n_sub = *reinterpret_cast<const uint16_t*>(ptask + 0x140);
            const uint32_t* sub_arr = *reinterpret_cast<const uint32_t* const*>(ptask + 0x138);
            const uint8_t* sub_pool = *reinterpret_cast<const uint8_t* const*>(game_base + 0x0AB83D70ull);
            if (n_sub > 0u && n_sub <= 16u && sub_arr && reinterpret_cast<uintptr_t>(sub_arr) >= 0x10000ull &&
                sub_pool && reinterpret_cast<uintptr_t>(sub_pool) >= 0x10000ull) {
                uint8_t* sp_base       = *reinterpret_cast<uint8_t* const*>(sub_pool + 0x00);
                const uint32_t sp_str  = *reinterpret_cast<const uint32_t*>(sub_pool + 0x08);
                const uint32_t sp_max  = *reinterpret_cast<const uint32_t*>(sub_pool + 0x0C);
                const uint32_t* sp_fl  = *reinterpret_cast<const uint32_t* const*>(sub_pool + 0x28);
                const uint32_t sp_used = *reinterpret_cast<const uint32_t*>(sub_pool + 0x30);
                if (sp_base && sp_fl && sp_str >= 0x180u && sp_str <= 0x4000u && sp_max > 0u && sp_used != 0u) {
                    for (uint16_t si = 0; si < n_sub; ++si) {
                        const uint32_t sh = sub_arr[si];
                        const uint32_t sidx = sh & 0x1FFFFu;
                        if (sidx == 0x1FFFFu || sidx >= sp_max) continue;
                        const uint32_t flv = sp_fl[sidx];
                        if ((flv & sp_used) != sp_used || ((sh ^ flv) > 0x1FFFFu)) continue;
                        const uint8_t* r13 = sp_base + static_cast<size_t>(sidx) * sp_str;
                        if (*reinterpret_cast<const uint32_t*>(r13 + 0x170) == 5u) continue;
                        const uint32_t ph15c = *reinterpret_cast<const uint32_t*>(r13 + 0x15C);
                        uint8_t* prop_ent = nullptr;
                        uint8_t* sub_cobj = nullptr;
                        if (resolve_obj_pool_handle(ph15c, prop_ent, sub_cobj)) {
                            if (out_phone_cobj) *out_phone_cobj = prop_ent;
                            if (out_alt_cobj)   *out_alt_cobj   = sub_cobj;
                            if (out_prop_world && api.sector_to_world) {
                                alignas(16) float w4[4]{};
                                api.sector_to_world(prop_ent + 0x70, w4);
                                if (std::isfinite(w4[0] + w4[1] + w4[2]) && (w4[0] != 0.0f || w4[1] != 0.0f || w4[2] != 0.0f)) {
                                    *out_prop_world = Vector3{w4[0], w4[1], w4[2]};
                                }
                            }
                            return 1;
                        }
                    }
                }
            }
        }

        // 2) CPedInventory + CPedPhoneObjectComponent ([pcomp + 0x164]):
        if (api.get_ped_inv && api.get_inv_slot && api.get_slot_obj_cnt && api.get_slot_obj_at && api.get_phone_obj_comp) {
            void* inv = api.get_ped_inv(ecs);
            if (inv) {
                for (uint32_t sidx = 0; sidx < 8u; ++sidx) {
                    uint8_t* slot = api.get_inv_slot(inv, sidx);
                    if (!slot) continue;
                    uint8_t* item_info = *reinterpret_cast<uint8_t* const*>(slot + 0x1250);
                    if (!item_info || *reinterpret_cast<const uint32_t*>(item_info + 0x480) != 0x0Du) continue;
                    const int n = api.get_slot_obj_cnt(slot + 0x20);
                    if (n <= 0 || n > 16) continue;
                    for (int i = 0; i < n; ++i) {
                        uint8_t* inv_item = api.get_slot_obj_at(slot + 0x20, i);
                        if (!inv_item) continue;
                        uint8_t* pcomp = api.get_phone_obj_comp(*reinterpret_cast<const uint32_t*>(inv_item + 0x9C));
                        if (!pcomp) continue;
                        const uint32_t ph164 = *reinterpret_cast<const uint32_t*>(pcomp + 0x164);
                        uint8_t* prop_ent = nullptr;
                        uint8_t* sub_cobj = nullptr;
                        if (!resolve_obj_pool_handle(ph164, prop_ent, sub_cobj)) continue;
                        if (out_phone_cobj) *out_phone_cobj = prop_ent;
                        if (out_alt_cobj)   *out_alt_cobj   = sub_cobj;
                        if (out_prop_world && api.sector_to_world) {
                            alignas(16) float w4[4]{};
                            api.sector_to_world(prop_ent + 0x70, w4);
                            if (std::isfinite(w4[0] + w4[1] + w4[2]) && (w4[0] != 0.0f || w4[1] != 0.0f || w4[2] != 0.0f)) {
                                *out_prop_world = Vector3{w4[0], w4[1], w4[2]};
                            }
                        }
                        return (pcomp[0x144] != 0) ? 2 : 1;
                    }
                }
            }
        }
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool is_mobile_phone_object_seh(uintptr_t game_base, const Entity& obj, const uint8_t* exact_cobj_a, const uint8_t* exact_cobj_b = nullptr) {
    const auto& api = adapter::api();
    if (!game_base || !obj.valid() || !api.resolve_entity) return false;
    __try {
        const uint64_t raw[2] = {obj.a, obj.b};
        uint8_t* cobj = api.resolve_entity(raw);
        if (!cobj) return false;
        if ((exact_cobj_a && cobj == exact_cobj_a) || (exact_cobj_b && cobj == exact_cobj_b)) return true;
        if (try_entity_has_tag_seh(api, cobj, 0x515F8E76u)) {
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool c_entity_to_script_guid_seh(uint8_t* c_ent, Entity& out_ent);

// Finds which hand holds the ped's ACTUAL phone prop: 1 = right, 2 = left, 0 = no attached phone found.
// Also sets *out_two_handed = true when both hands are gripping the phone (e.g. two-handed texting/filming)!
int detect_phone_hand(uintptr_t game_base, Entity ped, Vector3* out_pos = nullptr, Entity* out_obj = nullptr,
                      bool* out_two_handed = nullptr, bool allow_flat_prop_fallback = false) {
    if (out_two_handed) *out_two_handed = false;
    if (!game_base || !ped.valid() || ENTITY::DOES_ENTITY_EXIST(ped) == FALSE) return 0;
    uint8_t* equipped_phone_a = nullptr;
    uint8_t* equipped_phone_b = nullptr;
    Vector3 equipped_world{};
    const int inv_hand = get_ped_equipped_phone_hand_seh(game_base, ped, &equipped_phone_a, &equipped_world, &equipped_phone_b);
    auto hand_world = [&](uint32_t h1, uint32_t h2, Vector3& out) -> bool {
        const uint32_t hs[2] = {h1, h2};
        Vector3 loc{};
        if (!get_ped_bone_local_offset_seh(game_base, ped, hs, 2, loc, nullptr)) return false;
        out = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(ped, loc);
        return std::isfinite(out.x + out.y + out.z);
    };
    Vector3 rh{}, lh{};
    const bool have_r = hand_world(static_cast<uint32_t>(kBonePhRHand), static_cast<uint32_t>(kBoneSkelRHand), rh);
    const bool have_l = hand_world(kBonePhLHand, kBoneSkelLHand, lh);
    if (!have_r && !have_l) return (out_obj != nullptr) ? 0 : inv_hand;
    if (!out_pos && !out_obj && !out_two_handed && inv_hand != 0) return inv_hand;

    // Gate flat-smartphone dimension fallback on active phone task OR previously confirmed phone draw on this ped
    // (so a cop transitioning into dispatch/combat speech while STILL holding the phone prop to her ear never loses vis=1!).
    const bool running_phone_task = allow_flat_prop_fallback ||
                                    (PED::IS_PED_RUNNING_MOBILE_PHONE_TASK(ped, TRUE) != FALSE);
    const Vector3 pc = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
    const int iset = ITEMSET::CREATE_ITEMSET(TRUE);
    if (iset == 0 || ITEMSET::IS_ITEMSET_VALID(iset) == FALSE) {
        if (out_obj != nullptr) return 0;
        if (inv_hand != 0 && out_pos) *out_pos = (inv_hand == 2 && have_l) ? lh : (have_r ? rh : pc);
        return inv_hand;
    }
    (void)ENTITY::_GET_ENTITIES_NEAR_POINT(pc, 1.8f, iset, 3);
    const int sz = ITEMSET::GET_ITEMSET_SIZE(iset);
    int best_side = 0;
    float best_d2 = 0.55f * 0.55f;
    Vector3 best_p{};
    Entity best_obj{};
    for (int i = 0; i < sz && i < 128; ++i) {
        const int item = ITEMSET::GET_INDEXED_ITEM_IN_ITEMSET(i, iset);
        if (!item) continue;
        Entity obj = MISC::_GET_OBJECT_FROM_INDEXED_ITEM(item);
        if (!obj.valid()) obj = MISC::_GET_ENTITY_FROM_ITEM(item);
        if (!obj.valid() || ENTITY::DOES_ENTITY_EXIST(obj) == FALSE || ENTITY::IS_ENTITY_AN_OBJECT(obj) == FALSE) continue;
        if (ENTITY::IS_ENTITY_ATTACHED_TO_ENTITY(obj, ped) == FALSE) continue;
        bool is_phone_prop = is_mobile_phone_object_seh(game_base, obj, equipped_phone_a, equipped_phone_b);
        if (!is_phone_prop && running_phone_task) {
            const uint64_t mkey = adapter::natives::get_entity_model_key(obj);
            float sx = 0.0f, sy = 0.0f, szd = 0.0f, min_z = 0.0f;
            if (mkey != 0 && get_model_size_64(mkey, sx, sy, szd, min_z)) {
                const float max_ext = (std::max)(sx, (std::max)(sy, szd));
                const float min_ext = (std::min)(sx, (std::min)(sy, szd));
                if (max_ext >= 0.07f && max_ext <= 0.25f && min_ext <= 0.06f) {
                    is_phone_prop = true;
                }
            }
        }
        if (!is_phone_prop) continue;
        const Vector3 op = ENTITY::GET_ENTITY_COORDS(obj, TRUE);
        if (have_r) {
            const float dx = op.x - rh.x, dy = op.y - rh.y, dz = op.z - rh.z;
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < best_d2) { best_d2 = d2; best_side = 1; best_p = op; best_obj = obj; }
        }
        if (have_l) {
            const float dx = op.x - lh.x, dy = op.y - lh.y, dz = op.z - lh.z;
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < best_d2) { best_d2 = d2; best_side = 2; best_p = op; best_obj = obj; }
        }
    }
    ITEMSET::DESTROY_ITEMSET(iset);
    if (best_side == 0 && inv_hand != 0) {
        uint8_t* cands_eq[2] = {equipped_phone_a, equipped_phone_b};
        for (uint8_t* ceq : cands_eq) {
            if (!ceq) continue;
            Entity eq_ent{};
            if (c_entity_to_script_guid_seh(ceq, eq_ent) && eq_ent.valid() &&
                ENTITY::DOES_ENTITY_EXIST(eq_ent) != FALSE) {
                best_side = inv_hand;
                best_p = (equipped_world.x != 0.0f || equipped_world.y != 0.0f || equipped_world.z != 0.0f)
                    ? equipped_world
                    : ENTITY::GET_ENTITY_COORDS(eq_ent, TRUE);
                best_obj = eq_ent;
                break;
            }
        }
    }
    if (out_obj == nullptr && best_side == 0 && inv_hand != 0) {
        best_side = inv_hand;
        best_p = (inv_hand == 2 && have_l) ? lh : (have_r ? rh : pc);
    }
    if (best_side != 0 && have_r && have_l && (best_p.x != 0.0f || best_p.y != 0.0f || best_p.z != 0.0f)) {
        const float rdx = best_p.x - rh.x, rdy = best_p.y - rh.y, rdz = best_p.z - rh.z;
        const float ldx = best_p.x - lh.x, ldy = best_p.y - lh.y, ldz = best_p.z - lh.z;
        const float rd2 = rdx * rdx + rdy * rdy + rdz * rdz;
        const float ld2 = ldx * ldx + ldy * ldy + ldz * ldz;
        best_side = (ld2 < rd2) ? 2 : 1;
        const float hdx = rh.x - lh.x, hdy = rh.y - lh.y, hdz = rh.z - lh.z;
        if (out_two_handed && rd2 <= (0.23f * 0.23f) && ld2 <= (0.23f * 0.23f) &&
            (hdx * hdx + hdy * hdy + hdz * hdz) <= (0.28f * 0.28f)) {
            *out_two_handed = true;
        }
    }
    if (best_side != 0 && out_pos) *out_pos = best_p;
    if (best_side != 0 && best_obj.valid() && out_obj) *out_obj = best_obj;
    return best_side;
}

Vector3 get_ped_left_hand_pos(Entity ped, const Vector3& fallback_pos) {
    const uintptr_t game_base = adapter::game_base_addr();
    const uint32_t hs[2] = {kBonePhLHand, kBoneSkelLHand};
    Vector3 loc{};
    if (get_ped_bone_local_offset_seh(game_base, ped, hs, 2, loc, nullptr)) {
        const Vector3 w = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(ped, loc);
        if (std::isfinite(w.x + w.y + w.z) && (w.x != 0.0f || w.y != 0.0f || w.z != 0.0f)) return w;
    }
    return fallback_pos;
}

Vector3 get_ped_head_pos(Entity ped, const Vector3& fallback_pos) {
    const uintptr_t game_base = adapter::game_base_addr();
    static constexpr uint32_t kHeadBones[] = {
        static_cast<uint32_t>(kBoneSkelHead),
        static_cast<uint32_t>(kBoneSkelSpine3),
    };
    Vector3 loc{};
    if (get_ped_bone_local_offset_seh(game_base, ped, kHeadBones, 2, loc, nullptr)) {
        const Vector3 w = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(ped, loc);
        if (std::isfinite(w.x + w.y + w.z) && (w.x != 0.0f || w.y != 0.0f || w.z != 0.0f)) return w;
    }
    const Vector3 pc = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
    if (std::isfinite(pc.x + pc.y + pc.z) && (pc.x != 0.0f || pc.y != 0.0f || pc.z != 0.0f)) {
        return Vector3{pc.x, pc.y, pc.z + 0.68f};
    }
    return fallback_pos;
}

Vector3 get_ped_leg_pos(Entity ped, bool left_leg, const Vector3& fallback_pos) {
    const uintptr_t game_base = adapter::game_base_addr();
    const uint32_t leg_bones[3] = {
        left_leg ? kBoneSkelLThigh : kBoneSkelRThigh,
        left_leg ? kBoneSkelLCalf  : kBoneSkelRCalf,
        kBoneSkelPelvis,
    };
    Vector3 loc{};
    if (get_ped_bone_local_offset_seh(game_base, ped, leg_bones, 3, loc, nullptr)) {
        const Vector3 w = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(ped, loc);
        if (std::isfinite(w.x + w.y + w.z) && (w.x != 0.0f || w.y != 0.0f || w.z != 0.0f)) return w;
    }
    const Vector3 pc = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
    if (std::isfinite(pc.x + pc.y + pc.z) && (pc.x != 0.0f || pc.y != 0.0f || pc.z != 0.0f)) {
        return Vector3{pc.x, pc.y, pc.z - 0.30f};
    }
    return fallback_pos;
}

bool is_ped_seated_scen_task_seh(uintptr_t game_base, const Entity& ped) {
    const auto& api = adapter::api();
    if (!game_base || !ped.valid() || !api.resolve_entity || !api.get_ped_scen_task || !api.is_seated_scen_task) {
        return false;
    }
    __try {
        const uint64_t raw[2] = {ped.a, ped.b};
        uint8_t* cped = api.resolve_entity(raw);
        if (!cped) return false;
        const uint32_t ecs = *reinterpret_cast<const uint32_t*>(cped + 0x9C);
        if (ecs == 0u) return false;
        // Exact check from TASK_USE_MOBILE_PHONE (0x04C2245D..0x04C2248C):
        // when CTaskUseScenario (0x162) is active and 0x052FEC40([task+0xD0], [task+0x1E0], 0) == 0,
        // The game keeps the ped in their scenario/seat and runs the in-seat subtask 0x044ED2D0 instead of clearing tasks!
        uint8_t* task_162 = api.get_ped_scen_task(ecs, 0u, -1);
        if (!task_162 || reinterpret_cast<uintptr_t>(task_162) < 0x10000ull) return false;
        const uint32_t d0 = *reinterpret_cast<const uint32_t*>(task_162 + 0xD0);
        const void* info_1e0 = *reinterpret_cast<const void* const*>(task_162 + 0x1E0);
        return api.is_seated_scen_task(d0, info_1e0, 0u) == 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_ped_seated_or_in_booth(uintptr_t game_base, Entity ped) {
    if (!ped.valid() || ENTITY::DOES_ENTITY_EXIST(ped) == FALSE) return false;
    if (PED::IS_PED_IN_ANY_VEHICLE(ped, TRUE, FALSE, FALSE) != FALSE) return true;
    if (PED::IS_PED_USING_ANY_SCENARIO(ped, FALSE) != FALSE && is_ped_seated_scen_task_seh(game_base, ped)) {
        return true;
    }
    // Never classify walking, running, sprinting, or fleeing street peds as seated (a lifted stride foot or slope
    // previously shrank pelvis-to-lfoot Z delta below 0.67m and false-positived `seated=1` on outdoor peds!).
    if (TASK::IS_PED_WALKING(ped) != FALSE || TASK::IS_PED_RUNNING(ped) != FALSE ||
        TASK::IS_PED_SPRINTING(ped) != FALSE || PED::IS_PED_FLEEING(ped) != FALSE ||
        ENTITY::GET_ENTITY_SPEED(ped) > 0.22f) {
        return false;
    }
    // Stationary custom-anim diner booth / club couch check: require BOTH feet planted low AND thighs horizontal (pelvis ~ knee Z)!
    static constexpr uint32_t kPelvisArr[] = {kBoneSkelPelvis};
    static constexpr uint32_t kHeadArr[]   = {static_cast<uint32_t>(kBoneSkelHead)};
    static constexpr uint32_t kLFootArr[]  = {kBoneSkelLFoot};
    static constexpr uint32_t kRFootArr[]  = {kBoneSkelRFoot};
    static constexpr uint32_t kCalfArr[]   = {kBoneSkelLCalf, kBoneSkelRCalf};
    Vector3 ploc{}, hloc{}, lfloc{}, rfloc{}, kloc{};
    const bool have_p  = get_ped_bone_local_offset_seh(game_base, ped, kPelvisArr, 1, ploc,  nullptr);
    const bool have_h  = get_ped_bone_local_offset_seh(game_base, ped, kHeadArr,   1, hloc,  nullptr);
    const bool have_lf = get_ped_bone_local_offset_seh(game_base, ped, kLFootArr,  1, lfloc, nullptr);
    const bool have_rf = get_ped_bone_local_offset_seh(game_base, ped, kRFootArr,  1, rfloc, nullptr);
    const bool have_k  = get_ped_bone_local_offset_seh(game_base, ped, kCalfArr,   2, kloc,  nullptr);
    if (have_p && have_h && have_k && (have_lf || have_rf)) {
        const Vector3 pw = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(ped, ploc);
        const Vector3 hw = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(ped, hloc);
        const Vector3 kw = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(ped, kloc);
        float min_fz = 1e9f;
        if (have_lf) {
            const Vector3 lfw = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(ped, lfloc);
            if (std::isfinite(lfw.z)) min_fz = (std::min)(min_fz, lfw.z);
        }
        if (have_rf) {
            const Vector3 rfw = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(ped, rfloc);
            if (std::isfinite(rfw.z)) min_fz = (std::min)(min_fz, rfw.z);
        }
        if (min_fz < 1e8f && std::isfinite(pw.z + hw.z + kw.z)) {
            const float pf_dz = pw.z - min_fz;
            const float hf_dz = hw.z - min_fz;
            const float hp_dz = hw.z - pw.z;
            const float pk_dz = std::fabs(pw.z - kw.z);
            // Laying down / reclining / sunbathing on beach towel, lounger, or bed (torso horizontal: head-to-pelvis Z < 0.44m)
            if (hp_dz < 0.44f) {
                return true;
            }
            // Seated on chair, bench, booth, barstool, or ledge (pelvis lowered + thighs near-horizontal)
            if (pf_dz > 0.14f && pf_dz < 0.66f && hf_dz > 0.48f && hf_dz < 1.32f && pk_dz <= 0.24f) {
                return true;
            }
        }
    }
    return false;
}

static constexpr uint8_t kPhoneModeTextHand = 1u;
// Binary-verified the game ear phone-call + native phone conversation mode (0x013E655D, 0x018FD6E5, 0x013E6AC4):
// phone_mode == 0 skips 0x011C3040 phone-conversation setup, whereas phone_mode == 2 sets [data+0x5A6]|=0x20,
// selects ear-call presets ([preset+0x290]==2 in 0x0093E180), raises the phone to the ped's ear, and triggers
// native phone conversation speech via 0x013E6AC0 -> 0x013E6B00!
static constexpr uint8_t kPhoneModeCallEar  = 2u;

uint8_t* get_ped_live_phone_task_seh(const adapter::Api& api, uint8_t* cped);

const uint8_t* lookup_phone_preset_ptr_seh(const adapter::Api& api, uint32_t preset_hash) {
    if (preset_hash == 0u || !api.p_phone_item_cnt || !api.p_phone_item_tab) return nullptr;
    __try {
        const uint16_t cnt = *api.p_phone_item_cnt;
        const uint8_t* tab = reinterpret_cast<const uint8_t*>(*api.p_phone_item_tab);
        if (!tab || reinterpret_cast<uintptr_t>(tab) < 0x10000ull || cnt == 0u || cnt > 4096u) return nullptr;
        size_t lo = 0, hi = static_cast<size_t>(cnt);
        while (lo < hi) {
            const size_t mid = lo + ((hi - lo) >> 1);
            const uint32_t mh = *reinterpret_cast<const uint32_t*>(tab + mid * 16ull);
            if (mh < preset_hash) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= cnt || *reinterpret_cast<const uint32_t*>(tab + lo * 16ull) != preset_hash) return nullptr;
        const uint8_t* p = *reinterpret_cast<const uint8_t* const*>(tab + lo * 16ull + 8ull);
        return (p && reinterpret_cast<uintptr_t>(p) >= 0x10000ull &&
                reinterpret_cast<uintptr_t>(p) < 0x00007FFFFFFFFFFFull) ? p : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool play_ped_natural_phone_chatter_seh(uintptr_t game_base, Entity ped, Entity player_ped,
                                        uint32_t scen_hash = 0u, bool is_followup = false) {
    if (!game_base || !ped.valid() || ENTITY::DOES_ENTITY_EXIST(ped) == FALSE || ENTITY::IS_ENTITY_DEAD(ped) != FALSE) {
        return false;
    }
    unmute_ped_vocal_audio(ped);
    if (AUDIO::IS_ANY_SPEECH_PLAYING(ped) != FALSE) {
        if (g_log && !is_followup) {
            g_log("ihack: ped 0x%llX native CTaskMobilePhone phone-call conversation speech active",
                  (unsigned long long)ped.b);
        }
        return true;
    }
    const auto& api = adapter::api();
    uint32_t cand_ctx[20]{};
    size_t n_ctx = 0u;
    auto push_ctx = [&](uint32_t h) {
        if (h == 0u || h == 0xFFFFFFFFu || h == 0x1FFFFu) return;
        for (size_t i = 0; i < n_ctx; ++i) {
            if (cand_ctx[i] == h) return;
        }
        if (n_ctx < 20u) cand_ctx[n_ctx++] = h;
    };

    __try {
        uint8_t* cped = nullptr;
        if (api.resolve_entity) {
            const uint64_t raw[2] = {ped.a, ped.b};
            cped = api.resolve_entity(raw);
        }
        if (cped && api.get_speech_comp_1e) {
            const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(cped + 0x9Cull);
            if (ecs_id != 0u) {
                if (uint8_t* sc1e = api.get_speech_comp_1e(ecs_id)) {
                    if (reinterpret_cast<uintptr_t>(sc1e) >= 0x10000ull) {
                        sc1e[0x11] &= static_cast<uint8_t>(~0x20u);
                    }
                }
            }
        }
        // 1) Query the game's own PickScenarioSpeech (0x05426B00 -> [0x0AB72EE8] phone-conversation speech table)
        //    on the pedestrian's active CTaskMobilePhone ear-call preset (e.g. 0xC3EB12B7)!
        if (cped && api.pick_scen_speech) {
            const uint8_t* presets[3]{};
            size_t np = 0u;
            if (uint8_t* ptask = get_ped_live_phone_task_seh(api, cped)) {
                const uint8_t* p3f0 = *reinterpret_cast<const uint8_t* const*>(ptask + 0x3F0ull);
                const uint8_t* p018 = *reinterpret_cast<const uint8_t* const*>(ptask + 0x18ull);
                if (p3f0 && reinterpret_cast<uintptr_t>(p3f0) >= 0x10000ull &&
                    reinterpret_cast<uintptr_t>(p3f0) < 0x00007FFFFFFFFFFFull) {
                    presets[np++] = p3f0;
                }
                if (p018 && p018 != p3f0 && reinterpret_cast<uintptr_t>(p018) >= 0x10000ull &&
                    reinterpret_cast<uintptr_t>(p018) < 0x00007FFFFFFFFFFFull) {
                    presets[np++] = p018;
                }
            }
            if (const uint8_t* ps = lookup_phone_preset_ptr_seh(api, scen_hash ? scen_hash : 0xC3EB12B7u)) {
                bool dup = false;
                for (size_t k = 0; k < np; ++k) if (presets[k] == ps) dup = true;
                if (!dup && np < 3u) presets[np++] = ps;
            }
            if (scen_hash != 0u && scen_hash != 0xC3EB12B7u && np < 3u) {
                if (const uint8_t* pdef = lookup_phone_preset_ptr_seh(api, 0xC3EB12B7u)) {
                    presets[np++] = pdef;
                }
            }
            const uint8_t first_start_flag  = is_followup ? 0u : 1u;
            const uint8_t second_start_flag = is_followup ? 1u : 0u;
            const uint8_t flags[2] = {first_start_flag, second_start_flag};
            for (size_t pi = 0; pi < np; ++pi) {
                for (uint8_t flg : flags) {
                    alignas(16) uint8_t out32[32]{};
                    if (api.init_scen_speech_out) {
                        api.init_scen_speech_out(out32);
                    } else {
                        out32[0x15] = 1u;
                    }
                    out32[0x14] = flg; // 1 = phone call answer/greeting, 0 = ongoing phone conversation line
                    api.pick_scen_speech(presets[pi], nullptr, cped, out32);
                    push_ctx(*reinterpret_cast<const uint32_t*>(out32 + 0x00));
                    push_ctx(*reinterpret_cast<const uint32_t*>(out32 + 0x08));
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }

    // 2) Binary-verified the game CTaskChat ambient NPC conversational speech_context_hash fallbacks (0x02D46FD1..0x02D50CE8):
    static constexpr uint32_t kGameConversationalHashes[6] = {
        0x57EEDFA2u, // CTaskChat conversation opener (0x02D4BF8D)
        0x0E395E82u, // CTaskChat conversation reply (0x02D4BF6E)
        0x11A91337u, // Ambient NPC chat line (0x02D48A40)
        0xC97A910Bu, // Ambient NPC casual chatter (0x02D50CE8)
        0x923DBC2Bu, // Ambient NPC greeting/chat (0x02D47293)
        0x8DF15F8Fu, // Ambient NPC chat response (0x02D46FD1)
    };
    const size_t rot = (static_cast<size_t>(ped.b ^ (ped.b >> 17)) + (is_followup ? 3u : 0u)) % 6u;
    for (size_t i = 0; i < 6u; ++i) {
        push_ctx(kGameConversationalHashes[(rot + i) % 6u]);
    }

    // Binary-verified the game audSpeechParams hashes passed to 0x02A9E610 (0x0413940E, 0x05BB08ED):
    static constexpr uint32_t kGameSpeechParamHashes[4] = {
        0xF85DD899u, // joaat("SPEECH_PARAMS_FORCE")
        0x3CA9FB81u, // joaat("SPEECH_PARAMS_STANDARD")
        0xD0E7EAE7u, // The game ambient speech param preset
        0u,          // default audSpeechParams
    };

    __try {
        for (size_t ci = 0; ci < n_ctx; ++ci) {
            const uint32_t speech_h = cand_ctx[ci];
            for (int with_listener = 0; with_listener < 2; ++with_listener) {
                if (with_listener == 1 && !player_ped.valid()) continue;
                for (uint32_t param_h : kGameSpeechParamHashes) {
                    alignas(16) uint8_t params[0x90]{};
                    *reinterpret_cast<uint32_t*>(params + 0x10) = speech_h;
                    *reinterpret_cast<uint32_t*>(params + 0x1C) = param_h;
                    *reinterpret_cast<uint32_t*>(params + 0x24) = 1u;
                    *reinterpret_cast<uint32_t*>(params + 0x28) = 1u;
                    if (with_listener == 1) {
                        *reinterpret_cast<uint64_t*>(params + 0x2C) = player_ped.a;
                        *reinterpret_cast<uint64_t*>(params + 0x34) = player_ped.b;
                    }
                    if (AUDIO::PLAY_PED_AMBIENT_SPEECH_NATIVE(ped, reinterpret_cast<Any>(params)) != FALSE) {
                        if (g_log) {
                            g_log("ihack: ped 0x%llX speaking the game phone conversation (ctx=0x%08X param=0x%08X cand=%zu/%zu followup=%d)",
                                  (unsigned long long)ped.b, speech_h, param_h, ci + 1u, n_ctx, is_followup ? 1 : 0);
                        }
                        return true;
                    }
                }
            }
        }
        if (g_log && !is_followup) {
            g_log("ihack: ped 0x%llX speech bank rejected %zu phone/chat contexts (first=0x%08X)",
                  (unsigned long long)ped.b, n_ctx, n_ctx > 0 ? cand_ctx[0] : 0u);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

// True ONLY when an actual 3D phone prop ([r13 + 0x15C], [pcomp + 0x164], or active-phone-task flat smartphone CObject)
// is spawned and drawn in the ped's hand (returns false while pocketed or when holding cigarettes/drinks/bags!).
bool ped_holds_visible_phone(uintptr_t game_base, Entity ped, int* out_hand, Vector3* out_pos = nullptr,
                             Entity* out_obj = nullptr, bool* out_two_handed = nullptr,
                             bool allow_flat_prop_fallback = false) {
    if (out_hand) *out_hand = 0;
    if (out_obj) *out_obj = Entity{};
    if (out_two_handed) *out_two_handed = false;
    uint8_t* prop_ent = nullptr;
    uint8_t* alt_cobj = nullptr;
    Vector3 prop_w{};
    const int eq_h = get_ped_equipped_phone_hand_seh(game_base, ped, &prop_ent, &prop_w, &alt_cobj);
    if (eq_h != 0 && prop_ent != nullptr) {
        Entity pobj{};
        uint8_t* cands[2] = {prop_ent, alt_cobj};
        for (uint8_t* ce : cands) {
            if (!ce) continue;
            Entity tmp{};
            if (c_entity_to_script_guid_seh(ce, tmp) && tmp.valid() && ENTITY::DOES_ENTITY_EXIST(tmp) != FALSE) {
                pobj = tmp;
                break;
            }
        }
        const Vector3 ped_c = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
        const Vector3 rh = get_ped_phone_hand_pos(ped, ped_c);
        const Vector3 lh = get_ped_left_hand_pos(ped, ped_c);
        int resolved_h = eq_h;
        Vector3 hand_p = (eq_h == 2) ? lh : rh;
        if (prop_w.x == 0.0f && prop_w.y == 0.0f && prop_w.z == 0.0f && pobj.valid()) {
            prop_w = ENTITY::GET_ENTITY_COORDS(pobj, TRUE);
        }
        if (prop_w.x != 0.0f || prop_w.y != 0.0f || prop_w.z != 0.0f) {
            const float rdx = prop_w.x - rh.x, rdy = prop_w.y - rh.y, rdz = prop_w.z - rh.z;
            const float ldx = prop_w.x - lh.x, ldy = prop_w.y - lh.y, ldz = prop_w.z - lh.z;
            const float rd2 = rdx * rdx + rdy * rdy + rdz * rdz;
            const float ld2 = ldx * ldx + ldy * ldy + ldz * ldz;
            resolved_h = (ld2 < rd2) ? 2 : 1;
            const Vector3 near_h = (resolved_h == 2) ? lh : rh;
            if ((std::min)(rd2, ld2) <= (0.65f * 0.65f)) {
                hand_p = prop_w;
            } else {
                hand_p = near_h;
            }
            const float hdx = rh.x - lh.x, hdy = rh.y - lh.y, hdz = rh.z - lh.z;
            if (out_two_handed && rd2 <= (0.23f * 0.23f) && ld2 <= (0.23f * 0.23f) &&
                (hdx * hdx + hdy * hdy + hdz * hdz) <= (0.28f * 0.28f)) {
                *out_two_handed = true;
            }
        }
        if (out_hand) *out_hand = resolved_h;
        if (out_pos) *out_pos = hand_p;
        if (out_obj && pobj.valid()) *out_obj = pobj;
        return true;
    }
    Vector3 pos{};
    Entity obj{};
    bool two_h = false;
    const int h = detect_phone_hand(game_base, ped, &pos, &obj, &two_h, allow_flat_prop_fallback);
    if (h == 0 || !obj.valid() || ENTITY::DOES_ENTITY_EXIST(obj) == FALSE) return false;
    if (ENTITY::IS_ENTITY_ATTACHED_TO_ENTITY(obj, ped) == FALSE) return false;
    if (ENTITY::IS_ENTITY_VISIBLE(obj) == FALSE) return false;
    if (out_hand) *out_hand = h;
    if (out_pos) *out_pos = pos;
    if (out_obj) *out_obj = obj;
    if (out_two_handed) *out_two_handed = two_h;
    return true;
}

bool c_entity_to_script_guid_seh(uint8_t* c_ent, Entity& out_ent) {
    out_ent = Entity{};
    if (!c_ent || !has_script_guid_headroom_seh(128u)) return false;
    const auto& api_g = adapter::api();
    if (!api_g.entity_to_guid) return false;
    __try {
        alignas(16) uint64_t raw_g[2]{0, 0};
        api_g.entity_to_guid(c_ent, raw_g, 2u);
        out_ent.a = raw_g[0];
        out_ent.b = raw_g[1];
        return out_ent.valid();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_ent = Entity{};
        return false;
    }
}

// Forces any newly-spawned inventory phone CObject ([pcomp + 0x164] != 0x1FFFF) on `ped` to become visible immediately!
bool reveal_equipped_phone_prop(uintptr_t game_base, Entity ped, int* out_hand = nullptr) {
    if (out_hand) *out_hand = 0;
    uint8_t* prop_ent = nullptr;
    uint8_t* alt_cobj = nullptr;
    const int inv_h = get_ped_equipped_phone_hand_seh(game_base, ped, &prop_ent, nullptr, &alt_cobj);
    if (inv_h == 0 || !prop_ent) return false;
    if (out_hand) *out_hand = inv_h;
    uint8_t* cands[2] = {prop_ent, alt_cobj};
    for (uint8_t* ce : cands) {
        if (!ce) continue;
        Entity pobj{};
        if (c_entity_to_script_guid_seh(ce, pobj) && pobj.valid() && ENTITY::DOES_ENTITY_EXIST(pobj) != FALSE) {
            if (ENTITY::IS_ENTITY_VISIBLE(pobj) == FALSE) {
                ENTITY::SET_ENTITY_VISIBLE(pobj, TRUE);
            }
            return true;
        }
    }
    return true;
}

// Binary-verified ear-call preset lookup across [0x0AB72EB8] (count word[0x0AB72EC0], 0x0093E2B8..0x0093E45A):
// ChoosePhonePreset(cped, 0) defaults to texting preset 0x3E329E3E; scanning for mobile-phone presets carrying
// ear-call tag 0x543652CE (0x018FD6DB -> 0x01146370, mode 7 at 0x024B9B5B) and scoring compatibility via 0x018FD8F0
// guarantees every standing CALL_HEAD ped receives a genuine raise-phone-to-ear call animation!
bool preset_hash_has_ear_tag_seh(const adapter::Api& api, uint32_t preset_hash) {
    if (preset_hash == 0u || !api.p_phone_item_cnt || !api.p_phone_item_tab || !api.has_phone_preset_tag) return false;
    __try {
        const uint16_t cnt = *api.p_phone_item_cnt;
        const uint8_t* tab = reinterpret_cast<const uint8_t*>(*api.p_phone_item_tab);
        if (!tab || reinterpret_cast<uintptr_t>(tab) < 0x10000ull || cnt == 0u || cnt > 4096u) return false;
        size_t lo = 0, hi = static_cast<size_t>(cnt);
        while (lo < hi) {
            const size_t mid = lo + ((hi - lo) >> 1);
            const uint32_t mh = *reinterpret_cast<const uint32_t*>(tab + mid * 16ull);
            if (mh < preset_hash) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= cnt || *reinterpret_cast<const uint32_t*>(tab + lo * 16ull) != preset_hash) return false;
        const uint8_t* preset = *reinterpret_cast<const uint8_t* const*>(tab + lo * 16ull + 8ull);
        if (!preset || reinterpret_cast<uintptr_t>(preset) < 0x10000ull) return false;
        const uint32_t cond48 = *reinterpret_cast<const uint32_t*>(preset + 0x48ull);
        return api.has_phone_preset_tag(cond48, 0x543652CEu) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uint8_t* get_ped_live_phone_task_seh(const adapter::Api& api, uint8_t* cped) {
    if (!cped) return nullptr;
    __try {
        const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(cped + 0x9Cull);
        uint8_t* t = nullptr;
        if (api.find_ped_phone_task && ecs_id != 0u) {
            t = api.find_ped_phone_task(ecs_id, 0u, 0u);
        }
        if (!t && api.get_mobile_phone_task) {
            t = api.get_mobile_phone_task(cped);
        }
        if (t && reinterpret_cast<uintptr_t>(t) >= 0x10000ull) {
            // Exclude finishing/aborted CTaskMobilePhone instances ([t + 0xCA] & 0x10 = aiTaskFlags::HasFinished at 0x03070B7C)!
            if ((t[0xCA] & 0x10u) != 0u) return nullptr;
            return t;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

// Configures a newly-spawned incoming-call CTaskMobilePhone (0x162):
// - Sets [task + 0x530] |= 1ull to bypass the game's 0x03070FFD non-CPersChar ambient NPC abort check when sub_mode == 2!
// - Sets [task + 0x2E4] = sm_gameTime ([0x0ABBEF40]) + ring_delay_ms and [task + 0x2E8] = ring_delay_ms (verified at 0x05765432
//   & 0x03070BF0) so the ped's phone rings audibly before they reach into their pocket and answer it to their ear!
uint8_t* configure_incoming_call_phone_task_seh(const adapter::Api& api, uint8_t* cped, void* spawned_task, uint32_t ring_delay_ms) {
    if (!cped) return nullptr;
    __try {
        uint8_t* st = (spawned_task && reinterpret_cast<uintptr_t>(spawned_task) >= 0x10000ull &&
                       reinterpret_cast<uintptr_t>(spawned_task) < 0x00007FFFFFFFFFFFull)
            ? static_cast<uint8_t*>(spawned_task)
            : nullptr;
        uint8_t* lt = get_ped_live_phone_task_seh(api, cped);
        const uint32_t now_game_ms = (ring_delay_ms > 0u && api.p_game_time_ms) ? *api.p_game_time_ms : 0u;
        auto apply_one = [&](uint8_t* t) {
            if (!t || reinterpret_cast<uintptr_t>(t) < 0x10000ull) return;
            *reinterpret_cast<uint64_t*>(t + 0x530ull) |= 1ull;
            // Verified at 0x03075C30 (`test [rcx+0x519], 1`) & 0x03070B05 (`test [rsi+0x519], 0x10`) & 0x03070C17 (`test [rsi+0x2B8], 4`):
            // Clear OnInit movement-block bit ([t+0x2B8] & 4, set at 0x030738FB when ped is walking) and set bDisableAmbientAbort
            // ([t+0x519] |= 1) so walking pedestrians smoothly pull out & answer their ringing phone in stride after ring_delay_ms!
            t[0x519] = static_cast<uint8_t>((t[0x519] | 0x01u) & ~0x10u);
            t[0x2B8] &= static_cast<uint8_t>(~0x04u);
            if (ring_delay_ms > 0u && now_game_ms != 0u) {
                *reinterpret_cast<uint32_t*>(t + 0x2E4ull) = now_game_ms + ring_delay_ms;
                *reinterpret_cast<uint32_t*>(t + 0x2E8ull) = ring_delay_ms;
            }
        };
        if (st) apply_one(st);
        if (lt && lt != st) apply_one(lt);
        return st ? st : lt;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// Binary-verified per-ped ear-call preset validator & spawner (0x018D8D50 + 0x018D9770):
// 1) Collect all mobile-phone presets carrying ear-call tag 0x543652CE while excluding the game's non-answer tags
//    (0x5C538EA2 & 0xB0470036 at 0x03075D33..0x03075D51) and world-prop/payphone/seated bits (0x15 & 0x39 via 0x052FECB0).
//    Prioritize mobile upper-body presets (bit 0x1F -> GetPresetMoveType 0x01F7D470 == 2) so walking street peds never
//    hit the 0x0307180C -> 0x03072230 stationary-preset movement abort!
// 2) CRITICAL (0x018D5C10 + 0x018D9770 + 0x030714C5 + 0x018FD6E5):
//    - Pass sub_mode = 0x0Au (10 == 2 | 8) and [req + 0x52] = 0u!
//      (sub_mode == 2 or [req+0x52] == 1 sets [ctx+0xC8] = 1, which triggers 0x00F5C650 voice-bank rejection AND
//       0x018D65BD ScenarioPoint* != NULL rejection on street peds, plus 0x018D665F/0x018D6702 0/64 rejection!)
//      With sub_mode = 0x0Au and [req+0x52] = 0u:
//      * 0x018FD6E5 (`sub_mode & ~8 == 2`) + [req+0x5A]=0x0101u sets [scen+0x5A6] |= 0x21 (bPhoneToEar + non-abort)
//      * 0x018D6633 (`cmp [ctx+0xC0], 0xA`) unconditionally sets r12b = 1
//      * 0x018D6217 skips 0x00F5C650, 0x030714C5 keeps [ctx+0xC8] = 0 at runtime, and 0x03070FF4 skips CPersChar abort!
// 3) CRITICAL (0x057653ED + 0x018FE039): Keep [req+0x51] = 1u (matching the game's StartPedPhoneCall 0x057653ED!) so
//    CTaskMobilePhone attaches to CTaskTreeSecondary (+0x658, slot 0) where CTaskTreePrimary (+0x650) wander/ambient
//    tasks in slots 0..4 can NEVER override or preempt the phone-answer animation!
bool try_spawn_ear_call_preset_seh(const adapter::Api& api, uint8_t* cped, const uint64_t raw_guid[2],
                                   bool attach_secondary, bool force_replace_existing, bool ped_is_walking,
                                   uint32_t ring_delay_ms, uint32_t& out_chosen) {
    out_chosen = 0u;
    if (!cped || !raw_guid || !api.p_phone_item_cnt || !api.p_phone_item_tab ||
        !api.has_phone_preset_tag || !api.try_validate_spawn_phone ||
        (!api.init_phone_req_preset && !api.init_phone_req)) {
        return false;
    }
    __try {
        const uint16_t cnt = *api.p_phone_item_cnt;
        const uint8_t* tab = reinterpret_cast<const uint8_t*>(*api.p_phone_item_tab);
        if (!tab || reinterpret_cast<uintptr_t>(tab) < 0x10000ull || cnt == 0u || cnt > 4096u) return false;

        constexpr size_t kMaxEarCands = 64u;
        uint32_t cand_hashes[kMaxEarCands]{};
        int32_t  cand_costs[kMaxEarCands]{};
        size_t   n_cands = 0u;
        const uint32_t ped_salt = static_cast<uint32_t>(raw_guid[1] ^ (raw_guid[1] >> 32));

        for (uint16_t i = 0; i < cnt; ++i) {
            const uint32_t phash = *reinterpret_cast<const uint32_t*>(tab + static_cast<size_t>(i) * 16ull);
            const uint8_t* preset = *reinterpret_cast<const uint8_t* const*>(tab + static_cast<size_t>(i) * 16ull + 8ull);
            if (phash == 0u || phash == 0x753C5233u || phash == 0x5CCDA8FBu ||
                !preset || reinterpret_cast<uintptr_t>(preset) < 0x10000ull ||
                reinterpret_cast<uintptr_t>(preset) >= 0x00007FFFFFFFFFFFull) {
                continue;
            }
            const uint32_t cond48 = *reinterpret_cast<const uint32_t*>(preset + 0x48ull);
            // Match all 0x543652CE ear-call presets (NOTE: do NOT exclude 0x5C538EA2 / 0xB0470036 — at 0x03075D33 those tags
            // identify normal ambient ear-call presets and excluding them filtered out all 64/64 candidates!):
            if (api.has_phone_preset_tag(cond48, 0x543652CEu) == 0) continue;

            uint32_t mix = phash ^ (ped_salt * 0x9E3779B9u);
            mix ^= (mix >> 16);
            mix *= 0x85EBCA6Bu;
            int32_t cost = static_cast<int32_t>(mix & 0xFFu);
            if (api.has_scen_cond_bit) {
                if (api.has_scen_cond_bit(cond48, 0x15u) != 0) cost += 5000; // deprioritize world-prop/payphone presets
                if (api.has_scen_cond_bit(cond48, 0x39u) != 0) cost += 5000; // deprioritize seated-only presets on street peds
                if (api.has_scen_cond_bit(cond48, 0x1Fu) != 0) {
                    // Bit 0x1F -> GetPresetMoveType(0x01F7D470) == 2 (upper-body walk-and-talk safe; never aborts in 0x03072230!)
                    cost -= (ped_is_walking ? 2500 : 500);
                }
            }
            if (n_cands < kMaxEarCands) {
                cand_hashes[n_cands] = phash;
                cand_costs[n_cands]  = cost;
                ++n_cands;
            }
        }

        for (size_t a = 0; a < n_cands; ++a) {
            for (size_t b = a + 1; b < n_cands; ++b) {
                if (cand_costs[b] < cand_costs[a]) {
                    const uint32_t th = cand_hashes[a]; cand_hashes[a] = cand_hashes[b]; cand_hashes[b] = th;
                    const int32_t  tc = cand_costs[a];  cand_costs[a]  = cand_costs[b];  cand_costs[b]  = tc;
                }
            }
        }

        for (size_t ci = 0; ci < n_cands; ++ci) {
            const uint32_t phash = cand_hashes[ci];
            alignas(16) uint8_t req[320]{};
            if (api.init_phone_req_preset) {
                api.init_phone_req_preset(req, phash, 0x0Au);
            } else {
                api.init_phone_req(req, 0, 0x0Au);
                *reinterpret_cast<uint32_t*>(req + 0x38) = phash;
                *reinterpret_cast<int32_t*>(req + 0x3C)  = -1;
            }
            *reinterpret_cast<uint32_t*>(req + 0x78) = 0x10u;       // 0x10 = incoming phone call (0x057653FB)
            std::memcpy(req + 0xD4, raw_guid, 16);
            *reinterpret_cast<uint32_t*>(req + 0x64) = 0x42700000u; // 60.0f call duration
            *reinterpret_cast<uint32_t*>(req + 0x80) = 0u;
            *reinterpret_cast<uint32_t*>(req + 0xE4) = 0u;
            *reinterpret_cast<uint16_t*>(req + 0x5A) = 0x0101u;     // 0x018FD6E5..0x018FD709: [scen+0x5A6] |= 0x21 (bPhoneToEar + non-abort)
            *reinterpret_cast<uint16_t*>(req + 0x60) = 0x0101u;
            *reinterpret_cast<uint8_t*>(req + 0x48)  = 1u;
            *reinterpret_cast<uint8_t*>(req + 0x49)  = 0u;
            *reinterpret_cast<uint8_t*>(req + 0x51)  = attach_secondary ? 1u : 0u; // 1u = CTaskTreeSecondary (+0x658, 0x057653ED)
            *reinterpret_cast<uint8_t*>(req + 0x52)  = 0u;          // CRITICAL: MUST be 0u (1u forces 0x018D65BD ScenarioPoint* != NULL abort!)
            *reinterpret_cast<uint8_t*>(req + 0x5E)  = 1u;          // bIgnoreScriptOwnership
            *reinterpret_cast<uint8_t*>(req + 0xED)  = 0u;          // Direct attachment (0x018FE03F)
            *reinterpret_cast<uint8_t*>(req + 0xEE)  = 0u;          // NEVER set 1 on NPCs (0x018FDF25 rejects non-player peds!)

            void* validated_t = api.try_validate_spawn_phone(cped, req);
            if (validated_t != nullptr || req[0x53] != 0u) {
                if ((validated_t == nullptr || force_replace_existing) && api.spawn_phone_task) {
                    void* rep_t = api.spawn_phone_task(cped, req, 1u, 1u);
                    if (rep_t) validated_t = rep_t;
                }
                uint8_t* cfg_t = configure_incoming_call_phone_task_seh(api, cped, validated_t, ring_delay_ms);
                out_chosen = phash;
                if (g_log) {
                    g_log("ihack: validated & spawned 0x543652CE incoming ear-call preset 0x%08X on cped=%p (cand=%zu/%zu sec=%d walk=%d task=%p ring_ms=%u)",
                          phash, cped, ci + 1u, n_cands, attach_secondary ? 1 : 0, ped_is_walking ? 1 : 0, cfg_t ? cfg_t : validated_t, ring_delay_ms);
                }
                return true;
            }
        }
        if (g_log) {
            g_log("ihack: 0/%zu 0x543652CE ear-call presets matched cped=%p via 0x018D9770 -> trying 0xC3EB12B7/mode-1 sub_mode=9 ear-call fallback",
                  n_cands, cped);
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_ped_moving_or_fleeing(Entity ped);

// Issues the game's TryValidateAndSpawnPhoneTask (0x018D9770) for ear calls, GiveMobilePhoneTask (0x00D93A80) +
// SpawnMobilePhoneTask (0x018D9B60) for hand/universal modes, and scenario subtask (0x044ED2D0) for seated peds!
bool start_ped_mobile_phone_seh(uintptr_t game_base, const Entity& target_ped, int phone_mode, bool use_fallback,
                                uint32_t* out_phone_hash = nullptr, bool prefer_scen_subtask = false,
                                bool force_replace_existing = false, bool force_direct_sec = false,
                                uint32_t ring_delay_ms = 0u) {
    if (out_phone_hash) *out_phone_hash = 0;
    const auto& api = adapter::api();
    if (!game_base || !target_ped.valid() || !api.resolve_entity) return false;
    const bool in_veh = (PED::IS_PED_IN_ANY_VEHICLE(target_ped, TRUE, FALSE, FALSE) != FALSE);
    const bool moving_or_fleeing = !in_veh && is_ped_moving_or_fleeing(target_ped);
    const bool ped_is_walking = !in_veh && (moving_or_fleeing ||
                                            TASK::IS_PED_WALKING(target_ped) != FALSE ||
                                            ENTITY::GET_ENTITY_SPEED(target_ped) > 0.20f);
    __try {
        const uint64_t raw[2] = {target_ped.a, target_ped.b};
        uint8_t* cped = api.resolve_entity(raw);
        if (!cped) return false;
        const uint32_t ecs_id = *reinterpret_cast<const uint32_t*>(cped + 0x9Cull);
        if (ecs_id != 0) {
            if (api.get_reset_flags) {
                const uint64_t rf = api.get_reset_flags(ecs_id);
                if (rf >= 0x10000) {
                    // Clear 0x024B0260 phone-mode block bits (+0x19/+0xA5 bit 1), reset block bits (+0x54/+0xE0 bit 4),
                    // and 0x03071833/+0x11A runtime phone-task abort bits (+0x8E/+0x11A bit 2)!
                    *reinterpret_cast<uint8_t*>(rf + 0x19ull)  &= static_cast<uint8_t>(~0x02u);
                    *reinterpret_cast<uint8_t*>(rf + 0xA5ull)  &= static_cast<uint8_t>(~0x02u);
                    *reinterpret_cast<uint8_t*>(rf + 0x54ull)  &= static_cast<uint8_t>(~0x10u);
                    *reinterpret_cast<uint8_t*>(rf + 0xE0ull)  &= static_cast<uint8_t>(~0x10u);
                    *reinterpret_cast<uint8_t*>(rf + 0x8Eull)  &= static_cast<uint8_t>(~0x04u);
                    *reinterpret_cast<uint8_t*>(rf + 0x11Aull) &= static_cast<uint8_t>(~0x04u);
                }
            }
            if (api.get_dmg_flags) {
                const uint64_t df = api.get_dmg_flags(ecs_id);
                if (df >= 0x10000) {
                    *reinterpret_cast<uint8_t*>(df + 0x15ull)  &= static_cast<uint8_t>(~0x08u); // 0x03071955 runtime abort bit
                    *reinterpret_cast<uint8_t*>(df + 0x54Cull) &= static_cast<uint8_t>(~0x20u);
                }
            }
            if (api.get_speech_comp_1e) {
                uint8_t* sc1e = api.get_speech_comp_1e(ecs_id);
                if (sc1e && reinterpret_cast<uintptr_t>(sc1e) >= 0x10000ull) {
                    // 0x018D61E7 rejects ALL phone presets if [sc1e+0x10] & 0x08 is set; 0x00F5C658 rejects if [sc1e+0x11] & 0x20 is set!
                    sc1e[0x10] &= static_cast<uint8_t>(~0x08u);
                    sc1e[0x11] &= static_cast<uint8_t>(~0x20u);
                }
            }
        }
        const bool is_ear = (phone_mode == static_cast<int>(kPhoneModeCallEar));
        uint8_t* pre_existing_t = get_ped_live_phone_task_seh(api, cped);
        if (pre_existing_t != nullptr && !force_replace_existing) {
            if (is_ear) {
                *reinterpret_cast<uint64_t*>(pre_existing_t + 0x530ull) |= 1ull;
            }
            return true;
        }
        const bool need_replace = force_replace_existing && (pre_existing_t != nullptr);
        if (api.give_phone_task && api.init_phone_req && api.init_phone_sub) {
            const bool direct_secondary = !in_veh && (use_fallback || force_direct_sec || need_replace || moving_or_fleeing);

            auto build_and_give = [&](int req_mode, uint32_t sub_mode, uint32_t explicit_preset,
                                      bool attach_secondary, bool use_direct, bool ear_call_flags,
                                      uint8_t flag49, uint32_t call_ring_ms, uint32_t& out_chosen) -> bool {
                out_chosen = 0;
                alignas(16) uint8_t req[320]{};
                api.init_phone_req(req, (explicit_preset != 0u) ? 0 : req_mode, sub_mode);
                if (ear_call_flags) {
                    *reinterpret_cast<uint32_t*>(req + 0x78) = 0x10u;
                    *reinterpret_cast<uint16_t*>(req + 0x5A) = 0x0101u;
                    *reinterpret_cast<uint8_t*>(req + 0x52)  = 0u; // MUST be 0u (1u forces 0x018D65BD ScenarioPoint* != NULL abort!)
                } else {
                    api.init_phone_sub(req + 0x78, 1u);
                }
                std::memcpy(req + 0xD4, raw, 16);
                *reinterpret_cast<uint32_t*>(req + 0x64) = 0x42700000u; // 60.0f positive duration (never loops mid-fuse)
                if (explicit_preset != 0u) {
                    *reinterpret_cast<uint32_t*>(req + 0x38) = explicit_preset;
                    *reinterpret_cast<int32_t*>(req + 0x3C)  = -1;
                } else {
                    *reinterpret_cast<int32_t*>(req + 0x3C)  = req_mode;
                }
                *reinterpret_cast<uint32_t*>(req + 0x80) = 0u;
                *reinterpret_cast<uint32_t*>(req + 0xE4) = 0u; // CTaskTreeSecondary slot 0 when attach_secondary==true
                *reinterpret_cast<uint16_t*>(req + 0x60) = 0x0101u;
                *reinterpret_cast<uint8_t*>(req + 0x48)  = 1u;
                *reinterpret_cast<uint8_t*>(req + 0x49)  = flag49;
                // CRITICAL (0x030714E6..0x03071507 & 0x018FE039..0x018FE05C):
                // [req+0x51]=0u attaches to CTaskTreePrimary (+0x650, priority 5, [ctx+0xDD]==0) so walking peds stop & put phone to ear!
                // [req+0x51]=1u attaches to CTaskTreeSecondary (+0x658, [ctx+0xDD]==1) for walking-with-phone-in-hand or panicking/fleeing peds!
                *reinterpret_cast<uint8_t*>(req + 0x51)  = attach_secondary ? 1u : 0u;
                *reinterpret_cast<uint8_t*>(req + 0x5E)  = 1u;
                *reinterpret_cast<uint8_t*>(req + 0xED)  = use_direct ? 0u : 1u;
                *reinterpret_cast<uint8_t*>(req + 0xEE)  = 0u;

                if (prefer_scen_subtask && api.give_phone_sec_task) {
                    alignas(16) uint8_t sec_ctx[32]{};
                    *reinterpret_cast<uint32_t*>(sec_ctx) = 0x1FFFFu;
                    if (api.give_phone_sec_task(cped, req, sec_ctx, 0u, nullptr) != 0) {
                        if (ear_call_flags) configure_incoming_call_phone_task_seh(api, cped, nullptr, call_ring_ms);
                        out_chosen = *reinterpret_cast<const uint32_t*>(req + 0x38);
                        if (out_chosen == 0u) out_chosen = (explicit_preset != 0u) ? explicit_preset : 1u;
                        if (out_phone_hash) *out_phone_hash = out_chosen;
                        return true;
                    }
                }
                if ((use_direct || explicit_preset != 0u) && api.spawn_phone_task) {
                    if (explicit_preset != 0u) {
                        out_chosen = explicit_preset;
                    } else {
                        void* t0 = api.give_phone_task(cped, req);
                        out_chosen = *reinterpret_cast<const uint32_t*>(req + 0x38);
                        if (t0 && !need_replace) {
                            if (ear_call_flags) configure_incoming_call_phone_task_seh(api, cped, t0, call_ring_ms);
                            if (out_chosen != 0u && out_phone_hash) *out_phone_hash = out_chosen;
                            return true;
                        }
                    }
                    if (out_chosen != 0u) {
                        void* forced_t = api.spawn_phone_task(cped, req, 1u, 1u);
                        if (ear_call_flags) configure_incoming_call_phone_task_seh(api, cped, forced_t, call_ring_ms);
                        if (out_phone_hash) *out_phone_hash = out_chosen;
                        return (forced_t != nullptr) || (!use_direct && out_chosen != 0u);
                    }
                }
                void* task = api.give_phone_task(cped, req);
                if (ear_call_flags) configure_incoming_call_phone_task_seh(api, cped, task, call_ring_ms);
                out_chosen = *reinterpret_cast<const uint32_t*>(req + 0x38);
                if (out_chosen != 0u && out_phone_hash) *out_phone_hash = out_chosen;
                return (task != nullptr) || (out_chosen != 0u);
            };

            uint32_t chosen_h = 0;
            bool ok_give = false;
            if (is_ear) {
                // CRITICAL (0x057653DF StartPedPhoneCall & 0x018FD6E5 `(sub_mode & ~8) == 2`):
                // MUST pass sub_mode = 0x0Au (2 | 8), NEVER 9u (1 | 8)! With 9u, `(sub_mode & ~8)` evaluated to 1 (ambient
                // glance/ignore/put-away), causing peds to ignore or put their phone away instead of answering to their ear!
                // Root 0xC3EB12B7u with sub_mode = 0x0Au & [req+0x51] = 1u spawns the ped's 3D phone prop AND expands into
                // their gender/skeleton-matched 0x543652CE answer-and-talk-at-ear animation with [scen+0x5A6] |= 0x21!
                if (in_veh) {
                    ok_give = build_and_give(0x0F, 0x0Au, 0u, true, false, true, 0u, ring_delay_ms, chosen_h);
                } else if (!use_fallback) {
                    ok_give = build_and_give(0, 0x0Au, 0xC3EB12B7u, true, true, true, 0u, ring_delay_ms, chosen_h);
                } else {
                    // First try native PHONE_MODE_CALL = 2 (0x01C97AF6) via give_phone_task so RAGE selects the ped's
                    // exact skeleton/gender-matched standing ear-call clip, then validated 0x543652CE ear preset if needed!
                    ok_give = build_and_give(2, 0x0Au, 0u, true, true, true, 0u, ring_delay_ms, chosen_h);
                    if (!ok_give) {
                        ok_give = try_spawn_ear_call_preset_seh(api, cped, raw, true, force_replace_existing, ped_is_walking, ring_delay_ms, chosen_h);
                        if (ok_give && out_phone_hash && chosen_h != 0u) *out_phone_hash = chosen_h;
                    }
                }
                if (!ok_give && !in_veh) {
                    ok_give = try_spawn_ear_call_preset_seh(api, cped, raw, true, force_replace_existing, ped_is_walking, ring_delay_ms, chosen_h);
                    if (ok_give && out_phone_hash && chosen_h != 0u) *out_phone_hash = chosen_h;
                }
                if (!ok_give && moving_or_fleeing) {
                    // Only if actively sprinting/fleeing in panic (> 2.45 m/s) and ear-call fails, allow running with phone in hand
                    ok_give = build_and_give(0, 3u, 0u, true, direct_secondary, false, 0u, 0u, chosen_h);
                }
            } else {
                // ~15% hand-browsing / walking-with-phone-in-hand variation (mode 0 -> 0x3E329E3E on secondary tree [req+0x51]=1)
                ok_give = build_and_give(0, 3u, 0u, true, direct_secondary, false, 0u, 0u, chosen_h);
            }
            if (ok_give || chosen_h != 0u || get_ped_live_phone_task_seh(api, cped) != nullptr) {
                if (out_phone_hash && *out_phone_hash == 0) *out_phone_hash = (chosen_h != 0u) ? chosen_h : 1u;
                return true;
            }
        }
        if (api.task_use_phone) {
            api.task_use_phone(&target_ped, phone_mode, 60.0f, 1u, nullptr, 0u);
            if (out_phone_hash && *out_phone_hash == 0) *out_phone_hash = 1u;
            return get_ped_live_phone_task_seh(api, cped) != nullptr;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool is_ped_moving_or_fleeing(Entity ped) {
    if (!ped.valid() || ENTITY::DOES_ENTITY_EXIST(ped) == FALSE) return false;
    // Only treat genuinely running/sprinting/panicking peds (> 2.45 m/s) as fleeing so casual sidewalk walkers (~1.3..1.9 m/s)
    // stop naturally on CTaskTreePrimary ([req+0x51]=0) to answer incoming phone calls to their ear!
    return PED::IS_PED_FLEEING(ped) != FALSE ||
           TASK::IS_PED_RUNNING(ped) != FALSE ||
           TASK::IS_PED_SPRINTING(ped) != FALSE ||
           ENTITY::GET_ENTITY_SPEED(ped) > 2.45f;
}

bool start_npc_phone_pullout(uintptr_t game_base, Entity target_ped, int phone_mode, bool is_seated,
                             bool force_replace_existing, uint32_t ring_delay_ms, Hash& out_phone_hash) {
    out_phone_hash = 0;
    if (is_seated) {
        // CRITICAL: NEVER deactivate the booth/chair ScenarioPoint or call CLEAR_PED_TASKS_IMMEDIATELY on a seated ped,
        // or the game snaps them out of their seat onto the booth bench/table! Route through 0x044ED2D0 scenario phone subtask!
        uint32_t ph_seat = 0;
        if (start_ped_mobile_phone_seh(game_base, target_ped, phone_mode, false, &ph_seat, true, force_replace_existing, false, ring_delay_ms)) {
            (void)reveal_equipped_phone_prop(game_base, target_ped, nullptr);
            out_phone_hash = ph_seat ? ph_seat : 1u;
            return true;
        }
        const auto& api = adapter::api();
        if (api.task_use_phone) {
            api.task_use_phone(&target_ped, phone_mode, 60.0f, 1u, nullptr, 0u);
            out_phone_hash = 1u;
            return true;
        }
        return false;
    }
    PED::DROP_AMBIENT_PROP(target_ped);
    const bool in_veh = (PED::IS_PED_IN_ANY_VEHICLE(target_ped, TRUE, FALSE, FALSE) != FALSE);
    const bool fleeing_now = !in_veh && is_ped_moving_or_fleeing(target_ped);
    if (!in_veh && !fleeing_now) {
        if (phone_mode == static_cast<int>(kPhoneModeCallEar)) {
            // Clear any upper-body CTaskTreeSecondary texting/prop filter so the ear-call animation plays cleanly!
            TASK::CLEAR_PED_SECONDARY_TASK(target_ped);
        }
        if (!force_replace_existing) {
            const Entity sp = TASK::_GET_SCENARIO_POINT_PED_IS_USING(target_ped, FALSE);
            const bool in_scen = (sp.valid() && TASK::DOES_SCENARIO_POINT_EXIST(sp) != FALSE) ||
                                 (PED::IS_PED_USING_ANY_SCENARIO(target_ped, FALSE) != FALSE);
            if (sp.valid() && TASK::DOES_SCENARIO_POINT_EXIST(sp) != FALSE) {
                TASK::_SET_SCENARIO_POINT_ACTIVE(sp, FALSE);
            }
            if (in_scen) {
                // Use non-immediate CLEAR_PED_TASKS so scenario peds blend out naturally instead of popping/snapping!
                TASK::CLEAR_PED_SECONDARY_TASK(target_ped);
                TASK::CLEAR_PED_TASKS(target_ped, FALSE, FALSE);
            } else if (phone_mode == static_cast<int>(kPhoneModeCallEar) &&
                       (TASK::IS_PED_WALKING(target_ped) != FALSE || ENTITY::GET_ENTITY_SPEED(target_ped) > 0.18f)) {
                // Smoothly decelerate casual sidewalk walkers to a natural stop (zero animation snap!) as their phone starts
                // ringing so 0xC3EB12B7u plays its full standing pull-out & answer-to-ear call animation reliably!
                TASK::TASK_STAND_STILL(target_ped, 9500);
            }
        }
    }
    uint32_t ph_h = 0;
    const bool ok = start_ped_mobile_phone_seh(game_base, target_ped, phone_mode, false, &ph_h, false, force_replace_existing, false, ring_delay_ms);
    (void)reveal_equipped_phone_prop(game_base, target_ped, nullptr);
    out_phone_hash = ph_h;
    return ok;
}

bool is_ped_virus_immune(const Entity& ped, uintptr_t cped_ptr, ULONGLONG now_ms) {
    for (size_t i = 0; i < g_virus_immune_peds.size();) {
        if (now_ms > g_virus_immune_peds[i].at_ms && (now_ms - g_virus_immune_peds[i].at_ms) > 45000ULL) {
            g_virus_immune_peds.erase(g_virus_immune_peds.begin() + static_cast<ptrdiff_t>(i));
            continue;
        }
        const auto& im = g_virus_immune_peds[i];
        if ((ped.b != 0 && im.hi != 0 && im.lo == ped.a && im.hi == ped.b) ||
            (cped_ptr != 0 && im.cped_ptr != 0 && im.cped_ptr == cped_ptr)) {
            return true;
        }
        ++i;
    }
    return false;
}

void record_ped_virus_immune(const Entity& ped, uintptr_t cped_ptr, ULONGLONG now_ms) {
    for (auto& im : g_virus_immune_peds) {
        if ((ped.b != 0 && im.hi != 0 && im.lo == ped.a && im.hi == ped.b) ||
            (cped_ptr != 0 && im.cped_ptr != 0 && im.cped_ptr == cped_ptr)) {
            im.at_ms = now_ms;
            return;
        }
    }
    if (g_virus_immune_peds.size() >= 192) {
        g_virus_immune_peds.erase(g_virus_immune_peds.begin());
    }
    g_virus_immune_peds.push_back(VirusImmunePed{ped.a, ped.b, cped_ptr, now_ms});
}

void arm_ped_phone(uintptr_t game_base, Entity target_ped, Entity player_ped, ULONGLONG now_ms, bool from_virus = false) {
    if (!target_ped.valid() || ENTITY::DOES_ENTITY_EXIST(target_ped) == FALSE) return;
    if (player_ped.valid() && target_ped.a == player_ped.a && target_ped.b == player_ped.b) return;
    if (from_virus && (ENTITY::IS_ENTITY_DEAD(target_ped) != FALSE || is_ped_incapacitated(target_ped))) return;
    for (const auto& a : g_armed_ped_phones) {
        if (a.ped.a == target_ped.a && a.ped.b == target_ped.b) return;
    }
    uintptr_t resolved_cped = 0;
    {
        const auto& api_p = adapter::api();
        if (api_p.resolve_entity) {
            __try {
                const uint64_t raw_p[2] = {target_ped.a, target_ped.b};
                resolved_cped = reinterpret_cast<uintptr_t>(api_p.resolve_entity(raw_p));
                if (api_p.p_local_ped && *api_p.p_local_ped &&
                    resolved_cped == reinterpret_cast<uintptr_t>(*api_p.p_local_ped)) {
                    return;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
    }
    if (from_virus && is_ped_virus_immune(target_ped, resolved_cped, now_ms)) return;
    {
        void* gc = ensure_ped_gore_component_seh(game_base, target_ped);
        if (g_log) g_log("ihack: pre-created gore component at arm time: %p", gc);
    }
    // NEVER call SET_ENTITY_AS_MISSION_ENTITY(target_ped, TRUE, TRUE) here: stealing script ownership onto iMedia.asi's
    // persistent script-thread overrides vanilla corpse cleanup for regular peds AND locks CPersChar story peds into state 2
    // (0x0054834A POPTYPE_MISSION < 0x0E) so dead story characters could never despawn and respawn when traveling far away!
    ENTITY::SET_ENTITY_INVINCIBLE(target_ped, FALSE);
    ENTITY::SET_ENTITY_CAN_BE_DAMAGED(target_ped, TRUE);
    ENTITY::SET_ENTITY_PROOFS(target_ped, 0, FALSE);
    PED::SET_PED_CAN_RAGDOLL(target_ped, TRUE);
    const bool incapped = is_ped_incapacitated(target_ped);
    const bool in_veh = !incapped && (PED::IS_PED_IN_ANY_VEHICLE(target_ped, TRUE, FALSE, FALSE) != FALSE);
    const bool seated_or_lying = !incapped && !in_veh && is_ped_seated_or_in_booth(game_base, target_ped);
    const bool seated = in_veh;
    Hash phone_hash = 0;
    int held_hand = 0;
    bool held_two_handed = false;
    Vector3 held_phone_pos{};
    const bool vis_phone_now = !incapped && ped_holds_visible_phone(game_base, target_ped, &held_hand, &held_phone_pos, nullptr, &held_two_handed);
    const bool already_on_phone = vis_phone_now || (!incapped && PED::IS_PED_RUNNING_MOBILE_PHONE_TASK(target_ped, TRUE) != FALSE);

    unmute_ped_vocal_audio(target_ped);
    static std::atomic<uint32_t> s_mode_seq{0x6D2B79F5u};
    LARGE_INTEGER qpc_arm{};
    QueryPerformanceCounter(&qpc_arm);
    const uint32_t mode_rnd = static_cast<uint32_t>(qpc_arm.LowPart) ^
                              s_mode_seq.fetch_add(0x9E3779B9u, std::memory_order_relaxed) ^
                              static_cast<uint32_t>(target_ped.b ^ (target_ped.b >> 32));
    uint8_t chosen_mode = kPhoneModeTextHand;
    bool already_at_ear = false;
    bool switch_text_to_ear = false;
    if (already_on_phone) {
        if (vis_phone_now) {
            const Vector3 hp = get_ped_head_pos(target_ped, held_phone_pos);
            const float dx = held_phone_pos.x - hp.x, dy = held_phone_pos.y - hp.y, dz = held_phone_pos.z - hp.z;
            already_at_ear = ((dx * dx + dy * dy + dz * dz) <= (0.26f * 0.26f)) && (held_phone_pos.z >= hp.z - 0.15f);
        }
        if (already_at_ear) {
            chosen_mode = kPhoneModeCallEar;
        } else if (!seated && ((mode_rnd % 100u) < 80u)) {
            chosen_mode = kPhoneModeCallEar;
            switch_text_to_ear = true;
        } else {
            chosen_mode = kPhoneModeTextHand;
        }
    } else if (!incapped && !seated) {
        // ~85% chance of answering an incoming phone call to the ear (head explosion), ~15% looking at phone in hand (arm(s) explosion)!
        chosen_mode = ((mode_rnd % 100u) < 85u) ? kPhoneModeCallEar : kPhoneModeTextHand;
    }

    uint8_t init_stage = 0;
    bool issued = false;
    bool standing_up_first = false;
    const uint32_t cfg_sec = std::clamp<uint32_t>(g_detonation_sec.load(std::memory_order_relaxed), 5u, 10u);
    ULONGLONG fuse_ms = static_cast<ULONGLONG>(cfg_sec) * 1000ULL;
    const bool incoming_ear_call = (!incapped && chosen_mode == kPhoneModeCallEar && !already_at_ear);
    const uint32_t init_ring_delay_ms = incoming_ear_call ? (already_on_phone ? 300u : 450u) : 0u;
    if (!incapped) {
        if (incoming_ear_call) {
            // Keep fuse snappy alongside the 5..10s Settings timer: enough time for ring -> pull-out -> ear -> talk
            // (plus ~1.1s natural stand-up for seated/laying peds) without feeling artificially delayed!
            const ULONGLONG min_ear_ms = seated_or_lying ? 7200ULL : (already_on_phone ? 5000ULL : 6200ULL);
            if (fuse_ms < min_ear_ms) fuse_ms = min_ear_ms;
        } else if (seated_or_lying && fuse_ms < 5400ULL) {
            fuse_ms = 5400ULL;
        }
    }
    const bool force_replace_init = switch_text_to_ear;
    if (incapped) {
        init_stage = 3;
    } else if (already_on_phone && !switch_text_to_ear) {
        init_stage = 3;
    } else if (seated) {
        // In-vehicle passenger/driver: keep seated in car and pull out phone via scenario subtask
        issued = start_npc_phone_pullout(game_base, target_ped, static_cast<int>(chosen_mode), true, force_replace_init, init_ring_delay_ms, phone_hash);
        init_stage = 3;
    } else if (seated_or_lying) {
        // Sitting on chair/bench/booth or laying down on lounger/ground: trigger natural stand-up exit animation via
        // non-immediate CLEAR_PED_TASKS (zero snapping/popping!) and start the phone pullout once they're on their feet!
        TASK::CLEAR_PED_TASKS(target_ped, FALSE, FALSE);
        standing_up_first = true;
        init_stage = 1;
    } else {
        issued = start_npc_phone_pullout(game_base, target_ped, static_cast<int>(chosen_mode), false, force_replace_init, init_ring_delay_ms, phone_hash);
        init_stage = 1;
    }
    const Vector3 pos = get_ped_phone_hand_pos(target_ped, ENTITY::GET_ENTITY_COORDS(target_ped, TRUE));
    const bool ping_3d = play_ped_phone_ping_3d_seh(game_base, target_ped, player_ped, false);
    ArmedPedPhone ap{target_ped, now_ms, now_ms + fuse_ms, pos, phone_hash, init_stage, false, false};
    ap.held_phone_at_arm = already_on_phone;
    ap.phone_mode = chosen_mode;
    ap.is_seated = seated;
    ap.standing_up_first = standing_up_first;
    ap.phone_drawn = vis_phone_now;
    ap.last_vis_phone_ms = vis_phone_now ? now_ms : 0ULL;
    ap.phone_at_ear = already_at_ear;
    ap.ear_reached_ms = already_at_ear ? now_ms : 0ULL;
    ap.last_ear_vis_ms = already_at_ear ? now_ms : 0ULL;
    ap.two_handed_phone = held_two_handed;
    ap.virus_infected = from_virus;
    ap.cped_ptr = resolved_cped;
    ap.last_ring_ping_ms = now_ms;
    ap.ring_bursts = 0u;
    ap.ring_variant = static_cast<uint8_t>((mode_rnd >> 8) % 3u);
    if (held_hand != 0) ap.hand = static_cast<uint8_t>(held_hand);
    g_armed_ped_phones.push_back(ap);
    if (g_log) {
        g_log("ihack: ARMED ped phone 0x%llX (virus=%d incapped=%d seated=%d already_phone=%d mode=%s preset=0x%08X issued=%d ping_3d=%d ring_ms=%u fuse=%.2fs)",
              (unsigned long long)target_ped.b, from_virus ? 1 : 0, incapped ? 1 : 0, seated ? 1 : 0, already_on_phone ? 1 : 0,
              chosen_mode == kPhoneModeCallEar ? "CALL_HEAD" : "TEXT_HAND",
              static_cast<uint32_t>(phone_hash), issued ? 1 : 0, ping_3d ? 1 : 0, init_ring_delay_ms, float(fuse_ms) * 0.001f);
    }
}

int collect_pool_peds_near_origin_seh(const Vector3& origin, float r2, Entity* out_ents, uintptr_t* out_cpeds, int cap) {
    if (!out_ents || !out_cpeds || cap <= 0) return 0;
    const auto& api = adapter::api();
    if (!api.p_ped_pool || !api.sector_to_world || !api.entity_to_guid) return 0;
    const uint8_t* local_cped = (api.p_local_ped) ? *api.p_local_ped : nullptr;
    int n = 0;
    __try {
        const uint8_t* pool = *api.p_ped_pool;
        if (pool && reinterpret_cast<uintptr_t>(pool) >= 0x10000ull) {
            uint8_t* base_arr       = *reinterpret_cast<uint8_t* const*>(pool + 0x00);
            const uint32_t stride   = *reinterpret_cast<const uint32_t*>(pool + 0x08);
            const uint32_t max_cnt  = *reinterpret_cast<const uint32_t*>(pool + 0x0C);
            const uint32_t* flags   = *reinterpret_cast<const uint32_t* const*>(pool + 0x28);
            const uint32_t used_m   = *reinterpret_cast<const uint32_t*>(pool + 0x30);
            if (base_arr && flags && stride >= 0x100u && stride <= 0x10000u && max_cnt > 0u && max_cnt <= 2048u && used_m != 0u) {
                for (uint32_t pi = 0; pi < max_cnt && n < cap; ++pi) {
                    if ((flags[pi] & used_m) != used_m) continue;
                    uint8_t* cp = base_arr + static_cast<size_t>(pi) * stride;
                    if (cp[0x30] != 3u || cp == local_cped) continue;
                    alignas(16) float w4[4]{};
                    api.sector_to_world(cp + 0x70, w4);
                    const float dx = w4[0] - origin.x, dy = w4[1] - origin.y, dz = w4[2] - origin.z;
                    if (!std::isfinite(dx + dy + dz) || (dx * dx + dy * dy + dz * dz) > r2) continue;
                    Entity p_ent{};
                    if (c_entity_to_script_guid_seh(cp, p_ent) && p_ent.valid()) {
                        out_ents[n] = p_ent;
                        out_cpeds[n] = reinterpret_cast<uintptr_t>(cp);
                        ++n;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

int spread_ped_phone_virus(uintptr_t game_base, Entity source_ped, Entity player_ped,
                           const Vector3& origin, float radius, int max_new, ULONGLONG now_ms) {
    if (!g_virus_mode.load(std::memory_order_relaxed) || !game_base || max_new <= 0) return 0;
    constexpr size_t kMaxActiveVirusPeds = 28u;
    if (g_armed_ped_phones.size() >= kMaxActiveVirusPeds) return 0;
    struct VirusCand {
        Entity ped{};
        float d2 = 0.0f;
    };
    VirusCand cands[40]{};
    int n_cands = 0;
    const float r2 = radius * radius;

    auto consider_ped = [&](const Entity& np, uintptr_t known_cped = 0) {
        if (!np.valid()) return;
        if (player_ped.valid() && np.a == player_ped.a && np.b == player_ped.b) return;
        if (source_ped.valid() && np.a == source_ped.a && np.b == source_ped.b) return;
        for (int ci = 0; ci < n_cands; ++ci) {
            if (cands[ci].ped.a == np.a && cands[ci].ped.b == np.b) return;
        }
        for (const auto& ap : g_armed_ped_phones) {
            if (ap.ped.a == np.a && ap.ped.b == np.b) return;
            if (known_cped != 0 && ap.cped_ptr == known_cped) return;
        }
        if (is_ped_virus_immune(np, known_cped, now_ms)) return;
        if (ENTITY::DOES_ENTITY_EXIST(np) == FALSE || ENTITY::IS_ENTITY_DEAD(np) != FALSE) return;
        if (PED::IS_PED_HUMAN(np) == FALSE || is_ped_incapacitated(np)) return;
        const Vector3 pp = ENTITY::GET_ENTITY_COORDS(np, TRUE);
        const float dx = pp.x - origin.x, dy = pp.y - origin.y, dz = pp.z - origin.z;
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (!std::isfinite(d2) || d2 > r2) return;
        if (n_cands < 40) {
            cands[n_cands++] = VirusCand{np, d2};
        } else {
            int worst = 0;
            for (int k = 1; k < n_cands; ++k) {
                if (cands[k].d2 > cands[worst].d2) worst = k;
            }
            if (d2 < cands[worst].d2) cands[worst] = VirusCand{np, d2};
        }
    };

    // 1) Native nearby-ped query centered directly on the infected ped (works even 50m+ down the street from player!)
    if (source_ped.valid() && ENTITY::DOES_ENTITY_EXIST(source_ped) != FALSE) {
        const auto near_src = scan_nearby_peds(source_ped, radius, 32);
        for (const auto& np : near_src) consider_ped(np, 0);
    }
    // 2) Direct CPedPool spatial sweep around `origin` (catches indoor clerks, seated booth peds, & story characters!)
    Entity pool_ents[48]{};
    uintptr_t pool_cpeds[48]{};
    const int n_pool = collect_pool_peds_near_origin_seh(origin, r2, pool_ents, pool_cpeds, 48);
    for (int pi = 0; pi < n_pool; ++pi) {
        consider_ped(pool_ents[pi], pool_cpeds[pi]);
    }

    // Sort closest peds first so contagion ripples naturally outward from the infected source
    for (int a = 0; a < n_cands; ++a) {
        for (int b = a + 1; b < n_cands; ++b) {
            if (cands[b].d2 < cands[a].d2) std::swap(cands[a], cands[b]);
        }
    }
    int infected = 0;
    for (int ci = 0; ci < n_cands && infected < max_new && g_armed_ped_phones.size() < kMaxActiveVirusPeds; ++ci) {
        const size_t before = g_armed_ped_phones.size();
        arm_ped_phone(game_base, cands[ci].ped, player_ped, now_ms, true);
        if (g_armed_ped_phones.size() > before) {
            ++infected;
            if (g_log) {
                g_log("ihack: VIRUS SPREAD infected ped 0x%llX at d=%.1fm (active=%zu)",
                      (unsigned long long)cands[ci].ped.b, std::sqrt(cands[ci].d2), g_armed_ped_phones.size());
            }
        }
    }
    return infected;
}

// The native pull-out clip can be playing (phone prop already in hand) before IS_PED_RUNNING_MOBILE_PHONE_TASK reports true.
// Never hard-clear the ped's tasks in that window, or the animation is cancelled mid pull-out.
bool ped_phone_pullout_in_progress(uintptr_t game_base, ArmedPedPhone& a) {
    const auto& api = adapter::api();
    if (api.resolve_entity) {
        __try {
            const uint64_t raw[2] = {a.ped.a, a.ped.b};
            uint8_t* cped = api.resolve_entity(raw);
            if (cped && get_ped_live_phone_task_seh(api, cped) != nullptr) return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    int h = 0;
    if (ped_holds_visible_phone(game_base, a.ped, &h)) {
        a.hand = static_cast<uint8_t>(h);
        a.phone_drawn = true;
        return true;
    }
    return false;
}

void tick_armed_ped_phones(uintptr_t game_base, Entity player_ped, ULONGLONG now_ms) {
    tick_gore_window(now_ms);
    // Keep 0x02961EB6 / 0x02962042 unpatched so the game's [CPedPhoneObjectComponent + 0x144] keeps the NPC's
    // pocket-pullout animation clip, IK grip, and ph_l_hand / ph_r_hand CObject attachment bone 100% matched!
    adapter::patches::set_right_hand_phone_patch(false);
    for (size_t i = 0; i < g_armed_ped_phones.size();) {
        auto& a = g_armed_ped_phones[i];
        const bool exists = a.ped.valid() && ENTITY::DOES_ENTITY_EXIST(a.ped) != FALSE;
        if (exists) {
            ULONGLONG el = now_ms - a.armed_at_ms;
            const bool incapped_now = is_ped_incapacitated(a.ped) || ENTITY::IS_ENTITY_DEAD(a.ped) != FALSE;
            if (incapped_now) {
                stop_ped_native_ringtone_seh(a.ped);
                stop_ped_incoming_ringtone_if_owner(a.ped.b);
            }
            const bool pending = !a.is_seated && (a.stage == 1);
            const ULONGLONG stage1_check_ms = (a.phone_mode == kPhoneModeCallEar) ? 480ULL : 320ULL;
            if (a.standing_up_first) {
                if (incapped_now) {
                    a.standing_up_first = false;
                    a.stage = 3;
                } else {
                    const bool still_in_chair = is_ped_seated_or_in_booth(game_base, a.ped) ||
                                                (PED::IS_PED_USING_ANY_SCENARIO(a.ped, FALSE) != FALSE);
                    if (el >= 1800ULL && !a.standup_nudge_sent && still_in_chair) {
                        a.standup_nudge_sent = true;
                        TASK::CLEAR_PED_TASKS(a.ped, FALSE, FALSE);
                    }
                    if (el >= 750ULL && !still_in_chair) {
                        if (a.stood_up_at_ms == 0) a.stood_up_at_ms = now_ms;
                    } else {
                        a.stood_up_at_ms = 0;
                    }
                    const bool settled_standing = (a.stood_up_at_ms != 0 && (now_ms - a.stood_up_at_ms) >= 180ULL);
                    if (settled_standing || el >= 3600ULL) {
                        a.standing_up_first = false;
                        const bool still_seated = is_ped_seated_or_in_booth(game_base, a.ped);
                        if (!still_seated && !is_ped_moving_or_fleeing(a.ped) && ENTITY::GET_ENTITY_SPEED(a.ped) > 0.15f) {
                            // Only stop locomotion if actually moving so we don't clobber an already-idle ped's primary task tree.
                            TASK::TASK_STAND_STILL(a.ped, 9000);
                        }
                        // Preserve enough fuse after stand-up so pullout -> ear/look -> fallback always has room to complete.
                        const ULONGLONG min_rem_ms = (a.phone_mode == kPhoneModeCallEar) ? 5400ULL : 4200ULL;
                        if (a.detonate_at_ms < now_ms + min_rem_ms) {
                            a.detonate_at_ms = now_ms + min_rem_ms;
                        }
                        uint32_t ph_up = 0;
                        const bool ok_up = start_ped_mobile_phone_seh(game_base, a.ped, static_cast<int>(a.phone_mode), false, &ph_up, still_seated, true, !still_seated, 0u);
                        if (ph_up) a.scen_hash = ph_up;
                        (void)reveal_equipped_phone_prop(game_base, a.ped, nullptr);
                        // Always keep stage=1 and reset BOTH armed_at_ms AND local el=0 so same-frame fallback checks
                        // NEVER fire on the exact millisecond stand-up finishes and clobber the newly-spawned call!
                        const ULONGLONG standup_el = el;
                        a.armed_at_ms = now_ms;
                        el = 0ULL;
                        a.stage = 1;
                        if (g_log) {
                            g_log("ihack: seated/lying ped 0x%llX finished natural stand-up at %llums (still_seated=%d) -> started phone (ok=%d preset=0x%08X)",
                                  (unsigned long long)a.ped.b, (unsigned long long)standup_el, still_seated ? 1 : 0, ok_up ? 1 : 0, ph_up);
                        }
                    }
                }
            } else if (pending && incapped_now) {
                a.stage = 3;
            } else if (!a.is_seated && a.stage == 1 && el >= stage1_check_ms) {
                // Single one-shot verification at 480ms for CALL_HEAD (after TASK_STAND_STILL smoothly brings walking peds to 0 m/s)
                // or 320ms for TEXT_HAND; get_ped_live_phone_task_seh excludes finished tasks ([t+0xCA]&0x10)!
                if (ped_phone_pullout_in_progress(game_base, a)) {
                    a.stage = 3;
                    if (g_log) g_log("ihack: phone task RUNNING on 0x%llX (native, first try)", (unsigned long long)a.ped.b);
                } else if (!is_ped_seated_or_in_booth(game_base, a.ped)) {
                    if (a.phone_mode == kPhoneModeCallEar && !is_ped_moving_or_fleeing(a.ped) &&
                        ENTITY::GET_ENTITY_SPEED(a.ped) > 0.12f) {
                        TASK::TASK_STAND_STILL(a.ped, 9000);
                    }
                    uint32_t ph = 0;
                    const bool use_fb = (a.phone_mode == kPhoneModeCallEar);
                    const uint32_t rem_ring_ms = use_fb ? 200u : 0u;
                    const bool ok = start_ped_mobile_phone_seh(game_base, a.ped, static_cast<int>(a.phone_mode), use_fb, &ph, false, true, true, rem_ring_ms);
                    if (ph) a.scen_hash = ph;
                    a.stage = 3;
                    if (g_log) g_log("ihack: phone task not running on 0x%llX after %llums -> native ear-call re-issue (%d phone=0x%08X)",
                                     (unsigned long long)a.ped.b, (unsigned long long)stage1_check_ms, ok ? 1 : 0, ph);
                } else {
                    a.is_seated = true;
                    a.stage = 3;
                }
            }
            // One-shot safety net at 1.65s for CALL_HEAD ONLY if initial pullout aborted OR stalled in 0x03070BF0 without
            // EVER drawing the phone prop. NEVER repeat TEXT_HAND on top of TEXT_HAND (eliminates 4x animation loops!).
            if (!a.standing_up_first && !a.is_seated && a.phone_mode == kPhoneModeCallEar &&
                !a.ear_fallback_tried && !a.ever_phone_drawn && !a.phone_drawn &&
                el >= 1650ULL && a.detonate_at_ms > now_ms + 1800ULL && !incapped_now) {
                a.ear_fallback_tried = true;
                if (!is_ped_moving_or_fleeing(a.ped) && ENTITY::GET_ENTITY_SPEED(a.ped) > 0.15f) {
                    TASK::TASK_STAND_STILL(a.ped, 7500);
                }
                uint32_t ph_fb = 0;
                const bool ok_fb = start_ped_mobile_phone_seh(game_base, a.ped, static_cast<int>(a.phone_mode), true, &ph_fb, false, true, true, 0u);
                if (ph_fb) a.scen_hash = ph_fb;
                (void)reveal_equipped_phone_prop(game_base, a.ped, nullptr);
                if (g_log) {
                    g_log("ihack: CALL_HEAD pullout stalled/aborted by 1.65s on 0x%llX -> validated ear preset 0x%08X (ok=%d)",
                          (unsigned long long)a.ped.b, ph_fb, ok_fb ? 1 : 0);
                }
            }
            // Final single fallback at 3.50s: ONLY if CALL_HEAD still never drew on this ped archetype, switch ONCE to TEXT_HAND
            if (!a.standing_up_first && !a.is_seated && a.phone_mode == kPhoneModeCallEar &&
                a.ear_fallback_tried && !a.hand_fallback_tried &&
                !a.ever_phone_drawn && !a.phone_drawn && el >= 3500ULL && a.detonate_at_ms > now_ms + 1400ULL && !incapped_now &&
                !ped_phone_pullout_in_progress(game_base, a)) {
                a.hand_fallback_tried = true;
                a.phone_mode = kPhoneModeTextHand;
                uint32_t ph_hb = 0;
                const bool ok_hb = start_ped_mobile_phone_seh(game_base, a.ped, static_cast<int>(kPhoneModeTextHand), false, &ph_hb, false, true, true, 0u);
                if (ph_hb) a.scen_hash = ph_hb;
                (void)reveal_equipped_phone_prop(game_base, a.ped, nullptr);
                if (g_log) {
                    g_log("ihack: final TEXT_HAND fallback at 3.50s on 0x%llX -> 0x%08X (ok=%d)",
                          (unsigned long long)a.ped.b, ph_hb, ok_hb ? 1 : 0);
                }
            }
            // If a calm ped starts panicking/fleeing mid-countdown (e.g. from another explosion) BEFORE drawing their phone,
            // re-attach CTaskMobilePhone ONCE in-motion (zero task clearing!) so they still pull out their phone while running!
            if (!a.is_seated && !a.flee_reattached && !a.phone_drawn && el >= 550ULL &&
                a.detonate_at_ms > now_ms + 900ULL && !incapped_now &&
                is_ped_moving_or_fleeing(a.ped) &&
                PED::IS_PED_RUNNING_MOBILE_PHONE_TASK(a.ped, TRUE) == FALSE &&
                !ped_phone_pullout_in_progress(game_base, a)) {
                a.flee_reattached = true;
                uint32_t ph_run = 0;
                (void)start_ped_mobile_phone_seh(game_base, a.ped, static_cast<int>(a.phone_mode), false, &ph_run, false, false, true, 0u);
                (void)reveal_equipped_phone_prop(game_base, a.ped, nullptr);
            }
            // Fast 60ms phone-prop reveal + visible-in-hand verification so the phone appears in their hand right away!
            if (el >= 60ULL && (el / 60ULL) != a.hand_probe_tick) {
                a.hand_probe_tick = el / 60ULL;
                // Keep clearing [t+0x2B8]&4 (set by 0x030738FB while walking/decelerating, which blocks 0x03070C17
                // from answering once ring_delay_ms expires!) on every 60ms tick until the ped pulls out the phone!
                // Passing ring_delay_ms=0 never resets [t+0x2E4] and never restarts animations.
                if (a.phone_mode == kPhoneModeCallEar && !a.phone_drawn && !a.phone_at_ear && !incapped_now && el <= 2600ULL) {
                    a.task_cfg_nudged = true;
                    const auto& api_t = adapter::api();
                    if (api_t.resolve_entity) {
                        __try {
                            const uint64_t raw_t[2] = {a.ped.a, a.ped.b};
                            if (uint8_t* cp_t = api_t.resolve_entity(raw_t)) {
                                (void)configure_incoming_call_phone_task_seh(api_t, cp_t, nullptr, 0u);
                            }
                        } __except (EXCEPTION_EXECUTE_HANDLER) {
                        }
                    }
                }
                int rev_h = 0;
                if (reveal_equipped_phone_prop(game_base, a.ped, &rev_h)) {
                    a.phone_drawn = true;
                    if (a.hand == 0 && rev_h != 0) {
                        a.hand = static_cast<uint8_t>(rev_h);
                        if (g_log) g_log("ihack: revealed phone prop on 0x%llX in %s hand", (unsigned long long)a.ped.b, rev_h == 2 ? "LEFT" : "RIGHT");
                    }
                }
                int vis_h = 0;
                bool vis_two_h = false;
                Vector3 ppos{};
                Entity pobj{};
                const bool vis_now = ped_holds_visible_phone(game_base, a.ped, &vis_h, &ppos, &pobj, &vis_two_h, a.ever_phone_drawn);
                if (vis_now) {
                    a.phone_drawn = true;
                    a.ever_phone_drawn = true;
                    a.last_vis_phone_ms = now_ms;
                    a.two_handed_phone = vis_two_h;
                    if ((a.hand == 0 || a.hand != static_cast<uint8_t>(vis_h)) && vis_h != 0) {
                        const bool first_log = (a.hand == 0);
                        a.hand = static_cast<uint8_t>(vis_h);
                        if (first_log && g_log) {
                            g_log("ihack: phone prop on 0x%llX is in %s",
                                  (unsigned long long)a.ped.b, vis_two_h ? "BOTH hands" : (vis_h == 2 ? "the LEFT hand" : "the RIGHT hand"));
                        }
                    }
                } else {
                    // If the ped put their phone back in their pocket (e.g. hung up and started fleeing!), clear
                    // stale phone_drawn / phone_at_ear latches so detonation dismembers their LEG instead of their HEAD!
                    const int eq_now = get_ped_equipped_phone_hand_seh(game_base, a.ped, nullptr, nullptr, nullptr);
                    if (eq_now == 0 || (a.last_vis_phone_ms != 0ULL && (now_ms - a.last_vis_phone_ms) >= 260ULL)) {
                        a.phone_drawn = false;
                        a.phone_at_ear = false;
                        a.two_handed_phone = false;
                    }
                }
                // STRICT: only mark phone_at_ear while a REAL visible phone CObject (`vis_now`) is physically pressed at ear/head height!
                // Use hysteresis while already on an ear call so natural talking head-nods/gestures (d=0.27..0.36m, dz=-0.15..-0.24m)
                // never drop phone_at_ear and mistakenly blow off their arm instead of their head (chest texting is d>=0.42m, dz<=-0.35m).
                if (vis_now && !vis_two_h && el >= 350ULL && (ppos.x != 0.0f || ppos.y != 0.0f || ppos.z != 0.0f)) {
                    const Vector3 head_p = get_ped_head_pos(a.ped, a.last_pos);
                    const float edx = ppos.x - head_p.x, edy = ppos.y - head_p.y, edz = ppos.z - head_p.z;
                    const float ear_max_d = a.phone_at_ear ? 0.38f : 0.32f;
                    const float ear_min_dz = a.phone_at_ear ? -0.26f : -0.20f;
                    const bool near_ear_now = ((edx * edx + edy * edy + edz * edz) <= (ear_max_d * ear_max_d)) &&
                                              (ppos.z >= (head_p.z + ear_min_dz));
                    if (near_ear_now) {
                        a.last_ear_vis_ms = now_ms;
                        if (!a.phone_at_ear) {
                            a.ear_reached_ms = now_ms;
                            // Immediately cut off their native 3D ringing phone the instant they answer it to their ear!
                            stop_ped_native_ringtone_seh(a.ped);
                            stop_ped_incoming_ringtone_if_owner(a.ped.b);
                            if (g_log) {
                                g_log("ihack: ped 0x%llX answered & raised phone to ear/head (d=%.2fm dz=%.2fm, rings=%u)",
                                      (unsigned long long)a.ped.b, std::sqrt(edx * edx + edy * edy + edz * edz), edz,
                                      static_cast<unsigned>(a.ring_bursts));
                            }
                        }
                        a.phone_at_ear = true;
                        a.two_handed_phone = false;
                        if (!a.ear_hold_ensured) {
                            a.ear_hold_ensured = true;
                            // Clamp detonation window to 1.25s..1.70s once the phone physically reaches their ear so they
                            // speak their greeting line and detonate cleanly BEFORE short ~2.0s ambient call clips hang up!
                            if (el < 8500ULL) {
                                if (a.detonate_at_ms < now_ms + 1250ULL) {
                                    a.detonate_at_ms = now_ms + 1250ULL;
                                } else if (a.detonate_at_ms > now_ms + 1700ULL) {
                                    a.detonate_at_ms = now_ms + 1550ULL;
                                }
                            }
                        }
                    } else if (a.phone_at_ear && a.last_ear_vis_ms != 0ULL && (now_ms - a.last_ear_vis_ms) >= 260ULL) {
                        // Ped lowered the phone back down from their ear -> switch back to hand/arm region!
                        a.phone_at_ear = false;
                    }
                }
            }
            // Trigger the game's own native 3D ped ringtone (0x0588C360 Ring_Loop via audPedPhoneAudioEntity)
            // directly on the pedestrian — 100% genuine RAGE 3D spatialization, reverb, and occlusion (zero custom WAV audio!)
            if (a.phone_mode == kPhoneModeCallEar && !a.phone_at_ear && !incapped_now && a.ring_bursts == 0u &&
                el >= 220ULL && a.detonate_at_ms > now_ms + 1000ULL) {
                a.ring_bursts = 1u;
                a.last_ring_ping_ms = now_ms;
                const bool ring_ok = start_ped_native_ringtone_seh(a.ped);
                if (g_log) {
                    g_log("ihack: triggered NATIVE 3D ped ringtone on 0x%llX (ok=%d)",
                          (unsigned long long)a.ped.b, ring_ok ? 1 : 0);
                }
            }
            // Phone-call conversation speech: once the phone reaches their ear (150ms), play the game's native phone-call
            // conversation lines (from PickScenarioSpeech 0x05426B00 on their ear-call preset, plus natural follow-up line)!
            if (a.phone_at_ear && !incapped_now) {
                if (!a.said_hello && (a.ear_reached_ms == 0ULL || (now_ms - a.ear_reached_ms) >= 150ULL)) {
                    a.said_hello = true;
                    a.last_speech_ms = now_ms;
                    if (play_ped_natural_phone_chatter_seh(game_base, a.ped, player_ped, static_cast<uint32_t>(a.scen_hash), false)) {
                        a.speech_lines_played = 1u;
                    }
                } else if (a.said_hello && a.speech_lines_played < 2u &&
                           (now_ms - a.last_speech_ms) >= 1650ULL &&
                           a.detonate_at_ms > now_ms + 1100ULL &&
                           AUDIO::IS_ANY_SPEECH_PLAYING(a.ped) == FALSE) {
                    a.last_speech_ms = now_ms;
                    a.speech_lines_played = 2u;
                    (void)play_ped_natural_phone_chatter_seh(game_base, a.ped, player_ped, static_cast<uint32_t>(a.scen_hash), true);
                }
            }
            if (a.phone_at_ear) {
                a.last_pos = get_ped_head_pos(a.ped, a.last_pos);
            } else {
                a.last_pos = (a.hand == 2) ? get_ped_left_hand_pos(a.ped, a.last_pos) : get_ped_phone_hand_pos(a.ped, a.last_pos);
            }
        }
        if (now_ms >= a.detonate_at_ms) {
            if (exists) stop_ped_native_ringtone_seh(a.ped);
            stop_ped_incoming_ringtone_if_owner(a.ped.b);
            int bone_idx = -1;
            bool native_gore_ok = false;
            int hand = a.hand;
            Vector3 boom_pos = a.last_pos;
            bool phone_actually_out = a.phone_drawn;
            bool detonate_head = false;
            bool two_handed_at_det = a.two_handed_phone;
            bool left_leg = false;
            bool both_legs = false;
            float dbg_det_d = -1.0f;
            float dbg_det_dz = 0.0f;
            int dbg_vis_det = 0;
            int dbg_eq_det = 0;
            if (exists) {
                int vis_h_now = 0;
                bool vis_two_now = false;
                Vector3 phone_pos{};
                Entity phone_obj{};
                const bool vis_phone_at_det = ped_holds_visible_phone(game_base, a.ped, &vis_h_now, &phone_pos, &phone_obj, &vis_two_now, a.ever_phone_drawn);
                const int eq_hand_at_det = get_ped_equipped_phone_hand_seh(game_base, a.ped, nullptr, nullptr, nullptr);
                dbg_vis_det = vis_phone_at_det ? 1 : 0;
                dbg_eq_det = eq_hand_at_det;
                const bool recently_held = (a.last_vis_phone_ms != 0ULL && (now_ms - a.last_vis_phone_ms) <= 220ULL);
                if (vis_phone_at_det) {
                    phone_actually_out = true;
                    hand = vis_h_now;
                    two_handed_at_det = vis_two_now;
                } else if (eq_hand_at_det != 0 && recently_held) {
                    phone_actually_out = true;
                    hand = eq_hand_at_det;
                } else {
                    // Phone is NOT in hand at detonation time (ped put it away in pocket or never pulled it out) -> LEG gore!
                    phone_actually_out = false;
                    two_handed_at_det = false;
                }
                if (hand == 0) hand = 1;
                a.hand = static_cast<uint8_t>(hand);

                if (phone_actually_out) {
                    const Vector3 head_p = get_ped_head_pos(a.ped, a.last_pos);
                    const Vector3 cur_hand_p = (vis_phone_at_det && (phone_pos.x != 0.0f || phone_pos.y != 0.0f || phone_pos.z != 0.0f))
                        ? phone_pos
                        : ((hand == 2) ? get_ped_left_hand_pos(a.ped, a.last_pos) : get_ped_phone_hand_pos(a.ped, a.last_pos, &bone_idx));
                    const float hdx = cur_hand_p.x - head_p.x, hdy = cur_hand_p.y - head_p.y, hdz = cur_hand_p.z - head_p.z;
                    dbg_det_d = std::sqrt(hdx * hdx + hdy * hdy + hdz * hdz);
                    dbg_det_dz = hdz;
                    const float max_ear_d = a.phone_at_ear ? 0.38f : 0.32f;
                    const float min_ear_dz = a.phone_at_ear ? -0.26f : -0.20f;
                    const bool phone_near_head = vis_phone_at_det && !two_handed_at_det &&
                                                 (dbg_det_d <= max_ear_d) &&
                                                 (hdz >= min_ear_dz);
                    const bool recently_at_ear = (a.last_ear_vis_ms != 0ULL && (now_ms - a.last_ear_vis_ms) <= 320ULL);
                    // STRICT LIVE check: ONLY blow off the head if the phone is CURRENTLY at ear/jaw height right now!
                    detonate_head = phone_near_head || (!vis_phone_at_det && eq_hand_at_det != 0 && recently_at_ear);
                    boom_pos = detonate_head ? head_p : cur_hand_p;
                } else {
                    // Ped decided not to pull their phone out (kept their animation / pocketed / seated / fleeing) ->
                    // randomized full leg dismemberment (no ankle-only parts!): ~35% BOTH legs, ~33% LEFT leg, ~32% RIGHT leg!
                    LARGE_INTEGER qpc_leg{};
                    QueryPerformanceCounter(&qpc_leg);
                    uint32_t leg_rng = static_cast<uint32_t>(qpc_leg.LowPart) ^
                                       static_cast<uint32_t>(a.ped.b ^ (a.ped.b >> 32)) ^
                                       static_cast<uint32_t>(now_ms * 0x9E3779B9u);
                    leg_rng ^= (leg_rng >> 16);
                    leg_rng *= 0x85EBCA6Bu;
                    leg_rng ^= (leg_rng >> 13);
                    const uint32_t leg_pick = leg_rng % 100u;
                    if (leg_pick < 35u) {
                        both_legs = true;
                        const Vector3 ll = get_ped_leg_pos(a.ped, true, a.last_pos);
                        const Vector3 rl = get_ped_leg_pos(a.ped, false, a.last_pos);
                        boom_pos = Vector3{0.5f * (ll.x + rl.x), 0.5f * (ll.y + rl.y), 0.5f * (ll.z + rl.z)};
                    } else {
                        left_leg = (leg_pick < 68u);
                        boom_pos = get_ped_leg_pos(a.ped, left_leg, a.last_pos);
                    }
                }

                // Destroy any attached phone prop synchronously with detonation blast so it never remains floating
                if (!phone_obj.valid()) {
                    uint8_t* eq_cobj_a = nullptr;
                    uint8_t* eq_cobj_b = nullptr;
                    if (get_ped_equipped_phone_hand_seh(game_base, a.ped, &eq_cobj_a, nullptr, &eq_cobj_b) != 0) {
                        if (!c_entity_to_script_guid_seh(eq_cobj_a, phone_obj) && eq_cobj_b) {
                            c_entity_to_script_guid_seh(eq_cobj_b, phone_obj);
                        }
                    }
                }
                if (phone_obj.valid() && ENTITY::DOES_ENTITY_EXIST(phone_obj) != FALSE) {
                    ENTITY::SET_ENTITY_VISIBLE(phone_obj, FALSE);
                    ENTITY::DETACH_ENTITY(phone_obj, FALSE, FALSE);
                    ENTITY::SET_ENTITY_AS_MISSION_ENTITY(phone_obj, TRUE, TRUE);
                    ENTITY::DELETE_ENTITY(reinterpret_cast<Any>(&phone_obj));
                }
                if (PED::IS_PED_IN_ANY_VEHICLE(a.ped, TRUE, FALSE, FALSE) == FALSE) {
                    TASK::CLEAR_PED_TASKS_IMMEDIATELY(a.ped, FALSE, FALSE);
                }
                ENTITY::SET_ENTITY_INVINCIBLE(a.ped, FALSE);
                ENTITY::SET_ENTITY_CAN_BE_DAMAGED(a.ped, TRUE);
                ENTITY::SET_ENTITY_PROOFS(a.ped, 0, FALSE);
                PED::SET_PED_CAN_RAGDOLL(a.ped, TRUE);
                PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(a.ped, FALSE);
                unmute_ped_vocal_audio(a.ped);
                if (!detonate_head) {
                    AUDIO::PLAY_PAIN(a.ped, 8, 1.0f, FALSE, FALSE);
                }
                PED::CLEAR_RAGDOLL_BLOCKING_FLAGS(a.ped, 0xFFFFFu);
            }
            // Fire explosion, crowd panic, native gore dismemberment (head / arm / leg / both legs), blood pools, and terminal state on the exact same tick!
            // CRITICAL: Shield `a.ped` from FIRE::ADD_EXPLOSION's own uncontrolled full-body/head explosive gore so
            // EXP_TAG_GRENADE NEVER randomly decapitates a ped whose phone was in their hand or pocket!
            trigger_crowd_panic(player_ped, boom_pos, now_ms, a.ped);
            if (exists) {
                force_ped_native_gore_flags_seh(game_base, a.ped, detonate_head);
                ENTITY::SET_ENTITY_INVINCIBLE(a.ped, TRUE);
                ENTITY::SET_ENTITY_CAN_BE_DAMAGED(a.ped, FALSE);
            }
            const uint32_t blast_mode = g_phone_blast_type.load(std::memory_order_relaxed) & 1u;
            if (blast_mode == 1u) {
                // Compact: EXP_TAG_GRENADE (0) at 0.16x scale (~0.96m radius, >5x smaller visual fireball, full native 3D sound)
                FIRE::ADD_EXPLOSION(boom_pos, 0, 0.16f, TRUE, FALSE, 0.10f);
                FIRE::STOP_FIRE_IN_RANGE(boom_pos, 3.0f);
                g_pending_extinguishes.push_back({boom_pos, now_ms + 550ULL});
            } else {
                // Heavy: EXP_TAG_GRENADE (0) at 0.85x scale (~5.1m full dramatic blast)
                FIRE::ADD_EXPLOSION(boom_pos, 0, 0.85f, TRUE, FALSE, 0.30f);
            }
            if (exists) {
                ENTITY::SET_ENTITY_INVINCIBLE(a.ped, FALSE);
                ENTITY::SET_ENTITY_CAN_BE_DAMAGED(a.ped, TRUE);
                ENTITY::SET_ENTITY_PROOFS(a.ped, 0, FALSE);
            }
            const char* gore_kind_str = "NONE";
            if (exists) {
                if (!phone_actually_out) {
                    if (both_legs) {
                        const bool ok_l = explode_ped_leg_native(game_base, a.ped, player_ped, true, now_ms);
                        const bool ok_r = explode_ped_leg_native(game_base, a.ped, player_ped, false, now_ms);
                        native_gore_ok = ok_l || ok_r;
                        gore_kind_str = (ok_l && ok_r) ? "BOTH_LEGS" : (ok_l ? "LEFT_LEG" : "RIGHT_LEG");
                        adapter::natives::apply_ped_gore_damage_overlay(a.ped, 4, 0.82f, 0.50f, 1.0f);
                        adapter::natives::apply_ped_gore_damage_overlay(a.ped, 5, 0.82f, 0.50f, 1.0f);
                        adapter::natives::apply_ped_gore_damage_overlay(a.ped, 0, 0.72f, 0.35f, 0.90f);
                    } else {
                        bool leg_side = left_leg;
                        native_gore_ok = explode_ped_leg_native(game_base, a.ped, player_ped, leg_side, now_ms);
                        if (!native_gore_ok) {
                            leg_side = !leg_side;
                            native_gore_ok = explode_ped_leg_native(game_base, a.ped, player_ped, leg_side, now_ms);
                        }
                        gore_kind_str = leg_side ? "LEFT_LEG" : "RIGHT_LEG";
                        adapter::natives::apply_ped_gore_damage_overlay(a.ped, leg_side ? 4 : 5, 0.78f, 0.50f, 1.0f);
                        adapter::natives::apply_ped_gore_damage_overlay(a.ped, 0, 0.65f, 0.35f, 0.85f);
                    }
                } else if (detonate_head) {
                    // Knock off police hats, helmets, glasses, and headgear before head gore so headgear never blocks or hides decapitation!
                    PED::KNOCK_OFF_PED_PROP(a.ped, TRUE, TRUE, TRUE, TRUE);
                    native_gore_ok = explode_ped_head_native(game_base, a.ped, player_ped, now_ms);
                    gore_kind_str = "HEAD";
                    adapter::natives::apply_ped_gore_damage_overlay(a.ped, 1, 0.85f, 0.50f, 1.0f);
                    adapter::natives::apply_ped_gore_damage_overlay(a.ped, 0, 0.78f, 0.72f, 0.95f);
                } else {
                    bool both_arms = false;
                    bool left = (hand == 2);
                    if (two_handed_at_det) {
                        LARGE_INTEGER qpc_arm_det{};
                        QueryPerformanceCounter(&qpc_arm_det);
                        const uint32_t arm_pick = (static_cast<uint32_t>(qpc_arm_det.LowPart) ^
                                                   static_cast<uint32_t>(a.ped.b ^ (a.ped.b >> 32))) % 100u;
                        if (arm_pick < 60u) {
                            both_arms = true;
                        } else {
                            left = (arm_pick < 80u);
                        }
                    }
                    if (both_arms) {
                        const bool ok_l = explode_ped_arm_native(game_base, a.ped, player_ped, true, now_ms);
                        const bool ok_r = explode_ped_arm_native(game_base, a.ped, player_ped, false, now_ms);
                        native_gore_ok = ok_l || ok_r;
                        gore_kind_str = (ok_l && ok_r) ? "BOTH_ARMS" : (ok_l ? "LEFT_ARM" : "RIGHT_ARM");
                        adapter::natives::apply_ped_gore_damage_overlay(a.ped, 2, 0.82f, 0.50f, 1.0f);
                        adapter::natives::apply_ped_gore_damage_overlay(a.ped, 3, 0.82f, 0.50f, 1.0f);
                        adapter::natives::apply_ped_gore_damage_overlay(a.ped, 0, 0.76f, 0.55f, 0.90f);
                    } else {
                        native_gore_ok = explode_ped_arm_native(game_base, a.ped, player_ped, left, now_ms);
                        gore_kind_str = left ? "LEFT_ARM" : "RIGHT_ARM";
                        adapter::natives::apply_ped_gore_damage_overlay(a.ped, left ? 2 : 3, 0.78f, 0.50f, 1.0f);
                        adapter::natives::apply_ped_gore_damage_overlay(a.ped, 0, 0.72f, 0.55f, 0.85f);
                    }
                }
                GRAPHICS::_ADD_BLOOD_POOL(boom_pos, FALSE);
                GRAPHICS::_ADD_BLOOD_POOLS_FOR_PED(a.ped);
                ENTITY::SET_ENTITY_HEALTH(a.ped, 0, player_ped, FALSE, FALSE);
                const float up_imp = (!phone_actually_out) ? (both_legs ? 2.8f : 2.4f) : 1.8f;
                const Vector3 ped_c_imp = ENTITY::GET_ENTITY_COORDS(a.ped, TRUE);
                float kx = ped_c_imp.x - boom_pos.x, ky = ped_c_imp.y - boom_pos.y;
                const float klen = std::sqrt(kx * kx + ky * ky);
                const float horiz_imp = (blast_mode == 1u) ? 1.6f : 3.2f;
                if (klen > 0.02f) {
                    kx = (kx / klen) * horiz_imp;
                    ky = (ky / klen) * horiz_imp;
                } else {
                    kx = 0.0f; ky = 0.0f;
                }
                ENTITY::APPLY_FORCE_TO_ENTITY(a.ped, 1, Vector3{kx, ky, up_imp}, Vector3{0.0f, 0.0f, 0.0f}, 0, FALSE, TRUE, TRUE, FALSE, TRUE);
            }
            if (g_log) {
                g_log("ihack: DETONATED ped phone 0x%llX drawn=%d vis=%d eq=%d ear=%d d=%.2fm dz=%.2fm blast=%s region=%s at (%.1f, %.1f, %.1f) [gore_ok=%d]",
                      (unsigned long long)a.ped.b, phone_actually_out ? 1 : 0,
                      dbg_vis_det, dbg_eq_det, a.phone_at_ear ? 1 : 0, dbg_det_d, dbg_det_dz,
                      blast_mode ? "Compact" : "Heavy", gore_kind_str,
                      boom_pos.x, boom_pos.y, boom_pos.z, native_gore_ok ? 1 : 0);
            }
            const Entity det_ped = a.ped;
            const uintptr_t det_cped = a.cped_ptr;
            record_ped_virus_immune(det_ped, det_cped, now_ms);
            g_armed_ped_phones.erase(g_armed_ped_phones.begin() + static_cast<ptrdiff_t>(i));
            // iHack Virus Mode detonation burst: infect nearby living pedestrians within 24.0m of the blast!
            if (g_virus_mode.load(std::memory_order_relaxed)) {
                (void)spread_ped_phone_virus(game_base, det_ped, player_ped, boom_pos, 24.0f, 6, now_ms);
            }
            continue;
        }
        ++i;
    }

    // Native in-engine 3D ringtone (0x0588C360 Ring_Loop) is driven directly by the ped's audPedPhoneAudioEntity above;
    // keep custom HWAVEOUT ringtone worker permanently idle.
    g_ring3d.active.store(false, std::memory_order_release);
    g_ring3d.target_gain.store(0.0f, std::memory_order_relaxed);
    g_active_ringtone_ped_hi   = 0;
    g_active_ringtone_until_ms = 0;
    g_active_ringtone_atten    = 0.0f;
    // iHack Virus Mode rapid proximity contagion: every 130ms, any hacked ped (armed >= 110ms) spreads the virus
    // to nearby living pedestrians within 17.5m across sidewalks, intersections, storefronts, and venues!
    static ULONGLONG s_last_virus_tick_ms = 0;
    if (g_virus_mode.load(std::memory_order_relaxed) && !g_armed_ped_phones.empty() &&
        (now_ms - s_last_virus_tick_ms) >= 130ULL) {
        s_last_virus_tick_ms = now_ms;
        struct CarrierSnap { Entity ped; Vector3 pos; };
        CarrierSnap carriers[28]{};
        int n_carriers = 0;
        for (const auto& ap : g_armed_ped_phones) {
            if (n_carriers >= 28) break;
            if ((now_ms - ap.armed_at_ms) < 110ULL) continue;
            if (!ap.ped.valid() || ENTITY::DOES_ENTITY_EXIST(ap.ped) == FALSE || ENTITY::IS_ENTITY_DEAD(ap.ped) != FALSE) continue;
            carriers[n_carriers++] = CarrierSnap{ap.ped, ENTITY::GET_ENTITY_COORDS(ap.ped, TRUE)};
        }
        int total_new = 0;
        for (int ci = 0; ci < n_carriers && total_new < 6 && g_armed_ped_phones.size() < 28u; ++ci) {
            total_new += spread_ped_phone_virus(game_base, carriers[ci].ped, player_ped,
                                                carriers[ci].pos, 17.5f, 6 - total_new, now_ms);
        }
    }
}

bool project_world(const Vector3& w, float& sx, float& sy) {
    float x = -1.0f, y = -1.0f;
    BOOL on = GRAPHICS::GET_SCREEN_COORD_FROM_WORLD_COORD(
        w, reinterpret_cast<Any>(&x), reinterpret_cast<Any>(&y));
    if (on == FALSE || !std::isfinite(x) || !std::isfinite(y)) return false;
    if (x < -0.15f || x > 1.15f || y < -0.15f || y > 1.15f) return false;
    sx = x;
    sy = y;
    return true;
}

static bool try_c_entity_to_guid_seh(uint8_t* c_ent, Entity& out_ent) {
    out_ent = Entity{};
    if (!c_ent || !has_script_guid_headroom_seh(128u)) return false;
    const auto& api_g = adapter::api();
    if (!api_g.entity_to_guid) return false;
    __try {
        alignas(16) uint64_t raw_g[2]{0, 0};
        api_g.entity_to_guid(c_ent, raw_g, 2u);
        out_ent.a = raw_g[0];
        out_ent.b = raw_g[1];
        return out_ent.valid();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_ent = Entity{};
        return false;
    }
}

// Exact zero-allocation mirror of AUDIO::_GET_ENTITY_RADIO_STATION (0x04C08790) operating directly on CEntity*.
// NEVER allocates a fwScriptGuid slot, so scanning 1,000+ clutter props in dense buildings/courtyards can NEVER
// exhaust the fixed-size script GUID pool (which previously caused int3 crashes at game+0xD3BBEF!).
static uint32_t query_cent_station_hash_no_guid_seh(uint8_t* c_ent) {
    if (!c_ent || reinterpret_cast<uintptr_t>(c_ent) < 0x10000ull) return 0;
    const auto& api_q = adapter::api();
    __try {
        uint64_t station_ptr = 0;
        alignas(16) uint8_t em_ref[16] = {};
        if (api_q.get_emitter_ref && api_q.get_emitter_st && api_q.get_emitter_ref(c_ent, em_ref) != 0) {
            alignas(16) VehTuneCmd cur{};
            api_q.get_emitter_st(&cur, em_ref);
            station_ptr = cur.station_ptr;
        } else if (api_q.get_radio_ro) {
            // MUST use read-only get_radio_ro (0x01BE5130, exact mirror of AUDIO::_GET_ENTITY_RADIO_STATION+0x64)!
            // Calling get_veh_audio (0x0183B4C0) on non-radio CObjects allocates brand-new audio entities in the
            // game's fixed pool via 0x00224590 -> 0x0052A0C0, exhausting the pool (int3 at game+0x18CEED) and crashing!
            void* r_aud = api_q.get_radio_ro(c_ent);
            if (r_aud && reinterpret_cast<uintptr_t>(r_aud) >= 0x10000ull) {
                station_ptr = *reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(r_aud) + 0x1C0);
            }
        }
        if (station_ptr < 0x10000ull || station_ptr >= 0x00007FFFFFFFFFFFull) return 0;
        const uint64_t meta = *reinterpret_cast<const uint64_t*>(station_ptr + 0x360);
        if (meta < 0x10000ull || meta >= 0x00007FFFFFFFFFFFull) return 0;
        return *reinterpret_cast<const uint32_t*>(meta + 0x08);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static bool is_pos_hijacked_radio_prop(const Vector3& ep) {
    for (const auto& h : g_hijacked_ents) {
        if (h.kind != SourceKind::RadioProp || !h.has_pos) continue;
        const float dx = h.pos.x - ep.x, dy = h.pos.y - ep.y, dz = h.pos.z - ep.z;
        if ((dx * dx + dy * dy + dz * dz) < (0.55f * 0.55f)) return true;
    }
    return false;
}

bool is_entity_hijacked(uint64_t lo, uint64_t hi, const Vector3* pos = nullptr) {
    for (const auto& h : g_hijacked_ents) {
        if (h.lo == lo && h.hi == hi) return true;
        if (pos && h.kind == SourceKind::RadioProp && h.has_pos) {
            const float dx = h.pos.x - pos->x, dy = h.pos.y - pos->y, dz = h.pos.z - pos->z;
            if ((dx * dx + dy * dy + dz * dz) < 0.85f) return true;
        }
    }
    return false;
}

void set_entity_hijacked(uintptr_t game_base, uint64_t lo, uint64_t hi, SourceKind kind, bool hijack, const Vector3* pos = nullptr, const Vector3* ped_pos = nullptr) {
    const uint32_t tgt_hash = ihack_entity_target_hash();
    Vector3 ep{};
    bool have_ep = false;
    if (pos) {
        ep = *pos;
        have_ep = true;
    } else {
        Entity e{lo, hi};
        if (e.valid() && ENTITY::DOES_ENTITY_EXIST(e) != FALSE) {
            ep = ENTITY::GET_ENTITY_COORDS(e, TRUE);
            have_ep = true;
        }
    }
    // If a RadioProp's transient handle expired before RB-hold finished, do a single-frame fresh
    // ItemSet scan around ped_pos, tune while the ItemSet is live, then immediately destroy it.
    int live_tmp_iset = 0;
    if (kind == SourceKind::RadioProp && have_ep) {
        Entity cur_e{lo, hi};
        if (!cur_e.valid() || ENTITY::DOES_ENTITY_EXIST(cur_e) == FALSE) {
            float best_d2 = 16.0f;
            bool resolved = false;
            auto check_obj = [&](Entity obj) {
                if (!obj.valid() || ENTITY::DOES_ENTITY_EXIST(obj) == FALSE) return;
                const Vector3 op = ENTITY::GET_ENTITY_COORDS(obj, TRUE);
                const float dx = op.x - ep.x, dy = op.y - ep.y, dz = op.z - (ep.z - 0.45f);
                const float d2 = dx * dx + dy * dy + dz * dz;
                const uint32_t st = entity_station_safe(game_base, obj.a, obj.b);
                const bool has_radio = (st != 0 && st != 0x077E9145u && st != 0xFFFFFFFFu);
                if (has_radio && d2 < best_d2) {
                    best_d2 = d2;
                    lo = obj.a;
                    hi = obj.b;
                    resolved = true;
                }
            };
            for (const auto& o : fm::radio_objects_list()) {
                check_obj(Entity{o.lo, o.hi});
            }
            if (!resolved && ped_pos) {
                std::vector<RawWorldPropCand> res_cands(256);
                const int n_res = collect_nearby_world_props_seh(game_base, ep, 6.0f, res_cands.data(), 256, true);
                uint8_t* best_cent = nullptr;
                for (int i = 0; i < n_res; ++i) {
                    if (res_cands[i].etype != 4 || !res_cands[i].c_ent) continue;
                    const uint32_t st = query_cent_station_hash_no_guid_seh(res_cands[i].c_ent);
                    const bool has_radio = (st != 0 && st != 0x077E9145u && st != 0xFFFFFFFFu);
                    if (!has_radio) continue;
                    const Vector3& op = res_cands[i].pos;
                    const float dx = op.x - ep.x, dy = op.y - ep.y, dz = op.z - (ep.z - 0.45f);
                    const float d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < best_d2) {
                        best_d2 = d2;
                        best_cent = res_cands[i].c_ent;
                    }
                }
                if (best_cent) {
                    Entity obj{};
                    if (try_c_entity_to_guid_seh(best_cent, obj) && obj.valid()) {
                        lo = obj.a;
                        hi = obj.b;
                        resolved = true;
                    }
                }
            }
            if (g_log) {
                g_log("ihack: fresh-iset resolve prop resolved=%d d=%.2fm", resolved ? 1 : 0, std::sqrt(best_d2));
            }
        }
    }
    auto matches = [&](const HijackedEntity& h) -> bool {
        if (h.lo == lo && h.hi == hi) return true;
        if (have_ep && kind == SourceKind::RadioProp && h.kind == SourceKind::RadioProp && h.has_pos) {
            const float dx = h.pos.x - ep.x, dy = h.pos.y - ep.y, dz = h.pos.z - ep.z;
            if ((dx * dx + dy * dy + dz * dz) < 0.85f) return true;
        }
        return false;
    };
    if (hijack) {
        for (auto& h : g_hijacked_ents) {
            if (matches(h)) {
                h.lo = lo;
                h.hi = hi;
                if (have_ep) { h.pos = ep; h.has_pos = true; }
                change_entity_station_safe(game_base, lo, hi, tgt_hash, kind == SourceKind::Vehicle, &h.orig_station_ptr);
                if (live_tmp_iset != 0 && ITEMSET::IS_ITEMSET_VALID(live_tmp_iset) != FALSE) {
                    ITEMSET::DESTROY_ITEMSET(live_tmp_iset);
                }
                return;
            }
        }
        uint32_t orig = entity_station_safe(game_base, lo, hi);
        if (orig == fm::kCustomHash || orig == tgt_hash) orig = 0;
        uint64_t orig_ptr = 0;
        const bool ok = change_entity_station_safe(game_base, lo, hi, tgt_hash, kind == SourceKind::Vehicle, &orig_ptr);
        const uint32_t after = entity_station_safe(game_base, lo, hi);
        if (g_log) {
            g_log("ihack: tune entity 0x%llX st 0x%08X -> 0x%08X (tgt=0x%08X ok=%d)",
                  (unsigned long long)lo, orig, after, tgt_hash, ok ? 1 : 0);
        }
        g_hijacked_ents.push_back({lo, hi, ep, have_ep, orig, orig_ptr, kind, GetTickCount64()});
    } else {
        for (size_t i = 0; i < g_hijacked_ents.size(); ++i) {
            if (matches(g_hijacked_ents[i])) {
                const uint32_t restore_st = (g_hijacked_ents[i].orig_station != 0 &&
                                             g_hijacked_ents[i].orig_station != fm::kCustomHash &&
                                             g_hijacked_ents[i].orig_station != tgt_hash)
                                                ? g_hijacked_ents[i].orig_station
                                                : 0x077E9145u; // OFF
                change_entity_station_safe(game_base, lo, hi, restore_st, kind == SourceKind::Vehicle, &g_hijacked_ents[i].orig_station_ptr);
                g_hijacked_ents.erase(g_hijacked_ents.begin() + static_cast<ptrdiff_t>(i));
                break;
            }
        }
    }
    if (live_tmp_iset != 0 && ITEMSET::IS_ITEMSET_VALID(live_tmp_iset) != FALSE) {
        ITEMSET::DESTROY_ITEMSET(live_tmp_iset);
    }
    std::vector<std::pair<uint64_t, uint64_t>> rlist;
    rlist.reserve(g_hijacked_ents.size());
    for (const auto& h : g_hijacked_ents) rlist.emplace_back(h.lo, h.hi);
    fm::song_hook_set_radios(rlist);
}

// ---- HUD Drawing Helpers --------------------------------------------------------------------
void draw_corner_brackets(float x0, float y0, float x1, float y1, float arm_w, float arm_h,
                          float thick_x, float thick_y, uint32_t col) {
    // Top-left
    drawRect(x0, y0, arm_w, thick_y, col);
    drawRect(x0, y0, thick_x, arm_h, col);
    // Top-right
    drawRect(x1 - arm_w, y0, arm_w, thick_y, col);
    drawRect(x1 - thick_x, y0, thick_x, arm_h, col);
    // Bottom-left
    drawRect(x0, y1 - thick_y, arm_w, thick_y, col);
    drawRect(x0, y1 - arm_h, thick_x, arm_h, col);
    // Bottom-right
    drawRect(x1 - arm_w, y1 - thick_y, arm_w, thick_y, col);
    drawRect(x1 - thick_x, y1 - arm_h, thick_x, arm_h, col);
}

void draw_fallback_note(float cx, float cy, float size_w, float size_h, uint32_t col) {
    drawRect(cx - size_w * 0.25f, cy + size_h * 0.10f, size_w * 0.30f, size_h * 0.24f, col);
    drawRect(cx - size_w * 0.02f, cy - size_h * 0.34f, size_w * 0.12f, size_h * 0.56f, col);
    drawRect(cx + size_w * 0.06f, cy - size_h * 0.34f, size_w * 0.24f, size_h * 0.14f, col);
}

void draw_scanner_hud(const std::vector<DetectedSource>& sources,
                      int locked_idx,
                      float hack_prog,
                      bool holding_hack,
                      bool holding_det,
                      bool unhack_mode,
                      bool car_card_open,
                      bool using_pad,
                      ULONGLONG lock_anim_ms,
                      ULONGLONG now_ms) {
    const float t_sec = float(now_ms % 60000ULL) * 0.001f;
    const float pulse = 0.5f + 0.5f * std::sin(t_sec * 5.2f);
    const float scan_bob = 0.0f;
    const bool have_lock = (locked_idx >= 0);
    const bool lock_hijacked = have_lock && sources[static_cast<size_t>(locked_idx)].hijacked;

    // Draw markers over nearby sources (radios/speakers ALWAYS show music icon, electronics show bolt, phones show phone)
    for (size_t i = 0; i < sources.size(); ++i) {
        const auto& s = sources[i];
        if (!s.on_screen) continue;
        const bool is_lock = (static_cast<int>(i) == locked_idx);
        const float anim_scale = is_lock ? (1.0f + 0.06f * pulse) : (0.96f + 0.04f * std::sin(t_sec * 4.0f + float(i)));
        const float iw = (is_lock ? 0.024f : 0.017f) * anim_scale;
        const float ih = iw * 1.7777f;
        const float my = s.sy + (s.virtual_pos ? scan_bob : 0.0f);
        const bool is_elec = (s.kind == SourceKind::ElectronicProp);
        const bool is_phone = (s.kind == SourceKind::PedPhone);
        const uint32_t brk_col = s.armed ? 0xFF3844FFu
                               : is_phone ? 0xFFBE2AFFu
                               : is_elec  ? 0xFF5C2AFFu
                               : s.hijacked ? 0x42FFBEFFu : (is_lock ? 0x28E6F5FFu : 0xD8F8FFA8u);

        const int tex = is_phone ? (s.armed ? g_tex_phone_armed : g_tex_phone)
                      : is_elec  ? g_tex_overload
                      : (s.hijacked ? g_tex_hacked : g_tex_music);
        if (tex >= 0) {
            drawImage(tex, s.sx - iw * 0.5f, my - ih * 0.5f, iw, 0.0f, (is_lock || s.armed) ? 0.96f : 0.76f);
        } else {
            drawRect(s.sx - iw * 0.5f, my - ih * 0.5f, iw, ih, 0x0B1520CCu);
            draw_fallback_note(s.sx, my, iw, ih, brk_col);
        }
        if (is_lock && holding_hack && hack_prog > 0.0f) {
            // Minimal animated audio waveform / overload bars pulsing directly under the locked icon
            const float p = std::clamp(hack_prog, 0.0f, 1.0f);
            constexpr int kBars = 9;
            static constexpr float kEnv[kBars] = {0.42f, 0.65f, 0.86f, 1.00f, 0.92f, 1.00f, 0.86f, 0.65f, 0.42f};
            static constexpr float kPhs[kBars] = {0.0f, 1.1f, 2.3f, 0.6f, 1.8f, 3.1f, 0.9f, 2.5f, 1.4f};
            const float bar_w = 0.0017f;
            const float bar_gap = 0.0014f;
            const float total_w = kBars * bar_w + (kBars - 1) * bar_gap;
            const float bx0 = s.sx - total_w * 0.5f;
            const float mid_y = my + ih * 0.5f + 0.013f;
            const float max_h = 0.016f;
            const uint32_t hi_col  = (holding_det || is_elec || is_phone) ? 0xFF5C2AFFu : (unhack_mode ? 0xFFB84DFFu : 0x42FFBEFFu);
            const uint32_t dim_col = 0xFFFFFF50u;
            for (int b = 0; b < kBars; ++b) {
                const float frac = float(b) / float(kBars - 1);
                const bool lit = (frac <= p + 0.04f);
                const float wave = 0.5f + 0.5f * std::sin(t_sec * 16.0f + kPhs[b] + float(b) * 0.55f);
                const float amp = kEnv[b] * (lit ? (0.45f + 0.55f * wave) : (0.20f + 0.22f * wave));
                const float bh = (std::max)(0.0028f, max_h * amp);
                const float bx = bx0 + float(b) * (bar_w + bar_gap);
                drawRect(bx, mid_y - bh * 0.5f, bar_w, bh, lit ? hi_col : dim_col);
            }
        } else if (s.armed) {
            const char* dev_lbl = (s.label && s.label[0]) ? s.label : (is_phone ? "CELLPHONE" : "OVERLOADING");
            drawText(dev_lbl, s.sx, my + ih * 0.5f + 0.002f, 0.0105f, 0xFF8888EEu, 1);
            char fuse_buf[16];
            std::snprintf(fuse_buf, sizeof(fuse_buf), "%.1fs", (std::max)(0.0f, s.fuse_rem_s));
            drawText(fuse_buf, s.sx, my + ih * 0.5f + 0.0135f, 0.0140f, 0xFF4444FFu, 1);
        } else {
            // Small device type label + distance in feet directly underneath each source icon
            const uint32_t txt_col = is_elec ? 0xFF8855EEu
                                   : (is_phone ? 0xFFD255EEu
                                   : (s.hijacked ? 0x5EFFC4EEu : (is_lock ? 0xFFFFFFFFu : 0xD8F8FFCCu)));
            const uint32_t sub_col = is_elec ? 0xFFB088CCu
                                   : (is_phone ? 0xFFE288CCu
                                   : (s.hijacked ? 0x88FFD8CCu : (is_lock ? 0xE8FCFFEEu : 0xB8E8F4AAu)));
            const char* dev_lbl = (s.label && s.label[0]) ? s.label : "DEVICE";
            drawText(dev_lbl, s.sx, my + ih * 0.5f + 0.002f,
                     is_lock ? 0.0110f : 0.0096f, sub_col, 1);
            const int ft = (std::max)(1, static_cast<int>(std::round(s.dist_m * 3.28084f)));
            char ft_buf[16];
            std::snprintf(ft_buf, sizeof(ft_buf), "%dft", ft);
            drawText(ft_buf, s.sx, my + ih * 0.5f + (is_lock ? 0.0135f : 0.0120f),
                     is_lock ? 0.0130f : 0.0112f, txt_col, 1);
        }
    }

    if (!car_card_open && have_lock) {
        // ("HACK PHONE" / "OVERLOAD" is now registered as a native HUD::_UI_PROMPT_* row in the bottom-right prompt stack!)
        (void)holding_det;
        (void)hack_prog;
        (void)using_pad;
    }

    (void)lock_anim_ms;
    (void)lock_hijacked;
}

} // namespace

void ihack_init(IHackLogFn log, const std::wstring& mod_dir) {
    g_log = log;
    g_mod_dir = mod_dir;
    g_tex_tried = false;
    g_tex_music = -1;
    g_tex_hacked = -1;
    g_tex_ihack_logo = -1;
    g_tex_overload = -1;
    g_tex_phone = -1;
    g_tex_phone_armed = -1;
    g_tex_btn_x = -1;
    g_tex_btn_r = -1;
    adapter::diag_log_active(g_log);
    if (!adapter::diag_has("no_ihack_hooks")) install_prompt_hook();
    if (!adapter::diag_has("no_patches")) adapter::patches::install_safezone_patches(g_log);
}

void ihack_shutdown() {
    shutdown_ringtone_3d_worker();
    close_gore_window_logged();
    adapter::patches::uninstall_safezone_patches();
    uninstall_prompt_hook();
    g_active.store(false);
    fm::world_mix_set_scanner_active(false);
    fm::world_mix_set_interior_hijack(false);
    fm::world_mix_clear_hijacked_emitters();
    fm::game_audio_set_ihack_venue_hijacked(false);
    g_hijacked_ents.clear();
    g_hijacked_statics.clear();
    g_armed_ped_phones.clear();
    g_armed_props.clear();
    g_detonated_props.clear();
    set_highlighted_object({});
    fm::song_hook_set_radios({});
}

void ihack_activate(bool from_phone) {
    g_activated_ms.store(GetTickCount64(), std::memory_order_release);
    g_reset_exit_keys = true;
    g_logged_scan_once = false;
    fm::world_mix_set_scanner_active(true);
    fm::text_hook_set_ihack_prompt(g_prompt_hijack_lbl);
    if (g_active.exchange(true)) {
        if (!from_phone) set_pending_waink(true);
        return;
    }
    g_applist_ready_ms = 0;
    g_last_close_enforce_ms = 0;
    // When launched from the phone tile, hk_EvPost already dispatched focus+launch on the UI thread;
    // for quick-launch, wait for WAiNK or APP_LIST to populate cleanly then launch WAiNK mode.
    set_pending_waink(!from_phone);
    g_reset_exit_keys = true;
    g_prompt_mode.store(-1, std::memory_order_relaxed);
    fm::rbf_phone_play_click_sound();
    if (g_log) {
        g_log("ihack: scanner activated (%s)", from_phone ? "phone app" : "quick-launch");
    }
}

void ihack_deactivate(bool close_phone) {
    fm::world_mix_set_scanner_active(false);
    set_highlighted_object({});
    set_pending_waink(false);
    g_quick_launch_armed_until_ms.store(0, std::memory_order_release);
    g_hold_up_until_ms.store(0, std::memory_order_release);
    g_applist_ready_ms = 0;
    g_prompt_mode.store(-1, std::memory_order_relaxed);
    // Never call HUD::_UI_PROMPT_* natives here: ihack_deactivate() can be invoked from the UI/event thread
    // (rbf_phone.cpp), where script-thread native calls are dropped and would orphan the prompt on screen!
    // Leave g_ihack_prompt_id intact so ihack_tick() on the script thread hides & deletes it cleanly on the next tick.
    g_ihack_prompt_label_state = -1;
    if (!g_active.exchange(false)) return;
    fm::rbf_phone_on_ihack_closed();
    if (close_phone) {
        fm::rbf_phone_exit_cellphone();
    }
    fm::rbf_phone_play_click_sound();
    if (g_log) g_log("ihack: scanner deactivated");
}

bool ihack_is_active() {
    return g_active.load(std::memory_order_acquire);
}

bool ihack_is_camera_open(uintptr_t game_base) {
    if (g_active.load(std::memory_order_acquire)) {
        return false;
    }
    // Never return rbf_phone_camera_open() without phone_up here: main.cpp gates rbf_phone_on_phone_closed() on
    // !ihack_is_camera_open() when phone_up == false, which previously created a circular latch where g_phone_camera_open
    // stayed true after putting the phone away and blocked SafeZone aiming/shooting until re-opening the phone UI!
    return (g_game_phone_task_up.load(std::memory_order_relaxed) && fm::rbf_phone_camera_open()) ||
           is_waink_camera_open_safe(game_base);
}

bool ihack_is_intercepting_waink() {
    if (g_active.load(std::memory_order_acquire) || g_pending_waink_flag.load(std::memory_order_acquire)) {
        return true;
    }
    const ULONGLONG armed_until = g_quick_launch_armed_until_ms.load(std::memory_order_acquire);
    return armed_until != 0 && GetTickCount64() < armed_until;
}

bool ihack_wants_hold_up() {
    const ULONGLONG until = g_hold_up_until_ms.load(std::memory_order_acquire);
    return until != 0 && GetTickCount64() < until;
}

uint64_t ihack_ms_since_activate() {
    const ULONGLONG t0 = g_activated_ms.load(std::memory_order_acquire);
    if (!t0) return 999999ULL;
    const ULONGLONG now = GetTickCount64();
    return (now >= t0) ? (now - t0) : 0ULL;
}

void ihack_set_detonation_seconds(uint32_t sec) {
    g_detonation_sec.store(std::clamp<uint32_t>(sec, 5u, 10u), std::memory_order_relaxed);
}

uint32_t ihack_get_detonation_seconds() {
    return std::clamp<uint32_t>(g_detonation_sec.load(std::memory_order_relaxed), 5u, 10u);
}

void ihack_set_phone_blast_type(uint32_t type) {
    g_phone_blast_type.store(type & 1u, std::memory_order_relaxed);
}

uint32_t ihack_get_phone_blast_type() {
    return g_phone_blast_type.load(std::memory_order_relaxed) & 1u;
}

void ihack_set_virus_mode(bool enabled) {
    g_virus_mode.store(enabled, std::memory_order_relaxed);
}

bool ihack_get_virus_mode() {
    return g_virus_mode.load(std::memory_order_relaxed);
}

int ihack_active_speaker_profile() {
    return g_active_speaker_profile.load(std::memory_order_relaxed);
}

float ihack_active_speaker_distance() {
    return g_active_speaker_dist.load(std::memory_order_relaxed);
}

bool ihack_is_game_paused() {
    return g_game_paused_flag.load(std::memory_order_relaxed) || adapter::is_audio_engine_paused();
}

static bool try_read_c_entity_world_cand_seh(uint8_t* sc_ent, const Vector3& ped_pos, RawWorldPropCand& out_cand) {
    if (!sc_ent) return false;
    const auto& api_s = adapter::api();
    if (!api_s.sector_to_world) return false;
    __try {
        alignas(16) float w4[4]{};
        api_s.sector_to_world(sc_ent + 0x70, w4);
        const float dx = w4[0] - ped_pos.x, dy = w4[1] - ped_pos.y, dz = w4[2] - ped_pos.z;
        out_cand = RawWorldPropCand{sc_ent, Vector3{w4[0], w4[1], w4[2]}, dx * dx + dy * dy + dz * dz, sc_ent[0x30]};
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void probe_sticky_detonate_state_seh(uintptr_t game_base, int32_t* out_det_cnt, int* out_has_det) {
    if (out_det_cnt) *out_det_cnt = -1;
    if (out_has_det) *out_has_det = -1;
    if (!game_base) return;
    __try {
        if (out_det_cnt) {
            *out_det_cnt = *reinterpret_cast<const int32_t*>(game_base + 0x09254968ull);
        }
        const auto& api_d = adapter::api();
        if (out_has_det && api_d.p_local_ped && *api_d.p_local_ped) {
            using HasDetFn = uint8_t(__fastcall*)(const void*);
            *out_has_det = reinterpret_cast<HasDetFn>(game_base + 0x053CF710ull)(*api_d.p_local_ped) ? 1 : 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Calls the game's own CProjectileManager::DetonateStickyBombsForPed (0x02568730, sole callee of 0x007B28BF)
// when the native DETONATE prompt (0xA87D41C1) stays stuck on D-Pad Right / throwable-action press!
static bool trigger_sticky_detonate_native_seh(uintptr_t game_base) {
    if (!game_base) return false;
    const auto& api_d = adapter::api();
    if (!api_d.p_local_ped) return false;
    __try {
        void* lp = *api_d.p_local_ped;
        if (!lp || reinterpret_cast<uintptr_t>(lp) < 0x10000ull) return false;
        using DetonateAllStickiesFn = void(__fastcall*)(void*);
        reinterpret_cast<DetonateAllStickiesFn>(game_base + 0x02568730ull)(lp);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void clear_stale_sticky_counter_seh(uintptr_t game_base) {
    if (!game_base) return;
    __try {
        auto* p_cnt = reinterpret_cast<int32_t*>(game_base + 0x09254968ull);
        if (*p_cnt > 0) *p_cnt = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool ihack_tick(uintptr_t game_base,
                Entity ped,
                bool in_veh,
                bool phone_up,
                bool block_quick_launch,
                uint16_t pad_buttons,
                double dt,
                uint64_t* out_hijacked_ent_lo,
                uint64_t* out_hijacked_ent_hi) {
    if (out_hijacked_ent_lo) *out_hijacked_ent_lo = 0;
    if (out_hijacked_ent_hi) *out_hijacked_ent_hi = 0;

    (void)phone_up;
    (void)block_quick_launch;
    const ULONGLONG now_ms = GetTickCount64();
    const bool have_ped = ped.valid() && ENTITY::DOES_ENTITY_EXIST(ped) != FALSE;

    constexpr bool diag_vanilla = false;
    constexpr bool diag_no_hooks = false;
    constexpr bool diag_no_scrub_player = false;
    constexpr bool diag_no_scrub_pool = false;

    {
        static int s_last_game_timer = 0;
        static int s_stall_ticks = 0;
        static ULONGLONG s_last_gt_advance_ms = 0;
        const int gt = MISC::GET_GAME_TIMER();
        if (gt != s_last_game_timer) {
            s_last_game_timer = gt;
            s_stall_ticks = 0;
            s_last_gt_advance_ms = now_ms;
        } else {
            ++s_stall_ticks;
        }
        const bool timer_stalled = (s_stall_ticks >= 2) && (s_last_gt_advance_ms != 0) && ((now_ms - s_last_gt_advance_ms) >= 35ULL);
        const bool paused = timer_stalled || adapter::is_audio_engine_paused();
        if (paused != g_game_paused_flag.exchange(paused, std::memory_order_relaxed) && g_log) {
            g_log("ihack: game paused=%d (game timer %d, aud_paused=%d)", paused ? 1 : 0, gt, adapter::is_audio_engine_paused() ? 1 : 0);
        }
    }
    // Track Hold D-Pad Down Expanded Radar / Floating Waypoint Markers HUD so we never fight its LB/RB/X/Right-Stick bindings
    static ULONGLONG s_dpad_down_hud_until_ms = 0;
    if ((pad_buttons & 0x0002u) != 0) {
        s_dpad_down_hud_until_ms = now_ms + 450ULL;
    }
    g_dpad_down_hud_flag.store(now_ms < s_dpad_down_hud_until_ms, std::memory_order_relaxed);
    {
        bool wp_hud = now_ms < s_dpad_down_hud_until_ms;
        if (!wp_hud && is_expanded_radar_open_seh()) wp_hud = true;
        g_waypoint_hud_flag.store(wp_hud, std::memory_order_relaxed);
        if (g_diag_mode.load(std::memory_order_relaxed) == 0) {
            adapter::patches::set_waypoint_hud_suspend(wp_hud);
        }
    }

    // Keep all SafeZones unflagged when not using phone/camera (weapons unlocked, equippable, aimable, club peds mortal & reactive!)
    static int s_prev_player_interior = -1;
    const int cur_player_interior = have_ped ? INTERIOR::GET_INTERIOR_FROM_ENTITY(ped) : 0;
    const bool entered_interior = (cur_player_interior != 0 && cur_player_interior != s_prev_player_interior);
    s_prev_player_interior = cur_player_interior;
    g_game_phone_task_up.store(phone_up, std::memory_order_relaxed);
    {
        uint32_t v134 = 0;
        uint8_t a9 = 0;
        const uint32_t cm = native_phone_camera_state_mask_safe(game_base, &v134, &a9);
        static uint32_t s_last_cm = 0xFFFFFFFFu;
        static bool s_last_pu = false;
        static std::atomic<int> s_cm_logs{80};
        if ((cm != s_last_cm || phone_up != s_last_pu) && s_cm_logs.fetch_sub(1) > 0 && g_log) {
            g_log("ihack: phone/camera state mask=0x%02X [viewfinder=%d waink_vf=%d cam_app=%d pip=%d task_a9&2=%d task_134=0x%X] phone_up=%d",
                  cm, (cm & 1u) ? 1 : 0, (cm & 2u) ? 1 : 0, (cm & 4u) ? 1 : 0, (cm & 8u) ? 1 : 0,
                  (cm & 16u) ? 1 : 0, v134, phone_up ? 1 : 0);
        }
        s_last_cm = cm;
        s_last_pu = phone_up;
    }
    const bool waink_or_cam_open = (phone_up && fm::rbf_phone_camera_open()) ||
                                   is_waink_camera_open_safe(game_base) ||
                                   is_native_phone_camera_app_open_safe(game_base);
    static ULONGLONG s_last_cam_or_phone_ms = 0;
    if (phone_up || waink_or_cam_open) {
        s_last_cam_or_phone_ms = now_ms;
    }
    const bool cam_or_phone_guard_raw = phone_up || waink_or_cam_open ||
        (s_last_cam_or_phone_ms != 0 && (now_ms - s_last_cam_or_phone_ms) < 350ULL);
    // A real weapon in hand (gun, melee, grenade/molotov) means the phone is NOT in use, regardless of what the
    // mobile-phone task flag reports (it can stay latched in this build and silently disabled all weapon unlocks).
    Hash held_w = 0;
    bool holding_any_weapon = false;
    bool holding_melee_weapon = false;
    if (have_ped && !g_active.load(std::memory_order_relaxed)) {
        held_w = WEAPON::_GET_PED_CURRENT_HELD_WEAPON(ped);
        holding_any_weapon = held_w != 0 && held_w != 0xA2719263u /*WEAPON_UNARMED*/;
        if (holding_any_weapon) {
            holding_melee_weapon = WEAPON::IS_WEAPON_MELEE_WEAPON(held_w) != FALSE;
        }
    }
    const bool player_in_melee_task = have_ped && (
        PED::IS_PED_IN_MELEE_COMBAT(ped) != FALSE ||
        PED::IS_PED_RUNNING_MELEE_TASK(ped) != FALSE);
    const bool player_in_melee = player_in_melee_task || (have_ped && (
        PED::IS_PED_RAGDOLL(ped) != FALSE ||
        PED::IS_PED_BEING_JACKED(ped) != FALSE));
    static ULONGLONG s_melee_hold_until_ms = 0;
    static ULONGLONG s_player_melee_attack_until_ms = 0;
    bool melee_input_now = false;
    if (have_ped && !phone_up && !waink_or_cam_open && !g_active.load(std::memory_order_relaxed) &&
        (!holding_any_weapon || holding_melee_weapon)) {
        static constexpr Hash kMeleeInitControls[] = {
            0x07CE1E61u, // INPUT_ATTACK
            0x91C9A817u, // INPUT_MELEE_ATTACK_LIGHT
            0x62E5C31Eu, // INPUT_MELEE_ATTACK_HEAVY
            0xB2F377E8u,
            0x215BD5F2u,
            0x72C288E6u,
        };
        for (Hash mc : kMeleeInitControls) {
            if (PAD::IS_CONTROL_PRESSED(0, mc) != FALSE) {
                melee_input_now = true;
                break;
            }
        }
    }
    if (player_in_melee_task || melee_input_now) {
        s_melee_hold_until_ms = now_ms + 650ULL;
    }
    if (melee_input_now) {
        s_player_melee_attack_until_ms = now_ms + 3500ULL;
    } else if (player_in_melee_task && now_ms < s_player_melee_attack_until_ms) {
        s_player_melee_attack_until_ms = now_ms + 1200ULL;
    }
    const bool player_melee_active = player_in_melee || (now_ms < s_melee_hold_until_ms);
    const bool player_initiated_melee = melee_input_now || (now_ms < s_player_melee_attack_until_ms);
    const bool cam_or_phone_guard = cam_or_phone_guard_raw && !holding_any_weapon && !player_melee_active;
    const bool allow_player_weap = !diag_vanilla && have_ped && !g_active.load(std::memory_order_relaxed) && !cam_or_phone_guard && !g_pending_waink;
    g_allow_player_weap_ctrl.store(allow_player_weap && !diag_no_hooks, std::memory_order_relaxed);
    {
        static int s_last_allow_state = -1;
        const int st = (allow_player_weap ? 1 : 0) | (phone_up ? 2 : 0) | (waink_or_cam_open ? 4 : 0) |
                       (g_active.load(std::memory_order_relaxed) ? 8 : 0) | (g_pending_waink ? 16 : 0) |
                       (holding_any_weapon ? 32 : 0) | (fm::rbf_phone_camera_open() ? 64 : 0) |
                       (is_waink_camera_open_safe(game_base) ? 128 : 0) |
                       (is_native_phone_camera_app_open_safe(game_base) ? 256 : 0);
        static std::atomic<int> s_allow_logs{60};
        if (((st & 1) != (s_last_allow_state & 1)) && s_allow_logs.fetch_sub(1) > 0 && g_log) {
            g_log("ihack: weap_ctrl=%d (phone_up=%d cam=%d[rbf=%d waink=%d native=%d] active=%d pending_waink=%d holding_weap=%d held=0x%08X)",
                  (st & 1) ? 1 : 0, (st & 2) ? 1 : 0, (st & 4) ? 1 : 0, (st & 64) ? 1 : 0, (st & 128) ? 1 : 0,
                  (st & 256) ? 1 : 0, (st & 8) ? 1 : 0, (st & 16) ? 1 : 0, (st & 32) ? 1 : 0, held_w);
        }
        s_last_allow_state = st;
    }
    // Throwables report as 'holstered' while held, so count them as armed explicitly; otherwise the club stays in
    // calm-venue mode and every SafeZone/interior throw gate keeps blocking aim & quick-throw.
    bool holding_throwable = false;
    if (holding_any_weapon) {
        const Hash grp = WEAPON::GET_WEAPONTYPE_GROUP(held_w);
        const bool holstered_now = WEAPON::_IS_PED_CURRENT_WEAPON_HOLSTERED(ped) != FALSE;
        // GROUP_THROWN (RDR-style 0x5C4C5883 / game-style 0xA00FC1E4), or any real weapon that the game reports as
        // 'holstered' while it is in hand (the observed signature of grenades/molotovs in this build).
        holding_throwable = (grp == 0x5C4C5883u || grp == 0xA00FC1E4u || holstered_now) &&
                            WEAPON::IS_WEAPON_A_GUN(held_w) == FALSE && WEAPON::IS_WEAPON_MELEE_WEAPON(held_w) == FALSE;
        static Hash s_last_held = 0xFFFFFFFFu;
        if (held_w != s_last_held) {
            s_last_held = held_w;
            if (g_log) g_log("ihack: held weapon 0x%08X group=0x%08X holstered=%d throwable=%d",
                             held_w, grp, holstered_now ? 1 : 0, holding_throwable ? 1 : 0);
        }
    }
    bool planted_sticky_native = false;
    if (have_ped) {
        const Vector3 sp = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
        planted_sticky_native = MISC::IS_PROJECTILE_TYPE_WITHIN_DISTANCE(sp, 0x25EAE03Cu /*WEAPON_STICKYBOMB*/, 250.0f, TRUE) != FALSE;
    }
    g_planted_sticky_native.store(planted_sticky_native, std::memory_order_relaxed);
    const bool planted_sticky_live = have_ped && local_ped_has_planted_sticky_seh();
    {
        static bool s_prev_thr = false;
        static bool s_prev_planted = false;
        const bool thr_now = holding_throwable && allow_player_weap;
        const bool planted_now = planted_sticky_live && allow_player_weap;
        if ((thr_now && !s_prev_thr) || (planted_now && !s_prev_planted && !thr_now)) {
            const uint32_t g = g_throwable_equip_gen.fetch_add(1, std::memory_order_relaxed) + 1;
            if (g_log) g_log("ihack: thr-trace gen=%u START (interior=%d) - %s",
                             g, cur_player_interior, thr_now ? "throwable equipped" : "planted sticky active");
        }
        s_prev_thr = thr_now;
        s_prev_planted = planted_now;
    }
    g_player_interior_id.store(cur_player_interior, std::memory_order_relaxed);
    g_holding_throwable_flag.store(holding_throwable && allow_player_weap, std::memory_order_relaxed);
    g_has_planted_sticky_flag.store(planted_sticky_live && allow_player_weap, std::memory_order_relaxed);
    {
        static bool s_prev_planted_log = false;
        if (planted_sticky_live != s_prev_planted_log && g_log) {
            g_log("ihack: planted-sticky detect -> %d (interior=%d weap_ctrl=%d)", planted_sticky_live ? 1 : 0,
                  cur_player_interior, allow_player_weap ? 1 : 0);
        }
        s_prev_planted_log = planted_sticky_live;
        static ULONGLONG s_sticky_seen_ms = 0;
        if (held_w == 0x25EAE03Cu) s_sticky_seen_ms = now_ms;
        g_sticky_recent_flag.store(s_sticky_seen_ms != 0 && (now_ms - s_sticky_seen_ms) < 25000ULL, std::memory_order_relaxed);
    }
    if (holding_throwable) {
        static constexpr Hash kThrowCtl[] = {0x07CE1E61u /*ATTACK*/, 0xF84FA74Fu /*AIM*/, 0x0AE69619u /*THROWABLE_ACTION*/,
                                             0x6F59B6C1u /*QUICK_THROW*/, 0x2BECBDECu /*QUICK_THROW_AIM*/};
        static uint8_t s_prev_mask = 0;
        uint8_t mask = 0;
        for (int i = 0; i < 5; ++i) if (PAD::IS_CONTROL_PRESSED(0, kThrowCtl[i]) != FALSE) mask |= (1u << i);
        if (mask != s_prev_mask && g_log) {
            g_log("ihack: [throwable held] controls pressed attack=%d aim=%d throwable_action=%d quick_throw=%d quick_throw_aim=%d",
                  (mask & 1) ? 1 : 0, (mask & 2) ? 1 : 0, (mask & 4) ? 1 : 0, (mask & 8) ? 1 : 0, (mask & 16) ? 1 : 0);
        }
        s_prev_mask = mask;
    }
    // Do NOT check _IS_PED_CURRENT_WEAPON_HOLSTERED here: bare-handed WEAPON_UNARMED ("Fists") reports holstered == FALSE
    // for 10..30s after crowd bumps or combat stance, which falsely dropped calm_venue_now and unflagged club patrons!
    const bool player_armed = allow_player_weap && holding_any_weapon;
    const bool pre_panic_active = (now_ms < g_panic_flee_until_ms);
    bool hostile_weap_action_now = false;
    if (have_ped && player_armed) {
        hostile_weap_action_now =
            PED::IS_PED_SHOOTING(ped) != FALSE ||
            PLAYER::IS_PLAYER_FREE_AIMING(PLAYER::GET_PLAYER_INDEX()) != FALSE ||
            PAD::IS_CONTROL_PRESSED(0, 0xF84FA74Fu /*INPUT_AIM*/) != FALSE ||
            PAD::GET_CONTROL_UNBOUND_NORMAL(0, 0xF84FA74Fu) > 0.25f ||
            PAD::IS_CONTROL_PRESSED(0, 0x07CE1E61u /*INPUT_ATTACK*/) != FALSE ||
            (holding_throwable && (PAD::IS_CONTROL_PRESSED(0, 0x6F59B6C1u /*INPUT_QUICK_THROW*/) != FALSE ||
                                   PAD::IS_CONTROL_PRESSED(0, 0x0AF99998u /*INPUT_THROW_GRENADE*/) != FALSE ||
                                   PAD::IS_CONTROL_PRESSED(0, 0x0AE69619u /*INPUT_THROWABLE_ACTION*/) != FALSE));
    }
    static ULONGLONG s_hostile_combat_hold_until_ms = 0;
    if (hostile_weap_action_now || player_initiated_melee) {
        s_hostile_combat_hold_until_ms = now_ms + 15000ULL;
    } else if (player_in_melee_task && now_ms < s_hostile_combat_hold_until_ms) {
        s_hostile_combat_hold_until_ms = now_ms + 6000ULL;
    }
    const bool player_hostile_combat = pre_panic_active || player_initiated_melee || (now_ms < s_hostile_combat_hold_until_ms);
    bool player_in_calm_sz_vol = false;
    if (have_ped && !pre_panic_active) {
        if (local_ped_has_active_sz_vol_seh()) {
            player_in_calm_sz_vol = true;
        } else {
            const Vector3 lp_c = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
            alignas(16) const float lp_w4[4] = {lp_c.x, lp_c.y, lp_c.z, 0.0f};
            if (query_orig_any_sz_vol_seh(lp_w4) != nullptr) {
                player_in_calm_sz_vol = true;
            } else if (g_orig_find_sz_vol_bit) {
                static constexpr uint32_t kCalmProbeBits[] = {0x10u, 0x11u, 0x12u, 0x13u, 0x28u, 0x2Du, 0x39u};
                for (uint32_t cb : kCalmProbeBits) {
                    if (query_orig_sz_vol_seh(lp_w4, cb) != nullptr) {
                        player_in_calm_sz_vol = true;
                        break;
                    }
                }
            }
        }
    }
    g_player_in_sz_vol_flag.store(player_in_calm_sz_vol, std::memory_order_relaxed);
    const bool calm_venue_now = !pre_panic_active && !player_hostile_combat &&
                                (cur_player_interior != 0 || player_in_calm_sz_vol);
    g_panic_active_flag.store(pre_panic_active, std::memory_order_relaxed);
    g_player_armed_flag.store(player_armed, std::memory_order_relaxed);
    g_player_hostile_combat_flag.store(player_hostile_combat, std::memory_order_relaxed);
    g_calm_venue_flag.store(calm_venue_now, std::memory_order_relaxed);
    // Detect unarmed LT/RMB interactive focus on club/SafeZone NPCs ("LOCALS [LT]") so Greet / Provoke / Defuse
    // work completely normally while standing/walking in tight crowds stays 100% peaceful!
    const bool unarmed_social_lt_held = !in_veh && have_ped && allow_player_weap && !holding_any_weapon &&
                                        !g_active.load(std::memory_order_relaxed) && !g_pending_waink &&
                                        (PAD::IS_CONTROL_PRESSED(0, 0xF84FA74Fu /*INPUT_AIM*/) != FALSE ||
                                         PAD::GET_CONTROL_UNBOUND_NORMAL(0, 0xF84FA74Fu) > 0.15f ||
                                         PAD::IS_CONTROL_PRESSED(0, 0xF8982F00u /*INPUT_INTERACT_LOCKON*/) != FALSE ||
                                         PAD::GET_CONTROL_UNBOUND_NORMAL(0, 0xF8982F00u) > 0.15f);
    const bool unarmed_social_btn_pressed = unarmed_social_lt_held &&
                                            ((pad_buttons & (0x4000u /*X*/ | 0x2000u /*B*/ | 0x8000u /*Y*/)) != 0 ||
                                             PAD::IS_CONTROL_JUST_PRESSED(0, 0xF63A17F9u /*INPUT_INTERACT_LOCKON_POS*/) != FALSE ||
                                             PAD::IS_CONTROL_JUST_PRESSED(0, 0x26A18F47u /*INPUT_INTERACT_LOCKON_NEG*/) != FALSE ||
                                             PAD::IS_CONTROL_JUST_PRESSED(0, 0xE3BF959Bu /*INPUT_CONTEXT_X*/) != FALSE);
    static ULONGLONG s_social_interact_until_ms = 0;
    if (unarmed_social_btn_pressed) {
        s_social_interact_until_ms = now_ms + 12000ULL;
    } else if (unarmed_social_lt_held && s_social_interact_until_ms < (now_ms + 3000ULL)) {
        s_social_interact_until_ms = now_ms + 3000ULL;
    }
    const bool social_interact_active = unarmed_social_lt_held || (now_ms < s_social_interact_until_ms);
    g_unarmed_social_focus_flag.store(social_interact_active, std::memory_order_relaxed);
    g_unarmed_lt_held_flag.store(unarmed_social_lt_held, std::memory_order_relaxed);
    // Keep club/SafeZone NPCs completely calm (no yelling on walk-by, no pushing/punching/weapon-draws in tight crowds)
    // until the player actually initiates violence (melee input, aiming/shooting/throwing, explosion), focuses LT unarmed
    // to Greet/Provoke someone, or has a wanted level!
    {
        static bool s_venue_ignore_on = false;
        static ULONGLONG s_venue_ignore_sync_ms = 0;
        static uint64_t s_venue_ignore_ped_b = 0;
        const bool wanted_now = have_ped && (PLAYER::GET_PLAYER_WANTED_LEVEL(ped) > 0);
        const bool want_ignore = have_ped && !diag_vanilla && calm_venue_now && !wanted_now && !social_interact_active;
        if (have_ped && (want_ignore != s_venue_ignore_on ||
                         (want_ignore && (ped.b != s_venue_ignore_ped_b || (now_ms - s_venue_ignore_sync_ms) >= 750ULL)))) {
            PLAYER::SET_EVERYONE_IGNORE_PLAYER(ped, want_ignore ? TRUE : FALSE);
            if (want_ignore != s_venue_ignore_on && g_log) {
                g_log("ihack: SafeZone crowd calm (SET_EVERYONE_IGNORE_PLAYER=%d interior=%d sz_vol=%d hostile=%d wanted=%d social=%d)",
                      want_ignore ? 1 : 0, cur_player_interior, player_in_calm_sz_vol ? 1 : 0,
                      player_hostile_combat ? 1 : 0, wanted_now ? 1 : 0, social_interact_active ? 1 : 0);
            }
            s_venue_ignore_on = want_ignore;
            s_venue_ignore_sync_ms = now_ms;
            s_venue_ignore_ped_b = ped.b;
        } else if (!have_ped) {
            s_venue_ignore_on = false;
            s_venue_ignore_ped_b = 0;
        }
    }
    g_phone_or_cam_flag.store(cam_or_phone_guard || g_active.load(std::memory_order_relaxed), std::memory_order_relaxed);
    // Suppress CAgitatedManager camera-stare / phone-filming aggro (0x00494B80 -> 0x00494AC0 & 0x039AA0AF) whenever the player
    // is holding their phone / Camera app / WAiNK / iHack OR standing unarmed inside a club/bar/SafeZone venue!
    g_suppress_camera_agitation.store(
        !pre_panic_active && (cam_or_phone_guard || g_active.load(std::memory_order_relaxed) || calm_venue_now),
        std::memory_order_relaxed);
    // Keep club forced-holster patches active ONLY inside interiors while actually holding a weapon and NOT in melee/disarm combat
    adapter::patches::set_interior_holster_patches_enabled(
        !diag_vanilla && cur_player_interior != 0 && holding_any_weapon && !player_melee_active && !cam_or_phone_guard);
    // Interior throwable lockout & CActionCondition throw gates ONLY while a throwable is in hand, so indoor melee & R3/MMB gun aim stay 100% native.
    // Remote sticky-bomb detonator gates (0x00D2E452 / 0x00D2E357) stay active whenever a sticky bomb is held OR planted!
    adapter::patches::set_throwable_held_patches_enabled(!diag_vanilla && holding_throwable && allow_player_weap);
    adapter::patches::set_planted_sticky_patches_enabled(!diag_vanilla && (holding_throwable || planted_sticky_live) && allow_player_weap);
    const bool force_weap_enable = allow_player_weap && entered_interior && !player_melee_active;
    bool had_sz_activity = (cur_player_interior != 0);
    const bool was_weap_hidden = diag_no_scrub_player ? false : clear_live_safezone_component_seh(
        game_base, have_ped ? &ped : nullptr, force_weap_enable, allow_player_weap, cur_player_interior != 0,
        player_melee_active, player_armed, &had_sz_activity);
    static ULONGLONG s_recent_sz_activity_until_ms = 0;
    if (cur_player_interior != 0 || player_in_calm_sz_vol || had_sz_activity) {
        s_recent_sz_activity_until_ms = now_ms + 1500ULL;
    }
    const bool hud_overlay_blocking_weap = is_native_hud_overlay_blocking_weap_ctrl_seh();
    const bool in_sz_weap_zone = (now_ms < s_recent_sz_activity_until_ms) || holding_throwable || planted_sticky_live;
    g_in_safezone_weap_ctrl_zone.store(in_sz_weap_zone && !hud_overlay_blocking_weap, std::memory_order_relaxed);
    if (have_ped && !diag_vanilla) {
        if (allow_player_weap && !player_melee_active && (was_weap_hidden || entered_interior)) {
            WEAPON::SET_PED_CURRENT_WEAPON_VISIBLE(ped, TRUE, FALSE, FALSE);
        }
        if (allow_player_weap && !diag_no_hooks && !hud_overlay_blocking_weap) {
            if (cur_player_interior != 0 || player_in_calm_sz_vol || had_sz_activity || planted_sticky_live) {
                // Ensure club/SafeZone interior scripts never leave weapon select, equip, aim (LT), fine-aim zoom (R3/MMB), fire (RT), throw, or melee disabled
                static constexpr Hash kWeapControls[] = {
                    0x07CE1E61u, // INPUT_ATTACK
                    0xF84FA74Fu, // INPUT_AIM (exact the game hash)
                    0xEB4130DFu, // INPUT_ATTACK2
                    0x406ADFAEu, // INPUT_ACCURATE_AIM (R3 / MMB fine-aim zoom — exact the game hash)
                    0xA4F1006Bu, // INPUT_AIM_ZOOM_A ([CControl+0x2E84])
                    0x73846677u, // INPUT_AIM_ZOOM_B ([CControl+0x2E7C])
                    0x7ABC6A66u, // INPUT_SNIPER_ZOOM
                    0xE4568AA1u, // INPUT_SNIPER_ZOOM_IN
                    0xE40CE39Eu, // INPUT_SNIPER_ZOOM_OUT
                    0xA5BDCD3Cu, // INPUT_SNIPER_ZOOM_IN_ONLY
                    0x430593AAu, // INPUT_SNIPER_ZOOM_OUT_ONLY
                    0x6F59B6C1u, // INPUT_QUICK_THROW
                    0x06052D11u, // The game throwable / grenade action table
                    0x7DBCD016u,
                    0x4E42696Eu,
                    0x2B3CB3D5u,
                    0x2BECBDECu,
                    0x83809060u,
                    0xE72B43F4u,
                    0x0B7BF12Du,
                    0x3F6367B0u,
                    0x6B4B1347u,
                    0x0AE69619u,
                    0x0AF99998u, // INPUT_THROW_GRENADE
                    0x5B868F4Fu,
                    0x0283C582u,
                    0x2EAB0795u, // INPUT_DYNAMIC_SCENARIO
                    0xF2B5002Au, // INPUT_PROMPT_DETONATE (Sticky Bombs 0xA87D41C1 prompt)
                    0x4CC0E2FEu, // INPUT_SELECT_WEAPON
                    0x9959A6F0u, // INPUT_WEAPON_WHEEL_NEXT
                    0xCC1075A7u, // INPUT_WEAPON_WHEEL_PREV
                    0xAC4BD4F1u, // INPUT_WEAPON_WHEEL_UD
                    0x4D884C1Du, // INPUT_WEAPON_WHEEL_LR
                    0x91C9A817u, // INPUT_MELEE_ATTACK_LIGHT
                    0x62E5C31Eu, // INPUT_MELEE_ATTACK_HEAVY
                };
                for (Hash wc : kWeapControls) {
                    if (unarmed_social_lt_held &&
                        (wc == 0x91C9A817u || wc == 0x62E5C31Eu || wc == 0x07CE1E61u)) {
                        continue; // let CPlayerInteractiveFocus bind X/B Greet/Provoke cleanly while holding LT unarmed
                    }
                    PAD::ENABLE_CONTROL_ACTION(0, wc, TRUE);
                }
                if (planted_sticky_live && !g_active.load(std::memory_order_relaxed) && !g_pending_waink) {
                    PAD::ENABLE_CONTROL_ACTION(0, 0xE3BF959Bu, TRUE);
                    PAD::ENABLE_CONTROL_ACTION(0, 0xB73BCA77u, TRUE); // INPUT_CONTEXT (D-Pad Right sticky detonate!)
                }
            }
        }
        if (PED::IS_PED_SHOOTING(ped) != FALSE && (cur_player_interior != 0 || player_in_calm_sz_vol)) {
            trigger_crowd_panic(ped, ENTITY::GET_ENTITY_COORDS(ped, TRUE), now_ms);
        }
        const bool panic_active = (now_ms < g_panic_flee_until_ms);
        if (panic_active != pre_panic_active) {
            g_panic_active_flag.store(panic_active, std::memory_order_relaxed);
            if (panic_active) {
                g_player_hostile_combat_flag.store(true, std::memory_order_relaxed);
                g_calm_venue_flag.store(false, std::memory_order_relaxed);
                g_suppress_camera_agitation.store(false, std::memory_order_relaxed);
            }
        }
        if (now_ms < g_flee_pulse_until_ms) {
            PLAYER::SET_ALL_RANDOM_PEDS_FLEE_THIS_FRAME(ped);
        }
        static ULONGLONG s_last_interior_unflag_ms = 0;
        const bool strip_ambient_interior = (cur_player_interior != 0) && (player_armed || panic_active);
        if (!diag_no_scrub_pool) {
            // Scrub CPedPool ([0x0ABB6918]) directly every frame while armed (or every 250ms while holstered)
            // so CPersChar / PED_TYPE_MISSION story characters omitted by GET_PED_NEARBY_PEDS never re-lock aiming or damage!
            static ULONGLONG s_last_pool_scrub_ms = 0;
            if (player_armed || (now_ms - s_last_pool_scrub_ms) >= 250ULL) {
                s_last_pool_scrub_ms = now_ms;
                scrub_loaded_story_peds_pool_seh(game_base, strip_ambient_interior, panic_active);
            }
            static ULONGLONG s_last_dead_story_cleanup_ms = 0;
            if ((now_ms - s_last_dead_story_cleanup_ms) >= 1500ULL) {
                s_last_dead_story_cleanup_ms = now_ms;
                if (!g_diag_skip_pool_peds.load(std::memory_order_relaxed)) cleanup_distant_dead_story_peds_seh(game_base);
            }
        }
        // When bare-handed / melee combat starts inside a club, immediately unflag close-range club patrons (<= 6.5m)
        // so the target exits static dance/bar scenario locks and plays full native hit-flinch & paired grapple animations!
        if (cur_player_interior != 0 && player_in_melee_task) {
            static ULONGLONG s_last_melee_unflag_ms = 0;
            if ((now_ms - s_last_melee_unflag_ms) >= 150ULL) {
                s_last_melee_unflag_ms = now_ms;
                const auto mpeds = scan_nearby_peds(ped, 6.5f, 12);
                for (const auto& mp : mpeds) {
                    bool is_armed_m = false;
                    for (const auto& ap : g_armed_ped_phones) {
                        if (ap.ped.a == mp.a && ap.ped.b == mp.b) { is_armed_m = true; break; }
                    }
                    if (is_armed_m) continue;
                    if (ENTITY::IS_ENTITY_DEAD(mp) != FALSE || is_ped_incapacitated(mp)) continue;
                    clear_ped_target_protection_seh(game_base, mp, true, true);
                    ENTITY::SET_ENTITY_INVINCIBLE(mp, FALSE);
                    ENTITY::SET_ENTITY_CAN_BE_DAMAGED(mp, TRUE);
                    ENTITY::SET_ENTITY_PROOFS(mp, 0, FALSE);
                    PED::SET_PED_CAN_RAGDOLL(mp, TRUE);
                    PED::SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT(mp, TRUE);
                    PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(mp, FALSE);
                    unmute_ped_vocal_audio(mp);
                }
            }
        }
        if ((now_ms - s_last_interior_unflag_ms) >= (player_armed ? 350ULL : 1000ULL)) {
            s_last_interior_unflag_ms = now_ms;
            if (cur_player_interior != 0 && panic_active) {
                EVENT::REMOVE_SHOCKING_EVENT_SPAWN_BLOCKING_AREAS();
            }
            // Unflag nearby story & SafeZone peds without disturbing peaceful club patrons or outdoor ambient pedestrians
            const auto ipeds = scan_nearby_peds(ped, 28.0f, 32);
            for (const auto& np : ipeds) {
                bool is_armed = false;
                for (const auto& ap : g_armed_ped_phones) {
                    if (ap.ped.a == np.a && ap.ped.b == np.b) { is_armed = true; break; }
                }
                if (is_armed) continue;
                if (ENTITY::IS_ENTITY_DEAD(np) != FALSE || is_ped_incapacitated(np)) continue;
                if (!clear_ped_target_protection_seh(game_base, np, strip_ambient_interior, panic_active)) continue;
                ENTITY::SET_ENTITY_INVINCIBLE(np, FALSE);
                ENTITY::SET_ENTITY_CAN_BE_DAMAGED(np, TRUE);
                ENTITY::SET_ENTITY_PROOFS(np, 0, FALSE);
                PED::SET_PED_CAN_RAGDOLL(np, TRUE);
                PED::SET_PED_CAN_RAGDOLL_FROM_PLAYER_IMPACT(np, TRUE);
                if (cur_player_interior != 0 && panic_active) {
                    PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(np, FALSE);
                    unmute_ped_vocal_audio(np);
                }
            }
        }
    }

    // Always tick armed pedestrian phone & electronic/speaker detonation fuses even if iHack was closed after arming!
    tick_armed_ped_phones(game_base, ped, now_ms);
    tick_armed_props(ped, now_ms);

    // Keep hijacked entities & static store/ambient emitters synced cleanly (no 6s virtual drop)
    bool any_hijacked_near = false;
    Vector3 ped_pos{};
    // Detect save reload / character switch and cleanly reset stale state so iHack never activates on switch
    static uint64_t s_last_ped_a = 0;
    static uint64_t s_last_ped_b = 0;
    static ULONGLONG s_block_quick_until_ms = 0;
    static ULONGLONG s_last_dpad_down_ms = 0;
    if ((pad_buttons & 0x0002u) != 0) { // D-Pad Down (character switch wheel)
        s_last_dpad_down_ms = now_ms;
    }
    if (have_ped) {
        if ((s_last_ped_a != 0 || s_last_ped_b != 0) && (ped.a != s_last_ped_a || ped.b != s_last_ped_b)) {
            if (g_active.load(std::memory_order_relaxed) && g_log) g_log("ihack: deactivate reason = player ped changed");
            ihack_deactivate(false);
            fm::rbf_phone_on_ihack_closed();
            s_block_quick_until_ms = now_ms + 3000ULL;
            g_hijacked_ents.clear();
            g_hijacked_statics.clear();
            fm::world_mix_set_interior_hijack(false);
            fm::world_mix_clear_hijacked_emitters();
            fm::game_audio_set_ihack_venue_hijacked(false);
            fm::song_hook_set_radios({});
        }
        s_last_ped_a = ped.a;
        s_last_ped_b = ped.b;
    }
    if (have_ped) {
        ped_pos = ENTITY::GET_ENTITY_COORDS(ped, TRUE);
        fm::world_mix_set_player_pos(ped_pos.x, ped_pos.y, ped_pos.z);
    }
    // Cached interior MLO ID lookup per emitter key (exact building/venue mapping without per-frame native calls)
    struct CachedVenueId {
        uint64_t key = 0;
        int venue_id = 0;
    };
    static std::vector<CachedVenueId> s_venue_cache;
    auto get_emitter_venue_id = [&](uint64_t em_key, float x, float y, float z) -> int {
        for (const auto& c : s_venue_cache) {
            if (c.key == em_key) return c.venue_id;
        }
        int vid = INTERIOR::GET_INTERIOR_AT_COORDS(Vector3{x, y, z});
        if (vid == 0) vid = INTERIOR::GET_INTERIOR_AT_COORDS(Vector3{x, y, z - 1.5f});
        if (vid == 0) vid = INTERIOR::GET_INTERIOR_AT_COORDS(Vector3{x, y, z - 3.5f});
        if (vid == 0) vid = INTERIOR::GET_INTERIOR_AT_COORDS(Vector3{x, y, z - 6.0f});
        if (s_venue_cache.size() >= 128) s_venue_cache.erase(s_venue_cache.begin());
        s_venue_cache.push_back({em_key, vid});
        return vid;
    };

    auto is_venue_hijacked = [&](int vid) -> bool {
        if (vid == 0) return false;
        for (const auto& hs : g_hijacked_statics) {
            if (hs.venue_id == vid) return true;
        }
        return false;
    };
    auto get_prop_venue_id = [&](Entity obj, const Vector3& ep) -> int {
        int vid = 0;
        if (obj.valid() && ENTITY::DOES_ENTITY_EXIST(obj) != FALSE) {
            vid = INTERIOR::GET_INTERIOR_FROM_ENTITY(obj);
        }
        if (vid == 0) {
            vid = INTERIOR::GET_INTERIOR_AT_COORDS(ep);
            if (vid == 0) vid = INTERIOR::GET_INTERIOR_AT_COORDS(Vector3{ep.x, ep.y, ep.z - 1.5f});
            if (vid == 0) vid = INTERIOR::GET_INTERIOR_AT_COORDS(Vector3{ep.x, ep.y, ep.z - 3.5f});
            if (vid == 0) vid = INTERIOR::GET_INTERIOR_AT_COORDS(Vector3{ep.x, ep.y, ep.z - 6.0f});
        }
        return vid;
    };

    int hijacked_static_near_cnt = 0;
    float nearest_static_dist = 9999.0f;
    if (!g_hijacked_statics.empty()) {
        // Throttle emitter snapshot refresh to 4 Hz (250 ms) instead of locking g_em_mu & copying 256 structs every frame!
        static ULONGLONG s_last_keep_em_ms = 0;
        static size_t s_last_keep_hs_cnt = 0;
        static std::vector<fm::WorldEmitterInfo> s_keep_emitters;
        if (s_last_keep_em_ms == 0 || (now_ms - s_last_keep_em_ms) >= 250ULL ||
            g_hijacked_statics.size() != s_last_keep_hs_cnt) {
            s_last_keep_em_ms = now_ms;
            s_last_keep_hs_cnt = g_hijacked_statics.size();
            s_keep_emitters = fm::world_mix_active_emitters(60000);
        }
        const auto& emitters_keep = s_keep_emitters;
        if (have_ped) {
            for (const auto& e : emitters_keep) {
                if (!e.hijacked) continue;
                if (e.has_pos) {
                    const float dx = e.x - ped_pos.x, dy = e.y - ped_pos.y, dz = e.z - ped_pos.z;
                    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (d <= 42.0f) {
                        ++hijacked_static_near_cnt;
                        if (d < nearest_static_dist) nearest_static_dist = d;
                    }
                } else if (cur_player_interior != 0) {
                    ++hijacked_static_near_cnt;
                }
            }
        }
        const int ped_venue = have_ped ? INTERIOR::GET_INTERIOR_FROM_ENTITY(ped) : 0;
        static ULONGLONG s_last_venue_prop_sweep_ms = 0;
        static Vector3 s_last_venue_prop_pos{};
        for (size_t i = 0; i < g_hijacked_statics.size();) {
            auto& hs = g_hijacked_statics[i];
            if (hs.is_emitter && !fm::world_mix_is_emitter_hijacked(hs.key)) {
                g_hijacked_statics.erase(g_hijacked_statics.begin() + static_cast<ptrdiff_t>(i));
                continue;
            }
            for (const auto& e : emitters_keep) {
                if (hs.is_emitter && e.key == hs.key && e.has_pos) {
                    const bool listener_locked = have_ped &&
                        (((e.x - ped_pos.x) * (e.x - ped_pos.x) + (e.y - ped_pos.y) * (e.y - ped_pos.y)) < (1.45f * 1.45f)) &&
                        (std::abs(e.z - ped_pos.z) < 1.75f);
                    if (!listener_locked) {
                        hs.x = e.x; hs.y = e.y; hs.z = e.z;
                        hs.has_anchor = true;
                        if (hs.venue_id == 0) hs.venue_id = get_emitter_venue_id(e.key, e.x, e.y, e.z);
                    }
                }
                // Automatically hijack any newly-streamed room or DJ-truss speakers in the same interior MLO or within 36m of the hijacked club!
                if (hs.venue_id != 0 && !e.hijacked) {
                    bool same_club = false;
                    if (e.has_pos) {
                        const int evid = get_emitter_venue_id(e.key, e.x, e.y, e.z);
                        same_club = (evid == hs.venue_id);
                        if (!same_club && hs.has_anchor) {
                            const float dx = e.x - hs.x, dy = e.y - hs.y, dz = e.z - hs.z;
                            same_club = (ped_venue == hs.venue_id || evid == 0 || evid == ped_venue) &&
                                        std::abs(dz) <= 10.5f && (dx * dx + dy * dy + dz * dz) <= (38.0f * 38.0f);
                        }
                    } else if (ped_venue != 0 && ped_venue == hs.venue_id) {
                        same_club = true;
                    }
                    if (same_club) {
                        fm::world_mix_set_emitter_hijacked(e.key, true);
                    }
                }
            }
            // Also catch newly-encountered or panic-muted CObject wall/ceiling/DJ speakers inside a hijacked building
            // OR outdoor multi-speaker courtyard/patio cluster using direct pool walk (no ItemSet 256-cap truncation!).
            const bool near_hs_anchor = have_ped && hs.has_anchor &&
                std::abs(ped_pos.z - hs.z) <= 12.0f &&
                ((ped_pos.x - hs.x) * (ped_pos.x - hs.x) + (ped_pos.y - hs.y) * (ped_pos.y - hs.y)) <= (38.0f * 38.0f);
            const bool in_hs_venue = have_ped &&
                ((hs.venue_id != 0 && (ped_venue == hs.venue_id || (ped_venue != 0 && near_hs_anchor))) ||
                 (hs.venue_id == 0 && hs.orig_station != 0 && near_hs_anchor));
            if (in_hs_venue && (now_ms - s_last_venue_prop_sweep_ms) >= 2000ULL) {
                s_last_venue_prop_sweep_ms = now_ms;
                s_last_venue_prop_pos = ped_pos;
                std::vector<RawWorldPropCand> v_cands(512);
                const int v_num = collect_nearby_world_props_seh(game_base, ped_pos, 38.0f, v_cands.data(), 512, true);
                for (int vi = 0; vi < v_num; ++vi) {
                    if (v_cands[vi].etype != 4 || !v_cands[vi].c_ent) continue;
                    const Vector3& ep = v_cands[vi].pos;
                    const uint32_t st = query_cent_station_hash_no_guid_seh(v_cands[vi].c_ent);
                    const bool pos_hij = is_pos_hijacked_radio_prop(ep);
                    const bool has_st = (st != 0 && st != 0x077E9145u && st != 0xFFFFFFFFu);
                    if (!pos_hij && (!has_st || st == fm::kCustomHash)) continue;
                    Entity obj{};
                    try_c_entity_to_guid_seh(v_cands[vi].c_ent, obj);
                    if (!obj.valid()) continue;
                    // Refresh expired script handles on already-hijacked speakers at this position so combat-muted (st==0) club speakers get retuned!
                    bool matched_hij = false;
                    for (auto& he : g_hijacked_ents) {
                        if (he.kind == SourceKind::RadioProp && he.has_pos) {
                            const float hdx = he.pos.x - ep.x, hdy = he.pos.y - ep.y, hdz = he.pos.z - ep.z;
                            if ((hdx * hdx + hdy * hdy + hdz * hdz) < (0.55f * 0.55f)) {
                                he.lo = obj.a;
                                he.hi = obj.b;
                                matched_hij = true;
                                const uint32_t tgt_h = ihack_entity_target_hash();
                                if (st != tgt_h && st != fm::kCustomHash) {
                                    change_entity_station_safe(game_base, obj.a, obj.b, tgt_h, false, &he.orig_station_ptr);
                                }
                                break;
                            }
                        }
                    }
                    if (matched_hij || !has_st || st == fm::kCustomHash) continue;
                    bool should_route = false;
                    if (hs.venue_id != 0) {
                        const int pvid = get_prop_venue_id(obj, ep);
                        should_route = (pvid == hs.venue_id) ||
                                       (ped_venue == hs.venue_id && std::abs(ep.z - ped_pos.z) <= 10.5f) ||
                                       (hs.orig_station != 0 && st == hs.orig_station && hs.has_anchor &&
                                        std::abs(ep.z - hs.z) <= 10.5f &&
                                        ((ep.x - hs.x) * (ep.x - hs.x) + (ep.y - hs.y) * (ep.y - hs.y)) <= (36.0f * 36.0f));
                    } else if (hs.orig_station != 0 && st == hs.orig_station && hs.has_anchor) {
                        const float hdx = ep.x - hs.x, hdy = ep.y - hs.y, hdz = ep.z - hs.z;
                        should_route = (std::abs(hdz) <= 10.5f) && ((hdx * hdx + hdy * hdy) <= (34.0f * 34.0f));
                    }
                    if (should_route) {
                        set_entity_hijacked(game_base, obj.a, obj.b, SourceKind::RadioProp, true, &ep, &ped_pos);
                    }
                }
            }
            if (have_ped && hs.has_anchor) {
                const float dx = hs.x - ped_pos.x, dy = hs.y - ped_pos.y, dz = hs.z - ped_pos.z;
                const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (d > kDisconnectRadiusM) {
                    if (hs.venue_id != 0) {
                        for (const auto& e : emitters_keep) {
                            if (e.has_pos && get_emitter_venue_id(e.key, e.x, e.y, e.z) == hs.venue_id) {
                                fm::world_mix_set_emitter_hijacked(e.key, false);
                            }
                        }
                    }
                    if (hs.is_emitter) {
                        fm::world_mix_set_emitter_hijacked(hs.key, false);
                    }
                    if (g_log) g_log("ihack: auto-disconnected static emitter 0x%llX venue=%d (out of range %.0fft)",
                                     (unsigned long long)hs.key, hs.venue_id, d * 3.28084f);
                    g_hijacked_statics.erase(g_hijacked_statics.begin() + static_cast<ptrdiff_t>(i));
                    if (g_hijacked_statics.empty()) {
                        fm::world_mix_clear_hijacked_emitters();
                    }
                    continue;
                }
                if ((dx * dx + dy * dy + dz * dz) <= (68.0f * 68.0f)) {
                    any_hijacked_near = true;
                }
            } else {
                any_hijacked_near = true;
            }
            ++i;
        }
    }

    // Keep baked club DJ booth stream silencer & interior emitter override synced with whether the player is currently inside a hijacked building!
    bool inside_hijacked_venue = false;
    bool saved_large_pa_near = false;
    if (have_ped) {
        for (auto& hs : g_hijacked_statics) {
            bool hs_active_here = false;
            if (cur_player_interior != 0 && hs.venue_id == cur_player_interior) {
                inside_hijacked_venue = true;
                hs_active_here = true;
            } else if (hs.has_anchor) {
                const float dx = hs.x - ped_pos.x, dy = hs.y - ped_pos.y, dz = hs.z - ped_pos.z;
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (hs.venue_id != 0 && std::abs(dz) <= 14.0f && d2 <= (58.0f * 58.0f)) {
                    inside_hijacked_venue = true;
                    hs_active_here = true;
                } else if (d2 <= (46.0f * 46.0f)) {
                    hs_active_here = true;
                }
            }
            if (hs_active_here) {
                if (hijacked_static_near_cnt >= 4) hs.is_large_pa = true;
                if (hs.is_large_pa) saved_large_pa_near = true;
            }
        }
    }
    if (inside_hijacked_venue) {
        any_hijacked_near = true;
    }
    // Distinguish large multi-speaker PA venues (nightclubs, strip clubs, open-air beach bars with 4+ speakers)
    // from small 1..3-speaker convenience stores / diners so bass & loudness stay rock-solid for the whole session!
    const bool large_pa_venue = saved_large_pa_near ||
                                (hijacked_static_near_cnt >= 4) ||
                                (inside_hijacked_venue && hijacked_static_near_cnt == 0 && g_hijacked_statics.size() >= 4);
    fm::world_mix_set_interior_hijack(inside_hijacked_venue);
    fm::game_audio_set_ihack_venue_hijacked(large_pa_venue);

    float best_ent_dist = 9999.0f;
    SourceKind best_ent_kind = SourceKind::RadioProp;
    bool ent_list_changed = false;
    for (size_t i = 0; i < g_hijacked_ents.size();) {
        auto& h = g_hijacked_ents[i];
        Entity ent{h.lo, h.hi};
        const bool exists = ent.valid() && ENTITY::DOES_ENTITY_EXIST(ent) != FALSE;
        if (!exists && !(h.kind == SourceKind::RadioProp && h.has_pos)) {
            g_hijacked_ents.erase(g_hijacked_ents.begin() + static_cast<ptrdiff_t>(i));
            ent_list_changed = true;
            continue;
        }
        if (have_ped) {
            const Vector3 ep = exists ? ENTITY::GET_ENTITY_COORDS(ent, TRUE) : h.pos;
            const float dx = ep.x - ped_pos.x, dy = ep.y - ped_pos.y, dz = ep.z - ped_pos.z;
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            // Auto-disconnect and restore original radio (or OFF) when 250ft+ away.
            // Skip poking entities >300m away (e.g. instant cross-map teleport where interior/entities are tearing down).
            if (d > kDisconnectRadiusM) {
                if (exists && d <= 300.0f) {
                    const uint32_t tgt_hash = ihack_entity_target_hash();
                    const uint32_t restore_st = (h.orig_station != 0 &&
                                                 h.orig_station != fm::kCustomHash &&
                                                 h.orig_station != tgt_hash)
                                                ? h.orig_station
                                                : 0x077E9145u; // OFF
                    change_entity_station_safe(game_base, h.lo, h.hi, restore_st, h.kind == SourceKind::Vehicle, &h.orig_station_ptr);
                }
                if (g_log) g_log("ihack: auto-disconnected %s 0x%llX (out of range %.0fft)",
                                 h.kind == SourceKind::Vehicle ? "vehicle" : "prop",
                                 (unsigned long long)h.lo, d * 3.28084f);
                g_hijacked_ents.erase(g_hijacked_ents.begin() + static_cast<ptrdiff_t>(i));
                ent_list_changed = true;
                continue;
            }
            if (d <= 68.0f) {
                any_hijacked_near = true;
                if (d < best_ent_dist) {
                    best_ent_dist = d;
                    best_ent_kind = h.kind;
                    if (out_hijacked_ent_lo) *out_hijacked_ent_lo = h.lo;
                    if (out_hijacked_ent_hi) *out_hijacked_ent_hi = h.hi;
                }
            }
        }
        // Re-assert hijacked station & unmuted volume periodically if game/combat tried to drift or mute
        if (now_ms - h.last_enforce_ms >= 900ULL) {
            h.last_enforce_ms = now_ms;
            if (exists) {
                adapter::natives::set_entity_radio_volume(ent, 1.0f, FALSE);
                const uint32_t tgt_hash = ihack_entity_target_hash();
                const uint32_t cur_st = entity_station_safe(game_base, h.lo, h.hi);
                if (cur_st != tgt_hash && cur_st != fm::kCustomHash) {
                    change_entity_station_safe(game_base, h.lo, h.hi, tgt_hash, h.kind == SourceKind::Vehicle, &h.orig_station_ptr);
                }
            }
        }
        ++i;
    }
    {
        int prof = 0;
        if (any_hijacked_near) {
            if (large_pa_venue) {
                prof = 4; // Large nightclub / multi-speaker bar PA (4+ static speakers)
            } else if (inside_hijacked_venue || hijacked_static_near_cnt >= 1 ||
                       (!g_hijacked_statics.empty() && nearest_static_dist <= best_ent_dist + 4.0f)) {
                prof = 3; // Store / diner / shop ceiling speakers (1..3 static speakers)
            } else if (best_ent_dist < 9000.0f && best_ent_kind == SourceKind::Vehicle) {
                prof = 2; // Hijacked parked vehicle stereo
            } else {
                prof = 1; // Small tabletop radio / boombox prop
            }
        }
        g_active_speaker_profile.store(prof, std::memory_order_relaxed);
        const float active_dist = any_hijacked_near ? (std::min)(nearest_static_dist, best_ent_dist) : 9999.0f;
        g_active_speaker_dist.store(active_dist, std::memory_order_relaxed);
    }
    if (ent_list_changed) {
        std::vector<std::pair<uint64_t, uint64_t>> rlist;
        rlist.reserve(g_hijacked_ents.size());
        for (const auto& h : g_hijacked_ents) rlist.emplace_back(h.lo, h.hi);
        fm::song_hook_set_radios(rlist);
    }

    // Pre-warm marker textures once during live gameplay
    // (before the user ever pulls out iHack) so the very first double-tap D-Pad Right has zero I/O or texture-upload stutter.
    if (have_ped && !ihack_is_game_paused()) {
        static ULONGLONG s_warmup_ready_ms = 0;
        if (s_warmup_ready_ms == 0) s_warmup_ready_ms = now_ms + 1500ULL;
        if (!g_tex_tried && now_ms >= s_warmup_ready_ms) {
            ensure_marker_textures();
        }
    }

    // Quick-launch iHack scanner ONLY with rapid double-tap D-Pad Right on foot WHEN THE PHONE IS NOT OPEN.
    // Navigating the phone homescreen grid or any phone app uses D-Pad Right rapidly, so block & reset tap state
    // whenever the phone UI is up (plus a short cooldown after closing the phone).
    static bool s_prev_quick_combo = false;
    static ULONGLONG s_waink_missing_since_ms = 0;
    static int s_pending_waink_stage = 0;
    static bool s_pending_waink_from_phone = false;
    static ULONGLONG s_phone_nav_until_ms = 0;
    const bool waink_3p_open = is_handheld_3p_waink_open_safe(game_base);
    const bool waink_cam_open = waink_3p_open || is_waink_camera_open_safe(game_base) || (phone_up && fm::rbf_phone_camera_open());
    const bool active_now = g_active.load(std::memory_order_acquire);
    const bool phone_ui_nav = !g_pending_waink &&
                              ((!active_now && phone_up) ||
                               (phone_up && fm::rbf_phone_is_ui_open() && !waink_cam_open));
    if (phone_ui_nav) {
        s_phone_nav_until_ms = now_ms + 300ULL;
    }
    const bool phone_nav_guard = phone_ui_nav || (now_ms < s_phone_nav_until_ms);
    const bool char_switch_chord = ((pad_buttons & (0x0001u | 0x0002u | 0x0004u | 0x0100u)) != 0) ||
                                   (s_last_dpad_down_ms != 0 && (now_ms - s_last_dpad_down_ms) < 450ULL) ||
                                   (now_ms < s_block_quick_until_ms);
    const bool y_held = (pad_buttons & kPadY) != 0;
    const bool dr_held = (pad_buttons & kPadDpadRight) != 0;
    static bool s_prev_y_held = false, s_prev_dr_held = false;
    const bool dr_press_edge = dr_held && !s_prev_dr_held;
    static ULONGLONG s_y_down_ms = 0, s_dr_down_ms = 0;
    if (y_held && !s_prev_y_held) s_y_down_ms = now_ms;
    // Rapid double-tap D-Pad Right (two short taps, second press within 400 ms of the first release) opens iHack.
    // Native character switch needs a sustained HOLD (>= 420 ms), so short taps never collide with it.
    static ULONGLONG s_dr_tap_up_ms = 0;
    bool dr_double_tap = false;
    if (phone_nav_guard || block_quick_launch) {
        s_dr_tap_up_ms = 0;
    } else if (dr_held && !s_prev_dr_held) {
        if (s_dr_tap_up_ms != 0 && (now_ms - s_dr_tap_up_ms) <= 400ULL && !y_held) {
            dr_double_tap = true;
            s_dr_tap_up_ms = 0;
        }
    } else if (!dr_held && s_prev_dr_held) {
        const ULONGLONG len = now_ms - s_dr_down_ms;
        s_dr_tap_up_ms = (len <= 330ULL && !y_held) ? now_ms : 0;
    }
    if (dr_held && !s_prev_dr_held) s_dr_down_ms = now_ms;
    s_prev_y_held = y_held;
    s_prev_dr_held = dr_held;
    constexpr ULONGLONG kChordWindowMs = 420ULL;
    const bool dpad_right_switch_ui = !phone_nav_guard && dr_held && s_dr_down_ms != 0 && (now_ms - s_dr_down_ms) >= kChordWindowMs;
    static ULONGLONG s_switch_ui_until_ms = 0;
    if (dpad_right_switch_ui) s_switch_ui_until_ms = now_ms + 450ULL;
    const bool switch_ui_guard = dpad_right_switch_ui || now_ms < s_switch_ui_until_ms;
    g_switch_ui_flag.store(switch_ui_guard, std::memory_order_relaxed);
    int32_t sticky_det_cnt = 0;
    int sticky_has_det = 0;
    if (have_ped && game_base) {
        probe_sticky_detonate_state_seh(game_base, &sticky_det_cnt, &sticky_has_det);
        // If the sticky despawned after traveling far away (has_det==0 && !planted_sticky_live) but [0x09254968] stayed > 0,
        // clear the stale counter after 1.5s so the bottom-right DETONATE prompt never stays stuck forever!
        static ULONGLONG s_stale_det_cnt_since_ms = 0;
        if (sticky_det_cnt > 0 && sticky_has_det == 0 && !planted_sticky_live) {
            if (s_stale_det_cnt_since_ms == 0) s_stale_det_cnt_since_ms = now_ms;
            if ((now_ms - s_stale_det_cnt_since_ms) >= 1500ULL) {
                clear_stale_sticky_counter_seh(game_base);
                if (g_log) g_log("ihack: cleared stale sticky detonate counter (%d -> 0, no live sticky)", sticky_det_cnt);
                sticky_det_cnt = 0;
                s_stale_det_cnt_since_ms = 0;
            }
        } else {
            s_stale_det_cnt_since_ms = 0;
        }
    }
    const bool live_detonatable_sticky = have_ped && allow_player_weap && !active_now && !g_pending_waink &&
                                         !phone_up && !phone_nav_guard && !switch_ui_guard &&
                                         (sticky_det_cnt > 0) && (sticky_has_det == 1);
    const bool eff_block_quick = (phone_up && block_quick_launch) || phone_nav_guard || (!active_now && live_detonatable_sticky);
    // While a live detonatable sticky bomb is planted, a short tap of D-Pad Right (or keyboard E / G) detonates it:
    // give the native 0xA87D41C1 prompt 80ms after tap release first (so Hold D-Pad Right character switch never
    // accidentally detonates it); if still armed, invoke the game's own 0x02568730(local_ped) directly!
    static ULONGLONG s_sticky_det_fallback_ms = 0;
    static ULONGLONG s_sticky_dr_tap_ms = 0;
    static ULONGLONG s_sticky_det_armed_until_ms = 0;
    static int32_t s_prev_sticky_det_cnt = 0;
    static bool s_prev_planted_sticky_near = false;
    if (have_ped && s_prev_sticky_det_cnt > 0 && sticky_det_cnt < s_prev_sticky_det_cnt &&
        now_ms < s_sticky_det_armed_until_ms && s_prev_planted_sticky_near &&
        (cur_player_interior != 0 || player_in_calm_sz_vol)) {
        // Trigger SafeZone crowd panic ONCE only when a nearby sticky bomb actually detonates (never on button spam!).
        s_sticky_det_armed_until_ms = 0;
        trigger_crowd_panic(ped, ENTITY::GET_ENTITY_COORDS(ped, TRUE), now_ms);
    }
    s_prev_sticky_det_cnt = sticky_det_cnt;
    if (sticky_det_cnt > 0) {
        s_prev_planted_sticky_near = planted_sticky_live;
    } else {
        s_prev_planted_sticky_near = false;
    }
    if (live_detonatable_sticky && dr_press_edge) {
        s_sticky_dr_tap_ms = now_ms;
    }
    const bool dr_short_tap_rel = live_detonatable_sticky && !dr_held && s_sticky_dr_tap_ms != 0 &&
                                  (now_ms - s_sticky_dr_tap_ms) <= 350ULL;
    if (!dr_held || !live_detonatable_sticky) {
        s_sticky_dr_tap_ms = 0;
    }
    const bool thr_det_press = live_detonatable_sticky &&
                               (PAD::IS_CONTROL_JUST_PRESSED(0, 0x0AE69619u) != FALSE ||
                                (!dr_held && PAD::IS_CONTROL_JUST_PRESSED(0, 0xB73BCA77u) != FALSE));
    if (dr_short_tap_rel || thr_det_press) {
        s_sticky_det_armed_until_ms = now_ms + 1500ULL;
        if (s_sticky_det_fallback_ms == 0) {
            s_sticky_det_fallback_ms = now_ms + 80ULL;
        }
        if (g_log) {
            g_log("ihack: [sticky detonate press] interior=%d sz_vol=%d weap_ctrl=%d hud_blk=%d det_cnt=%d has_det=%d sz_tick_hits=%u dr_rel=%d thr=%d",
                  cur_player_interior, player_in_calm_sz_vol ? 1 : 0, allow_player_weap ? 1 : 0,
                  is_native_hud_overlay_blocking_weap_ctrl_seh() ? 1 : 0,
                  sticky_det_cnt, sticky_has_det, g_sticky_sz_tick_hits.load(std::memory_order_relaxed),
                  dr_short_tap_rel ? 1 : 0, thr_det_press ? 1 : 0);
        }
    }
    if (s_sticky_det_fallback_ms != 0) {
        if (!live_detonatable_sticky || switch_ui_guard || dpad_right_switch_ui) {
            s_sticky_det_fallback_ms = 0;
        } else if (now_ms >= s_sticky_det_fallback_ms) {
            s_sticky_det_fallback_ms = 0;
            const bool fired = trigger_sticky_detonate_native_seh(game_base);
            int32_t after_cnt = -1;
            int after_has = -1;
            probe_sticky_detonate_state_seh(game_base, &after_cnt, &after_has);
            if (g_log) {
                g_log("ihack: triggered native sticky detonation (0x02568730 ok=%d interior=%d sz_vol=%d det_cnt=%d->%d has_det=%d)",
                      fired ? 1 : 0, cur_player_interior, player_in_calm_sz_vol ? 1 : 0,
                      sticky_det_cnt, after_cnt, after_has);
            }
        }
    }
    const bool quick_combo_now = !in_veh && !eff_block_quick && !char_switch_chord && !switch_ui_guard && dr_double_tap;
    if (dr_double_tap && g_log) {
        g_log("ihack: D-Pad Right double-tap seen (in_veh=%d block=%d phone=%d char_chord=%d active=%d pending=%d) -> combo=%d",
              in_veh ? 1 : 0, eff_block_quick ? 1 : 0, phone_up ? 1 : 0, char_switch_chord ? 1 : 0,
              g_active.load(std::memory_order_relaxed) ? 1 : 0, g_pending_waink ? 1 : 0, quick_combo_now ? 1 : 0);
    }
    const bool quick_combo_edge = quick_combo_now && !s_prev_quick_combo;
    s_prev_quick_combo = quick_combo_now;
    if (quick_combo_now || g_pending_waink) {
        g_allow_player_weap_ctrl.store(false, std::memory_order_relaxed);
        // Suppress context (D-Pad Right) on script thread during quick-launch
        PAD::DISABLE_CONTROL_ACTION(0, 0xB73BCA77u, TRUE); // INPUT_CONTEXT (D-Pad Right)
    }
    if (quick_combo_edge) {
        if (g_active.load(std::memory_order_acquire) && ihack_ms_since_activate() > 650ULL) {
            if (g_log) g_log("ihack: deactivate reason = quick-launch combo pressed again (toggle)");
            g_quick_launch_armed_until_ms.store(0, std::memory_order_release);
            s_pending_waink_stage = 0;
            const bool had_3rd_waink = have_ped && !phone_up && is_waink_camera_open_safe(game_base);
            ihack_deactivate(true);
            if (had_3rd_waink && PED::IS_PED_IN_ANY_VEHICLE(ped, TRUE, FALSE, FALSE) == FALSE) {
                TASK::CLEAR_PED_TASKS(ped, FALSE, FALSE);
            }
            return any_hijacked_near;
        } else if (!g_active.load(std::memory_order_acquire) && !g_pending_waink && !phone_nav_guard) {
            s_waink_missing_since_ms = 0;
            // Pre-arm WAiNK interception & prompt override BEFORE triggering virtual D-Pad Up or rbf_phone_launch_waink()
            // so frame-0 lookups on the UI thread already return "~w~HACK IT" instead of "~BLIP_APP_AI_ASSISTANT~ WAiNK IT"!
            fm::text_hook_set_ihack_prompt(g_prompt_hijack_lbl);
            g_quick_launch_armed_until_ms.store(now_ms + 1400ULL, std::memory_order_release);
            s_pending_waink_stage = 0;
            s_pending_waink_from_phone = false;
            if (waink_cam_open) {
                g_quick_launch_armed_until_ms.store(0, std::memory_order_release);
                ihack_activate(true);
            } else {
                const bool had_drawn_weap = have_ped && WEAPON::_IS_PED_CURRENT_WEAPON_HOLSTERED(ped) == FALSE;
                if (had_drawn_weap) {
                    WEAPON::SET_CURRENT_PED_WEAPON(ped, 0xA2719263u /* WEAPON_UNARMED */, TRUE, 0, FALSE, FALSE, 0);
                    WEAPON::_HIDE_PED_WEAPONS(ped, 2, TRUE);
                }
                set_pending_waink(true);
                g_pending_waink_t0 = now_ms;
                g_applist_ready_ms = 0;
                g_pending_waink_retry_ms = now_ms;
                g_quick_launch_armed_until_ms.store(now_ms + 2600ULL, std::memory_order_release);
                // The host launcher has no virtual 'hold D-Pad Up' bridge. main.cpp holds the keyboard Up arrow (SendInput,
                // read by the host's GetAsyncKeyState keyboard path) for ~780 ms, which is the native 'hold phone' gesture that
                // raises the 3rd-person handheld WAiNK. If the game opens the phone app list instead, fall back to launching
                // WAiNK from the app list once the hold has finished.
                s_pending_waink_from_phone = true;
                if (had_drawn_weap) {
                    s_pending_waink_stage = 3;   // let the holster settle, then start the hold
                } else {
                    g_hold_up_until_ms.store(now_ms + 780ULL, std::memory_order_release);
                    s_pending_waink_stage = 1;
                }
                if (g_log) {
                    g_log("ihack: quick launch (double-tap D-Pad Right, interior=%d) -> 3rd-person Hold-Up WAiNK (armed_weap=%d)",
                          cur_player_interior, had_drawn_weap ? 1 : 0);
                }
            }
        }
    }
    const ULONGLONG armed_until_ms = g_quick_launch_armed_until_ms.load(std::memory_order_acquire);
    // While virtual Hold-Up is still in progress (s_pending_waink_stage == 1), ONLY end the 780 ms hold early when an
    // actual 3rd-person handheld WAiNK HUD component has opened (waink_3p_open && !phone_up); cutting VK_UP short at
    // ~300 ms drops the player into the regular phone homescreen instead of 3rd-person WAiNK!
    const bool ready_to_activate = ihack_wants_hold_up()
        ? (waink_3p_open && !phone_up)
        : waink_cam_open;
    if (!g_active.load(std::memory_order_acquire) && ready_to_activate &&
        (g_pending_waink || (armed_until_ms != 0 && now_ms < armed_until_ms))) {
        g_hold_up_until_ms.store(0, std::memory_order_release);
        set_pending_waink(false);
        g_quick_launch_armed_until_ms.store(0, std::memory_order_release);
        s_pending_waink_stage = 0;
        s_pending_waink_from_phone = false;
        s_waink_missing_since_ms = 0;
        ihack_activate(true);
    } else if (g_pending_waink && !g_active.load(std::memory_order_acquire)) {
        const ULONGLONG elapsed = now_ms - g_pending_waink_t0;
        if (s_pending_waink_from_phone && s_pending_waink_stage != 3 && !ihack_wants_hold_up() && elapsed >= 700ULL &&
            phone_up && fm::rbf_phone_app_list_active() && (now_ms - g_pending_waink_retry_ms) >= 320ULL) {
            g_hold_up_until_ms.store(0, std::memory_order_release);
            g_pending_waink_retry_ms = now_ms;
            s_pending_waink_stage = 2;
            fm::rbf_phone_launch_waink();
        } else if (s_pending_waink_stage == 3 && elapsed >= 180ULL) {
            // Weapon holster settled -> start virtual Hold D-Pad Up for smooth 3rd-person handheld WAiNK
            g_pending_waink_retry_ms = now_ms;
            g_quick_launch_armed_until_ms.store(now_ms + 1250ULL, std::memory_order_release);
            g_hold_up_until_ms.store(now_ms + 780ULL, std::memory_order_release);
            s_pending_waink_stage = 1;
            if (g_log) g_log("ihack: quick launch hold-up started (after holster)");
        } else if (elapsed >= (s_pending_waink_from_phone ? 2600ULL : 1350ULL)) {
            g_hold_up_until_ms.store(0, std::memory_order_release);
            g_quick_launch_armed_until_ms.store(0, std::memory_order_release);
            set_pending_waink(false);
            s_pending_waink_stage = 0;
            s_pending_waink_from_phone = false;
            if (g_log) g_log("ihack: quick launch aborted (WAiNK camera did not open)");
        }
    }

    if (!g_active.load(std::memory_order_acquire)) {
        const int old_p = g_ihack_prompt_id.exchange(0, std::memory_order_acq_rel);
        if (old_p != 0 && HUD::_UI_PROMPT_IS_VALID(old_p) != FALSE) {
            HUD::_UI_PROMPT_SET_VISIBLE(old_p, FALSE);
            HUD::_UI_PROMPT_SET_ENABLED(old_p, FALSE);
            HUD::_UI_PROMPT_DELETE(old_p);
        }
        g_ihack_prompt_label_state = -1;
        return any_hijacked_near;
    }

    // Auto-close iHack UI if WAiNK handheld camera is NOT actually open (prevents walking around without phone & bugged floating icons!)
    if (ihack_ms_since_activate() > 950ULL) {
        if (waink_cam_open) {
            s_waink_missing_since_ms = 0;
        } else {
            if (s_waink_missing_since_ms == 0) s_waink_missing_since_ms = now_ms;
            if ((now_ms - s_waink_missing_since_ms) >= 240ULL) {
                uint32_t dbg_v = 0x1FFFFu, dbg_st = 0, dbg_sub = 0;
                read_waink_state_safe(game_base, dbg_v, dbg_st, dbg_sub);
                s_waink_missing_since_ms = 0;
                if (g_log) g_log("ihack: auto-deactivated (WAiNK camera closed st70=%u sub78=%u)", dbg_st, dbg_sub);
                ihack_deactivate(false);
                return any_hijacked_near;
            }
        }
    }

    // Keep WAiNK's native ped/vehicle raycast target handle (+0x58 on 0xBD00AEA7 / 0xA4F6F7FE) cleared while iHack is active!
    // Previously, looking directly at a pedestrian stored their ECS handle in 0xA4F6F7FE (+0x58 != 0x1FFFFu), setting
    // car_card_open = true and hiding the bottom-right "HACK PHONE (X)" prompt the instant you looked at them!
    clear_waink_target_safe(game_base);
    uint32_t waink_veh = 0x1FFFFu, waink_state = 0, waink_sub = 0;
    bool car_card_open = false;

    // Block the game's native WAiNK RB/Q action and any lingering planted sticky-bomb DETONATE prompt while iHack is active
    static constexpr Hash kSuppressRbControls[] = {
        0x17BEC168u, // INPUT_FRONTEND_RB
        0x91E9231Cu, // INPUT_SCRIPT_RB
        0xDE794E3Eu, // INPUT_COVER (RB / Q)
        0x65D24C98u, // INPUT_VEH_HANDBRAKE
        0xB73BCA77u, // INPUT_CONTEXT
        0xD2C28BB4u, // INPUT_CELLPHONE_OPTION
        0xBE354011u, // INPUT_CELLPHONE_EXTRA_OPTION
        0xE8342FF2u, // INPUT_FRONTEND_RRIGHT
        0xC1989F95u, // INPUT_HUD_SPECIAL
        0x2CD8CB47u, // INPUT_CONTEXT_SECONDARY
        0xD9D0E1C0u, // INPUT_JUMP (X on Xbox)
        0x0AE69619u, // INPUT_THROWABLE_ACTION (hides planted sticky-bomb DETONATE [Right D-Pad]/[E] prompt during iHack)
        0x73846677u, // INPUT_DETONATE
    };
    for (Hash ch : kSuppressRbControls) {
        PAD::DISABLE_CONTROL_ACTION(0, ch, TRUE);
        PAD::DISABLE_CONTROL_ACTION(2, ch, TRUE);
    }
    // Keep Xbox X prompt actions enabled for our native bottom-right HACK PHONE / OVERLOAD prompt.
    PAD::ENABLE_CONTROL_ACTION(0, 0xE3BF959Bu, TRUE);
    PAD::ENABLE_CONTROL_ACTION(2, 0xE3BF959Bu, TRUE);
    PAD::ENABLE_CONTROL_ACTION(0, 0x26A18F47u, TRUE);
    PAD::ENABLE_CONTROL_ACTION(2, 0x26A18F47u, TRUE);
    PAD::ENABLE_CONTROL_ACTION(0, 0x6DB8C62Fu, TRUE);
    PAD::ENABLE_CONTROL_ACTION(2, 0x6DB8C62Fu, TRUE);

    // Exit scanner if player died or pressed B / Backspace / Ctrl / Esc (edge-tracked, never using & 1 bit)
    static bool s_prev_b = false;
    static bool s_prev_bk = false;
    static bool s_prev_ctrl = false;
    static bool s_prev_esc = false;
    const bool b_now = (pad_buttons & kPadB) != 0;
    const bool bk_now = (GetAsyncKeyState(VK_BACK) & 0x8000) != 0;
    const bool ctrl_now = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool esc_now = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
    if (g_reset_exit_keys) {
        s_prev_b = b_now;
        s_prev_bk = bk_now;
        s_prev_ctrl = ctrl_now;
        s_prev_esc = esc_now;
        g_reset_exit_keys = false;
    }
    const bool b_edge = b_now && !s_prev_b;
    const bool esc_edge = (bk_now && !s_prev_bk) || (ctrl_now && !s_prev_ctrl) || (esc_now && !s_prev_esc);
    s_prev_b = b_now;
    s_prev_bk = bk_now;
    s_prev_ctrl = ctrl_now;
    s_prev_esc = esc_now;
    // Pad Menu/Start (0x0010) and View/Back (0x0020) open the pause menu / map: close iHack so its world markers never
    // draw over the pause map and weapon/throw controls come back afterwards.
    static bool s_prev_menu = false;
    const bool menu_now = (pad_buttons & 0x0030u) != 0;
    const bool menu_edge = menu_now && !s_prev_menu;
    s_prev_menu = menu_now;
    // Phone put away by the game (pause menu, cutscene, call): iHack must not stay latched on with the phone down.
    static ULONGLONG s_phone_down_since_ms = 0;
    if (phone_up) {
        s_phone_down_since_ms = 0;
    } else if (s_phone_down_since_ms == 0) {
        s_phone_down_since_ms = now_ms;
    }
    const bool phone_gone = !g_pending_waink && ihack_ms_since_activate() > 2500ULL &&
                            s_phone_down_since_ms != 0 && (now_ms - s_phone_down_since_ms) > 1500ULL;
    if (have_ped && ENTITY::IS_ENTITY_DEAD(ped) == FALSE && ihack_ms_since_activate() > 650ULL && (menu_edge || phone_gone)) {
        if (g_log) g_log("ihack: deactivate reason = %s", menu_edge ? "pause/map button" : "phone put away");
        s_phone_down_since_ms = 0;
        ihack_deactivate();
        return any_hijacked_near;
    }

    if (!have_ped || ENTITY::IS_ENTITY_DEAD(ped) != FALSE ||
        (ihack_ms_since_activate() > 650ULL && (b_edge || esc_edge))) {
        if (g_log) g_log("ihack: deactivate reason = %s (b=%d bk=%d ctrl=%d esc=%d)",
                         !have_ped ? "no ped" : (ENTITY::IS_ENTITY_DEAD(ped) != FALSE ? "dead" : "exit key"),
                         b_now ? 1 : 0, bk_now ? 1 : 0, ctrl_now ? 1 : 0, esc_now ? 1 : 0);
        ihack_deactivate();
        return any_hijacked_near;
    }

    ensure_marker_textures();

    // ---- Discover nearby audio sources ---------------------------------------------------------
    std::vector<DetectedSource> sources;

    // 1. Static audio emitters (stores, shops, restaurants, clubs, gas stations, street speakers).
    // Refresh static emitter snapshot at 5 Hz (200ms) to avoid per-frame mutex contention with audio threads.
    // Group speakers accurately by the game interior MLO ID (`venue_id != 0` = exact building/venue across all rooms),
    // or for outdoor speakers (`venue_id == 0`) by matching `env_key` or tight 8m same-floor proximity.
    static ULONGLONG s_last_em_fetch_ms = 0;
    static std::vector<fm::WorldEmitterInfo> s_cached_emitters;
    if (s_last_em_fetch_ms == 0 || (now_ms - s_last_em_fetch_ms) >= 200ULL) {
        s_last_em_fetch_ms = now_ms;
        s_cached_emitters = fm::world_mix_active_emitters(0);
    }
    const auto& emitters = s_cached_emitters;
    struct StickyVenueAnchor {
        int venue_id = 0;
        uint64_t rep_key = 0;
    };
    static std::vector<StickyVenueAnchor> s_sticky_venue_anchors;
    auto get_sticky_venue_key = [&](int vid) -> uint64_t {
        if (vid == 0) return 0;
        for (const auto& sv : s_sticky_venue_anchors) {
            if (sv.venue_id == vid) return sv.rep_key;
        }
        return 0;
    };
    auto set_sticky_venue_key = [&](int vid, uint64_t rkey) {
        if (vid == 0 || rkey == 0) return;
        for (auto& sv : s_sticky_venue_anchors) {
            if (sv.venue_id == vid) { sv.rep_key = rkey; return; }
        }
        if (s_sticky_venue_anchors.size() >= 32) s_sticky_venue_anchors.erase(s_sticky_venue_anchors.begin());
        s_sticky_venue_anchors.push_back({vid, rkey});
    };
    const int eff_player_interior = (cur_player_interior != 0)
        ? cur_player_interior
        : INTERIOR::GET_INTERIOR_AT_COORDS(ped_pos);
    auto add_or_merge_static = [&](uint64_t key, uint64_t env_key, int venue_id, Vector3 p, float d, bool hijacked, uint32_t st_hash) {
        const Vector3 raw_em{p.x, p.y, p.z - 0.25f};
        if (fm::world_mix_is_emitter_muted(key) || is_prop_recently_detonated(key, 0, raw_em, now_ms)) return;
        float cand_sx = 0.5f, cand_sy = 0.5f;
        const bool cand_on = project_world(p, cand_sx, cand_sy);
        for (auto& ex : sources) {
            if (ex.kind != SourceKind::StaticEmitter) continue;
            // Only merge duplicate sub-streams occupying the same physical speaker cabinet (<= 1.65m),
            // so every distinct wall, ceiling, shelf, or stage speaker appears as an individual targetable/detonatable source!
            const float dx = ex.world_pos.x - p.x;
            const float dy = ex.world_pos.y - p.y;
            const float dz = ex.world_pos.z - p.z;
            const bool should_merge = (ex.key == key) || ((dx * dx + dy * dy + dz * dz) <= (1.65f * 1.65f));
            if (should_merge) {
                ex.hijacked = ex.hijacked || hijacked;
                if (venue_id != 0 && ex.venue_id == 0) ex.venue_id = venue_id;
                const uint64_t sticky_k = get_sticky_venue_key(ex.venue_id);
                // Keep a merged cabinet's representative key & 3D position stable across frames unless updating the
                // exact same emitter key or locking onto the venue's sticky anchor, preventing 1.6m sub-stream bounce!
                const bool take_cand = (ex.key == key) ||
                                       (sticky_k != 0 && key == sticky_k && ex.key != sticky_k && cand_on);
                if (take_cand) {
                    ex.key = key;
                    ex.env_key = env_key;
                    ex.world_pos = p;
                    ex.raw_pos = raw_em;
                    ex.dist_m = d;
                    ex.sx = cand_sx;
                    ex.sy = cand_sy;
                    ex.on_screen = cand_on;
                    if (st_hash) ex.station_hash = st_hash;
                    if (cand_on && ex.venue_id != 0) set_sticky_venue_key(ex.venue_id, key);
                }
                return;
            }
        }
        DetectedSource s{};
        s.kind = SourceKind::StaticEmitter;
        s.key = key;
        s.env_key = env_key;
        s.venue_id = venue_id;
        s.hijacked = hijacked;
        s.station_hash = st_hash;
        s.label = "SPEAKER";
        s.world_pos = p;
        s.raw_pos = raw_em;
        s.dist_m = d;
        s.sx = cand_sx;
        s.sy = cand_sy;
        s.on_screen = cand_on;
        if (cand_on && venue_id != 0 && get_sticky_venue_key(venue_id) == 0) {
            set_sticky_venue_key(venue_id, key);
        }
        sources.push_back(s);
    };
    auto is_listener_locked_pos = [&](float ex_x, float ex_y, float ex_z) -> bool {
        const float hdx = ex_x - ped_pos.x;
        const float hdy = ex_y - ped_pos.y;
        return ((hdx * hdx + hdy * hdy) < (1.45f * 1.45f)) && (std::abs(ex_z - ped_pos.z) < 1.75f);
    };
    for (const auto& e : emitters) {
        if (!e.has_pos) continue;
        // Skip 2D interior room music streams whose [obj+0x3F0] coordinate tracks the listener / player ped body!
        if (is_listener_locked_pos(e.x, e.y, e.z)) continue;
        Vector3 p{e.x, e.y, e.z + 0.25f};
        float dx = p.x - ped_pos.x, dy = p.y - ped_pos.y, dz = p.z - ped_pos.z;
        float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d > kScanRadiusM) continue;
        const int vid = get_emitter_venue_id(e.key, e.x, e.y, e.z);
        add_or_merge_static(e.key, e.env_key, vid, p, d, e.hijacked, e.active_station);
    }
    // Keep nearby hijacked static emitters with true 3D anchors visible for restore (never listener-locked onto player)
    for (const auto& hs : g_hijacked_statics) {
        if (!hs.has_anchor || !hs.is_emitter || !fm::world_mix_is_emitter_hijacked(hs.key)) continue;
        if (is_listener_locked_pos(hs.x, hs.y, hs.z)) continue;
        const float dx = hs.x - ped_pos.x, dy = hs.y - ped_pos.y, dz = hs.z - ped_pos.z;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d > kScanRadiusM) continue;
        add_or_merge_static(hs.key, 0, hs.venue_id, Vector3{hs.x, hs.y, hs.z + 0.25f}, d, true, 0x43555354u);
    }

    // 2. Bluetooth / portable speaker props & tunable world radios (exclude player's own attached earbuds)
    auto add_radio_prop = [&](uint64_t lo, uint64_t hi) {
        for (const auto& ex : sources) {
            if (ex.kind == SourceKind::RadioProp && ex.key == lo && ex.ent_hi == hi) return;
        }
        Entity ent{lo, hi};
        if (!ent.valid() || ENTITY::DOES_ENTITY_EXIST(ent) == FALSE) return;
        if (ENTITY::IS_ENTITY_A_VEHICLE(ent) != FALSE) return; // vehicles are handled by the dedicated VEHICLE STEREO section
        if (ENTITY::IS_ENTITY_ATTACHED_TO_ENTITY(ent, ped) != FALSE) return;
        {
            const Entity att = ENTITY::GET_ENTITY_ATTACHED_TO(ent);
            if (att.valid() && ENTITY::IS_ENTITY_A_VEHICLE(att) != FALSE) return;
        }
        const Vector3 ep = ENTITY::GET_ENTITY_COORDS(ent, TRUE);
        if (is_prop_recently_detonated(lo, hi, ep, now_ms)) return;
        const float dx = ep.x - ped_pos.x, dy = ep.y - ped_pos.y, dz = ep.z - ped_pos.z;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d < 0.85f || d > kRadioPropRadiusM) return;
        DetectedSource s{};
        s.kind = SourceKind::RadioProp;
        s.key = lo;
        s.ent_hi = hi;
        s.venue_id = get_prop_venue_id(ent, ep);
        if (s.venue_id == 0 && cur_player_interior != 0) s.venue_id = cur_player_interior;
        s.world_pos = Vector3{ep.x, ep.y, ep.z + 0.45f};
        s.raw_pos = ep;
        s.dist_m = d;
        s.on_screen = project_world(s.world_pos, s.sx, s.sy);
        s.station_hash = entity_station_safe(game_base, lo, hi);
        s.hijacked = is_entity_hijacked(lo, hi);
        s.label = "RADIO / SPEAKER";
        sources.push_back(s);
    };
    const auto props = fm::radio_objects_list();
    for (const auto& o : props) {
        add_radio_prop(o.lo, o.hi);
    }
    // Persistent ItemSet + radio object cache: keep the ItemSet alive while iHack is active so
    // transient CObject handles returned by _GET_OBJECT_FROM_INDEXED_ITEM are never invalidated
    // on the next frame (which previously caused beach speakers to flash for 1 frame and vanish).
    struct CachedRadioObj {
        uint64_t stable_id = 0;
        Entity ent{};
        Vector3 pos{};
        uint32_t st = 0;
        int venue_id = 0;
        ULONGLONG last_seen_ms = 0;
    };
    static uint64_t s_next_radio_id = 1;
    static ULONGLONG s_last_obj_scan_ms = 0;
    static uint64_t s_next_elec_id = 100001;
    struct CachedElecObj {
        uint64_t stable_id = 0;
        Entity ent{};
        Vector3 pos{};
        float marker_z_off = 0.25f;
        uint32_t model_hash = 0;
        const char* label = "ELECTRONICS";
        ULONGLONG last_seen_ms = 0;
        bool is_reg = false;
        bool is_atm = false;
    };
    static std::vector<CachedElecObj> s_cached_elec_objs;
    static std::vector<CachedRadioObj> s_cached_radio_objs;
    static int s_last_near_obj_cnt = 0;
    static int s_last_is_obj_cnt = 0;
    static int s_obj_flag = 3;
    const bool rb_holding_now = ((pad_buttons & kPadRb) != 0) ||
                                ((GetAsyncKeyState('Q') & 0x8000) != 0) ||
                                ((pad_buttons & kPadX) != 0) ||
                                ((GetAsyncKeyState('R') & 0x8000) != 0);
    // Pause re-scanning while RB/Q is held so handles never rotate mid-hack!
    // Only run ItemSet scan when player moved >3.5m (with 1.6s cooldown) or every 4s max,
    // using a tight 16m sphere (5.3x less volume than 28m) and cap 96 to eliminate main-thread frame stutters!
    static Vector3 s_last_obj_scan_pos{};
    static bool s_have_obj_scan_pos = false;
    const float moved_dx = ped_pos.x - s_last_obj_scan_pos.x;
    const float moved_dy = ped_pos.y - s_last_obj_scan_pos.y;
    const float moved_dz = ped_pos.z - s_last_obj_scan_pos.z;
    const bool moved_enough = !s_have_obj_scan_pos || ((moved_dx * moved_dx + moved_dy * moved_dy + moved_dz * moved_dz) >= (3.5f * 3.5f));
    const ULONGLONG obj_elapsed = now_ms - s_last_obj_scan_ms;
    if (!rb_holding_now && (s_last_obj_scan_ms == 0 || (moved_enough && obj_elapsed >= 1600ULL) || obj_elapsed >= 4000ULL)) {
        s_last_obj_scan_ms = now_ms;
        s_last_obj_scan_pos = ped_pos;
        s_have_obj_scan_pos = true;
        // Evict only stale (>12s unseen & not hijacked) or far-away (>55m) objects
        for (size_t ci = 0; ci < s_cached_radio_objs.size();) {
            const auto& c = s_cached_radio_objs[ci];
            const float dx = c.pos.x - ped_pos.x, dy = c.pos.y - ped_pos.y, dz = c.pos.z - ped_pos.z;
            const bool hij = is_entity_hijacked(c.ent.a, c.ent.b, &c.pos);
            if ((dx * dx + dy * dy + dz * dz) > (55.0f * 55.0f) || (!hij && (now_ms - c.last_seen_ms) > 12000ULL)) {
                s_cached_radio_objs.erase(s_cached_radio_objs.begin() + static_cast<ptrdiff_t>(ci));
                continue;
            }
            ++ci;
        }
        s_last_near_obj_cnt = 0;
        s_last_is_obj_cnt = 0;
        const float eff_elec_rad = (eff_player_interior != 0) ? kElecIndoorRadiusM : kElecOutdoorRadiusM;
        const float evict_elec_rad = eff_elec_rad + 1.5f;
        for (size_t ei = 0; ei < s_cached_elec_objs.size();) {
            const auto& e = s_cached_elec_objs[ei];
            const float dx = e.pos.x - ped_pos.x, dy = e.pos.y - ped_pos.y, dz = e.pos.z - ped_pos.z;
            if ((dx * dx + dy * dy + dz * dz) > (evict_elec_rad * evict_elec_rad) ||
                (now_ms - e.last_seen_ms) > 10000ULL ||
                is_prop_recently_detonated(e.ent.a, e.ent.b, e.pos, now_ms)) {
                s_cached_elec_objs.erase(s_cached_elec_objs.begin() + static_cast<ptrdiff_t>(ei));
                continue;
            }
            ++ei;
        }

        // Gather engine-verified store Cash Register props (PED::_GET_PED_REGISTER_PROP on nearby store clerks via
        // PED::GET_PED_NEARBY_PEDS) and whitelisted electronic CScenarioPoint props (ATM / Register / Vending / Arcade / DJ / Computer).
        static std::vector<uint64_t> s_verified_register_mkeys;
        std::vector<Entity> verified_reg_ents;
        std::vector<uintptr_t> verified_reg_cents;
        {
            const auto& api_r = adapter::api();
            const auto clerk_peds = scan_nearby_peds(ped, 20.0f, 16);
            for (const auto& near_ped : clerk_peds) {
                for (int ri = 0; ri < 3; ++ri) {
                    Entity reg_prop = PED::_GET_PED_REGISTER_PROP(near_ped, ri, FALSE);
                    if (!reg_prop.valid() || ENTITY::DOES_ENTITY_EXIST(reg_prop) == FALSE) {
                        reg_prop = PED::_GET_PED_REGISTER_PROP(near_ped, ri, TRUE);
                    }
                    if (!reg_prop.valid() || ENTITY::DOES_ENTITY_EXIST(reg_prop) == FALSE ||
                        ENTITY::IS_ENTITY_AN_OBJECT(reg_prop) == FALSE) {
                        continue;
                    }
                    verified_reg_ents.push_back(reg_prop);
                    if (api_r.resolve_entity) {
                        const uint64_t raw_r[2] = {reg_prop.a, reg_prop.b};
                        if (uint8_t* rc = api_r.resolve_entity(raw_r)) {
                            verified_reg_cents.push_back(reinterpret_cast<uintptr_t>(rc));
                        }
                    }
                    const uint64_t rmkey = adapter::natives::get_entity_model_key(reg_prop);
                    if (rmkey != 0 && s_verified_register_mkeys.size() < 64 &&
                        std::find(s_verified_register_mkeys.begin(), s_verified_register_mkeys.end(), rmkey) ==
                            s_verified_register_mkeys.end()) {
                        s_verified_register_mkeys.push_back(rmkey);
                        if (g_log) g_log("ihack: verified shop register model=0x%llX via _GET_PED_REGISTER_PROP",
                                         (unsigned long long)rmkey);
                    }
                }
            }
        }
        VerifiedScenProp scen_props[64]{};
        const int num_scen_props = collect_electronic_scenario_props_seh(
            game_base, ped_pos, eff_elec_rad + 1.5f, scen_props, 64);

        // Count nearby venue music emitters so elevated DJ-deck detection ONLY runs inside actual multi-speaker club/bar venues.
        int indoor_music_emitter_cnt = 0;
        if (eff_player_interior != 0) {
            for (const auto& em : emitters) {
                if (!em.has_pos) continue;
                const float dx = em.x - ped_pos.x, dy = em.y - ped_pos.y, dz = em.z - ped_pos.z;
                if ((dx * dx + dy * dy + dz * dz) <= (24.0f * 24.0f)) ++indoor_music_emitter_cnt;
            }
        }

        // Direct spatial octree + CObjectPool + CDummyObjectPool prop sweep (replaces 256-capped _GET_ENTITIES_NEAR_POINT
        // which completely missed CDummyObject static ATMs, cash registers, CRT monitors, printers, and shelf speakers!).
        const float max_scan_rad = (std::max)(kRadioPropRadiusM, eff_elec_rad);
        std::vector<RawWorldPropCand> raw_cands(1024);
        int num_raw = collect_nearby_world_props_seh(game_base, ped_pos, max_scan_rad, raw_cands.data(), 1024);
        // Also ensure any CScenarioPoint-attached CEntity*, clerk-verified Cash Register (_GET_PED_REGISTER_PROP),
        // AND nearby native ITEMSET CObjects (_GET_ENTITIES_NEAR_POINT) are always included in raw_cands!
        {
            const auto& api_s = adapter::api();
            auto push_unique_cent = [&](uint8_t* sc_ent) {
                if (!sc_ent || num_raw >= static_cast<int>(raw_cands.size())) return;
                for (int ri = 0; ri < num_raw; ++ri) {
                    if (raw_cands[ri].c_ent == sc_ent) return;
                }
                RawWorldPropCand cand{};
                if (try_read_c_entity_world_cand_seh(sc_ent, ped_pos, cand)) {
                    raw_cands[num_raw++] = cand;
                }
            };
            if (api_s.sector_to_world) {
                for (int si = 0; si < num_scen_props; ++si) {
                    push_unique_cent(reinterpret_cast<uint8_t*>(scen_props[si].c_ent));
                }
                for (uintptr_t rc : verified_reg_cents) {
                    push_unique_cent(reinterpret_cast<uint8_t*>(rc));
                }
                // Direct native ATM lookup for known ATM model hashes (works even on unpromoted CDummyObject ATMs!)
                static constexpr Hash kKnownAtmHashes[] = {
                    0xCC179926u, // prop_atm_01
                    0xBCDEFAB5u, // prop_atm_02
                    0xAEA85E48u, // prop_atm_03
                    0x1E34B5C2u, // prop_fleeca_atm
                };
                if (api_s.resolve_entity) {
                    for (Hash ah : kKnownAtmHashes) {
                        Entity aent = OBJECT::GET_CLOSEST_OBJECT_OF_TYPE(ped, eff_elec_rad, ah, FALSE, FALSE, FALSE);
                        if (aent.valid() && ENTITY::DOES_ENTITY_EXIST(aent) != FALSE) {
                            const uint64_t raw_a[2] = {aent.a, aent.b};
                            if (uint8_t* ac = api_s.resolve_entity(raw_a)) {
                                push_unique_cent(ac);
                            }
                        }
                    }
                }
            }
        }
        raw_cands.resize(static_cast<size_t>(num_raw));
        s_last_near_obj_cnt = num_raw;

        uintptr_t local_ped_cent = 0;
        {
            const auto& api_lp = adapter::api();
            if (api_lp.p_local_ped && *api_lp.p_local_ped) {
                local_ped_cent = reinterpret_cast<uintptr_t>(*api_lp.p_local_ped);
            }
        }

        // Sort closest-first across ALL nearby CObject + CDummyObject + CBuilding props!
        std::sort(raw_cands.begin(), raw_cands.end(), [](const RawWorldPropCand& a, const RawWorldPropCand& b) { return a.d2 < b.d2; });
        const float elec_r2 = eff_elec_rad * eff_elec_rad;
        const size_t eval_cap = (raw_cands.size() < 128u) ? raw_cands.size() : 128u;
        size_t elec_inspected = 0;
        bool scen_matched[64]{};
        static int s_last_diag_interior = -9999;
        const bool want_prop_diag = (eff_player_interior != s_last_diag_interior);
        int diag_logged = 0;

        auto register_radio_cand = [&](const Entity& obj, uint8_t* c_ent, const Vector3& ep, uint32_t st, float odz, float d2) {
            ++s_last_is_obj_cnt;
            const uint64_t key_lo = obj.valid() ? obj.a : reinterpret_cast<uint64_t>(c_ent);
            const uint64_t key_hi = obj.valid() ? obj.b : 0ULL;
            int vid = obj.valid() ? get_prop_venue_id(obj, ep) : INTERIOR::GET_INTERIOR_AT_COORDS(ep);
            if (vid == 0 && eff_player_interior != 0) {
                if (std::abs(odz) <= 9.0f && d2 <= (30.0f * 30.0f)) vid = eff_player_interior;
            }
            if (obj.valid() && vid != 0 && is_venue_hijacked(vid) && !is_entity_hijacked(obj.a, obj.b, &ep)) {
                set_entity_hijacked(game_base, obj.a, obj.b, SourceKind::RadioProp, true, &ep, &ped_pos);
            }
            bool updated = false;
            for (auto& ex : s_cached_radio_objs) {
                const float ddx = ex.pos.x - ep.x, ddy = ex.pos.y - ep.y, ddz = ex.pos.z - ep.z;
                if ((key_hi != 0 && ex.ent.a == key_lo && ex.ent.b == key_hi) ||
                    (ddx * ddx + ddy * ddy + ddz * ddz) < (0.18f * 0.18f)) {
                    if (obj.valid()) ex.ent = obj;
                    ex.pos = ep;
                    if (st != 0) ex.st = st;
                    if (vid != 0) ex.venue_id = vid;
                    ex.last_seen_ms = now_ms;
                    updated = true;
                    break;
                }
            }
            if (!updated) {
                Entity store_ent = obj.valid() ? obj : Entity{};
                s_cached_radio_objs.push_back({s_next_radio_id++, store_ent, ep, st, vid, now_ms});
            }
        };

        for (size_t idx = 0; idx < raw_cands.size(); ++idx) {
            uint8_t* c_ent = raw_cands[idx].c_ent;
            const Vector3& ep = raw_cands[idx].pos;
            const float d2 = raw_cands[idx].d2;
            const float odz = ep.z - ped_pos.z;
            if (!c_ent || reinterpret_cast<uintptr_t>(c_ent) == local_ped_cent) continue;

            // Check ALL nearby CObject radio stations directly on CEntity* (ZERO script GUID allocations!)
            // so dense buildings/courtyards (900+ props) NEVER drop speakers and NEVER exhaust fwScriptGuid pool!
            uint32_t st = 0;
            Entity existing_obj{};
            if (raw_cands[idx].etype == 4) {
                st = query_cent_station_hash_no_guid_seh(c_ent);
            }
            const bool has_st = (st != 0 && st != 0x077E9145u && st != 0xFFFFFFFFu);
            const bool is_hij_radio = (raw_cands[idx].etype == 4) && is_pos_hijacked_radio_prop(ep);
            if (has_st || is_hij_radio) {
                try_c_entity_to_guid_seh(c_ent, existing_obj);
                if (existing_obj.valid()) {
                    if (ENTITY::IS_ENTITY_ATTACHED_TO_ANY_PED(existing_obj) != FALSE ||
                        ENTITY::IS_ENTITY_ATTACHED_TO_ANY_VEHICLE(existing_obj) != FALSE) {
                        continue;
                    }
                    if (!is_prop_recently_detonated(existing_obj.a, existing_obj.b, ep, now_ms)) {
                        register_radio_cand(existing_obj, c_ent, ep, st, odz, d2);
                    }
                }
                continue;
            }
            if (d2 > elec_r2 || elec_inspected >= eval_cap) continue;

            uint64_t mkey = 0;
            float sx = 0.0f, sy = 0.0f, szd = 0.0f, min_z = 0.0f;
            bool not_carriable = true;
            if (!read_cent_model_dims_seh(c_ent, mkey, sx, sy, szd, min_z, not_carriable)) {
                if (!existing_obj.valid()) continue;
                mkey = adapter::natives::get_entity_model_key(existing_obj);
                if (!get_model_size_64(mkey, sx, sy, szd, min_z)) continue;
                not_carriable = !adapter::natives::is_object_carriable(existing_obj);
            }

            float d0 = sx, d1 = sy, d2s = szd;
            if (d0 > d1) std::swap(d0, d1);
            if (d1 > d2s) std::swap(d1, d2s);
            if (d0 > d1) std::swap(d0, d1);
            const float min_d = d0, mid_d = d1, max_d = d2s;
            if (max_d < 0.12f || max_d > 2.65f) continue;

            ++elec_inspected;
            ElecObjSignals sig{};
            (void)inspect_electronic_cent_seh(game_base, c_ent, sig);
            if (sig.is_door) continue;

            const float max_xy = (std::max)(sx, sy);
            const float min_xy = (std::min)(sx, sy);
            const float vol = sx * sy * szd;
            const float bottom_z = ep.z + min_z;
            const float rel_bottom_z = bottom_z - ped_pos.z;

            // Detect silent physical radio / speaker props (shelf speakers, wall speakers, boomboxes with st == 0)
            const bool is_speaker_prop =
                (sig.tag_radio || sig.mat_speaker) &&
                min_d >= 0.05f && max_d >= 0.14f && max_d <= 1.85f && vol <= 1.25f;
            if (is_speaker_prop) {
                Entity spk_obj = existing_obj;
                if (!spk_obj.valid()) promote_c_entity_to_script_handle_seh(c_ent, spk_obj);
                const uint64_t chk_lo = spk_obj.valid() ? spk_obj.a : reinterpret_cast<uint64_t>(c_ent);
                const uint64_t chk_hi = spk_obj.valid() ? spk_obj.b : 0ULL;
                if (!is_prop_recently_detonated(chk_lo, chk_hi, ep, now_ms)) {
                    const uint32_t spk_st = spk_obj.valid() ? entity_station_safe(game_base, spk_obj.a, spk_obj.b) : 0u;
                    register_radio_cand(spk_obj, c_ent, ep, spk_st, odz, d2);
                }
                continue;
            }

            const int prop_vid = existing_obj.valid() ? get_prop_venue_id(existing_obj, ep) : INTERIOR::GET_INTERIOR_AT_COORDS(ep);
            const bool is_indoor_prop = (eff_player_interior != 0) || (prop_vid != 0);

            bool is_verified_reg = false;
            for (uintptr_t rc : verified_reg_cents) {
                if (rc == sig.c_ent) { is_verified_reg = true; break; }
            }
            if (!is_verified_reg && existing_obj.valid()) {
                for (const auto& re : verified_reg_ents) {
                    if (re.a == existing_obj.a && re.b == existing_obj.b) { is_verified_reg = true; break; }
                }
            }
            if (!is_verified_reg && mkey != 0 && is_indoor_prop && not_carriable &&
                rel_bottom_z >= -0.45f && rel_bottom_z <= 0.75f) {
                is_verified_reg = (std::find(s_verified_register_mkeys.begin(),
                                             s_verified_register_mkeys.end(), mkey) != s_verified_register_mkeys.end());
            }
            ElecDeviceKind scen_kind = ElecDeviceKind::None;
            if (sig.c_ent != 0) {
                for (int si = 0; si < num_scen_props; ++si) {
                    if (scen_props[si].c_ent != 0 && scen_props[si].c_ent == sig.c_ent) {
                        scen_kind = scen_props[si].kind;
                        scen_matched[si] = true;
                        if (scen_kind == ElecDeviceKind::PosRegister) {
                            is_verified_reg = true;
                            if (mkey != 0 && s_verified_register_mkeys.size() < 64 &&
                                std::find(s_verified_register_mkeys.begin(), s_verified_register_mkeys.end(), mkey) ==
                                    s_verified_register_mkeys.end()) {
                                s_verified_register_mkeys.push_back(mkey);
                            }
                        }
                        break;
                    }
                }
            }
            // Match unattached world-space ATM / electronic CScenarioPoints placed directly in front of a wall ATM or kiosk!
            if (scen_kind == ElecDeviceKind::None && not_carriable && szd >= 0.35f && max_d >= 0.35f && max_d <= 2.65f) {
                for (int si = 0; si < num_scen_props; ++si) {
                    if (scen_props[si].c_ent != 0 || !scen_props[si].has_world_pos) continue;
                    const float sdx = scen_props[si].world_pos.x - ep.x;
                    const float sdy = scen_props[si].world_pos.y - ep.y;
                    const float sdz = std::fabs(scen_props[si].world_pos.z - ep.z);
                    if ((sdx * sdx + sdy * sdy) <= (1.45f * 1.45f) && sdz <= 1.55f) {
                        scen_kind = scen_props[si].kind;
                        scen_matched[si] = true;
                        break;
                    }
                }
            }

            static std::vector<uint64_t> s_verified_atm_mkeys;
            const uint32_t mhash32 = static_cast<uint32_t>(mkey);
            const bool is_known_atm_mhash =
                (mkey == 0xB04DC47D9F146A23ULL /*standalone FREE CASH ATM (0.58x0.53x1.38m, store/motel/lobby)*/ ||
                 mhash32 == 0x9F146A23u ||
                 mhash32 == 0xCC179926u /*prop_atm_01*/ ||
                 mhash32 == 0xBCDEFAB5u /*prop_atm_02*/ ||
                 mhash32 == 0xAEA85E48u /*prop_atm_03*/ ||
                 mhash32 == 0x1E34B5C2u /*prop_fleeca_atm*/ ||
                 (mkey != 0ULL && std::find(s_verified_atm_mkeys.begin(), s_verified_atm_mkeys.end(), mkey) != s_verified_atm_mkeys.end()));
            const bool is_known_card_reader_mhash =
                (mkey == 0x7D944108AF14F7BDULL); // Store checkout PIN pad / card reader (0.13x0.20x0.21m)
            const bool is_known_pos_reg_mhash =
                (mkey == 0x7BA37DEC1485C5B0ULL || // Store checkout Cash Register / POS (0.46x0.40x0.46m)
                 mkey == 0x6A54FCE6354A2F0DULL);  // Store checkout Cash Register / POS variant (0.46x0.44x0.39m)

            ElecDeviceKind kind = ElecDeviceKind::None;
            if (sig.tag_atm || is_known_atm_mhash) {
                kind = ElecDeviceKind::AtmKiosk;
            } else if (is_known_card_reader_mhash) {
                kind = ElecDeviceKind::CardReader;
            } else if (is_known_pos_reg_mhash) {
                kind = ElecDeviceKind::PosRegister;
            } else if (sig.tag_cctv) {
                kind = ElecDeviceKind::CctvCamera;
            } else if (sig.tag_alarm) {
                kind = ElecDeviceKind::AlarmPanel;
            } else if (sig.tag_phone && not_carriable && max_d >= 0.14f && max_d <= 1.85f) {
                kind = (is_indoor_prop && rel_bottom_z >= -0.30f && rel_bottom_z <= 0.75f && max_d <= 0.50f)
                    ? ElecDeviceKind::PosRegister
                    : ElecDeviceKind::Payphone;
            } else if (is_verified_reg) {
                kind = ElecDeviceKind::PosRegister;
            } else if (scen_kind != ElecDeviceKind::None) {
                kind = scen_kind;
            } else if (sig.has_electronic_material() && not_carriable) {
                const bool valid_device_bounds =
                    min_d >= 0.025f && mid_d >= 0.08f && max_d >= 0.11f && max_d <= 2.45f &&
                    szd >= 0.03f && szd <= 2.40f && vol >= 0.0003f && vol <= 2.40f;
                const bool is_light_strip =
                    !sig.mat_tv_screen && !sig.mat_vending && !sig.mat_arcade && !sig.mat_atm_or_reg && !sig.mat_printer &&
                    (((max_xy / (std::max)(min_xy, 0.01f)) > 4.2f && szd < 0.24f) ||
                     (rel_bottom_z > 1.55f && max_d > 0.65f));
                if (valid_device_bounds && !is_light_strip) {
                    if (sig.mat_vending) {
                        kind = ElecDeviceKind::Vending;
                    } else if (sig.mat_arcade) {
                        kind = ElecDeviceKind::Arcade;
                    } else if (sig.mat_atm_or_reg) {
                        // Support full-height floor ATMs, wall-recessed bank ATMs (szd >= 0.42m, max_xy >= 0.34m), and countertop ATMs!
                        kind = (!is_indoor_prop || szd >= 0.90f || (szd >= 0.42f && min_xy >= 0.24f && max_xy <= 0.96f))
                            ? ElecDeviceKind::AtmKiosk
                            : ElecDeviceKind::PosRegister;
                    } else if ((sig.mat_tv_screen || sig.mat_electronic) &&
                               rel_bottom_z >= -1.65f && rel_bottom_z <= 0.48f &&
                               szd >= 0.92f && szd <= 2.30f && min_xy >= 0.26f && max_xy >= 0.36f && max_xy <= 1.20f &&
                               (max_xy / (std::max)(min_xy, 0.01f)) <= 2.8f) {
                        // Standalone indoor/outdoor floor ATM kiosk (e.g. motel/lobby/store ATM with screen + metal/plastic shell)
                        kind = ElecDeviceKind::AtmKiosk;
                    } else if (sig.mat_printer) {
                        kind = ElecDeviceKind::Computer;
                    } else if (rel_bottom_z >= 1.45f && rel_bottom_z <= 3.50f && max_d <= 0.58f && !sig.mat_tv_screen) {
                        kind = ElecDeviceKind::CctvCamera;
                    } else if (max_d <= 0.36f && mid_d <= 0.26f && rel_bottom_z >= -0.25f && rel_bottom_z <= 0.75f) {
                        kind = ElecDeviceKind::CardReader;
                    } else if (sig.mat_tv_screen) {
                        if (min_d <= 0.28f && max_xy >= 0.50f && szd >= 0.28f) {
                            kind = ElecDeviceKind::TvDisplay;
                        } else if (is_indoor_prop && rel_bottom_z >= -0.30f && rel_bottom_z <= 0.75f &&
                                   min_xy >= 0.16f && max_xy <= 0.72f && szd >= 0.10f && szd <= 0.58f) {
                            kind = (szd >= 0.32f && min_xy >= 0.28f) ? ElecDeviceKind::TvDisplay : ElecDeviceKind::PosRegister;
                        } else {
                            kind = ElecDeviceKind::Computer;
                        }
                    } else {
                        kind = ElecDeviceKind::GenericElec;
                    }
                }
            } else if (not_carriable && sig.mat_glass_lens && sig.mat_has_rigid_shell &&
                       !sig.mat_non_elec_kitchen_or_goods &&
                       rel_bottom_z >= 1.50f && rel_bottom_z <= 3.45f &&
                       min_d >= 0.07f && mid_d >= 0.09f && max_d >= 0.11f && max_d <= 0.46f &&
                       szd >= 0.07f && szd <= 0.42f &&
                       (max_xy / (std::max)(min_xy, 0.01f)) <= 2.4f) {
                kind = ElecDeviceKind::CctvCamera;
            } else if (not_carriable && sig.mat_glass_lens && sig.mat_has_rigid_shell &&
                       !sig.mat_non_elec_kitchen_or_goods &&
                       rel_bottom_z >= -1.65f && rel_bottom_z <= 0.48f &&
                       szd >= 0.90f && szd <= 2.30f && min_xy >= 0.26f && max_xy >= 0.36f && max_xy <= 1.20f &&
                       (max_xy / (std::max)(min_xy, 0.01f)) <= 2.8f) {
                // Standalone floor ATM kiosk with screen glass + metal/plastic shell
                kind = ElecDeviceKind::AtmKiosk;
            } else if (is_indoor_prop && not_carriable &&
                       sig.mat_glass_lens && sig.mat_has_rigid_shell && !sig.mat_non_elec_kitchen_or_goods &&
                       rel_bottom_z >= -0.28f && rel_bottom_z <= 0.85f &&
                       min_xy >= 0.18f && max_xy >= 0.24f && max_xy <= 0.76f &&
                       szd >= 0.10f && szd <= 0.82f && vol >= 0.005f && vol <= 0.32f &&
                       (!existing_obj.valid() || ENTITY::IS_ENTITY_UPRIGHT(existing_obj, 25.0f) != FALSE)) {
                // Countertop ATM (szd >= 0.50m), CRT/desk monitor, or POS cash register
                kind = (szd >= 0.50f && min_xy >= 0.28f) ? ElecDeviceKind::AtmKiosk : ElecDeviceKind::PosRegister;
            } else if (is_indoor_prop && indoor_music_emitter_cnt >= 2 &&
                       not_carriable && sig.mat_has_rigid_shell && !sig.mat_non_elec_kitchen_or_goods &&
                       rel_bottom_z >= 0.62f && rel_bottom_z <= 1.48f &&
                       min_xy >= 0.24f && max_xy >= 0.32f && max_d <= 0.96f &&
                       szd >= 0.06f && szd <= 0.34f && vol <= 0.18f &&
                       (!existing_obj.valid() || ENTITY::IS_ENTITY_UPRIGHT(existing_obj, 20.0f) != FALSE)) {
                for (const auto& em : emitters) {
                    if (!em.has_pos) continue;
                    const float em_rel_z = em.z - ped_pos.z;
                    if (em_rel_z < 0.25f || em_rel_z > 1.75f) continue;
                    const float dx = em.x - ep.x, dy = em.y - ep.y, dz = em.z - ep.z;
                    if ((dx * dx + dy * dy) <= (1.20f * 1.20f) && std::fabs(dz) <= 0.65f) {
                        kind = ElecDeviceKind::DjEquipment;
                        break;
                    }
                }
            }

            if (kind != ElecDeviceKind::None) {
                Entity match_obj = existing_obj;
                if (!match_obj.valid()) {
                    promote_c_entity_to_script_handle_seh(c_ent, match_obj);
                }
                const uint64_t key_lo = match_obj.valid() ? match_obj.a : reinterpret_cast<uint64_t>(c_ent);
                const uint64_t key_hi = match_obj.valid() ? match_obj.b : 0ULL;
                if (is_prop_recently_detonated(key_lo, key_hi, ep, now_ms)) continue;
                const bool is_atm_dev = (kind == ElecDeviceKind::AtmKiosk);
                if (is_atm_dev && mkey != 0ULL && s_verified_atm_mkeys.size() < 64 &&
                    std::find(s_verified_atm_mkeys.begin(), s_verified_atm_mkeys.end(), mkey) == s_verified_atm_mkeys.end()) {
                    s_verified_atm_mkeys.push_back(mkey);
                }
                const bool is_counter_pos = (kind == ElecDeviceKind::PosRegister ||
                                             kind == ElecDeviceKind::CardReader);
                const float m_z_off = is_atm_dev
                    ? std::clamp(min_z + szd * 0.62f, 0.25f, 1.20f)
                    : 0.25f;
                const char* elbl = classify_electronic_device_label(
                    kind, is_indoor_prop, sig,
                    sx, sy, szd, min_d, mid_d, max_d, rel_bottom_z);
                Entity store_ent = match_obj.valid() ? match_obj : Entity{};
                bool upd = false;
                for (auto& ex : s_cached_elec_objs) {
                    const float ddx = ex.pos.x - ep.x, ddy = ex.pos.y - ep.y, ddz = ex.pos.z - ep.z;
                    if ((key_hi != 0 && ex.ent.a == key_lo && ex.ent.b == key_hi) ||
                        (ddx * ddx + ddy * ddy + ddz * ddz) < (0.20f * 0.20f)) {
                        if (match_obj.valid()) ex.ent = match_obj;
                        ex.pos = ep;
                        ex.marker_z_off = m_z_off;
                        ex.model_hash = static_cast<uint32_t>(mkey);
                        ex.label = elbl;
                        ex.last_seen_ms = now_ms;
                        ex.is_reg = is_counter_pos;
                        ex.is_atm = is_atm_dev;
                        upd = true;
                        break;
                    }
                }
                if (!upd && s_cached_elec_objs.size() < 64) {
                    s_cached_elec_objs.push_back({s_next_elec_id++, store_ent, ep, m_z_off, static_cast<uint32_t>(mkey), elbl, now_ms, is_counter_pos, is_atm_dev});
                    if (g_log) {
                        g_log("ihack: MATCHED elec \"%s\" mkey=0x%llX d=%.1fm atm=%d reg=%d zoff=%.2f",
                              elbl, (unsigned long long)mkey, std::sqrt(d2), is_atm_dev ? 1 : 0, is_counter_pos ? 1 : 0, m_z_off);
                    }
                }
            }
        }
        // Register any unmatched world-space ATM CScenarioPoints (bank wall ATMs molded directly into the building facade with no separate CObject!)
        for (int si = 0; si < num_scen_props; ++si) {
            if (scen_matched[si] || !scen_props[si].has_world_pos || scen_props[si].kind != ElecDeviceKind::AtmKiosk) continue;
            const Vector3 atm_p{scen_props[si].world_pos.x, scen_props[si].world_pos.y, scen_props[si].world_pos.z + 0.35f};
            const float adx = atm_p.x - ped_pos.x, ady = atm_p.y - ped_pos.y, adz = atm_p.z - ped_pos.z;
            if ((adx * adx + ady * ady + adz * adz) > elec_r2) continue;
            if (is_prop_recently_detonated(0ULL, 0ULL, atm_p, now_ms)) continue;
            bool upd = false;
            for (auto& ex : s_cached_elec_objs) {
                const float ddx = ex.pos.x - atm_p.x, ddy = ex.pos.y - atm_p.y, ddz = ex.pos.z - atm_p.z;
                if ((ddx * ddx + ddy * ddy + ddz * ddz) < (0.85f * 0.85f)) {
                    ex.last_seen_ms = now_ms;
                    if (ex.is_atm) ex.label = "ATM";
                    upd = true;
                    break;
                }
            }
            if (!upd && s_cached_elec_objs.size() < 64) {
                s_cached_elec_objs.push_back({s_next_elec_id++, Entity{}, atm_p, 0.25f, 0u, "ATM", now_ms, false, true});
            }
        }
        if (diag_logged > 0) s_last_diag_interior = eff_player_interior;
    }
    // Emit closest, well-spaced ElectronicProp markers (up to 6 indoors / 4 outdoors, even behind DJ booth fronts;
    // never suppressed by StaticEmitter speaker markers!).
    {
        const float eff_elec_rad = (eff_player_interior != 0) ? kElecIndoorRadiusM : kElecOutdoorRadiusM;
        const size_t max_shown_elec = (eff_player_interior != 0) ? 6u : 4u;
        static std::vector<uint64_t> s_prev_elec_ids;
        struct ElecCand { size_t idx; float score; Vector3 wp; Vector3 raw; float dist; float sx, sy; };
        std::vector<ElecCand> ecands;
        for (size_t ei = 0; ei < s_cached_elec_objs.size(); ++ei) {
            const auto& e = s_cached_elec_objs[ei];
            if (is_prop_recently_detonated(e.ent.a, e.ent.b, e.pos, now_ms)) continue;
            bool overlaps_radio = false;
            for (const auto& ro : s_cached_radio_objs) {
                if (e.is_reg || e.is_atm) break; // store radios often sit right next to the register/ATM; never hide them
                const float rdx = ro.pos.x - e.pos.x, rdy = ro.pos.y - e.pos.y, rdz = ro.pos.z - e.pos.z;
                if ((e.ent.valid() && ro.ent.valid() && ro.ent.a == e.ent.a && ro.ent.b == e.ent.b) ||
                    (rdx * rdx + rdy * rdy + rdz * rdz) < (0.55f * 0.55f)) {
                    overlaps_radio = true;
                    break;
                }
            }
            if (overlaps_radio) continue;
            const bool alive = e.ent.valid() && ENTITY::DOES_ENTITY_EXIST(e.ent) != FALSE;
            const Vector3 ep = alive ? ENTITY::GET_ENTITY_COORDS(e.ent, TRUE) : e.pos;
            const float dx = ep.x - ped_pos.x, dy = ep.y - ped_pos.y, dz = ep.z - ped_pos.z;
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d < 0.65f || d > eff_elec_rad) continue;
            Vector3 wp{ep.x, ep.y, ep.z + e.marker_z_off};
            float sx = 0.5f, sy = 0.5f;
            if (!project_world(wp, sx, sy)) continue;
            const float cx = sx - 0.50f, cy = sy - 0.50f;
            const float cdist = std::sqrt(cx * cx + cy * cy);
            if (cdist > 0.45f) continue;
            const bool was_vis = std::find(s_prev_elec_ids.begin(), s_prev_elec_ids.end(), e.stable_id) != s_prev_elec_ids.end();
            ecands.push_back({ei, cdist * 0.65f + d * 0.085f - (was_vis ? 0.040f : 0.0f), wp, ep, d, sx, sy});
        }
        std::sort(ecands.begin(), ecands.end(), [](const ElecCand& a, const ElecCand& b) { return a.score < b.score; });
        s_prev_elec_ids.clear();
        size_t shown_elec = 0;
        for (size_t k = 0; k < ecands.size() && shown_elec < max_shown_elec; ++k) {
            const auto& ec = ecands[k];
            const auto& e = s_cached_elec_objs[ec.idx];
            const uint64_t eff_key_lo = e.ent.valid() ? e.ent.a : e.stable_id;
            const uint64_t eff_key_hi = e.ent.valid() ? e.ent.b : 0ULL;
            float dummy_fuse = 0.0f;
            const bool is_armed_e = find_armed_prop_fuse(SourceKind::ElectronicProp, eff_key_lo, eff_key_hi, ec.raw, now_ms, dummy_fuse);
            if (!is_armed_e) {
                const bool alive_e = e.ent.valid() && ENTITY::DOES_ENTITY_EXIST(e.ent) != FALSE;
                const float wall_pull_m = e.is_atm ? 0.85f : 0.0f; // pulls raycast target 0.85m in front of floor/wall ATM collision boxes
                struct CachedLosEntry { uint64_t stable_id; ULONGLONG at_ms; bool ok; };
                static std::vector<CachedLosEntry> s_los_cache;
                bool los_ok = false;
                bool have_los_cached = false;
                if (e.is_reg) {
                    los_ok = true;
                    have_los_cached = true;
                } else if (e.is_atm) {
                    // Static CBuilding/CDummyObject ATMs self-occlude HAS_ENTITY_CLEAR_LOS_TO_COORD & SHAPETEST probes!
                    // Pull a synchronous LOS check 0.90m in front of the ATM toward the player (or allow close indoor ATMs <= 6.5m).
                    if (eff_player_interior != 0 && ec.dist <= 6.5f) {
                        los_ok = true;
                        have_los_cached = true;
                    } else {
                        Vector3 atm_front = ec.wp;
                        const float vx = ped_pos.x - ec.wp.x, vy = ped_pos.y - ec.wp.y, vz = (ped_pos.z + 0.55f) - ec.wp.z;
                        const float vl = std::sqrt(vx * vx + vy * vy + vz * vz);
                        if (vl > 1.15f) {
                            const float k = 0.90f / vl;
                            atm_front.x += vx * k;
                            atm_front.y += vy * k;
                            atm_front.z += vz * k;
                        }
                        if (ENTITY::HAS_ENTITY_CLEAR_LOS_TO_COORD(ped, atm_front, FALSE, FALSE) != FALSE ||
                            ENTITY::HAS_ENTITY_CLEAR_LOS_TO_COORD(ped, atm_front, FALSE, TRUE) != FALSE) {
                            los_ok = true;
                            have_los_cached = true;
                        }
                    }
                }
                for (auto& lc : s_los_cache) {
                    if (have_los_cached) break;
                    if (lc.stable_id == e.stable_id) {
                        if ((now_ms - lc.at_ms) < 500ULL) {
                            los_ok = lc.ok;
                            have_los_cached = true;
                        } else {
                            los_ok = has_scanner_los_to_prop(ped, alive_e ? e.ent : Entity{}, ped_pos, ec.wp, true, wall_pull_m);
                            lc.at_ms = now_ms;
                            lc.ok = los_ok;
                            have_los_cached = true;
                        }
                        break;
                    }
                }
                if (!have_los_cached) {
                    los_ok = has_scanner_los_to_prop(ped, alive_e ? e.ent : Entity{}, ped_pos, ec.wp, true, wall_pull_m);
                    if (s_los_cache.size() >= 64) s_los_cache.erase(s_los_cache.begin());
                    s_los_cache.push_back({e.stable_id, now_ms, los_ok});
                }
                if (!los_ok) continue;
                bool too_close = false;
                for (const auto& ex : sources) {
                    if (ex.kind != SourceKind::ElectronicProp) continue;
                    const float dx3 = ex.raw_pos.x - ec.raw.x, dy3 = ex.raw_pos.y - ec.raw.y, dz3 = ex.raw_pos.z - ec.raw.z;
                    const float dxs = ex.sx - ec.sx, dys = ex.sy - ec.sy;
                    if ((dx3 * dx3 + dy3 * dy3 + dz3 * dz3) < (0.62f * 0.62f) ||
                        (ex.on_screen && (dxs * dxs + dys * dys) < (0.042f * 0.042f))) {
                        too_close = true;
                        break;
                    }
                }
                if (too_close) continue;
            }
            s_prev_elec_ids.push_back(e.stable_id);
            ++shown_elec;
            DetectedSource s{};
            s.kind = SourceKind::ElectronicProp;
            s.key = eff_key_lo;
            s.ent_hi = eff_key_hi;
            s.stable_id = e.stable_id;
            s.world_pos = ec.wp;
            s.raw_pos = ec.raw;
            s.dist_m = ec.dist;
            s.sx = ec.sx;
            s.sy = ec.sy;
            s.on_screen = true;
            s.model_hash = e.model_hash;
            s.label = (e.label && e.label[0]) ? e.label : "TERMINAL / DISPLAY";
            sources.push_back(s);
        }
    }
    // Emit Pedestrian Phone markers up to 12.0m (~39ft): cached across frames so looking directly at a ped never drops them,
    // all armed peds + up to 4 nearby on-foot peds closest to center reticle.
    {
        struct CachedNearPed { Entity ped; ULONGLONG seen_ms; };
        static std::vector<CachedNearPed> s_cached_peds;
        static ULONGLONG s_last_ped_scan_ms = 0;
        if (s_last_ped_scan_ms == 0 || (now_ms - s_last_ped_scan_ms) >= 300ULL) {
            s_last_ped_scan_ms = now_ms;
            const auto fresh_peds = scan_nearby_peds(ped, 16.0f, 28);
            for (const auto& fp : fresh_peds) {
                bool found = false;
                for (auto& cp : s_cached_peds) {
                    if (cp.ped.a == fp.a && cp.ped.b == fp.b) {
                        cp.ped = fp;
                        cp.seen_ms = now_ms;
                        found = true;
                        break;
                    }
                }
                if (!found && s_cached_peds.size() < 40) {
                    s_cached_peds.push_back({fp, now_ms});
                }
            }
            for (size_t pi = 0; pi < s_cached_peds.size();) {
                if ((now_ms - s_cached_peds[pi].seen_ms) > 1500ULL ||
                    !s_cached_peds[pi].ped.valid() ||
                    ENTITY::DOES_ENTITY_EXIST(s_cached_peds[pi].ped) == FALSE ||
                    ENTITY::IS_ENTITY_DEAD(s_cached_peds[pi].ped) != FALSE) {
                    s_cached_peds.erase(s_cached_peds.begin() + static_cast<ptrdiff_t>(pi));
                    continue;
                }
                ++pi;
            }
        }
        static std::vector<uint64_t> s_prev_ped_keys;
        struct PedCand { Entity p; float score; Vector3 wp; float dist; float sx, sy; bool armed; float rem_s; };
        std::vector<PedCand> pcands;
        for (const auto& cp : s_cached_peds) {
            const Entity& np = cp.ped;
            if (!np.valid() || ENTITY::DOES_ENTITY_EXIST(np) == FALSE || ENTITY::IS_ENTITY_DEAD(np) != FALSE) continue;
            bool is_armed = false;
            float rem_s = 0.0f;
            for (const auto& ap : g_armed_ped_phones) {
                if (ap.ped.a == np.a && ap.ped.b == np.b) {
                    is_armed = true;
                    rem_s = (ap.detonate_at_ms > now_ms) ? float(ap.detonate_at_ms - now_ms) * 0.001f : 0.0f;
                    break;
                }
            }
            const Vector3 ep = ENTITY::GET_ENTITY_COORDS(np, TRUE);
            const float dx = ep.x - ped_pos.x, dy = ep.y - ped_pos.y, dz = ep.z - ped_pos.z;
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d < 0.55f || (!is_armed && d > kPedPhoneRadiusM)) continue;
            const bool incapped_np = is_ped_incapacitated(np);
            Vector3 wp = incapped_np ? get_ped_phone_hand_pos(np, ep) : get_ped_chest_pos(np, ep);
            if (incapped_np) wp.z += 0.22f;
            float sx = 0.5f, sy = 0.5f;
            if (!project_world(wp, sx, sy)) continue;
            const float cx = sx - 0.50f, cy = sy - 0.50f;
            const float cdist = std::sqrt(cx * cx + cy * cy);
            if (!is_armed && cdist > 0.44f) continue;
            const bool was_vis = std::find(s_prev_ped_keys.begin(), s_prev_ped_keys.end(), np.b) != s_prev_ped_keys.end();
            pcands.push_back({np, is_armed ? -1.0f : (cdist + d * 0.008f - (was_vis ? 0.040f : 0.0f)), wp, d, sx, sy, is_armed, rem_s});
        }
        std::sort(pcands.begin(), pcands.end(), [](const PedCand& a, const PedCand& b) { return a.score < b.score; });
        s_prev_ped_keys.clear();
        int unarmed_shown = 0;
        for (const auto& pc : pcands) {
            if (!pc.armed) {
                if (unarmed_shown >= 4) continue;
                ++unarmed_shown;
            }
            s_prev_ped_keys.push_back(pc.p.b);
            DetectedSource s{};
            s.kind = SourceKind::PedPhone;
            s.key = pc.p.a;
            s.ent_hi = pc.p.b;
            s.world_pos = pc.wp;
            s.raw_pos = pc.wp;
            s.dist_m = pc.dist;
            s.sx = pc.sx;
            s.sy = pc.sy;
            s.on_screen = true;
            s.armed = pc.armed;
            s.fuse_rem_s = pc.rem_s;
            s.label = "CELLPHONE";
            sources.push_back(s);
        }
    }
    for (const auto& c : s_cached_radio_objs) {
        const bool alive = c.ent.valid() && ENTITY::DOES_ENTITY_EXIST(c.ent) != FALSE;
        if (alive && ENTITY::IS_ENTITY_A_VEHICLE(c.ent) != FALSE) continue;
        const Vector3 ep = alive ? ENTITY::GET_ENTITY_COORDS(c.ent, TRUE) : c.pos;
        if (is_prop_recently_detonated(c.ent.a, c.ent.b, ep, now_ms)) continue;
        const float dx = ep.x - ped_pos.x, dy = ep.y - ped_pos.y, dz = ep.z - ped_pos.z;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d < 0.35f || d > kRadioPropRadiusM) continue;
        const bool prop_hij = is_entity_hijacked(c.ent.a, c.ent.b, &ep) || (c.venue_id != 0 && is_venue_hijacked(c.venue_id));
        bool merged = false;
        const float merge_rad = 0.55f;
        for (auto& ex : sources) {
            if (ex.kind == SourceKind::RadioProp && c.ent.b != 0 && ex.key == c.ent.a && ex.ent_hi == c.ent.b) {
                merged = true;
                break;
            }
            if (ex.kind == SourceKind::StaticEmitter || ex.kind == SourceKind::RadioProp) {
                const float mdx = ex.world_pos.x - ep.x, mdy = ex.world_pos.y - ep.y, mdz = ex.world_pos.z - (ep.z + 0.45f);
                if ((mdx * mdx + mdy * mdy + mdz * mdz) <= (merge_rad * merge_rad)) {
                    ex.hijacked = ex.hijacked || prop_hij;
                    merged = true;
                    break;
                }
                if (c.venue_id != 0 && ex.venue_id == c.venue_id && ex.kind == SourceKind::StaticEmitter) {
                    ex.hijacked = ex.hijacked || prop_hij;
                }
            }
        }
        if (merged) continue;
        DetectedSource s{};
        s.kind = SourceKind::RadioProp;
        s.key = c.ent.a;
        s.ent_hi = c.ent.b;
        s.venue_id = c.venue_id;
        s.stable_id = c.stable_id;
        s.world_pos = Vector3{ep.x, ep.y, ep.z + 0.45f};
        s.raw_pos = ep;
        s.dist_m = d;
        s.on_screen = project_world(s.world_pos, s.sx, s.sy);
        s.station_hash = alive ? entity_station_safe(game_base, c.ent.a, c.ent.b) : c.st;
        s.hijacked = prop_hij;
        s.label = "RADIO / SPEAKER";
        sources.push_back(s);
    }

    // 3. Nearby vehicles playing radio (or hijackable stereos; exclude trailers, bicycles, scooters).
    // Refresh vehicle discovery + trailer/passenger filters at 4 Hz (250ms) while projecting live coords every frame.
    struct CachedScanVeh {
        Entity ent{};
        bool excluded = false;
    };
    static ULONGLONG s_last_veh_scan_ms = 0;
    static std::vector<CachedScanVeh> s_cached_vehs;
    const Entity my_veh = in_veh ? PED::GET_VEHICLE_PED_IS_USING(ped, FALSE) : Entity{};
    if (s_last_veh_scan_ms == 0 || (now_ms - s_last_veh_scan_ms) >= 500ULL) {
        s_last_veh_scan_ms = now_ms;
        s_cached_vehs.clear();
        const auto fresh_vehs = scan_nearby_vehicles(ped, kVehRadiusM, 8);
        std::vector<Entity> skip_trailers;
        for (const auto& v : fresh_vehs) {
            Entity tr{};
            if (VEHICLE::GET_VEHICLE_TRAILER_VEHICLE(v, reinterpret_cast<Any>(&tr)) != FALSE && tr.valid()) {
                skip_trailers.push_back(tr);
            }
        }
        for (const auto& v : fresh_vehs) {
            bool excl = false;
            for (const auto& tr : skip_trailers) {
                if (tr.a == v.a && tr.b == v.b) { excl = true; break; }
            }
            if (!excl) {
                const uint32_t st = entity_station_safe(game_base, v.a, v.b);
                if (st == 0 && !is_entity_hijacked(v.a, v.b) && VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(v) <= 0) {
                    excl = true;
                }
            }
            s_cached_vehs.push_back({v, excl});
        }
    }
    std::vector<Entity> vehs;
    vehs.reserve(s_cached_vehs.size());
    bool waink_on_excluded = false;
    for (const auto& cv : s_cached_vehs) {
        const Entity& v = cv.ent;
        if (!v.valid() || ENTITY::DOES_ENTITY_EXIST(v) == FALSE) continue;
        vehs.push_back(v);
        if (my_veh.valid() && v.a == my_veh.a && v.b == my_veh.b) continue;
        if (cv.excluded) {
            if (waink_veh != 0x1FFFFu && (static_cast<uint32_t>(v.a & 0xFFFFFFFFu) == waink_veh)) {
                waink_on_excluded = true;
            }
            continue;
        }
        const Vector3 vp = ENTITY::GET_ENTITY_COORDS(v, TRUE);
        const float dx = vp.x - ped_pos.x, dy = vp.y - ped_pos.y, dz = vp.z - ped_pos.z;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        const uint32_t st = entity_station_safe(game_base, v.a, v.b);
        const bool hij = is_entity_hijacked(v.a, v.b);
        if (d > kVehRadiusM || (st == 0 && !hij && d > 12.0f)) continue; // prioritize active stereos or close vehicles
        DetectedSource s{};
        s.kind = SourceKind::Vehicle;
        s.key = v.a;
        s.ent_hi = v.b;
        s.world_pos = Vector3{vp.x, vp.y, vp.z + 1.15f};
        s.raw_pos = vp;
        s.dist_m = d;
        s.on_screen = project_world(s.world_pos, s.sx, s.sy);
        s.station_hash = st;
        s.hijacked = hij;
        s.label = "VEHICLE STEREO";
        sources.push_back(s);
    }
    // Deduplicate any RADIO / SPEAKER prop or static emitter that overlaps an active VEHICLE STEREO (e.g. a car radio
    // entity or attached speaker inside the vehicle cabin), so cars never show duplicate icons in iHack.
    for (size_t i = 0; i < sources.size();) {
        if (sources[i].kind != SourceKind::RadioProp && sources[i].kind != SourceKind::StaticEmitter) {
            ++i;
            continue;
        }
        bool dup_of_veh = false;
        for (auto& vs : sources) {
            if (vs.kind != SourceKind::Vehicle) continue;
            if (sources[i].kind == SourceKind::RadioProp &&
                sources[i].key == vs.key && sources[i].ent_hi == vs.ent_hi) {
                vs.hijacked = vs.hijacked || sources[i].hijacked;
                dup_of_veh = true;
                break;
            }
            const float dx = sources[i].raw_pos.x - vs.raw_pos.x;
            const float dy = sources[i].raw_pos.y - vs.raw_pos.y;
            const float dz = sources[i].raw_pos.z - vs.raw_pos.z;
            if ((dx * dx + dy * dy) <= (2.2f * 2.2f) && std::fabs(dz) <= 1.5f) {
                vs.hijacked = vs.hijacked || sources[i].hijacked;
                dup_of_veh = true;
                break;
            }
        }
        if (dup_of_veh) {
            sources.erase(sources.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
    if (waink_on_excluded) {
        clear_waink_target_safe(game_base);
        waink_veh = 0x1FFFFu;
        waink_state = 0;
        waink_sub = 0;
        car_card_open = false;
    }

    if (g_log && !g_logged_scan_once) {
        g_logged_scan_once = true;
        g_log("ihack: first scan sources=%zu (em=%zu prop=%zu obj_near=%d is_obj=%d flag=%d obj_radio=%zu elec=%zu veh=%zu)",
              sources.size(), emitters.size(), props.size(), s_last_near_obj_cnt, s_last_is_obj_cnt, s_obj_flag, s_cached_radio_objs.size(), s_cached_elec_objs.size(), vehs.size());
        for (size_t ei = 0; ei < emitters.size() && ei < 8; ++ei) {
            const auto& e = emitters[ei];
            const float dx = e.x - ped_pos.x, dy = e.y - ped_pos.y, dz = e.z - ped_pos.z;
            const float d = e.has_pos ? std::sqrt(dx * dx + dy * dy + dz * dz) : -1.0f;
            g_log("ihack:   em[%zu] key=0x%llX env=0x%llX pos=%d d=%.1fm st=0x%08X",
                  ei, (unsigned long long)e.key, (unsigned long long)e.env_key,
                  e.has_pos ? 1 : 0, d, e.active_station);
        }
        for (size_t pi = 0; pi < props.size() && pi < 8; ++pi) {
            Entity ent{props[pi].lo, props[pi].hi};
            const bool ex = ent.valid() && ENTITY::DOES_ENTITY_EXIST(ent) != FALSE;
            const bool att = ex && ENTITY::IS_ENTITY_ATTACHED_TO_ENTITY(ent, ped) != FALSE;
            float d = -1.0f;
            if (ex) {
                const Vector3 ep = ENTITY::GET_ENTITY_COORDS(ent, TRUE);
                const float dx = ep.x - ped_pos.x, dy = ep.y - ped_pos.y, dz = ep.z - ped_pos.z;
                d = std::sqrt(dx * dx + dy * dy + dz * dz);
            }
            const uint32_t st = ex ? entity_station_safe(game_base, props[pi].lo, props[pi].hi) : 0;
            g_log("ihack:   prop[%zu] lo=0x%llX ex=%d att=%d d=%.1fm st=0x%08X",
                  pi, (unsigned long long)props[pi].lo, ex ? 1 : 0, att ? 1 : 0, d, st);
        }
        for (size_t oi = 0; oi < s_cached_radio_objs.size() && oi < 8; ++oi) {
            const auto& c = s_cached_radio_objs[oi];
            const float dx = c.pos.x - ped_pos.x, dy = c.pos.y - ped_pos.y, dz = c.pos.z - ped_pos.z;
            const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
            float sx = 0.0f, sy = 0.0f;
            const bool on = project_world(Vector3{c.pos.x, c.pos.y, c.pos.z + 0.45f}, sx, sy);
            g_log("ihack:   obj_radio[%zu] lo=0x%llX hi=0x%llX d=%.1fm on=%d (%.2f,%.2f) st=0x%08X",
                  oi, (unsigned long long)c.ent.a, (unsigned long long)c.ent.b, d, on ? 1 : 0, sx, sy, c.st);
        }
    }
    // ---- Lock target inside/closest to WAiNK reticle center (0.50, 0.50) ------------------------
    static uint64_t s_prev_locked_key = 0;
    static ULONGLONG s_lock_anim_ms = 0;
    auto source_uid = [](const DetectedSource& s) -> uint64_t {
        const uint64_t kind_tag = static_cast<uint64_t>(static_cast<uint8_t>(s.kind)) * 0x517CC1B727220A95ULL;
        if (s.kind == SourceKind::StaticEmitter) {
            if (s.key != 0) return kind_tag ^ s.key;
            const uint64_t qx = static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(std::lround(s.world_pos.x * 4.0f))));
            const uint64_t qy = static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(std::lround(s.world_pos.y * 4.0f))));
            const uint64_t qz = static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(std::lround(s.world_pos.z * 4.0f))));
            return kind_tag ^ (qx * 73856093ULL) ^ (qy * 19349663ULL) ^ (qz * 83492791ULL);
        }
        if (s.stable_id != 0) return kind_tag ^ (0xBEEF000000000000ULL | s.stable_id);
        return kind_tag ^ s.key ^ (s.ent_hi * 0x9E3779B97F4A7C15ULL);
    };
    // Use direct projected screen coordinates from GET_SCREEN_COORD_FROM_WORLD_COORD without 2D screen-space
    // exponential lag (script thread 7 runs at ~38-45 Hz, so 2D screen-space lag caused rubber-band bounce on camera rotation).
    int locked_idx = -1;
    float best_score = 1e9f;
    for (size_t i = 0; i < sources.size(); ++i) {
        const auto& s = sources[i];
        if (!s.on_screen) continue;
        if (s.sx < 0.32f || s.sx > 0.68f || s.sy < 0.26f || s.sy > 0.74f) continue;
        const float cx = s.sx - 0.50f;
        const float cy = s.sy - 0.50f;
        const float cdist = std::sqrt(cx * cx + cy * cy);
        const float silent_pen = (s.kind == SourceKind::Vehicle && s.station_hash == 0 && !s.hijacked) ? 0.075f : 0.0f;
        const float close_em_pen = (s.kind == SourceKind::StaticEmitter && s.dist_m < 1.8f && cdist > 0.06f) ? 0.095f : 0.0f;
        // Prioritize foreground PedPhone / ElectronicProp targets over vehicles/speakers parked behind them!
        const float fg_ped_bonus = (s.kind == SourceKind::PedPhone && !s.armed && cdist < 0.14f) ? -0.032f : 0.0f;
        const float sticky_bonus = (s_prev_locked_key != 0ULL && source_uid(s) == s_prev_locked_key) ? -0.028f : 0.0f;
        const float score = cdist + s.dist_m * 0.007f + silent_pen + close_em_pen + fg_ped_bonus + sticky_bonus;
        if (score < best_score) {
            best_score = score;
            locked_idx = static_cast<int>(i);
        }
    }
    const uint64_t locked_key = (locked_idx >= 0) ? source_uid(sources[static_cast<size_t>(locked_idx)]) : 0ULL;
    if (locked_key != 0ULL && locked_key != s_prev_locked_key) {
        s_lock_anim_ms = now_ms;
    }
    s_prev_locked_key = locked_key;

    // Native object highlight/glow for locked ElectronicProp / RadioProp
    if (locked_idx >= 0 &&
        sources[static_cast<size_t>(locked_idx)].ent_hi != 0 &&
        (sources[static_cast<size_t>(locked_idx)].kind == SourceKind::ElectronicProp ||
         sources[static_cast<size_t>(locked_idx)].kind == SourceKind::RadioProp)) {
        Entity hobj{};
        hobj.a = sources[static_cast<size_t>(locked_idx)].key;
        hobj.b = sources[static_cast<size_t>(locked_idx)].ent_hi;
        set_highlighted_object(hobj);
    } else {
        set_highlighted_object({});
    }

    // Attach live armed countdown fuses to any armed ElectronicProp, RadioProp, or StaticEmitter speaker
    for (auto& s : sources) {
        if (s.kind == SourceKind::ElectronicProp || s.kind == SourceKind::RadioProp || s.kind == SourceKind::StaticEmitter) {
            float rem_s = 0.0f;
            if (find_armed_prop_fuse(s.kind, s.key, s.ent_hi, s.raw_pos, now_ms, rem_s)) {
                s.armed = true;
                s.fuse_rem_s = rem_s;
            }
        }
    }

    int new_pm = 1; // Bottom-right native RB/Q prompt is STRICTLY for Audio Hack ("HACK IT" / "RESTORE")!
    if (locked_idx >= 0) {
        const auto& ls = sources[static_cast<size_t>(locked_idx)];
        if ((ls.kind == SourceKind::StaticEmitter || ls.kind == SourceKind::RadioProp || ls.kind == SourceKind::Vehicle) && ls.hijacked) {
            new_pm = 2;
        }
    }
    if (new_pm != g_prompt_mode.load(std::memory_order_relaxed)) {
        g_prompt_mode.store(new_pm, std::memory_order_relaxed);
        fm::text_hook_set_ihack_prompt(new_pm == 2 ? g_prompt_restore_lbl : g_prompt_hijack_lbl);
    }

    // Native HUD::_UI_PROMPT_* row in the bottom-right prompt stack for "DETONATE" (Hold X on pad / X on keyboard),
    // stacked cleanly above "HACK IT" and "BACK" with native font, Xbox (X) button glyph, and circular hold ring.
    bool show_det_prompt = false;
    static Hash s_ihack_prompt_act = 0xE3BF959Bu;
    static int  s_ihack_prompt_diag_frames = -1;
    {
        if (!car_card_open && !g_game_paused_flag.load(std::memory_order_relaxed) &&
            !rbf_phone_radio_quick_prompts_centered() && locked_idx >= 0) {
            const auto& ls = sources[static_cast<size_t>(locked_idx)];
            if (!ls.armed && (ls.kind == SourceKind::ElectronicProp ||
                              ls.kind == SourceKind::PedPhone ||
                              ls.kind == SourceKind::RadioProp ||
                              ls.kind == SourceKind::StaticEmitter)) {
                show_det_prompt = true;
            }
        }
        int pid = g_ihack_prompt_id.load(std::memory_order_relaxed);
        if (pid != 0 && HUD::_UI_PROMPT_IS_VALID(pid) == FALSE) {
            pid = 0;
            g_ihack_prompt_id.store(0, std::memory_order_relaxed);
            g_ihack_prompt_label_state = -1;
            s_ihack_prompt_diag_frames = -1;
        }
        if (g_active.load(std::memory_order_acquire) && show_det_prompt && pid == 0) {
            pid = HUD::_UI_PROMPT_REGISTER_BEGIN();
            if (pid != 0) {
                Hash chosen_act = 0xE3BF959Bu; // INPUT_CONTEXT_X (Xbox X button gameplay context prompt)
                int act_slot = HUD::_UI_PROMPT_SET_CONTROL_ACTION(pid, chosen_act);
                if (act_slot == 4) {
                    chosen_act = 0x26A18F47u; // INPUT_INTERACT_LOCKON_NEG (Xbox X prompt)
                    act_slot = HUD::_UI_PROMPT_SET_CONTROL_ACTION(pid, chosen_act);
                }
                if (act_slot == 4) {
                    chosen_act = 0x6DB8C62Fu; // INPUT_FRONTEND_X fallback
                    act_slot = HUD::_UI_PROMPT_SET_CONTROL_ACTION(pid, chosen_act);
                }
                s_ihack_prompt_act = chosen_act;
                const char* raw_lbl = "DETONATE";
                // 0x0450C270 -> 0x022D7FA0 expects a timed-event hash in edx (SHORT_TIMED_EVENT = 0x6595CFB0)
                adapter::natives::ui_prompt_set_hold_mode(pid, static_cast<int>(0x6595CFB0u));
                HUD::_UI_PROMPT_SET_ATTRIBUTE(pid, 18, TRUE); // passes CPromptManager +0xD0/+0xE0 0x40000 mask
                HUD::_UI_PROMPT_SET_ATTRIBUTE(pid, 31, TRUE); // 0x0047E7DC: direct hold-ring progress [mode_obj+0x14]
                HUD::_UI_PROMPT_SET_ATTRIBUTE(pid, 61, TRUE); // 0x006FC0D4 / 0x006FA56B: bypass 0x04FBD200 CControl gate
                const bool raw_ok = adapter::set_prompt_raw_text_safe(pid, raw_lbl);
                HUD::_UI_PROMPT_REGISTER_END(pid);
                adapter::set_prompt_raw_text_safe(pid, raw_lbl);
                adapter::sync_prompt_hold_progress_safe(pid, 0.0f, false);
                g_ihack_prompt_id.store(pid, std::memory_order_release);
                g_ihack_prompt_label_state = 1;
                s_ihack_prompt_diag_frames = 10;
                if (g_log) {
                    g_log("ihack: registered native bottom-right prompt id=0x%X act=0x%08X slot=%d label=\"%s\" raw_ok=%d",
                          pid, chosen_act, act_slot, raw_lbl, raw_ok ? 1 : 0);
                }
            }
        }
        if (pid != 0) {
            if (show_det_prompt) {
                if (g_ihack_prompt_label_state != 1) {
                    adapter::set_prompt_raw_text_safe(pid, "DETONATE");
                    g_ihack_prompt_label_state = 1;
                }
                HUD::_UI_PROMPT_SET_ENABLED(pid, TRUE);
                HUD::_UI_PROMPT_SET_VISIBLE(pid, TRUE);
                if (s_ihack_prompt_diag_frames > 0) {
                    if (--s_ihack_prompt_diag_frames == 0 && g_log) {
                        uint32_t d_bd8 = 0xFFFFFFFFu;
                        uint64_t d_c0  = 0;
                        uint8_t  d_124 = 0;
                        int32_t  d_bf8 = 0;
                        if (adapter::query_prompt_diag_safe(pid, &d_bd8, &d_c0, &d_124, &d_bf8)) {
                            g_log("ihack: native prompt live state id=0x%X bd8=%u c0=0x%llX vis124=0x%02X order=%d",
                                  pid, d_bd8, (unsigned long long)d_c0, (unsigned)d_124, (int)d_bf8);
                        }
                    }
                }
            } else {
                adapter::sync_prompt_hold_progress_safe(pid, 0.0f, false);
                HUD::_UI_PROMPT_SET_VISIBLE(pid, FALSE);
                HUD::_UI_PROMPT_SET_ENABLED(pid, FALSE);
            }
        }
    }

    // ---- Strict Button Separation:
    // - Hold RB / Q : ONLY Hijack / Restore Audio on audio sources (StaticEmitter / RadioProp / Vehicle). NEVER overloads!
    // - Hold X  / X-key : ONLY Malfunction / Blow-Up on ElectronicProp, PedPhone, RadioProp, or physical StaticEmitter!
    static uint64_t s_hack_key = 0;
    static float s_hack_prog = 0.0f;
    static ULONGLONG s_last_tick_sfx_ms = 0;
    static bool s_completed_hold = false;
    static bool s_using_pad = true;

    const bool pad_rb = (pad_buttons & kPadRb) != 0;
    const bool key_q  = (GetAsyncKeyState('Q') & 0x8000) != 0;
    const bool pad_x  = (pad_buttons & kPadX) != 0;
    const bool key_x  = (GetAsyncKeyState('X') & 0x8000) != 0;
    const bool key_r  = (GetAsyncKeyState('R') & 0x8000) != 0;
    const bool ctrl_fx = (!key_r && !key_q) && (
                         PAD::IS_CONTROL_PRESSED(0, s_ihack_prompt_act) != FALSE ||
                         PAD::GET_CONTROL_UNBOUND_NORMAL(0, s_ihack_prompt_act) > 0.5f ||
                         PAD::IS_CONTROL_PRESSED(2, 0xE3BF959Bu) != FALSE ||
                         PAD::IS_CONTROL_PRESSED(0, 0x26A18F47u) != FALSE ||
                         PAD::IS_CONTROL_PRESSED(2, 0x6DB8C62Fu) != FALSE);
    if (pad_buttons != 0) s_using_pad = true;
    else if (key_q || key_x || (GetAsyncKeyState('W') & 0x8000) || (GetAsyncKeyState(VK_BACK) & 0x8000)) s_using_pad = false;

    const bool rb_down  = pad_rb || key_q;
    const bool det_down = pad_x  || key_x || ctrl_fx;

    auto source_allows_audio = [](const DetectedSource& s) -> bool {
        return s.kind == SourceKind::StaticEmitter || s.kind == SourceKind::RadioProp || s.kind == SourceKind::Vehicle;
    };
    auto source_allows_det = [](const DetectedSource& s) -> bool {
        if (s.armed) return false;
        return s.kind == SourceKind::ElectronicProp ||
               s.kind == SourceKind::PedPhone ||
               s.kind == SourceKind::RadioProp ||
               s.kind == SourceKind::StaticEmitter;
    };

    // Keep target sticky while holding its matching button if the vehicle/ped is moving
    if (locked_idx < 0 && (rb_down || det_down) && s_hack_key != 0ULL) {
        for (size_t i = 0; i < sources.size(); ++i) {
            if (source_uid(sources[i]) == s_hack_key && sources[i].on_screen) {
                const auto& ls = sources[i];
                const bool match_btn = (det_down && source_allows_det(ls)) || (!det_down && rb_down && source_allows_audio(ls));
                if (match_btn) {
                    locked_idx = static_cast<int>(i);
                    break;
                }
            }
        }
    }

    bool holding_det = false;
    bool holding_audio = false;
    if (locked_idx >= 0) {
        const auto& ls = sources[static_cast<size_t>(locked_idx)];
        if (det_down && source_allows_det(ls)) {
            holding_det = true;
        } else if (!det_down && rb_down && source_allows_audio(ls)) {
            holding_audio = true;
        }
    }
    const bool act_down = holding_det || holding_audio;

    bool unhack_mode = false;
    if (locked_idx >= 0 && act_down) {
        const auto& tgt = sources[static_cast<size_t>(locked_idx)];
        const uint64_t tgt_uid = source_uid(tgt) ^ (holding_det ? 0xD370000000000000ULL : 0ULL);
        const bool want_ped_phone = holding_det && (tgt.kind == SourceKind::PedPhone);
        const bool want_overload  = holding_det && !want_ped_phone;
        unhack_mode = (holding_audio && tgt.hijacked);
        if (s_hack_key != source_uid(tgt) || (s_hack_prog == 0.0f && s_completed_hold)) {
            s_hack_key = source_uid(tgt);
            s_hack_prog = 0.0f;
            s_completed_hold = false;
        }
        static uint64_t s_last_mode_uid = 0;
        if (s_last_mode_uid != tgt_uid) {
            s_last_mode_uid = tgt_uid;
            s_hack_prog = 0.0f;
            s_completed_hold = false;
        }
        if (!s_completed_hold && !((want_ped_phone || want_overload) && tgt.armed)) {
            const float dur_s = unhack_mode ? kUnhackDurationS : kHackDurationS;
            s_hack_prog += static_cast<float>(dt) / dur_s;
            if (now_ms - s_last_tick_sfx_ms >= 220ULL) {
                s_last_tick_sfx_ms = now_ms;
                fm::rbf_phone_play_click_sound();
            }
            if (s_hack_prog >= 1.0f) {
                s_hack_prog = 1.0f;
                s_completed_hold = true;
                if (want_overload) {
                    Entity obj{};
                    if ((tgt.kind == SourceKind::ElectronicProp || tgt.kind == SourceKind::RadioProp) && tgt.ent_hi != 0) {
                        obj.a = tgt.key;
                        obj.b = tgt.ent_hi;
                    }
                    const bool is_atm_tgt =
                        (tgt.kind == SourceKind::ElectronicProp) && tgt.label &&
                        (std::strstr(tgt.label, "ATM") != nullptr);
                    const bool is_small_elec =
                        is_atm_tgt ||
                        ((tgt.kind == SourceKind::ElectronicProp) && tgt.label &&
                         (std::strstr(tgt.label, "POS") != nullptr ||
                          std::strstr(tgt.label, "REGISTER") != nullptr ||
                          std::strstr(tgt.label, "CARD READER") != nullptr));
                    arm_electronic_target(obj, tgt.kind, tgt.key, tgt.raw_pos, now_ms, is_small_elec, is_atm_tgt);
                    fm::rbf_phone_play_click_sound();
                } else if (want_ped_phone) {
                    Entity tped{};
                    tped.a = tgt.key;
                    tped.b = tgt.ent_hi;
                    arm_ped_phone(game_base, tped, ped, now_ms);
                    fm::rbf_phone_play_click_sound();
                } else {
                const bool want_hijack = !tgt.hijacked;
                if (want_hijack) {
                    any_hijacked_near = true;
                    fm::game_audio_set_ihack_near(true);
                }
                if (tgt.kind == SourceKind::StaticEmitter || tgt.kind == SourceKind::RadioProp) {
                    const int vid = tgt.venue_id;
                    const int eff_vid = (vid != 0) ? vid : cur_player_interior;
                    // Capture the original station BEFORE retuning so outdoor courtyards, patios, bars, and exterior
                    // wall speakers (venue_id == 0) automatically link ALL sibling speakers playing the same station!
                    uint32_t tgt_orig_st = tgt.station_hash;
                    if (tgt.kind == SourceKind::RadioProp) {
                        if (tgt_orig_st == 0 || tgt_orig_st == fm::kCustomHash) {
                            const uint32_t live_st = entity_station_safe(game_base, tgt.key, tgt.ent_hi);
                            if (live_st != 0 && live_st != fm::kCustomHash) tgt_orig_st = live_st;
                        }
                        if (tgt_orig_st == 0 || tgt_orig_st == fm::kCustomHash) {
                            for (const auto& h : g_hijacked_ents) {
                                if (h.kind != SourceKind::RadioProp) continue;
                                const bool same = (h.lo == tgt.key && h.hi == tgt.ent_hi) ||
                                    (h.has_pos && ((h.pos.x - tgt.world_pos.x) * (h.pos.x - tgt.world_pos.x) +
                                                   (h.pos.y - tgt.world_pos.y) * (h.pos.y - tgt.world_pos.y) +
                                                   (h.pos.z - tgt.world_pos.z) * (h.pos.z - tgt.world_pos.z)) < 1.0f);
                                if (same && h.orig_station != 0 && h.orig_station != fm::kCustomHash) {
                                    tgt_orig_st = h.orig_station;
                                    break;
                                }
                            }
                        }
                    }
                    if (tgt_orig_st == 0x077E9145u || tgt_orig_st == 0xFFFFFFFFu || tgt_orig_st == fm::kCustomHash) {
                        tgt_orig_st = 0;
                    }
                    int venue_static_cnt = 0;
                    int venue_prop_cnt = 0;
                    if (tgt.kind == SourceKind::StaticEmitter) {
                        fm::world_mix_set_emitter_hijacked(tgt.key, want_hijack);
                        ++venue_static_cnt;
                    } else {
                        set_entity_hijacked(game_base, tgt.key, tgt.ent_hi, SourceKind::RadioProp, want_hijack, &tgt.world_pos, &ped_pos);
                        ++venue_prop_cnt;
                    }
                    // Hijack or restore ALL linked StaticEmitters AND ALL linked CObject RadioProps in this building/patio/venue!
                    {
                        const auto all_em = fm::world_mix_active_emitters(60000);
                        for (const auto& e : all_em) {
                            if (tgt.kind == SourceKind::StaticEmitter && e.key == tgt.key) continue;
                            bool in_this_club = false;
                            if (eff_vid != 0) {
                                if (e.has_pos) {
                                    const int evid = get_emitter_venue_id(e.key, e.x, e.y, e.z);
                                    if (evid == eff_vid) {
                                        in_this_club = true;
                                    } else if (evid == 0) {
                                        const float dx = e.x - tgt.world_pos.x, dy = e.y - tgt.world_pos.y, dz = e.z - tgt.world_pos.z;
                                        in_this_club = (std::abs(dz) <= 10.5f) && ((dx * dx + dy * dy + dz * dz) <= (38.0f * 38.0f));
                                    }
                                } else if (cur_player_interior == eff_vid) {
                                    in_this_club = true;
                                }
                            } else if (e.has_pos) {
                                const float dx = e.x - tgt.world_pos.x, dy = e.y - tgt.world_pos.y, dz = e.z - tgt.world_pos.z;
                                const float d2 = dx * dx + dy * dy + dz * dz;
                                const bool same_env = (tgt.kind == SourceKind::StaticEmitter && tgt.env_key != 0 && e.env_key == tgt.env_key);
                                if (same_env && d2 <= (55.0f * 55.0f)) {
                                    in_this_club = true;
                                } else if (std::abs(dz) <= 9.5f && d2 <= (22.0f * 22.0f)) {
                                    in_this_club = want_hijack ? (tgt.kind == SourceKind::StaticEmitter || tgt_orig_st != 0) : e.hijacked;
                                }
                            }
                            if (in_this_club) {
                                fm::world_mix_set_emitter_hijacked(e.key, want_hijack);
                                ++venue_static_cnt;
                            }
                        }

                        // Direct CObjectPool walk (up to 1024 props within 38m — never misses speakers in 600+ prop buildings/courtyards!)
                        auto try_link_prop = [&](Entity obj, const Vector3& ep) {
                            if (!obj.valid()) return;
                            if (tgt.kind == SourceKind::RadioProp && obj.a == tgt.key && obj.b == tgt.ent_hi) return;
                            const float dx = ep.x - tgt.world_pos.x;
                            const float dy = ep.y - tgt.world_pos.y;
                            const float dz = ep.z - tgt.world_pos.z;
                            const float d2 = dx * dx + dy * dy + dz * dz;
                            if (d2 < (0.35f * 0.35f)) return;
                            const uint32_t st = entity_station_safe(game_base, obj.a, obj.b);
                            const bool has_st = (st != 0 && st != 0x077E9145u && st != 0xFFFFFFFFu);
                            const bool already_hij = is_entity_hijacked(obj.a, obj.b, &ep);
                            if (!has_st && !already_hij) return;
                            if (want_hijack && already_hij) return;
                            if (!want_hijack && !already_hij) return;
                            bool match_sibling = false;
                            if (eff_vid != 0) {
                                const int pvid = get_prop_venue_id(obj, ep);
                                match_sibling = (pvid == eff_vid) ||
                                                (cur_player_interior != 0 && cur_player_interior == eff_vid && std::abs(dz) <= 10.5f) ||
                                                (std::abs(dz) <= 10.5f && d2 <= (36.0f * 36.0f) &&
                                                 ((want_hijack && tgt_orig_st != 0 && st == tgt_orig_st) || (!want_hijack && already_hij)));
                            } else {
                                // Outdoor building / courtyard / hotel patio / beach bar: link all speakers within 34m on the same station!
                                if (std::abs(dz) <= 10.5f && d2 <= (34.0f * 34.0f)) {
                                    if (want_hijack) {
                                        match_sibling = (tgt_orig_st != 0 && st == tgt_orig_st) ||
                                                        (tgt.kind == SourceKind::StaticEmitter && has_st && d2 <= (24.0f * 24.0f));
                                    } else {
                                        match_sibling = already_hij;
                                    }
                                }
                            }
                            if (match_sibling) {
                                set_entity_hijacked(game_base, obj.a, obj.b, SourceKind::RadioProp, want_hijack, &ep, &ped_pos);
                                ++venue_prop_cnt;
                            }
                        };

                        std::vector<RawWorldPropCand> link_cands(512);
                        const int n_link = collect_nearby_world_props_seh(game_base, tgt.world_pos, 38.0f, link_cands.data(), 512, true);
                        for (int li = 0; li < n_link; ++li) {
                            if (link_cands[li].etype != 4 || !link_cands[li].c_ent) continue;
                            const uint32_t lst = query_cent_station_hash_no_guid_seh(link_cands[li].c_ent);
                            const bool lhas_st = (lst != 0 && lst != 0x077E9145u && lst != 0xFFFFFFFFu);
                            if (!lhas_st && !is_pos_hijacked_radio_prop(link_cands[li].pos)) continue;
                            Entity obj{};
                            try_c_entity_to_guid_seh(link_cands[li].c_ent, obj);
                            if (obj.valid()) try_link_prop(obj, link_cands[li].pos);
                        }
                        for (const auto& c : s_cached_radio_objs) {
                            if (c.ent.valid()) try_link_prop(c.ent, c.pos);
                        }
                        if (!want_hijack) {
                            // Also release any expired-handle hijacked RadioProps within this venue/patio cluster
                            std::vector<std::pair<uint64_t, uint64_t>> to_rel;
                            std::vector<Vector3> to_rel_pos;
                            for (const auto& h : g_hijacked_ents) {
                                if (h.kind != SourceKind::RadioProp || !h.has_pos) continue;
                                const float dx = h.pos.x - tgt.world_pos.x;
                                const float dy = h.pos.y - tgt.world_pos.y;
                                const float dz = h.pos.z - tgt.world_pos.z;
                                if (std::abs(dz) <= 10.5f && (dx * dx + dy * dy + dz * dz) <= (36.0f * 36.0f)) {
                                    to_rel.emplace_back(h.lo, h.hi);
                                    to_rel_pos.push_back(h.pos);
                                }
                            }
                            for (size_t ri = 0; ri < to_rel.size(); ++ri) {
                                set_entity_hijacked(game_base, to_rel[ri].first, to_rel[ri].second, SourceKind::RadioProp, false, &to_rel_pos[ri], &ped_pos);
                                ++venue_prop_cnt;
                            }
                        }
                    }
                    const bool is_em = (tgt.kind == SourceKind::StaticEmitter);
                    const int store_vid = (vid != 0) ? vid : cur_player_interior;
                    if (want_hijack) {
                        const bool venue_is_large_pa = (venue_static_cnt >= 4) || ((venue_static_cnt + venue_prop_cnt) >= 4);
                        const bool valid_3d_anchor = !tgt.virtual_pos && !is_listener_locked_pos(tgt.world_pos.x, tgt.world_pos.y, tgt.world_pos.z);
                        const float ax = valid_3d_anchor ? tgt.world_pos.x : 0.0f;
                        const float ay = valid_3d_anchor ? tgt.world_pos.y : 0.0f;
                        const float az = valid_3d_anchor ? tgt.world_pos.z : 0.0f;
                        if (is_em || store_vid != 0 || (venue_static_cnt + venue_prop_cnt) >= 2) {
                            bool updated = false;
                            for (auto& hs : g_hijacked_statics) {
                                const bool same_cluster =
                                    (is_em && hs.is_emitter && hs.key == tgt.key) ||
                                    (store_vid != 0 && hs.venue_id == store_vid) ||
                                    (store_vid == 0 && hs.venue_id == 0 && hs.has_anchor && valid_3d_anchor &&
                                     std::abs(hs.z - az) <= 10.5f &&
                                     ((hs.x - ax) * (hs.x - ax) + (hs.y - ay) * (hs.y - ay)) <= (34.0f * 34.0f));
                                if (same_cluster) {
                                    if (is_em) { hs.key = tgt.key; hs.is_emitter = true; }
                                    hs.venue_id = store_vid;
                                    hs.is_large_pa = hs.is_large_pa || venue_is_large_pa;
                                    if (tgt_orig_st != 0) hs.orig_station = tgt_orig_st;
                                    if (valid_3d_anchor) {
                                        hs.x = ax; hs.y = ay; hs.z = az; hs.has_anchor = true;
                                    }
                                    updated = true;
                                    break;
                                }
                            }
                            if (!updated) {
                                g_hijacked_statics.push_back({is_em ? tgt.key : 0ULL, store_vid, ax, ay, az, valid_3d_anchor, is_em, venue_is_large_pa, tgt_orig_st});
                            }
                        }
                        if (cur_player_interior != 0 && store_vid == cur_player_interior) {
                            fm::world_mix_set_interior_hijack(true);
                            fm::game_audio_set_ihack_venue_hijacked(venue_is_large_pa);
                        }
                    } else {
                        for (size_t hi = 0; hi < g_hijacked_statics.size();) {
                            const float dx = g_hijacked_statics[hi].x - tgt.world_pos.x;
                            const float dy = g_hijacked_statics[hi].y - tgt.world_pos.y;
                            const float dz = g_hijacked_statics[hi].z - tgt.world_pos.z;
                            if ((is_em && g_hijacked_statics[hi].is_emitter && g_hijacked_statics[hi].key == tgt.key) ||
                                (store_vid != 0 && g_hijacked_statics[hi].venue_id == store_vid) ||
                                (store_vid == 0 && std::abs(dz) <= 10.5f && (dx * dx + dy * dy + dz * dz) <= (34.0f * 34.0f))) {
                                if (g_hijacked_statics[hi].is_emitter && g_hijacked_statics[hi].key != 0) {
                                    fm::world_mix_set_emitter_hijacked(g_hijacked_statics[hi].key, false);
                                }
                                g_hijacked_statics.erase(g_hijacked_statics.begin() + static_cast<ptrdiff_t>(hi));
                            } else {
                                ++hi;
                            }
                        }
                        if (cur_player_interior != 0 && store_vid == cur_player_interior) {
                            fm::world_mix_set_interior_hijack(false);
                            fm::game_audio_set_ihack_venue_hijacked(false);
                        }
                    }
                    if (!want_hijack && g_hijacked_statics.empty() && g_hijacked_ents.empty()) {
                        fm::game_audio_set_ihack_near(false);
                    }
                    if (g_log) {
                        g_log("ihack: %s venue=%d (static=%d props=%d orig_st=0x%08X key=0x%llX)",
                              want_hijack ? "HIJACKED" : "released", store_vid, venue_static_cnt, venue_prop_cnt,
                              tgt_orig_st, (unsigned long long)tgt.key);
                    }
                } else {
                    set_entity_hijacked(game_base, tgt.key, tgt.ent_hi, tgt.kind, want_hijack, &tgt.world_pos, &ped_pos);
                    if (g_log) {
                        g_log("ihack: %s %s (0x%llX)",
                              want_hijack ? "HIJACKED" : "released", tgt.label, (unsigned long long)tgt.key);
                    }
                }
                fm::rbf_phone_play_click_sound();
                }
            }
        }
    } else {
        s_hack_key = 0;
        s_hack_prog = 0.0f;
        s_completed_hold = false;
    }

    // Drive the native bottom-right DETONATE (X) circular hold ring directly in lockstep with s_hack_prog
    {
        const int pid = g_ihack_prompt_id.load(std::memory_order_relaxed);
        if (pid != 0 && show_det_prompt) {
            if (s_completed_hold && holding_det) {
                adapter::sync_prompt_hold_progress_safe(pid, 0.0f, false);
                HUD::_UI_PROMPT_SET_VISIBLE(pid, FALSE);
                HUD::_UI_PROMPT_SET_ENABLED(pid, FALSE);
            } else {
                const bool det_ring_active = holding_det && locked_idx >= 0 && !s_completed_hold;
                adapter::sync_prompt_hold_progress_safe(pid, det_ring_active ? s_hack_prog : 0.0f, det_ring_active);
            }
        }
    }

    // The game timer stops while the pause menu / pause map is open: never draw world-projected scanner markers there.
    if (!g_game_paused_flag.load(std::memory_order_relaxed)) {
        draw_scanner_hud(sources, locked_idx, s_hack_prog, act_down && locked_idx >= 0 && !s_completed_hold,
                         holding_det && locked_idx >= 0 && !s_completed_hold,
                         unhack_mode, car_card_open, s_using_pad, s_lock_anim_ms, now_ms);
    }
    return any_hijacked_near;
}

bool ihack_write_rgba_png(const std::wstring& path, int w, int h, const std::vector<uint8_t>& rgba) {
    return write_rgba_png(path, w, h, rgba);
}

} // namespace fm
