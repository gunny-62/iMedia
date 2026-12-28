#include "rbf_phone.hpp"
#include "game_adapter.hpp"
#include "rbf_edit_wrap.h"
#include "imedia_ui_gen.h"
#include "settings_ui_gen.h"
#define EQ_UI_NO_BLOBS
#include "eq_ui_gen.h"
#define WP_UI_NO_BLOBS
#include "wp_ui_gen.h"
#include "ringtone.hpp"
#include "ringtone_ui_gen.h"
#include "wheel_probe.hpp"
#include "vise_bridge.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace fm {
// Diagnostic switch: create an empty file named imedia_diag_no_phone_ui.txt next to iMedia.asi to run with the stock phone
// UI (no phone_launcher / homescreen / app_tile edits and no extra APP_LIST apps). Used to bisect Meet Up phone-call issues.
bool diag_no_phone_ui() {
    static int s_state = -1;
    if (s_state < 0) {
        s_state = 0;
        HMODULE self = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(&diag_no_phone_ui), &self) && self) {
            char path[MAX_PATH] = {};
            const DWORD n = GetModuleFileNameA(self, path, MAX_PATH);
            if (n > 0 && n < MAX_PATH) {
                char* slash = std::strrchr(path, '\\');
                if (slash) {
                    slash[1] = 0;
                    std::strncat(path, "imedia_diag_no_phone_ui.txt", MAX_PATH - std::strlen(path) - 1);
                    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) s_state = 1;
                }
            }
        }
    }
    return s_state == 1;
}
bool apply_app_focus_sync(int fv);
void text_hook_diag_wp_window(LogFn log, unsigned ms);
int text_hook_last_wp_idx();
void text_hook_clear_last_wp_idx();
bool text_hook_wp_lookup_recent(unsigned long long within_ms);
void custom_logo_diag_wp_window(unsigned ms);
void custom_logo_set_wp_screen(bool open);
void custom_logo_set_wp_screen_mode(int mode);
void custom_logo_set_settings_open(bool open);
bool custom_logo_select_wp_slot(int wp_idx);
void custom_logo_clear_gallery_override_on_native_select();
void custom_logo_set_native_wp_slot(int wp_idx);
int custom_logo_active_slot_on_current_page(int native_sel);
uint32_t custom_logo_current_wp_page();
bool custom_logo_set_gallery_wallpaper(const char* ga_basename);
bool custom_logo_delete_wallpaper(const char* key);
struct WpNativeCatalogItem {
    uint8_t kind;
    bool    deletable;
    char    key[96];
    char    label[64];
};
uint32_t custom_logo_query_wp_catalog(WpNativeCatalogItem* out_items, size_t max_items,
                                      char* out_active_key, size_t active_cap, uint32_t* out_seq);
void custom_logo_push_wp_page_thumbs(const char* const keys[6], uint32_t catalog_seq);
void custom_logo_get_ambient_rgb(uint8_t& r, uint8_t& g, uint8_t& b);
void custom_logo_get_ambient_multitone(uint8_t top[3], uint8_t mid[3], uint8_t bot[3], bool& has_track_art);
void ihack_activate(bool from_phone);
void ihack_deactivate(bool close_phone);
bool ihack_is_active();
uint64_t ihack_ms_since_activate();

namespace {

constexpr uintptr_t kFormatMemPathRva     = adapter::rva::phone_ui::kFormatMemPath;
constexpr uintptr_t kCreateRbfRva         = adapter::rva::phone_ui::kCreateRbf;
constexpr uintptr_t kEvPostRva            = adapter::rva::phone_ui::kEvPost;
constexpr uintptr_t kWkWalkRva            = adapter::rva::phone_ui::kWkWalk;
constexpr uintptr_t kFindMemberRva        = adapter::rva::phone_ui::kFindMember;
constexpr uintptr_t kLookupColorRva       = adapter::rva::phone_ui::kLookupColor;
constexpr uintptr_t kAutoscrollAdvanceRva = adapter::rva::phone_ui::kAutoscrollAdvance;
constexpr uintptr_t kAutoscrollApplyRva   = adapter::rva::phone_ui::kAutoscrollApply;
constexpr uintptr_t kAutoscrollSyncMaxRva   = adapter::rva::phone_ui::kAutoscrollSyncMax;
constexpr uintptr_t kBehaviorReqUpdateRva   = adapter::rva::phone_ui::kBehaviorReqUpdate;
constexpr uintptr_t kBehaviorSetArmScreenRva = adapter::rva::phone_ui::kBehaviorSetArmScreen;
constexpr uintptr_t kNavOnInputMsgRva       = adapter::rva::phone_ui::kNavOnInputMessage;
constexpr uintptr_t kVisualElemSyncLayoutRva = adapter::rva::phone_ui::kVisualElemSyncLayout;
constexpr uintptr_t kFindParentSpriteElemRva = adapter::rva::phone_ui::kFindParentSpriteElem;
constexpr uintptr_t kUiTextApplyStringRva    = adapter::rva::phone_ui::kUiTextApplyString;
constexpr uintptr_t kGfxSetColorArgbRva   = adapter::rva::phone_ui::kGfxSetColorArgb;
constexpr uintptr_t kGfxSetFloatPropRva   = adapter::rva::phone_ui::kGfxSetFloatProp;
constexpr uintptr_t kGfxSetMatrixRva      = adapter::rva::phone_ui::kGfxSetMatrix;
constexpr uintptr_t kGfxSetDoublePropRva  = adapter::rva::phone_ui::kGfxSetDoubleProp;
constexpr uintptr_t kGfxGetDoublePropRva  = adapter::rva::phone_ui::kGfxGetDoubleProp;
constexpr uintptr_t kGfxSetIntPropRva     = adapter::rva::phone_ui::kGfxSetIntProp;
constexpr uintptr_t kGfxSetStrPropRva     = adapter::rva::phone_ui::kGfxSetStrProp;
constexpr uintptr_t kFiStreamReadRva      = adapter::rva::phone_ui::kFiStreamRead;
constexpr uintptr_t kFiStreamSeekRva      = adapter::rva::phone_ui::kFiStreamSeek;
constexpr uintptr_t kFiStreamOpenRva      = adapter::rva::phone_ui::kFiStreamOpen;
constexpr uintptr_t kAllocManagedRva      = adapter::rva::phone_ui::kAllocManaged;
constexpr uintptr_t kAllocArrayRva        = adapter::rva::phone_ui::kAllocArray;
constexpr uintptr_t kAllocStrongHandleRva = adapter::rva::phone_ui::kAllocStrongHandle;
constexpr uintptr_t kAllocModelNodeRva    = adapter::rva::phone_ui::kAllocModelNode;
constexpr uintptr_t kSetModelNodeRva      = adapter::rva::phone_ui::kSetModelNode;
constexpr uintptr_t kRegModelNodeRva      = adapter::rva::phone_ui::kRegModelNode;
constexpr uintptr_t kSwissLookupRva       = adapter::rva::phone_ui::kSwissLookup;
constexpr uintptr_t kPublishModelRva      = adapter::rva::phone_ui::kPublishModel;
constexpr uintptr_t kFieldNoticeRva       = adapter::rva::phone_ui::kFieldNotice;
constexpr uintptr_t kFieldNoticeByHashRva = adapter::rva::phone_ui::kFieldNoticeByHash;
constexpr uintptr_t kGetBindCtxRva        = adapter::rva::phone_ui::kGetBindCtx;
constexpr uintptr_t kBindLockFnRva        = adapter::rva::phone_ui::kBindLockFn;
constexpr uintptr_t kBindUnlockFnRva      = adapter::rva::phone_ui::kBindUnlockFn;
constexpr uintptr_t kBindMutexRva         = adapter::rva::phone_ui::kBindMutex;
constexpr uintptr_t kBindMgrRva           = adapter::rva::phone_ui::kBindMgr;
constexpr uintptr_t kResolveHandleRva     = adapter::rva::phone_ui::kResolveHandle;
constexpr uintptr_t kRegScriptModelRva    = adapter::rva::phone_ui::kRegScriptModel;
constexpr uintptr_t kFrontendSoundRva     = adapter::rva::phone_ui::kFrontendSound;
constexpr uintptr_t kNurseryBaseRva       = adapter::rva::phone_ui::kNurseryBase;
constexpr uintptr_t kHeapBaseRva          = adapter::rva::phone_ui::kHeapBase;
constexpr uintptr_t kCardTableRva         = adapter::rva::phone_ui::kCardTable;
constexpr uint32_t  kIMediaAppId       = 0x13C0u; // ID_BASE + 15*ID_STRIDE (audio_mix_haitian 256x256 custom icon)
constexpr uint32_t  kIHackAppId        = 0x1380u; // ID_BASE + 14*ID_STRIDE (audio_mix_vyb_01 256x256 iHack icon)
constexpr uint32_t  kWainkAppId        = 0xC55F9698u; // Native WAiNK IT app ID in APP_LIST

constexpr uint32_t joaat_lc_const(const char* s) {
    uint32_t h = 0;
    for (; *s; ++s) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        h += static_cast<uint8_t>(c);
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    h += (h << 15);
    return h;
}

constexpr uint32_t kHashIMediaColors[6] = {
    joaat_lc_const("COLOR_IMEDIA_0"),
    joaat_lc_const("COLOR_IMEDIA_1"),
    joaat_lc_const("COLOR_IMEDIA_2"),
    joaat_lc_const("COLOR_IMEDIA_3"),
    joaat_lc_const("COLOR_IMEDIA_4"),
    joaat_lc_const("COLOR_IMEDIA_5"),
};

using FiReadFn = int(__fastcall*)(void* stream, void* dst, int size);
using FiSeekFn = int(__fastcall*)(void* stream, int pos);
using FiOpenFn = void*(__fastcall*)(const char* path, bool read_only);
using AllocManagedFn = void(__fastcall*)(void** out_slot, void* type);
using AllocArrayFn   = void*(__fastcall*)(void* elem_type, int count);
struct NodePair {
    void* node;
    void* ref_hdr;
};
using AllocStrongHandleFn = void(__fastcall*)(uint32_t* out_hdl, void* obj, uint8_t flag);
using AllocModelNodeFn = void(__fastcall*)(NodePair* out_pair, const uint32_t* name_hash);
using SetModelNodeFn   = void(__fastcall*)(void* node, void* owner, void* par_struct, uint32_t handle);
using RegModelNodeFn   = void(__fastcall*)(void* ctx, NodePair* pair);
using RegScriptModelFn = void(__fastcall*)(uint32_t name_hash, void* const* p_obj);
using SwissLookupFn    = int(__fastcall*)(int cap, void* buckets, uint32_t hash);
using PublishModelFn   = void(__fastcall*)(uint32_t name_hash, void* obj);
using FieldNoticeFn    = void(__fastcall*)(void* obj);
using FieldNoticeHashFn = void(__fastcall*)(void* ctx, void* obj, const uint32_t* hash);
using GetBindCtxFn     = void*(__fastcall*)();
using MutexFn          = void(__fastcall*)(void* mtx);
using ResolveHandleFn  = void*(__fastcall*)(uint32_t handle);
uintptr_t g_game_base = 0;
std::vector<uint8_t> g_edited_bufs[8];

constexpr uint8_t kFormatMemPrologue[17] = {
    0x48, 0x83, 0xEC, 0x38, 0x44, 0x8B, 0x54, 0x24, 0x60, 0x4C, 0x89, 0xC0, 0x44, 0x89, 0x4C, 0x24, 0x20
};
constexpr uint8_t kCreateRbfPrologue[15] = {
    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCB, 0xB9, 0xB8, 0x00, 0x00, 0x00
};
constexpr uint8_t kEvPostPrologue[19] = {
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x78, 0x01, 0x00, 0x00
};
constexpr uint8_t kWkWalkPrologue[19] = {
    0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xC8, 0x02, 0x00, 0x00
};
constexpr uint8_t kFindMemberPrologue[17] = {
    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x89, 0xD6, 0x48, 0x89, 0xCF, 0x8B, 0x0F, 0x48, 0x8B, 0x57, 0x10
};
constexpr uint8_t kLookupColorPrologue[15] = {
    0x56, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x89, 0xCE, 0xB9, 0x01, 0x00, 0x00, 0x00, 0x31, 0xC0
};
constexpr uint8_t kAutoscrollAdvancePrologue[19] = {
    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x20, 0x8B, 0x79, 0x58, 0x48, 0x89, 0xCE
};
constexpr uint8_t kAutoscrollApplyPrologue[19] = {
    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x20, 0x48, 0x89, 0xD6, 0x48, 0x89, 0xCF
};
constexpr uint8_t kNavOnInputMsgPrologue[18] = {
    0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x02, 0x48, 0x8D, 0x5C, 0x24, 0x2C
};
constexpr uint8_t kAutoscrollSyncMaxPrologue[18] = {
    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x40, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x30, 0xC5, 0xFA, 0x10, 0x71, 0x6C
};
constexpr uint8_t kVisualElemSyncLayoutPrologue[15] = {
    0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xD8, 0x00, 0x00, 0x00
};
constexpr uint8_t kUiTextApplyStringPrologue[17] = {
    0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x44, 0x89, 0xCD, 0x4C, 0x89, 0xC7, 0x48, 0x89, 0xD6
};

constexpr uint32_t kRbf0Magic       = 0x30464252; // "RBF0"
constexpr uint32_t kChanCellphone   = 0xC44A10D7;
constexpr uint32_t kEvFocus         = 0x984750E7;
constexpr uint32_t kEvUnfocus       = 0xDA4D50F6;
constexpr uint32_t kEvAdjust        = 0xBB5C7348;
constexpr uint32_t kEvSelect        = 0xB841988C;
constexpr uint32_t kHashAppList     = 0x5BB4C195; // _homeScreenDynamicAppList
constexpr uint32_t kHashHintHdrRaw  = 0x2E28DFDC;
constexpr uint32_t kHashHintSubRaw  = 0xB0EB3848;
constexpr uint32_t kHashHdrInt      = 0x9D53C0AC; // _widgetHeaderText
constexpr uint32_t kHashSubInt      = 0x85658F0C; // _widgetSubheaderText
constexpr uint32_t kHashCardPrev    = 0x2518A35C; // PHONE_CARD_PREV
constexpr uint32_t kHashCardPlay    = 0x35074B73; // PHONE_CARD_PLAYPAUSE
constexpr uint32_t kHashCardNext    = 0x01C30CBB; // PHONE_CARD_NEXT
constexpr uint32_t kHashCardOpen    = 0x1112D542; // PHONE_CARD_OPEN
constexpr uint32_t kHashCardFocus   = 0xD537FD8B; // PHONE_CARD
constexpr uint32_t kHashOpenHub     = 0x9D7A2C8A; // IMEDIA_OPEN_HUB
constexpr uint32_t kHashLaunchFocusedApp = 0xE15DE0A1u; // homescreen_main stock 'select' ScriptEventOp
constexpr uint32_t kHashPhoneClick  = 0x8869C087; // joaat("keypress") in Phone_SoundSet_Default
constexpr uint32_t kHashSettingsNoop = joaat_lc_const("IMEDIA_SETTINGS_NOOP");
constexpr uint32_t kHashMarqueeTitle = joaat_lc_const("marquee_ctitle");
constexpr uint32_t kHashMarqueeSub   = joaat_lc_const("marquee_csub");
constexpr uint32_t kHashMarqueeLyr[6] = {
    joaat_lc_const("marquee_lyr0"),
    joaat_lc_const("marquee_lyr1"),
    joaat_lc_const("marquee_lyr2"),
    joaat_lc_const("marquee_lyr3"),
    joaat_lc_const("marquee_lyr4"),
    joaat_lc_const("marquee_lyr5"),
};

constexpr uint32_t kHashWpDrvBg[6] = {
    joaat_lc_const("wp_bg_0"), joaat_lc_const("wp_bg_1"), joaat_lc_const("wp_bg_2"),
    joaat_lc_const("wp_bg_3"), joaat_lc_const("wp_bg_4"), joaat_lc_const("wp_bg_5"),
};
constexpr uint32_t kHashWpDrvAct[6] = {
    joaat_lc_const("wp_act_0"), joaat_lc_const("wp_act_1"), joaat_lc_const("wp_act_2"),
    joaat_lc_const("wp_act_3"), joaat_lc_const("wp_act_4"), joaat_lc_const("wp_act_5"),
};
constexpr uint32_t kHashWpDrvHdr[3] = {
    joaat_lc_const("wp_hdr_0"), joaat_lc_const("wp_hdr_1"), joaat_lc_const("wp_hdr_2"),
};
constexpr uint32_t kHashWpDrvThumb = joaat_lc_const("wp_thumb");

static std::atomic<bool> g_card_prev_req{false};
static std::atomic<bool> g_card_play_req{false};
static std::atomic<bool> g_card_next_req{false};
static std::atomic<bool> g_card_open_req{false};
static std::atomic<bool> g_hub_open_req{false};
static std::atomic<bool> g_ihack_open_req{false};
static std::atomic<void*> g_ev_bus{nullptr};
static std::atomic<uint32_t> g_app_list_cnt{0};
static std::atomic<uint32_t> g_waink_app_idx{12u};
static std::atomic<ULONGLONG> g_suppress_hub_ev_until_ms{0};
static std::atomic<ULONGLONG> g_last_waink_post_ms{0};
static std::atomic<bool> g_pending_waink_ev{false};
static std::atomic<ULONGLONG> g_pending_waink_until{0};
static std::atomic<bool> g_pending_exit_ev{false};

static bool tls_has_ev_ctx() {
    __try {
        const uint64_t tls_arr = __readgsqword(0x58);
        if (!tls_arr) return false;
        const uint64_t tls0 = *reinterpret_cast<const uint64_t*>(tls_arr);
        if (!tls0) return false;
        return *reinterpret_cast<const uint64_t*>(tls0 + 0x1478) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static std::atomic<int>  g_active_native_app{1}; // 1=iMedia (Local Radio), 3=iHack
static std::atomic<bool> g_widget_focused{false};
static std::atomic<bool> g_in_wp_screen{false};
static std::atomic<bool> g_in_settings_app{false};
static std::atomic<bool> g_settings_wp_patched{false};
static std::atomic<ULONGLONG> g_wp_entered_ms{0};
static std::atomic<ULONGLONG> g_wp_closed_ms{0};
static std::atomic<ULONGLONG> g_settings_entered_ms{0};
static std::atomic<bool> g_in_native_app{false};
static std::atomic<bool> g_app_source_req{false};
static std::atomic<int>  g_app_source_sel_req{-1};
static std::atomic<bool> g_app_shuffle_req{false};
static std::atomic<bool> g_app_voldn_req{false};
static std::atomic<bool> g_app_volup_req{false};
static std::atomic<bool> g_app_paste_req{false};
static std::atomic<bool> g_set_widget_req{false};
static std::atomic<bool> g_set_theme_req{false};
static std::atomic<bool> g_set_timer_req{false};
static std::atomic<bool> g_set_virus_req{false};
static std::atomic<bool> g_set_blast_req{false};
static std::atomic<bool> g_set_land_req{false};
static std::atomic<uint64_t> g_wp_list_obj{0};
static std::atomic<uint64_t> g_wp_list_off{0};
static std::atomic<uint32_t> g_wp_list_orig_cnt{25};
static std::atomic<uint32_t> g_wp_want_cnt{25};
static std::vector<uint8_t> g_settings_edited_buf;
static std::atomic<bool> g_theme_row_focused{false};
static std::atomic<bool> g_timer_row_focused{false};
static std::atomic<bool> g_blast_row_focused{false};
static std::atomic<bool> g_virus_row_focused{false};
static std::atomic<bool> g_eq_row_focused{false};      // main Settings "Equalizer" row has focus
static std::atomic<bool> g_eq_rev_focused{false};      // Equalizer screen "Reverb" row has focus
static std::atomic<bool> g_eq_screen_open{false};      // the native Equalizer screen is showing
static std::atomic<int>  g_eq_preset_req{-1};          // preset picked on the Equalizer screen (A)
static std::atomic<bool> g_eq_rev_next_req{false};     // A on the Reverb row
static std::atomic<uint32_t> g_cur_theme_idx{0};       // for COLOR_IMEDIA_ACCENT
constexpr uint32_t kHashIMediaAccent    = joaat_lc_const("COLOR_IMEDIA_ACCENT");
constexpr uint32_t kHashIMediaAmb       = joaat_lc_const("COLOR_IMEDIA_AMB");
constexpr uint32_t kHashIMediaAmbR      = joaat_lc_const("COLOR_IMEDIA_AMB_R");
constexpr uint32_t kHashIMediaAmbG      = joaat_lc_const("COLOR_IMEDIA_AMB_G");
constexpr uint32_t kHashIMediaAmbB      = joaat_lc_const("COLOR_IMEDIA_AMB_B");
constexpr uint32_t kHashIMediaLyricDim  = joaat_lc_const("COLOR_IMEDIA_LYRIC_DIM");
constexpr uint32_t kHashIMediaLyricFade = joaat_lc_const("COLOR_IMEDIA_LYRIC_FADE");
constexpr uint32_t kHashIMediaSubtext   = joaat_lc_const("COLOR_IMEDIA_SUBTEXT");
constexpr uint32_t kHashIMediaIdle0     = joaat_lc_const("COLOR_IMEDIA_IDLE_0");
constexpr uint32_t kHashIMediaIdle1     = joaat_lc_const("COLOR_IMEDIA_IDLE_1");
constexpr uint32_t kHashIMediaIdle2     = joaat_lc_const("COLOR_IMEDIA_IDLE_2");
constexpr uint32_t kHashIMediaIdle3     = joaat_lc_const("COLOR_IMEDIA_IDLE_3");
constexpr uint32_t kHashIMediaBgTop     = joaat_lc_const("COLOR_IMEDIA_BG_TOP");
constexpr uint32_t kHashIMediaBgUmid    = joaat_lc_const("COLOR_IMEDIA_BG_UMID");
constexpr uint32_t kHashIMediaBgLmid    = joaat_lc_const("COLOR_IMEDIA_BG_LMID");
constexpr uint32_t kHashIMediaBgBot     = joaat_lc_const("COLOR_IMEDIA_BG_BOT");

// Apple Music SCRN_App_Imedia focus & event state
static std::atomic<bool> g_am_vol_focused{false};
static std::atomic<bool> g_am_scrub_focused{false};
static std::atomic<bool> g_am_lyr_focused{false};
static std::atomic<bool> g_am_list_focused{false};
static std::atomic<bool> g_am_back_req{false};
static std::atomic<bool> g_am_toggle_lyrics_req{false};
static std::atomic<bool> g_am_has_lyrics{false};
static std::atomic<uint32_t> g_am_cur_vp{0};
static std::atomic<bool> g_am_open_sources_req{false};
static std::atomic<bool> g_am_open_queue_req{false};
static std::atomic<bool> g_am_open_more_req{false};
static std::atomic<bool> g_am_open_artist_req{false};
static std::atomic<bool> g_am_vol_mute_req{false};
static std::atomic<bool> g_am_lyr_seek_req{false};
static std::atomic<int>  g_am_hub_sel_req{-1};
static std::atomic<int>  g_am_list_sel_req{-1};
static std::atomic<int>  g_am_page_step_req{0};
static std::atomic<int>  g_am_vol_adj_req{0};
static std::atomic<int>  g_am_scrub_adj_req{0};
static std::atomic<int>  g_am_lyr_adj_req{0};
static std::atomic<uint32_t> g_am_open_gen{0};
static std::atomic<bool> g_am_got_focus_since_open{false};

static inline void bump_am_open_focus() {
    g_am_got_focus_since_open.store(false, std::memory_order_release);
    g_am_open_gen.fetch_add(1, std::memory_order_acq_rel);
}

static_assert(joaat_lc_const("IMEDIA_EQ_FOCUS") == HASH_IMEDIA_EQ_FOCUS, "IMEDIA_EQ_FOCUS hash mismatch");
static_assert(joaat_lc_const("IMEDIA_OPEN_EQ") == HASH_IMEDIA_OPEN_EQ, "IMEDIA_OPEN_EQ hash mismatch");
static_assert(joaat_lc_const("IMEDIA_OPEN_MORE") == APP_EVENT_HASH[EV_IMEDIA_OPEN_MORE], "IMEDIA_OPEN_MORE hash mismatch");
static_assert(joaat_lc_const("IMEDIA_OPEN_SOURCES") == APP_EVENT_HASH[EV_IMEDIA_OPEN_SOURCES], "IMEDIA_OPEN_SOURCES hash mismatch");
static_assert(joaat_lc_const("IMEDIA_OPEN_QUEUE") == APP_EVENT_HASH[EV_IMEDIA_OPEN_QUEUE], "IMEDIA_OPEN_QUEUE hash mismatch");
static_assert(joaat_lc_const("IMEDIA_TOGGLE_LYRICS") == APP_EVENT_HASH[EV_IMEDIA_TOGGLE_LYRICS], "IMEDIA_TOGGLE_LYRICS hash mismatch");
static_assert(joaat_lc_const("IMEDIA_VOL_FOCUS") == HASH_IMEDIA_VOL_FOCUS, "IMEDIA_VOL_FOCUS hash mismatch");
static std::atomic<bool> g_phone_camera_open{false};
static_assert(joaat_lc_const("IMEDIA_TIMER_FOCUS") == HASH_IMEDIA_TIMER_FOCUS, "IMEDIA_TIMER_FOCUS hash mismatch");
static_assert(joaat_lc_const("IMEDIA_CYCLE_BLAST") == HASH_IMEDIA_CYCLE_BLAST, "IMEDIA_CYCLE_BLAST hash mismatch");
static_assert(joaat_lc_const("IMEDIA_BLAST_FOCUS") == HASH_IMEDIA_BLAST_FOCUS, "IMEDIA_BLAST_FOCUS hash mismatch");
constexpr int kNumModels = 31;
constexpr uint32_t kModelHashes[kNumModels]  = {
    0x6064DBECu, // 0: PhoneApp
    0x0F20BA19u, // 1: PhoneAppUI
    0xD9A7C0C6u, // 2: PhoneCard
    0xEFBE161Eu, // 3: PhoneCardUI
    0xD9C5CF7Du, // 4: PhoneNav
    EQ_UI_MODEL_HASH,   // 5: PhoneEqUI
    EQ_PAGE_MODEL_HASH, // 6: PhoneEqPage (0=Main Settings, 1=Equalizer, 2=Custom Wallpaper Page, 3=Ringtone)
    IMEDIA_MODEL_HASH_0,// 7: PhoneIm0 (view_page, focus_page, elapsed, remain)
    IMEDIA_MODEL_HASH_1,// 8: PhoneIm1 (play_vis, vol_val, badge, dock_source)
    IMEDIA_MODEL_HASH_2,// 9: PhoneIm2 (vol_max, amb_r, lyr_0, lyr_1)
    IMEDIA_MODEL_HASH_3,// 10: PhoneIm3 (amb_g, amb_b, lyr_2, lyr_3)
    IMEDIA_MODEL_HASH_4,// 11: PhoneIm4 (act_src_idx, shuffle_on, lyr_4, lyr_5)
    IMEDIA_MODEL_HASH_5,// 12: PhoneIm5 (player_vis, art_mode, sheet_hdr, sheet_sub)
    IMEDIA_MODEL_HASH_6,// 13: PhoneIm6 (list_0, list_1)
    IMEDIA_MODEL_HASH_7,// 14: PhoneIm7 (list_2, list_3)
    IMEDIA_MODEL_HASH_8,// 15: PhoneIm8 (list_4, list_5)
    IMEDIA_MODEL_HASH_9,// 16: PhoneIm9 (RECT_AmOpenCurtain Alpha 98 -> 0 smooth open fade-in)
    WP_UI_MODEL_HASH_0, // 17: PhoneWp0 (card0_vis, card1_vis, sec_hdr, sel_title)
    WP_UI_MODEL_HASH_1, // 18: PhoneWp1 (card2_vis, card3_vis, footer_hint, empty_msg)
    WP_UI_MODEL_HASH_2, // 19: PhoneWp2 (active_slot, tab_idx, row_val_txt, pager_txt)
    HASH_MODEL_PHONE_HACK, // 20: PhoneHack (phone_blast_type: 0=Heavy, 1=Compact)
    RT_UI_MODEL_HASH_0, // 21: PhoneRt0 (active_slot, vis_count, mode_txt, main_row_val)
    RT_UI_MODEL_HASH_1, // 22: PhoneRt1 (active_txt, footer_txt)
    RT_UI_MODEL_HASH_2, // 23: PhoneRt2 (item0, item1)
    RT_UI_MODEL_HASH_3, // 24: PhoneRt3 (item2, item3)
    RT_UI_MODEL_HASH_4, // 25: PhoneRt4 (item4, item5)
    RT_UI_MODEL_HASH_5, // 26: PhoneRt5 (item6, item7)
    RT_UI_MODEL_HASH_6, // 27: PhoneRt6 (item8, item9)
    RT_UI_MODEL_HASH_7, // 28: PhoneRt7 (item10, item11)
    RT_UI_MODEL_HASH_8, // 29: PhoneRt8 (item12, item13)
    RT_UI_MODEL_HASH_9, // 30: PhoneRt9 (item14, item15)
};

static std::atomic<bool> g_rt_screen_open{false};
static std::atomic<bool> g_back_from_rt_page{false};
static std::atomic<bool> g_rt_mode_focused{false};
static std::atomic<bool> g_rt_list_focused{false};
static std::atomic<bool> g_rt_prefs_dirty{false};

static std::atomic<bool> g_wp_page_open{false};
static std::atomic<bool> g_back_from_wp_page{false};
static std::atomic<int>  g_wp_sel_row{0};        // selected virtual row in unified Custom -> Gallery -> Stock page
static std::atomic<int>  g_wp_sel_col{0};        // preferred column (0=Left, 1=Right)
static std::atomic<int>  g_wp_num_virt_rows{1};  // total virtual rows across all sections
static std::atomic<bool> g_wp_open_snap_active{false};
static std::atomic<bool> g_wp_apply_req{false};
static std::atomic<bool> g_wp_delete_req{false};
static std::atomic<uint32_t> g_wp_focus_card0_pulse{0};
static std::atomic<float> g_wp_live_scroll_y{0.0f};
static std::atomic<ULONGLONG> g_wp_opened_at_ms{0};
static std::atomic<ULONGLONG> g_wp_last_apply_ms{0};

static void request_wp_apply() {
    const ULONGLONG now_ms = GetTickCount64();
    const ULONGLONG prev_ms = g_wp_last_apply_ms.load(std::memory_order_relaxed);
    if (prev_ms != 0 && now_ms >= prev_ms && (now_ms - prev_ms) < 550ULL) {
        return;
    }
    g_wp_last_apply_ms.store(now_ms, std::memory_order_relaxed);
    g_wp_apply_req.store(true, std::memory_order_release);
    fm::rbf_phone_play_click_sound();
}

struct HookSlot {
    uintptr_t rva;
    const uint8_t* expected;
    size_t len;
    uint8_t* target;
    uint8_t* tramp;
    uint8_t orig[24];
    bool active;
};

LogFn g_log = nullptr;
uint8_t* g_tramp_page = nullptr;
size_t g_tramp_off = 0;

HookSlot g_slots[12] = {
    {kFormatMemPathRva,        kFormatMemPrologue,            sizeof(kFormatMemPrologue),            nullptr, nullptr, {}, false},
    {kCreateRbfRva,            kCreateRbfPrologue,            sizeof(kCreateRbfPrologue),            nullptr, nullptr, {}, false},
    {kEvPostRva,               kEvPostPrologue,               sizeof(kEvPostPrologue),               nullptr, nullptr, {}, false},
    {kWkWalkRva,               kWkWalkPrologue,               sizeof(kWkWalkPrologue),               nullptr, nullptr, {}, false},
    {kFindMemberRva,           kFindMemberPrologue,           sizeof(kFindMemberPrologue),           nullptr, nullptr, {}, false},
    {kLookupColorRva,          kLookupColorPrologue,          sizeof(kLookupColorPrologue),          nullptr, nullptr, {}, false},
    {kAutoscrollAdvanceRva,    kAutoscrollAdvancePrologue,    sizeof(kAutoscrollAdvancePrologue),    nullptr, nullptr, {}, false},
    {kAutoscrollApplyRva,      kAutoscrollApplyPrologue,      sizeof(kAutoscrollApplyPrologue),      nullptr, nullptr, {}, false},
    {kNavOnInputMsgRva,        kNavOnInputMsgPrologue,        sizeof(kNavOnInputMsgPrologue),        nullptr, nullptr, {}, false},
    {kAutoscrollSyncMaxRva,    kAutoscrollSyncMaxPrologue,    sizeof(kAutoscrollSyncMaxPrologue),    nullptr, nullptr, {}, false},
    {kVisualElemSyncLayoutRva, kVisualElemSyncLayoutPrologue, sizeof(kVisualElemSyncLayoutPrologue), nullptr, nullptr, {}, false},
    {kUiTextApplyStringRva,    kUiTextApplyStringPrologue,    sizeof(kUiTextApplyStringPrologue),    nullptr, nullptr, {}, false},
};

using FormatMemFn            = char*(__fastcall*)(char* dst, int dst_size, const void* ptr, int len, uint32_t tag, uint32_t extra);
using CreateRbfFn            = void*(__fastcall*)(void* stream, void* settings);
using EvPostFn               = void(__fastcall*)(void* bus, uint32_t channel, const uint32_t* ev);
using WkWalkFn               = void*(__fastcall*)(void* a1, void* a2, void* path_obj, size_t count);
using FindMemberFn           = void*(__fastcall*)(void* par_struct, uint32_t member_hash);
using LookupColorFn          = void(__fastcall*)(void* mgr, uint32_t color_hash, uint32_t* out_color);
using AutoscrollAdvanceFn    = void(__fastcall*)(void* beh);
using AutoscrollApplyFn      = void(__fastcall*)(void* beh, void* gfx);
using AutoscrollSyncMaxFn    = void(__fastcall*)(void* beh, void* gfx);
using NavOnInputMsgFn        = void(__fastcall*)(void* beh, void* msg);
using VisualElemSyncLayoutFn = void(__fastcall*)(void* elem, void* gfx, uint8_t has_pivot);
using FindParentSpriteElemFn = void*(__fastcall*)(void* elem);
using UiTextApplyStringFn    = bool(__fastcall*)(void* elem, void* gfx, const char* utf8, uint8_t flag);

static std::atomic<bool> g_internal_waink_post{false};

static void post_waink_launch(void* bus, void* tramp, const char* tag) {
    if (!bus || !tramp) return;
    const uint32_t widx = g_waink_app_idx.load(std::memory_order_relaxed);
    if (g_log && tag) {
        g_log("rbf_phone: %s -> focus WAiNK[%u] + launch (tls=%d)", tag, widx, tls_has_ev_ctx() ? 1 : 0);
    }
    g_internal_waink_post.store(true, std::memory_order_release);
    const uint32_t foc_ev[8] = { kEvFocus, widx, kWainkAppId, 0u, 0u, 0u, 0u, 0u };
    reinterpret_cast<EvPostFn>(tramp)(bus, kChanCellphone, foc_ev);
    const uint32_t waink_ev[8] = { kEvSelect, 0u, kHashLaunchFocusedApp, 0u, 0u, 0u, 0u, 0u };
    reinterpret_cast<EvPostFn>(tramp)(bus, kChanCellphone, waink_ev);
    g_internal_waink_post.store(false, std::memory_order_release);
    if (g_app_list_cnt.load(std::memory_order_acquire) > 0) {
        g_phone_camera_open.store(true, std::memory_order_release);
    }
}

std::atomic<int> g_color_order{0}; // 0=unknown, 1=ARGB, 2=ABGR
std::atomic<int> g_color_hit_mask{0};

void __fastcall hk_LookupColor(void* mgr, uint32_t color_hash, uint32_t* out_color) {
    auto orig = reinterpret_cast<LookupColorFn>(g_slots[5].tramp);
    auto pack_rgba = [&](uint8_t r, uint8_t g, uint8_t b, uint8_t a = 0xFFu) -> uint32_t {
        int ord = g_color_order.load(std::memory_order_relaxed);
        if (ord == 0 && mgr) {
            uint32_t red = 0xFFFFFFFFu;
            orig(mgr, 0x333FC632u, &red); // COLOR_RED
            uint8_t b_hi = static_cast<uint8_t>((red >> 16) & 0xFFu);
            uint8_t b_lo = static_cast<uint8_t>(red & 0xFFu);
            ord = (b_hi >= b_lo) ? 1 : 2;
            g_color_order.store(ord, std::memory_order_relaxed);
            if (g_log) g_log("rbf_phone: Color32 order=%d (COLOR_RED=0x%08X)", ord, red);
        }
        return (ord == 2)
            ? ((static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(r))
            : ((static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b));
    };
    // Multi-toned Local Music icon palette (rose-magenta -> coral-crimson -> warm coral -> sunset ruby)
    if (color_hash == kHashIMediaIdle0) { if (out_color) *out_color = pack_rgba(164, 34, 84, 0xFFu); return; }
    if (color_hash == kHashIMediaIdle1) { if (out_color) *out_color = pack_rgba(148, 38, 68, 0xFFu); return; }
    if (color_hash == kHashIMediaIdle2) { if (out_color) *out_color = pack_rgba(130, 42, 48, 0xFFu); return; }
    if (color_hash == kHashIMediaIdle3) { if (out_color) *out_color = pack_rgba( 74, 22, 28, 0xFFu); return; }
    if (color_hash == kHashIMediaSubtext) {
        if (out_color) *out_color = pack_rgba(244, 240, 246, 0xE2u);
        return;
    }
    if (color_hash == kHashIMediaBgTop || color_hash == kHashIMediaBgUmid ||
        color_hash == kHashIMediaBgLmid || color_hash == kHashIMediaBgBot) {
        uint8_t top[3]{164, 34, 84}, mid[3]{140, 40, 58}, bot[3]{74, 22, 28};
        bool has_art = false;
        custom_logo_get_ambient_multitone(top, mid, bot, has_art);
        uint32_t col = 0xFFFFFFFFu;
        if (color_hash == kHashIMediaBgTop) {
            col = pack_rgba(top[0], top[1], top[2], 0xFFu);
        } else if (color_hash == kHashIMediaBgUmid) {
            col = pack_rgba(
                uint8_t((int(top[0]) * 55 + int(mid[0]) * 45) / 100),
                uint8_t((int(top[1]) * 55 + int(mid[1]) * 45) / 100),
                uint8_t((int(top[2]) * 55 + int(mid[2]) * 45) / 100),
                0xFFu);
        } else if (color_hash == kHashIMediaBgLmid) {
            col = pack_rgba(mid[0], mid[1], mid[2], 0xFFu);
        } else {
            col = pack_rgba(bot[0], bot[1], bot[2], 0xFFu);
        }
        if (out_color) *out_color = col;
        return;
    }
    if (color_hash == kHashIMediaAmb || color_hash == kHashIMediaAmbR ||
        color_hash == kHashIMediaAmbG || color_hash == kHashIMediaAmbB ||
        color_hash == kHashIMediaLyricDim || color_hash == kHashIMediaLyricFade) {
        uint8_t ar = 68, ag = 46, ab = 58;
        custom_logo_get_ambient_rgb(ar, ag, ab);
        uint32_t col = 0xFFFFFFFFu;
        if (color_hash == kHashIMediaAmb) {
            col = pack_rgba(ar, ag, ab, 0xFFu);
        } else if (color_hash == kHashIMediaAmbR) {
            col = pack_rgba(255, 0, 0, 0xFFu);
        } else if (color_hash == kHashIMediaAmbG) {
            col = pack_rgba(0, 255, 0, 0xFFu);
        } else if (color_hash == kHashIMediaAmbB) {
            col = pack_rgba(0, 0, 255, 0xFFu);
        } else if (color_hash == kHashIMediaLyricDim) {
            const uint8_t dr = static_cast<uint8_t>(std::min<int>(215, 134 + int(ar) / 4));
            const uint8_t dg = static_cast<uint8_t>(std::min<int>(215, 132 + int(ag) / 4));
            const uint8_t db = static_cast<uint8_t>(std::min<int>(218, 136 + int(ab) / 4));
            col = pack_rgba(dr, dg, db, 0xC4u);
        } else {
            const uint8_t fr = static_cast<uint8_t>(std::min<int>(185, 92 + int(ar) / 5));
            const uint8_t fg = static_cast<uint8_t>(std::min<int>(185, 90 + int(ag) / 5));
            const uint8_t fb = static_cast<uint8_t>(std::min<int>(190, 94 + int(ab) / 5));
            col = pack_rgba(fr, fg, fb, 0x8Au);
        }
        if (out_color) *out_color = col;
        return;
    }
    if (color_hash == joaat_lc_const("COLOR_IM_WP_BG")) {
        int ord = g_color_order.load(std::memory_order_relaxed);
        if (ord == 0 && mgr) {
            uint32_t red = 0xFFFFFFFFu;
            orig(mgr, 0x333FC632u, &red);
            ord = (((red >> 16) & 0xFFu) >= (red & 0xFFu)) ? 1 : 2;
            g_color_order.store(ord, std::memory_order_relaxed);
        }
        const uint32_t col = (ord == 2)
            ? (0xFF000000u | (247u << 16) | (242u << 8) | 242u)
            : (0xFF000000u | (242u << 16) | (242u << 8) | 247u);
        if (out_color) *out_color = col;
        return;
    }
    if (color_hash == kHashIMediaAccent) {
        // The user's iMedia theme color (Settings > Theme Color), used by the Equalizer screen.
        color_hash = kHashIMediaColors[g_cur_theme_idx.load(std::memory_order_relaxed) % 6u];
    }
    for (int i = 0; i < 6; ++i) {
        if (color_hash == kHashIMediaColors[i]) {
            int ord = g_color_order.load(std::memory_order_relaxed);
            if (ord == 0 && mgr) {
                uint32_t red = 0xFFFFFFFFu;
                orig(mgr, 0x333FC632u, &red); // COLOR_RED
                uint8_t b_hi = static_cast<uint8_t>((red >> 16) & 0xFFu);
                uint8_t b_lo = static_cast<uint8_t>(red & 0xFFu);
                ord = (b_hi >= b_lo) ? 1 : 2;
                g_color_order.store(ord, std::memory_order_relaxed);
                if (g_log) g_log("rbf_phone: Color32 order=%d (COLOR_RED=0x%08X)", ord, red);
            }
            static constexpr uint8_t kThemeRgb[6][3] = {
                {255, 168,  76}, // 0: Amber Orange
                { 76, 178, 255}, // 1: Electric Blue
                { 64, 218, 130}, // 2: Emerald Green
                {255,  92, 102}, // 3: Crimson Red
                {184, 116, 255}, // 4: Royal Purple
                {255, 212,  64}, // 5: Gold
            };
            const uint8_t r = kThemeRgb[i][0], g = kThemeRgb[i][1], b = kThemeRgb[i][2];
            uint32_t col = (ord == 2)
                ? (0xFF000000u | (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(r))
                : (0xFF000000u | (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b));
            if (out_color) *out_color = col;
            if ((g_color_hit_mask.fetch_or(1 << i, std::memory_order_relaxed) & (1 << i)) == 0 && g_log) {
                g_log("rbf_phone: hk_LookupColor HIT theme=%d col=0x%08X (ord=%d)", i, col, ord);
            }
            return;
        }
    }
    orig(mgr, color_hash, out_color);
}

struct MarqueeShared {
    std::atomic<uint32_t> seq{0};
    std::atomic<bool> want_double{false};
    std::atomic<bool> doubled_pushed{false};
};
struct MarqueeRt {
    uint32_t seen_seq = 0;
    int stage = 0; // 0=settle, 1=fits, 2=wait_double, 3=scroll
    int settle_frames = 0;
    float single_max = 0.0f;
    float cycle_px = 0.0f;
    double pos_px = 0.0;
    double hold_left = 0.0;
    LONGLONG last_qpc = 0;
    bool logged = false;
};
MarqueeShared g_mq_shared[2]{};
MarqueeRt g_mq_rt[2]{};

int marquee_slot_for_beh(const void* beh) {
    if (!beh) return -1;
    uint32_t nm = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(beh) + 0x38);
    if (nm == kHashMarqueeTitle) return 0;
    if (nm == kHashMarqueeSub) return 1;
    return -1;
}

int lyric_slot_for_beh(const void* beh) {
    if (!beh) return -1;
    const uint32_t nm = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(beh) + 0x38);
    for (int i = 0; i < 6; ++i) {
        if (nm == kHashMarqueeLyr[i]) return i;
    }
    return -1;
}

// Wallpaper continuous smooth-scroll driver slots:
//   0..5  = PAN_WpCardBg0..5
//   6..11 = PAN_WpActWrap0..5
//   12..14= PAN_WpSecHdr0..2
//   15    = PAN_WpScrollThumb
int wp_scroll_slot_for_beh(const void* beh) {
    if (!beh) return -1;
    const uint32_t nm = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(beh) + 0x38);
    for (int i = 0; i < 6; ++i) {
        if (nm == kHashWpDrvBg[i])  return i;
        if (nm == kHashWpDrvAct[i]) return 6 + i;
    }
    for (int h = 0; h < 3; ++h) {
        if (nm == kHashWpDrvHdr[h]) return 12 + h;
    }
    if (nm == kHashWpDrvThumb) return 15;
    return -1;
}

void set_scaleform_scroll_h(void* gfx, int sh, bool scrolling) {
    if (!gfx || !g_game_base) return;
    using SetScrollIntFn = bool(__fastcall*)(void*, const char*, int, int);
    using SetStrPropFn = bool(__fastcall*)(void*, const char*, const char*, int);
    reinterpret_cast<SetScrollIntFn>(g_game_base + kGfxSetIntPropRva)(gfx, "scrollH", sh, 0);
    reinterpret_cast<SetStrPropFn>(g_game_base + kGfxSetStrPropRva)(gfx, "antiAliasType", "advanced", 0);
    (void)scrolling;
}

static bool gfx_get_double_prop(void* gfx, const char* prop, double* out_val) {
    if (!gfx || !g_game_base || !out_val) return false;
    using GetDoublePropFn = bool(__fastcall*)(void*, const char*, double*);
    return reinterpret_cast<GetDoublePropFn>(g_game_base + kGfxGetDoublePropRva)(gfx, prop, out_val);
}

static bool gfx_set_double_prop(void* gfx, const char* prop, double val, int force) {
    if (!gfx || !g_game_base) return false;
    using SetDoublePropFn = bool(__fastcall*)(void*, const char*, double, int);
    return reinterpret_cast<SetDoublePropFn>(g_game_base + kGfxSetDoublePropRva)(gfx, prop, val, force);
}

static bool gfx_set_str_prop(void* gfx, const char* prop, const char* val, int force) {
    if (!gfx || !g_game_base || !val) return false;
    using SetStrPropFn = bool(__fastcall*)(void*, const char*, const char*, int);
    return reinterpret_cast<SetStrPropFn>(g_game_base + kGfxSetStrPropRva)(gfx, prop, val, force);
}

static void gfx_set_color_argb(void* gfx, uint32_t argb) {
    if (!gfx || !g_game_base) return;
    using SetColorArgbFn = void(__fastcall*)(void*, uint32_t);
    reinterpret_cast<SetColorArgbFn>(g_game_base + kGfxSetColorArgbRva)(gfx, argb);
}

static thread_local int g_seh_probe_depth = 0;

static void* gfx_read_inner_ptr(const void* gfx) {
    if (!gfx) return nullptr;
    void* res = nullptr;
    ++g_seh_probe_depth;
    __try {
        res = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(gfx) + 8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        res = nullptr;
    }
    --g_seh_probe_depth;
    return res;
}

static void gfx_set_matrix(void* gfx, const float mat2x3[8]) {
    if (!gfx || !g_game_base || !mat2x3) return;
    ++g_seh_probe_depth;
    __try {
        void* const inner_gfx = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(gfx) + 8);
        if (inner_gfx) {
            using SetMatrixFn = void(__fastcall*)(void*, const float*);
            reinterpret_cast<SetMatrixFn>(g_game_base + kGfxSetMatrixRva)(inner_gfx, mat2x3);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    --g_seh_probe_depth;
}

static void* find_parent_gfx_from_beh(const void* beh, const void* child_gfx) {
    if (!beh || !child_gfx) return nullptr;
    void* res = nullptr;
    ++g_seh_probe_depth;
    __try {
        // Disassembly-verified layout (0x0233E11B -> 0x0530DC70 -> 0x00594360 -> 0x0059D8F0 -> 0x00938930):
        //   beh + 0x30         -> fwuiBehaviorSet* beh_set
        //   beh_set + 0x10     -> fwuiVisualElement* elem (with embedded fwuiGfxObject at elem + 0xC8 == child_gfx)
        //   elem + 0x70        -> fwuiVisualElement* parent_elem (has flash.display.Sprite behavior -> ([+0x148]&1)==0)
        //   parent_elem + 0xC8 -> fwuiGfxObject* parent_gfx (with Scaleform DisplayObject* at parent_elem + 0xD0)
        auto* const beh_set = *reinterpret_cast<uint8_t* const*>(static_cast<const uint8_t*>(beh) + 0x30);
        if (beh_set) {
            auto* const elem = *reinterpret_cast<uint8_t* const*>(beh_set + 0x10);
            if (elem && (elem + 0xC8) == static_cast<const uint8_t*>(child_gfx)) {
                auto* const parent_elem = *reinterpret_cast<uint8_t* const*>(elem + 0x70);
                if (parent_elem) {
                    void* const parent_inner = *reinterpret_cast<void* const*>(parent_elem + 0xD0);
                    if (parent_inner) {
                        void* const parent_gfx = parent_elem + 0xC8;
                        static std::atomic<bool> s_logged_ok{false};
                        if (!s_logged_ok.exchange(true, std::memory_order_relaxed) && g_log) {
                            g_log("rbf_phone: wp_scroll parent Sprite resolved ok elem=%p parent=%p inner=%p",
                                  elem, parent_elem, parent_inner);
                        }
                        res = parent_gfx;
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        res = nullptr;
    }
    --g_seh_probe_depth;
    return res;
}

struct WpScrollAnimShared {
    bool     wp_open = false;
    uint32_t snap_gen = 0;
    float    target_scroll_y = 0.0f;
    float    max_scroll_y = 0.0f;
    bool     slot_vis[6]{};
    float    slot_x[6]{};
    float    slot_doc_y[6]{};
    bool     sec_vis[3]{};
    float    sec_doc_y[3]{};
};
static std::mutex g_wp_anim_mu;
static WpScrollAnimShared g_wp_anim_shared{};

struct WpScrollRenderRt {
    uint32_t seen_snap_gen = 0;
    bool     was_open = false;
    double   cur_scroll_y = 0.0;
    LONGLONG last_step_qpc = 0;
    void*    drv_last_gfx[16]{};
};
static WpScrollRenderRt g_wp_rt{};

static std::mutex g_lyr_anim_mu;
static LyricAnimState g_lyr_anim_shared{};
static std::atomic<bool> g_lyr_html_ready{false};
static std::atomic<uint32_t> g_lyr_force_html_gen{1};

struct LyrUiRenderAnim {
    uint32_t seen_track_hash = 0;
    uint32_t seen_seek_seq = 0;
    int32_t  seen_center_idx = -1;
    bool     seen_generic_unsynced = false;
    bool     seen_manual_scroll = false;
    bool     seen_intermission = false;
    bool     seen_in_lyrics_view = false;
    double   offset_rows = 0.0;
    double   glide_from_rows = 0.0;
    LONGLONG glide_start_qpc = 0;
    double   glide_dur_s = 0.30;
    double   glide_stagger_s = 0.012;
    bool     glide_fast_mode = false;
    int      exit_dir = 0; // +1=forward scroll (slot 0 exits up, slot 5 enters from below), -1=backward
    uint8_t  glide_mask = 0x3Fu; // bitmask of slots 0..5 participating in current glide transition
    LONGLONG last_step_qpc = 0;
    bool     has_frame_snap = false;
    uint8_t  frame_slots_seen = 0;
    LONGLONG frame_snap_qpc = 0;
    LyricAnimState frame_snap{};
    void*    slot_last_gfx[6]{};
    void*    slot_last_inner_gfx[6]{};
    uint32_t slot_seen_force_gen[6]{};
    bool     slot_has_base_y[6]{};
    double   slot_base_y[6]{};
    double   slot_applied_off[6]{};
    uint32_t slot_last_argb[6]{1u, 1u, 1u, 1u, 1u, 1u};
    double   slot1_base_pt = 47.0;
    bool     slot1_has_pt = false;
    double   slot1_applied_pt = -1.0;
    std::string slot_last_html[6];
    std::string slot_cur_plain[6];
    std::string exit_top_text;
    std::string exit_bot_text;
};
static LyrUiRenderAnim g_lyr_rt{};

static void append_xml_escaped(std::string& dst, const char* s, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        const char c = s[i];
        if (c == '&') dst += "&amp;";
        else if (c == '<') dst += "&lt;";
        else if (c == '>') dst += "&gt;";
        else if (c == '"') dst += "&quot;";
        else dst.push_back(c);
    }
}

static void ensure_lyric_beh_updating(void* beh) {
    if (!beh || !g_game_base) return;
    *reinterpret_cast<uint8_t*>(static_cast<uint8_t*>(beh) + 0x3C) = 1;
    if (*reinterpret_cast<const uint8_t*>(static_cast<const uint8_t*>(beh) + 0x3D) == 0) {
        using ReqUpdateFn = void(__fastcall*)(void*);
        reinterpret_cast<ReqUpdateFn>(g_game_base + kBehaviorReqUpdateRva)(beh);
    } else if (void* const beh_set = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(beh) + 0x30)) {
        // When a view panel is hidden (e.g. exiting Lyrics or Wallpaper and coming back), RAGE clears
        // fwuiScreen::m_UpdateFlags[elem_idx] &= ~1 without clearing beh+0x3D. Re-arm the screen bit
        // directly (0x01601C40 -> 0x0076BFC0) so per-frame 60-120 FPS updates NEVER stall after returning!
        using ArmScreenFn = void(__fastcall*)(void*);
        reinterpret_cast<ArmScreenFn>(g_game_base + kBehaviorSetArmScreenRva)(beh_set);
    }
}

static void apply_lyric_slot_gfx_anim(int lyr_slot, void* beh, void* gfx) {
    *reinterpret_cast<uint8_t*>(static_cast<uint8_t*>(beh) + 0x42) = 0;
    ensure_lyric_beh_updating(beh);
    if (!gfx || !g_game_base || lyr_slot < 0 || lyr_slot >= 6) return;

    static double s_qpc_inv_freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? (1.0 / static_cast<double>(f.QuadPart)) : (1.0 / 10000000.0);
    }();
    LARGE_INTEGER now_qpc{};
    QueryPerformanceCounter(&now_qpc);

    // Frame-atomic snapshot across all 6 lyric slots so slots 0..5 NEVER tear mid-frame when the script
    // thread publishes a line change between slot 0 and slot 5 on the same Scaleform UI render pass!
    const double since_frame_snap_s = (g_lyr_rt.has_frame_snap && now_qpc.QuadPart > g_lyr_rt.frame_snap_qpc)
        ? (static_cast<double>(now_qpc.QuadPart - g_lyr_rt.frame_snap_qpc) * s_qpc_inv_freq)
        : 1.0;
    const uint8_t slot_bit = static_cast<uint8_t>(1u << lyr_slot);
    if (!g_lyr_rt.has_frame_snap || since_frame_snap_s >= 0.0025 || (g_lyr_rt.frame_slots_seen & slot_bit) != 0) {
        std::lock_guard<std::mutex> lk(g_lyr_anim_mu);
        g_lyr_rt.frame_snap = g_lyr_anim_shared;
        g_lyr_rt.frame_snap_qpc = now_qpc.QuadPart;
        g_lyr_rt.has_frame_snap = true;
        g_lyr_rt.frame_slots_seen = slot_bit;
    } else {
        g_lyr_rt.frame_slots_seen |= slot_bit;
    }
    const LyricAnimState& snap = g_lyr_rt.frame_snap;
    now_qpc.QuadPart = g_lyr_rt.frame_snap_qpc;

    void* const inner_gfx = gfx_read_inner_ptr(gfx);

    if (gfx != g_lyr_rt.slot_last_gfx[lyr_slot] ||
        (inner_gfx && inner_gfx != g_lyr_rt.slot_last_inner_gfx[lyr_slot])) {
        g_lyr_rt.slot_last_gfx[lyr_slot] = gfx;
        g_lyr_rt.slot_last_inner_gfx[lyr_slot] = inner_gfx;
        g_lyr_rt.slot_has_base_y[lyr_slot] = false;
        g_lyr_rt.slot_applied_off[lyr_slot] = 0.0;
        g_lyr_rt.slot_last_argb[lyr_slot] = 1u;
        g_lyr_rt.slot_last_html[lyr_slot].clear();
        reinterpret_cast<bool(__fastcall*)(void*, const char*, int, int)>(g_game_base + kGfxSetIntPropRva)(gfx, "scrollH", 0, 0);
        gfx_set_str_prop(gfx, "antiAliasType", "advanced", 0);
        if (lyr_slot == 1) {
            g_lyr_rt.slot1_has_pt = false;
            g_lyr_rt.slot1_applied_pt = -1.0;
        }
    }

    // Per-slot HTML invalidation whenever RAGE's data-binding re-notified LYR_TXT_0..5 (which calls SetText and wipes htmlText)
    const uint32_t cur_force_gen = g_lyr_force_html_gen.load(std::memory_order_acquire);
    if (g_lyr_rt.slot_seen_force_gen[lyr_slot] != cur_force_gen) {
        g_lyr_rt.slot_seen_force_gen[lyr_slot] = cur_force_gen;
        g_lyr_rt.slot_last_html[lyr_slot].clear();
    }

    if (!snap.in_lyrics_view) {
        g_lyr_rt.seen_in_lyrics_view = false;
        g_lyr_rt.offset_rows = 0.0;
        g_lyr_rt.glide_from_rows = 0.0;
        g_lyr_rt.glide_start_qpc = 0;
        g_lyr_rt.exit_dir = 0;
        g_lyr_rt.exit_top_text.clear();
        g_lyr_rt.exit_bot_text.clear();
    }

    auto has_visible_text = [](const std::string& s) -> bool {
        for (unsigned char c : s) {
            if (c > ' ') return true;
        }
        return false;
    };

    auto smooth01 = [](double x) -> double {
        x = std::clamp(x, 0.0, 1.0);
        return x * x * (3.0 - 2.0 * x);
    };

    auto eval_glide_u = [&](int slot_i, LONGLONG qpc_cur) -> double {
        if (std::fabs(g_lyr_rt.glide_from_rows) <= 0.001 || g_lyr_rt.glide_start_qpc == 0) return 1.0;
        const double el_s = (qpc_cur > g_lyr_rt.glide_start_qpc)
            ? (static_cast<double>(qpc_cur - g_lyr_rt.glide_start_qpc) * s_qpc_inv_freq)
            : 0.0;
        // Subtle Apple Music liquid cascade stagger (adaptive 8..12 ms per slot so fast rap bars stay crisp)
        const bool fwd = (g_lyr_rt.glide_from_rows > 0.0);
        const int ord = (slot_i >= 0 && slot_i < 6) ? (fwd ? slot_i : (5 - slot_i)) : 0;
        const double stagger_s = static_cast<double>(ord) * g_lyr_rt.glide_stagger_s;
        const double dur_s = std::max(0.16, g_lyr_rt.glide_dur_s);
        if (el_s <= stagger_s) return 0.0;
        return std::clamp((el_s - stagger_s) / dur_s, 0.0, 1.0);
    };

    auto eval_glide_rows = [&](int slot_i, LONGLONG qpc_cur) -> double {
        if (std::fabs(g_lyr_rt.glide_from_rows) <= 0.001 || g_lyr_rt.glide_start_qpc == 0) return 0.0;
        const double u = eval_glide_u(slot_i, qpc_cur);
        if (u <= 0.0) return g_lyr_rt.glide_from_rows;
        if (u >= 1.0) return 0.0;
        // Blended quintic ease-in-out + cubic ease-out: zero sudden velocity snap on frame 0, feather-soft landing
        const double quintic = u * u * u * (u * (u * 6.0 - 15.0) + 10.0);
        const double inv = 1.0 - u;
        const double cubic_out = 1.0 - inv * inv * inv;
        const double eased = 0.45 * quintic + 0.55 * cubic_out;
        return g_lyr_rt.glide_from_rows * (1.0 - eased);
    };

    // Step shared vertical line-transition glide once per UI render frame across all 6 lyric slots.
    // Whenever Lyrics View 1 is freshly opened/re-opened, a song changes, or the user seeks/clicks a lyric line,
    // snap directly to the exact live center_idx and invalidate all 6 cached HTML/matrix slots so frame 0 is 100% synced!
    const bool reopened_lyrics = (snap.in_lyrics_view && !g_lyr_rt.seen_in_lyrics_view);
    const bool seek_jumped     = (snap.seek_seq != g_lyr_rt.seen_seek_seq);
    const bool manual_toggled  = (snap.manual_scroll != g_lyr_rt.seen_manual_scroll);
    if (reopened_lyrics ||
        seek_jumped ||
        snap.track_hash != g_lyr_rt.seen_track_hash ||
        snap.generic_unsynced != g_lyr_rt.seen_generic_unsynced) {
        if (snap.in_lyrics_view) g_lyr_rt.seen_in_lyrics_view = true;
        g_lyr_rt.seen_track_hash = snap.track_hash;
        g_lyr_rt.seen_seek_seq = snap.seek_seq;
        g_lyr_rt.seen_center_idx = snap.center_idx;
        g_lyr_rt.seen_generic_unsynced = snap.generic_unsynced;
        g_lyr_rt.seen_manual_scroll = snap.manual_scroll;
        g_lyr_rt.seen_intermission = snap.intermission;
        g_lyr_rt.offset_rows = 0.0;
        g_lyr_rt.glide_from_rows = 0.0;
        g_lyr_rt.glide_start_qpc = 0;
        g_lyr_rt.exit_dir = 0;
        g_lyr_rt.glide_mask = 0x3Fu;
        g_lyr_rt.exit_top_text.clear();
        g_lyr_rt.exit_bot_text.clear();
        g_lyr_rt.last_step_qpc = now_qpc.QuadPart;
        for (int k = 0; k < 6; ++k) {
            g_lyr_rt.slot_last_html[k].clear();
            g_lyr_rt.slot_cur_plain[k] = snap.slot_texts[k];
            if (reopened_lyrics || seek_jumped) {
                g_lyr_rt.slot_has_base_y[k] = false;
                g_lyr_rt.slot_last_argb[k] = 1u; // force explicit color/alpha restore
            }
        }
    } else {
        if (manual_toggled) {
            g_lyr_rt.seen_manual_scroll = snap.manual_scroll;
            for (auto& sh : g_lyr_rt.slot_last_html) sh.clear();
        }
        const bool inter_changed = (snap.intermission != g_lyr_rt.seen_intermission);
        if (snap.center_idx != g_lyr_rt.seen_center_idx || inter_changed) {
            const int32_t delta = snap.center_idx - g_lyr_rt.seen_center_idx;
            const bool is_song_restart = (snap.center_idx <= 0 && delta < -2);
            const bool entering_inter  = (!g_lyr_rt.seen_intermission && snap.intermission);
            const bool exiting_inter   = (g_lyr_rt.seen_intermission && !snap.intermission);
            const double since_last_step_s = (g_lyr_rt.last_step_qpc != 0 && now_qpc.QuadPart > g_lyr_rt.last_step_qpc)
                ? (static_cast<double>(now_qpc.QuadPart - g_lyr_rt.last_step_qpc) * s_qpc_inv_freq)
                : 2.0;
            const bool fast_bar = (since_last_step_s < 1.35);
            const bool ultra_fast_bar = (since_last_step_s < 0.80);
            if (entering_inter && snap.in_lyrics_view && !is_song_restart && delta >= 0 && delta <= 1) {
                // Entering a long instrumental break: finished line glides up into slot 0 (old slot 0 fades out),
                // dots fade in at slot 1, while upcoming lyrics in slots 2..5 stay calmly in place!
                g_lyr_rt.exit_top_text = g_lyr_rt.slot_cur_plain[0];
                g_lyr_rt.exit_bot_text.clear();
                g_lyr_rt.exit_dir = 1;
                g_lyr_rt.glide_mask = (1u << 0);
                g_lyr_rt.glide_from_rows = 1.0;
                g_lyr_rt.glide_start_qpc = now_qpc.QuadPart;
                g_lyr_rt.glide_dur_s = 0.34;
                g_lyr_rt.glide_stagger_s = 0.012;
                g_lyr_rt.glide_fast_mode = false;
                g_lyr_rt.offset_rows = 1.0;
            } else if (exiting_inter && snap.in_lyrics_view && !is_song_restart && delta >= 0 && delta <= 2) {
                // Exiting intro or intermission into the next sung line: slot 0 stays steady on the previous line
                // while slots 1..5 smoothly rise into place and slot 5 fades in from below!
                g_lyr_rt.exit_top_text.clear();
                g_lyr_rt.exit_bot_text = g_lyr_rt.slot_cur_plain[5];
                g_lyr_rt.exit_dir = 1;
                g_lyr_rt.glide_mask = 0x3Eu; // slots 1..5
                g_lyr_rt.glide_from_rows = 1.0;
                g_lyr_rt.glide_start_qpc = now_qpc.QuadPart;
                g_lyr_rt.glide_dur_s = 0.32;
                g_lyr_rt.glide_stagger_s = 0.012;
                g_lyr_rt.glide_fast_mode = false;
                g_lyr_rt.offset_rows = 1.0;
            } else if (g_lyr_rt.seen_center_idx >= 0 && snap.in_lyrics_view && !is_song_restart &&
                       delta >= -3 && delta <= 3 && delta != 0) {
                // Clamp glide distance to [-1.0, 1.0] (never stacking >1 row) so fast consecutive bars never
                // push slot 1 down onto slot 2 or overlap neighboring rows!
                g_lyr_rt.exit_top_text = g_lyr_rt.slot_cur_plain[0];
                g_lyr_rt.exit_bot_text = g_lyr_rt.slot_cur_plain[5];
                g_lyr_rt.exit_dir = (delta > 0) ? 1 : -1;
                g_lyr_rt.glide_mask = 0x3Fu;
                g_lyr_rt.glide_from_rows = (delta > 0) ? 1.0 : -1.0;
                g_lyr_rt.glide_start_qpc = now_qpc.QuadPart;
                g_lyr_rt.glide_dur_s = ultra_fast_bar ? 0.22 : (fast_bar ? 0.26 : 0.32);
                g_lyr_rt.glide_stagger_s = ultra_fast_bar ? 0.006 : (fast_bar ? 0.009 : 0.012);
                g_lyr_rt.glide_fast_mode = ultra_fast_bar;
                g_lyr_rt.offset_rows = g_lyr_rt.glide_from_rows;
            } else {
                // Song restart back to line 0 or large seek jump: snap cleanly with zero stale bounce!
                g_lyr_rt.glide_from_rows = 0.0;
                g_lyr_rt.glide_start_qpc = 0;
                g_lyr_rt.exit_dir = 0;
                g_lyr_rt.glide_mask = 0x3Fu;
                g_lyr_rt.exit_top_text.clear();
                g_lyr_rt.exit_bot_text.clear();
                g_lyr_rt.offset_rows = 0.0;
            }
            g_lyr_rt.seen_center_idx = snap.center_idx;
            g_lyr_rt.seen_intermission = snap.intermission;
            g_lyr_rt.last_step_qpc = now_qpc.QuadPart;
            for (int k = 0; k < 6; ++k) {
                g_lyr_rt.slot_last_html[k].clear();
                g_lyr_rt.slot_cur_plain[k] = snap.slot_texts[k];
            }
        }
    }

    const bool glide_active = (snap.in_lyrics_view && std::fabs(g_lyr_rt.glide_from_rows) > 0.001 && g_lyr_rt.glide_start_qpc != 0);
    const double glide_el_s = (glide_active && now_qpc.QuadPart > g_lyr_rt.glide_start_qpc)
        ? (static_cast<double>(now_qpc.QuadPart - g_lyr_rt.glide_start_qpc) * s_qpc_inv_freq)
        : 0.0;
    const double slot_u    = glide_active ? eval_glide_u(lyr_slot, now_qpc.QuadPart) : 1.0;
    const double slot_rows = glide_active ? eval_glide_rows(lyr_slot, now_qpc.QuadPart) : 0.0;
    const double max_stagger_s = 5.0 * g_lyr_rt.glide_stagger_s;
    if (glide_active && glide_el_s >= g_lyr_rt.glide_dur_s + max_stagger_s + 0.04) {
        g_lyr_rt.glide_from_rows = 0.0;
        g_lyr_rt.glide_start_qpc = 0;
        g_lyr_rt.exit_dir = 0;
        g_lyr_rt.exit_top_text.clear();
        g_lyr_rt.exit_bot_text.clear();
        g_lyr_rt.offset_rows = 0.0;
    }

    // 1. Apply real Scaleform 2D DisplayMatrix (0x00594980) vertical glide + smooth top/bottom exit & entrance fades!
    // Exact center-to-center inter-slot distances from PAN_LyrSlot0..5 (275, 475, 702, 898, 1094, 1290) ensure
    // zero pixel jump on frame 0 and a silky Apple Music cascade glide!
    const char* override_slot_txt = nullptr;
    double want_off = 0.0;
    double want_alpha = 1.0;
    const double exit_phase_dur  = g_lyr_rt.glide_fast_mode ? 0.0 : 0.090;
    const double enter_phase_dur = std::max(0.14, g_lyr_rt.glide_dur_s - exit_phase_dur);

    if (glide_active && ((g_lyr_rt.glide_mask & (1u << lyr_slot)) != 0)) {
        static constexpr double kSlotStepFwd[6]  = {200.0, 227.0, 196.0, 196.0, 196.0, 196.0};
        static constexpr double kSlotStepBack[6] = {200.0, 200.0, 227.0, 196.0, 196.0, 196.0};
        const double step_px = (slot_rows >= 0.0) ? kSlotStepFwd[lyr_slot] : kSlotStepBack[lyr_slot];
        want_off = slot_rows * step_px;

        if (lyr_slot == 0 && g_lyr_rt.exit_dir > 0) {
            if (!g_lyr_rt.glide_fast_mode && has_visible_text(g_lyr_rt.exit_top_text)) {
                if (glide_el_s < exit_phase_dur) {
                    // Phase 1: old top lyric dissolves smoothly up (-38px max) well below the top album/title header
                    const double p = std::clamp(glide_el_s / exit_phase_dur, 0.0, 1.0);
                    const double inv = 1.0 - p;
                    want_off = -38.0 * (1.0 - inv * inv);
                    want_alpha = 1.0 - smooth01(std::clamp(p / 0.82, 0.0, 1.0));
                    override_slot_txt = g_lyr_rt.exit_top_text.c_str();
                } else {
                    // Phase 2: just-sung lyric glides smoothly up into slot 0 and fades in 0% -> 100%
                    const double p = std::clamp((glide_el_s - exit_phase_dur) / enter_phase_dur, 0.0, 1.0);
                    const double inv = 1.0 - p;
                    const double ease = 1.0 - inv * inv * inv;
                    want_off = 135.0 * (1.0 - ease);
                    want_alpha = smooth01(std::clamp(p / 0.80, 0.0, 1.0));
                }
            } else {
                // Rapid-fire bar or entering slot 0 from empty: glide just-sung line directly up into slot 0
                want_off = slot_rows * 175.0;
                want_alpha = smooth01(std::clamp((slot_u + 0.10) / 0.90, 0.0, 1.0));
            }
        } else if (lyr_slot == 5 && g_lyr_rt.exit_dir > 0) {
            // Entering from below: start completely invisible (0%) and fade in smoothly as it glides up into view
            want_alpha = smooth01(std::clamp((slot_u - 0.05) / 0.85, 0.0, 1.0));
        } else if (lyr_slot == 5 && g_lyr_rt.exit_dir < 0) {
            if (!g_lyr_rt.glide_fast_mode && has_visible_text(g_lyr_rt.exit_bot_text)) {
                if (glide_el_s < exit_phase_dur) {
                    // Phase 1: old bottom lyric glides down out of view and fades cleanly to 0%
                    const double p = std::clamp(glide_el_s / exit_phase_dur, 0.0, 1.0);
                    const double inv = 1.0 - p;
                    want_off = 95.0 * (1.0 - inv * inv);
                    want_alpha = 1.0 - smooth01(p);
                    override_slot_txt = g_lyr_rt.exit_bot_text.c_str();
                } else {
                    // Phase 2: new bottom lyric fades in smoothly as it settles into slot 5
                    const double p = std::clamp((glide_el_s - exit_phase_dur) / enter_phase_dur, 0.0, 1.0);
                    const double inv = 1.0 - p;
                    const double ease = 1.0 - inv * inv * inv;
                    want_off = -95.0 * (1.0 - ease);
                    want_alpha = smooth01(std::clamp(p / 0.80, 0.0, 1.0));
                }
            } else {
                want_alpha = smooth01(std::clamp((slot_u - 0.05) / 0.85, 0.0, 1.0));
            }
        } else if (lyr_slot == 0 && g_lyr_rt.exit_dir < 0) {
            // Entering from above on backward scroll: start cleanly below the top header (-42px -> 0) and fade in 0% -> 100%
            want_off = slot_rows * 42.0;
            want_alpha = smooth01(std::clamp((slot_u - 0.10) / 0.82, 0.0, 1.0));
        }
    }

    // Snap DisplayMatrix Y offset to exact integer pixels so Scaleform's rasterized glyph atlas never
    // bilinear-blurs text at fractional half-pixel positions during glides and fades!
    want_off = std::round(want_off);
    if (!g_lyr_rt.slot_has_base_y[lyr_slot] || std::fabs(want_off - g_lyr_rt.slot_applied_off[lyr_slot]) >= 0.5) {
        alignas(16) const float mat[8] = {
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, static_cast<float>(want_off)
        };
        gfx_set_matrix(gfx, mat);
        g_lyr_rt.slot_has_base_y[lyr_slot] = true;
        g_lyr_rt.slot_applied_off[lyr_slot] = want_off;
    }

    // Apply smooth edge alpha fade on top (slot 0) and bottom (slot 5) slots while PRESERVING their
    // greyed-out COLOR_IMEDIA_LYRIC_DIM / COLOR_IMEDIA_LYRIC_FADE tint & alpha (never overwriting with 0xFFFFFFFF white!).
    if (lyr_slot == 0 || lyr_slot == 5) {
        uint8_t base_r = 255, base_g = 255, base_b = 255, base_a = 255;
        if (!snap.generic_unsynced) {
            if (lyr_slot == 0) {
                // Already-sung lyric above: greyed out to match COLOR_IMEDIA_LYRIC_DIM (slightly softer past alpha)
                base_r = snap.dim_r;
                base_g = snap.dim_g;
                base_b = snap.dim_b;
                base_a = 0xB8u;
            } else {
                // Bottom fading row: matches COLOR_IMEDIA_LYRIC_FADE
                base_r = snap.fade_r;
                base_g = snap.fade_g;
                base_b = snap.fade_b;
                base_a = 0x8Au;
            }
        }
        const uint8_t want_a = static_cast<uint8_t>(std::clamp<int>(
            static_cast<int>(want_alpha * static_cast<double>(base_a) + 0.5), 0, 255));
        const int ord = g_color_order.load(std::memory_order_relaxed);
        const uint32_t want_argb = (ord == 2)
            ? ((static_cast<uint32_t>(want_a) << 24) | (static_cast<uint32_t>(base_b) << 16) |
               (static_cast<uint32_t>(base_g) << 8)  | static_cast<uint32_t>(base_r))
            : ((static_cast<uint32_t>(want_a) << 24) | (static_cast<uint32_t>(base_r) << 16) |
               (static_cast<uint32_t>(base_g) << 8)  | static_cast<uint32_t>(base_b));
        if (want_argb != g_lyr_rt.slot_last_argb[lyr_slot]) {
            g_lyr_rt.slot_last_argb[lyr_slot] = want_argb;
            gfx_set_color_argb(gfx, want_argb);
        }
    }

    // Shared wrap-proof lyric line layout helper used identically across ALL 6 slots (0..5):
    // Guarantees that a 1-line lyric stays 1 line in every slot and a 2-line lyric uses the EXACT same
    // balanced <BR> break in slots 5->4->3->2->1->0, eliminating jarring 1-line <-> 2-line shape shifts!
    auto lyric_char_em = [](const char* gp, uint8_t blen) -> double {
        if (blen == 1) {
            const unsigned char ch = static_cast<unsigned char>(gp[0]);
            if (ch == ' ' || ch == '.' || ch == ',' || ch == ':' || ch == ';' || ch == '!' ||
                ch == '|' || ch == 'i' || ch == 'l' || ch == '\'') return 0.31;
            if (ch == 'W' || ch == 'M' || ch == 'm' || ch == 'w' || ch == '@') return 0.84;
            if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                ch == '_' || ch == '&' || ch == '%' || ch == '#') return 0.70;
            return 0.57;
        }
        return 0.62;
    };
    auto compute_text_split_byte = [&](const char* txt, size_t len, double* out_pt_scale) -> int {
        constexpr double kSafeLineEm = 16.40;
        constexpr double kMaxSingleLineEm = 19.00;
        double pref_em[129]{};
        size_t g_off[128]{};
        uint8_t g_len[128]{};
        size_t gc = 0;
        for (size_t bi = 0; bi < len && gc < 128u;) {
            const uint8_t c0 = static_cast<uint8_t>(txt[bi]);
            uint8_t clen = 1;
            if ((c0 & 0xE0u) == 0xC0u && bi + 1 < len) clen = 2;
            else if ((c0 & 0xF0u) == 0xE0u && bi + 2 < len) clen = 3;
            else if ((c0 & 0xF8u) == 0xF0u && bi + 3 < len) clen = 4;
            g_off[gc] = bi;
            g_len[gc] = clen;
            pref_em[gc + 1] = pref_em[gc] + lyric_char_em(txt + bi, clen);
            ++gc;
            bi += clen;
        }
        const double total_em = pref_em[gc];
        int split_byte = -1;
        double pt_scale = 1.0;
        if (total_em > kMaxSingleLineEm) {
            double best_max = 1e9;
            double best_diff = 1e9;
            for (size_t gi = 1; gi + 1 < gc; ++gi) {
                if (g_len[gi] == 1 && txt[g_off[gi]] == ' ') {
                    const double left_em  = pref_em[gi];
                    const double right_em = total_em - pref_em[gi + 1];
                    const double mx = std::max(left_em, right_em);
                    const double diff = std::fabs(left_em - right_em) + ((left_em < right_em) ? 0.35 : 0.0);
                    if (mx < best_max - 0.15 || (std::fabs(mx - best_max) <= 0.15 && diff < best_diff)) {
                        best_max = mx;
                        best_diff = diff;
                        split_byte = static_cast<int>(g_off[gi]);
                    }
                }
            }
            if (split_byte >= 0) {
                if (best_max > kSafeLineEm) {
                    pt_scale = std::clamp(kSafeLineEm / best_max, 41.0 / 47.0, 1.0);
                }
            } else {
                pt_scale = std::clamp(kSafeLineEm / total_em, 36.0 / 47.0, 1.0);
            }
        } else if (total_em > kSafeLineEm) {
            pt_scale = std::clamp(kSafeLineEm / total_em, 41.0 / 47.0, 1.0);
        }
        if (out_pt_scale) *out_pt_scale = pt_scale;
        return split_byte;
    };

    // 2. Always render live-synced 60-120 FPS per-letter fill & enlargement (or clean uniform Generic Lyrics)
    // whenever the Scaleform UIText is mounted, regardless of view/page transition state, so prefill is ALWAYS ready!
    {
        if (lyr_slot == 1 && !g_lyr_rt.slot1_has_pt) {
            double pt = 0.0;
            if (gfx_get_double_prop(gfx, "fontSize", &pt) && pt >= 8.0 && pt <= 220.0) {
                g_lyr_rt.slot1_base_pt = pt;
            } else {
                g_lyr_rt.slot1_base_pt = 47.0;
            }
            g_lyr_rt.slot1_has_pt = true;
        }

        if (lyr_slot == 1 && g_lyr_rt.slot1_has_pt && snap.generic_unsynced) {
            const double want_pt = std::max(10.0, std::floor(g_lyr_rt.slot1_base_pt * (41.0 / 47.0) + 0.5));
            if (std::fabs(want_pt - g_lyr_rt.slot1_applied_pt) > 0.05) {
                gfx_set_double_prop(gfx, "fontSize", want_pt, 1);
                g_lyr_rt.slot1_applied_pt = want_pt;
                g_lyr_rt.slot_last_html[1].clear();
            }
        }

        if (snap.generic_unsynced) {
            // Basic unsynced lyrics: render clean, uniform white generic lyrics across all 6 rows with no karaoke spotlight
            const char* stxt = override_slot_txt ? override_slot_txt : snap.slot_texts[lyr_slot];
            const size_t slen = std::strlen(stxt);
            const int sp_b = compute_text_split_byte(stxt, slen, nullptr);
            std::string html;
            html.reserve(240);
            html += "<FONT COLOR=\"#F4F1F8\">";
            if (sp_b > 0 && static_cast<size_t>(sp_b) + 1 < slen) {
                append_xml_escaped(html, stxt, static_cast<size_t>(sp_b));
                html += "<BR>";
                append_xml_escaped(html, stxt + sp_b + 1, slen - static_cast<size_t>(sp_b) - 1);
            } else {
                append_xml_escaped(html, stxt, slen);
            }
            html += "</FONT>";
            if (html != g_lyr_rt.slot_last_html[lyr_slot]) {
                if (gfx_set_str_prop(gfx, "htmlText", html.c_str(), 1)) {
                    g_lyr_rt.slot_last_html[lyr_slot] = std::move(html);
                    if (lyr_slot == 1) g_lyr_html_ready.store(true, std::memory_order_release);
                }
            }
            return;
        } else if (lyr_slot != 1) {
            // Live-synced mode surrounding rows (0, 2, 3, 4 = dim ambient; 5 = fade ambient)
            // Apply the EXACT same balanced <BR> split as slot 1 so every line keeps its exact 1-line or 2-line shape
            // as it glides from slot 5 -> 4 -> 3 -> 2 -> 1 -> 0!
            const char* stxt = override_slot_txt ? override_slot_txt : snap.slot_texts[lyr_slot];
            const size_t slen = std::strlen(stxt);
            const int sp_b = compute_text_split_byte(stxt, slen, nullptr);
            uint32_t cr = (lyr_slot == 5) ? snap.fade_r : snap.dim_r;
            uint32_t cg = (lyr_slot == 5) ? snap.fade_g : snap.dim_g;
            uint32_t cb = (lyr_slot == 5) ? snap.fade_b : snap.dim_b;
            if (lyr_slot == 4 && glide_active && g_lyr_rt.exit_dir > 0 && ((g_lyr_rt.glide_mask & (1u << 4)) != 0)) {
                const double t_col = smooth01(slot_u);
                cr = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(snap.fade_r + (double(snap.dim_r) - snap.fade_r) * t_col + 0.5), 0, 255));
                cg = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(snap.fade_g + (double(snap.dim_g) - snap.fade_g) * t_col + 0.5), 0, 255));
                cb = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(snap.fade_b + (double(snap.dim_b) - snap.fade_b) * t_col + 0.5), 0, 255));
            }
            const uint32_t rgb = (cr << 16) | (cg << 8) | cb;
            char tag[40];
            std::snprintf(tag, sizeof(tag), "<FONT COLOR=\"#%06X\">", rgb);
            std::string html;
            html.reserve(240);
            html += tag;
            if (sp_b > 0 && static_cast<size_t>(sp_b) + 1 < slen) {
                append_xml_escaped(html, stxt, static_cast<size_t>(sp_b));
                html += "<BR>";
                append_xml_escaped(html, stxt + sp_b + 1, slen - static_cast<size_t>(sp_b) - 1);
            } else {
                append_xml_escaped(html, stxt, slen);
            }
            html += "</FONT>";
            if (html != g_lyr_rt.slot_last_html[lyr_slot]) {
                if (gfx_set_str_prop(gfx, "htmlText", html.c_str(), 1)) {
                    g_lyr_rt.slot_last_html[lyr_slot] = std::move(html);
                }
            }
            return;
        }
    }

    // 2b. Apple Music animated breathing "•  •  •" intermission dots during song intros & long instrumental pauses
    if (lyr_slot == 1 && snap.intermission && snap.synced && !snap.manual_scroll) {
        const double dot_base_pt = std::max(12.0, std::floor(g_lyr_rt.slot1_base_pt * 1.12 + 0.5));
        if (g_lyr_rt.slot1_has_pt && std::fabs(dot_base_pt - g_lyr_rt.slot1_applied_pt) > 0.05) {
            gfx_set_double_prop(gfx, "fontSize", dot_base_pt, 1);
            g_lyr_rt.slot1_applied_pt = dot_base_pt;
            g_lyr_rt.slot_last_html[1].clear();
        }
        double dt_ms = (snap.playing && snap.anchor_qpc != 0 && now_qpc.QuadPart > snap.anchor_qpc)
            ? (static_cast<double>(now_qpc.QuadPart - snap.anchor_qpc) * 1000.0 * s_qpc_inv_freq)
            : 0.0;
        dt_ms = std::clamp(dt_ms, 0.0, 650.0);
        const double live_ms = snap.anchor_pos_ms + dt_ms;
        const double i_beg = static_cast<double>(snap.inter_start_ms);
        const double i_end = std::max(i_beg + 600.0, static_cast<double>(snap.inter_end_ms));
        const double prog  = std::clamp((live_ms - i_beg) / (i_end - i_beg), 0.0, 1.0);
        // Smooth entry fade-in over first 260ms of intermission and subtle anticipation pulse in final 280ms
        const double entry_fade = smooth01(std::clamp((live_ms - i_beg) / 260.0, 0.0, 1.0));
        const double t_sec = live_ms * 0.001;

        std::string html;
        html.reserve(256);
        for (int di = 0; di < 3; ++di) {
            if (di > 0) {
                char sp_tag[40];
                std::snprintf(sp_tag, sizeof(sp_tag), "<FONT SIZE=\"%d\">  </FONT>", static_cast<int>(std::lround(dot_base_pt)));
                html += sp_tag;
            }
            // Progressive Apple Music 3-dot countdown (dot 0 -> dot 1 -> dot 2) + continuous living left-to-right breathing wave
            const double seg_u = std::clamp((prog - static_cast<double>(di) * 0.30) / 0.36, 0.0, 1.0);
            const double fill_s = smooth01(seg_u);
            const double wave = 0.5 + 0.5 * std::sin(t_sec * 3.8 - static_cast<double>(di) * 1.15);
            const double lum = std::clamp((0.20 + 0.45 * fill_s + 0.35 * wave) * (0.35 + 0.65 * entry_fade), 0.12, 1.0);
            const double base_r = static_cast<double>(snap.fade_r) * 0.80;
            const double base_g = static_cast<double>(snap.fade_g) * 0.80;
            const double base_b = static_cast<double>(snap.fade_b) * 0.80;
            const uint8_t r = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(base_r + (255.0 - base_r) * lum + 0.5), 0, 255));
            const uint8_t g = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(base_g + (255.0 - base_g) * lum + 0.5), 0, 255));
            const uint8_t bl = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(base_b + (255.0 - base_b) * lum + 0.5), 0, 255));
            const uint32_t rgb = (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | bl;

            // Gentle living dot scale breathe (0.86x..1.18x) synchronized with the traveling wave + countdown fill
            const double scale = 0.86 + 0.14 * fill_s + 0.18 * wave;
            const int dpt = std::max(10, static_cast<int>(std::lround(dot_base_pt * scale)));
            char tag[56];
            std::snprintf(tag, sizeof(tag), "<FONT COLOR=\"#%06X\" SIZE=\"%d\">\xE2\x80\xA2</FONT>", rgb, dpt);
            html += tag;
        }
        if (html != g_lyr_rt.slot_last_html[1]) {
            if (gfx_set_str_prop(gfx, "htmlText", html.c_str(), 1)) {
                g_lyr_rt.slot_last_html[1] = std::move(html);
                g_lyr_html_ready.store(true, std::memory_order_release);
            }
        }
        return;
    }

    if (lyr_slot == 1 && snap.plain_text[0] != '\0' && snap.glyph_count > 0) {
        const uint16_t gcnt = std::min<uint16_t>(snap.glyph_count, 116u);
        const size_t plain_len = std::strlen(snap.plain_text);
        double pt_scale = 1.0;
        const int split_byte = compute_text_split_byte(snap.plain_text, plain_len, &pt_scale);
        int split_gi = -1;
        if (split_byte >= 0) {
            for (uint16_t gi = 0; gi < gcnt; ++gi) {
                if (static_cast<int>(snap.glyph_off[gi]) == split_byte) {
                    split_gi = static_cast<int>(gi);
                    break;
                }
            }
        }

        const double active_pt = std::max(10.0, std::floor(g_lyr_rt.slot1_base_pt * pt_scale + 0.5));
        if (g_lyr_rt.slot1_has_pt && std::fabs(active_pt - g_lyr_rt.slot1_applied_pt) > 0.05) {
            gfx_set_double_prop(gfx, "fontSize", active_pt, 1);
            g_lyr_rt.slot1_applied_pt = active_pt;
            g_lyr_rt.slot_last_html[1].clear();
        }

        const int base_pt_i = std::max(10, static_cast<int>(std::lround(active_pt)));

        std::string html;
        html.reserve(896);
        if (!snap.synced || snap.manual_scroll) {
            html += "<FONT COLOR=\"#FFFFFF\">";
            for (uint16_t gi = 0; gi < gcnt; ++gi) {
                const uint16_t boff = snap.glyph_off[gi];
                const uint8_t  blen = snap.glyph_len[gi];
                if (blen == 0 || static_cast<size_t>(boff) + static_cast<size_t>(blen) >= sizeof(snap.plain_text)) break;
                if (static_cast<int>(gi) == split_gi) {
                    html += "</FONT><BR><FONT COLOR=\"#FFFFFF\">";
                    continue;
                }
                append_xml_escaped(html, snap.plain_text + boff, blen);
            }
            html += "</FONT>";
        } else {
            double dt_ms = (snap.playing && snap.anchor_qpc != 0 && now_qpc.QuadPart > snap.anchor_qpc)
                ? (static_cast<double>(now_qpc.QuadPart - snap.anchor_qpc) * 1000.0 * s_qpc_inv_freq)
                : 0.0;
            dt_ms = std::clamp(dt_ms, 0.0, 650.0);
            const double live_ms = snap.anchor_pos_ms + dt_ms;

            uint32_t run_rgb = 0xFFFFFFFFu;
            int run_pt = -1;
            bool run_open = false;
            const bool is_line_only_fade = (gcnt > 1 &&
                                            snap.glyph_beg_ms[0] == snap.glyph_beg_ms[gcnt - 1] &&
                                            snap.glyph_end_ms[0] == snap.glyph_end_ms[gcnt - 1]);

            for (uint16_t gi = 0; gi < gcnt; ++gi) {
                const uint16_t boff = snap.glyph_off[gi];
                const uint8_t  blen = snap.glyph_len[gi];
                if (blen == 0 || static_cast<size_t>(boff) + static_cast<size_t>(blen) >= sizeof(snap.plain_text)) break;
                if (static_cast<int>(gi) == split_gi) {
                    if (run_open) {
                        html += "</FONT>";
                        run_open = false;
                        run_rgb = 0xFFFFFFFFu;
                        run_pt = -1;
                    }
                    html += "<BR>";
                    continue;
                }
                const char* gp = snap.plain_text + boff;
                const bool is_space = (blen == 1 && gp[0] == ' ');

                const double b = static_cast<double>(snap.glyph_beg_ms[gi]);
                const double e = std::max(b + 115.0, static_cast<double>(snap.glyph_end_ms[gi]));
                const double u = std::clamp((live_ms - b) / (e - b), 0.0, 1.0);
                // Smoothstep continuous per-letter fill (quantized to 32 levels for crisp run coalescing)
                const double s = u * u * (3.0 - 2.0 * u);
                const int q_fill = std::clamp(static_cast<int>(s * 32.0 + 0.5), 0, 32);
                const double sq = static_cast<double>(q_fill) / 32.0;

                const uint8_t r = static_cast<uint8_t>(std::clamp<int>(
                    static_cast<int>(snap.dim_r + (255.0 - snap.dim_r) * sq + 0.5), 0, 255));
                const uint8_t g = static_cast<uint8_t>(std::clamp<int>(
                    static_cast<int>(snap.dim_g + (255.0 - snap.dim_g) * sq + 0.5), 0, 255));
                const uint8_t bl = static_cast<uint8_t>(std::clamp<int>(
                    static_cast<int>(snap.dim_b + (255.0 - snap.dim_b) * sq + 0.5), 0, 255));
                const uint32_t rgb = (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | bl;

                // Temporary letter-by-letter enlargement wave while each letter is actively sung (word-synced tracks only)
                int pt = base_pt_i;
                if (!is_line_only_fade && !is_space && live_ms >= b && live_ms <= (e + 135.0)) {
                    const double peak_t = b + (e - b) * 0.52;
                    double swell = 0.0;
                    if (live_ms <= peak_t) {
                        const double w = std::clamp((live_ms - b) / std::max(1.0, peak_t - b), 0.0, 1.0);
                        swell = std::sin(w * 1.57079632679);
                    } else {
                        const double w = std::clamp((live_ms - peak_t) / std::max(1.0, (e + 135.0) - peak_t), 0.0, 1.0);
                        swell = 0.5 + 0.5 * std::cos(w * 3.14159265359);
                    }
                    pt = std::max(base_pt_i, static_cast<int>(std::lround(active_pt * (1.0 + 0.095 * swell))));
                }

                if (!run_open || rgb != run_rgb || pt != run_pt) {
                    if (run_open) html += "</FONT>";
                    char tag[48];
                    if (pt != base_pt_i) {
                        std::snprintf(tag, sizeof(tag), "<FONT COLOR=\"#%06X\" SIZE=\"%d\">", rgb, pt);
                    } else {
                        std::snprintf(tag, sizeof(tag), "<FONT COLOR=\"#%06X\">", rgb);
                    }
                    html += tag;
                    run_rgb = rgb;
                    run_pt = pt;
                    run_open = true;
                }
                append_xml_escaped(html, gp, blen);
            }
            if (run_open) html += "</FONT>";
        }

        if (!html.empty() && html != g_lyr_rt.slot_last_html[1]) {
            const bool ok = gfx_set_str_prop(gfx, "htmlText", html.c_str(), 1);
            if (ok) {
                g_lyr_rt.slot_last_html[1] = std::move(html);
                g_lyr_html_ready.store(true, std::memory_order_release);
            }
        }
    }
}

static void apply_wp_scroll_driver_gfx(int drv_slot, void* beh, void* gfx) {
    *reinterpret_cast<uint8_t*>(static_cast<uint8_t*>(beh) + 0x42) = 0;
    ensure_lyric_beh_updating(beh);
    if (!gfx || !g_game_base || drv_slot < 0 || drv_slot >= 16) return;

    if (gfx != g_wp_rt.drv_last_gfx[drv_slot]) {
        g_wp_rt.drv_last_gfx[drv_slot] = gfx;
        gfx_set_color_argb(gfx, 0x00FFFFFFu); // keep 1-char driver UIText 100% transparent
    }

    static double s_qpc_inv_freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? (1.0 / static_cast<double>(f.QuadPart)) : (1.0 / 10000000.0);
    }();
    LARGE_INTEGER now_qpc{};
    QueryPerformanceCounter(&now_qpc);

    WpScrollAnimShared snap{};
    {
        std::lock_guard<std::mutex> lk(g_wp_anim_mu);
        snap = g_wp_anim_shared;
    }

    if (!snap.wp_open) {
        g_wp_rt.was_open = false;
        if (void* pgfx = find_parent_gfx_from_beh(beh, gfx)) {
            alignas(16) const float hide_mat[8] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, -3400.0f};
            gfx_set_matrix(pgfx, hide_mat);
        }
        return;
    }

    if (!g_wp_rt.was_open || snap.snap_gen != g_wp_rt.seen_snap_gen) {
        g_wp_rt.was_open = true;
        g_wp_rt.seen_snap_gen = snap.snap_gen;
        g_wp_rt.cur_scroll_y = static_cast<double>(snap.target_scroll_y);
        g_wp_rt.last_step_qpc = now_qpc.QuadPart;
        g_wp_live_scroll_y.store(static_cast<float>(g_wp_rt.cur_scroll_y), std::memory_order_release);
    } else {
        const double dt = (g_wp_rt.last_step_qpc != 0 && now_qpc.QuadPart > g_wp_rt.last_step_qpc)
            ? (static_cast<double>(now_qpc.QuadPart - g_wp_rt.last_step_qpc) * s_qpc_inv_freq)
            : 0.0;
        if (dt >= 0.0015) {
            g_wp_rt.last_step_qpc = now_qpc.QuadPart;
            const double cdt = std::min(dt, 0.05);
            const double diff = static_cast<double>(snap.target_scroll_y) - g_wp_rt.cur_scroll_y;
            if (std::fabs(diff) > 0.25) {
                g_wp_rt.cur_scroll_y += diff * (1.0 - std::exp(-cdt * 16.5));
            } else {
                g_wp_rt.cur_scroll_y = static_cast<double>(snap.target_scroll_y);
            }
            g_wp_rt.cur_scroll_y = std::clamp(g_wp_rt.cur_scroll_y, 0.0, static_cast<double>(snap.max_scroll_y));
            g_wp_live_scroll_y.store(static_cast<float>(g_wp_rt.cur_scroll_y), std::memory_order_release);
        }
    }

    void* const parent_gfx = find_parent_gfx_from_beh(beh, gfx);
    if (!parent_gfx) return;

    constexpr float kWpViewportTopY = 96.0f;
    const float sc_y = static_cast<float>(g_wp_rt.cur_scroll_y);
    float tx = 0.0f;
    float ty = -3400.0f;

    if (drv_slot < 12) {
        const int card_i = (drv_slot < 6) ? drv_slot : (drv_slot - 6);
        if (snap.slot_vis[card_i]) {
            tx = snap.slot_x[card_i];
            ty = kWpViewportTopY + snap.slot_doc_y[card_i] - sc_y;
        }
    } else if (drv_slot < 15) {
        const int sec_i = drv_slot - 12;
        if (snap.sec_vis[sec_i]) {
            tx = 0.0f;
            ty = kWpViewportTopY + snap.sec_doc_y[sec_i] - sc_y;
        }
    } else {
        // Right-edge moving scrollbar thumb pill (track top = 104, track height = 1288, thumb height = 96)
        if (snap.max_scroll_y > 1.0f) {
            const float frac = std::clamp(sc_y / snap.max_scroll_y, 0.0f, 1.0f);
            tx = 0.0f;
            ty = 104.0f + frac * (1288.0f - 96.0f);
        }
    }

    alignas(16) const float mat[8] = {
        1.0f, 0.0f, 0.0f, tx,
        0.0f, 1.0f, 0.0f, ty
    };
    gfx_set_matrix(parent_gfx, mat);
}

void __fastcall hk_AutoscrollAdvance(void* beh) {
    if (marquee_slot_for_beh(beh) >= 0 || lyric_slot_for_beh(beh) >= 0 || wp_scroll_slot_for_beh(beh) >= 0) return;
    reinterpret_cast<AutoscrollAdvanceFn>(g_slots[6].tramp)(beh);
}

struct NavRawPadState {
    uint16_t buttons;
    uint8_t  left_trigger;
    uint8_t  right_trigger;
    int16_t  thumb_lx;
    int16_t  thumb_ly;
    int16_t  thumb_rx;
    int16_t  thumb_ry;
};
struct NavRawXInputState {
    DWORD          packet_number;
    NavRawPadState gamepad;
};

static bool is_right_stick_only_ui_nav() {
    using GetPadStateFn = BOOL(WINAPI*)(NavRawPadState*);
    using XInputGetStateFn = DWORD(WINAPI*)(DWORD, NavRawXInputState*);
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
    static std::atomic<bool> s_resolved_static{false};
    static std::atomic<bool> s_resolved_sdl{false};

    if (!s_resolved_static.load(std::memory_order_acquire)) {
        if (HMODULE vh = GetModuleHandleW(L"ViceHook.dll")) {
            s_vh_pad = reinterpret_cast<GetPadStateFn>(GetProcAddress(vh, "getPadState"));
        }
        HMODULE xi = GetModuleHandleW(L"xinput1_4.dll");
        if (!xi) xi = GetModuleHandleW(L"xinput1_3.dll");
        if (xi) s_xi_pad = reinterpret_cast<XInputGetStateFn>(GetProcAddress(xi, "XInputGetState"));
        s_resolved_static.store(true, std::memory_order_release);
    }
    if (!s_resolved_sdl.load(std::memory_order_acquire)) {
        // Vodka loads SDL3.dll dynamically when DualSense / DualShock 4 / Switch Pro pads are connected!
        if (HMODULE sdl = GetModuleHandleW(L"SDL3.dll")) {
            s_sdl_get_pads = reinterpret_cast<SdlGetGamepadsFn>(GetProcAddress(sdl, "SDL_GetGamepads"));
            s_sdl_from_id  = reinterpret_cast<SdlGetGamepadFromIdFn>(GetProcAddress(sdl, "SDL_GetGamepadFromID"));
            s_sdl_axis     = reinterpret_cast<SdlGetGamepadAxisFn>(GetProcAddress(sdl, "SDL_GetGamepadAxis"));
            s_sdl_btn      = reinterpret_cast<SdlGetGamepadButtonFn>(GetProcAddress(sdl, "SDL_GetGamepadButton"));
            s_sdl_free     = reinterpret_cast<SdlFreeFn>(GetProcAddress(sdl, "SDL_free"));
            s_resolved_sdl.store(true, std::memory_order_release);
        }
    }

    uint16_t btns = 0;
    int max_l = 0, max_r = 0;
    bool got_pad = false;

    // Poll ViceHook.dll!getPadState (reads DualSense/DS4 HID & XInput lock-free) and XInput FIRST
    // so we NEVER contend with Vodka's SDL3 DualSense poll/rumble thread from RAGE's UI thread!
    if (s_vh_pad) {
        NavRawPadState p{};
        if (s_vh_pad(&p)) {
            got_pad = true;
            btns |= p.buttons;
            max_l = (std::max)(max_l, (std::max)(std::abs(static_cast<int>(p.thumb_lx)), std::abs(static_cast<int>(p.thumb_ly))));
            max_r = (std::max)(max_r, (std::max)(std::abs(static_cast<int>(p.thumb_rx)), std::abs(static_cast<int>(p.thumb_ry))));
        }
    }
    if (s_xi_pad) {
        for (DWORD i = 0; i < 4; ++i) {
            NavRawXInputState xs{};
            if (s_xi_pad(i, &xs) == ERROR_SUCCESS) {
                got_pad = true;
                btns |= xs.gamepad.buttons;
                max_l = (std::max)(max_l, (std::max)(std::abs(static_cast<int>(xs.gamepad.thumb_lx)), std::abs(static_cast<int>(xs.gamepad.thumb_ly))));
                max_r = (std::max)(max_r, (std::max)(std::abs(static_cast<int>(xs.gamepad.thumb_rx)), std::abs(static_cast<int>(xs.gamepad.thumb_ry))));
            }
        }
    }
    if (!got_pad && s_sdl_get_pads && s_sdl_from_id && s_sdl_axis && s_sdl_btn) {
        int count = 0;
        uint32_t* ids = s_sdl_get_pads(&count);
        if (ids) {
            for (int i = 0; i < count; ++i) {
                if (void* gp = s_sdl_from_id(ids[i])) {
                    got_pad = true;
                    // SDL_GamepadButton: DPAD_UP=11, DPAD_DOWN=12, DPAD_LEFT=13, DPAD_RIGHT=14
                    if (s_sdl_btn(gp, 11)) btns |= 0x0001u;
                    if (s_sdl_btn(gp, 12)) btns |= 0x0002u;
                    if (s_sdl_btn(gp, 13)) btns |= 0x0004u;
                    if (s_sdl_btn(gp, 14)) btns |= 0x0008u;
                    // SDL_GamepadAxis: LEFTX=0, LEFTY=1, RIGHTX=2, RIGHTY=3
                    const int lx = std::abs(static_cast<int>(s_sdl_axis(gp, 0)));
                    const int ly = std::abs(static_cast<int>(s_sdl_axis(gp, 1)));
                    const int rx = std::abs(static_cast<int>(s_sdl_axis(gp, 2)));
                    const int ry = std::abs(static_cast<int>(s_sdl_axis(gp, 3)));
                    max_l = (std::max)(max_l, (std::max)(lx, ly));
                    max_r = (std::max)(max_r, (std::max)(rx, ry));
                }
            }
            if (s_sdl_free) s_sdl_free(ids);
        }
    }
    if (!got_pad) return false;

    const bool dpad_down = (btns & 0x000Fu) != 0; // DPAD_UP/DOWN/LEFT/RIGHT
    const bool lstick_deflected = (max_l > 8500);
    const bool rstick_deflected = (max_r > 4000);

    static std::atomic<ULONGLONG> s_last_rstick_ms{0};
    const ULONGLONG now_ms = GetTickCount64();
    if (rstick_deflected) {
        s_last_rstick_ms.store(now_ms, std::memory_order_relaxed);
    }
    if (dpad_down || lstick_deflected) {
        return false;
    }

    DWORD fg_pid = 0;
    if (HWND fg = GetForegroundWindow()) GetWindowThreadProcessId(fg, &fg_pid);
    if (fg_pid == GetCurrentProcessId()) {
        if ((GetAsyncKeyState(VK_UP) & 0x8000) || (GetAsyncKeyState(VK_DOWN) & 0x8000) ||
            (GetAsyncKeyState(VK_LEFT) & 0x8000) || (GetAsyncKeyState(VK_RIGHT) & 0x8000) ||
            (GetAsyncKeyState('W') & 0x8000) || (GetAsyncKeyState('A') & 0x8000) ||
            (GetAsyncKeyState('S') & 0x8000) || (GetAsyncKeyState('D') & 0x8000)) {
            return false;
        }
    }

    const ULONGLONG last_r = s_last_rstick_ms.load(std::memory_order_relaxed);
    return rstick_deflected || (last_r != 0 && now_ms >= last_r && (now_ms - last_r) < 260ULL);
}

void __fastcall hk_NavOnInputMessage(void* beh, void* msg) {
    // Block Right Stick camera look-around from driving phone UI navigation anywhere on the phone (iMedia, Settings/Wallpaper, homescreen widget, subviews)
    if ((g_in_native_app.load(std::memory_order_relaxed) ||
         g_in_settings_app.load(std::memory_order_relaxed) ||
         g_wp_page_open.load(std::memory_order_relaxed) ||
         g_eq_screen_open.load(std::memory_order_relaxed) ||
         g_rt_screen_open.load(std::memory_order_relaxed) ||
         g_widget_focused.load(std::memory_order_relaxed) ||
         g_app_list_cnt.load(std::memory_order_relaxed) > 0) &&
        is_right_stick_only_ui_nav()) {
        return;
    }
    reinterpret_cast<NavOnInputMsgFn>(g_slots[8].tramp)(beh, msg);
}

void __fastcall hk_AutoscrollSyncMax(void* beh, void* gfx) {
    const int wp_slot = wp_scroll_slot_for_beh(beh);
    if (wp_slot >= 0) {
        *reinterpret_cast<float*>(static_cast<uint8_t*>(beh) + 0x6C) = 0.0f;
        ensure_lyric_beh_updating(beh);
        apply_wp_scroll_driver_gfx(wp_slot, beh, gfx);
        return;
    }
    const int lyr_slot = lyric_slot_for_beh(beh);
    if (lyr_slot >= 0) {
        // Multiline word-wrapped lyric UITexts have maxScrollH == 0; stock SyncMaxScrollH calls CancelUpdate(beh)
        // whenever maxScrollH <= 0, unregistering marquee_lyr0..5 from per-frame UI ticks after ~1 second!
        // Keep maxScrollH = 0, keep per-frame 60-120 FPS Update registered via RequestUpdate(beh), and immediately
        // re-apply htmlText right after UIText::SyncToGfx updates RawText so line changes never flicker or stall.
        *reinterpret_cast<float*>(static_cast<uint8_t*>(beh) + 0x6C) = 0.0f;
        ensure_lyric_beh_updating(beh);
        if (lyr_slot < 6) {
            g_lyr_rt.slot_last_html[lyr_slot].clear();
        }
        apply_lyric_slot_gfx_anim(lyr_slot, beh, gfx);
        return;
    }
    reinterpret_cast<AutoscrollSyncMaxFn>(g_slots[9].tramp)(beh, gfx);
}

void __fastcall hk_AutoscrollApply(void* beh, void* gfx) {
    const int wp_slot = wp_scroll_slot_for_beh(beh);
    if (wp_slot >= 0) {
        apply_wp_scroll_driver_gfx(wp_slot, beh, gfx);
        return;
    }
    const int lyr_slot = lyric_slot_for_beh(beh);
    if (lyr_slot >= 0) {
        apply_lyric_slot_gfx_anim(lyr_slot, beh, gfx);
        return;
    }
    int slot = marquee_slot_for_beh(beh);
    if (slot < 0) {
        reinterpret_cast<AutoscrollApplyFn>(g_slots[7].tramp)(beh, gfx);
        return;
    }
    *reinterpret_cast<uint8_t*>(static_cast<uint8_t*>(beh) + 0x42) = 0;
    MarqueeRt& rt = g_mq_rt[slot];
    const uint32_t cur_seq = g_mq_shared[slot].seq.load(std::memory_order_acquire);
    if (cur_seq != rt.seen_seq) {
        if (g_log && rt.stage >= 2) {
            g_log("rbf_phone: marquee[%d] seq reset stage=%d pos=%.1f seq=%u->%u",
                  slot, rt.stage, rt.pos_px, rt.seen_seq, cur_seq);
        }
        rt.seen_seq = cur_seq;
        rt.stage = 0;
        rt.settle_frames = 0;
        rt.single_max = 0.0f;
        rt.cycle_px = 0.0f;
        rt.pos_px = 0.0;
        rt.hold_left = 0.0;
        rt.last_qpc = 0;
        rt.logged = false;
    }

    const float max_h = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(beh) + 0x6C);
    if (rt.stage == 0) {
        set_scaleform_scroll_h(gfx, 0, false);
        if (++rt.settle_frames < 4) return;
        if (max_h <= 1.0f) {
            rt.stage = 1;
            if (!rt.logged && g_log) {
                rt.logged = true;
                g_log("rbf_phone: marquee[%d] fits cleanly (max_h=%.1f)", slot, max_h);
            }
            return;
        }
        rt.single_max = max_h;
        rt.stage = 2;
        g_mq_shared[slot].want_double.store(true, std::memory_order_release);
        return;
    }
    if (rt.stage == 1) {
        set_scaleform_scroll_h(gfx, 0, false);
        return;
    }

    static double s_qpc_inv_freq = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? (1.0 / static_cast<double>(f.QuadPart)) : (1.0 / 10000000.0);
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);

    if (rt.stage == 2) {
        set_scaleform_scroll_h(gfx, 0, false);
        if (g_mq_shared[slot].doubled_pushed.load(std::memory_order_acquire) && max_h > rt.single_max + 20.0f) {
            rt.cycle_px = (max_h - rt.single_max); // scrollH and maxScrollH share native Scaleform twips units (20/px)
            rt.hold_left = 0.7;
            rt.pos_px = 0.0;
            rt.last_qpc = now.QuadPart;
            rt.stage = 3;
            if (!rt.logged && g_log) {
                rt.logged = true;
                g_log("rbf_phone: marquee[%d] continuous active (single=%.1f double=%.1f cycle=%.1f)",
                      slot, rt.single_max, max_h, rt.cycle_px);
            }
        }
        return;
    }

    double dt = (now.QuadPart > rt.last_qpc)
        ? static_cast<double>(now.QuadPart - rt.last_qpc) * s_qpc_inv_freq
        : 0.0;
    rt.last_qpc = now.QuadPart;
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.05) dt = 0.05;

    if (rt.hold_left > 0.0) {
        rt.hold_left -= dt;
        set_scaleform_scroll_h(gfx, 0, true);
        return;
    }
    rt.pos_px += dt * 420.0; // ~21 px/s (420 twips/s) smooth, readable marquee minimizing TAA blur
    if (rt.cycle_px > 1.0f) {
        while (rt.pos_px >= rt.cycle_px) rt.pos_px -= rt.cycle_px;
    } else {
        rt.pos_px = 0.0;
    }
    const int want_sh = static_cast<int>(rt.pos_px + 0.5);
    set_scaleform_scroll_h(gfx, want_sh, true);
}

// ---- Native Radio Wheel Quick-Actions Center-Bottom Prompt Row Positioning ----
// Centers the game's native D3D12 HUD::_UI_PROMPT_* row ("VOL - [LT]  VOL + (XX%) [RT]  PREV (X)  SKIP (B)")
// horizontally at the bottom of the screen while holding Left D-Pad on iMedia's station, preventing any
// collision with the bottom-right vehicle info card and snapping cleanly back to bottom-right when released.
//
// CRITICAL THREAD-SAFETY INVARIANT:
// RAGE updates separate fwui screens/Scaleform movies concurrently on sysTaskManager worker threads, each
// holding ONLY its own per-movie lock ([fwuiMovie + 0x48] at 0x00CAB956). Scaleform's ContextImpl::ChangeBuffer
// node freelist ([rdx + 0x18] at 0x0515BACF) is per-movie and NOT atomic across threads. Therefore:
//   1. All s_rq_ui state is serialized under g_rq_ui_lock.
//   2. We NEVER call orig_sync on s_rq_ui.tracked[] unless the current hook invocation's elem shares
//      the EXACT SAME fwui visual-tree root (s_rq_ui.row_root), guaranteeing the calling thread ALREADY
//      holds the HUD Prompt Movie's own per-movie lock!
static std::atomic<bool> g_rq_prompts_centered{false};
static std::atomic<bool> g_rq_ui_has_applied{false};
static std::atomic<bool> g_rq_carousel_custom_hi{false};
static std::atomic<bool> g_rq_carousel_other_hi{false};
static char              g_rq_custom_station_lbl[48] = "Local Radio";
static void*             g_rq_carousel_title_elem = nullptr;
static uint64_t          g_rq_carousel_title_vtbl = 0;
static SRWLOCK           g_rq_ui_lock = SRWLOCK_INIT;
static thread_local int  t_rq_lock_depth = 0;

static void rq_lock() {
    if (t_rq_lock_depth++ == 0) {
        AcquireSRWLockExclusive(&g_rq_ui_lock);
    }
}

static void rq_unlock() {
    if (--t_rq_lock_depth == 0) {
        ReleaseSRWLockExclusive(&g_rq_ui_lock);
    }
}

struct RqTrackedGfxPair {
    void*    elem = nullptr;
    void*    gfx = nullptr;
    uint64_t elem_vtbl = 0;
    void*    inner_gfx = nullptr;
    void*    tree_root = nullptr;
    uint8_t  has_pivot = 1;
};

struct RqPromptCenterUiState {
    void*            slot_elems[4]{};   // 0="SKIP", 1="PREV", 2="VOL +", 3="(XX%) VOL -"
    uint64_t         slot_vtbls[4]{};
    void*            row_elem = nullptr;
    uint64_t         row_vtbl = 0;
    void*            row_root = nullptr;
    uint64_t         row_root_vtbl = 0;
    RqTrackedGfxPair tracked[32]{};
    int              tracked_cnt = 0;
    RqTrackedGfxPair recent[32]{};
    int              recent_head = 0;
    bool             applied = false;
    float            last_dx = 0.0f;
    bool             dx_locked_settled = false;
    float            locked_dx = 0.0f;
    int              last_vol_digits = 2;
    bool             logged_once = false;
};
static RqPromptCenterUiState s_rq_ui{};
static thread_local bool t_in_rq_layout_flush = false;

static bool rq_ptr_plausible(const void* p) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    return a >= 0x10000ULL && a < 0x00007FFFFFFFFFFFULL && (a & 7u) == 0;
}

static bool rq_elem_alive(const void* elem, uint64_t expected_vtbl) {
    if (!rq_ptr_plausible(elem) || expected_vtbl == 0) return false;
    uint64_t vt = 0;
    ++g_seh_probe_depth;
    __try {
        vt = *reinterpret_cast<const uint64_t*>(elem);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        vt = 0;
    }
    --g_seh_probe_depth;
    return vt == expected_vtbl;
}

static void* rq_find_tree_root(const void* elem) {
    if (!rq_ptr_plausible(elem)) return nullptr;
    const void* cur = elem;
    void* last_valid = nullptr;
    ++g_seh_probe_depth;
    __try {
        for (int depth = 0; depth < 18 && rq_ptr_plausible(cur); ++depth) {
            const uint64_t vt = *reinterpret_cast<const uint64_t*>(cur);
            if (vt < 0x10000ULL) break;
            last_valid = const_cast<void*>(cur);
            const void* par = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cur) + 0x70);
            if (!par) break;
            cur = par;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        last_valid = nullptr;
    }
    --g_seh_probe_depth;
    return last_valid;
}

static bool rq_is_in_subtree(const void* elem, const void* root) {
    if (!rq_ptr_plausible(elem) || !rq_ptr_plausible(root)) return false;
    const void* cur = elem;
    for (int depth = 0; depth < 16 && rq_ptr_plausible(cur); ++depth) {
        if (cur == root) return true;
        const void* par = nullptr;
        ++g_seh_probe_depth;
        __try {
            par = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cur) + 0x70);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            par = nullptr;
        }
        --g_seh_probe_depth;
        cur = par;
    }
    return false;
}

static bool rq_is_top_display_obj_in_row(void* elem, const void* row_elem) {
    if (!rq_is_in_subtree(elem, row_elem)) return false;
    if (!g_game_base) return false;
    void* parent_sprite = nullptr;
    ++g_seh_probe_depth;
    __try {
        auto find_ps = reinterpret_cast<FindParentSpriteElemFn>(g_game_base + kFindParentSpriteElemRva);
        parent_sprite = find_ps(elem);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        parent_sprite = nullptr;
    }
    --g_seh_probe_depth;
    // Shift ONLY the highest Scaleform DisplayObject(s) at or inside row_elem so child elements
    // inside an already-shifted Sprite never get double-shifted!
    return !rq_is_in_subtree(parent_sprite, row_elem);
}

static bool rq_is_embedded_gfx(const void* elem, const void* gfx) {
    if (!rq_ptr_plausible(elem) || !rq_ptr_plausible(gfx)) return false;
    return gfx == static_cast<const void*>(static_cast<const uint8_t*>(elem) + 0x170);
}

static void rq_record_tracked_pair(const RqTrackedGfxPair& p) {
    if (!rq_ptr_plausible(p.elem) || p.elem_vtbl == 0) return;
    if (!s_rq_ui.row_root || p.tree_root != s_rq_ui.row_root) return;
    for (int i = 0; i < s_rq_ui.tracked_cnt; ++i) {
        if (s_rq_ui.tracked[i].elem == p.elem) {
            s_rq_ui.tracked[i] = p;
            return;
        }
    }
    if (s_rq_ui.tracked_cnt < 32) {
        s_rq_ui.tracked[s_rq_ui.tracked_cnt++] = p;
    } else {
        s_rq_ui.tracked[0] = p;
    }
}

static void rq_recompute_row_lca() {
    for (int i = 0; i < 4; ++i) {
        if (s_rq_ui.slot_elems[i] && !rq_elem_alive(s_rq_ui.slot_elems[i], s_rq_ui.slot_vtbls[i])) {
            s_rq_ui.slot_elems[i] = nullptr;
            s_rq_ui.slot_vtbls[i] = 0;
        }
    }
    // Anchor on our unique iMedia prompt label ("VOL -" or "VOL + (XX%)") so unrelated game "SKIP" prompts can never match
    void* anchor = s_rq_ui.slot_elems[3] ? s_rq_ui.slot_elems[3] : s_rq_ui.slot_elems[2];
    if (!anchor) return;
    void* other = nullptr;
    const int cands[4] = {0, 1, 2, 3};
    for (int idx : cands) {
        if (s_rq_ui.slot_elems[idx] && s_rq_ui.slot_elems[idx] != anchor) {
            other = s_rq_ui.slot_elems[idx];
            break;
        }
    }
    if (!other) return;

    void* anc_a[16]{};
    int cnt_a = 0;
    ++g_seh_probe_depth;
    __try {
        void* cur = anchor;
        while (cnt_a < 16 && rq_ptr_plausible(cur)) {
            anc_a[cnt_a++] = cur;
            cur = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cur) + 0x70);
        }
        void* lca = nullptr;
        void* q = other;
        for (int d = 0; d < 16 && rq_ptr_plausible(q); ++d) {
            for (int i = 0; i < cnt_a; ++i) {
                if (anc_a[i] == q) { lca = q; break; }
            }
            if (lca) break;
            q = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(q) + 0x70);
        }
        if (rq_ptr_plausible(lca) && lca != anchor && lca != other) {
            const uint64_t vt = *reinterpret_cast<const uint64_t*>(lca);
            void* root = rq_find_tree_root(lca);
            const uint64_t rvt = rq_ptr_plausible(root) ? *reinterpret_cast<const uint64_t*>(root) : 0;
            if (vt > 0x10000ULL && root && rvt > 0x10000ULL) {
                if (s_rq_ui.row_elem != lca || s_rq_ui.row_root != root) {
                    s_rq_ui.row_elem = lca;
                    s_rq_ui.row_vtbl = vt;
                    s_rq_ui.row_root = root;
                    s_rq_ui.row_root_vtbl = rvt;
                    s_rq_ui.tracked_cnt = 0;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    --g_seh_probe_depth;

    if (s_rq_ui.row_elem && s_rq_ui.row_root) {
        for (int i = 0; i < 32; ++i) {
            const RqTrackedGfxPair& r = s_rq_ui.recent[i];
            if (r.elem && r.tree_root == s_rq_ui.row_root &&
                rq_elem_alive(r.elem, r.elem_vtbl) && rq_is_top_display_obj_in_row(r.elem, s_rq_ui.row_elem)) {
                rq_record_tracked_pair(r);
            }
        }
    }
}

static void rq_reset_session_locks() {
    s_rq_ui.dx_locked_settled = false;
    s_rq_ui.locked_dx = 0.0f;
}

static float rq_compute_center_dx(void* top_elem) {
    if (!s_rq_ui.row_elem || !rq_elem_alive(s_rq_ui.row_elem, s_rq_ui.row_vtbl) ||
        !s_rq_ui.row_root || !rq_elem_alive(s_rq_ui.row_root, s_rq_ui.row_root_vtbl)) {
        s_rq_ui.row_elem = nullptr;
        s_rq_ui.row_vtbl = 0;
        s_rq_ui.row_root = nullptr;
        s_rq_ui.row_root_vtbl = 0;
        s_rq_ui.tracked_cnt = 0;
        rq_reset_session_locks();
        return 0.0f;
    }
    float dx = 0.0f;
    ++g_seh_probe_depth;
    __try {
        float canvas_x = 0.0f;
        float canvas_w = 0.0f;
        const uint8_t* p = static_cast<const uint8_t*>(s_rq_ui.row_elem);
        for (int d = 0; d < 16 && rq_ptr_plausible(p); ++d) {
            const float pw = *reinterpret_cast<const float*>(p + 0x118);
            const float px = *reinterpret_cast<const float*>(p + 0x120);
            if (std::isfinite(pw) && std::isfinite(px) && pw >= 640.0f && pw <= 16384.0f && pw >= canvas_w) {
                canvas_w = pw;
                canvas_x = px;
            }
            p = *reinterpret_cast<const uint8_t* const*>(p + 0x70);
        }
        if (canvas_w >= 640.0f) {
            float min_x = 1e9f;
            float max_x = -1e9f;
            float min_y = 1e9f;
            float max_y = -1e9f;
            int valid_items = 0;
            for (int i = 0; i < 4; ++i) {
                const uint8_t* te = static_cast<const uint8_t*>(s_rq_ui.slot_elems[i]);
                if (!te || !rq_elem_alive(te, s_rq_ui.slot_vtbls[i])) continue;
                const uint8_t* item = te;
                const uint8_t* found_item = nullptr;
                for (int d = 0; d < 12 && rq_ptr_plausible(item); ++d) {
                    const void* par = *reinterpret_cast<void* const*>(item + 0x70);
                    if (par == s_rq_ui.row_elem) { found_item = item; break; }
                    item = static_cast<const uint8_t*>(par);
                }
                if (!found_item) continue;
                if (found_item[0x155] == 0) continue; // skip hidden item
                const float ix = *reinterpret_cast<const float*>(found_item + 0x120);
                const float iy = *reinterpret_cast<const float*>(found_item + 0x124);
                const float iw = *reinterpret_cast<const float*>(found_item + 0x118);
                if (std::isfinite(ix) && std::isfinite(iy) && std::isfinite(iw) && iw > 4.0f && iw < canvas_w) {
                    if (ix < min_x) min_x = ix;
                    if (ix + iw > max_x) max_x = ix + iw;
                    if (iy < min_y) min_y = iy;
                    if (iy > max_y) max_y = iy;
                    ++valid_items;
                }
            }
            // If the game switched HUD prompts into Keyboard/Mouse vertical-stack mode, leave native right-side stack untouched
            if (valid_items >= 2 && (max_y - min_y) > 70.0f) {
                dx = 0.0f;
            } else if (s_rq_ui.dx_locked_settled && valid_items >= 2) {
                dx = s_rq_ui.locked_dx;
            } else {
                float parent_slide_x = 0.0f;
                if (g_game_base && rq_ptr_plausible(top_elem)) {
                    auto find_ps = reinterpret_cast<FindParentSpriteElemFn>(g_game_base + kFindParentSpriteElemRva);
                    void* ps = find_ps(top_elem);
                    if (rq_ptr_plausible(ps)) {
                        const float ps_x = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(ps) + 0x120);
                        if (std::isfinite(ps_x) && ps_x > canvas_x + 1.0f && ps_x < canvas_x + canvas_w) {
                            parent_slide_x = ps_x - canvas_x;
                        }
                    }
                }

                float bar_center_x = 0.0f;
                bool have_span = false;
                if (valid_items >= 2 && (max_x - min_x) > 40.0f && (max_x - min_x) < canvas_w * 0.92f) {
                    const float raw_span_w = max_x - min_x;
                    float settled_min_x = min_x - parent_slide_x;
                    float settled_max_x = max_x - parent_slide_x;
                    // On Frame 0 before row_elem/parent subtracts raw_span_w for right-alignment, items sit at
                    // [3776.0 .. 4773.0] (settled_max_x > canvas_w), and subsequently shift left by -raw_span_w
                    // so the settled right edge lands at settled_min_x (3776.0)!
                    if (settled_max_x > canvas_x + canvas_w) {
                        settled_max_x = settled_min_x;
                        settled_min_x = settled_max_x - raw_span_w;
                    }
                    const int missing_digits = (valid_items == 4 && s_rq_ui.last_vol_digits < 3) ? (3 - s_rq_ui.last_vol_digits) : 0;
                    const float extra_100_pad = static_cast<float>(missing_digits) * 12.0f * (canvas_w / 3840.0f);
                    bar_center_x = settled_max_x - 0.5f * (raw_span_w + extra_100_pad);
                    have_span = true;
                } else {
                    auto* const rb = static_cast<const uint8_t*>(s_rq_ui.row_elem);
                    const float rx = *reinterpret_cast<const float*>(rb + 0x120) - parent_slide_x;
                    const float rw = *reinterpret_cast<const float*>(rb + 0x118);
                    if (std::isfinite(rx) && std::isfinite(rw) && rw > 40.0f && rw < canvas_w * 0.85f) {
                        const float sr_max = (rx + rw > canvas_x + canvas_w) ? rx : (rx + rw);
                        bar_center_x = sr_max - 0.5f * rw;
                        have_span = true;
                    }
                }
                if (have_span) {
                    const float target_center_x = canvas_x + 0.5f * canvas_w;
                    const float cand_dx = target_center_x - bar_center_x;
                    if (std::isfinite(cand_dx) && std::fabs(cand_dx) < canvas_w) {
                        dx = cand_dx;
                        if (valid_items == 4) {
                            s_rq_ui.dx_locked_settled = true;
                            s_rq_ui.locked_dx = cand_dx;
                            if (!s_rq_ui.logged_once && g_log) {
                                s_rq_ui.logged_once = true;
                                g_log("rbf_phone: centered Radio Wheel prompts row=%p root=%p canvas=%.0f raw_span=[%.1f..%.1f] pslide=%.1f dx=%.1f",
                                      s_rq_ui.row_elem, s_rq_ui.row_root, canvas_w, min_x, max_x, parent_slide_x, dx);
                            }
                        }
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dx = 0.0f;
    }
    --g_seh_probe_depth;
    return dx;
}

// MUST ONLY be called while holding g_rq_ui_lock AND when caller_root == s_rq_ui.row_root
// (so the current RAGE UI worker thread already holds the HUD Prompt Movie's own mutex)!
static void rq_flush_tracked_pairs(float dx, const void* caller_root) {
    if (t_in_rq_layout_flush || !g_slots[10].tramp) return;
    if (!caller_root || !s_rq_ui.row_root || caller_root != s_rq_ui.row_root) return;
    if (!rq_elem_alive(s_rq_ui.row_root, s_rq_ui.row_root_vtbl)) return;

    auto orig_sync = reinterpret_cast<VisualElemSyncLayoutFn>(g_slots[10].tramp);
    t_in_rq_layout_flush = true;
    ++g_seh_probe_depth;
    __try {
        int write_idx = 0;
        for (int i = 0; i < s_rq_ui.tracked_cnt; ++i) {
            RqTrackedGfxPair p = s_rq_ui.tracked[i];
            if (!rq_elem_alive(p.elem, p.elem_vtbl)) continue;
            if (rq_find_tree_root(p.elem) != s_rq_ui.row_root) continue;
            if (s_rq_ui.row_elem && !rq_is_top_display_obj_in_row(p.elem, s_rq_ui.row_elem)) continue;

            auto* eb = static_cast<uint8_t*>(p.elem);
            // If p.gfx was a caller stack temporary ([rsp+0x80] at 0x01728349) rather than embedded [elem+0x170],
            // NEVER dereference p.gfx across calls — simply mark layout dirty (0x02) so RAGE re-syncs it itself!
            if (!p.gfx || !rq_is_embedded_gfx(p.elem, p.gfx)) {
                eb[0x14C] = static_cast<uint8_t>(eb[0x14C] | 0x02u);
                s_rq_ui.tracked[write_idx++] = p;
                continue;
            }
            void* cur_inner = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(p.gfx) + 8);
            if (!cur_inner || cur_inner != p.inner_gfx) continue;

            s_rq_ui.tracked[write_idx++] = p;
            const uint8_t saved_14c = eb[0x14C];
            const float   saved_x   = *reinterpret_cast<const float*>(eb + 0x120);
            eb[0x14C] = static_cast<uint8_t>(saved_14c | 0x02u);
            if (std::fabs(dx) > 0.25f) {
                *reinterpret_cast<float*>(eb + 0x120) = saved_x + dx;
            }
            orig_sync(p.elem, p.gfx, p.has_pivot);
            *reinterpret_cast<float*>(eb + 0x120) = saved_x;
            eb[0x14C] = saved_14c;
        }
        s_rq_ui.tracked_cnt = write_idx;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    --g_seh_probe_depth;
    t_in_rq_layout_flush = false;
}

void __fastcall hk_VisualElemSyncLayout(void* elem, void* gfx, uint8_t has_pivot) {
    auto orig = reinterpret_cast<VisualElemSyncLayoutFn>(g_slots[10].tramp);
    if (t_in_rq_layout_flush || !elem || !gfx) {
        orig(elem, gfx, has_pivot);
        return;
    }

    const bool want_center = g_rq_prompts_centered.load(std::memory_order_acquire);
    // Zero-overhead fast path during normal gameplay when Radio Wheel quick prompts are neither active nor applied
    if (!want_center && !g_rq_ui_has_applied.load(std::memory_order_acquire)) {
        orig(elem, gfx, has_pivot);
        return;
    }

    void* const caller_root = rq_find_tree_root(elem);
    if (!caller_root) {
        orig(elem, gfx, has_pivot);
        return;
    }

    rq_lock();

    // If s_rq_ui.row_root is already known and this element belongs to ANY OTHER Scaleform movie
    // (e.g. Radio Wheel, Radar, Phone, Vehicle Card), release our lock immediately and NEVER touch
    // s_rq_ui.tracked[] from this worker thread!
    if (s_rq_ui.row_root && rq_elem_alive(s_rq_ui.row_root, s_rq_ui.row_root_vtbl) && caller_root != s_rq_ui.row_root) {
        rq_unlock();
        orig(elem, gfx, has_pivot);
        return;
    }

    if (!want_center) {
        if (s_rq_ui.dx_locked_settled) {
            rq_reset_session_locks();
        }
        if (s_rq_ui.applied) {
            // ONLY flush when we are inside s_rq_ui.row_root's own movie update thread!
            if (s_rq_ui.row_root && caller_root == s_rq_ui.row_root) {
                s_rq_ui.applied = false;
                s_rq_ui.last_dx = 0.0f;
                g_rq_ui_has_applied.store(false, std::memory_order_release);
                rq_flush_tracked_pairs(0.0f, caller_root);
                s_rq_ui.tracked_cnt = 0;
            }
            rq_unlock();
            orig(elem, gfx, has_pivot);
            return;
        }
    }

    // Record current element (storing gfx ONLY when it is the embedded member [elem + 0x170], NEVER a stack temp!)
    RqTrackedGfxPair cur_pair{};
    bool cur_gfx_live = false;
    if (want_center) {
        ++g_seh_probe_depth;
        __try {
            if (rq_ptr_plausible(elem) && rq_ptr_plausible(gfx)) {
                void* inner = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(gfx) + 8);
                if (inner) {
                    cur_gfx_live = true;
                    const bool emb = rq_is_embedded_gfx(elem, gfx);
                    cur_pair.elem      = elem;
                    cur_pair.gfx       = emb ? gfx : nullptr;
                    cur_pair.elem_vtbl = *reinterpret_cast<const uint64_t*>(elem);
                    cur_pair.inner_gfx = emb ? inner : nullptr;
                    cur_pair.tree_root = caller_root;
                    cur_pair.has_pivot = has_pivot;
                    if (emb) {
                        s_rq_ui.recent[s_rq_ui.recent_head] = cur_pair;
                        s_rq_ui.recent_head = (s_rq_ui.recent_head + 1) & 31;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            cur_pair = {};
            cur_gfx_live = false;
        }
        --g_seh_probe_depth;
    }

    if (want_center && s_rq_ui.row_elem && s_rq_ui.row_root == caller_root &&
        cur_gfx_live && rq_is_top_display_obj_in_row(elem, s_rq_ui.row_elem)) {
        rq_record_tracked_pair(cur_pair);
        const float dx = rq_compute_center_dx(elem);
        if (std::fabs(dx) > 0.25f) {
            float saved_x = 0.0f;
            bool patched_x = false;
            ++g_seh_probe_depth;
            __try {
                auto* eb = static_cast<uint8_t*>(elem);
                saved_x = *reinterpret_cast<const float*>(eb + 0x120);
                *reinterpret_cast<float*>(eb + 0x120) = saved_x + dx;
                patched_x = true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                patched_x = false;
            }
            --g_seh_probe_depth;

            orig(elem, gfx, has_pivot);

            if (patched_x) {
                ++g_seh_probe_depth;
                __try {
                    *reinterpret_cast<float*>(static_cast<uint8_t*>(elem) + 0x120) = saved_x;
                } __except (EXCEPTION_EXECUTE_HANDLER) {}
                --g_seh_probe_depth;
            }
            s_rq_ui.applied = true;
            s_rq_ui.last_dx = dx;
            g_rq_ui_has_applied.store(true, std::memory_order_release);
            rq_unlock();
            return;
        }
    }

    rq_unlock();
    orig(elem, gfx, has_pivot);
}

bool __fastcall hk_UiTextApplyString(void* elem, void* gfx, const char* utf8, uint8_t flag) {
    auto orig = reinterpret_cast<UiTextApplyStringFn>(g_slots[11].tramp);
    const bool want_center = g_rq_prompts_centered.load(std::memory_order_acquire);

    if (!want_center && g_rq_ui_has_applied.load(std::memory_order_acquire) && elem) {
        void* const caller_root = rq_find_tree_root(elem);
        if (caller_root) {
            rq_lock();
            rq_reset_session_locks();
            if (s_rq_ui.applied && s_rq_ui.row_root && caller_root == s_rq_ui.row_root) {
                s_rq_ui.applied = false;
                s_rq_ui.last_dx = 0.0f;
                g_rq_ui_has_applied.store(false, std::memory_order_release);
                rq_flush_tracked_pairs(0.0f, caller_root);
                s_rq_ui.tracked_cnt = 0;
            }
            rq_unlock();
        }
    }

    const bool res = orig(elem, gfx, utf8, flag);

    if (elem && utf8) {
        int matched_slot = -1;
        int vol_digits = 2;
        uint64_t elem_vt = 0;
        bool matched_custom_station = false;
        bool cleared_by_same_title_elem = false;
        ++g_seh_probe_depth;
        __try {
            const char c0 = utf8[0];
            if (c0 == 'S' && std::strcmp(utf8, "SKIP") == 0) {
                matched_slot = 0;
            } else if (c0 == 'P' && std::strcmp(utf8, "PREV") == 0) {
                matched_slot = 1;
            } else if (c0 == 'V') {
                if (std::strcmp(utf8, "VOL +") == 0) {
                    matched_slot = 2;
                } else if (std::strcmp(utf8, "VOL -") == 0) {
                    matched_slot = 3;
                }
            } else if (c0 == '(') {
                const char* pct = std::strstr(utf8 + 1, "%) VOL -");
                if (pct != nullptr) {
                    matched_slot = 3;
                    vol_digits = static_cast<int>(pct - (utf8 + 1));
                    if (vol_digits < 1) vol_digits = 1;
                    if (vol_digits > 3) vol_digits = 3;
                }
            }
            if (matched_slot >= 0 && rq_ptr_plausible(elem)) {
                elem_vt = *reinterpret_cast<const uint64_t*>(elem);
            }
            // Track the centered station title UIText in the VEHICLE / RADIO / ON DEMAND carousel
            // ("APPLE MUSIC", "LOCAL RADIO", "SPOTIFY", "SOUNDCLOUD", "YOUTUBE") even when the radio is OFF!
            if (matched_slot < 0 && c0 != '\0' && !rbf_phone_is_ui_open() && adapter::is_radio_wheel_ui_open() && rq_ptr_plausible(elem)) {
                if (_stricmp(utf8, g_rq_custom_station_lbl) == 0) {
                    matched_custom_station = true;
                    elem_vt = *reinterpret_cast<const uint64_t*>(elem);
                } else if (elem == g_rq_carousel_title_elem &&
                           _stricmp(utf8, "OFF") != 0 && _stricmp(utf8, "ON") != 0) {
                    cleared_by_same_title_elem = true;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            matched_slot = -1;
            matched_custom_station = false;
            cleared_by_same_title_elem = false;
        }
        --g_seh_probe_depth;

        if (matched_custom_station && elem_vt > 0x10000ULL) {
            rq_lock();
            g_rq_carousel_title_elem = elem;
            g_rq_carousel_title_vtbl = elem_vt;
            g_rq_carousel_custom_hi.store(true, std::memory_order_release);
            g_rq_carousel_other_hi.store(false, std::memory_order_release);
            rq_unlock();
        } else if (cleared_by_same_title_elem) {
            rq_lock();
            if (elem == g_rq_carousel_title_elem && rq_elem_alive(elem, g_rq_carousel_title_vtbl)) {
                g_rq_carousel_custom_hi.store(false, std::memory_order_release);
                g_rq_carousel_other_hi.store(true, std::memory_order_release);
            }
            rq_unlock();
        }

        if (matched_slot >= 0 && elem_vt > 0x10000ULL) {
            void* const caller_root = rq_find_tree_root(elem);
            rq_lock();
            if (matched_slot == 3 && utf8[0] == '(') s_rq_ui.last_vol_digits = vol_digits;
            s_rq_ui.slot_elems[matched_slot] = elem;
            s_rq_ui.slot_vtbls[matched_slot] = elem_vt;
            rq_recompute_row_lca();
            if (want_center && !s_rq_ui.dx_locked_settled && s_rq_ui.row_elem && s_rq_ui.row_root && caller_root == s_rq_ui.row_root) {
                const float dx = rq_compute_center_dx(s_rq_ui.row_elem);
                if (std::fabs(dx) > 0.25f) {
                    s_rq_ui.applied = true;
                    s_rq_ui.last_dx = dx;
                    g_rq_ui_has_applied.store(true, std::memory_order_release);
                    rq_flush_tracked_pairs(dx, caller_root);
                }
            }
            rq_unlock();
        }
    }
    return res;
}

std::atomic<int> g_rbf_mem_hits{0};
std::atomic<int> g_rbf_stream_hits{0};
std::atomic<int> g_ev_hits{0};
std::atomic<uint64_t> g_gobj{0};
std::atomic<uint64_t> g_goff{0};
std::atomic<uint64_t> g_gobj_ty{0};
std::atomic<uint32_t> g_gobj_seq{0};
std::atomic<bool> g_reset_handles{false};
std::atomic<uint64_t> g_htype{0};
std::atomic<uint64_t> g_hstruct{0};
std::atomic<uint64_t> g_hint_obj{0};
std::atomic<uint64_t> g_sub_int_off{0x10};
std::atomic<bool> g_grid_logged{false};
std::atomic<int> g_wk_hits{0};
std::atomic<bool> g_models_published{false};
std::atomic<int> g_imedia_focused{0};
std::atomic<bool> g_focus_dirty{false};
uint32_t g_model_handles[kNumModels] = {};

void dump_rbf0_summary(const char* tag, const uint8_t* b, size_t len, bool full_tree, const char* anchor = "PAN_Widget_Container", int max_lines = 120) {
    if (!g_log || !b || len < 6 || std::memcmp(b, "RBF0", 4) != 0) return;
    size_t p = 4;
    std::vector<std::string> names;
    std::vector<std::string> stack;
    char line[512];
    int emitted = 0;
    bool past_anchor = (anchor == nullptr);
    auto read_str_len = [&](size_t& pos, size_t n, std::string& out) -> bool {
        if (pos + n > len) return false;
        out.assign(reinterpret_cast<const char*>(b + pos), n);
        pos += n;
        return true;
    };
    g_log("rbf_dump[%s]: len=%zu full=%d", tag, len, full_tree ? 1 : 0);
    while (p + 2 <= len && emitted < max_lines) {
        uint8_t idx = b[p], ty = b[p + 1];
        p += 2;
        if (idx == 0xff && ty == 0xff) { if (!stack.empty()) stack.pop_back(); continue; }
        if (idx == 0xfd && ty == 0xff) {
            if (p + 4 > len) break;
            uint32_t blen = 0; std::memcpy(&blen, b + p, 4); p += 4;
            if (p + blen > len) break;
            std::string val(reinterpret_cast<const char*>(b + p), blen);
            while (!val.empty() && val.back() == '\0') val.pop_back();
            p += blen;
            if (!past_anchor && anchor && val == anchor) past_anchor = true;
            std::string parent = stack.empty() ? "" : stack.back();
            if (past_anchor && (full_tree || parent == "Path" || parent == "Name" || parent == "ID" || parent == "type" || parent == "HashParameter" || parent == "EventChannel" || parent == "Template" || parent == "Orientation" || parent == "horizontalAlignment" || parent == "verticalAlignment" || parent == "widthContentMode" || parent == "heightContentMode")) {
                std::snprintf(line, sizeof(line), "  %*sTEXT \"%s\"", (int)stack.size() * 2, "", val.c_str());
                g_log("rbf_dump[%s]: %s", tag, line);
                ++emitted;
            }
            continue;
        }
        if (idx == 0xfb && ty == 0xff) { if (p + 2 > len) break; p += 2; continue; }
        std::string nm;
        if (idx == names.size()) {
            if (p + 2 > len) break;
            uint16_t nl = 0; std::memcpy(&nl, b + p, 2); p += 2;
            if (!read_str_len(p, nl, nm)) break;
            names.push_back(nm);
        } else if (idx < names.size()) {
            nm = names[idx];
        } else break;
        if (ty == 0) {
            if (p + 6 > len) break;
            p += 6;
            if (past_anchor && (full_tree || nm == "BindingSetup" || nm == "BindingSet" || nm == "SpecializedLayoutParams" ||
                nm == "LayoutParams" || nm == "GridParams" || nm == "WrapPanelParams" ||
                nm == "Item" || nm == "Grid" || nm == "StackPanel" || nm == "UniformGrid" || nm == "Children")) {
                g_log("rbf_dump[%s]:   %*s<%s>", tag, (int)stack.size() * 2, "", nm.c_str());
                ++emitted;
            }
            stack.push_back(nm);
        } else if (ty == 0x60) {
            if (p + 2 > len) break;
            uint16_t sl = 0; std::memcpy(&sl, b + p, 2); p += 2;
            std::string val; if (!read_str_len(p, sl, val)) break;
            if (!past_anchor && anchor && val == anchor) past_anchor = true;
            if (past_anchor && (full_tree || nm == "type" || nm == "Name" || nm == "ID" || nm == "Source" || nm == "Path" || nm == "Orientation")) {
                g_log("rbf_dump[%s]:   %*s@%s=\"%s\"", tag, (int)stack.size() * 2, "", nm.c_str(), val.c_str());
                ++emitted;
            }
        } else if (ty == 0x10 || ty == 0x40) {
            if (p + 8 > len) break;
            uint64_t rv = 0; std::memcpy(&rv, b + p, 8); p += 8;
            if (past_anchor && (full_tree || nm == "row" || nm == "column" || nm == "rowSpan" || nm == "columnSpan" ||
                                nm == "columns" || nm == "rows" || nm == "width" || nm == "height" || nm == "size" ||
                                nm == "topMargin" || nm == "leftMargin" || nm == "rightMargin" || nm == "bottomMargin" || nm == "padding")) {
                if (ty == 0x40) {
                    double dv = 0; std::memcpy(&dv, &rv, 8);
                    g_log("rbf_dump[%s]:   %*s@%s=%.2f", tag, (int)stack.size() * 2, "", nm.c_str(), dv);
                } else {
                    g_log("rbf_dump[%s]:   %*s@%s=%lld", tag, (int)stack.size() * 2, "", nm.c_str(), (long long)rv);
                }
                ++emitted;
            }
        } else if (ty == 0x50) {
            if (p + 24 > len) break;
            p += 24;
        } else if (ty == 0x20 || ty == 0x30) {
            if (past_anchor && (full_tree || nm == "Visible" || nm == "Enabled" || nm == "IsEnabled")) {
                g_log("rbf_dump[%s]:   %*s@%s=%s", tag, (int)stack.size() * 2, "", nm.c_str(), ty == 0x20 ? "true" : "false");
                ++emitted;
            }
        } else break;
    }
}

void dump_par_struct(const char* tag, void* par_struct) {
    if (!g_log || !par_struct) return;
    int depth = 0;
    uint8_t* st = static_cast<uint8_t*>(par_struct);
    while (st && depth < 6) {
        uint32_t cap = *reinterpret_cast<const uint32_t*>(st);
        const uint8_t* buckets = *reinterpret_cast<const uint8_t* const*>(st + 0x10);
        if (!buckets || cap > 256) break;
        g_log("rbf_struct[%s d=%d st=%p cap=%u]", tag, depth, st, cap);
        for (uint32_t g = 0; g < cap; ++g) {
            const uint8_t* grp = buckets + static_cast<size_t>(g) * 0x210;
            for (int s = 0; s < 16; ++s) {
                if (static_cast<int8_t>(grp[s]) >= 0) {
                    const uint8_t* ent = grp + 0x10 + static_cast<size_t>(s) * 0x20;
                    uint32_t mh = *reinterpret_cast<const uint32_t*>(ent);
                    uint64_t off = *reinterpret_cast<const uint64_t*>(ent + 8);
                    uint64_t q2  = *reinterpret_cast<const uint64_t*>(ent + 0x10);
                    uint64_t q3  = *reinterpret_cast<const uint64_t*>(ent + 0x18);
                    g_log("  mh=0x%08X off=0x%llX q2=0x%llX q3=0x%llX",
                          mh, (unsigned long long)off, (unsigned long long)q2, (unsigned long long)q3);
                }
            }
        }
        if (*reinterpret_cast<const uint8_t*>(st + 0x238) != 0) break;
        st = *reinterpret_cast<uint8_t* const*>(st + 0x230);
        ++depth;
    }
}

static bool safe_rd64(uintptr_t addr, uint64_t* out) {
    if (addr < 0x10000 || addr > 0x7FFFFFFFFFFFULL) return false;
    bool ok = false;
    ++g_seh_probe_depth;
    __try { *out = *reinterpret_cast<const uint64_t*>(addr); ok = true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    --g_seh_probe_depth;
    return ok;
}
static bool safe_rd32(uintptr_t addr, uint32_t* out) {
    if (addr < 0x10000 || addr > 0x7FFFFFFFFFFFULL) return false;
    bool ok = false;
    ++g_seh_probe_depth;
    __try { *out = *reinterpret_cast<const uint32_t*>(addr); ok = true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    --g_seh_probe_depth;
    return ok;
}

bool buf_contains(const uint8_t* buf, int len, const char* needle) {
    if (!buf || len <= 0 || !needle) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(buf);
    if (addr < 0x10000ULL || addr > 0x7FFFFFFFFFFFULL) return false;
    const size_t nl = std::strlen(needle);
    if (nl == 0 || static_cast<size_t>(len) < nl) return false;
    bool found = false;
    ++g_seh_probe_depth;
    __try {
        for (int i = 0; i <= len - static_cast<int>(nl); ++i) {
            if (std::memcmp(buf + i, needle, nl) == 0) {
                found = true;
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        found = false;
    }
    --g_seh_probe_depth;
    return found;
}

char* __fastcall hk_FormatMemPath(char* dst, int dst_size, const void* ptr, int len, uint32_t tag, uint32_t extra) {
    if (ptr && len >= 4 && len <= 1048576) {
        uint32_t magic = 0;
        if (safe_rd32(reinterpret_cast<uintptr_t>(ptr), &magic) && magic == kRbf0Magic) {
            int n = g_rbf_mem_hits.fetch_add(1) + 1;
            const auto* b = static_cast<const uint8_t*>(ptr);
            const char* matched = nullptr;
            if (buf_contains(b, len, "homescreen_main")) matched = "homescreen_main";
            else if (buf_contains(b, len, "phone_launcher")) matched = "phone_launcher";
            else if (buf_contains(b, len, "app_tile")) matched = "app_tile";
            else if (buf_contains(b, len, "app_sandbox_main")) matched = "app_sandbox_main";
            else if (buf_contains(b, len, "GRD_HomeScreenContent")) matched = "GRD_HomeScreenContent";
            if (matched || n <= 10) {
                if (g_log) g_log("rbf_probe: mem RBF0 #%d len=%d tag=0x%08X match=%s",
                                 n, len, tag, matched ? matched : "-");
            }
        }
    }
    return reinterpret_cast<FormatMemFn>(g_slots[0].tramp)(dst, dst_size, ptr, len, tag, extra);
}

void* find_member_raw(void* par_struct, uint32_t member_hash);

static void dump_wp_array_obj(uint64_t obj, uint64_t off_w) {
    static std::atomic<bool> dumped{false};
    if (!g_log || obj < 0x10000 || dumped.load(std::memory_order_acquire)) return;
    uint64_t arr = 0;
    if (safe_rd64(obj + 8 + off_w, &arr) && arr > 0x10000) {
        uint64_t data = 0;
        uint32_t cnt = 0;
        safe_rd64(arr + 8, &data);
        safe_rd32(arr + 0x10, &cnt);
        if (data > 0x10000 && cnt > 0 && cnt <= 64) {
            if (dumped.exchange(true)) return;
            g_log("wp_diag: _wallpapers obj=0x%llX off=0x%llX arr=0x%llX data=0x%llX cnt=%u",
                  (unsigned long long)obj, (unsigned long long)off_w, (unsigned long long)arr, (unsigned long long)data, cnt);
            for (uint32_t wi = 0; wi < cnt; ++wi) {
                uint64_t box = 0, item = 0;
                safe_rd64(data + 0x28 + wi * 8, &box);
                if (box > 0x10000) safe_rd64(box + 8, &item);
                uint32_t d[8]{};
                if (item > 0x10000) {
                    for (int k = 0; k < 8; ++k) safe_rd32(item + 8 + k * 4, &d[k]);
                }
                g_log("wp_diag: [%02u] item=0x%llX d=%08X %08X %08X %08X %08X %08X %08X %08X",
                      wi, (unsigned long long)item, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
            }
        }
    }
}

static void dump_uisettings_once() {
    static std::atomic<bool> done{false};
    if (done.load(std::memory_order_acquire) || !g_game_base || !g_log) return;
    auto get_ctx = reinterpret_cast<GetBindCtxFn>(g_game_base + kGetBindCtxRva);
    auto swiss   = reinterpret_cast<SwissLookupFn>(g_game_base + kSwissLookupRva);
    uint8_t* ctx = static_cast<uint8_t*>(get_ctx());
    if (!ctx) return;
    int ctx_cap = *reinterpret_cast<const int*>(ctx + 0x18);
    void* buckets = *reinterpret_cast<void* const*>(ctx + 0x20);
    if (!buckets || ctx_cap <= 0) return;
    int idx = swiss(ctx_cap, buckets, 0x9C4247EFu); // UiSettingsApp
    if (idx < 0) {
        static std::atomic<bool> miss_logged{false};
        if (!miss_logged.exchange(true)) g_log("wp_diag: UiSettingsApp NOT in BindMgr yet (cap=%d)", ctx_cap);
        return;
    }
    if (done.exchange(true)) return;
    const uint8_t* ent = static_cast<const uint8_t*>(buckets) + (size_t(idx >> 4) * 0x190) + size_t(idx & 0xF) * 0x18 + 0x10;
    uint64_t v0 = 0, v1 = 0;
    safe_rd64((uintptr_t)(ent + 8), &v0);
    safe_rd64((uintptr_t)(ent + 16), &v1);
    uint64_t r15 = (v0 & 0xFull) == 8 ? (v0 - 8) : v0;
    uint64_t obj = 0, par_st = 0;
    safe_rd64(r15 + 0x4C8, &obj);
    uint64_t vtbl = 0;
    if (safe_rd64(r15, &vtbl) && vtbl > 0x10000) {
        uint64_t fn30 = 0;
        if (safe_rd64(vtbl + 0x30, &fn30) && fn30 > g_game_base) {
            par_st = reinterpret_cast<uint64_t(__fastcall*)(uint64_t)>(fn30)(r15);
        }
    }
    g_log("wp_diag: UiSettingsApp idx=%d v0=0x%llX r15=0x%llX obj=0x%llX par_st=0x%llX",
          idx, (unsigned long long)v0, (unsigned long long)r15, (unsigned long long)obj, (unsigned long long)par_st);
    if (obj > 0x10000 && par_st > 0x10000) {
        void* mw = find_member_raw(reinterpret_cast<void*>(par_st), 0x09421B79u); // _wallpapers
        if (mw) {
            uint64_t off_w = static_cast<const uint64_t*>(mw)[1];
            uint64_t arr = 0;
            if (safe_rd64(obj + 8 + off_w, &arr) && arr > 0x10000) {
                uint64_t data = 0;
                uint32_t cnt = 0;
                safe_rd64(arr + 8, &data);
                safe_rd32(arr + 0x10, &cnt);
                g_log("wp_diag: _wallpapers off=0x%llX arr=0x%llX data=0x%llX cnt=%u",
                      (unsigned long long)off_w, (unsigned long long)arr, (unsigned long long)data, cnt);
                if (data > 0x10000 && cnt > 0 && cnt <= 64) {
                    for (uint32_t wi = 0; wi < cnt; ++wi) {
                        uint64_t box = 0, item = 0;
                        safe_rd64(data + 0x28 + wi * 8, &box);
                        if (box > 0x10000) safe_rd64(box + 8, &item);
                        uint32_t d[8]{};
                        if (item > 0x10000) {
                            for (int k = 0; k < 8; ++k) safe_rd32(item + 8 + k * 4, &d[k]);
                        }
                        g_log("wp_diag: [%02u] item=0x%llX d=%08X %08X %08X %08X %08X %08X %08X %08X",
                              wi, (unsigned long long)item, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
                    }
                }
            }
        }
    }
}

void* __fastcall hk_CreateRbfReader(void* stream, void* settings) {
    int n = g_rbf_stream_hits.fetch_add(1) + 1;
    (void)n;
    void* use_stream = stream;
    if (stream && g_game_base) {
        const uintptr_t s_addr = reinterpret_cast<uintptr_t>(stream);
        uint64_t buf_u64 = 0;
        uint32_t pos_u32 = 0, avail_u32 = 0, hdr_magic = 0;
        const bool stream_ok =
            safe_rd64(s_addr + 0x10, &buf_u64) &&
            safe_rd32(s_addr + 0x20, &pos_u32) &&
            safe_rd32(s_addr + 0x24, &avail_u32) &&
            buf_u64 >= 0x10000ULL && buf_u64 < 0x7FFFFFFFFFFFULL &&
            static_cast<int>(pos_u32) == 4 &&
            static_cast<int>(avail_u32) >= 4 && static_cast<int>(avail_u32) <= 65536 &&
            safe_rd32(static_cast<uintptr_t>(buf_u64), &hdr_magic) &&
            hdr_magic == kRbf0Magic;
        const uint8_t* buf = stream_ok ? reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(buf_u64)) : nullptr;
        const int avail = stream_ok ? static_cast<int>(avail_u32) : 0;
        if (buf) {
            bool sandbox_swapped = false;
            if (buf_contains(buf, avail, "SCRN_App_Sandbox_Main")) {
                g_phone_camera_open.store(false, std::memory_order_release);
                if (g_widget_focused.exchange(false, std::memory_order_acq_rel)) {
                    // Clicking the Homescreen Now Playing Widget ALWAYS opens iMedia (never iHack) with smooth fade-in!
                    g_active_native_app.store(1, std::memory_order_release);
                    g_ihack_open_req.store(false, std::memory_order_release);
                    g_card_open_req.store(true, std::memory_order_release);
                }
                if (g_active_native_app.load() == 3 || g_imedia_focused.load() == 3 || g_ihack_open_req.load()) {
                    // iHack launched on a 1-frame customselect transition: exit app_sandbox_main and launch WAiNK
                    g_in_native_app.store(false);
                    g_widget_focused.store(false);
                    g_active_native_app.store(3);
                    g_ihack_open_req.store(true);
                    g_pending_exit_ev.store(true, std::memory_order_release);
                    g_pending_waink_until.store(GetTickCount64() + 1200ULL, std::memory_order_release);
                    g_pending_waink_ev.store(true, std::memory_order_release);
                    ihack_activate(true);
                } else {
                    auto fi_read = reinterpret_cast<FiReadFn>(g_game_base + kFiStreamReadRva);
                    auto fi_open = reinterpret_cast<FiOpenFn>(g_game_base + kFiStreamOpenRva);
                    g_hub_open_req.store(true);
                    const uint8_t* scr_bytes = APP_SCREEN;
                    size_t scr_size = sizeof(APP_SCREEN);
                    char mem_path[128];
                    std::snprintf(mem_path, sizeof(mem_path), "memory:$%p,%zu,0:fb_sandbox.rbf",
                                  scr_bytes, scr_size);
                    void* ms = fi_open(mem_path, true);
                    if (ms) {
                        uint8_t hdr4[4];
                        fi_read(ms, hdr4, 4); // advance past "RBF0" to match pos=4
                        use_stream = ms;
                        sandbox_swapped = true;
                        g_in_native_app.store(true);
                        g_lyr_html_ready.store(false, std::memory_order_release);
                        bump_am_open_focus();
                        if (g_log) {
                            g_log("rbf_phone: swapped app_sandbox_main -> native iMedia screen (%zu bytes)", scr_size);
                        }
                    }
                }
            }
            int match_idx = -1;
            const int nf = fb_file_count();
            for (int i = 0; !sandbox_swapped && i < nf; ++i) {
                const char* needle = fb_file_needle(i);
                if (needle && needle[0] && buf_contains(buf, avail, needle)) {
                    match_idx = i;
                    break;
                }
            }
            if (!sandbox_swapped && match_idx < 0 && avail >= 16) {
                const bool is_cam_or_waink = buf_contains(buf, avail, "SCRN_App_Camera") ||
                                             buf_contains(buf, avail, "MV_Phone_Camera") ||
                                             buf_contains(buf, avail, "SCRN_App_Wink") ||
                                             buf_contains(buf, avail, "SCRN_App_WAiNK") ||
                                             buf_contains(buf, avail, "MV_Phone_Wink");
                if (is_cam_or_waink) {
                    g_phone_camera_open.store(true, std::memory_order_release);
                }
                const bool is_wp_subscreen = buf_contains(buf, avail, "SCRN_App_Settings_Wallpaper") ||
                                             buf_contains(buf, avail, "SV_Wallpaper_Content");
                const bool is_settings_main = !is_wp_subscreen &&
                    buf_contains(buf, avail, "SCRN_App_Settings") &&
                    buf_contains(buf, avail, "STACK_User_Header") &&
                    buf_contains(buf, avail, "GRD_Main_Content");
                if (is_wp_subscreen) {
                    g_phone_camera_open.store(false, std::memory_order_release);
                    g_in_settings_app.store(true);
                    custom_logo_set_settings_open(true);
                    if (!g_settings_wp_patched.load(std::memory_order_acquire)) {
                        const ULONGLONG now_ms = GetTickCount64();
                        g_wp_entered_ms.store(now_ms, std::memory_order_relaxed);
                        g_in_wp_screen.store(true, std::memory_order_release);
                        custom_logo_set_wp_screen_mode(1);
                        if (g_log) g_log("rbf_phone: entered native SCRN_App_Settings_Wallpaper");
                        dump_uisettings_once();
                    }
                } else if (is_settings_main) {
                    g_eq_screen_open.store(false, std::memory_order_release);
                    g_wp_page_open.store(false, std::memory_order_release);
                    g_rt_screen_open.store(false, std::memory_order_release);
                    g_back_from_wp_page.store(false, std::memory_order_release);
                    g_back_from_rt_page.store(false, std::memory_order_release);
                    g_rt_mode_focused.store(false, std::memory_order_release);
                    g_rt_list_focused.store(false, std::memory_order_release);
                    ringtone_preview_stop();
                    g_eq_rev_focused.store(false, std::memory_order_release);
                    g_phone_camera_open.store(false, std::memory_order_release);
                    g_settings_entered_ms.store(GetTickCount64(), std::memory_order_relaxed);
                    g_in_settings_app.store(true);
                    custom_logo_set_settings_open(true);
                    text_hook_clear_last_wp_idx();
                    if (g_in_wp_screen.exchange(false)) {
                        g_wp_closed_ms.store(GetTickCount64(), std::memory_order_relaxed);
                        custom_logo_set_wp_screen(false);
                        rbf_phone_set_wp_visible_count(25u);
                    }
                    // Patch native main Settings screen to inject Now Playing Widget, Theme Color, and direct Wallpaper hook
                    auto fi_read = reinterpret_cast<FiReadFn>(g_game_base + kFiStreamReadRva);
                    auto fi_open = reinterpret_cast<FiOpenFn>(g_game_base + kFiStreamOpenRva);
                    std::vector<uint8_t> orig(buf, buf + 4);
                    uint8_t chunk[4096];
                    while (orig.size() < 512 * 1024) {
                        int got = fi_read(stream, chunk, sizeof(chunk));
                        if (got <= 0) break;
                        orig.insert(orig.end(), chunk, chunk + got);
                    }
                    static std::atomic<int> dumped_set_cnt{0};
                    if (dumped_set_cnt.fetch_add(1) < 3) {
                        dump_rbf0_summary("SCRN_App_Settings_Main", orig.data(), orig.size(), false, nullptr, 140);
                    }
                    std::vector<uint8_t> edited(1024 * 1024);
                    char err[128] = {};
                    int wp_patched = 0;
                    int elen = fb_patch_settings_screen(orig.data(), static_cast<uint32_t>(orig.size()),
                                                        edited.data(), static_cast<uint32_t>(edited.size()),
                                                        &wp_patched, err, sizeof(err));
                    if (elen > 4) {
                        g_settings_wp_patched.store(wp_patched != 0, std::memory_order_release);
                        edited.resize(static_cast<size_t>(elen));
                        g_settings_edited_buf = std::move(edited);
                        char mem_path[128];
                        std::snprintf(mem_path, sizeof(mem_path), "memory:$%p,%d,0:fb_settings.rbf",
                                      g_settings_edited_buf.data(), elen);
                        void* ms = fi_open(mem_path, true);
                        if (ms) {
                            uint8_t hdr4[4];
                            fi_read(ms, hdr4, 4);
                            use_stream = ms;
                            if (g_log) g_log("rbf_phone: patched SCRN_App_Settings_Main (%zu -> %d bytes, wp_patched=%d)",
                                             orig.size(), elen, wp_patched);
                        }
                    } else {
                        g_settings_wp_patched.store(false, std::memory_order_release);
                        if (g_log) g_log("rbf_phone: patch SCRN_App_Settings_Main skipped: %s (orig=%zu)", err, orig.size());
                        g_settings_edited_buf = std::move(orig);
                        char mem_path[128];
                        std::snprintf(mem_path, sizeof(mem_path), "memory:$%p,%zu,0:fb_settings_orig.rbf",
                                      g_settings_edited_buf.data(), g_settings_edited_buf.size());
                        void* ms = fi_open(mem_path, true);
                        if (ms) {
                            uint8_t hdr4[4];
                            fi_read(ms, hdr4, 4);
                            use_stream = ms;
                        }
                    }
                } else if (buf_contains(buf, avail, "SCRN_App_") && !buf_contains(buf, avail, "SCRN_App_Settings")) {
                    g_eq_screen_open.store(false, std::memory_order_release);
                    g_wp_page_open.store(false, std::memory_order_release);
                    g_rt_screen_open.store(false, std::memory_order_release);
                    g_rt_mode_focused.store(false, std::memory_order_release);
                    g_rt_list_focused.store(false, std::memory_order_release);
                    ringtone_preview_stop();
                    g_eq_row_focused.store(false, std::memory_order_release);
                    if (!is_cam_or_waink) {
                        g_phone_camera_open.store(false, std::memory_order_release);
                    }
                    if (g_in_wp_screen.exchange(false)) {
                        g_wp_closed_ms.store(GetTickCount64(), std::memory_order_relaxed);
                        custom_logo_set_wp_screen(false);
                        rbf_phone_set_wp_visible_count(25u);
                        if (g_log) g_log("rbf_phone: left Wallpaper screen (new SCRN_App)");
                    }
                    g_in_settings_app.store(false);
                    custom_logo_set_settings_open(false);
                }
            }
            if (match_idx >= 0 && !diag_no_phone_ui()) {
                const char* mfnm = fb_file_name(match_idx);
                const bool vise_present = vise_bridge_detected();
                // When VISE is loaded, VISE renders custom phone app icons via picture_rgba on the stock 4x4 grid.
                // Skip app_tile RBF edits completely so PAN_Custom_Icon never overlaps VISE tiles or shrinks icons.
                if (vise_present && mfnm && std::strcmp(mfnm, "app_tile") == 0) {
                    if (g_log) g_log("rbf_phone: VISE detected - skipping app_tile RBF edit");
                    return reinterpret_cast<CreateRbfFn>(g_slots[1].tramp)(use_stream, settings);
                }
                if (mfnm && (std::strcmp(mfnm, "homescreen_main") == 0 || std::strcmp(mfnm, "phone_launcher") == 0)) {
                    g_phone_camera_open.store(false, std::memory_order_release);
                }
                auto fi_read = reinterpret_cast<FiReadFn>(g_game_base + kFiStreamReadRva);
                auto fi_open = reinterpret_cast<FiOpenFn>(g_game_base + kFiStreamOpenRva);
                std::vector<uint8_t> orig(buf, buf + 4); // "RBF0"
                uint8_t chunk[4096];
                while (orig.size() < 512 * 1024) {
                    int got = fi_read(stream, chunk, sizeof(chunk));
                    if (got <= 0) break;
                    orig.insert(orig.end(), chunk, chunk + got);
                }
                static std::atomic<int> dumped_mask{0};
                (void)dumped_mask;
                std::vector<uint8_t> edited(512 * 1024);
                char err[128] = {};
                const char* fnm = fb_file_name(match_idx);
                if (g_log && fnm) {
                    if (std::strcmp(fnm, "phone_launcher") == 0) {
                        static std::atomic<bool> d_pl{false};
                        if (!d_pl.exchange(true)) {
                            dump_rbf0_summary("phone_launcher_orig", orig.data(), orig.size(), false, nullptr, 160);
                        }
                    } else if (std::strcmp(fnm, "app_tile") == 0) {
                        static std::atomic<bool> d_at{false};
                        if (!d_at.exchange(true)) {
                            dump_rbf0_summary("app_tile_orig", orig.data(), orig.size(), true, nullptr, 45);
                        }
                    } else if (std::strcmp(fnm, "homescreen_main") == 0) {
                        static std::atomic<bool> d_hs{false};
                        if (!d_hs.exchange(true)) {
                            dump_rbf0_summary("homescreen_main_orig", orig.data(), orig.size(), false, "GRD_HomeScreenContent", 70);
                        }
                    }
                }
                int elen = (fnm && std::strcmp(fnm, "homescreen_main") == 0)
                    ? fb_edit_prog(PROG_homescreen_main_imedia, PROG_homescreen_main_imedia_len,
                                   orig.data(), static_cast<uint32_t>(orig.size()),
                                   edited.data(), static_cast<uint32_t>(edited.size()), err, sizeof(err))
                    : fb_edit_file(match_idx, orig.data(), static_cast<uint32_t>(orig.size()),
                                   edited.data(), static_cast<uint32_t>(edited.size()), err, sizeof(err));
                if (elen > 4) {
                    if (vise_present && fnm && std::strcmp(fnm, "homescreen_main") == 0) {
                        std::vector<uint8_t> patched(512 * 1024);
                        char serr[128] = {};
                        int slen = fb_vise_homescreen_patch(edited.data(), static_cast<uint32_t>(elen),
                                                            patched.data(), static_cast<uint32_t>(patched.size()), serr, sizeof(serr));
                        if (slen > 4) {
                            edited.swap(patched);
                            elen = slen;
                            if (g_log) g_log("rbf_phone: VISE mode - bound PRE_Hint_Widget to hide on Page 2+ (%d bytes)", elen);
                        }
                    } else if (!vise_present && fnm && (std::strcmp(fnm, "homescreen_main") == 0 || std::strcmp(fnm, "app_tile") == 0)) {
                        std::vector<uint8_t> compacted(512 * 1024);
                        char cerr[128] = {};
                        int clen = (std::strcmp(fnm, "homescreen_main") == 0)
                            ? fb_compact_homescreen(edited.data(), static_cast<uint32_t>(elen),
                                                    compacted.data(), static_cast<uint32_t>(compacted.size()), cerr, sizeof(cerr))
                            : fb_compact_app_tile(edited.data(), static_cast<uint32_t>(elen),
                                                  compacted.data(), static_cast<uint32_t>(compacted.size()), cerr, sizeof(cerr));
                        if (clen > 4) {
                            edited.swap(compacted);
                            elen = clen;
                            if (g_log) g_log("rbf_phone: compacted %s layout (%d bytes)", fnm, elen);
                        } else if (g_log) {
                            g_log("rbf_phone: compact %s skipped: %s", fnm, cerr);
                        }
                    }
                    edited.resize(static_cast<size_t>(elen));
                    static std::atomic<int> dumped_ed_mask{0};
                    (void)dumped_ed_mask;
                    g_edited_bufs[match_idx] = std::move(edited);
                    char mem_path[128];
                    std::snprintf(mem_path, sizeof(mem_path), "memory:$%p,%d,0:fb_%d.rbf",
                                  g_edited_bufs[match_idx].data(), elen, match_idx);
                    void* ms = fi_open(mem_path, true);
                    if (ms) {
                        uint8_t hdr4[4];
                        fi_read(ms, hdr4, 4); // advance past "RBF0" to match pos=4
                        use_stream = ms;
                        if (g_log) {
                            g_log("rbf_phone: edited %s (%zu -> %d bytes) -> swapped stream",
                                  fb_file_name(match_idx), orig.size(), elen);
                        }
                    } else if (g_log) {
                        g_log("rbf_phone: fi_open(%s) failed", mem_path);
                    }
                } else {
                    if (g_log) {
                        g_log("rbf_phone: edit %s failed: %s (orig=%zu) -> restoring original stream",
                              fb_file_name(match_idx), err, orig.size());
                    }
                    g_edited_bufs[match_idx] = std::move(orig);
                    char mem_path[128];
                    std::snprintf(mem_path, sizeof(mem_path), "memory:$%p,%zu,0:fb_orig_%d.rbf",
                                  g_edited_bufs[match_idx].data(), g_edited_bufs[match_idx].size(), match_idx);
                    void* ms = fi_open(mem_path, true);
                    if (ms) {
                        uint8_t hdr4[4];
                        fi_read(ms, hdr4, 4);
                        use_stream = ms;
                    }
                }
            }
        }
    }
    return reinterpret_cast<CreateRbfFn>(g_slots[1].tramp)(use_stream, settings);
}

void __fastcall hk_EvPost(void* bus, uint32_t channel, const uint32_t* ev) {
    if (bus) g_ev_bus.store(bus, std::memory_order_release);
    if (ev && fm::ihack_is_active() && ev[0] != kEvFocus && g_log) {
        static std::atomic<int> ih_ev_logs{0};
        if (ih_ev_logs.fetch_add(1) < 20) {
            g_log("ihack_ev: chan=0x%X ev=[0x%08X, 0x%08X, 0x%08X, 0x%08X]",
                  channel, ev[0], ev[1], ev[2], ev[3]);
        }
    }
    if (channel == kChanCellphone && ev) {
        int n = g_ev_hits.fetch_add(1) + 1;
        (void)n;
        if (ev[0] != kEvFocus && g_log) {
            static std::atomic<int> nonfoc_logs{0};
            if (nonfoc_logs.fetch_add(1) < 32) {
                g_log("rbf_ev: chan=0x%X ev=[0x%08X, 0x%08X, 0x%08X, 0x%08X, 0x%08X, 0x%08X]",
                      channel, ev[0], ev[1], ev[2], ev[3], ev[4], ev[5]);
            }
        }
        if (ev[0] != kEvFocus) {
            for (int pi = 0; pi < EQ_UI_NUM_PRESETS; ++pi) {
                if (ev[0] == EQ_UI_EV_PRESET[pi] || ev[2] == EQ_UI_EV_PRESET[pi]) {
                    g_eq_preset_req.store(pi, std::memory_order_release);
                    rbf_phone_play_click_sound();
                    if (g_log) g_log("rbf_phone: EQ preset -> %d (%s)", pi, EQ_UI_PRESET_NAMES[pi]);
                    return;
                }
            }
            if (ev[0] == HASH_IMEDIA_WP_APPLY || ev[2] == HASH_IMEDIA_WP_APPLY) {
                request_wp_apply();
                return;
            }
        }
        if (ev[0] == kEvUnfocus) {
            if (ev[2] == 0 || ev[2] == HASH_IMEDIA_VOL_FOCUS)   g_am_vol_focused.store(false, std::memory_order_release);
            if (ev[2] == 0 || ev[2] == HASH_IMEDIA_SCRUB_FOCUS) g_am_scrub_focused.store(false, std::memory_order_release);
            if (ev[2] == 0 || ev[2] == HASH_IMEDIA_LYR_FOCUS)   g_am_lyr_focused.store(false, std::memory_order_release);
            if (ev[2] == 0 || ev[2] == HASH_IMEDIA_LIST_FOCUS)  g_am_list_focused.store(false, std::memory_order_release);
        }
        if (ev[0] == kEvFocus) {
            if (ev[2] == kWainkAppId && !g_internal_waink_post.load(std::memory_order_acquire)) {
                // User focused native WAiNK directly on the homescreen -> ensure iHack is completely off
                if (fm::ihack_is_active()) { if (g_log) g_log("ihack: deactivate reason = native WAiNK focused on homescreen"); fm::ihack_deactivate(false); }
            } else if (ev[2] != 0 && ev[2] != kIHackAppId && ev[2] != kWainkAppId &&
                       fm::ihack_is_active() && fm::ihack_ms_since_activate() > 1500ULL) {
                if (g_log) g_log("ihack: deactivate reason = phone focus moved to another app (0x%08X)", ev[2]);
                fm::ihack_deactivate(false);
            }
            const uint32_t vise_im_id = vise_bridge_imedia_id();
            const uint32_t vise_ih_id = vise_bridge_ihack_id();
            const bool is_imedia_tile = (ev[2] == kIMediaAppId) || (vise_im_id != 0 && ev[2] == vise_im_id);
            const bool is_ihack_tile  = (ev[2] == kIHackAppId)  || (vise_ih_id != 0 && ev[2] == vise_ih_id);
            if (is_imedia_tile || is_ihack_tile || ev[2] == kHashCardFocus) {
                g_in_settings_app.store(false);
                custom_logo_set_settings_open(false);
            }
            g_theme_row_focused.store(ev[2] == HASH_IMEDIA_THEME_FOCUS, std::memory_order_release);
            g_timer_row_focused.store(ev[2] == HASH_IMEDIA_TIMER_FOCUS, std::memory_order_release);
            g_blast_row_focused.store(ev[2] == HASH_IMEDIA_BLAST_FOCUS, std::memory_order_release);
            g_virus_row_focused.store(ev[2] == HASH_IMEDIA_VIRUS_FOCUS, std::memory_order_release);
            g_eq_row_focused.store(ev[2] == HASH_IMEDIA_EQ_FOCUS, std::memory_order_release);
            g_eq_rev_focused.store(ev[2] == EQ_UI_EV_REVERB_FOCUS, std::memory_order_release);
            g_am_vol_focused.store(ev[2] == HASH_IMEDIA_VOL_FOCUS, std::memory_order_release);
            g_am_scrub_focused.store(ev[2] == HASH_IMEDIA_SCRUB_FOCUS, std::memory_order_release);
            g_am_lyr_focused.store(ev[2] == HASH_IMEDIA_LYR_FOCUS, std::memory_order_release);
            g_am_list_focused.store(ev[2] == HASH_IMEDIA_LIST_FOCUS, std::memory_order_release);
            const bool is_am_internal_focus =
                (ev[2] == HASH_IMEDIA_BTN_FOCUS ||
                 ev[2] == HASH_IMEDIA_VOL_FOCUS || ev[2] == HASH_IMEDIA_SCRUB_FOCUS ||
                 ev[2] == HASH_IMEDIA_LYR_FOCUS || ev[2] == HASH_IMEDIA_LIST_FOCUS);
            // Under VISE, keep iHack at f=0 so stock Accept flows into VISE's phone_app_poll,
            // while iMedia sets f=1 so homescreen_main's customselect opens SCRN_App_Imedia directly.
            static std::atomic<bool> s_vise_ihack_foc{false};
            s_vise_ihack_foc.store(vise_ih_id != 0 && ev[2] == vise_ih_id, std::memory_order_release);
            int f = is_imedia_tile ? 1 : ((ev[2] == kIHackAppId) ? 3 : 0);
            if (f == 1 || f == 3) {
                g_active_native_app.store(f, std::memory_order_release);
            }
            if (!is_am_internal_focus) {
                int prev = g_imedia_focused.exchange(f);
                if (prev != f || f != 0) {
                    g_focus_dirty.store(true);
                }
            }
            if (ev[2] == kHashCardFocus) {
                g_active_native_app.store(1, std::memory_order_release);
                g_widget_focused.store(true);
                g_in_native_app.store(false);
            } else if (is_am_internal_focus) {
                g_am_got_focus_since_open.store(true, std::memory_order_release);
                g_widget_focused.store(false);
                g_in_native_app.store(true);
            } else if (ev[2] != 0) {
                g_widget_focused.store(false);
                g_in_native_app.store(false);
            }
        } else if (ev[0] == kEvSelect && ev[2] == kWainkAppId && !g_internal_waink_post.load(std::memory_order_acquire)) {
            if (fm::ihack_is_active()) { if (g_log) g_log("ihack: deactivate reason = native WAiNK selected"); fm::ihack_deactivate(false); }
        } else if (ev[0] == kEvSelect && ev[2] == kIMediaAppId) {
            g_widget_focused.store(false);
            g_active_native_app.store(1);
            if (!g_in_wp_screen.load() && !g_in_native_app.load()) {
                g_hub_open_req.store(true);
                bump_am_open_focus();
            }
            if (g_log) g_log("rbf_phone: EV_SELECT on iMedia (0x%08X)", ev[2]);
        } else if (ev[0] == kEvSelect &&
                   !g_internal_waink_post.load(std::memory_order_acquire) &&
                   (ev[2] == kIHackAppId ||
                    (ev[2] == kHashLaunchFocusedApp &&
                     (g_imedia_focused.load(std::memory_order_acquire) == 3 ||
                      (vise_bridge_ihack_id() != 0 && g_active_native_app.load(std::memory_order_acquire) == 3)) &&
                     !g_in_native_app.load(std::memory_order_acquire) &&
                     !g_in_settings_app.load(std::memory_order_acquire) &&
                     !g_in_wp_screen.load(std::memory_order_acquire) &&
                     !g_widget_focused.load(std::memory_order_acquire) &&
                     !g_phone_camera_open.load(std::memory_order_acquire)))) {
            g_widget_focused.store(false);
            g_active_native_app.store(3);
            g_in_native_app.store(false);
            g_ihack_open_req.store(true);
            const ULONGLONG now_ms = GetTickCount64();
            g_suppress_hub_ev_until_ms.store(now_ms + 850ULL, std::memory_order_release);
            const ULONGLONG prev_w = g_last_waink_post_ms.load(std::memory_order_relaxed);
            if (prev_w == 0 || (now_ms - prev_w) > 350ULL) {
                g_last_waink_post_ms.store(now_ms, std::memory_order_relaxed);
                ihack_activate(true);
                post_waink_launch(bus, g_slots[2].tramp, "EV_SELECT on iHack");
            }
            return;
        } else if (ev[0] == kEvSelect && (ev[2] == 0x728E4B44u || ev[2] == 0xDE4D21CBu)) {
            if (ev[2] == 0x728E4B44u && g_wp_page_open.exchange(false, std::memory_order_acq_rel)) {
                g_back_from_wp_page.store(true, std::memory_order_release);
                g_back_from_rt_page.store(false, std::memory_order_release);
                rbf_phone_play_click_sound();
                if (g_log) g_log("rbf_phone: Wallpaper Back -> returning to Settings main page");
                return;
            }
            if (ev[2] == 0x728E4B44u && g_rt_screen_open.exchange(false, std::memory_order_acq_rel)) {
                g_back_from_wp_page.store(false, std::memory_order_release);
                g_back_from_rt_page.store(true, std::memory_order_release);
                g_rt_mode_focused.store(false, std::memory_order_release);
                g_rt_list_focused.store(false, std::memory_order_release);
                ringtone_ui_on_close();
                rbf_phone_play_click_sound();
                if (g_log) g_log("rbf_phone: Ringtone Back -> returning to Settings main page");
                return;
            }
            if (ev[2] == 0x728E4B44u && g_eq_screen_open.exchange(false, std::memory_order_acq_rel)) {
                // B pressed inside the Equalizer view: return to the first Settings page instead of exiting Settings!
                g_back_from_wp_page.store(false, std::memory_order_release);
                g_back_from_rt_page.store(false, std::memory_order_release);
                g_eq_rev_focused.store(false, std::memory_order_release);
                g_eq_row_focused.store(true, std::memory_order_release);
                rbf_phone_play_click_sound();
                if (g_log) g_log("rbf_phone: Equalizer Back -> returning to Settings main page");
                return;
            }
            g_pending_exit_ev.store(false, std::memory_order_release);
            g_phone_camera_open.store(false, std::memory_order_release);
            if (ev[2] == 0xDE4D21CBu) {
                g_app_list_cnt.store(0, std::memory_order_release);
                rbf_phone_on_phone_closed();
            } else {
                // 0x728E4B44 exits an app back to Homescreen (phone stays open): clear native-app & Settings/Wallpaper state cleanly.
                g_in_native_app.store(false, std::memory_order_release);
                if (g_in_wp_screen.exchange(false)) {
                    g_wp_closed_ms.store(GetTickCount64(), std::memory_order_relaxed);
                    custom_logo_set_wp_screen(false);
                    rbf_phone_set_wp_visible_count(25u);
                }
                g_in_settings_app.store(false, std::memory_order_release);
                custom_logo_set_settings_open(false);
                g_theme_row_focused.store(false, std::memory_order_release);
                g_timer_row_focused.store(false, std::memory_order_release);
                g_blast_row_focused.store(false, std::memory_order_release);
                g_virus_row_focused.store(false, std::memory_order_release);
                g_eq_row_focused.store(false, std::memory_order_release);
                g_eq_rev_focused.store(false, std::memory_order_release);
                g_eq_screen_open.store(false, std::memory_order_release);
                g_wp_page_open.store(false, std::memory_order_release);
                g_rt_screen_open.store(false, std::memory_order_release);
                g_rt_mode_focused.store(false, std::memory_order_release);
                g_rt_list_focused.store(false, std::memory_order_release);
                ringtone_preview_stop();
                g_am_vol_focused.store(false, std::memory_order_release);
                g_am_scrub_focused.store(false, std::memory_order_release);
                g_am_lyr_focused.store(false, std::memory_order_release);
                g_am_list_focused.store(false, std::memory_order_release);
                g_am_got_focus_since_open.store(false, std::memory_order_release);
            }
            // Explicit EXIT (0x728E4B44) from WAiNK/Camera back to Homescreen deactivates iHack immediately;
            // homescreen-close (0xDE4D21CB) lets ihack_tick check whether 3rd-person WAiNK is still open.
            if (ev[2] == 0x728E4B44u && fm::ihack_is_active() && fm::ihack_ms_since_activate() > 350ULL) {
                if (g_log) g_log("ihack: deactivate reason = phone app exit event");
                fm::ihack_deactivate(false);
            }
        } else if (ev[0] == HASH_IMEDIA_OPEN_EQ || ev[2] == HASH_IMEDIA_OPEN_EQ) {
            if (g_eq_screen_open.load(std::memory_order_acquire)) {
                return;
            }
            g_in_settings_app.store(true, std::memory_order_release);
            g_rt_screen_open.store(false, std::memory_order_release);
            g_wp_page_open.store(false, std::memory_order_release);
            g_eq_row_focused.store(false, std::memory_order_release);
            g_eq_rev_focused.store(true, std::memory_order_release); // ROW_EqReverb is initial focused row 0 at top
            g_eq_screen_open.store(true, std::memory_order_release);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: IMEDIA_OPEN_EQ -> opening Equalizer view");
            return;
        } else if (ev[0] == RT_UI_EV_OPEN || ev[2] == RT_UI_EV_OPEN) {
            if (g_rt_screen_open.load(std::memory_order_acquire)) {
                return;
            }
            g_in_settings_app.store(true, std::memory_order_release);
            custom_logo_set_settings_open(true);
            g_eq_screen_open.store(false, std::memory_order_release);
            g_wp_page_open.store(false, std::memory_order_release);
            g_back_from_wp_page.store(false, std::memory_order_release);
            g_back_from_rt_page.store(false, std::memory_order_release);
            g_rt_mode_focused.store(true, std::memory_order_release);
            g_rt_list_focused.store(false, std::memory_order_release);
            ringtone_ui_on_open();
            g_rt_screen_open.store(true, std::memory_order_release);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: IMEDIA_OPEN_RINGTONE -> opening Ringtone & Text Alert view");
            return;
        } else if (ev[0] == RT_UI_EV_MODE || ev[2] == RT_UI_EV_MODE) {
            ringtone_ui_toggle_mode(1);
            rbf_phone_play_click_sound();
            return;
        } else if (ev[0] == RT_UI_EV_MODE_FOC || ev[2] == RT_UI_EV_MODE_FOC) {
            g_rt_mode_focused.store(true, std::memory_order_release);
            g_rt_list_focused.store(false, std::memory_order_release);
            ringtone_preview_stop();
            return;
        } else if (ev[0] == HASH_IMEDIA_TOGGLE_WIDGET || ev[2] == HASH_IMEDIA_TOGGLE_WIDGET) {
            g_set_widget_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: IMEDIA_TOGGLE_WIDGET");
            return;
        } else if (ev[0] == HASH_IMEDIA_CYCLE_THEME || ev[2] == HASH_IMEDIA_CYCLE_THEME) {
            g_set_theme_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: IMEDIA_CYCLE_THEME");
            return;
        } else if (ev[0] == HASH_IMEDIA_CYCLE_TIMER || ev[2] == HASH_IMEDIA_CYCLE_TIMER) {
            g_set_timer_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: IMEDIA_CYCLE_TIMER");
            return;
        } else if (ev[0] == HASH_IMEDIA_CYCLE_BLAST || ev[2] == HASH_IMEDIA_CYCLE_BLAST) {
            g_set_blast_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: IMEDIA_CYCLE_BLAST");
            return;
        } else if (ev[0] == kHashSettingsNoop || ev[2] == kHashSettingsNoop) {
            // Unfinished stock Settings items (Third-Party Plugins / cop_scanner_v3.1.9, Ringtone) neutralized
            // so clicking them never pushes a broken UI flow state that freezes the phone or disables B back-out.
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: blocked broken stock Settings row (IMEDIA_SETTINGS_NOOP)");
            return;
        } else if (ev[0] == HASH_IMEDIA_TOGGLE_VIRUS || ev[2] == HASH_IMEDIA_TOGGLE_VIRUS) {
            g_set_virus_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: IMEDIA_TOGGLE_VIRUS");
            return;
        } else if (ev[0] == EQ_UI_EV_REVERB_NEXT || ev[2] == EQ_UI_EV_REVERB_NEXT) {
            g_eq_rev_next_req.store(true);
            rbf_phone_play_click_sound();
            return;
        } else if (ev[0] == HASH_IMEDIA_TOGGLE_LANDSCAPE || ev[2] == HASH_IMEDIA_TOGGLE_LANDSCAPE) {
            g_set_land_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: IMEDIA_TOGGLE_LANDSCAPE");
            return;
        } else if (ev[0] == HASH_IMEDIA_OPEN_WP || ev[2] == HASH_IMEDIA_OPEN_WP ||
                   ev[0] == HASH_IMEDIA_OPEN_WP_CLEAN || ev[2] == HASH_IMEDIA_OPEN_WP_CLEAN ||
                   ev[0] == HASH_IMEDIA_OPEN_WP_LEGACY || ev[2] == HASH_IMEDIA_OPEN_WP_LEGACY) {
            if (g_wp_page_open.load(std::memory_order_acquire)) {
                return;
            }
            g_in_settings_app.store(true, std::memory_order_release);
            custom_logo_set_settings_open(true);
            g_eq_screen_open.store(false, std::memory_order_release);
            g_back_from_wp_page.store(false, std::memory_order_release);
            g_wp_opened_at_ms.store(GetTickCount64(), std::memory_order_release);
            g_wp_open_snap_active.store(true, std::memory_order_release);
            g_wp_page_open.store(true, std::memory_order_release);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: IMEDIA_OPEN_WP -> opening single continuous-scroll Wallpaper Page");
            return;
        } else if (ev[0] == kHashCardPrev || ev[2] == kHashCardPrev) {
            g_am_scrub_focused.store(false, std::memory_order_release);
            g_am_vol_focused.store(false, std::memory_order_release);
            g_widget_focused.store(true);
            g_card_prev_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: PREV");
            return;
        } else if (ev[0] == kHashCardPlay || ev[2] == kHashCardPlay) {
            g_am_scrub_focused.store(false, std::memory_order_release);
            g_am_vol_focused.store(false, std::memory_order_release);
            g_widget_focused.store(true);
            g_card_play_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: PLAYPAUSE");
            return;
        } else if (ev[0] == kHashCardNext || ev[2] == kHashCardNext) {
            g_am_scrub_focused.store(false, std::memory_order_release);
            g_am_vol_focused.store(false, std::memory_order_release);
            g_widget_focused.store(true);
            g_card_next_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: NEXT");
            return;
        } else if (ev[0] == kHashCardOpen || ev[2] == kHashCardOpen) {
            g_widget_focused.store(false);
            g_active_native_app.store(1);
            g_card_open_req.store(true);
            bump_am_open_focus();
            if (g_log) g_log("rbf_phone: PHONE_CARD_OPEN");
            return;
        } else if (ev[0] == kEvSelect && g_in_wp_screen.load() && ev[2] != kHashOpenHub) {
            const ULONGLONG now_ms = GetTickCount64();
            if (ev[2] == kIMediaAppId || ev[2] == kHashCardOpen) {
                g_in_wp_screen.store(false);
                g_wp_closed_ms.store(now_ms, std::memory_order_relaxed);
                custom_logo_set_wp_screen(false);
                rbf_phone_set_wp_visible_count(25u);
            } else if ((now_ms - g_wp_entered_ms.load(std::memory_order_relaxed)) >= 350ULL) {
                const int sel_wp = text_hook_last_wp_idx();
                if (sel_wp >= 0 && ev[2] != kHashCardFocus) {
                    const bool kept_ga = custom_logo_select_wp_slot(sel_wp);
                    if (!kept_ga) {
                        custom_logo_set_native_wp_slot(sel_wp);
                        custom_logo_clear_gallery_override_on_native_select();
                    }
                }
            }
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_PREV] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_PREV]) {
            g_am_scrub_focused.store(false, std::memory_order_release);
            g_am_vol_focused.store(false, std::memory_order_release);
            if (!g_in_native_app.load()) g_widget_focused.store(true);
            g_card_prev_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: PREV");
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_PLAY] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_PLAY]) {
            if (!g_in_native_app.load()) g_widget_focused.store(true);
            g_card_play_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: PLAYPAUSE");
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_NEXT] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_NEXT]) {
            g_am_scrub_focused.store(false, std::memory_order_release);
            g_am_vol_focused.store(false, std::memory_order_release);
            if (!g_in_native_app.load()) g_widget_focused.store(true);
            g_card_next_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: NEXT");
        } else if (ev[0] == kHashOpenHub || ev[2] == kHashOpenHub) {
            const int foc = g_imedia_focused.load();
            if (foc == 3) {
                g_widget_focused.store(false);
                g_active_native_app.store(3);
                g_in_native_app.store(false);
                g_ihack_open_req.store(true);
                const ULONGLONG now_ms = GetTickCount64();
                const ULONGLONG prev_w = g_last_waink_post_ms.load(std::memory_order_relaxed);
                if (prev_w == 0 || (now_ms - prev_w) > 350ULL) {
                    g_last_waink_post_ms.store(now_ms, std::memory_order_relaxed);
                    ihack_activate(true);
                    post_waink_launch(bus, g_slots[2].tramp, "IHACK_OPEN");
                }
                return;
            }
            if (GetTickCount64() < g_suppress_hub_ev_until_ms.load(std::memory_order_acquire)) {
                if (g_log) g_log("rbf_phone: suppressed trailing IMEDIA_OPEN_HUB for iHack");
                return;
            }
            g_widget_focused.store(false);
            g_active_native_app.store(1);
            g_hub_open_req.store(true);
            bump_am_open_focus();
            if (g_log) g_log("rbf_phone: IMEDIA_OPEN_HUB");
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_SOURCE] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_SOURCE]) {
            g_app_source_req.store(true);
            if (g_log) g_log("rbf_phone: IMEDIA_SOURCE");
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_SHUFFLE] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_SHUFFLE]) {
            g_app_shuffle_req.store(true);
            if (g_log) g_log("rbf_phone: IMEDIA_SHUFFLE");
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_VOLDN] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_VOLDN]) {
            g_app_voldn_req.store(true);
            if (g_log) g_log("rbf_phone: IMEDIA_VOLDN");
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_VOLUP] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_VOLUP]) {
            g_app_volup_req.store(true);
            if (g_log) g_log("rbf_phone: IMEDIA_VOLUP");
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_PASTE] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_PASTE]) {
            g_app_paste_req.store(true);
            rbf_phone_play_click_sound();
            if (g_log) g_log("rbf_phone: IMEDIA_PASTE");
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_SRC_LOCAL] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_SRC_LOCAL]) {
            g_app_source_sel_req.store(0);
            if (g_log) g_log("rbf_phone: IMEDIA_SRC_LOCAL");
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_SRC_SPOTIFY] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_SRC_SPOTIFY]) {
            g_app_source_sel_req.store(1);
            if (g_log) g_log("rbf_phone: IMEDIA_SRC_SPOTIFY");
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_SRC_APPLE] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_SRC_APPLE]) {
            g_app_source_sel_req.store(2);
            if (g_log) g_log("rbf_phone: IMEDIA_SRC_APPLE");
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_SRC_SOUNDCLOUD] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_SRC_SOUNDCLOUD]) {
            g_app_source_sel_req.store(3);
            if (g_log) g_log("rbf_phone: IMEDIA_SRC_SOUNDCLOUD");
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_SRC_LIVE] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_SRC_LIVE]) {
            g_app_source_sel_req.store(4);
            if (g_log) g_log("rbf_phone: IMEDIA_SRC_LIVE");
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_BACK] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_BACK]) {
            g_am_vol_focused.store(false, std::memory_order_release);
            g_am_scrub_focused.store(false, std::memory_order_release);
            g_am_lyr_focused.store(false, std::memory_order_release);
            g_am_list_focused.store(false, std::memory_order_release);
            g_am_back_req.store(true, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
            return;
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_TOGGLE_LYRICS] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_TOGGLE_LYRICS]) {
            if (g_am_cur_vp.load(std::memory_order_acquire) == 1u || g_am_has_lyrics.load(std::memory_order_acquire)) {
                g_am_toggle_lyrics_req.store(true, std::memory_order_release);
                rbf_phone_play_click_sound();
            }
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_OPEN_SOURCES] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_OPEN_SOURCES]) {
            g_am_vol_focused.store(false, std::memory_order_release);
            g_am_scrub_focused.store(false, std::memory_order_release);
            g_am_lyr_focused.store(false, std::memory_order_release);
            g_am_open_sources_req.store(true, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_OPEN_QUEUE] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_OPEN_QUEUE]) {
            g_am_vol_focused.store(false, std::memory_order_release);
            g_am_scrub_focused.store(false, std::memory_order_release);
            g_am_lyr_focused.store(false, std::memory_order_release);
            g_am_open_queue_req.store(true, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_OPEN_MORE] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_OPEN_MORE]) {
            g_am_vol_focused.store(false, std::memory_order_release);
            g_am_scrub_focused.store(false, std::memory_order_release);
            g_am_lyr_focused.store(false, std::memory_order_release);
            g_am_open_more_req.store(true, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_OPEN_ARTIST] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_OPEN_ARTIST]) {
            g_am_vol_focused.store(false, std::memory_order_release);
            g_am_scrub_focused.store(false, std::memory_order_release);
            g_am_open_artist_req.store(true, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_VOL_MUTE] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_VOL_MUTE]) {
            g_am_vol_mute_req.store(true, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_LYR_SEEK] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_LYR_SEEK]) {
            g_am_lyr_seek_req.store(true, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_HUB_QUEUE] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_HUB_QUEUE]) {
            g_am_hub_sel_req.store(0, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_HUB_PLAYLISTS] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_HUB_PLAYLISTS]) {
            g_am_hub_sel_req.store(1, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_HUB_ARTIST] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_HUB_ARTIST]) {
            g_am_hub_sel_req.store(2, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_HUB_HISTORY] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_HUB_HISTORY]) {
            g_am_hub_sel_req.store(3, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == HASH_IMEDIA_VOL_ADJ || ev[2] == HASH_IMEDIA_VOL_ADJ ||
                   ev[0] == HASH_IMEDIA_SCRUB_ADJ || ev[2] == HASH_IMEDIA_SCRUB_ADJ ||
                   ev[0] == HASH_IMEDIA_LYR_ADJ || ev[2] == HASH_IMEDIA_LYR_ADJ ||
                   ev[0] == HASH_IMEDIA_LIST_ADJ || ev[2] == HASH_IMEDIA_LIST_ADJ ||
                   ev[0] == kEvAdjust) {
            // Ignore uiScreenAdjustableEventBehavior (driven by Right Stick analog deflection in the game's PHONE context);
            // D-Pad and keyboard arrow keys are handled directly in main.cpp without touching Right Stick!
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_PAGE_PREV] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_PAGE_PREV]) {
            g_am_page_step_req.store(-1, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else if (ev[0] == APP_EVENT_HASH[EV_IMEDIA_PAGE_NEXT] || ev[2] == APP_EVENT_HASH[EV_IMEDIA_PAGE_NEXT]) {
            g_am_page_step_req.store(1, std::memory_order_release);
            rbf_phone_play_click_sound();
            g_in_native_app.store(true);
        } else {
            for (int ri = 0; ri < RT_UI_NUM_ROWS; ++ri) {
                if (ev[0] == RT_UI_EV_FOC[ri] || ev[2] == RT_UI_EV_FOC[ri]) {
                    g_rt_mode_focused.store(false, std::memory_order_release);
                    g_rt_list_focused.store(true, std::memory_order_release);
                    ringtone_ui_on_slot_focused(ri);
                    return;
                }
                if (ev[0] == RT_UI_EV_SEL[ri] || ev[2] == RT_UI_EV_SEL[ri]) {
                    if (ringtone_ui_on_slot_selected(ri)) {
                        g_rt_prefs_dirty.store(true, std::memory_order_release);
                    }
                    rbf_phone_play_click_sound();
                    return;
                }
            }
            for (int li = 0; li < 6; ++li) {
                const uint32_t lh = APP_EVENT_HASH[EV_IMEDIA_LIST_0 + li];
                if (ev[0] == lh || ev[2] == lh) {
                    g_am_list_sel_req.store(li, std::memory_order_release);
                    rbf_phone_play_click_sound();
                    g_in_native_app.store(true);
                    break;
                }
            }
        }
    }
    reinterpret_cast<EvPostFn>(g_slots[2].tramp)(bus, channel, ev);
    if (bus) {
        if (g_pending_exit_ev.exchange(false, std::memory_order_acq_rel)) {
            uint32_t exit_ev[8] = { kEvSelect, 0u, 0x728E4B44u, 0u, 0u, 0u, 0u, 0u };
            reinterpret_cast<EvPostFn>(g_slots[2].tramp)(bus, kChanCellphone, exit_ev);
        }
        if (g_pending_waink_ev.load(std::memory_order_acquire) &&
            g_app_list_cnt.load(std::memory_order_acquire) > 0) {
            if (GetTickCount64() <= g_pending_waink_until.load(std::memory_order_relaxed)) {
                if (g_pending_waink_ev.exchange(false, std::memory_order_acq_rel)) {
                    g_last_waink_post_ms.store(GetTickCount64(), std::memory_order_relaxed);
                    post_waink_launch(bus, g_slots[2].tramp, "UI-thread queued WAiNK launch");
                }
            } else {
                g_pending_waink_ev.store(false, std::memory_order_release);
            }
        }
    }
}

void* __fastcall hk_WkWalk(void* a1, void* a2, void* path_obj, size_t start_idx) {
    if (path_obj) {
        uint64_t hashes_u64 = 0, count_u64 = 0;
        if (safe_rd64(reinterpret_cast<uintptr_t>(path_obj), &hashes_u64) &&
            safe_rd64(reinterpret_cast<uintptr_t>(path_obj) + 8, &count_u64) &&
            hashes_u64 >= 0x10000ULL && hashes_u64 < 0x7FFFFFFFFFFFULL &&
            count_u64 > 0 && count_u64 < 64) {
            const uintptr_t h_base = static_cast<uintptr_t>(hashes_u64);
            const size_t count = static_cast<size_t>(count_u64);
            uint32_t h0 = 0, h1 = 0, h2 = 0;
            if (safe_rd32(h_base, &h0)) {
                if (count > 1) safe_rd32(h_base + 4, &h1);
                if (count > 2) safe_rd32(h_base + 8, &h2);
                if (h0 == 0x9C4247EFu) { // UiSettingsApp
                    static std::atomic<int> uis_hits{0};
                    if (uis_hits.fetch_add(1) < 12 && g_log) {
                        g_log("wp_diag: WK UiSettingsApp cnt=%zu h1=0x%08X h2=0x%08X",
                              count, h1, h2);
                    }
                }
                if (h0 == 0x5AF9E133u && a1) {
                    static std::atomic<bool> logged_home_node{false};
                    if (!logged_home_node.exchange(true) && g_log) {
                        const uintptr_t na = reinterpret_cast<uintptr_t>(a1);
                        uint32_t f4a8 = 0, f4c8 = 0;
                        uint64_t f4b8 = 0, f4c0 = 0;
                        safe_rd32(na + 0x4a8, &f4a8);
                        safe_rd64(na + 0x4b8, &f4b8);
                        safe_rd64(na + 0x4c0, &f4c0);
                        safe_rd32(na + 0x4c8, &f4c8);
                        g_log("rbf_probe: HomeNode a1=%p a2=%p +4a8=0x%08X +4b8=0x%llX +4c0=0x%llX +4c8=0x%08X",
                              a1, a2, f4a8, (unsigned long long)f4b8, (unsigned long long)f4c0, f4c8);
                    }
                }
                for (size_t i = 0; i < count; ++i) {
                    uint32_t h = 0;
                    if (!safe_rd32(h_base + i * 4, &h)) break;
                    if (h == kModelHashes[0] || h == kModelHashes[1] || h == kModelHashes[2] ||
                        h == kModelHashes[3] || h == kModelHashes[4]) {
                        int n = g_wk_hits.fetch_add(1) + 1;
                        if (n <= 2 && g_log) {
                            g_log("rbf_probe: WK MODEL hit #%d cnt=%zu h0=0x%08X h1=0x%08X",
                                  n, count, h0, h1);
                        }
                        break;
                    }
                }
            }
        }
    }
    return reinterpret_cast<WkWalkFn>(g_slots[3].tramp)(a1, a2, path_obj, start_idx);
}

void* find_member_raw(void* par_struct, uint32_t member_hash) {
    using FindHashSlotFn = void*(__fastcall*)(uint32_t, const void*, uint32_t);
    auto find_slot = reinterpret_cast<FindHashSlotFn>(g_game_base + 0x1C3A4B0);
    const auto* st = static_cast<const uint8_t*>(par_struct);
    while (st) {
        uint32_t cap = *reinterpret_cast<const uint32_t*>(st);
        const void* tbl = *reinterpret_cast<const void* const*>(st + 0x10);
        void* hit = find_slot(cap, tbl, member_hash);
        if (hit) return hit;
        if (*reinterpret_cast<const uint8_t*>(st + 0x238) != 0) break;
        st = *reinterpret_cast<const uint8_t* const*>(st + 0x230);
    }
    return nullptr;
}

static void* read_findmember_caller_obj(uintptr_t ret_rva, void* addr_of_ret) {
    if (!addr_of_ret) return nullptr;
    const uintptr_t caller_rsp = reinterpret_cast<uintptr_t>(addr_of_ret) + 8;
    uint64_t obj_u64 = 0;
    if (ret_rva == 0x1541718) {
        if (!safe_rd64(caller_rsp + 0x38, &obj_u64)) return nullptr;
    } else if (ret_rva == 0x100D191) {
        if (!safe_rd64(caller_rsp + 0x50, &obj_u64)) return nullptr;
    } else {
        return nullptr;
    }
    if (obj_u64 < 0x10000ULL || obj_u64 >= 0x7FFFFFFFFFFFULL) return nullptr;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(obj_u64));
}

void* __fastcall hk_FindMember(void* par_struct, uint32_t member_hash) {
    void* res = find_member_raw(par_struct, member_hash);
    if (!res) return nullptr;
    uint64_t member_off = 0;
    if (!safe_rd64(reinterpret_cast<uintptr_t>(res) + 8, &member_off)) return res;

    if (member_hash == kHashHdrInt) {
        static std::atomic<uint64_t> last_hdr_st{0};
        if (last_hdr_st.exchange(reinterpret_cast<uint64_t>(par_struct)) != reinterpret_cast<uint64_t>(par_struct) && g_log) {
            g_log("rbf_probe: FOUND _widgetHeaderText on st=%p off=0x%llX",
                  par_struct, (unsigned long long)member_off);
        }
    }
    if (member_hash == 0x6F050917u) {
        uintptr_t ret_rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_game_base;
        void* obj = read_findmember_caller_obj(ret_rva, _AddressOfReturnAddress());
        uint32_t val = 0;
        if (obj) {
            safe_rd32(reinterpret_cast<uintptr_t>(obj) + 8 + static_cast<uintptr_t>(member_off), &val);
        }
        static std::mutex s_mu;
        static uint32_t s_vals[64];
        static int s_cnt = 0;
        bool log_now = false;
        int snap_cnt = 0;
        uint32_t snap[64];
        {
            std::lock_guard<std::mutex> lk(s_mu);
            if (s_cnt < 64) s_vals[s_cnt++] = val;
            if (s_cnt == 15 || s_cnt == 16 || s_cnt == 31 || s_cnt == 32) {
                log_now = true;
                snap_cnt = s_cnt;
                std::memcpy(snap, s_vals, sizeof(uint32_t) * snap_cnt);
            }
        }
        if (g_log && (val == kIMediaAppId || val == kIHackAppId || ret_rva != 0x1541718)) {
            static std::atomic<int> spec_hits{0};
            if (spec_hits.fetch_add(1) < 6) {
                g_log("rbf_probe: fm _cellphoneAppId SPECIAL ret=0x%llX obj=%p val=0x%08X",
                      (unsigned long long)ret_rva, obj, val);
            }
        }
        if (g_log && log_now) {
            static std::atomic<bool> logged_all_ids{false};
            if (snap_cnt >= 16 && !logged_all_ids.exchange(true)) {
                for (int si = 0; si < snap_cnt; ++si) {
                    g_log("rbf_probe: appId[%02d]=0x%08X", si, snap[si]);
                }
            }
            g_log("rbf_probe: fm _cellphoneAppId batch(%d): [0]=0x%X [-4]=0x%X [-3]=0x%X [-2]=0x%X [-1]=0x%X",
                  snap_cnt,
                  snap[0],
                  snap_cnt >= 4 ? snap[snap_cnt - 4] : 0,
                  snap_cnt >= 3 ? snap[snap_cnt - 3] : 0,
                  snap_cnt >= 2 ? snap[snap_cnt - 2] : 0,
                  snap_cnt >= 1 ? snap[snap_cnt - 1] : 0);
        }
    }
    if (member_hash == kHashAppList) {
        uintptr_t ret_rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_game_base;
        void* obj = read_findmember_caller_obj(ret_rva, _AddressOfReturnAddress());
        uint32_t lcnt = 0;
        if (obj) {
            uint64_t lp = 0;
            if (safe_rd64(reinterpret_cast<uintptr_t>(obj) + 8 + static_cast<uintptr_t>(member_off), &lp) &&
                lp > 0x10000ULL && lp < 0x7FFFFFFFFFFFULL) {
                safe_rd32(static_cast<uintptr_t>(lp) + 0x10, &lcnt);
            }
        }
        static std::atomic<int> al_hits{0};
        int ah = al_hits.fetch_add(1) + 1;
        if (ah <= 1 && g_log) {
            g_log("rbf_probe: fm APP_LIST #%d ret=0x%llX tid=%lu obj=%p cnt=%u",
                  ah, (unsigned long long)ret_rva, GetCurrentThreadId(), obj, lcnt);
        }
    }
    if (member_hash == 0x09421B79u) { // UiSettingsApp._wallpapers
        uintptr_t ret_rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_game_base;
        void* obj = read_findmember_caller_obj(ret_rva, _AddressOfReturnAddress());
        if (obj) {
            g_wp_list_obj.store(reinterpret_cast<uint64_t>(obj), std::memory_order_release);
            g_wp_list_off.store(member_off, std::memory_order_release);
            dump_wp_array_obj(reinterpret_cast<uint64_t>(obj), member_off);
        }
        static std::atomic<bool> logged_wp_st{false};
        if (!logged_wp_st.exchange(true)) {
            if (g_log) g_log("rbf_probe: FOUND UiSettingsApp._wallpapers off=0x%llX",
                             (unsigned long long)member_off);
        }
    }
    if (member_hash == kHashSubInt || member_hash == kHashHintSubRaw || member_hash == kHashHintHdrRaw) {
        uintptr_t ret_rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_game_base;
        void* obj = read_findmember_caller_obj(ret_rva, _AddressOfReturnAddress());
        if (member_hash == kHashSubInt) {
            uint32_t val = 0xDEAD0000u;
            if (obj) {
                safe_rd32(reinterpret_cast<uintptr_t>(obj) + 8 + static_cast<uintptr_t>(member_off), &val);
            }
            static std::atomic<int> sub_hits{0};
            int sh = sub_hits.fetch_add(1) + 1;
            if (g_log && sh <= 1) {
                g_log("rbf_probe: fm SubInt #%d ret=0x%llX st=%p off=0x%llX obj=%p val=0x%X",
                      sh, (unsigned long long)ret_rva, par_struct, (unsigned long long)member_off, obj, val);
            }
        } else if (obj) {
            uint64_t rs = 0;
            static std::atomic<int> raw_hits{0};
            if (safe_rd64(reinterpret_cast<uintptr_t>(obj) + 8 + static_cast<uintptr_t>(member_off), &rs) &&
                rs > 0x10000ULL && rs < 0x7FFFFFFFFFFFULL) {
                int rh = raw_hits.fetch_add(1) + 1;
                if (rh <= 1 && g_log) {
                    uint64_t ty = 0, q1 = 0, q2 = 0, q3 = 0, desc = 0;
                    safe_rd64(static_cast<uintptr_t>(rs), &ty);
                    safe_rd64(static_cast<uintptr_t>(rs) + 8, &q1);
                    safe_rd64(static_cast<uintptr_t>(rs) + 16, &q2);
                    safe_rd64(static_cast<uintptr_t>(rs) + 24, &q3);
                    if (ty > 0x10000ULL && ty < 0x7FFFFFFFFFFFULL) safe_rd64(static_cast<uintptr_t>(ty) + 8, &desc);
                    uint64_t raw_q[3] = {q1, q2, q3};
                    char a[32]{};
                    const auto* b = reinterpret_cast<const uint8_t*>(raw_q);
                    for (int bi = 0; bi < 24; ++bi) a[bi] = (b[bi] >= 32 && b[bi] < 127) ? (char)b[bi] : '.';
                    g_log("rbf_probe: fm RawStr #%d mh=0x%X obj=%p rs=0x%llX ty=0x%llX desc=0x%llX q1=0x%llX q2=0x%llX q3=0x%llX '%s'",
                          rh, member_hash, obj, (unsigned long long)rs, (unsigned long long)ty,
                          (unsigned long long)desc, (unsigned long long)q1,
                          (unsigned long long)q2, (unsigned long long)q3, a);
                }
            }
        }
    }
    if (member_hash == kHashAppList || member_hash == 0x2A26ED08u ||
        member_hash == kHashHintHdrRaw || member_hash == kHashHintSubRaw) {
        uintptr_t ret_rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_game_base;
        void* obj = read_findmember_caller_obj(ret_rva, _AddressOfReturnAddress());
        uint64_t ty = 0;
        if (obj && safe_rd64(reinterpret_cast<uintptr_t>(obj), &ty) && ty > 0x10000ULL && ty < 0x7FFFFFFFFFFFULL) {
            if (member_hash == kHashAppList) {
                g_gobj_ty.store(ty, std::memory_order_release);
                g_goff.store(member_off, std::memory_order_release);
                if (g_gobj.exchange(reinterpret_cast<uint64_t>(obj)) != reinterpret_cast<uint64_t>(obj)) {
                    g_gobj_seq.fetch_add(1, std::memory_order_release);
                    if (g_log) {
                        g_log("rbf_probe: captured APP_LIST obj=%p off=0x%llX ty=0x%llX",
                              obj, (unsigned long long)member_off, (unsigned long long)ty);
                    }
                }
            } else if ((member_hash == kHashHintHdrRaw || member_hash == kHashHintSubRaw) && !g_htype.load()) {
                g_hint_obj.store(reinterpret_cast<uint64_t>(obj));
                g_hstruct.store(reinterpret_cast<uint64_t>(par_struct));
                g_htype.store(ty);
                void* m_hdr = find_member_raw(par_struct, kHashHdrInt);
                void* m_sub = find_member_raw(par_struct, kHashSubInt);
                uint64_t off_hdr = 0, off_sub = 0;
                if (m_hdr) safe_rd64(reinterpret_cast<uintptr_t>(m_hdr) + 8, &off_hdr);
                if (m_sub) safe_rd64(reinterpret_cast<uintptr_t>(m_sub) + 8, &off_sub);
                if (off_sub) g_sub_int_off.store(off_sub);
                if (g_log) g_log("rbf_probe: captured g_htype=0x%llX st=%p (obj=%p) hdrInt=0x%llX subInt=0x%llX",
                                 (unsigned long long)ty, par_struct, obj, (unsigned long long)off_hdr, (unsigned long long)off_sub);
            }
        }
    }
    return res;
}

void write_abs_jmp(uint8_t* dst, const void* target) {
    dst[0] = 0xFF;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    std::memcpy(dst + 6, &target, sizeof(target));
}

bool install_slot(int idx, uintptr_t base, void* hook_fn, const char* name) {
    HookSlot& s = g_slots[idx];
    s.target = reinterpret_cast<uint8_t*>(base + s.rva);
    void* orig_tramp = nullptr;
    if (!adapter::hooks::install_abs_detour(s.target, s.expected, s.len, g_tramp_page + g_tramp_off, hook_fn, s.orig, &orig_tramp)) {
        if (g_log) g_log("rbf_probe: %s prologue/hook failed at 0x%llX", name, (unsigned long long)s.target);
        return false;
    }
    s.tramp = static_cast<uint8_t*>(orig_tramp);
    g_tramp_off += 64;
    s.active = true;
    if (g_log) g_log("rbf_probe: %s hooked @ RVA 0x%llX", name, (unsigned long long)s.rva);
    return true;
}

void uninstall_slot(HookSlot& s) {
    if (!s.active || !s.target) return;
    adapter::hooks::write_code_bytes(s.target, s.orig, s.len);
    s.active = false;
}

} // namespace

static void sync_wp_list_state(bool notify);

PVOID g_veh = nullptr;

LONG CALLBACK rbf_veh(EXCEPTION_POINTERS* ep) {
    if (ep && ep->ExceptionRecord && g_log) {
        DWORD code = ep->ExceptionRecord->ExceptionCode;
        // Note: Vodka intentionally traps & emulates Xbox Scarlett instructions via EXCEPTION_ILLEGAL_INSTRUCTION /
        // EXCEPTION_PRIV_INSTRUCTION in game code — NEVER log those outside iMedia.asi!
        if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR ||
            code == EXCEPTION_STACK_OVERFLOW || code == EXCEPTION_INT_DIVIDE_BY_ZERO ||
            code == EXCEPTION_ILLEGAL_INSTRUCTION) {
            uintptr_t rip = ep->ContextRecord ? static_cast<uintptr_t>(ep->ContextRecord->Rip) : 0;
            static HMODULE s_self_mod = []() {
                HMODULE m = nullptr;
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(&rbf_veh), &m);
                return m;
            }();
            HMODULE hit_mod = nullptr;
            const bool in_self = (rip != 0 && s_self_mod &&
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(rip), &hit_mod) &&
                hit_mod == s_self_mod);
            if (!in_self && code == EXCEPTION_ILLEGAL_INSTRUCTION) {
                return EXCEPTION_CONTINUE_SEARCH;
            }
            if (code == EXCEPTION_ACCESS_VIOLATION && in_self && g_seh_probe_depth > 0) {
                // Intentional __try/__except memory probe inside iMedia.asi: do not spam ViceHook.log
                return EXCEPTION_CONTINUE_SEARCH;
            }
            static std::atomic<int> s_veh_log_cnt{0};
            if (s_veh_log_cnt.fetch_add(1, std::memory_order_relaxed) < 24) {
                const char* mod_tag = in_self ? "imedia" : "game";
                uintptr_t rva = in_self ? (rip - reinterpret_cast<uintptr_t>(s_self_mod))
                                        : ((g_game_base && rip > g_game_base) ? (rip - g_game_base) : 0);
                uintptr_t addr = ep->ExceptionRecord->NumberParameters >= 2
                    ? static_cast<uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1]) : 0;
                g_log("rbf_veh: EXC code=0x%08lX rip=0x%llX (%s+0x%llX) addr=0x%llX rsp=0x%llX tid=%lu",
                      code, (unsigned long long)rip, mod_tag, (unsigned long long)rva,
                      (unsigned long long)addr,
                      ep->ContextRecord ? (unsigned long long)ep->ContextRecord->Rsp : 0ULL,
                      GetCurrentThreadId());
                void* frames[12]{};
                USHORT nfr = RtlCaptureStackBackTrace(0, 12, frames, nullptr);
                for (USHORT fi = 0; fi < nfr; ++fi) {
                    uintptr_t fp = reinterpret_cast<uintptr_t>(frames[fi]);
                    HMODULE fm = nullptr;
                    char mname[MAX_PATH]{};
                    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                           reinterpret_cast<LPCSTR>(fp), &fm) && fm) {
                        GetModuleFileNameA(fm, mname, sizeof(mname));
                        const char* base_nm = std::strrchr(mname, '\\');
                        base_nm = base_nm ? base_nm + 1 : mname;
                        g_log("rbf_veh:   [%u] %s+0x%llX (0x%llX)", fi, base_nm,
                              (unsigned long long)(fp - reinterpret_cast<uintptr_t>(fm)), (unsigned long long)fp);
                    } else {
                        g_log("rbf_veh:   [%u] 0x%llX", fi, (unsigned long long)fp);
                    }
                }
            }
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

bool rbf_phone_install(LogFn log) {
    g_log = log;
    if (g_tramp_page) return true;
    uint8_t* exe = adapter::game_base();
    if (!exe) return false;
    auto base = reinterpret_cast<uintptr_t>(exe);
    g_game_base = base;
    if (!g_veh) g_veh = AddVectoredExceptionHandler(1, rbf_veh);

    g_tramp_page = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!g_tramp_page) return false;
    g_tramp_off = 0;

    bool ok = true;
    ok &= install_slot(0, base, reinterpret_cast<void*>(&hk_FormatMemPath), "FormatMemPath");
    ok &= install_slot(1, base, reinterpret_cast<void*>(&hk_CreateRbfReader), "CreateRbfReader");
    ok &= install_slot(2, base, reinterpret_cast<void*>(&hk_EvPost), "EV_Post");
    ok &= install_slot(3, base, reinterpret_cast<void*>(&hk_WkWalk), "WK_Walk");
    ok &= install_slot(4, base, reinterpret_cast<void*>(&hk_FindMember), "FindMember");
    install_slot(5, base, reinterpret_cast<void*>(&hk_LookupColor), "LookupColor");
    install_slot(6, base, reinterpret_cast<void*>(&hk_AutoscrollAdvance), "AutoscrollAdvance");
    install_slot(7, base, reinterpret_cast<void*>(&hk_AutoscrollApply), "AutoscrollApply");
    install_slot(8, base, reinterpret_cast<void*>(&hk_NavOnInputMessage), "NavOnInputMessage");
    install_slot(9, base, reinterpret_cast<void*>(&hk_AutoscrollSyncMax), "AutoscrollSyncMax");
    install_slot(10, base, reinterpret_cast<void*>(&hk_VisualElemSyncLayout), "VisualElemSyncLayout");
    install_slot(11, base, reinterpret_cast<void*>(&hk_UiTextApplyString), "UiTextApplyString");
    return ok;
}

inline void bstore(void** dst, void* val) {
    *dst = val;
    if (!g_game_base || !val) return;
    uint64_t nursery = *reinterpret_cast<const uint64_t*>(g_game_base + kNurseryBaseRva);
    uint64_t heap    = *reinterpret_cast<const uint64_t*>(g_game_base + kHeapBaseRva);
    uint64_t cards   = *reinterpret_cast<const uint64_t*>(g_game_base + kCardTableRva);
    uint64_t v = reinterpret_cast<uint64_t>(val);
    uint64_t d = reinterpret_cast<uint64_t>(dst);
    if (v >= nursery && v <= nursery + 0x1FFFFFull && d >= heap && d < heap + 0x1000000ull) {
        reinterpret_cast<uint8_t*>(cards)[(d - heap) >> 9] = 1;
    }
}

void dump_bind_mgr(const char* tag);

static void* resolve_typed_handle(uint32_t hdl, uint64_t expected_ty) {
    if (!hdl || !g_game_base) return nullptr;
    auto resolve_hdl = reinterpret_cast<ResolveHandleFn>(g_game_base + kResolveHandleRva);
    void* p = resolve_hdl(hdl);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    if (addr < 0x10000ULL || addr >= 0x00007FFFFFFFFFFFULL || (addr & 7u) != 0) return nullptr;
    if (expected_ty != 0) {
        uint64_t cur_ty = 0;
        if (!safe_rd64(addr, &cur_ty) || cur_ty != expected_ty) return nullptr;
    }
    return p;
}

uint32_t alloc_strong_handle(void* obj) {
    if (!obj || !g_game_base) return 0;
    auto alloc_strong = reinterpret_cast<AllocStrongHandleFn>(g_game_base + kAllocStrongHandleRva);
    uint32_t hdl = 0;
    alloc_strong(&hdl, obj, 0);
    return hdl;
}

void publish_phone_models(void* htype, void* hstruct) {
    static std::atomic<bool> pub_failed{false};
    if (!htype || !hstruct || !g_game_base || g_models_published.load() || pub_failed.load()) return;
    uint32_t type_hash = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(htype) + 0x18);
    if (g_log) g_log("rbf_phone: publish_phone_models enter htype=0x%llX (thash=0x%08X) hstruct=%p",
                     (unsigned long long)htype, type_hash, hstruct);
    auto alloc_obj        = reinterpret_cast<AllocManagedFn>(g_game_base + kAllocManagedRva);
    auto reg_script_model = reinterpret_cast<RegScriptModelFn>(g_game_base + kRegScriptModelRva);
    auto lock_fn          = reinterpret_cast<MutexFn>(g_game_base + kBindLockFnRva);
    auto unlock_fn        = reinterpret_cast<MutexFn>(g_game_base + kBindUnlockFnRva);
    auto resolve_hdl      = reinterpret_cast<ResolveHandleFn>(g_game_base + kResolveHandleRva);
    void* mtx             = reinterpret_cast<void*>(g_game_base + kBindMutexRva);

    for (int i = 0; i < kNumModels; ++i) {
        void* slot = nullptr;
        alloc_obj(&slot, htype);
        if (!slot) {
            pub_failed.store(true);
            if (g_log) g_log("rbf_phone: AllocManagedObject failed for model %d", i);
            return;
        }
        if (i == 0 || i == 2) {
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 0u;   // Value
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 512u; // Max
        }
        if (i == 1) {
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 3u; // PhoneAppUI._widgetHeaderText (detonation_sec 1..10, default 3s)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 0u; // PhoneAppUI._widgetSubheaderText starts 0 (hidden pill until 0x1080 focused)
        }
        if (i == 3) {
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 2u;     // _widgetHeaderText (IMG_CGlyph1 = NOTIFICATION_HEADPHONES; no global Y hotkey)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 0x200u; // _widgetSubheaderText (CARD_CONTROLS)
        }
        if (i == 4) {
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 0u;     // PhoneNav._widgetHeaderText (source_kind)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 0u;     // PhoneNav._widgetSubheaderText (theme_idx)
        }
        if (i == 5) {
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 0u;     // PhoneEqUI._widgetHeaderText (EQ preset)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 0u;     // PhoneEqUI._widgetSubheaderText (reverb)
        }
        if (i == 6) {
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 0u;     // PhoneEqPage._widgetHeaderText (0=Main, 1=EQ)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 63u;    // PhoneEqPage._widgetSubheaderText (setFocus page)
        }
        if (i == 7) { // PhoneIm0
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 0u;     // view_page (0=NowPlaying)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 63u;    // focus_page starts at FOCUS_NONE (63) so 63->0 fires setFocus!
        }
        if (i == 8) { // PhoneIm1
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 1u;     // play_vis (1=Play icon)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 80u;    // vol_val
        }
        if (i == 9) { // PhoneIm2
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 100u;   // vol_max
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 16u;    // amb_r_alpha
        }
        if (i == 10) { // PhoneIm3
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 12u;    // amb_g_alpha
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 14u;    // amb_b_alpha
        }
        if (i == 11) { // PhoneIm4
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 0u;     // act_src_idx
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 0u;     // shuffle_on
        }
        if (i == 12) { // PhoneIm5
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 1u;     // player_vis (1 on View 0/1)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 0u;     // art_mode (0=HeroArt)
        }
        if (i >= 13 && i <= 15) { // PhoneIm6..8
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 0u;
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 0u;
        }
        if (i == 16) { // PhoneIm9 (app_open_alpha starts pre-armed at 2 so Frame 0 fades in smoothly from 2 -> 100)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 2u;
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 0u;
        }
        if (i == 20) { // PhoneHack (phone_blast_type: 0=Heavy, 1=Compact)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 8)    = 0u;
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slot) + 0x18) = 0u;
        }
        uint32_t hdl = alloc_strong_handle(slot);
        void* chk = hdl ? resolve_hdl(hdl) : nullptr;
        if (!hdl || chk != slot) {
            pub_failed.store(true);
            if (g_log) g_log("rbf_phone: alloc_strong_handle mismatch i=%d hdl=0x%08X slot=%p chk=%p", i, hdl, slot, chk);
            return;
        }
        g_model_handles[i] = hdl;
        void* slot_ref = resolve_hdl(hdl);
        lock_fn(mtx);
        reg_script_model(kModelHashes[i], &slot_ref);
        unlock_fn(mtx);
    }
    g_models_published.store(true);
    if (g_log) g_log("rbf_phone: registered %d Phone* via RegScriptModel (hdl0=0x%08X hdl1=0x%08X eq=0x%08X)",
                     kNumModels, g_model_handles[0], g_model_handles[1], g_model_handles[5]);
    dump_bind_mgr("pub_now");
}

void send_field_notice(void* obj, uint32_t /*field_hash*/ = 0) {
    if (!obj || !g_game_base) return;
    auto notice_fn   = reinterpret_cast<FieldNoticeFn>(g_game_base + kFieldNoticeRva);
    auto lock_fn     = reinterpret_cast<MutexFn>(g_game_base + kBindLockFnRva);
    auto unlock_fn   = reinterpret_cast<MutexFn>(g_game_base + kBindUnlockFnRva);
    void* mtx = reinterpret_cast<void*>(g_game_base + kBindMutexRva);
    lock_fn(mtx);
    notice_fn(obj);
    unlock_fn(mtx);
}

void dump_bind_mgr(const char* tag) {
    if (!g_game_base || !g_log) return;
    auto get_ctx = reinterpret_cast<GetBindCtxFn>(g_game_base + kGetBindCtxRva);
    auto swiss   = reinterpret_cast<SwissLookupFn>(g_game_base + kSwissLookupRva);
    uint8_t* ctx = static_cast<uint8_t*>(get_ctx());
    int found_ctx = 0;
    int ctx_cap = 0, ctx_cnt = 0;
    if (ctx) {
        ctx_cap = *reinterpret_cast<const int*>(ctx + 0x18);
        ctx_cnt = *reinterpret_cast<const int*>(ctx + 0x1c);
        void* buckets = *reinterpret_cast<void* const*>(ctx + 0x20);
        if (buckets && ctx_cap > 0) {
            for (int k = 0; k < kNumModels; ++k) {
                if (swiss(ctx_cap, buckets, kModelHashes[k]) != -1) found_ctx |= (1 << k);
            }
        }
    }
    g_log("rbf_ctx(%s): ctx=%p cap=%d cnt=%d phone_mask=0x%02X", tag, ctx, ctx_cap, ctx_cnt, found_ctx);
}

    struct FakeFwText {
        uint64_t vtbl;
        uint32_t ref;
        uint32_t pad;
        char buf[768];
    };
    struct RawBox {
        void* obj;
        int32_t hdl;
        int32_t pad;
    };
    constexpr int kNumImRawStrings = 18; // 9 PhoneIm models * 2 raw text fields each
    constexpr int kNumWpRawStrings = 6;  // 3 PhoneWp models * 2 raw text fields each
    constexpr int kNumRtRawStrings = 20; // 10 PhoneRt models * 2 raw text fields each
    constexpr int kNumRawSlots = 22 + kNumImRawStrings * 2 + kNumWpRawStrings * 2 + kNumRtRawStrings * 2; // 110 total
    static FakeFwText s_fw_appname{0, 0x7FFFu, 0, "iMedia"};     // 0
    static FakeFwText s_fw_card_hdr{0, 0x7FFFu, 0, " "};       // 1 (replaced by colored source text)
    static FakeFwText s_fw_card_art[2]{{0, 0x7FFFu, 0, "\xC2\xA0"}, {0, 0x7FFFu, 0, "\xC2\xA0"}}; // 2..3
    static FakeFwText s_fw_card_sub[2]{{0, 0x7FFFu, 0, "\xC2\xA0"}, {0, 0x7FFFu, 0, "\xC2\xA0"}}; // 4..5
    static FakeFwText s_fw_app_src[2]{{0, 0x7FFFu, 0, "Local Music"}, {0, 0x7FFFu, 0, "Local Music"}}; // 6..7
    static FakeFwText s_fw_app_song[2]{{0, 0x7FFFu, 0, "Not Playing"}, {0, 0x7FFFu, 0, "Not Playing"}}; // 8..9
    static FakeFwText s_fw_app_artist[2]{{0, 0x7FFFu, 0, " "}, {0, 0x7FFFu, 0, " "}}; // 10..11
    static FakeFwText s_fw_app_info[2]{{0, 0x7FFFu, 0, " "}, {0, 0x7FFFu, 0, " "}}; // 12..13
    static FakeFwText s_fw_app_upnext[2]{{0, 0x7FFFu, 0, " "}, {0, 0x7FFFu, 0, " "}}; // 14..15
    static FakeFwText s_fw_eq_active[2]{{0, 0x7FFFu, 0, "Flat"}, {0, 0x7FFFu, 0, "Flat"}}; // 16..17
    static FakeFwText s_fw_eq_reverb[2]{{0, 0x7FFFu, 0, "<  Auto (Room)  >"}, {0, 0x7FFFu, 0, "<  Auto (Room)  >"}}; // 18..19
    static FakeFwText s_fw_eq_row[2]{{0, 0x7FFFu, 0, "Flat  >"}, {0, 0x7FFFu, 0, "Flat  >"}}; // 20..21
    static FakeFwText s_fw_im_raw[kNumImRawStrings][2]; // 22..57
    static FakeFwText s_fw_wp_raw[kNumWpRawStrings][2]; // 58..69
    static FakeFwText s_fw_rt_raw[kNumRtRawStrings][2]; // 70..93
    static uint32_t s_raw_hdl[kNumRawSlots]{};
    static uint64_t s_raw_ty = 0;

    static void* ensure_raw_slot(int slot, FakeFwText* ft, bool allow_alloc = true) {
        if (!g_game_base || slot < 0 || slot >= kNumRawSlots) return nullptr;
        if (s_raw_hdl[slot]) {
            void* p = resolve_typed_handle(s_raw_hdl[slot], s_raw_ty);
            if (p) return p;
            s_raw_hdl[slot] = 0;
        }
        if (!allow_alloc) return nullptr;
        ft->vtbl = g_game_base + 0x65018D0;
        ft->ref = 0x7FFFu;
        if (*reinterpret_cast<const uint64_t*>(g_game_base + 0x8FDC8F8 + 0x98) == 0) {
            return nullptr;
        }
        RawBox rb{};
        reinterpret_cast<void(__fastcall*)(RawBox*)>(g_game_base + 0x5EEF1C0)(&rb);
        if (!rb.obj || (reinterpret_cast<uintptr_t>(rb.obj) & 7u) != 0) return nullptr;
        if (s_raw_ty == 0) {
            uint64_t rty = 0;
            if (safe_rd64(reinterpret_cast<uintptr_t>(rb.obj), &rty) &&
                rty >= 0x10000ULL && rty < 0x00007FFFFFFFFFFFULL) s_raw_ty = rty;
        }
        *reinterpret_cast<void**>(static_cast<uint8_t*>(rb.obj) + 0x18) = ft;
        s_raw_hdl[slot] = alloc_strong_handle(rb.obj);
        if (rb.hdl != -1) {
            reinterpret_cast<void(__fastcall*)(int32_t)>(g_game_base + 0x5171EF0)(rb.hdl);
        }
        return resolve_typed_handle(s_raw_hdl[slot], s_raw_ty);
    }

    bool apply_app_focus_sync(int fv) {
        if (!g_game_base || !g_models_published.load() || !g_model_handles[1]) return false;
        if (fv == 3) {
            std::snprintf(s_fw_appname.buf, sizeof(s_fw_appname.buf), "%s", "iHack");
        } else if (fv == 1) {
            std::snprintf(s_fw_appname.buf, sizeof(s_fw_appname.buf), "%s", "iMedia");
        }
        void* ra = ensure_raw_slot(0, &s_fw_appname, false);
        void* m1 = resolve_typed_handle(g_model_handles[1], g_htype.load());
        if (!m1) return false;
        uint64_t sub_off = g_sub_int_off.load();
        void* field_ptr = static_cast<uint8_t*>(m1) + 8 + sub_off;
        int32_t v = (fv == 3) ? 3 : (fv ? 1 : 0);
        *reinterpret_cast<int32_t*>(field_ptr) = v;
        if (ra) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m1) + 0x20), ra);
        using LockFn = void(__fastcall*)(void*);
        using SetIntNotifyFn = void(__fastcall*)(uint32_t, void*);
        void* mtx = reinterpret_cast<void*>(g_game_base + kBindMutexRva);
        reinterpret_cast<LockFn>(g_game_base + kBindLockFnRva)(mtx);
        reinterpret_cast<SetIntNotifyFn>(g_game_base + 0x44D1200)(kModelHashes[1], field_ptr);
        if (ra) reinterpret_cast<SetIntNotifyFn>(g_game_base + 0x44D1200)(kModelHashes[1], static_cast<uint8_t*>(m1) + 0x20);
        reinterpret_cast<LockFn>(g_game_base + kBindUnlockFnRva)(mtx);
        if (g_log) {
            static bool once = false;
            if (!once) {
                once = true;
                auto get_ctx = reinterpret_cast<GetBindCtxFn>(g_game_base + kGetBindCtxRva);
                uint8_t* bm = static_cast<uint8_t*>(get_ctx());
                if (bm) g_log("rbf_phone: BindMgr=%p +BE8=%llX +63D0=%u",
                              bm, *reinterpret_cast<const uint64_t*>(bm + 0xBE8), bm[0x63D0]);
            }
            g_log("rbf_phone: focus -> %d (fv=%d m1=%p model=0x%08X)", v, fv, m1, kModelHashes[1]);
        }
        return true;
    }

void rbf_phone_tick(const PhoneCardState* card, PhoneCardActions* actions_out) {
    if (actions_out) {
        actions_out->prev_pressed = g_card_prev_req.exchange(false);
        actions_out->playpause_pressed = g_card_play_req.exchange(false);
        actions_out->next_pressed = g_card_next_req.exchange(false);
        actions_out->open_pressed = g_card_open_req.exchange(false);
        actions_out->open_hub_pressed = g_hub_open_req.exchange(false);
        actions_out->open_ihack_pressed = g_ihack_open_req.exchange(false);
        actions_out->source_pressed = g_app_source_req.exchange(false);
        actions_out->source_selected = g_app_source_sel_req.exchange(-1);
        actions_out->shuffle_pressed = g_app_shuffle_req.exchange(false);
        actions_out->voldn_pressed = g_app_voldn_req.exchange(false);
        actions_out->volup_pressed = g_app_volup_req.exchange(false);
        actions_out->paste_pressed = g_app_paste_req.exchange(false);
        actions_out->am_back_pressed = g_am_back_req.exchange(false);
        actions_out->am_toggle_lyrics_pressed = g_am_toggle_lyrics_req.exchange(false);
        actions_out->am_open_sources_pressed = g_am_open_sources_req.exchange(false);
        actions_out->am_open_queue_pressed = g_am_open_queue_req.exchange(false);
        actions_out->am_open_more_pressed = g_am_open_more_req.exchange(false);
        actions_out->am_open_artist_pressed = g_am_open_artist_req.exchange(false);
        actions_out->am_vol_mute_pressed = g_am_vol_mute_req.exchange(false);
        actions_out->am_lyr_seek_pressed = g_am_lyr_seek_req.exchange(false);
        actions_out->am_hub_selected = g_am_hub_sel_req.exchange(-1);
        actions_out->am_list_selected = g_am_list_sel_req.exchange(-1);
        actions_out->am_page_step = g_am_page_step_req.exchange(0);
        actions_out->am_vol_adj_step = g_am_vol_adj_req.exchange(0);
        actions_out->am_scrub_adj_step = g_am_scrub_adj_req.exchange(0);
        actions_out->am_lyr_adj_step = g_am_lyr_adj_req.exchange(0);
        actions_out->toggle_widget_pressed = g_set_widget_req.exchange(false);
        actions_out->cycle_theme_pressed = g_set_theme_req.exchange(false);
        actions_out->cycle_timer_pressed = g_set_timer_req.exchange(false);
        actions_out->cycle_blast_pressed = g_set_blast_req.exchange(false);
        actions_out->toggle_virus_pressed = g_set_virus_req.exchange(false);
        actions_out->toggle_landscape_pressed = g_set_land_req.exchange(false);
        actions_out->eq_preset_selected = g_eq_preset_req.exchange(-1);
        actions_out->eq_reverb_next_pressed = g_eq_rev_next_req.exchange(false);
        if (actions_out->open_hub_pressed || actions_out->open_pressed) {
            g_in_native_app.store(true);
            g_widget_focused.store(false);
        }
        if (!card) {
            g_widget_focused.store(false);
            g_in_native_app.store(false);
        }
        actions_out->widget_focused = card ? g_widget_focused.load() : false;
        actions_out->in_native_app = card ? g_in_native_app.load() : false;
    }
    if (!g_game_base) return;
    if (card) g_cur_theme_idx.store(card->theme_idx % 6u, std::memory_order_relaxed);
    // Native Custom Wallpaper Page models (PhoneWp0 .. PhoneWp2) + live 128x128 BC7 GPU portrait card thumbnails.
    // Run BEFORE PhoneEqPage so all 6 card positions, thumbnails, and focus pulses are ready on frame 0 when opening Wallpaper!
    if (card && g_models_published.load() &&
        g_model_handles[17] && g_model_handles[18] && g_model_handles[19]) {
        static uint32_t s_wp_hdl0 = 0;
        static uint32_t s_last_wp_ints[6]{};
        static std::string s_last_wp_strs[kNumWpRawStrings];
        static int s_wp_str_flip[kNumWpRawStrings]{};
        if (s_wp_hdl0 != g_model_handles[17]) {
            s_wp_hdl0 = g_model_handles[17];
            for (uint32_t& iv : s_last_wp_ints) iv = 0xFFFFFFFFu;
            for (std::string& sv : s_last_wp_strs) sv = "\x01";
        }
        const bool wp_open_now = g_wp_page_open.load(std::memory_order_acquire);
        const bool in_set_now  = g_in_settings_app.load(std::memory_order_acquire) || wp_open_now;
        if (in_set_now || s_last_wp_ints[0] == 0xFFFFFFFFu) {
            WpNativeCatalogItem all_items[160]{};
            char active_key[96]{};
            uint32_t cat_seq = 0;
            const uint32_t total_all = custom_logo_query_wp_catalog(
                all_items, 160, active_key, sizeof(active_key), &cat_seq);

            // Group all items into 3 separated inline sections down one continuous scrolling page:
            //   Section 0: Custom Wallpapers (kind == 0 || kind == 2)
            //   Section 1: Shared Gallery    (kind == 1)
            //   Section 2: Stock Wallpapers  (kind == 3)
            std::vector<uint32_t> sec_items[3];
            for (uint32_t i = 0; i < total_all; ++i) {
                const uint8_t k = all_items[i].kind;
                if (k == 0u || k == 2u) sec_items[0].push_back(i);
                else if (k == 1u)       sec_items[1].push_back(i);
                else                    sec_items[2].push_back(i);
            }

            struct WpVirtRow {
                int   item_idx[2]{-1, -1};
                int   count = 0;
                int   sec_id = 0;
                bool  first_of_sec = false;
                float doc_y = 0.0f;
                float sec_hdr_y = 0.0f;
            };
            constexpr float kViewH   = 1304.0f; // y = 96 .. 1400 inside 864 x 1536 phone screen
            constexpr float kCardH   = 628.0f;
            constexpr float kRowGap  = 20.0f;
            constexpr float kSecGap  = 34.0f;
            constexpr float kSecHdrH = 68.0f;
            constexpr float kCardX[2] = {26.0f, 438.0f};
            static constexpr const char* kSecTitles[3] = {
                "Custom Wallpapers", "Shared Gallery", "Stock Wallpapers"
            };

            std::vector<WpVirtRow> rows;
            rows.reserve((total_all / 2u) + 4u);
            bool sec_vis[3]{false, false, false};
            float sec_doc_y[3]{-3400.0f, -3400.0f, -3400.0f};
            std::string sec_hdr_strs[3] = {" ", " ", " "};
            int n_nonempty_secs = 0;

            float cur_doc_y = 4.0f;
            for (int s = 0; s < 3; ++s) {
                if (sec_items[s].empty()) continue;
                if (n_nonempty_secs > 0) cur_doc_y += kSecGap;
                ++n_nonempty_secs;
                sec_vis[s] = true;
                sec_doc_y[s] = cur_doc_y;
                char sh_buf[96];
                std::snprintf(sh_buf, sizeof(sh_buf), "%s   (%zu)", kSecTitles[s], sec_items[s].size());
                sec_hdr_strs[s] = sh_buf;
                cur_doc_y += kSecHdrH;

                for (size_t k = 0; k < sec_items[s].size(); k += 2) {
                    WpVirtRow vr{};
                    vr.item_idx[0] = static_cast<int>(sec_items[s][k]);
                    vr.item_idx[1] = (k + 1 < sec_items[s].size()) ? static_cast<int>(sec_items[s][k + 1]) : -1;
                    vr.count = (vr.item_idx[1] >= 0) ? 2 : 1;
                    vr.sec_id = s;
                    vr.first_of_sec = (k == 0);
                    vr.doc_y = cur_doc_y;
                    vr.sec_hdr_y = sec_doc_y[s];
                    rows.push_back(vr);
                    cur_doc_y += kCardH + kRowGap;
                }
            }
            const float doc_total_h = std::max(kViewH, cur_doc_y + 12.0f);
            const float max_scroll_y = std::max(0.0f, doc_total_h - kViewH);
            const int num_rows = static_cast<int>(rows.size());
            g_wp_num_virt_rows.store(std::max(1, num_rows), std::memory_order_release);

            static float s_target_scroll_y = 0.0f;
            static int   s_prev_sel_row = -1;
            static uint32_t s_wp_snap_gen = 1;

            int sel_row = std::clamp(g_wp_sel_row.load(std::memory_order_acquire), 0, std::max(0, num_rows - 1));
            int sel_col = std::clamp(g_wp_sel_col.load(std::memory_order_acquire), 0, 1);

            if (wp_open_now && g_wp_open_snap_active.exchange(false, std::memory_order_acq_rel)) {
                sel_row = 0;
                sel_col = 0;
                if (active_key[0]) {
                    for (int r = 0; r < num_rows; ++r) {
                        for (int c = 0; c < rows[r].count; ++c) {
                            if (_stricmp(all_items[rows[r].item_idx[c]].key, active_key) == 0) {
                                sel_row = r;
                                sel_col = c;
                                r = num_rows;
                                break;
                            }
                        }
                    }
                }
                g_wp_sel_row.store(sel_row, std::memory_order_release);
                g_wp_sel_col.store(sel_col, std::memory_order_release);
                if (num_rows > 0) {
                    if (sel_row == 0) {
                        s_target_scroll_y = 0.0f;
                    } else {
                        const float top_anchor = rows[sel_row].first_of_sec
                            ? std::max(0.0f, rows[sel_row].sec_hdr_y - 8.0f)
                            : std::max(0.0f, rows[sel_row].doc_y - 24.0f);
                        s_target_scroll_y = std::clamp(top_anchor, 0.0f, max_scroll_y);
                    }
                } else {
                    s_target_scroll_y = 0.0f;
                }
                s_prev_sel_row = sel_row;
                ++s_wp_snap_gen;
                g_wp_live_scroll_y.store(s_target_scroll_y, std::memory_order_release);
                g_wp_focus_card0_pulse.fetch_add(1, std::memory_order_acq_rel);
            } else {
                if (sel_row != g_wp_sel_row.load(std::memory_order_relaxed)) {
                    g_wp_sel_row.store(sel_row, std::memory_order_release);
                }
                if (num_rows > 0) {
                    if (sel_row != s_prev_sel_row) {
                        const float focus_top = rows[sel_row].first_of_sec
                            ? std::max(0.0f, rows[sel_row].sec_hdr_y - 8.0f)
                            : std::max(0.0f, rows[sel_row].doc_y - 18.0f);
                        const float focus_bot = rows[sel_row].doc_y + kCardH + 18.0f;
                        if (sel_row == 0) {
                            s_target_scroll_y = 0.0f;
                        } else if (focus_top < s_target_scroll_y) {
                            s_target_scroll_y = focus_top;
                        } else if (focus_bot > s_target_scroll_y + kViewH) {
                            s_target_scroll_y = focus_bot - kViewH;
                        }
                        s_prev_sel_row = sel_row;
                    }
                    s_target_scroll_y = std::clamp(s_target_scroll_y, 0.0f, max_scroll_y);
                } else {
                    s_target_scroll_y = 0.0f;
                }
            }

            const int eff_col = (num_rows > 0 && rows[sel_row].count > 1) ? sel_col : 0;

            // Process Apply (A) or Delete (X) requests against the currently highlighted item!
            if (g_wp_apply_req.exchange(false, std::memory_order_acq_rel)) {
                if (wp_open_now && num_rows > 0) {
                    const int pick_idx = rows[sel_row].item_idx[eff_col];
                    if (pick_idx >= 0 && pick_idx < static_cast<int>(total_all)) {
                        const auto& picked = all_items[pick_idx];
                        const bool ok = custom_logo_set_gallery_wallpaper(picked.key);
                        g_wp_last_apply_ms.store(GetTickCount64(), std::memory_order_relaxed);
                        if (ok) {
                            std::snprintf(active_key, sizeof(active_key), "%s", picked.key);
                        }
                        if (g_log) {
                            g_log("rbf_phone: applied & saved wallpaper key='%s' label='%s' ok=%d",
                                  picked.key, picked.label, ok ? 1 : 0);
                        }
                    }
                }
            }
            if (g_wp_delete_req.exchange(false, std::memory_order_acq_rel)) {
                if (wp_open_now && num_rows > 0) {
                    const int pick_idx = rows[sel_row].item_idx[eff_col];
                    if (pick_idx >= 0 && pick_idx < static_cast<int>(total_all)) {
                        const auto& target = all_items[pick_idx];
                        if (target.deletable && custom_logo_delete_wallpaper(target.key)) {
                            rbf_phone_play_click_sound();
                        }
                    }
                }
            }

            // Determine the 3 visible virtual rows around live_scroll_y and map each row r to physical slot pair (r % 3) * 2
            const float live_scroll_y = wp_open_now
                ? std::clamp(g_wp_live_scroll_y.load(std::memory_order_acquire), 0.0f, max_scroll_y)
                : s_target_scroll_y;
            int first_vis_row = 0;
            for (int r = 0; r < num_rows; ++r) {
                if (rows[r].doc_y + kCardH > live_scroll_y - 4.0f) {
                    first_vis_row = r;
                    break;
                }
                first_vis_row = r;
            }
            first_vis_row = std::clamp(first_vis_row, 0, std::max(0, num_rows - 3));

            const char* card_keys[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
            uint32_t card_state[6]   = {0u, 0u, 0u, 0u, 0u, 0u};
            WpScrollAnimShared next_anim{};
            next_anim.wp_open = wp_open_now;
            next_anim.snap_gen = s_wp_snap_gen;
            next_anim.target_scroll_y = s_target_scroll_y;
            next_anim.max_scroll_y = max_scroll_y;
            for (int s = 0; s < 3; ++s) {
                next_anim.sec_vis[s] = wp_open_now && sec_vis[s];
                next_anim.sec_doc_y[s] = sec_doc_y[s];
            }

            for (int r = first_vis_row; r < num_rows && r < first_vis_row + 3; ++r) {
                const int phys_r = r % 3;
                for (int c = 0; c < rows[r].count; ++c) {
                    const int slot = phys_r * 2 + c;
                    const auto& it = all_items[rows[r].item_idx[c]];
                    card_keys[slot] = it.key;
                    next_anim.slot_vis[slot] = wp_open_now;
                    next_anim.slot_x[slot] = kCardX[c];
                    next_anim.slot_doc_y[slot] = rows[r].doc_y;
                    if (wp_open_now) {
                        const bool is_foc = (r == sel_row && c == eff_col);
                        const bool is_act = (active_key[0] && _stricmp(it.key, active_key) == 0);
                        card_state[slot] = (is_foc && is_act) ? 4u : (is_act ? 3u : (is_foc ? 2u : 1u));
                    }
                }
            }
            {
                std::lock_guard<std::mutex> alk(g_wp_anim_mu);
                g_wp_anim_shared = next_anim;
            }
            if (in_set_now) {
                // Pre-upload all 6 visible portrait cards even while on Main Settings so opening Wallpaper has 0ms pop-in!
                custom_logo_push_wp_page_thumbs(card_keys, cat_seq);
            }

            std::string active_lbl = "Cyan Circles";
            for (uint32_t i = 0; i < total_all; ++i) {
                if (active_key[0] && _stricmp(all_items[i].key, active_key) == 0) {
                    active_lbl = all_items[i].label;
                    break;
                }
            }
            const std::string row_val_str = active_lbl + "  >";

            std::string sel_title_str;
            std::string footer_hint_str;
            if (num_rows <= 0) {
                sel_title_str = "No Wallpapers Found";
                footer_hint_str = "B: Back";
            } else {
                const auto& sel_it = all_items[rows[sel_row].item_idx[eff_col]];
                const bool is_act = (active_key[0] && _stricmp(sel_it.key, active_key) == 0);
                sel_title_str = is_act ? (std::string(sel_it.label) + "   [Active]") : std::string(sel_it.label);
                footer_hint_str = sel_it.deletable
                    ? "A: Apply Wallpaper   |   X: Delete   |   B: Back"
                    : "A: Apply Wallpaper   |   B: Back";
            }

            const uint32_t want_wp_ints[6] = {
                card_state[0],
                card_state[1],
                card_state[2],
                card_state[3],
                card_state[4],
                card_state[5],
            };
            const char* want_wp_strs[kNumWpRawStrings] = {
                sec_hdr_strs[0].c_str(),
                sel_title_str.c_str(),
                footer_hint_str.c_str(),
                sec_hdr_strs[1].c_str(),
                row_val_str.c_str(),
                sec_hdr_strs[2].c_str(),
            };

            bool any_wp_ch = false;
            for (int k = 0; !any_wp_ch && k < 6; ++k) {
                if (s_last_wp_ints[k] != want_wp_ints[k]) any_wp_ch = true;
            }
            for (int s = 0; !any_wp_ch && s < kNumWpRawStrings; ++s) {
                if (s_last_wp_strs[s] != want_wp_strs[s]) any_wp_ch = true;
            }
            if (any_wp_ch) {
                const uint64_t exp_ty = g_htype.load();
                void* mwp[3] = {
                    resolve_typed_handle(g_model_handles[17], exp_ty),
                    resolve_typed_handle(g_model_handles[18], exp_ty),
                    resolve_typed_handle(g_model_handles[19], exp_ty),
                };
                if (mwp[0] && mwp[1] && mwp[2]) {
                    void* next_wp_ptrs[kNumWpRawStrings]{};
                    for (int s = 0; s < kNumWpRawStrings; ++s) {
                        if (s_last_wp_strs[s] != want_wp_strs[s]) {
                            s_wp_str_flip[s] ^= 1;
                            FakeFwText& ft = s_fw_wp_raw[s][s_wp_str_flip[s]];
                            std::snprintf(ft.buf, sizeof(ft.buf), "%s", want_wp_strs[s]);
                            next_wp_ptrs[s] = ensure_raw_slot(58 + s * 2 + s_wp_str_flip[s], &ft);
                            if (next_wp_ptrs[s]) s_last_wp_strs[s] = want_wp_strs[s];
                        }
                    }
                    using LockFn = void(__fastcall*)(void*);
                    using SetIntNotifyFn = void(__fastcall*)(uint32_t, void*);
                    void* mtx = reinterpret_cast<void*>(g_game_base + kBindMutexRva);
                    auto notify_fld = reinterpret_cast<SetIntNotifyFn>(g_game_base + 0x44D1200);
                    reinterpret_cast<LockFn>(g_game_base + kBindLockFnRva)(mtx);
                    for (int s = 0; s < kNumWpRawStrings; ++s) {
                        if (!next_wp_ptrs[s]) continue;
                        const int mi = s / 2;
                        const uint32_t off = (s & 1) ? 0x20u : 0x10u;
                        void* fptr = static_cast<uint8_t*>(mwp[mi]) + off;
                        bstore(reinterpret_cast<void**>(fptr), next_wp_ptrs[s]);
                        notify_fld(kModelHashes[17 + mi], fptr);
                    }
                    for (int k = 0; k < 6; ++k) {
                        if (s_last_wp_ints[k] != want_wp_ints[k]) {
                            s_last_wp_ints[k] = want_wp_ints[k];
                            const int mi = k / 2;
                            const uint32_t off = (k & 1) ? 0x18u : 0x08u;
                            void* fptr = static_cast<uint8_t*>(mwp[mi]) + off;
                            *reinterpret_cast<uint32_t*>(fptr) = want_wp_ints[k];
                            notify_fld(kModelHashes[17 + mi], fptr);
                        }
                    }
                    reinterpret_cast<LockFn>(g_game_base + kBindUnlockFnRva)(mtx);
                }
            }
        }
    }

    // iHack Settings model (PhoneHack): cellphone detonation blast type (0=Heavy, 1=Compact).
    if (card && g_models_published.load() && g_model_handles[20]) {
        static uint32_t s_last_blast = 0xFFFFFFFFu;
        static uint32_t s_hack_hdl = 0;
        if (s_hack_hdl != g_model_handles[20]) {
            s_hack_hdl = g_model_handles[20];
            s_last_blast = 0xFFFFFFFFu;
        }
        const uint32_t want_blast = card->phone_blast_type & 1u;
        if (want_blast != s_last_blast) {
            void* m20 = resolve_typed_handle(g_model_handles[20], g_htype.load());
            if (m20) {
                using LockFn = void(__fastcall*)(void*);
                using SetIntNotifyFn = void(__fastcall*)(uint32_t, void*);
                void* mtx = reinterpret_cast<void*>(g_game_base + kBindMutexRva);
                auto notify_fld = reinterpret_cast<SetIntNotifyFn>(g_game_base + 0x44D1200);
                reinterpret_cast<LockFn>(g_game_base + kBindLockFnRva)(mtx);
                *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m20) + 0x08) = want_blast;
                notify_fld(kModelHashes[20], static_cast<uint8_t*>(m20) + 0x08);
                reinterpret_cast<LockFn>(g_game_base + kBindUnlockFnRva)(mtx);
                s_last_blast = want_blast;
            }
        }
    }

    // Equalizer models (PhoneEqUI + PhoneEqPage): active preset, reverb, raw text labels, and page switch + setFocus pulse.
    if (card && g_models_published.load() && g_model_handles[5] && g_model_handles[6]) {
        static uint32_t s_last_eq = 0xFFFFFFFFu, s_last_rev = 0xFFFFFFFFu, s_last_page = 0xFFFFFFFFu;
        static uint32_t s_eq_hdl = 0;
        static int s_act_flip = 0, s_rev_flip = 0, s_row_flip = 0;
        static ULONGLONG s_deferred_focus_at_ms = 0;
        static uint32_t s_deferred_focus_page = 63u;
        if (s_eq_hdl != g_model_handles[5]) {
            s_eq_hdl = g_model_handles[5];
            s_last_eq = s_last_rev = s_last_page = 0xFFFFFFFFu;
            s_deferred_focus_at_ms = 0;
        }
        const ULONGLONG eq_now_ms = GetTickCount64();
        const uint32_t want_eq = card->eq_preset < EQ_UI_NUM_PRESETS ? card->eq_preset : 0u;
        const uint32_t want_rev = card->eq_reverb < EQ_UI_NUM_REVERBS ? card->eq_reverb : 0u;
        const uint32_t want_page = g_eq_screen_open.load(std::memory_order_acquire) ? 1u
                                 : g_wp_page_open.load(std::memory_order_acquire)   ? 2u
                                 : g_rt_screen_open.load(std::memory_order_acquire) ? 3u : 0u;
        static uint32_t s_seen_wp_foc0_pulse = 0;
        const uint32_t cur_wp_foc0 = g_wp_focus_card0_pulse.load(std::memory_order_acquire);
        const bool pulse_wp_card0 = (want_page == 2u && cur_wp_foc0 != s_seen_wp_foc0_pulse);
        const bool fire_deferred_focus = (s_deferred_focus_at_ms != 0 && eq_now_ms >= s_deferred_focus_at_ms);
        if (want_eq != s_last_eq || want_rev != s_last_rev || want_page != s_last_page || fire_deferred_focus || pulse_wp_card0) {
            void* m5 = resolve_typed_handle(g_model_handles[5], g_htype.load());
            void* m6 = resolve_typed_handle(g_model_handles[6], g_htype.load());
            if (m5 && m6) {
                void* p_act_txt = nullptr;
                void* p_row_txt = nullptr;
                void* p_rev_txt = nullptr;
                if (want_eq != s_last_eq) {
                    s_act_flip ^= 1;
                    std::snprintf(s_fw_eq_active[s_act_flip].buf, sizeof(s_fw_eq_active[0].buf), "%s", EQ_UI_PRESET_NAMES[want_eq]);
                    p_act_txt = ensure_raw_slot(16 + s_act_flip, &s_fw_eq_active[s_act_flip]);
                    s_row_flip ^= 1;
                    std::snprintf(s_fw_eq_row[s_row_flip].buf, sizeof(s_fw_eq_row[0].buf), "%s  >", EQ_UI_PRESET_NAMES[want_eq]);
                    p_row_txt = ensure_raw_slot(20 + s_row_flip, &s_fw_eq_row[s_row_flip]);
                }
                if (want_rev != s_last_rev) {
                    s_rev_flip ^= 1;
                    std::snprintf(s_fw_eq_reverb[s_rev_flip].buf, sizeof(s_fw_eq_reverb[0].buf), "<  %s  >", EQ_UI_REVERB_NAMES[want_rev]);
                    p_rev_txt = ensure_raw_slot(18 + s_rev_flip, &s_fw_eq_reverb[s_rev_flip]);
                }
                const bool page_transition = (s_last_page != 0xFFFFFFFFu && want_page != s_last_page);
                uint32_t focus_val = want_page;
                if (want_page == 2u) {
                    focus_val = 2u; // BTN_WpCanvas in PAN_WpNavWrap ({2: 0})
                } else if (want_page == 3u) {
                    focus_val = 5u; // ROW_RtMode in SP_RtOptions ({5: 0})
                } else if (want_page == 0u && g_back_from_wp_page.exchange(false, std::memory_order_acq_rel)) {
                    focus_val = 3u; // Key "3" in FRAG_BIND_MAIN_SETFOCUS_TRIPLE restores focus onto the Wallpaper row!
                } else if (want_page == 0u && g_back_from_rt_page.exchange(false, std::memory_order_acq_rel)) {
                    focus_val = 4u; // Key "4" in FRAG_BIND_MAIN_SETFOCUS_TRIPLE restores focus onto the Ringtone row!
                }
                using LockFn = void(__fastcall*)(void*);
                using SetIntNotifyFn = void(__fastcall*)(uint32_t, void*);
                void* mtx = reinterpret_cast<void*>(g_game_base + kBindMutexRva);
                auto notify_fld = reinterpret_cast<SetIntNotifyFn>(g_game_base + 0x44D1200);
                reinterpret_cast<LockFn>(g_game_base + kBindLockFnRva)(mtx);
                if (want_eq != s_last_eq) {
                    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m5) + 0x08) = want_eq;
                    notify_fld(kModelHashes[5], static_cast<uint8_t*>(m5) + 0x08);
                    if (p_act_txt) {
                        bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m5) + 0x10), p_act_txt);
                        notify_fld(kModelHashes[5], static_cast<uint8_t*>(m5) + 0x10);
                    }
                    if (p_row_txt) {
                        bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m6) + 0x10), p_row_txt);
                        notify_fld(kModelHashes[6], static_cast<uint8_t*>(m6) + 0x10);
                    }
                }
                if (want_rev != s_last_rev) {
                    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m5) + 0x18) = want_rev;
                    notify_fld(kModelHashes[5], static_cast<uint8_t*>(m5) + 0x18);
                    if (p_rev_txt) {
                        bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m5) + 0x20), p_rev_txt);
                        notify_fld(kModelHashes[5], static_cast<uint8_t*>(m5) + 0x20);
                    }
                }
                if (want_page != s_last_page) {
                    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m6) + 0x08) = want_page;
                    notify_fld(kModelHashes[6], static_cast<uint8_t*>(m6) + 0x08);
                    if (page_transition) {
                        // Hold FOCUS_NONE (63) across >=2 UI frames (42 ms) before writing focus_val so UI thread sees
                        // a distinct 63 -> focus_val edge AFTER PAN_IMedia_WpPage / GRD_Main_Content becomes visible!
                        s_seen_wp_foc0_pulse = cur_wp_foc0;
                        *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m6) + 0x18) = 63u;
                        notify_fld(kModelHashes[6], static_cast<uint8_t*>(m6) + 0x18);
                        s_deferred_focus_page = focus_val;
                        s_deferred_focus_at_ms = eq_now_ms + 42ULL;
                    }
                } else if (pulse_wp_card0) {
                    s_seen_wp_foc0_pulse = cur_wp_foc0;
                    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m6) + 0x18) = 63u;
                    notify_fld(kModelHashes[6], static_cast<uint8_t*>(m6) + 0x18);
                    s_deferred_focus_page = 2u;
                    s_deferred_focus_at_ms = eq_now_ms + 42ULL;
                } else if (fire_deferred_focus) {
                    s_deferred_focus_at_ms = 0;
                    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m6) + 0x18) = s_deferred_focus_page;
                    notify_fld(kModelHashes[6], static_cast<uint8_t*>(m6) + 0x18);
                }
                reinterpret_cast<LockFn>(g_game_base + kBindUnlockFnRva)(mtx);
                if (want_eq != s_last_eq && p_act_txt && p_row_txt) s_last_eq = want_eq;
                if (want_rev != s_last_rev && p_rev_txt) s_last_rev = want_rev;
                s_last_page = want_page;
            }
        }
    }

    // Ringtone & Text Alert models (PhoneRt0..9): active badge, visible row count, labels, and Main Settings row value.
    if (g_models_published.load() && g_model_handles[21] && g_model_handles[22] &&
        g_model_handles[23] && g_model_handles[24] && g_model_handles[25] && g_model_handles[26] &&
        g_model_handles[27] && g_model_handles[28] && g_model_handles[29] && g_model_handles[30]) {
        static uint32_t s_rt_hdl0 = 0;
        static uint32_t s_rt_last_act = 0xFFFFFFFFu, s_rt_last_vis = 0xFFFFFFFFu;
        static bool s_rt_was_open = false;
        static std::string s_rt_last_str[kNumRtRawStrings];
        static int s_rt_str_flip[kNumRtRawStrings]{};
        const bool rt_open_now = g_rt_screen_open.load(std::memory_order_acquire);
        if (s_rt_hdl0 != g_model_handles[21] || (rt_open_now && !s_rt_was_open)) {
            s_rt_hdl0 = g_model_handles[21];
            s_rt_last_act = s_rt_last_vis = 0xFFFFFFFFu;
            for (auto& st : s_rt_last_str) st.clear();
        }
        s_rt_was_open = rt_open_now;
        const RingtoneUiSnapshot snap = ringtone_ui_snapshot();
        const uint32_t want_act = static_cast<uint32_t>(snap.active_slot_on_page);
        const uint32_t want_vis = static_cast<uint32_t>(snap.visible_count);
        const char* want_strs[kNumRtRawStrings] = {
            snap.mode_label,     // 0:  PhoneRt0._widgetHeaderRawText
            snap.main_row_val,   // 1:  PhoneRt0._widgetSubheaderRawText
            snap.active_label,   // 2:  PhoneRt1._widgetHeaderRawText
            snap.footer_hint,    // 3:  PhoneRt1._widgetSubheaderRawText
            snap.slot_names[0],  // 4:  PhoneRt2._widgetHeaderRawText
            snap.slot_names[1],  // 5:  PhoneRt2._widgetSubheaderRawText
            snap.slot_names[2],  // 6:  PhoneRt3._widgetHeaderRawText
            snap.slot_names[3],  // 7:  PhoneRt3._widgetSubheaderRawText
            snap.slot_names[4],  // 8:  PhoneRt4._widgetHeaderRawText
            snap.slot_names[5],  // 9:  PhoneRt4._widgetSubheaderRawText
            snap.slot_names[6],  // 10: PhoneRt5._widgetHeaderRawText
            snap.slot_names[7],  // 11: PhoneRt5._widgetSubheaderRawText
            snap.slot_names[8],  // 12: PhoneRt6._widgetHeaderRawText
            snap.slot_names[9],  // 13: PhoneRt6._widgetSubheaderRawText
            snap.slot_names[10], // 14: PhoneRt7._widgetHeaderRawText
            snap.slot_names[11], // 15: PhoneRt7._widgetSubheaderRawText
            snap.slot_names[12], // 16: PhoneRt8._widgetHeaderRawText
            snap.slot_names[13], // 17: PhoneRt8._widgetSubheaderRawText
            snap.slot_names[14], // 18: PhoneRt9._widgetHeaderRawText
            snap.slot_names[15], // 19: PhoneRt9._widgetSubheaderRawText
        };
        bool rt_dirty = (want_act != s_rt_last_act || want_vis != s_rt_last_vis);
        if (!rt_dirty) {
            for (int s = 0; s < kNumRtRawStrings; ++s) {
                if (s_rt_last_str[s] != want_strs[s]) { rt_dirty = true; break; }
            }
        }
        if (rt_dirty) {
            // Allocate/ensure raw text slots BEFORE resolving managed model handles m[0..9]
            // so a GC triggered by ensure_raw_slot can never invalidate m[0..9]!
            int next_slot_idx[kNumRtRawStrings];
            for (int s = 0; s < kNumRtRawStrings; ++s) {
                next_slot_idx[s] = -1;
                if (s_rt_last_str[s] != want_strs[s]) {
                    s_rt_str_flip[s] ^= 1;
                    FakeFwText& ft = s_fw_rt_raw[s][s_rt_str_flip[s]];
                    std::snprintf(ft.buf, sizeof(ft.buf), "%s", want_strs[s][0] ? want_strs[s] : " ");
                    const int raw_slot = 70 + s * 2 + s_rt_str_flip[s];
                    if (ensure_raw_slot(raw_slot, &ft)) {
                        next_slot_idx[s] = raw_slot;
                    }
                }
            }
            const uint64_t exp_ty = g_htype.load();
            void* m[10] = {
                resolve_typed_handle(g_model_handles[21], exp_ty),
                resolve_typed_handle(g_model_handles[22], exp_ty),
                resolve_typed_handle(g_model_handles[23], exp_ty),
                resolve_typed_handle(g_model_handles[24], exp_ty),
                resolve_typed_handle(g_model_handles[25], exp_ty),
                resolve_typed_handle(g_model_handles[26], exp_ty),
                resolve_typed_handle(g_model_handles[27], exp_ty),
                resolve_typed_handle(g_model_handles[28], exp_ty),
                resolve_typed_handle(g_model_handles[29], exp_ty),
                resolve_typed_handle(g_model_handles[30], exp_ty),
            };
            if (m[0] && m[1] && m[2] && m[3] && m[4] && m[5] && m[6] && m[7] && m[8] && m[9]) {
                void* next_ptrs[kNumRtRawStrings]{};
                for (int s = 0; s < kNumRtRawStrings; ++s) {
                    if (next_slot_idx[s] >= 0) {
                        next_ptrs[s] = ensure_raw_slot(next_slot_idx[s], &s_fw_rt_raw[s][s_rt_str_flip[s]], false);
                    }
                }
                using LockFn = void(__fastcall*)(void*);
                using SetIntNotifyFn = void(__fastcall*)(uint32_t, void*);
                void* mtx = reinterpret_cast<void*>(g_game_base + kBindMutexRva);
                auto notify_fld = reinterpret_cast<SetIntNotifyFn>(g_game_base + 0x44D1200);
                reinterpret_cast<LockFn>(g_game_base + kBindLockFnRva)(mtx);
                if (want_act != s_rt_last_act) {
                    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m[0]) + 0x08) = want_act;
                    notify_fld(kModelHashes[21], static_cast<uint8_t*>(m[0]) + 0x08);
                    s_rt_last_act = want_act;
                }
                if (want_vis != s_rt_last_vis) {
                    *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m[0]) + 0x18) = want_vis;
                    notify_fld(kModelHashes[21], static_cast<uint8_t*>(m[0]) + 0x18);
                    s_rt_last_vis = want_vis;
                }
                for (int s = 0; s < kNumRtRawStrings; ++s) {
                    if (next_ptrs[s]) {
                        const int mi = s / 2;
                        const size_t off = (s & 1) ? 0x20 : 0x10;
                        bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m[mi]) + off), next_ptrs[s]);
                        notify_fld(kModelHashes[21 + mi], static_cast<uint8_t*>(m[mi]) + off);
                        s_rt_last_str[s] = want_strs[s];
                    }
                }
                reinterpret_cast<LockFn>(g_game_base + kBindUnlockFnRva)(mtx);
            }
        }
    }
    static std::atomic<bool> dumped_init{false};
    static ULONGLONG init_tick = 0;
    if (!dumped_init.load()) {
        if (!init_tick) init_tick = GetTickCount64();
        if (GetTickCount64() - init_tick > 3000) {
            dumped_init.store(true);
            dump_bind_mgr("startup");
        }
    }
    static ULONGLONG pub_tick = 0;
    static std::atomic<bool> dumped_post{false};
    static std::atomic<bool> card_text_init{false};
    static std::atomic<bool> force_model_resync{false};
    if (g_models_published.load()) {
        const uint64_t exp_ty = g_htype.load();
        bool any_bad = false;
        for (int k = 0; k < kNumModels; ++k) {
            if (!g_model_handles[k] || !resolve_typed_handle(g_model_handles[k], exp_ty)) {
                any_bad = true;
                break;
            }
        }
        if (any_bad) {
            if (g_log) g_log("rbf_phone: model handles invalidated (session/save change), re-initializing");
            g_models_published.store(false);
            g_htype.store(0);
            g_hstruct.store(0);
            g_hint_obj.store(0);
            g_app_list_cnt.store(0, std::memory_order_release);
            g_phone_camera_open.store(false, std::memory_order_release);
            card_text_init.store(false);
            g_reset_handles.store(true);
            for (uint32_t& h : s_raw_hdl) h = 0;
            for (uint32_t& h : g_model_handles) h = 0;
        }
    }
    uint64_t htype = g_htype.load();
    uint64_t hstruct = g_hstruct.load();
    if (htype && hstruct && !g_models_published.load()) {
        publish_phone_models(reinterpret_cast<void*>(htype), reinterpret_cast<void*>(hstruct));
        g_focus_dirty.store(true);
        pub_tick = GetTickCount64();
    }
    if (g_models_published.load() && !dumped_post.load() && pub_tick && GetTickCount64() - pub_tick > 500) {
        dumped_post.store(true);
        dump_bind_mgr("post_pub");
    }
    if (g_models_published.load() && !card_text_init.exchange(true)) {
        void* rh3 = ensure_raw_slot(1, &s_fw_card_hdr);
        void* ra2 = ensure_raw_slot(2, &s_fw_card_art[0]);
        void* rs  = ensure_raw_slot(4, &s_fw_card_sub[0]);
        void* rapp = ensure_raw_slot(0, &s_fw_appname);
        void* ras = ensure_raw_slot(6, &s_fw_app_src[0]);
        void* rasg = ensure_raw_slot(8, &s_fw_app_song[0]);
        void* raat = ensure_raw_slot(10, &s_fw_app_artist[0]);
        void* rain = ensure_raw_slot(12, &s_fw_app_info[0]);
        void* raun = ensure_raw_slot(14, &s_fw_app_upnext[0]);
        FakeFwText* fp[22] = {
            nullptr, nullptr, nullptr, &s_fw_card_art[1], nullptr, &s_fw_card_sub[1], nullptr,
            &s_fw_app_src[1], nullptr, &s_fw_app_song[1], nullptr, &s_fw_app_artist[1],
            nullptr, &s_fw_app_info[1], nullptr, &s_fw_app_upnext[1]
        };
        for (int s : {3, 5, 7, 9, 11, 13, 15}) (void)ensure_raw_slot(s, fp[s]);

        const uint64_t exp_ty = g_htype.load();
        void* m0 = resolve_typed_handle(g_model_handles[0], exp_ty);
        void* m1 = resolve_typed_handle(g_model_handles[1], exp_ty);
        void* m2 = resolve_typed_handle(g_model_handles[2], exp_ty);
        void* m3 = resolve_typed_handle(g_model_handles[3], exp_ty);
        void* m4 = resolve_typed_handle(g_model_handles[4], exp_ty);
        void* mim[10]{};
        for (int mi = 0; mi < 9; ++mi) {
            mim[mi] = resolve_typed_handle(g_model_handles[7 + mi], exp_ty);
            for (int fi = 0; fi < 2; ++fi) {
                const int si = mi * 2 + fi;
                for (int b = 0; b < 2; ++b) {
                    s_fw_im_raw[si][b].ref = 0x7FFFu;
                    std::snprintf(s_fw_im_raw[si][b].buf, sizeof(s_fw_im_raw[si][b].buf), "%s", " ");
                }
                void* rptr = ensure_raw_slot(22 + si * 2, &s_fw_im_raw[si][0]);
                (void)ensure_raw_slot(22 + si * 2 + 1, &s_fw_im_raw[si][1]);
                if (mim[mi] && rptr) {
                    bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(mim[mi]) + (fi == 0 ? 0x10 : 0x20)), rptr);
                }
            }
        }
        mim[9] = resolve_typed_handle(g_model_handles[16], exp_ty);
        if (mim[9] && rapp) {
            bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(mim[9]) + 0x10), rapp);
            bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(mim[9]) + 0x20), rapp);
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mim[9]) + 0x08) = 98u;
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mim[9]) + 0x18) = (card && card->virus_mode) ? 1u : 0u;
        }
        for (int wi = 0; wi < 3; ++wi) {
            void* mw = resolve_typed_handle(g_model_handles[17 + wi], exp_ty);
            for (int fi = 0; fi < 2; ++fi) {
                const int si = wi * 2 + fi;
                for (int b = 0; b < 2; ++b) {
                    s_fw_wp_raw[si][b].ref = 0x7FFFu;
                    std::snprintf(s_fw_wp_raw[si][b].buf, sizeof(s_fw_wp_raw[si][b].buf), "%s", " ");
                }
                void* rptr = ensure_raw_slot(58 + si * 2, &s_fw_wp_raw[si][0]);
                (void)ensure_raw_slot(58 + si * 2 + 1, &s_fw_wp_raw[si][1]);
                if (mw && rptr) {
                    bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(mw) + (fi == 0 ? 0x10 : 0x20)), rptr);
                }
            }
            if (mw) {
                *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mw) + 0x08) = (wi == 2) ? 99u : 0u;
                *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(mw) + 0x18) = 0u;
            }
        }
        using LockFn = void(__fastcall*)(void*);
        using NotifyObjFn = void(__fastcall*)(void*);
        void* mtx = reinterpret_cast<void*>(g_game_base + kBindMutexRva);
        if (m0) {
            if (ras) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m0) + 0x10), ras);
            if (rasg) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m0) + 0x20), rasg);
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m0) + 0x08) = 0u;
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m0) + 0x18) = 512u;
        }
        if (m1) {
            if (raat) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m1) + 0x10), raat);
            if (rapp) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m1) + 0x20), rapp);
            uint32_t init_det = (card && card->detonation_sec >= 5u && card->detonation_sec <= 10u) ? card->detonation_sec : 5u;
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m1) + 0x08) = init_det;
        }
        if (m2) {
            if (ra2) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m2) + 0x10), ra2);
            if (rs) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m2) + 0x20), rs);
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m2) + 0x08) = 0u;
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m2) + 0x18) = 512u;
        }
        if (m3) {
            if (rh3) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m3) + 0x10), rh3);
            if (rs) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m3) + 0x20), rs);
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m3) + 0x08) = 2u; // IMG_CGlyph1 = NOTIFICATION_HEADPHONES (CARD_HOTKEY off)
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m3) + 0x18) = 0x200u;
        }
        if (m4) {
            if (rain) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m4) + 0x10), rain);
            if (raun) bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(m4) + 0x20), raun);
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m4) + 0x08) = 0u;
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(m4) + 0x18) = 0u;
        }
        reinterpret_cast<LockFn>(g_game_base + kBindLockFnRva)(mtx);
        for (void* mx : {m0, m1, m2, m3, m4}) {
            if (mx) reinterpret_cast<NotifyObjFn>(g_game_base + 0x44D1190)(mx);
        }
        for (void* mx : mim) {
            if (mx) reinterpret_cast<NotifyObjFn>(g_game_base + 0x44D1190)(mx);
        }
        reinterpret_cast<LockFn>(g_game_base + kBindUnlockFnRva)(mtx);
        force_model_resync.store(true, std::memory_order_release);
        if (g_log) g_log("rbf_phone: initialized all 5 Phone* models (radio_mudclub + native iMedia screen)");
    }
    // VISE integration: runs every script tick (even before the phone is opened) so iMedia & iHack
    // register with VISE's phone_app_add before the first home fill.
    // Note: iMedia focus (g_imedia_focused) is driven exclusively by hk_EvPost (UI thread) so stale
    // phone_screen_state() snapshots can never clobber focus back to 1 after moving off iMedia onto Settings!
    if (!diag_no_phone_ui()) {
        ViseTickResult vise_res{};
        vise_bridge_tick(g_in_native_app.load(std::memory_order_acquire), g_log, &vise_res);
        if (vise_res.active && vise_res.ihack_launched) {
            rbf_phone_trigger_open(3);
            if (actions_out) {
                actions_out->open_ihack_pressed = g_ihack_open_req.exchange(false);
            }
        }
    }
    if (g_models_published.load() && g_focus_dirty.exchange(false)) {
        apply_app_focus_sync(g_imedia_focused.load());
    }
    // Apply pending _wallpapers visible count & active checkmark strictly on the main game thread
    sync_wp_list_state(true);
    if (card && g_models_published.load() && card_text_init.load()) {
        struct PingSlot {
            int model_idx;
            uint32_t ptr_off;
            uint32_t field_hash;
            int base_slot;
            FakeFwText* pair;
            int idx;
            std::string last;
        };
        static PingSlot slots[7] = {
            {2, 0x10, kHashHintHdrRaw,  2, s_fw_card_art,    0, "\xC2\xA0"},   // PhoneCard Artist
            {2, 0x20, kHashHintSubRaw,  4, s_fw_card_sub,    0, "\xC2\xA0"},   // PhoneCard Song
            {0, 0x10, kHashHintHdrRaw,  6, s_fw_app_src,     0, "Local Music"}, // PhoneApp TEXT(0) Source
            {0, 0x20, kHashHintSubRaw,  8, s_fw_app_song,    0, "Not Playing"}, // PhoneApp TEXT(1) Song
            {1, 0x10, kHashHintHdrRaw, 10, s_fw_app_artist,  0, " "},           // PhoneAppUI TEXT(2) Artist
            {4, 0x10, kHashHintHdrRaw, 12, s_fw_app_info,    0, " "},           // PhoneNav TEXT(4) Info
            {4, 0x20, kHashHintSubRaw, 14, s_fw_app_upnext,  0, " "},           // PhoneNav TEXT(5) UpNext
        };
        static uint32_t last_prog = 0u, last_glyph = 2u, last_play_bits = 0x200u, last_src_kind = 0u, last_theme_idx = 0xFFFFFFFFu, last_land = 0xFFFFFFFFu;
        if (force_model_resync.exchange(false, std::memory_order_acq_rel)) {
            last_prog = 0xFFFFFFFFu;
            last_glyph = 0xFFFFFFFFu;
            last_play_bits = 0xFFFFFFFFu;
            last_src_kind = 0xFFFFFFFFu;
            last_theme_idx = 0xFFFFFFFFu;
            last_land = 0xFFFFFFFFu;
        }

        const char* wants[7] = {
            (card->artist[0] != '\0') ? card->artist : "\xC2\xA0",
            (card->title[0]  != '\0') ? card->title  : "\xC2\xA0",
            (card->source[0] != '\0') ? card->source : "Local Music",
            (card->title[0]  != '\0') ? card->title  : "Not Playing",
            (card->artist[0] != '\0') ? card->artist : " ",
            (card->info[0]   != '\0') ? card->info   : " ",
            (card->up_next[0]!= '\0') ? card->up_next: " ",
        };
        uint32_t want_prog = (card->dur_ms > 0)
            ? static_cast<uint32_t>((static_cast<uint64_t>(card->pos_ms) * 512ULL) / card->dur_ms)
            : 0u;
        if (want_prog > 512u) want_prog = 512u;
        uint32_t want_glyph = (!card->widget_enabled || vise_bridge_on_secondary_page())
            ? 0u : (card->active ? 64u : 2u); // 0 hides widget, >=1 shows, <256 keeps Y hotkey off
        uint32_t want_play_bits = 0x200u | (card->playing ? 0x100u : 0u) | (card->active ? 13u : 0u)
                                | (vise_bridge_on_secondary_page() ? 0x1000u : 0u);
        uint32_t want_src_kind = static_cast<uint32_t>(card->source_kind);
        uint32_t want_theme_idx = card->theme_idx % 6u;
        uint32_t want_land = card->detonation_sec ? card->detonation_sec : 5u;
        if (want_land < 5u) want_land = 5u;
        else if (want_land > 10u) want_land = 10u;

        static std::string last_logical[2]{"\xC2\xA0", "\xC2\xA0"};
        void* next_ptrs[7]{};
        bool any_text_ch = false;
        for (int i = 0; i < 7; ++i) {
            std::string want_str = wants[i];
            if (i < 2) {
                if (last_logical[i] != want_str) {
                    last_logical[i] = want_str;
                    g_mq_shared[i].want_double.store(false, std::memory_order_release);
                    g_mq_shared[i].doubled_pushed.store(false, std::memory_order_release);
                    g_mq_shared[i].seq.fetch_add(1, std::memory_order_acq_rel);
                } else if (g_mq_shared[i].want_double.load(std::memory_order_acquire)) {
                    size_t cap_part = 350;
                    std::string part = want_str.size() > cap_part ? want_str.substr(0, cap_part) : want_str;
                    while (!part.empty() && (static_cast<unsigned char>(part.back()) & 0xC0) == 0x80) part.pop_back();
                    if (!part.empty() && static_cast<unsigned char>(part.back()) >= 0xC0) part.pop_back();
                    want_str = part + "   \xE2\x80\xA2   " + part;
                    g_mq_shared[i].doubled_pushed.store(true, std::memory_order_release);
                }
            }
            if (slots[i].last != want_str) {
                slots[i].idx ^= 1;
                FakeFwText& ft = slots[i].pair[slots[i].idx];
                std::snprintf(ft.buf, sizeof(ft.buf), "%s", want_str.c_str());
                next_ptrs[i] = ensure_raw_slot(slots[i].base_slot + slots[i].idx, &ft);
                slots[i].last = want_str;
                any_text_ch = true;
            }
        }
        bool ch_prog  = (last_prog != want_prog);
        bool ch_glyph = (last_glyph != want_glyph);
        bool ch_play  = (last_play_bits != want_play_bits);
        bool ch_src   = (last_src_kind != want_src_kind);
        bool ch_theme = (last_theme_idx != want_theme_idx);
        bool ch_land  = (last_land != want_land);
        if (any_text_ch || ch_prog || ch_glyph || ch_play || ch_src || ch_theme || ch_land) {
            const uint64_t exp_ty = g_htype.load();
            void* ms[5]{};
            for (int k = 0; k < 5; ++k) ms[k] = resolve_typed_handle(g_model_handles[k], exp_ty);
            using LockFn = void(__fastcall*)(void*);
            using SetIntNotifyFn = void(__fastcall*)(uint32_t, void*);
            void* mtx = reinterpret_cast<void*>(g_game_base + kBindMutexRva);
            auto notify_fld = reinterpret_cast<SetIntNotifyFn>(g_game_base + 0x44D1200);
            reinterpret_cast<LockFn>(g_game_base + kBindLockFnRva)(mtx);
            for (int i = 0; i < 7; ++i) {
                int m = slots[i].model_idx;
                void* mo = ms[m];
                if (next_ptrs[i] && mo) {
                    void* fptr = static_cast<uint8_t*>(mo) + slots[i].ptr_off;
                    bstore(reinterpret_cast<void**>(fptr), next_ptrs[i]);
                    notify_fld(kModelHashes[m], fptr);
                }
            }
            if (ch_prog) {
                last_prog = want_prog;
                for (int k : {0, 2}) {
                    if (ms[k]) {
                        *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(ms[k]) + 0x08) = want_prog;
                        notify_fld(kModelHashes[k], static_cast<uint8_t*>(ms[k]) + 0x08);
                    }
                }
            }
            if (ch_glyph && ms[3]) {
                last_glyph = want_glyph;
                *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(ms[3]) + 0x08) = want_glyph;
                notify_fld(kModelHashes[3], static_cast<uint8_t*>(ms[3]) + 0x08);
            }
            if (ch_play && ms[3]) {
                if (g_log) g_log("rbf_phone: card_bits 0x%X -> 0x%X (active=%d playing=%d)",
                                 last_play_bits, want_play_bits, card->active ? 1 : 0, card->playing ? 1 : 0);
                last_play_bits = want_play_bits;
                *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(ms[3]) + 0x18) = want_play_bits;
                notify_fld(kModelHashes[3], static_cast<uint8_t*>(ms[3]) + 0x18);
            }
            if (ch_src && ms[4]) {
                last_src_kind = want_src_kind;
                *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(ms[4]) + 0x08) = want_src_kind;
                notify_fld(kModelHashes[4], static_cast<uint8_t*>(ms[4]) + 0x08);
            }
            if (ch_theme && ms[4]) {
                if (g_log) g_log("rbf_phone: theme_idx %u -> %u", last_theme_idx, want_theme_idx);
                last_theme_idx = want_theme_idx;
                *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(ms[4]) + 0x18) = want_theme_idx;
                notify_fld(kModelHashes[4], static_cast<uint8_t*>(ms[4]) + 0x18);
            }
            if (ch_land && ms[1]) {
                last_land = want_land;
                *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(ms[1]) + 0x08) = want_land;
                notify_fld(kModelHashes[1], static_cast<uint8_t*>(ms[1]) + 0x08);
            }
            reinterpret_cast<LockFn>(g_game_base + kBindUnlockFnRva)(mtx);
        }

        // Sync Apple Music SCRN_App_Imedia models (PhoneIm0 .. PhoneIm9)
        {
            static uint32_t s_im_hdl0 = 0;
            static uint32_t s_last_im_ints[19]{};
            static bool s_im_ints_init = false;
            static std::string s_last_im_strs[kNumImRawStrings];
            static int s_im_str_flip[kNumImRawStrings]{};
            static int s_foc_stage = 0; // 0=idle, 1=holding_63 (waiting 42ms for UI thread), 2=holding_vp (waiting for focus event)
            static int s_foc_tries = 0;
            static ULONGLONG s_foc_step_ms = 0;
            static uint32_t s_foc_target_vp = 0;
            static uint32_t s_seen_open_gen = 0;
            static uint32_t s_seen_foc_pulse = 0;
            static bool s_was_in_am = false;
            static ULONGLONG s_open_fade_start_ms = 0;
            static int s_lyr_rebind_pulses = 0;
            static ULONGLONG s_lyr_rebind_next_ms = 0;

            if (s_im_hdl0 != g_model_handles[7] || !s_im_ints_init) {
                s_im_hdl0 = g_model_handles[7];
                s_im_ints_init = true;
                for (uint32_t& iv : s_last_im_ints) iv = 0xFFFFFFFFu;
                for (std::string& sv : s_last_im_strs) sv = "\x01";
                s_foc_stage = 0;
                s_foc_tries = 0;
                s_foc_step_ms = 0;
                s_open_fade_start_ms = 0;
                s_lyr_rebind_pulses = 0;
                s_lyr_rebind_next_ms = 0;
            }

            const ULONGLONG im_now_ms = GetTickCount64();
            const bool in_am_now = g_in_native_app.load(std::memory_order_acquire) &&
                                   (g_active_native_app.load(std::memory_order_acquire) == 1);
            const bool entered_am = (in_am_now && !s_was_in_am);
            const bool reset_foc_on_close = (!in_am_now && s_was_in_am);
            s_was_in_am = in_am_now;

            const uint32_t cur_open_gen = g_am_open_gen.load(std::memory_order_acquire);
            const bool newly_opened = (cur_open_gen != s_seen_open_gen);

            uint32_t app_open_alpha = 98u;
            if (!in_am_now) {
                // Keep RECT_AmOpenCurtain pre-armed at Alpha=98 while on the homescreen so opening from the grid or widget smoothly fades open!
                s_open_fade_start_ms = 0;
                app_open_alpha = 98u;
            } else if (entered_am || newly_opened || s_open_fade_start_ms == 0) {
                s_open_fade_start_ms = im_now_ms ? im_now_ms : 1ULL;
                app_open_alpha = 98u;
            } else {
                const ULONGLONG fade_dt = (im_now_ms > s_open_fade_start_ms) ? (im_now_ms - s_open_fade_start_ms) : 0ULL;
                if (fade_dt >= 265ULL) {
                    app_open_alpha = 0u;
                } else {
                    const double t = static_cast<double>(fade_dt) / 265.0;
                    const double inv = 1.0 - t;
                    const double ease = 1.0 - inv * inv * inv; // Smooth cubic ease-out curtain lift (98 -> 0)
                    app_open_alpha = static_cast<uint32_t>(
                        std::clamp<int>(static_cast<int>(std::lround(98.0 * (1.0 - ease))), 0, 98));
                }
            }

            const uint32_t vp = std::min<uint32_t>(card->am_view_page, 4u);
            g_am_cur_vp.store(vp, std::memory_order_release);
            g_am_has_lyrics.store(card->has_lyrics, std::memory_order_release);
            const uint32_t player_vis = (vp == 0u) ? 1u : 0u;
            const uint32_t art_mode = (vp == 0u) ? 0u : (vp == 1u) ? 1u : 2u;
            const uint32_t play_vis = !player_vis ? 0u : (card->playing ? 2u : 1u);
            const uint32_t vol_val = std::min<uint32_t>(card->volume, 100u);
            const uint32_t vol_max = 100u;
            const uint32_t pager_vis = (vp == 4u && card->am_pager_vis) ? 1u : 0u;
            // PhoneIm3+0x08 (LYR_BTN_VIS): 0=hidden off View 0, 1=active white (lyrics exist), 2=grayed out (no lyrics)
            const uint32_t lyr_btn_vis = !player_vis ? 0u : (card->has_lyrics ? 1u : 2u);
            // PhoneIm3+0x18 (LYR_SYNC_BOX): 1=live-synced karaoke active-line pill visible, 0=generic static lyrics
            const uint32_t lyr_sync_box = (vp == 1u && card->lyrics_is_synced) ? 1u : 0u;
            const uint32_t act_src = std::min<uint32_t>(card->am_active_src_idx, 4u);
            const uint32_t has_art_u = card->has_track_art ? 1u : 0u;
            uint32_t r_st[6]{};
            for (int r = 0; r < 6; ++r) {
                r_st[r] = (vp == 4u) ? std::min<uint32_t>(card->am_row_states[r], 2u) : 0u;
            }

            // 19 tracked int fields across PhoneIm0..PhoneIm9 (focus_page at PhoneIm0+0x18 is pulsed separately)
            const uint32_t virus_on_u = card->virus_mode ? 1u : 0u;
            const uint32_t want_ints[19] = {
                vp,             // 0:  PhoneIm0+0x08 view_page
                play_vis,       // 1:  PhoneIm1+0x08 play_vis
                vol_val,        // 2:  PhoneIm1+0x18 vol_val
                vol_max,        // 3:  PhoneIm2+0x08 vol_max
                pager_vis,      // 4:  PhoneIm2+0x18 pager_vis (hides < Prev / Next > on 1-page lists)
                lyr_btn_vis,    // 5:  PhoneIm3+0x08 LYR_BTN_VIS (1=active, 2=grayed out)
                lyr_sync_box,   // 6:  PhoneIm3+0x18 LYR_SYNC_BOX (1=synced pill, 0=generic)
                act_src,        // 7:  PhoneIm4+0x08 act_src_idx
                has_art_u,      // 8:  PhoneIm4+0x18 has_track_art
                player_vis,     // 9:  PhoneIm5+0x08 player_vis
                art_mode,       // 10: PhoneIm5+0x18 art_mode
                r_st[0],        // 11: PhoneIm6+0x08 row_state_0 (0=hidden, 1=text, 2=art+text)
                r_st[1],        // 12: PhoneIm6+0x18 row_state_1
                r_st[2],        // 13: PhoneIm7+0x08 row_state_2
                r_st[3],        // 14: PhoneIm7+0x18 row_state_3
                r_st[4],        // 15: PhoneIm8+0x08 row_state_4
                r_st[5],        // 16: PhoneIm8+0x18 row_state_5
                app_open_alpha, // 17: PhoneIm9+0x08 PAN_ImediaRoot Alpha (2 -> 100 smooth open fade-in)
                virus_on_u,     // 18: PhoneIm9+0x18 iHack Virus Mode native Settings toggle switch (0=OFF, 1=ON)
            };
            static constexpr int kIntModel[19]    = {7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15, 16, 16};
            static constexpr uint32_t kIntOff[19] = {0x08, 0x08, 0x18, 0x08, 0x18, 0x08, 0x18, 0x08, 0x18, 0x08, 0x18,
                                                     0x08, 0x18, 0x08, 0x18, 0x08, 0x18, 0x08, 0x18};

            const char* want_strs[kNumImRawStrings] = {
                card->am_elapsed[0]      ? card->am_elapsed      : "0:00",
                card->am_remain[0]       ? card->am_remain       : "-0:00",
                card->am_badge[0]        ? card->am_badge        : "iMedia",
                card->am_dock_source[0]  ? card->am_dock_source  : "Local Music",
                card->am_lyrics[0][0]    ? card->am_lyrics[0]    : " ",
                card->am_lyrics[1][0]    ? card->am_lyrics[1]    : " ",
                card->am_lyrics[2][0]    ? card->am_lyrics[2]    : " ",
                card->am_lyrics[3][0]    ? card->am_lyrics[3]    : " ",
                card->am_lyrics[4][0]    ? card->am_lyrics[4]    : " ",
                card->am_lyrics[5][0]    ? card->am_lyrics[5]    : " ",
                card->am_sheet_hdr[0]    ? card->am_sheet_hdr    : "Library & Queue",
                card->am_sheet_sub[0]    ? card->am_sheet_sub    : " ",
                card->am_list_rows[0][0] ? card->am_list_rows[0] : " ",
                card->am_list_rows[1][0] ? card->am_list_rows[1] : " ",
                card->am_list_rows[2][0] ? card->am_list_rows[2] : " ",
                card->am_list_rows[3][0] ? card->am_list_rows[3] : " ",
                card->am_list_rows[4][0] ? card->am_list_rows[4] : " ",
                card->am_list_rows[5][0] ? card->am_list_rows[5] : " ",
            };

            const bool view_changed = (s_last_im_ints[0] != 0xFFFFFFFFu && s_last_im_ints[0] != vp);
            const bool pulse_changed = (card->am_focus_pulse != s_seen_foc_pulse);
            if (vp != 1u) {
                if (view_changed) g_lyr_html_ready.store(false, std::memory_order_release);
                s_lyr_rebind_pulses = 0;
            } else if (view_changed || newly_opened || entered_am) {
                // Re-notify LYR_TXT_0..5 on View 1 entry and bump g_lyr_force_html_gen so all 6 lyric slots
                // immediately wake up, re-arm their fwuiScreen update bit, and re-apply live htmlText prefill!
                g_lyr_force_html_gen.fetch_add(1, std::memory_order_acq_rel);
                s_lyr_rebind_pulses = 2;
                s_lyr_rebind_next_ms = 0;
            }
            const bool fire_lyr_rebind = (vp == 1u && s_lyr_rebind_pulses > 0 && im_now_ms >= s_lyr_rebind_next_ms);
            if (newly_opened || view_changed || pulse_changed) {
                if (newly_opened || view_changed) {
                    g_am_vol_focused.store(false, std::memory_order_release);
                    g_am_scrub_focused.store(false, std::memory_order_release);
                    g_am_lyr_focused.store(false, std::memory_order_release);
                    g_am_list_focused.store(false, std::memory_order_release);
                }
                s_seen_open_gen = cur_open_gen;
                s_seen_foc_pulse = card->am_focus_pulse;
                g_am_got_focus_since_open.store(false, std::memory_order_release);
                s_foc_target_vp = vp;
                s_foc_stage = 1;
                s_foc_tries = pulse_changed && !newly_opened && !view_changed ? 2 : 5;
                s_foc_step_ms = 0;
            } else if (s_foc_stage == 2 && g_am_got_focus_since_open.load(std::memory_order_acquire)) {
                s_foc_stage = 0;
                s_foc_tries = 0;
            }
            const bool fire_foc_step = reset_foc_on_close ||
                (s_foc_stage != 0 && im_now_ms >= s_foc_step_ms);

            bool any_im_ch = newly_opened || view_changed || pulse_changed || fire_foc_step || fire_lyr_rebind;
            for (int k = 0; !any_im_ch && k < 19; ++k) {
                if (s_last_im_ints[k] != want_ints[k]) any_im_ch = true;
            }
            const bool html_owns_lyrics = g_lyr_html_ready.load(std::memory_order_acquire);
            for (int s = 0; !any_im_ch && s < kNumImRawStrings; ++s) {
                if (html_owns_lyrics && !fire_lyr_rebind && (s >= 4 && s <= 9)) continue;
                if (s_last_im_strs[s] != want_strs[s]) any_im_ch = true;
            }

            if (any_im_ch) {
                const uint64_t exp_ty = g_htype.load();
                void* mim[10]{};
                bool all_ok = true;
                for (int mi = 0; mi < 10; ++mi) {
                    mim[mi] = resolve_typed_handle(g_model_handles[7 + mi], exp_ty);
                    if (!mim[mi]) all_ok = false;
                }
                if (all_ok) {
                    if (fire_lyr_rebind) {
                        --s_lyr_rebind_pulses;
                        s_lyr_rebind_next_ms = im_now_ms + 36ULL;
                    }
                    void* next_im_ptrs[kNumImRawStrings]{};
                    for (int s = 0; s < kNumImRawStrings; ++s) {
                        const bool is_lyr_slot_s = (s >= 4 && s <= 9);
                        // Once our Scaleform GFx render hook owns TXT_LyrLine0..5 htmlText, NEVER push raw line-change
                        // updates via RAGE data-binding (which calls SetText at y=0/alpha=100% 1 frame BEFORE our glide
                        // matrix runs, causing a 1-frame pre-load flash of the next line!). Only rebind on View 1 entry
                        // to wake up the behaviors cleanly with an invisible space.
                        if (html_owns_lyrics && is_lyr_slot_s && !fire_lyr_rebind) continue;
                        const bool force_lyr_slot = fire_lyr_rebind && is_lyr_slot_s;
                        const char* bind_txt = (html_owns_lyrics && is_lyr_slot_s) ? " " : want_strs[s];
                        if (force_lyr_slot || s_last_im_strs[s] != bind_txt) {
                            s_im_str_flip[s] ^= 1;
                            FakeFwText& ft = s_fw_im_raw[s][s_im_str_flip[s]];
                            std::snprintf(ft.buf, sizeof(ft.buf), "%s", bind_txt);
                            next_im_ptrs[s] = ensure_raw_slot(22 + s * 2 + s_im_str_flip[s], &ft);
                            if (next_im_ptrs[s]) s_last_im_strs[s] = bind_txt;
                        }
                    }

                    using LockFn = void(__fastcall*)(void*);
                    using SetIntNotifyFn = void(__fastcall*)(uint32_t, void*);
                    void* mtx = reinterpret_cast<void*>(g_game_base + kBindMutexRva);
                    auto notify_fld = reinterpret_cast<SetIntNotifyFn>(g_game_base + 0x44D1200);
                    reinterpret_cast<LockFn>(g_game_base + kBindLockFnRva)(mtx);

                    bool any_lyr_raw_notified = false;
                    for (int s = 0; s < kNumImRawStrings; ++s) {
                        if (!next_im_ptrs[s]) continue;
                        const int mi = s / 2;
                        const uint32_t off = (s & 1) ? 0x20u : 0x10u;
                        void* fptr = static_cast<uint8_t*>(mim[mi]) + off;
                        bstore(reinterpret_cast<void**>(fptr), next_im_ptrs[s]);
                        notify_fld(kModelHashes[7 + mi], fptr);
                        if (s >= 4 && s <= 9) any_lyr_raw_notified = true;
                    }
                    if (any_lyr_raw_notified) {
                        g_lyr_force_html_gen.fetch_add(1, std::memory_order_acq_rel);
                    }

                    for (int k = 0; k < 19; ++k) {
                        if (s_last_im_ints[k] != want_ints[k]) {
                            s_last_im_ints[k] = want_ints[k];
                            const int mi = kIntModel[k] - 7;
                            void* fptr = static_cast<uint8_t*>(mim[mi]) + kIntOff[k];
                            *reinterpret_cast<uint32_t*>(fptr) = want_ints[k];
                            notify_fld(kModelHashes[kIntModel[k]], fptr);
                        }
                    }

                    if (reset_foc_on_close && s_foc_stage == 0) {
                        void* fptr = static_cast<uint8_t*>(mim[0]) + 0x18;
                        if (*reinterpret_cast<const uint32_t*>(fptr) != 63u) {
                            *reinterpret_cast<uint32_t*>(fptr) = 63u;
                            notify_fld(kModelHashes[7], fptr);
                        }
                    } else if (s_foc_stage != 0 && im_now_ms >= s_foc_step_ms) {
                        void* fptr = static_cast<uint8_t*>(mim[0]) + 0x18;
                        if (s_foc_stage == 1) {
                            // Phase 1: hold FOCUS_NONE (63) across >=2 UI frames (~42 ms) so UI thread sees distinct 63 -> vp edge!
                            *reinterpret_cast<uint32_t*>(fptr) = 63u;
                            notify_fld(kModelHashes[7], fptr);
                            s_foc_stage = 2;
                            s_foc_step_ms = im_now_ms + 42ULL;
                        } else if (s_foc_stage == 2) {
                            if (g_am_got_focus_since_open.load(std::memory_order_acquire)) {
                                s_foc_stage = 0;
                                s_foc_tries = 0;
                            } else {
                                // Phase 2: transition 63 -> target view page (0 focuses BTN_AM_PLAY, 1 focuses BTN_LYR_ACTIVE, etc.)
                                *reinterpret_cast<uint32_t*>(fptr) = s_foc_target_vp;
                                notify_fld(kModelHashes[7], fptr);
                                if (--s_foc_tries <= 0) {
                                    s_foc_stage = 0;
                                } else {
                                    s_foc_stage = 1;
                                    s_foc_step_ms = im_now_ms + 95ULL;
                                }
                            }
                        }
                    }

                    reinterpret_cast<LockFn>(g_game_base + kBindUnlockFnRva)(mtx);
                }
            }
        }
    }
    uint64_t obj = g_gobj.load(std::memory_order_acquire);
    uint64_t off = g_goff.load(std::memory_order_acquire);
    uint64_t expected_obj_ty = g_gobj_ty.load(std::memory_order_acquire);
    if (!obj || !expected_obj_ty) return;

    auto valid_ptr = [](uint64_t p) -> bool {
        return p > 0x10000ULL && p < 0x7FFFFFFFFFFFULL && ((p & 7ULL) == 0);
    };

    uint64_t cur_obj_ty = 0;
    if (!valid_ptr(obj) || !safe_rd64(obj, &cur_obj_ty) || cur_obj_ty != expected_obj_ty) {
        g_gobj.store(0, std::memory_order_release);
        g_app_list_cnt.store(0, std::memory_order_release);
        g_grid_logged.store(false, std::memory_order_release);
        return;
    }

    uint64_t l = 0;
    if (!safe_rd64(obj + off + 8, &l) || !valid_ptr(l)) {
        g_app_list_cnt.store(0, std::memory_order_release);
        return;
    }

    uint32_t cnt = 0;
    uint64_t data = 0;
    if (!safe_rd32(l + 0x10, &cnt) || !safe_rd64(l + 8, &data)) return;
    if (cnt > 32) {
        g_grid_logged.store(false, std::memory_order_release);
        return;
    }

    static uint32_t last_logged_cnt = 0;
    static uint32_t s_pending_cnt = 0;
    static ULONGLONG s_pending_since_ms = 0;
    static uint32_t s_last_gobj_seq = 0;
    const ULONGLONG now_tick_ms = GetTickCount64();
    const uint32_t cur_seq = g_gobj_seq.load(std::memory_order_acquire);
    if (cur_seq != s_last_gobj_seq) {
        s_last_gobj_seq = cur_seq;
        s_pending_cnt = 0;
        s_pending_since_ms = now_tick_ms;
    }
    g_app_list_cnt.store(cnt, std::memory_order_release);
    if (cnt != last_logged_cnt) {
        const uint32_t prev_cnt = last_logged_cnt;
        last_logged_cnt = cnt;
        if (prev_cnt > 0 && cnt == 0) {
            rbf_phone_on_phone_closed();
        }
        if (g_log) {
            uint32_t dcap = 0;
            uint32_t last15 = 0;
            if (valid_ptr(data)) {
                safe_rd32(data + 8, &dcap);
                if (cnt == 15) {
                    uint64_t b14 = 0, it14 = 0;
                    if (safe_rd64(data + 0x28 + 14 * 8, &b14) && valid_ptr(b14) &&
                        safe_rd64(b14 + 8, &it14) && valid_ptr(it14)) {
                        safe_rd32(it14 + 8, &last15);
                    }
                }
            }
            g_log("rbf_probe: APP_LIST cnt=%u cap=%u last15=0x%08X", cnt, dcap, last15);
        }
    }
    if (valid_ptr(data) && cnt >= 1 && cnt <= 32) {
        // Keep WAiNK index up to date even when VISE manages APP_LIST so iHack can launch WAiNK from any page
        for (uint32_t ai = 0; ai < cnt; ++ai) {
            uint64_t bi = 0, iti = 0;
            uint32_t idi = 0;
            if (safe_rd64(data + 0x28 + static_cast<uint64_t>(ai) * 8, &bi) && valid_ptr(bi) &&
                safe_rd64(bi + 8, &iti) && valid_ptr(iti) && safe_rd32(iti + 8, &idi)) {
                if (idi == kWainkAppId) {
                    g_waink_app_idx.store(ai, std::memory_order_relaxed);
                    break;
                }
            }
        }
    }

    if (!diag_no_phone_ui() && !vise_bridge_detected() && cnt >= 1 && cnt < 30 && valid_ptr(data)) {
        // Wait briefly (110ms) when cnt < 14 so the game finishes populating the starter grid before appending
        if (cnt < 14) {
            if (cnt != s_pending_cnt) {
                s_pending_cnt = cnt;
                s_pending_since_ms = now_tick_ms;
                return;
            }
            if (now_tick_ms - s_pending_since_ms < 110ULL) {
                return;
            }
        }
        uint32_t cap = 0;
        uint64_t gbty = 0;
        uint64_t b0 = 0, it0 = 0, gity = 0;
        if (!safe_rd32(data + 8, &cap) || !safe_rd64(data + 0x20, &gbty) ||
            !safe_rd64(data + 0x28, &b0) || !valid_ptr(b0) ||
            !safe_rd64(b0 + 8, &it0) || !valid_ptr(it0) ||
            !safe_rd64(it0, &gity) || !gbty || !gity) {
            return;
        }
        if (cap < cnt) return;

        auto scan_app_list = [&](uint64_t arr_ptr, uint32_t cur_cnt, bool& out_im, bool& out_ih) {
            out_im = out_ih = false;
            for (uint32_t ai = 0; ai < cur_cnt; ++ai) {
                uint64_t bi = 0, iti = 0;
                uint32_t idi = 0;
                if (safe_rd64(arr_ptr + 0x28 + static_cast<uint64_t>(ai) * 8, &bi) && valid_ptr(bi) &&
                    safe_rd64(bi + 8, &iti) && valid_ptr(iti) && safe_rd32(iti + 8, &idi)) {
                    if (idi == kIMediaAppId) out_im = true;
                    if (idi == kIHackAppId)  out_ih = true;
                    if (idi == kWainkAppId)  g_waink_app_idx.store(ai, std::memory_order_relaxed);
                }
            }
        };

        bool has_imedia = false, has_ihack = false;
        scan_app_list(data, cnt, has_imedia, has_ihack);

        using LockFn = void(__fastcall*)(void*);
        using ResolveIntFn = uint32_t(__fastcall*)(void*, uint64_t*);
        using CollResetFn = void(__fastcall*)(void*);
        using CollResetHashFn = void(__fastcall*)(uint32_t, void*);
        using FieldNoticeFn_ = void(__fastcall*)(void*);
        void* mtx = reinterpret_cast<void*>(g_game_base + kBindMutexRva);

        if (has_imedia && has_ihack) {
            g_grid_logged.store(true);
            return;
        }
        g_grid_logged.store(false);

        auto alloc_obj = reinterpret_cast<AllocManagedFn>(g_game_base + kAllocManagedRva);
        auto alloc_arr = reinterpret_cast<AllocArrayFn>(g_game_base + kAllocArrayRva);

        // Step 1: Pre-allocate & anchor BOTH custom app (box, item) pairs in permanent strong handles
        // BEFORE mutating APP_LIST so no mid-loop managed GC can ever leave an app half-injected!
        static uint32_t s_box_hdl[2]{0, 0};
        static uint32_t s_item_hdl[2]{0, 0};
        static uint32_t s_hdl_id[2]{0, 0};
        if (g_reset_handles.exchange(false)) {
            s_box_hdl[0] = s_box_hdl[1] = 0;
            s_item_hdl[0] = s_item_hdl[1] = 0;
        }
        static constexpr uint32_t kAllCustomIds[2] = {kIMediaAppId, kIHackAppId};
        for (int slot_k = 0; slot_k < 2; ++slot_k) {
            const uint32_t app_id = kAllCustomIds[slot_k];
            if (s_hdl_id[slot_k] != app_id) {
                s_box_hdl[slot_k] = 0;
                s_item_hdl[slot_k] = 0;
                s_hdl_id[slot_k] = app_id;
            }
            void* box_obj = resolve_typed_handle(s_box_hdl[slot_k], gbty);
            void* item_obj = resolve_typed_handle(s_item_hdl[slot_k], gity);
            if (!box_obj) {
                s_box_hdl[slot_k] = 0;
                alloc_obj(&box_obj, reinterpret_cast<void*>(gbty));
                if (!box_obj) {
                    if (g_log) g_log("rbf_phone: APP_LIST alloc_obj(box) failed id=0x%X", app_id);
                    return;
                }
                s_box_hdl[slot_k] = alloc_strong_handle(box_obj);
            }
            if (!item_obj) {
                s_item_hdl[slot_k] = 0;
                alloc_obj(&item_obj, reinterpret_cast<void*>(gity));
                if (!item_obj) {
                    if (g_log) g_log("rbf_phone: APP_LIST alloc_obj(item) failed id=0x%X", app_id);
                    return;
                }
                s_item_hdl[slot_k] = alloc_strong_handle(item_obj);
            }
            box_obj = resolve_typed_handle(s_box_hdl[slot_k], gbty);
            item_obj = resolve_typed_handle(s_item_hdl[slot_k], gity);
            if (!box_obj || !item_obj) return;
            std::memset(static_cast<uint8_t*>(item_obj) + 8, 0, 0x18);
            *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(item_obj) + 8) = app_id;
            *reinterpret_cast<uint8_t*>(static_cast<uint8_t*>(item_obj) + 0x18) = 0; // _notificationVisible = false
            *reinterpret_cast<uint8_t*>(static_cast<uint8_t*>(item_obj) + 0x19) = 1; // _isAppEnabled = true
            bstore(reinterpret_cast<void**>(static_cast<uint8_t*>(box_obj) + 8), item_obj);
        }

        // Step 2: Pre-allocate expanded 32-slot backing array outside kBindMutexRva if capacity might be tight
        void* pre_new_arr = nullptr;
        uint32_t pre_new_cap = 0;
        if (!safe_rd64(obj, &cur_obj_ty) || cur_obj_ty != expected_obj_ty ||
            !safe_rd64(obj + off + 8, &l) || !valid_ptr(l) ||
            !safe_rd64(l + 8, &data) || !valid_ptr(data) ||
            !safe_rd32(l + 0x10, &cnt) || !safe_rd32(data + 8, &cap) || cnt > 28) {
            return;
        }
        if (cap < cnt + 2u) {
            const uint32_t target_cap = 32u;
            pre_new_arr = alloc_arr(reinterpret_cast<void*>(gbty), static_cast<int>(target_cap));
            if (!pre_new_arr) {
                if (g_log) g_log("rbf_phone: APP_LIST alloc_arr failed (cnt=%u target_cap=%u cap=%u)", cnt, target_cap, cap);
                return;
            }
            uint64_t new_gbty = 0;
            if (!safe_rd64(reinterpret_cast<uintptr_t>(pre_new_arr) + 0x20, &new_gbty) || new_gbty != gbty ||
                !safe_rd32(reinterpret_cast<uintptr_t>(pre_new_arr) + 8, &pre_new_cap) || pre_new_cap < 32u) {
                return;
            }
        }

        // Resolve both strong handles right after the final allocation so pointers are fresh post-GC
        void* ready_boxes[2] = {
            resolve_typed_handle(s_box_hdl[0], gbty),
            resolve_typed_handle(s_box_hdl[1], gbty),
        };
        if (!ready_boxes[0] || !ready_boxes[1]) return;

        // Step 3: Atomically swap array (if needed), append all missing custom apps, update count,
        // and fire CollReset under kBindMutexRva so the UI thread NEVER sees a partial APP_LIST!
        int added = 0;
        uint32_t old_cnt = 0;
        uint32_t h1 = 0;
        reinterpret_cast<LockFn>(g_game_base + kBindLockFnRva)(mtx);
        if (safe_rd64(obj, &cur_obj_ty) && cur_obj_ty == expected_obj_ty &&
            safe_rd64(obj + off + 8, &l) && valid_ptr(l) &&
            safe_rd64(l + 8, &data) && valid_ptr(data) &&
            safe_rd32(l + 0x10, &cnt) && safe_rd32(data + 8, &cap) && cnt >= 1 && cnt <= 28) {
            old_cnt = cnt;
            scan_app_list(data, cnt, has_imedia, has_ihack);
            const bool need_slot[2] = {!has_imedia, !has_ihack};
            const uint32_t n_miss_now = (need_slot[0] ? 1u : 0u) + (need_slot[1] ? 1u : 0u);
            if (n_miss_now > 0) {
                if (cap < cnt + n_miss_now && pre_new_arr && pre_new_cap >= cnt + n_miss_now) {
                    auto* dst_elems = reinterpret_cast<void**>(static_cast<uint8_t*>(pre_new_arr) + 0x28);
                    auto* src_elems = reinterpret_cast<void* const*>(data + 0x28);
                    for (uint32_t i = 0; i < cnt; ++i) bstore(&dst_elems[i], src_elems[i]);
                    bstore(reinterpret_cast<void**>(l + 8), pre_new_arr);
                    data = reinterpret_cast<uint64_t>(pre_new_arr);
                    cap = pre_new_cap;
                }
                if (cap >= cnt + n_miss_now) {
                    auto* dst_elems = reinterpret_cast<void**>(data + 0x28);
                    for (int slot_k = 0; slot_k < 2; ++slot_k) {
                        if (!need_slot[slot_k]) continue;
                        bstore(&dst_elems[cnt + static_cast<uint32_t>(added)], ready_boxes[slot_k]);
                        ++added;
                    }
                    *reinterpret_cast<uint32_t*>(l + 0x10) = cnt + static_cast<uint32_t>(added);
                    void* field_ptr = reinterpret_cast<void*>(obj + off + 8);
                    auto resolve_int = reinterpret_cast<ResolveIntFn>(g_game_base + 0x1C294F0);
                    uint64_t o1 = 0;
                    h1 = resolve_int(field_ptr, &o1);
                    reinterpret_cast<CollResetFn>(g_game_base + 0x44D1310)(field_ptr);
                    reinterpret_cast<CollResetHashFn>(g_game_base + 0x44D13A0)(kHashAppList, field_ptr);
                    reinterpret_cast<FieldNoticeFn_>(g_game_base + kFieldNoticeRva)(field_ptr);
                }
            }
        }
        reinterpret_cast<LockFn>(g_game_base + kBindUnlockFnRva)(mtx);

        if (added > 0) {
            g_grid_logged.store(true);
            g_focus_dirty.store(true);
            uint32_t new_cnt = 0, new_cap = 0, id_last0 = 0, id_last1 = 0;
            uint16_t fl_last = 0;
            if (safe_rd64(obj + off + 8, &l) && valid_ptr(l) &&
                safe_rd64(l + 8, &data) && valid_ptr(data)) {
                safe_rd32(l + 0x10, &new_cnt);
                safe_rd32(data + 8, &new_cap);
                auto read_slot = [&](uint32_t idx, uint32_t& id_out, uint16_t* fl_out) {
                    uint64_t bs = 0, it = 0;
                    if (new_cnt > idx && safe_rd64(data + 0x28 + static_cast<uint64_t>(idx) * 8, &bs) && valid_ptr(bs) &&
                        safe_rd64(bs + 8, &it) && valid_ptr(it)) {
                        safe_rd32(it + 8, &id_out);
                        if (fl_out) {
                            uint32_t fl32 = 0;
                            if (safe_rd32(it + 0x18, &fl32)) *fl_out = static_cast<uint16_t>(fl32 & 0xFFFFu);
                        }
                    }
                };
                if (new_cnt >= 2) {
                    read_slot(new_cnt - 2, id_last0, nullptr);
                    read_slot(new_cnt - 1, id_last1, &fl_last);
                }
            }
            if (g_log) g_log("rbf_phone: gappend + CollReset OK! cnt %u -> %u cap=%u (added=%d) h1=0x%X [-2]=0x%X [-1]=0x%X(fl=0x%04X)",
                             old_cnt, new_cnt, new_cap, added, h1, id_last0, id_last1, fl_last);
        }
    }
}

void rbf_phone_play_click_sound() {
    if (!g_game_base) return;
    static const uint8_t kExpected[6] = {0x56, 0x53, 0x48, 0x83, 0xEC, 0x38};
    const auto* target = reinterpret_cast<const uint8_t*>(g_game_base + kFrontendSoundRva);
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(target, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        std::memcmp(target, kExpected, sizeof(kExpected)) != 0) {
        return;
    }
    using FrontendSoundFn = void(__fastcall*)(uint32_t sound_hash, const char* sound_set, bool flag);
    reinterpret_cast<FrontendSoundFn>(g_game_base + kFrontendSoundRva)(
        kHashPhoneClick, "Phone_SoundSet_Default", true);
}

int rbf_phone_focused_custom_app() {
    if (g_in_native_app.load()) return 0;
    return g_imedia_focused.load();
}

void rbf_phone_play_sound(uint32_t sound_hash, const char* sound_set) {
    if (!g_game_base || !sound_hash) return;
    static constexpr uint8_t kExpected[4] = {0x56, 0x53, 0x48, 0x83};
    const auto* target = reinterpret_cast<const uint8_t*>(g_game_base + kFrontendSoundRva);
    ++g_seh_probe_depth;
    __try {
        if (std::memcmp(target, kExpected, 4) == 0) {
            using Fn = void(__fastcall*)(uint32_t sound_hash, const char* sound_set, bool flag);
            reinterpret_cast<Fn>(g_game_base + kFrontendSoundRva)(
                sound_hash, (sound_set && sound_set[0]) ? sound_set : "Phone_SoundSet_Default", true);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    --g_seh_probe_depth;
}

void rbf_phone_trigger_open(int app_kind) {
    if (app_kind != 1 && app_kind != 3) return;
    if (g_in_native_app.load()) return;
    if (app_kind == 3) {
        const ULONGLONG now_ms = GetTickCount64();
        const ULONGLONG prev_w = g_last_waink_post_ms.load(std::memory_order_relaxed);
        if (prev_w != 0 && (now_ms - prev_w) < 400ULL) return;
        g_widget_focused.store(false);
        g_active_native_app.store(3);
        g_in_native_app.store(false);
        g_suppress_hub_ev_until_ms.store(now_ms + 850ULL, std::memory_order_release);
        g_ihack_open_req.store(true);
        ihack_activate(true);
        rbf_phone_launch_waink();
        if (g_log) g_log("rbf_phone: Accept fallback -> IHACK_OPEN (WAiNK mode)");
        rbf_phone_play_click_sound();
        return;
    }
    if (g_hub_open_req.load() || g_ihack_open_req.load()) return;
    g_widget_focused.store(false);
    g_active_native_app.store(1);
    g_hub_open_req.store(true);
    if (g_log) g_log("rbf_phone: Accept fallback -> IMEDIA_OPEN_HUB");
    rbf_phone_play_click_sound();
}

void rbf_phone_on_overlay_closed() {
    g_in_native_app.store(false);
    g_widget_focused.store(false);
}

void rbf_phone_on_ihack_closed() {
    g_ihack_open_req.store(false);
    g_in_native_app.store(false);
    g_phone_camera_open.store(false, std::memory_order_release);
    int expected = 3;
    g_active_native_app.compare_exchange_strong(expected, 0);
}

void rbf_phone_on_phone_closed() {
    if (g_in_wp_screen.exchange(false)) {
        g_wp_closed_ms.store(GetTickCount64(), std::memory_order_relaxed);
        custom_logo_set_wp_screen(false);
        rbf_phone_set_wp_visible_count(25u);
    }
    g_in_settings_app.store(false);
    custom_logo_set_settings_open(false);
    if (g_imedia_focused.exchange(0) != 0) {
        g_focus_dirty.store(true);
    }
    g_widget_focused.store(false);
    g_in_native_app.store(false);
    g_active_native_app.store(1);
    g_ihack_open_req.store(false);
    g_pending_waink_ev.store(false, std::memory_order_release);
    g_theme_row_focused.store(false, std::memory_order_release);
    g_timer_row_focused.store(false, std::memory_order_release);
    g_blast_row_focused.store(false, std::memory_order_release);
    g_virus_row_focused.store(false, std::memory_order_release);
    g_eq_row_focused.store(false, std::memory_order_release);
    g_eq_rev_focused.store(false, std::memory_order_release);
    g_eq_screen_open.store(false, std::memory_order_release);
    g_wp_page_open.store(false, std::memory_order_release);
    g_rt_screen_open.store(false, std::memory_order_release);
    g_back_from_wp_page.store(false, std::memory_order_release);
    g_back_from_rt_page.store(false, std::memory_order_release);
    g_rt_mode_focused.store(false, std::memory_order_release);
    g_rt_list_focused.store(false, std::memory_order_release);
    ringtone_preview_stop();
    g_am_vol_focused.store(false, std::memory_order_release);
    g_am_scrub_focused.store(false, std::memory_order_release);
    g_am_lyr_focused.store(false, std::memory_order_release);
    g_am_list_focused.store(false, std::memory_order_release);
    g_phone_camera_open.store(false, std::memory_order_release);
    g_lyr_html_ready.store(false, std::memory_order_release);
    g_app_list_cnt.store(0, std::memory_order_release);
}

bool rbf_phone_exit_cellphone() {
    void* bus = g_ev_bus.load(std::memory_order_acquire);
    if (!bus || !g_slots[2].tramp) return false;
    const uint32_t exit_ev[8] = { kEvSelect, 0u, 0x728E4B44u, 0u, 0u, 0u, 0u, 0u };
    reinterpret_cast<EvPostFn>(g_slots[2].tramp)(bus, kChanCellphone, exit_ev);
    return true;
}

bool rbf_phone_force_close_cellphone() {
    void* bus = g_ev_bus.load(std::memory_order_acquire);
    bool posted = false;
    if (bus && g_slots[2].tramp) {
        const uint32_t exit_ev[8]  = { kEvSelect, 0u, 0x728E4B44u, 0u, 0u, 0u, 0u, 0u };
        const uint32_t close_ev[8] = { kEvSelect, 0u, 0xDE4D21CBu, 0u, 0u, 0u, 0u, 0u };
        reinterpret_cast<EvPostFn>(g_slots[2].tramp)(bus, kChanCellphone, exit_ev);
        reinterpret_cast<EvPostFn>(g_slots[2].tramp)(bus, kChanCellphone, close_ev);
        posted = true;
    }
    rbf_phone_on_phone_closed();
    return posted;
}

bool rbf_phone_launch_waink() {
    void* bus = g_ev_bus.load(std::memory_order_acquire);
    if (!bus || !g_slots[2].tramp) return false;
    const ULONGLONG now_ms = GetTickCount64();
    g_last_waink_post_ms.store(now_ms, std::memory_order_relaxed);
    post_waink_launch(bus, g_slots[2].tramp, "rbf_phone_launch_waink");
    return true;
}

bool rbf_phone_app_list_active() {
    return g_app_list_cnt.load(std::memory_order_acquire) > 0;
}

bool rbf_phone_camera_open() {
    return g_phone_camera_open.load(std::memory_order_acquire);
}

bool rbf_phone_is_ui_open() {
    return g_app_list_cnt.load(std::memory_order_acquire) > 0 ||
           g_in_native_app.load(std::memory_order_acquire) ||
           g_in_settings_app.load(std::memory_order_acquire) ||
           g_in_wp_screen.load(std::memory_order_acquire) ||
           g_eq_screen_open.load(std::memory_order_acquire) ||
           g_wp_page_open.load(std::memory_order_acquire) ||
           g_rt_screen_open.load(std::memory_order_acquire) ||
           g_widget_focused.load(std::memory_order_acquire);
}

bool rbf_phone_theme_row_focused() {
    return g_theme_row_focused.load(std::memory_order_acquire);
}

bool rbf_phone_timer_row_focused() {
    return g_timer_row_focused.load(std::memory_order_acquire);
}

bool rbf_phone_blast_row_focused() {
    return g_blast_row_focused.load(std::memory_order_acquire);
}

bool rbf_phone_virus_row_focused() {
    return g_virus_row_focused.load(std::memory_order_acquire);
}

bool rbf_phone_eq_row_focused() {
    return g_eq_row_focused.load(std::memory_order_acquire);
}

bool rbf_phone_eq_reverb_focused() {
    return g_eq_screen_open.load(std::memory_order_acquire) && g_eq_rev_focused.load(std::memory_order_acquire);
}

bool rbf_phone_eq_screen_open() {
    return g_eq_screen_open.load(std::memory_order_acquire);
}

void rbf_phone_close_eq_screen() {
    if (g_eq_screen_open.exchange(false, std::memory_order_acq_rel)) {
        g_back_from_wp_page.store(false, std::memory_order_release);
        g_eq_rev_focused.store(false, std::memory_order_release);
        g_eq_row_focused.store(true, std::memory_order_release);
        rbf_phone_play_click_sound();
    }
}

bool rbf_phone_wp_page_open() {
    return g_wp_page_open.load(std::memory_order_acquire);
}

void rbf_phone_close_wp_page() {
    if (g_wp_page_open.exchange(false, std::memory_order_acq_rel)) {
        g_back_from_wp_page.store(true, std::memory_order_release);
        g_back_from_rt_page.store(false, std::memory_order_release);
        rbf_phone_play_click_sound();
    }
}

bool rbf_phone_rt_screen_open() {
    return g_rt_screen_open.load(std::memory_order_acquire);
}

void rbf_phone_close_rt_screen() {
    if (g_rt_screen_open.exchange(false, std::memory_order_acq_rel)) {
        g_back_from_wp_page.store(false, std::memory_order_release);
        g_back_from_rt_page.store(true, std::memory_order_release);
        g_rt_mode_focused.store(false, std::memory_order_release);
        g_rt_list_focused.store(false, std::memory_order_release);
        ringtone_ui_on_close();
        rbf_phone_play_click_sound();
    }
}

bool rbf_phone_rt_mode_focused() {
    return g_rt_screen_open.load(std::memory_order_acquire) && g_rt_mode_focused.load(std::memory_order_acquire);
}

bool rbf_phone_rt_list_focused() {
    return g_rt_screen_open.load(std::memory_order_acquire) && g_rt_list_focused.load(std::memory_order_acquire);
}

bool rbf_phone_consume_rt_prefs_dirty() {
    return g_rt_prefs_dirty.exchange(false, std::memory_order_acq_rel);
}

void rbf_phone_wp_page_handle_pad(uint16_t pad_btns, bool game_fg, int16_t pad_ly, int16_t pad_lx) {
    static bool s_was_open = false;
    static bool s_prev_acc = false;
    static bool s_prev_del = false;
    static bool s_prev_up  = false;
    static bool s_prev_dn  = false;
    static bool s_prev_lf  = false;
    static bool s_prev_rt  = false;
    static ULONGLONG s_hold_start_ms = 0;
    static ULONGLONG s_last_rep_ms   = 0;

    const bool kb_acc = game_fg && (((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0) || ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0));
    const bool acc_now = ((pad_btns & 0x1000u) != 0) || kb_acc;

    if (!g_wp_page_open.load(std::memory_order_acquire)) {
        s_was_open = false;
        s_prev_acc = acc_now;
        s_prev_del = (pad_btns & 0x4000u) != 0;
        s_prev_up  = ((pad_btns & 0x0001u) != 0) || (pad_ly > 16500);
        s_prev_dn  = ((pad_btns & 0x0002u) != 0) || (pad_ly < -16500);
        s_prev_lf  = ((pad_btns & 0x0004u) != 0) || (pad_lx < -16500);
        s_prev_rt  = ((pad_btns & 0x0008u) != 0) || (pad_lx > 16500);
        s_hold_start_ms = 0;
        return;
    }
    if (!s_was_open) {
        s_was_open = true;
        // Latch any held A/Enter press used to open the Wallpaper row so Apply only fires on a fresh press inside the page!
        s_prev_acc = true;
    }
    const bool kb_del = game_fg && (((GetAsyncKeyState(VK_DELETE) & 0x8000) != 0) || ((GetAsyncKeyState('X') & 0x8000) != 0));
    const bool kb_up  = game_fg && (((GetAsyncKeyState(VK_UP) & 0x8000) != 0) || ((GetAsyncKeyState('W') & 0x8000) != 0));
    const bool kb_dn  = game_fg && (((GetAsyncKeyState(VK_DOWN) & 0x8000) != 0) || ((GetAsyncKeyState('S') & 0x8000) != 0));
    const bool kb_lf  = game_fg && (((GetAsyncKeyState(VK_LEFT) & 0x8000) != 0) || ((GetAsyncKeyState('A') & 0x8000) != 0));
    const bool kb_rt  = game_fg && (((GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0) || ((GetAsyncKeyState('D') & 0x8000) != 0));

    const bool del_now = ((pad_btns & 0x4000u) != 0) || kb_del;
    const bool up_now  = ((pad_btns & 0x0001u) != 0) || (pad_ly > 16500) || kb_up;
    const bool dn_now  = ((pad_btns & 0x0002u) != 0) || (pad_ly < -16500) || kb_dn;
    const bool lf_now  = ((pad_btns & 0x0004u) != 0) || (pad_lx < -16500) || kb_lf;
    const bool rt_now  = ((pad_btns & 0x0008u) != 0) || (pad_lx > 16500) || kb_rt;

    const ULONGLONG now_ms = GetTickCount64();
    if (acc_now && !s_prev_acc && (now_ms - g_wp_opened_at_ms.load(std::memory_order_acquire)) >= 160ULL) {
        request_wp_apply();
    }
    if (del_now && !s_prev_del) {
        g_wp_delete_req.store(true, std::memory_order_release);
    }

    // Horizontal column selection (Left / Right)
    if (lf_now && !s_prev_lf && !rt_now) {
        if (g_wp_sel_col.load(std::memory_order_acquire) != 0) {
            g_wp_sel_col.store(0, std::memory_order_release);
            g_wp_last_apply_ms.store(0, std::memory_order_relaxed);
            rbf_phone_play_click_sound();
        }
    } else if (rt_now && !s_prev_rt && !lf_now) {
        if (g_wp_sel_col.load(std::memory_order_acquire) != 1) {
            g_wp_sel_col.store(1, std::memory_order_release);
            g_wp_last_apply_ms.store(0, std::memory_order_relaxed);
            rbf_phone_play_click_sound();
        }
    }

    // Continuous smooth vertical scrolling across all sections (Up / Down + hold auto-repeat; LB/RB disabled)
    const int num_rows = g_wp_num_virt_rows.load(std::memory_order_acquire);
    int step_row = 0;

    if (dn_now && !up_now) {
        if (!s_prev_dn) {
            step_row = 1;
            s_hold_start_ms = now_ms;
            s_last_rep_ms = now_ms;
        } else if ((now_ms - s_hold_start_ms) >= 215ULL && (now_ms - s_last_rep_ms) >= 75ULL) {
            step_row = 1;
            s_last_rep_ms = now_ms;
        }
    } else if (up_now && !dn_now) {
        if (!s_prev_up) {
            step_row = -1;
            s_hold_start_ms = now_ms;
            s_last_rep_ms = now_ms;
        } else if ((now_ms - s_hold_start_ms) >= 215ULL && (now_ms - s_last_rep_ms) >= 75ULL) {
            step_row = -1;
            s_last_rep_ms = now_ms;
        }
    } else {
        s_hold_start_ms = 0;
    }

    if (step_row != 0 && num_rows > 0) {
        const int cur_r = g_wp_sel_row.load(std::memory_order_acquire);
        const int next_r = std::clamp(cur_r + step_row, 0, num_rows - 1);
        if (next_r != cur_r) {
            g_wp_sel_row.store(next_r, std::memory_order_release);
            g_wp_last_apply_ms.store(0, std::memory_order_relaxed);
            rbf_phone_play_click_sound();
        }
    }

    s_prev_acc = acc_now;
    s_prev_del = del_now;
    s_prev_up  = up_now;
    s_prev_dn  = dn_now;
    s_prev_lf  = lf_now;
    s_prev_rt  = rt_now;
}

bool rbf_phone_imedia_vol_focused() {
    return g_in_native_app.load(std::memory_order_acquire) && g_am_vol_focused.load(std::memory_order_acquire);
}

bool rbf_phone_imedia_scrub_focused() {
    return g_in_native_app.load(std::memory_order_acquire) && g_am_scrub_focused.load(std::memory_order_acquire);
}

bool rbf_phone_imedia_lyr_focused() {
    return g_in_native_app.load(std::memory_order_acquire) && g_am_lyr_focused.load(std::memory_order_acquire);
}

bool rbf_phone_imedia_list_focused() {
    return g_in_native_app.load(std::memory_order_acquire) && g_am_list_focused.load(std::memory_order_acquire);
}

bool rbf_phone_is_in_imedia_app() {
    return g_in_native_app.load(std::memory_order_relaxed) &&
           g_active_native_app.load(std::memory_order_relaxed) == 1;
}

bool rbf_phone_in_wp_screen() {
    return g_in_wp_screen.load();
}

void rbf_phone_on_wp_lookup_enter() {
    if (g_settings_wp_patched.load(std::memory_order_acquire)) return;
    if (g_in_wp_screen.load(std::memory_order_acquire)) return;
    if (!g_in_settings_app.load(std::memory_order_acquire)) return;
    static thread_local bool t_entering = false;
    if (t_entering) return;
    const ULONGLONG now_ms = GetTickCount64();
    if ((now_ms - g_wp_closed_ms.load(std::memory_order_relaxed)) < 900ULL) return;
    if ((now_ms - g_settings_entered_ms.load(std::memory_order_relaxed)) < 800ULL) return;
    t_entering = true;
    g_wp_entered_ms.store(now_ms, std::memory_order_relaxed);
    if (!g_in_wp_screen.exchange(true)) {
        custom_logo_set_wp_screen_mode(1);
        sync_wp_list_state(false);
    }
    t_entering = false;
}

void rbf_phone_clear_wp_screen() {
    if (g_in_wp_screen.exchange(false)) {
        g_wp_closed_ms.store(GetTickCount64(), std::memory_order_relaxed);
    }
    text_hook_clear_last_wp_idx();
    custom_logo_set_wp_screen(false);
    rbf_phone_set_wp_visible_count(25u);
}

void rbf_phone_set_wp_visible_count(uint32_t count) {
    if (count < 1u) count = 1u;
    if (count > 25u) count = 25u;
    g_wp_want_cnt.store(count, std::memory_order_release);
}

static void sync_wp_list_state(bool /*notify*/) {}

void rbf_phone_set_lyric_anim(const LyricAnimState& st) {
    std::lock_guard<std::mutex> lk(g_lyr_anim_mu);
    g_lyr_anim_shared = st;
}

bool rbf_phone_lyric_html_ready() {
    return g_lyr_html_ready.load(std::memory_order_acquire);
}

void rbf_phone_set_radio_quick_prompts_centered(bool active) {
    g_rq_prompts_centered.store(active, std::memory_order_release);
}

bool rbf_phone_radio_quick_prompts_centered() {
    return g_rq_prompts_centered.load(std::memory_order_acquire);
}

void rbf_phone_set_custom_station_label(const char* utf8) {
    if (!utf8 || !utf8[0]) return;
    if (std::strcmp(g_rq_custom_station_lbl, utf8) == 0) return;
    rq_lock();
    std::snprintf(g_rq_custom_station_lbl, sizeof(g_rq_custom_station_lbl), "%s", utf8);
    rq_unlock();
}

bool rbf_phone_radio_carousel_custom_highlighted() {
    return g_rq_carousel_custom_hi.load(std::memory_order_acquire);
}

bool rbf_phone_radio_carousel_other_highlighted() {
    return g_rq_carousel_other_hi.load(std::memory_order_acquire);
}

void rbf_phone_clear_radio_carousel_highlight() {
    if (!g_rq_carousel_custom_hi.load(std::memory_order_relaxed) &&
        !g_rq_carousel_other_hi.load(std::memory_order_relaxed)) {
        return;
    }
    g_rq_carousel_custom_hi.store(false, std::memory_order_release);
    g_rq_carousel_other_hi.store(false, std::memory_order_release);
}

void rbf_phone_uninstall() {
    for (auto& s : g_slots) uninstall_slot(s);
    if (g_tramp_page) {
        VirtualFree(g_tramp_page, 0, MEM_RELEASE);
        g_tramp_page = nullptr;
    }
}

} // namespace fm
